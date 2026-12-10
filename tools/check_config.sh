#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Check a kernel configuration against the HeliosKernel invariants in
# tools/kmi_guard.conf (stock-module KMI compatibility, KernelSU prerequisites
# and options the sources do not compile without).
#
# usage: tools/check_config.sh [-q] [-r RULES] CONFIG
#
#   CONFIG   a resolved .config (out/.../kernel-5.10/.config) or a full defconfig
#            such as kernel-5.10/arch/arm64/configs/a17_defconfig
#   -r       alternative rules file
#   -q       only print violations
#
# exit status: 0 = all rules hold, 1 = at least one violation, 2 = usage error

set -u

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rules="${here}/kmi_guard.conf"
quiet=0

usage() {
	sed -n '3,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while getopts "r:qh" opt; do
	case "${opt}" in
	r) rules="${OPTARG}" ;;
	q) quiet=1 ;;
	h) usage; exit 0 ;;
	*) usage >&2; exit 2 ;;
	esac
done
shift $((OPTIND - 1))

cfg="${1:-}"
if [ -z "${cfg}" ] || [ ! -r "${cfg}" ]; then
	echo "check_config.sh: cannot read config file '${cfg}'" >&2
	usage >&2
	exit 2
fi
if [ ! -r "${rules}" ]; then
	echo "check_config.sh: cannot read rules file '${rules}'" >&2
	exit 2
fi

trim() {
	local s="$*"
	s="${s#"${s%%[![:space:]]*}"}"
	s="${s%"${s##*[![:space:]]}"}"
	printf '%s' "${s}"
}

# Print the value of a symbol the way Kconfig reads it: the last assignment
# wins, and "# X is not set", "X=n" and a missing symbol all mean "n".
value_of() {
	local sym="$1" line
	line="$(grep -E "^(${sym}=|# ${sym} is not set)" "${cfg}" | tail -n 1)"
	case "${line}" in
	"" | "# "*)
		printf 'n'
		;;
	*)
		line="$(trim "${line#*=}")"
		line="${line%\"}"
		line="${line#\"}"
		printf '%s' "${line}"
		;;
	esac
}

checked=0
failed=0
while IFS='|' read -r sym want class why; do
	sym="$(trim "${sym}")"
	case "${sym}" in
	"" | "#"*) continue ;;
	esac
	want="$(trim "${want}")"
	class="$(trim "${class}")"
	why="$(trim "${why}")"
	have="$(value_of "${sym}")"
	checked=$((checked + 1))
	if [ "${have}" != "${want}" ]; then
		failed=$((failed + 1))
		printf 'FAIL [%s] %s is "%s" but must be "%s"\n            %s\n' \
			"${class}" "${sym}" "${have}" "${want}" "${why}"
	fi
done < "${rules}"

if [ "${checked}" -eq 0 ]; then
	echo "check_config.sh: no rules found in '${rules}'" >&2
	exit 2
fi

if [ "${failed}" -ne 0 ]; then
	echo "check_config.sh: ${failed} of ${checked} rules violated in ${cfg}" >&2
	exit 1
fi

[ "${quiet}" -eq 1 ] || echo "check_config.sh: OK, ${checked} rules hold for ${cfg}"
exit 0
