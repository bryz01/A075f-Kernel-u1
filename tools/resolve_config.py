#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Preview what a project defconfig really turns into - no toolchain needed.

kernel/build/build.sh never uses a17_defconfig as it is written. It runs

    make gki_defconfig a17.config entry_level.config

(a17.config is a copy of the project defconfig) and then switches symbol
trimming on. Kconfig dependencies, selects and defaults are applied on the
way, so a hand-edited defconfig can silently gain or lose options. This
script replays those steps with kconfiglib and reports:

  * options the defconfig asks for but does not get, and the other way round
  * with --against: the effective difference to another defconfig
  * the verdict of tools/check_config.sh on the resolved configuration

Requires:  pip install kconfiglib

Limits: this is a preview, the .config written by a real build stays the
reference. Compiler probes are answered by a stub that imitates the stock
AOSP clang 12.0.5 (r416183b); the script tells you when its answers differ
from the compiler-detected values recorded in the defconfig. One symbol is
known to differ from the real Kconfig tool: SAMSUNG_TUI (its Kconfig entry
declares two types), which a real build keeps at "m".
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "kernel-5.10")
CONFIGS = os.path.join(SRC, "arch", "arm64", "configs")
OVERLAY = os.path.join(SRC, "kernel", "configs", "entry_level.config")

CC_VERSION_TEXT = (
    "Android (7284624, based on r416183b) clang version 12.0.5 "
    "(https://android.googlesource.com/toolchain/llvm-project "
    "c935d99d7cf2016289302412d708641d52d2f7ee)"
)

# Answers Kconfig's compiler probes like AOSP clang 12.0.5 does. It accepts
# every option except the few that this compiler is known to reject, taken
# from the compiler-detected symbols in Samsung's original .config.
FAKE_CLANG = r"""#!/bin/sh
for a in "$@"; do
  case "$a" in
    --version) echo '%s'; echo 'Target: aarch64-unknown-linux-gnu'; exit 0;;
  esac
done
last=""; for a in "$@"; do last="$a"; done
args=" $* "
case "$args" in *" -x assembler "*) cat >/dev/null; exit 0;; esac
case "$args" in *" -E "*)
  if [ "$last" = "-" ]; then
    sed -e 's/__clang_major__/12/g; s/__clang_minor__/0/g; s/__clang_patchlevel__/5/g' \
        -e 's/__GNUC_PATCHLEVEL__/1/g; s/__GNUC_MINOR__/2/g; s/__GNUC__/4/g'
    exit 0
  fi;;
esac
case "$args" in *" -D__SIZEOF_INT128__=0 "*) exit 1;; esac
case "$args" in *" -mstack-protector-guard=sysreg "*) exit 1;; esac
case "$args" in *" -ftrivial-auto-var-init=zero "*)
  case "$args" in
    *" -enable-trivial-auto-var-init-zero-knowing-it-will-be-removed-from-clang "*) ;;
    *) exit 1;;
  esac;;
esac
case "$args" in *" -x c - "*)
  src=$(cat)
  case "$src" in *'"+m"(*x)'*) exit 1;; esac
  case "$args" in *" -c "*|*" -S "*|*" -E "*) ;; *) exit 1;; esac
  exit 0;;
esac
exit 0
""" % CC_VERSION_TEXT

FAKE_LLD = """#!/bin/sh
echo 'LLD 12.0.5 (compatible with GNU linkers)'
exit 0
"""

FAKE_LLVM_TOOL = """#!/bin/sh
echo 'OVERVIEW: LLVM tool stub'
exit 0
"""

# Symbols whose value is decided by the toolchain, not by the defconfig.
PROBE_PREFIXES = ("CONFIG_CC_", "CONFIG_AS_", "CONFIG_LD_", "CONFIG_CLANG_VERSION",
                  "CONFIG_GCC_VERSION", "CONFIG_ARCH_SUPPORTS_INT128",
                  "CONFIG_STACKPROTECTOR_PER_TASK", "CONFIG_TOOLS_SUPPORT_")
IGNORED = ("CONFIG_UNUSED_KSYMS_WHITELIST",)


def load(path):
    """Read a .config/defconfig: last assignment wins, "not set" and "=n" are n."""
    values = {}
    with open(path, errors="replace") as fh:
        for line in fh:
            line = line.rstrip()
            m = re.match(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$", line)
            if m:
                values[m.group(1)] = m.group(2).strip()
                continue
            m = re.match(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$", line)
            if m:
                values[m.group(1)] = "n"
    return values


def delta(a, b):
    out = []
    for sym in sorted(set(a) | set(b)):
        if sym in IGNORED:
            continue
        x, y = a.get(sym, "n"), b.get(sym, "n")
        if x != y:
            out.append((sym, x, y))
    return out


def find_defconfig(name):
    for cand in (name, os.path.join(CONFIGS, name)):
        if os.path.isfile(cand):
            return os.path.abspath(cand)
    sys.exit("resolve_config.py: defconfig '%s' not found" % name)


def make_kconfig(workdir):
    try:
        import kconfiglib
    except ImportError:
        sys.exit("resolve_config.py: kconfiglib is missing, run: pip install kconfiglib")

    bindir = os.path.join(workdir, "bin")
    os.mkdir(bindir)
    stubs = {"clang": FAKE_CLANG, "ld.lld": FAKE_LLD}
    for tool in ("llvm-nm", "llvm-ar", "llvm-objcopy", "llvm-objdump",
                 "llvm-readelf", "llvm-strip"):
        stubs[tool] = FAKE_LLVM_TOOL
    for name, body in stubs.items():
        path = os.path.join(bindir, name)
        with open(path, "w") as fh:
            fh.write(body)
        os.chmod(path, 0o755)

    os.environ.update({
        "srctree": SRC, "ARCH": "arm64", "SRCARCH": "arm64",
        "KERNELVERSION": "5.10", "LLVM": "1", "LLVM_IAS": "1",
        "CC": "clang", "LD": "ld.lld", "NM": "llvm-nm", "AR": "llvm-ar",
        "OBJCOPY": "llvm-objcopy", "OBJDUMP": "llvm-objdump",
        "READELF": "llvm-readelf", "STRIP": "llvm-strip",
        "HOSTCC": "gcc", "HOSTCXX": "g++",
        "CLANG_FLAGS": "--target=aarch64-linux-gnu -fintegrated-as "
                       "-Werror=unknown-warning-option",
        "CC_VERSION_TEXT": CC_VERSION_TEXT,
        "PATH": bindir + os.pathsep + os.environ.get("PATH", ""),
    })
    os.chdir(workdir)  # Kconfig's cc-option creates scratch directories in the cwd
    return kconfiglib.Kconfig("Kconfig", warn=False)


def resolve(kconf, defconfig, out, workdir):
    """gki_defconfig + project defconfig + overlay + build.sh's trimming step."""
    trim = os.path.join(workdir, "trim.config")
    with open(trim, "w") as fh:
        fh.write("# CONFIG_UNUSED_SYMBOLS is not set\n"
                 "CONFIG_TRIM_UNUSED_KSYMS=y\n"
                 'CONFIG_UNUSED_KSYMS_WHITELIST="abi_symbollist.raw"\n')
    stage = out + ".stage"
    kconf.load_config(os.path.join(CONFIGS, "gki_defconfig"), replace=True)
    kconf.write_config(stage, save_old=False)
    for fragment in (defconfig, OVERLAY, trim):
        kconf.load_config(stage, replace=True)       # .config left by the previous step
        kconf.load_config(fragment, replace=False)   # merge_config.sh -m: later value wins
        kconf.write_config(stage, save_old=False)    # make olddefconfig
    os.replace(stage, out)
    return load(out)


def show(title, rows, left, right):
    print("%s: %d" % (title, len(rows)))
    for sym, x, y in rows:
        print("    %-44s %s=%-14s %s=%s" % (sym, left, x, right, y))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("defconfig", nargs="?", default="a17_defconfig",
                    help="name in kernel-5.10/arch/arm64/configs or a path (default: %(default)s)")
    ap.add_argument("--against", metavar="DEFCONFIG",
                    help="also print the effective difference to this defconfig")
    ap.add_argument("-o", "--output", metavar="FILE", help="write the resolved config here")
    args = ap.parse_args()

    if not os.path.isfile(os.path.join(SRC, "drivers", "kernelsu", "Kconfig")):
        sys.exit("resolve_config.py: KernelSU submodule missing, run: git submodule update --init")

    defconfig = find_defconfig(args.defconfig)
    against = find_defconfig(args.against) if args.against else None
    output = os.path.abspath(args.output) if args.output else None
    name = os.path.basename(defconfig)
    status = 0

    with tempfile.TemporaryDirectory(prefix="helios-kconfig-") as workdir:
        kconf = make_kconfig(workdir)
        resolved_path = os.path.join(workdir, "resolved.config")
        resolved = resolve(kconf, defconfig, resolved_path, workdir)
        asked = load(defconfig)
        print("%s resolves to %d set options" % (name, sum(v != "n" for v in resolved.values())))

        rows = [r for r in delta(asked, resolved) if r[0] in asked]
        probes = [r for r in rows if r[0].startswith(PROBE_PREFIXES)]
        rows = [r for r in rows if r not in probes]
        if probes:
            show("compiler-detected values that differ from the stub's (preview less reliable)",
                 probes, "file", "stub")
        show("asked for in %s but resolved differently" % name, rows, "file", "built")

        if "CONFIG_CC_VERSION_TEXT" in asked:   # complete .config: anything extra is a side effect
            extra = [r for r in delta(asked, resolved)
                     if r[0] not in asked and not r[0].startswith(PROBE_PREFIXES)]
            show("enabled by Kconfig defaults/selects without being in %s" % name,
                 extra, "file", "built")

        if against:
            other = resolve(kconf, against, os.path.join(workdir, "other.config"), workdir)
            show("effective difference %s -> %s" % (os.path.basename(against), name),
                 delta(other, resolved), "old", "new")

        if output:
            with open(resolved_path) as src, open(output, "w") as dst:
                dst.write(src.read())
            print("resolved config written to %s" % output)

        sys.stdout.flush()
        status = subprocess.call([os.path.join(ROOT, "tools", "check_config.sh"), resolved_path])

    return status


if __name__ == "__main__":
    sys.exit(main())
