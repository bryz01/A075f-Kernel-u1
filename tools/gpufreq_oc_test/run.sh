#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Compiles kernel-5.10/drivers/gpu/mediatek/gpufreq/v2/gpufreq_mt6789.c for
# this machine and runs it against a model of the PLL, the PMIC and the power
# domains of the GPU. Needs gcc. Exit status 0: every check passed.
#
#   tools/gpufreq_oc_test/run.sh             run all scenarios
#   tools/gpufreq_oc_test/run.sh -v          also show the kernel messages
#   tools/gpufreq_oc_test/run.sh -b FILE     print the trace of another version
#                                            of the driver, see trace.expected

set -e

here=$(cd "$(dirname "$0")" && pwd)
src="${here}/../../kernel-5.10/drivers/gpu/mediatek/gpufreq/v2"
driver="${src}/gpufreq_mt6789.c"
verbose=""
baseline=""
[ "${1:-}" = "-v" ] && verbose="verbose"
if [ "${1:-}" = "-b" ]; then
	baseline="-DBASELINE"
	driver=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
fi

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT

# mock.h stands in for the headers of the kernel, so they only have to exist.
# The headers of the driver itself are the real ones.
sed -n 's/^#include <\(.*\)>$/\1/p' "${driver}" "${src}"/include/*.h | sort -u |
while read -r header; do
	[ -e "${src}/include/${header}" ] && continue
	mkdir -p "${tmp}/inc/$(dirname "${header}")"
	: > "${tmp}/inc/${header}"
done

compile() {
	gcc -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
		-Wno-format -Wno-format-extra-args -Wno-missing-braces "$@" ${baseline} \
		-include "${here}/mock.h" -I"${tmp}/inc" -I"${src}/include" \
		-DDRIVER="\"${driver}\"" -o "${tmp}/test" "${here}/test.c"
}

# With the sanitizers of the compiler where they are installed.
compile -fsanitize=address,undefined -fno-sanitize-recover=undefined 2>"${tmp}/log" ||
	compile 2>"${tmp}/log" || { cat "${tmp}/log" >&2; exit 1; }

if [ -n "${baseline}" ]; then
	"${tmp}/test" trace && "${tmp}/test" debug
	exit
fi

rc=0
for scenario in $("${tmp}/test"); do
	ASAN_OPTIONS=detect_leaks=0 "${tmp}/test" "${scenario}" ${verbose} || rc=1
done > "${tmp}/out"
cat "${tmp}/out"

# What the hardware gets to see while the tunables are in the range they had
# before the overclock must be what it was.
if ! grep -E '^(trace|debug) ' "${tmp}/out" | cmp -s - "${here}/trace.expected"; then
	echo "FAIL: the driver does not treat the hardware as it did before the overclock:" >&2
	grep -E '^(trace|debug) ' "${tmp}/out" | diff "${here}/trace.expected" - >&2 || true
	rc=1
fi

exit ${rc}
