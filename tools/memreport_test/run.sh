#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Runs tools/memreport.sh on this machine, against a copy of /proc and /sys
# that this script writes, and compares the summary with numbers worked out
# by hand. The counters of /proc/vmstat, /proc/pressure/memory and
# /proc/swaps are the ones a Galaxy A07 with 4 GB showed after a day of
# use; the uptime, /proc/meminfo and the zram numbers are made up.
# Exit status 0: every check passed.
#
#   tools/memreport_test/run.sh        run the checks
#   tools/memreport_test/run.sh -v     also print the reports

set -e

here=$(cd "$(dirname "$0")" && pwd)
script="${here}/../memreport.sh"
verbose=""
[ "${1:-}" = "-v" ] && verbose=1

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT

root="${tmp}/phone"
mkdir -p "${root}/proc/pressure" "${root}/proc/sys/vm" "${root}/proc/sys/kernel" \
	"${root}/proc/memsize" "${root}/sys/kernel/tracing/instances/wifi" \
	"${root}/sys/block/zram0" "${root}/sys/kernel/mm/vmscan" \
	"${root}/sys/module/helioz_mm/parameters" "${root}/sys/module/zram/parameters" \
	"${root}/sys/kernel/mm/cma/reserved" "${root}/sys/kernel/dmabuf/buffers/11" \
	"${root}/sys/kernel/dmabuf/buffers/12"

echo "5.10.233-android12-9-HeliosKernel" > "${root}/proc/sys/kernel/osrelease"
echo "77400.00 500000.00" > "${root}/proc/uptime"
cat > "${root}/proc/meminfo" <<'END'
MemTotal:        3743952 kB
MemFree:           88064 kB
MemAvailable:     831488 kB
Active(file):     262144 kB
Inactive(file):   204800 kB
SwapTotal:       8388604 kB
SwapFree:        5057648 kB
CmaTotal:         393216 kB
CmaFree:           12288 kB
Slab:             409600 kB
SUnreclaim:       204800 kB
KernelStack:       61440 kB
PageTables:       102400 kB
VmallocUsed:      153600 kB
Percpu:            20480 kB
END
cat > "${root}/proc/memsize/reserved" <<'END'
v2
0x000000000-0x000000000 0x14000000 (  327680 KB ) xxxxx reusable ssmr-reserved-cma_memory
0x000000000-0x000000000 0x0c000000 (  196608 KB ) xxxxx unusable ccci

Reserved    :  451584 KB
 .kernel    :   41984 KB
  .text     :   20480 KB
 .unusable  :  409600 KB
System      : 3742720 KB
 .common    : 3349504 KB
 .reusable  :  393216 KB
Total       : 4194304 KB (  4096.00 MB )
END
cat > "${root}/proc/modules" <<'END'
zram 45056 2 - Live 0x0000000000000000 (O)
mediatek_drm 2031616 5 mtk_panel, Live 0x0000000000000000 (O)
pd_dbg_info 1069056 1 tcpc_class, Live 0x0000000000000000 (O)
END
# The second kind of line has no memory behind it, the last one no name.
cat > "${root}/proc/vmallocinfo" <<'END'
0xffffffc010000000-0xffffffc014001000 67112960 disksize_store+0x94/0x1d0 [zram] pages=16384 vmalloc vpages N0=16384
0xffffffc014001000-0xffffffc014006000   20480 load_module+0x1a0/0x2000 pages=4 vmalloc N0=4
0xffffffc014006000-0xffffffc014008000    8192 gic_of_init+0x58/0x280 phys=0x000000000c000000 ioremap
0xffffffc014008000-0xffffffc01400d000   20480 load_module+0x1a0/0x2000 pages=4 vmalloc N0=4
0xffffffc01400d000-0xffffffc014010000   12288 pages=2 vmalloc N0=2
END
echo "7 (expanded: 11345)" > "${root}/sys/kernel/tracing/buffer_total_size_kb"
echo "11345" > "${root}/sys/kernel/tracing/instances/wifi/buffer_total_size_kb"
# Arguments the report shows, and ones it must not: a serial number, and a
# name that only ends like one of those it shows.
echo "console=tty0 androidboot.serialno=R58XXXXXXX cma=64M transparent_hugepage=never helioz_mm.swapin_cma=1 loglevel=8 androidboot.em.mem=SECRET1 page_owner=on" \
	> "${root}/proc/cmdline"
cat > "${root}/proc/vmstat" <<'END'
nr_free_pages 22016
nr_free_cma 3072
pswpin 65511779
pswpout 71847292
allocstall_dma32 0
allocstall_normal 175174
allocstall_movable 417267
pgscan_kswapd 421922460
pgscan_direct 53696994
pgscan_direct_throttle 0
pgscan_anon 333188259
pgscan_file 142431195
oom_kill 0
nr_something_else 1
END
cat > "${root}/proc/pressure/memory" <<'END'
some avg10=26.12 avg60=11.13 avg300=4.02 total=1456515262
full avg10=10.61 avg60=5.89 avg300=2.43 total=878602343
END
printf 'Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/block/zram0                        partition\t8388604\t\t3330956\t\t-2\n' \
	> "${root}/proc/swaps"
echo "3221225472 1000000000 1006632960        0 1100000000    50000   100000     2000" \
	> "${root}/sys/block/zram0/mm_stat"
echo "    1024    60000     5000    70000   197632    50000    61000    51000        0        0        0        0        0        0        0     5000    70000" \
	> "${root}/sys/block/zram0/bd_stat"
echo 8589934592 > "${root}/sys/block/zram0/disksize"
echo "lzo lzo-rle [lz4] zstd" > "${root}/sys/block/zram0/comp_algorithm"
echo 25 > "${root}/sys/module/zram/parameters/zram_balance_ratio"
echo 145 > "${root}/proc/sys/vm/swappiness"
echo 16 > "${root}/proc/sys/vm/mmap_readaround_limit"
echo 0 > "${root}/sys/kernel/mm/vmscan/mem_boost_mode"
echo Y > "${root}/sys/module/helioz_mm/parameters/swapin_cma"
echo N > "${root}/sys/module/helioz_mm/parameters/lowfile_dump"
echo 7 > "${root}/sys/kernel/mm/cma/reserved/alloc_pages_success"
echo 0 > "${root}/sys/kernel/mm/cma/reserved/alloc_pages_fail"
echo 8388608 > "${root}/sys/kernel/dmabuf/buffers/11/size"
echo 4194304 > "${root}/sys/kernel/dmabuf/buffers/12/size"
cat > "${root}/proc/zoneinfo" <<'END'
Node 0, zone    DMA32
  per-node stats
      nr_inactive_anon 100
  pages free     15000
        min      1400
        low      16000
        high     16700
        spanned  786432
        present  720000
        managed  700000
      nr_free_pages 15000
      nr_free_cma  3000
  pagesets
    cpu: 0
              count: 100
              high:  378
              batch: 63
Node 0, zone   Normal
  pages free     7016
        min      513
        low      5700
        high     5950
        spanned  262144
        present  262144
        managed  235988
      nr_free_pages 7016
      nr_free_cma  72
  pagesets
    cpu: 0
              count: 5
              high:  378
              batch: 63
END

# $1: pid, $2: name of the thread or program, $3: lines for status
process() {
	mkdir -p "${root}/proc/$1"
	echo "$2" > "${root}/proc/$1/comm"
	printf 'Name:\t%s\nPid:\t%s\n' "$2" "$1" > "${root}/proc/$1/status"
	[ -z "$3" ] || printf '%s\n' "$3" >> "${root}/proc/$1/status"
	echo "/" > "${root}/proc/$1/cpuset"
}
process 61 kswapd0 "$(printf 'Cpus_allowed_list:\t0-7\n')"
echo "61 (kswapd0) S 2 0 0 0 -1 2129984 0 0 0 0 1234 567890 0 0 20 0 1 0 5 0 0" \
	> "${root}/proc/61/stat"
process 1000 system_server "$(printf 'VmRSS:\t  300000 kB\nVmSwap:\t  400000 kB\n')"
printf 'system_server\0' > "${root}/proc/1000/cmdline"
echo -900 > "${root}/proc/1000/oom_score_adj"
process 2000 .example.app "$(printf 'VmRSS:\t  100000 kB\nVmSwap:\t   50000 kB\n')"
printf 'com.example.app\0' > "${root}/proc/2000/cmdline"
echo 905 > "${root}/proc/2000/oom_score_adj"
# A thread of the kernel has no memory of its own and is not listed.
process 3000 "kworker/0:1" ""

# What the phone has and this machine has not.
bin="${tmp}/bin"
mkdir -p "${bin}"
cat > "${bin}/getprop" <<'END'
#!/bin/sh
case "${1:-}" in
ro.product.model) echo "SM-A075F" ;;
ro.build.display.id) echo "TEST.A075FXXU1AYG5" ;;
ro.build.version.release) echo "15" ;;
persist.sys.zram.ram_expand_size) echo "4096" ;;
"") echo "[ro.lmk.swap_free_low_percentage]: [20]"; echo "[ro.unrelated]: [1]" ;;
esac
END
cat > "${bin}/logcat" <<'END'
#!/bin/sh
echo "12-10 10:00:00.000   517   517 I lowmemorykiller: Kill 'com.example.app' (2000)"
END
cat > "${bin}/dmesg" <<'END'
#!/bin/sh
echo "[  100.0] alloc stall: timeJS(ms):300|280 rec:32|64 ret:3 o:0 gfp:0x100cca(GFP_HIGHUSER_MOVABLE) AaiFai:1kB|2kB|3kB|4kB free:80000kB cma:60000kB"
echo "[  101.0] unrelated line"
echo "[  102.0] alloc stall: timeJS(ms):400|380 rec:0|0 ret:5 o:0 gfp:0xcc0(GFP_KERNEL) AaiFai:1kB|2kB|3kB|4kB free:80000kB cma:70000kB"
echo "[  103.0] low file detected : 290000kB < 307200KB"
END
chmod +x "${bin}/getprop" "${bin}/logcat" "${bin}/dmesg"

rc=0
# $1: what is checked, $2: the report, $3: the line it must hold
expect() {
	if grep -q -x -F -e "$3" "$2"; then
		echo "PASS  $1"
	else
		echo "FAIL  $1: no line \"$3\""
		rc=1
	fi
}

# $1: the shell, $2: the PATH for the script, $3: what to call this run
check() {
	out="${tmp}/report.$(echo "$3" | tr ' ,' '__')"
	# shellcheck disable=SC2086
	if ! MEMREPORT_ROOT="${root}" PATH="$2" $1 "${script}" > "${out}" 2> "${out}.err"; then
		echo "FAIL  $3: the script did not end with 0"
		rc=1
	fi
	if [ -s "${out}.err" ]; then
		echo "FAIL  $3: messages on the error output:"
		sed 's/^/      /' "${out}.err"
		rc=1
	fi
	[ -z "${verbose}" ] || cat "${out}"
	echo "with $3:"
	expect "kernel" "${out}" "kernel: 5.10.233-android12-9-HeliosKernel"
	expect "device" "${out}" "device: SM-A075F TEST.A075FXXU1AYG5 Android 15"
	expect "uptime" "${out}" "uptime               21.5 h"
	expect "RAM" "${out}" "RAM                  3656 MB, free 86 MB, available 812 MB"
	expect "CMA areas" "${out}" "CMA areas            384 MB, free 12 MB"
	expect "page cache" "${out}" "page cache           456 MB"
	expect "kernel memory" "${out}" "kernel memory        slab 400 MB (200 MB of it cannot be freed), stacks 60 MB, page tables 100 MB, vmalloc 150 MB, per CPU 20 MB"
	expect "modules in the summary" "${out}" "kernel modules       3, 3 MB"
	expect "what Linux does not get" "${out}" "not for Linux        441 MB of 4096 MB: the kernel image 41 MB, firmware and hardware 400 MB"
	expect "list of what is reserved" "${out}" "0x000000000-0x000000000 0x0c000000 (  196608 KB ) xxxxx unusable ccci"
	expect "modules" "${out}" "3 modules, 3.0 MB"
	expect "largest module" "${out}" "1984 mediatek_drm"
	expect "vmalloc in all" "${out}" "65576 in all"
	expect "vmalloc of zram" "${out}" "65536 disksize_store"
	expect "vmalloc of the modules" "${out}" "32 load_module"
	expect "vmalloc without a name" "${out}" "8 (not named)"
	expect "trace buffer" "${out}" "tracing: 7 (expanded: 11345)"
	expect "trace buffer of an instance" "${out}" "tracing/instances/wifi: 11345"
	expect "boot argument" "${out}" "cma=64M"
	expect "boot argument of this kernel" "${out}" "helioz_mm.swapin_cma=1"
	expect "boot argument for a debug option" "${out}" "page_owner=on"
	expect "swap" "${out}" "swap                 3253 MB used of 8192 MB (40 %)"
	expect "zram" "${out}" "zram                 2304 MB of data in 960 MB of RAM (2.4 : 1), 768 MB more on flash"
	expect "swapped out and in" "${out}" "swapped out, in      274.1 GB, 249.9 GB since boot; 12.7, 11.6 GB per hour"
	expect "share of the programs" "${out}" "reclaim by programs  11.3 % of the scanned pages"
	expect "waits" "${out}" "waits for memory     592441; 27555 per hour"
	expect "what was scanned" "${out}" "scanned pages        70 % anonymous, 30 % page cache"
	expect "kills by the kernel" "${out}" "kills by the kernel  0"
	expect "pressure" "${out}" "memory pressure      some 26.12 %, full 10.61 % (10 s); 4.02 %, 2.43 % (5 min)"
	expect "stalled time" "${out}" "stalled since boot   some 1457 s, full 879 s; 1.9 %, 1.1 % of the uptime"
	expect "kswapd" "${out}" "kswapd0 pid 61 cpus 0-7 cpuset / cpu_time 5691 s"
	expect "zone DMA32" "${out}" "DMA32    free 15000 min 1400 low 16000 high 16700 managed 700000 free_cma 3000"
	expect "zone Normal" "${out}" "Normal   free 7016 min 513 low 5700 high 5950 managed 235988 free_cma 72"
	expect "CMA counters" "${out}" "reserved: alloc_pages_success 7 alloc_pages_fail 0"
	expect "graphics buffers" "${out}" "2 buffers, 12 MB"
	expect "largest program" "${out}" "700000 300000 400000 -900 1000 system_server"
	expect "second program" "${out}" "150000 100000 50000 905 2000 com.example.app"
	expect "switch of this kernel" "${out}" "swapin_cma Y"
	expect "switch of Samsung" "${out}" "mem_boost_mode 0"
	expect "parameter of zram" "${out}" "zram_balance_ratio 25"
	expect "sysctl" "${out}" "vm.swappiness = 145"
	expect "sysctl that is not there" "${out}" "vm.extra_free_kbytes = not there"
	expect "sysctl of Samsung" "${out}" "vm.mmap_readaround_limit = 16"
	expect "property" "${out}" "[ro.lmk.swap_free_low_percentage]: [20]"
	expect "count of alloc stall" "${out}" "lines with \"alloc stall\": 2"
	expect "count of low file" "${out}" "lines with \"low file detected\": 1"
	if grep -q -e "kworker" -e "ro.unrelated" -e "unrelated line" -e "serialno" \
		-e "loglevel" -e "SECRET1" -e "gic_of_init" "${out}"; then
		echo "FAIL  the report holds what it should leave out"
		rc=1
	else
		echo "PASS  nothing that should be left out"
	fi
}

# The phone runs the script with mksh, toybox and one-true-awk. The last two
# come with the build tools of the kernel (see "Build" in README.md); with
# them the script gets these programs and no other, so one that it needs
# and that is not in this list shows up here. mksh, which has no printf of
# its own, is used when it is installed.
tools="${here}/../../kernel/prebuilts/build-tools/linux-x86/bin"
android=""
if [ -x "${tools}/toybox" ] && [ -x "${tools}/one-true-awk" ]; then
	android="${tmp}/android"
	mkdir -p "${android}"
	for applet in cat cut date grep head sed sort tail tr; do
		ln -s "${tools}/toybox" "${android}/${applet}"
	done
	ln -s "${tools}/one-true-awk" "${android}/awk"
	cp "${bin}/getprop" "${bin}/logcat" "${bin}/dmesg" "${android}/"
else
	echo "note: no toybox and one-true-awk in kernel/prebuilts: only the programs of this machine are used"
fi

for shell in sh dash bash mksh "busybox sh"; do
	path=$(command -v "${shell%% *}" 2>/dev/null) || continue
	case "${shell}" in
	*" "*) run="${path} ${shell#* }" ;;
	*) run="${path}" ;;
	esac
	check "${run}" "${bin}:${PATH}" "${shell}"
	[ -z "${android}" ] || check "${run}" "${android}" "${shell}, toybox, one-true-awk"
done

# Nothing of all this is there, but for boot arguments that the report
# does not show: the script says so and ends normally.
mkdir -p "${tmp}/empty/proc" "${tmp}/nobin"
echo "console=tty0 loglevel=8" > "${tmp}/empty/proc/cmdline"
out="${tmp}/report.empty"
if MEMREPORT_ROOT="${tmp}/empty" PATH="${tmp}/nobin:/usr/bin:/bin" sh "${script}" > "${out}" 2> "${out}.err" &&
		[ ! -s "${out}.err" ]; then
	echo "PASS  ends normally when the files are not there"
else
	echo "FAIL  with no files: status or error output"
	sed 's/^/      /' "${out}.err"
	rc=1
fi
expect "says what is missing" "${out}" "-- /proc/meminfo: not there"
expect "says that the list of reservations is missing" "${out}" "-- /proc/memsize/reserved: not there"
expect "says that no boot argument is about memory" "${out}" "none of them is set"

[ "${rc}" = 0 ] && echo "all checks passed"
exit "${rc}"
