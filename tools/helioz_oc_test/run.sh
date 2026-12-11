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
verbose=""
[ "${1:-}" = "-v" ] && verbose="verbose"

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT

# mock.h stands in for the kernel headers, so the ones the file includes
# only have to exist.
sed -n 's/^#include <\(.*\)>$/\1/p' "${src}/helioz_cpu_oc.c" | while read -r header; do
	mkdir -p "${tmp}/inc/$(dirname "${header}")"
	: > "${tmp}/inc/${header}"
done

build() {
	gcc -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -Wno-format "$@" \
		-include "${here}/mock.h" -I"${tmp}/inc" -I"${src}" \
		-DKBUILD_MODNAME='"helioz_cpu_oc"' \
		-DCONFIG_HELIOZ_CPU_OC_LITTLE_MAX_KHZ=2800000 \
		-DCONFIG_HELIOZ_CPU_OC_BIG_MAX_KHZ=3200000 \
		-DCONFIG_HELIOZ_CPU_OC_LITTLE_BOOT_KHZ=0 \
		-DCONFIG_HELIOZ_CPU_OC_BIG_BOOT_KHZ=0 \
		-DCONFIG_HELIOZ_CPU_OC_LITTLE_BOOT_UV=0 \
		-DCONFIG_HELIOZ_CPU_OC_BIG_BOOT_UV=0 \
		-DCONFIG_HELIOZ_CPU_OC_MAX_BOOST_UV=100000 \
		-o "${tmp}/test" "${here}/test.c"
}

# With the sanitizers of the compiler where they are installed.
build -fsanitize=address,undefined -fno-sanitize-recover=undefined 2>/dev/null || build

rc=0
for scenario in runtime boot early limit bootlimit nodomain wrongdriver badvolt; do
	"${tmp}/test" "${scenario}" ${verbose} || rc=1
done
exit ${rc}
