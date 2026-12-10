#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# HeliosKernel build wrapper - Galaxy A07 (SM-A075F, MT6789), Samsung project "a17".
#
#   ./build_kernel.sh          build the kernel image and the modules
#   ./build_kernel.sh check    verify sources and configuration, build nothing
#   ./build_kernel.sh clean    delete the build output (out/)
#
# Environment:
#   HELIOS_DEFCONFIG            project defconfig (default: a17_defconfig)
#   HELIOS_SKIP_CONFIG_CHECK=1  keep going when tools/check_config.sh reports a violation
#   SKIP_MRPROPER=1             passed through to kernel/build/build.sh: incremental rebuild
#   LTO=thin                    passed through to kernel/build/build.sh: ThinLTO instead of
#                               full LTO, for build machines with little memory

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
KERNEL_SRC="${ROOT_DIR}/kernel-5.10"
KSU_DIR="${KERNEL_SRC}/KernelSU"
DEFCONFIG="${HELIOS_DEFCONFIG:-a17_defconfig}"
DEFCONFIG_FILE="${KERNEL_SRC}/arch/arm64/configs/${DEFCONFIG}"
DEFCONFIG_OVERLAYS="entry_level.config"
BUILD_MODE="user"

# These stay relative on purpose: gen_build_config.py resolves them against
# kernel-5.10/ and kernel/build/build.sh against kernel/, as in Samsung's script.
OUT_REL="../out/target/product/a17/obj/KERNEL_OBJ"
OUT_ABS="${ROOT_DIR}/out/target/product/a17/obj/KERNEL_OBJ"
KERNEL_OUT="${OUT_ABS}/kernel-5.10"

CLANG_BIN="${ROOT_DIR}/kernel/prebuilts-master/clang/host/linux-x86/clang-r416183b/bin"

msg()  { echo "==> $*"; }
warn() { echo "build_kernel.sh: warning: $*" >&2; }
die()  { echo "build_kernel.sh: error: $*" >&2; exit 1; }

usage() {
	sed -n '3,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

# The KernelSU sources are a git submodule. They must be a real, complete git
# checkout: KernelSU/kernel/Kbuild refuses to build without .git and derives the
# KernelSU version code from the commit count, so a shallow clone would report a
# wrong (far too low) version to the manager app.
check_sources() {
	local fix="$1" tool

	command -v git >/dev/null 2>&1 || die "git is required (KernelSU and kernel/build/build.sh both use it)"
	# kernel/build/_setup_env.sh links these from the host into its hermetic PATH.
	for tool in perl rsync tar; do
		command -v "${tool}" >/dev/null 2>&1 ||
			warn "host tool '${tool}' not found; kernel/build/build.sh expects it"
	done

	[ -f "${KERNEL_SRC}/Makefile" ] || die "kernel sources not found in ${KERNEL_SRC}"
	[ -f "${DEFCONFIG_FILE}" ] || die "defconfig '${DEFCONFIG}' not found in kernel-5.10/arch/arm64/configs"

	if [ ! -f "${KSU_DIR}/kernel/Kconfig" ] && [ "${fix}" = "1" ]; then
		msg "KernelSU submodule is missing, fetching it"
		git -C "${ROOT_DIR}" submodule update --init kernel-5.10/KernelSU ||
			die "could not fetch the KernelSU submodule (see .gitmodules)"
	fi
	[ -f "${KSU_DIR}/kernel/Kconfig" ] ||
		die "kernel-5.10/KernelSU is empty; run: git submodule update --init"
	[ -f "${KERNEL_SRC}/drivers/kernelsu/Kconfig" ] ||
		die "kernel-5.10/drivers/kernelsu must be a symlink to ../KernelSU/kernel"
	[ -e "${KSU_DIR}/.git" ] ||
		die "kernel-5.10/KernelSU is not a git checkout; clone this repository with git instead of downloading an archive"

	if [ "$(git -C "${KSU_DIR}" rev-parse --is-shallow-repository 2>/dev/null)" = "true" ]; then
		if [ "${fix}" = "1" ]; then
			msg "KernelSU checkout is shallow, fetching its full history"
			git -C "${KSU_DIR}" fetch --unshallow ||
				warn "could not unshallow KernelSU: its version code will be wrong"
		else
			warn "KernelSU checkout is shallow: its version code will be wrong (run: git -C kernel-5.10/KernelSU fetch --unshallow)"
		fi
	fi
}

# Returns 0 when the configuration is fine (or the check was explicitly skipped).
check_config() {
	local cfg="$1"

	if "${ROOT_DIR}/tools/check_config.sh" "${cfg}"; then
		return 0
	fi
	if [ "${HELIOS_SKIP_CONFIG_CHECK:-0}" = "1" ]; then
		warn "configuration check failed, continuing because HELIOS_SKIP_CONFIG_CHECK=1"
		return 0
	fi
	return 1
}

# Before the build only a complete .config style defconfig can be checked; a
# short fragment such as a17_00_defconfig is checked after Kconfig resolved it.
check_defconfig() {
	if grep -q '^CONFIG_CC_VERSION_TEXT=' "${DEFCONFIG_FILE}"; then
		check_config "${DEFCONFIG_FILE}" ||
			die "${DEFCONFIG} breaks the rules in tools/kmi_guard.conf (see above)"
	else
		msg "${DEFCONFIG} is a fragment, it is checked after the build"
	fi
}

# build.config.common sets HERMETIC_TOOLCHAIN=1: kernel/build/_setup_env.sh then
# reduces PATH to the prebuilt tools checked here (plus bash, git, perl, rsync, sh
# and tar from the host), so a missing prebuilt is not replaced by a host program.
# $1 = 1: a missing package is an error.
check_toolchain() {
	local fatal="$1" link entry other=0 first="" missing=()
	local tools="${ROOT_DIR}/kernel/build/build-tools"
	local path="${tools}/path/linux-x86"

	# What every build needs: compiler and linker, make, the device tree compiler
	# and depmod (make gets both by name), and the sysroot of the host programs.
	if [ ! -x "${CLANG_BIN}/clang" ] || [ ! -x "${CLANG_BIN}/ld.lld" ]; then
		missing+=("kernel/prebuilts-master/clang/host/linux-x86/clang-r416183b|AOSP clang 12.0.5")
	fi
	if [ ! -e "${path}/make" ]; then
		missing+=("kernel/prebuilts/build-tools|make, toybox, python, bison, flex, ...")
	fi
	if [ ! -e "${path}/dtc" ] || [ ! -e "${path}/depmod" ]; then
		missing+=("kernel/prebuilts/kernel-build-tools|dtc, depmod, lz4, ...")
	fi
	if [ ! -d "${tools}/sysroot/usr/include" ]; then
		missing+=("kernel/prebuilts/gcc/linux-x86/host/x86_64-linux-glibc2.17-4.8|sysroot for the host programs")
	fi

	if [ "${#missing[@]}" -eq 0 ]; then
		# The other entries of the tool directory are links into the same packages.
		for link in "${path}"/*; do
			[ -e "${link}" ] && continue
			other=$((other + 1))
			[ -n "${first}" ] || first="${link##*/}"
		done
		[ "${other}" -eq 0 ] ||
			warn "${other} tool(s) in kernel/build/build-tools/path/linux-x86 cannot be found (first: ${first}); the build stops if it needs one of them"
		return 0
	fi

	{
		echo "build_kernel.sh: the build toolchain is incomplete. Missing in ${ROOT_DIR}:"
		for entry in "${missing[@]}"; do
			printf '    %-64s %s\n' "${entry%%|*}" "${entry#*|}"
		done
		echo "Unpack Samsung's toolchain package next to this script, or fetch the AOSP prebuilts (see README.md)."
	} >&2
	# HERMETIC_TOOLCHAIN=0 keeps the host PATH, so the build may still find its tools there.
	if [ "${fatal}" = "1" ] && [ "${HERMETIC_TOOLCHAIN:-1}" != "0" ]; then
		exit 1
	fi
}

# kernel/build/build.sh switches the LTO mode when LTO is set. Full LTO (the default
# of this configuration) lets one linker process hold the whole kernel while it
# generates vmlinux, which needs far more memory than compiling does.
check_lto_mode() {
	local kb

	case "${LTO:-}" in
	"" | full) ;;
	thin) return 0 ;;
	none)
		# CFI depends on LTO; the stock vendor modules import __cfi_slowpath.
		[ "${HELIOS_SKIP_CONFIG_CHECK:-0}" = "1" ] ||
			die "LTO=none also switches CFI off, which breaks the stock vendor modules (tools/kmi_guard.conf); use LTO=thin"
		return 0
		;;
	*) die "LTO must be 'full', 'thin' or 'none'" ;;
	esac

	kb="$(awk '/^(MemTotal|SwapTotal):/ { sum += $2 } END { print sum + 0 }' /proc/meminfo 2>/dev/null || echo 0)"
	if [ "${kb}" -gt 0 ] && [ "${kb}" -lt $((16 * 1024 * 1024)) ]; then
		warn "only $((kb / 1024 / 1024)) GB of RAM and swap: the full-LTO link of vmlinux may run out of memory; 'LTO=thin ./build_kernel.sh' needs far less (see README.md)"
	fi
}

do_build() {
	local python

	python="$(command -v python3 || command -v python || true)"
	[ -n "${python}" ] || die "python3 is required for kernel-5.10/scripts/gen_build_config.py"

	check_sources 1
	check_defconfig
	check_toolchain 1
	check_lto_mode

	msg "generating build.config for ${DEFCONFIG}"
	cd "${KERNEL_SRC}"
	"${python}" scripts/gen_build_config.py \
		--kernel-defconfig "${DEFCONFIG}" \
		--kernel-defconfig-overlays "${DEFCONFIG_OVERLAYS}" \
		-m "${BUILD_MODE}" \
		-o "${OUT_REL}/build.config"

	export ARCH=arm64
	export PLATFORM_VERSION=13
	export CROSS_COMPILE="aarch64-linux-gnu-"
	export CROSS_COMPILE_COMPAT="arm-linux-gnueabi-"
	export OUT_DIR="${OUT_REL}"
	export DIST_DIR="${OUT_REL}"
	export BUILD_CONFIG="${OUT_REL}/build.config"

	msg "building"
	cd "${ROOT_DIR}/kernel"
	./build/build.sh

	[ -f "${KERNEL_OUT}/.config" ] || die "build finished without ${KERNEL_OUT}/.config"
	msg "checking the configuration that was actually built"
	check_config "${KERNEL_OUT}/.config" ||
		die "the built kernel breaks the rules in tools/kmi_guard.conf - do not flash it"

	# "make all" builds Image.gz from Image, so both are expected side by side.
	local boot="${KERNEL_OUT}/arch/arm64/boot" image found=0
	for image in Image Image.gz; do
		[ -f "${boot}/${image}" ] && found=1
	done
	[ "${found}" = "1" ] || die "the build finished without a kernel image in ${boot}"

	msg "done"
	for image in Image Image.gz Image.lz4; do
		if [ -f "${boot}/${image}" ]; then
			printf '    kernel : %s (%s)\n' "${boot#"${ROOT_DIR}/"}/${image}" "$(du -h "${boot}/${image}" | cut -f1)"
		elif [ "${image}" != "Image.lz4" ]; then
			warn "${image} was not produced"
		fi
	done
	printf '    modules: %s (%s files)\n' "${OUT_ABS#"${ROOT_DIR}/"}/*.ko" \
		"$(find "${OUT_ABS}" -maxdepth 1 -name '*.ko' | wc -l)"
}

do_check() {
	check_sources 0
	if grep -q '^CONFIG_CC_VERSION_TEXT=' "${DEFCONFIG_FILE}"; then
		check_config "${DEFCONFIG_FILE}" || exit 1
	else
		warn "${DEFCONFIG} is a fragment and can only be checked after a build"
	fi
	if [ -f "${KERNEL_OUT}/.config" ]; then
		check_config "${KERNEL_OUT}/.config" || exit 1
	fi
	check_toolchain 0
}

do_clean() {
	if [ -d "${ROOT_DIR}/out" ]; then
		msg "removing ${ROOT_DIR}/out"
		rm -rf "${ROOT_DIR}/out"
	else
		msg "nothing to clean"
	fi
}

case "${1:-build}" in
build) do_build ;;
check) do_check ;;
clean) do_clean ;;
-h | --help | help) usage ;;
*)
	usage >&2
	exit 2
	;;
esac
