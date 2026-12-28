#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Compiles kernel-5.10/drivers/cpufreq/helioz_limits.c for this machine and
# runs it against a simulated firmware memory, heat service, thermal zones
# and cpufreq core. Needs gcc. Exit status 0: every check passed.
#
#   tools/helioz_limits_test/run.sh        run all scenarios
#   tools/helioz_limits_test/run.sh -v     also show the kernel messages and "status"

set -e

here=$(cd "$(dirname "$0")" && pwd)
kernel="${here}/../../kernel-5.10"
src="${kernel}/drivers/cpufreq"
limits_h="${kernel}/include/linux/helioz_limits.h"
defconfig="${kernel}/arch/arm64/configs/a17_defconfig"
verbose=""
[ "${1:-}" = "-v" ] && verbose="verbose"

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT

# mock.h stands in for the kernel headers, so the ones the file includes
# only have to exist. One is the real one: linux/helioz_limits.h, through
# which cpufreq takes its maximum frequency.
sed -n 's/^#include <\(.*\)>$/\1/p' "${src}/helioz_limits.c" "${limits_h}" | while read -r header; do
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
	gcc -O1 -g -Wall -Wno-unused-function -Wno-unused-variable "$@" \
		-include "${here}/mock.h" -I"${tmp}/inc" -I"${src}" \
		-DKBUILD_MODNAME='"helioz_limits"' -DCONFIG_HELIOZ_LIMITS -DCONFIG_HELIOZ_CPU_OC \
		${values} \
		-o "${tmp}/${program}" "${here}/test.c"
}

# With the sanitizers of the compiler where they are installed.
build() {
	compile "$1" "$2" -fsanitize=address,undefined -fno-sanitize-recover=undefined 2>/dev/null ||
		compile "$1" "$2"
}

rc=0
# $1: the program, then the scenarios.
run() {
	program=$1
	shift
	for scenario in "$@"; do
		"${tmp}/${program}" "${scenario}" ${verbose} || rc=1
	done
}

# The scenarios count on these values: stock after boot, 110 C at most.
build test "-DCONFIG_HELIOZ_LIMITS_TTJ_MAX_MC=110000 -DCONFIG_HELIOZ_LIMITS_TTJ_BOOT_MC=0"
run test stock runtime unset range lowcrit zones cmdline freq nonode smallnode budget \
	budgetzero budgetnum latelook builtin pace full

# Values for boot.
build test-boot "-DCONFIG_HELIOZ_LIMITS_TTJ_MAX_MC=110000 -DCONFIG_HELIOZ_LIMITS_TTJ_BOOT_MC=105000 \
	-DCONFIG_HELIOZ_LIMITS_FREQ_BOOT_OFF=1"
echo "with a target of 105000 mC and no frequency limits from boot:"
run test-boot boot

# A boot value that the maximum does not allow is not taken.
build test-badboot "-DCONFIG_HELIOZ_LIMITS_TTJ_MAX_MC=100000 -DCONFIG_HELIOZ_LIMITS_TTJ_BOOT_MC=105000"
echo "with a target from boot above the maximum:"
run test-badboot badboot

# A maximum above what the hardware reset leaves room for. Kconfig refuses
# it; the code does not rely on that.
build test-wide "-DCONFIG_HELIOZ_LIMITS_TTJ_MAX_MC=116000 -DCONFIG_HELIOZ_LIMITS_TTJ_BOOT_MC=0"
echo "with a maximum of 116000 mC:"
run test-wide rangewide

# Once more with what the phone is built with: nothing set means nothing done.
device=$(sed -n 's/^\(CONFIG_HELIOZ_LIMITS_[A-Z_]*\)=\([0-9y][0-9]*\)$/-D\1=\2/p' "${defconfig}" |
	sed 's/=y$/=1/' | tr '\n' ' ')
if [ "$(echo "${device}" | wc -w)" -lt 2 ]; then
	echo "run.sh: a17_defconfig does not set the values of HELIOZ_LIMITS" >&2
	exit 1
fi
value() {
	sed -n "s/^CONFIG_HELIOZ_LIMITS_$1=//p" "${defconfig}"
}
build test-device "${device}"
echo "with the values of a17_defconfig (at most $(value TTJ_MAX_MC) mC, $(value TTJ_BOOT_MC) from boot):"
if [ "$(value TTJ_BOOT_MC)" = "0" ] && ! grep -q '^CONFIG_HELIOZ_LIMITS_FREQ_BOOT_OFF=y' "${defconfig}"; then
	run test-device stock
else
	echo "  values for boot are set: the phone does not start as stock"
fi

exit ${rc}
