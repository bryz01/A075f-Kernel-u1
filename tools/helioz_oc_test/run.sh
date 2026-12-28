#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Compiles kernel-5.10/drivers/cpufreq/helioz_cpu_oc.c for this machine and
# runs it against a simulated firmware table, cpufreq core and governor.
# Needs gcc. Exit status 0: every check passed.
#
#   tools/helioz_oc_test/run.sh        run all scenarios
#   tools/helioz_oc_test/run.sh -v     also show the kernel messages and "status"

set -e

here=$(cd "$(dirname "$0")" && pwd)
src="${here}/../../kernel-5.10/drivers/cpufreq"
limits_h="${here}/../../kernel-5.10/include/linux/helioz_limits.h"
defconfig="${here}/../../kernel-5.10/arch/arm64/configs/a17_defconfig"
verbose=""
[ "${1:-}" = "-v" ] && verbose="verbose"

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT

# mock.h stands in for the kernel headers, so the ones the file includes
# only have to exist. One is the real one: linux/helioz_limits.h, through
# which cpufreq asks this file for its own limit.
sed -n 's/^#include <\(.*\)>$/\1/p' "${src}/helioz_cpu_oc.c" "${limits_h}" | while read -r header; do
	mkdir -p "${tmp}/inc/$(dirname "${header}")"
	: > "${tmp}/inc/${header}"
done
cp "${limits_h}" "${tmp}/inc/linux/helioz_limits.h"

# $1: name of the program, $2: the values of Kconfig, then compiler options.
compile() {
	program=$1
	values=$2
	shift 2
	# shellcheck disable=SC2086
	gcc -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -Wno-format "$@" \
		-include "${here}/mock.h" -I"${tmp}/inc" -I"${src}" \
		-DKBUILD_MODNAME='"helioz_cpu_oc"' -DCONFIG_HELIOZ_CPU_OC -DCONFIG_HELIOZ_LIMITS \
		${values} \
		-o "${tmp}/${program}" "${here}/test.c"
}

# With the sanitizers of the compiler where they are installed.
build() {
	compile "$1" "$2" -fsanitize=address,undefined -fno-sanitize-recover=undefined 2>/dev/null ||
		compile "$1" "$2"
}

# The scenarios count on these values.
build test "-DCONFIG_HELIOZ_CPU_OC_LITTLE_MAX_KHZ=2800000 \
	-DCONFIG_HELIOZ_CPU_OC_BIG_MAX_KHZ=3200000 \
	-DCONFIG_HELIOZ_CPU_OC_LITTLE_BOOT_KHZ=0 \
	-DCONFIG_HELIOZ_CPU_OC_BIG_BOOT_KHZ=0 \
	-DCONFIG_HELIOZ_CPU_OC_LITTLE_BOOT_UV=0 \
	-DCONFIG_HELIOZ_CPU_OC_BIG_BOOT_UV=0 \
	-DCONFIG_HELIOZ_CPU_OC_MAX_BOOST_UV=100000"

rc=0
for scenario in runtime boot early limit bootlimit nolimits ceiling nodomain wrongdriver badvolt; do
	"${tmp}/test" "${scenario}" ${verbose} || rc=1
done

# "ceiling" takes its values from the configuration, so it is run once more
# with the ones the phone is built with.
device=$(sed -n 's/^\(CONFIG_HELIOZ_CPU_OC_[A-Z_]*\)=\([0-9][0-9]*\)$/-D\1=\2/p' "${defconfig}" | tr '\n' ' ')
if [ "$(echo "${device}" | wc -w)" -ne 7 ]; then
	echo "run.sh: a17_defconfig does not set the seven values of HELIOZ_CPU_OC" >&2
	exit 1
fi
value() {
	sed -n "s/^CONFIG_HELIOZ_CPU_OC_$1=//p" "${defconfig}"
}
build test-device "${device}"
echo "with the values of a17_defconfig ($(value LITTLE_MAX_KHZ) / $(value BIG_MAX_KHZ) kHz, $(value MAX_BOOST_UV) uV):"
"${tmp}/test-device" ceiling ${verbose} || rc=1

exit ${rc}
