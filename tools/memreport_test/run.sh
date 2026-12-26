#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Runs tools/memreport.sh on this machine, against two copies of /proc and
# /sys that this script writes, and compares the summary with numbers worked
# out by hand.
#
# The first copy: the counters of /proc/vmstat, /proc/pressure/memory and
# /proc/swaps are the ones a Galaxy A07 with 4 GB showed after a day of use,
# but for workingset_refault_file and drop_pagecache. Those two, the uptime,
# /proc/meminfo, the zram numbers, the logs and all that is about the
# kernel's own memory are made up.
#
# The second copy is what the same phone printed with this kernel, 73
# minutes after a restart and with RAM Plus off: /proc/meminfo, the sums and
# the first lines of /proc/memsize/reserved, the counters and the zram
# numbers as they were. Its uptime is worked back from the rates of that
# report. With it the script must print the summary that the phone printed,
# but for the lines that are new and the ones made from /proc/meminfo,
# which the phone read a moment earlier for the summary than for the list.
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
	"${root}/sys/kernel/dmabuf/buffers/12" "${root}/proc/mtk_mali" \
	"${root}/sys/kernel/debug/cma/cma-reserved"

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
DmaHeapPool:       42240 kB
END
echo "1.50 1.20 1.00 3/3812 12345" > "${root}/proc/loadavg"
# As the Mali driver of the phone prints it: the sum, then one line for each
# user with its pages and the id of the program.
printf '%-16s  %10u\n  kctx-0x%s %10u %10u\n  kctx-0x%s %10u %10u\n' \
	mali0 48128 000000001a2b3c4d 18128 2000 000000005e6f7a8b 30000 1000 \
	> "${root}/proc/mtk_mali/gpu_memory"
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
echo "console=tty0 androidboot.serialno=R58XXXXXXX cma=64M transparent_hugepage=never helioz_mm.swapin_cma=1 loglevel=8 androidboot.em.mem=SECRET1 page_owner=on swiotlb=noforce rodata=full" \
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
workingset_refault_file 34567890
drop_pagecache 0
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
echo 0 > "${root}/proc/sys/vm/dirty_ratio"
echo 419430400 > "${root}/proc/sys/vm/dirty_bytes"
echo 104857600 > "${root}/proc/sys/vm/dirty_background_bytes"
echo 0 > "${root}/sys/kernel/mm/vmscan/mem_boost_mode"
echo Y > "${root}/sys/module/helioz_mm/parameters/swapin_cma"
echo N > "${root}/sys/module/helioz_mm/parameters/lowfile_dump"
# 98304 pages are 384 MB; the owner holds 2048 of them.
echo 98304 > "${root}/sys/kernel/debug/cma/cma-reserved/count"
echo 2048 > "${root}/sys/kernel/debug/cma/cma-reserved/used"
echo 4096 > "${root}/sys/kernel/debug/cma/cma-reserved/maxchunk"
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
Node 0, zone  Movable
  pages free     0
        min      0
        low      0
        high     0
        spanned  0
        present  0
        managed  0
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
# A name with the letter n, and an argument after it: version 2 gave the
# zero byte to tr as "\0\n", which the tr of toybox reads as the byte 5 and
# the letter n, and the phone showed "com.a" for this program.
process 2000 ndroid.systemui "$(printf 'VmRSS:\t  100000 kB\nVmSwap:\t   50000 kB\n')"
printf 'com.android.systemui\0--nice-name\0' > "${root}/proc/2000/cmdline"
echo 905 > "${root}/proc/2000/oom_score_adj"
# A thread of the kernel has no memory of its own and is not listed.
process 3000 "kworker/0:1" ""

# The second copy: the phone 73 minutes after a restart, RAM Plus off.
root2="${tmp}/phone2"
mkdir -p "${root2}/proc/pressure" "${root2}/proc/sys/kernel" "${root2}/proc/memsize" \
	"${root2}/sys/block/zram0"
echo "5.10.233-android12-9-HeliosKernel" > "${root2}/proc/sys/kernel/osrelease"
# 3171 waits were 2604 per hour, 10.8 GB swapped out were 8.9 GB per hour.
echo "4384.00 20000.00" > "${root2}/proc/uptime"
cat > "${root2}/proc/meminfo" <<'END'
MemTotal:        3674388 kB
MemFree:          147188 kB
MemAvailable:    1014792 kB
Buffers:            2284 kB
Cached:           988192 kB
SwapCached:        11364 kB
Active:           782868 kB
Inactive:        1155272 kB
Active(anon):     323340 kB
Inactive(anon):   635828 kB
Active(file):     459528 kB
Inactive(file):   519444 kB
Unevictable:        4604 kB
Mlocked:            4604 kB
SwapTotal:       4194300 kB
SwapFree:        2757756 kB
Dirty:               256 kB
Writeback:             0 kB
AnonPages:        949208 kB
Mapped:           558116 kB
Shmem:             12892 kB
KReclaimable:     141316 kB
Slab:             373952 kB
SReclaimable:      99076 kB
SUnreclaim:       274876 kB
KernelStack:       60864 kB
ShadowCallStack:   15260 kB
PageTables:       112608 kB
NFS_Unstable:          0 kB
Bounce:                0 kB
WritebackTmp:          0 kB
CommitLimit:     6031492 kB
Committed_AS:   169566160 kB
VmallocTotal:   263061440 kB
VmallocUsed:      231752 kB
VmallocChunk:          0 kB
Percpu:             6144 kB
AnonHugePages:         0 kB
ShmemHugePages:        0 kB
ShmemPmdMapped:        0 kB
FileHugePages:         0 kB
FilePmdMapped:         0 kB
CmaTotal:         753664 kB
CmaFree:           11028 kB
System:           137772 kB
DmaHeapPool:       42240 kB
zram0:            485336 kB
END
# The first lines of the list and all of its sums.
cat > "${root2}/proc/memsize/reserved" <<'END'
v2
0x000000000-0x000000000 0x00001000 (       4 KB ) xxxxx unusable dramc-rk1
0x000000000-0x000000000 0x2a000000 (  688128 KB ) xxxxx reusable ssmr-reserved-cma_memory
0x000000000-0x000000000 0x00e10000 (   14400 KB ) xxxxx unusable framebuffer
0x000000000-0x000000000 0x04000000 (   65536 KB ) xxxxx reusable dma_cma
0x000000000-0x000000000 0x08000000 (  131072 KB ) xxxxx unusable tee-reserved

Reserved    :  519916 KB
 .kernel    :  110679 KB
  .text     :   18496 KB
  .rwdata   :    1959 KB
  .rodata   :    6112 KB
  .bss      :    2194 KB
  .etc      :   81919 KB
 .unusable  :  409238 KB
System      : 3674388 KB
 .common    : 2920724 KB
 .reusable  :  753664 KB
Total       : 4194304 KB (  4096.00 MB )
END
cat > "${root2}/proc/vmstat" <<'END'
nr_free_pages 36938
nr_free_cma 2758
workingset_refault_anon 1485409
workingset_refault_file 2456337
pswpin 1485411
pswpout 2838639
allocstall_dma32 0
allocstall_normal 692
allocstall_movable 2479
pgsteal_kswapd 7484193
pgsteal_direct 156547
pgscan_kswapd 15573947
pgscan_direct 255451
pgscan_direct_throttle 0
pgscan_anon 9206536
pgscan_file 6622862
drop_pagecache 3
drop_slab 0
oom_kill 0
END
cat > "${root2}/proc/pressure/memory" <<'END'
some avg10=0.00 avg60=0.08 avg300=0.42 total=24062640
full avg10=0.00 avg60=0.02 avg300=0.18 total=11051993
END
printf 'Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/block/zram0                        partition\t4194300\t\t1436544\t\t-2\n' \
	> "${root2}/proc/swaps"
echo "1469579264 452220343 496984064        0 702672896    27834   160294    15660" \
	> "${root2}/sys/block/zram0/mm_stat"
echo "       0        0        0        0        0        0        0        0        0        0        0        0        0        0        0        0        0" \
	> "${root2}/sys/block/zram0/bd_stat"
echo 4294967296 > "${root2}/sys/block/zram0/disksize"
echo "lzo lzo-rle [lz4] zstd " > "${root2}/sys/block/zram0/comp_algorithm"
echo "none" > "${root2}/sys/block/zram0/backing_dev"

# What the phone has and this machine has not.
bin="${tmp}/bin"
mkdir -p "${bin}"
cat > "${bin}/getprop" <<'END'
#!/bin/sh
case "${1:-}" in
ro.product.model) echo "SM-A075F" ;;
ro.build.display.id) echo "TEST.A075FXXU1AYG5" ;;
ro.build.version.release) echo "15" ;;
ro.boot.bootloader) echo "A075FXXU1AYG5" ;;
ro.vendor.build.version.incremental) echo "A075FXXU2AYK1" ;;
persist.sys.zram.ram_expand_size) echo "4096" ;;
"") echo "[ro.lmk.swap_free_low_percentage]: [20]"; echo "[ro.unrelated]: [1]" ;;
esac
END
# Three kills, two of them for one reason, and a line of lmkd that is none.
cat > "${bin}/logcat" <<'END'
#!/bin/sh
case " $* " in
*" events "*)
	echo "--------- beginning of events"
	echo "12-10 10:00:00.000   517   517 I killinfo: [2002,10125,925,201,70000,3,250000,838860]"
	;;
*)
	echo "--------- beginning of main"
	echo "12-10 09:58:00.000   517   517 I lowmemorykiller: Kill 'com.example.app' (2000), uid 10123, oom_score_adj 905 to free 150000kB rss, 50000kB swap; reason: low watermark is breached and swap is low (300000kB < 838860kB)"
	echo "12-10 09:59:00.000   517   517 I lowmemorykiller: Kill 'com.example.two' (2001), uid 10124, oom_score_adj 915 to free 90000kB rss, 40000kB swap; reason: low watermark is breached and swap is low (280000kB < 838860kB)"
	echo "12-10 10:00:00.000   517   517 I lowmemorykiller: Kill 'com.example.three' (2002), uid 10125, oom_score_adj 925 to free 70000kB rss, 30000kB swap; reason: device is low on swap (250000kB < 838860kB) and thrashing (45%)"
	echo "12-10 10:00:01.000   517   517 I lowmemorykiller: lmkd data connection established"
	;;
esac
END
cat > "${bin}/dmesg" <<'END'
#!/bin/sh
echo "[  100.0] alloc stall: timeJS(ms):300|280 rec:32|64 ret:3 o:0 gfp:0x100cca(GFP_HIGHUSER_MOVABLE) AaiFai:1kB|2kB|3kB|4kB free:80000kB cma:60000kB"
echo "[  101.0] unrelated line"
echo "[  102.0] alloc stall: timeJS(ms):400|380 rec:0|0 ret:5 o:0 gfp:0xcc0(GFP_KERNEL) AaiFai:1kB|2kB|3kB|4kB free:80000kB cma:70000kB"
echo "[  103.0] low file detected : 290000kB < 307200KB"
echo "[  104.0] cleaner.sh (4321): drop_caches: 1"
END
chmod +x "${bin}/getprop" "${bin}/logcat" "${bin}/dmesg"

# The same, with logs that hold nothing about memory.
quiet="${tmp}/quiet"
mkdir -p "${quiet}"
cp "${bin}/getprop" "${quiet}/"
cat > "${quiet}/logcat" <<'END'
#!/bin/sh
echo "--------- beginning of main"
END
cat > "${quiet}/dmesg" <<'END'
#!/bin/sh
echo "[    1.0] unrelated line"
END
chmod +x "${quiet}/logcat" "${quiet}/dmesg"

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

# $1: the shell, $2: the PATH for the script, $3: what to call this run,
# $4: the copy of /proc and /sys. The report is in ${out} afterwards.
report() {
	out="${tmp}/report.$(echo "$3" | tr ' ,' '__')"
	# shellcheck disable=SC2086
	if ! MEMREPORT_ROOT="$4" PATH="$2" $1 "${script}" > "${out}" 2> "${out}.err"; then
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
	if [ "$(head -n 1 "${out}")" = "memreport 3" ] &&
			[ "$(tail -n 1 "${out}")" = "== end of the report ==" ]; then
		echo "PASS  first and last line"
	else
		echo "FAIL  first or last line: \"$(head -n 1 "${out}")\", \"$(tail -n 1 "${out}")\""
		rc=1
	fi
}

# The second copy. $1 to $3 as for report.
check_restart() {
	report "$1" "$2" "$3, an hour after a restart" "${root2}"
	expect "uptime" "${out}" "uptime               1.2 h"
	expect "RAM" "${out}" "RAM                  3588 MB, free 144 MB, available 991 MB"
	expect "CMA areas" "${out}" "CMA areas            736 MB, free 11 MB"
	expect "page cache" "${out}" "page cache           956 MB"
	expect "kernel memory" "${out}" "kernel memory        slab 365 MB (268 MB of it cannot be freed), stacks 59 MB, page tables 110 MB, vmalloc 226 MB, per CPU 6 MB"
	expect "what Linux does not get, in parts" "${out}" "not for Linux        508 MB of 4096 MB: the kernel 108 MB (its code and data 28 MB, what it sets up at boot 80 MB), firmware and hardware 400 MB"
	expect "swap" "${out}" "swap                 1403 MB used of 4096 MB (34 %)"
	expect "zram, nothing on flash" "${out}" "zram                 1402 MB of data in 474 MB of RAM (3.0 : 1, lz4), 0 MB more on flash"
	expect "swapped out and in" "${out}" "swapped out, in      10.8 GB, 5.7 GB since boot; 8.9, 4.7 GB per hour"
	expect "files read again" "${out}" "files read again     9.4 GB since boot; 7.7 GB per hour"
	expect "page cache emptied" "${out}" "page cache emptied   3 times, because a program asked for it (drop_caches)"
	expect "share of the programs" "${out}" "reclaim by programs  1.6 % of the scanned pages"
	expect "waits" "${out}" "waits for memory     3171; 2604 per hour"
	expect "what was scanned" "${out}" "scanned pages        58 % anonymous, 42 % page cache"
	expect "pressure" "${out}" "memory pressure      some 0.00 %, full 0.00 % (10 s); 0.42 %, 0.18 % (5 min)"
	expect "stalled time" "${out}" "stalled since boot   some 24 s, full 11 s; 0.5 %, 0.3 % of the uptime"
	expect "no backing device" "${out}" "zram0/backing_dev: none"
	expect "no GPU numbers" "${out}" "-- /proc/mtk_mali/gpu_memory: not there"
	expect "no kills" "${out}" "kills in the log: 0"
	expect "no alloc stall" "${out}" "lines with \"alloc stall\": 0"
	expect "no debugfs" "${out}" "-- /sys/kernel/debug/cma: not there (debugfs is not mounted)"
	if grep -q -e "^graphics" -e "^processes, threads" -e "^kernel modules" \
		-e "^by reason" -e "last lines of lmkd" -e "beginning of" "${out}"; then
		echo "FAIL  a line of the summary for which there are no numbers"
		rc=1
	else
		echo "PASS  no line of the summary without numbers"
	fi
}

# The first copy. $1 to $3 as for report.
check() {
	report "$1" "$2" "$3" "${root}"
	expect "kernel" "${out}" "kernel: 5.10.233-android12-9-HeliosKernel"
	expect "device" "${out}" "device: SM-A075F TEST.A075FXXU1AYG5 Android 15"
	expect "firmware" "${out}" "firmware: bootloader A075FXXU1AYG5, vendor A075FXXU2AYK1"
	expect "uptime" "${out}" "uptime               21.5 h"
	expect "RAM" "${out}" "RAM                  3656 MB, free 86 MB, available 812 MB"
	expect "CMA areas" "${out}" "CMA areas            384 MB, free 12 MB"
	expect "page cache" "${out}" "page cache           456 MB"
	expect "kernel memory" "${out}" "kernel memory        slab 400 MB (200 MB of it cannot be freed), stacks 60 MB, page tables 100 MB, vmalloc 150 MB, per CPU 20 MB"
	expect "modules in the summary" "${out}" "kernel modules       3, 3 MB"
	expect "processes and threads" "${out}" "processes, threads   4, 3812 (those of the kernel included)"
	expect "graphics" "${out}" "graphics             12 MB in 2 buffers (dma-buf), 41 MB kept ready for more, the GPU driver 188 MB"
	expect "what Linux does not get" "${out}" "not for Linux        441 MB of 4096 MB: the kernel 41 MB, firmware and hardware 400 MB"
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
	expect "boot argument for the bounce buffer" "${out}" "swiotlb=noforce"
	expect "boot argument for the kernel mapping" "${out}" "rodata=full"
	expect "length of the boot arguments" "${out}" "the whole line: 182 of at most 4095 characters"
	expect "swap" "${out}" "swap                 3253 MB used of 8192 MB (40 %)"
	expect "zram" "${out}" "zram                 2304 MB of data in 960 MB of RAM (2.4 : 1, lz4), 768 MB more on flash"
	expect "swapped out and in" "${out}" "swapped out, in      274.1 GB, 249.9 GB since boot; 12.7, 11.6 GB per hour"
	expect "files read again" "${out}" "files read again     131.9 GB since boot; 6.1 GB per hour"
	expect "share of the programs" "${out}" "reclaim by programs  11.3 % of the scanned pages"
	expect "waits" "${out}" "waits for memory     592441; 27555 per hour"
	expect "what was scanned" "${out}" "scanned pages        70 % anonymous, 30 % page cache"
	expect "kills by the kernel" "${out}" "kills by the kernel  0"
	expect "pressure" "${out}" "memory pressure      some 26.12 %, full 10.61 % (10 s); 4.02 %, 2.43 % (5 min)"
	expect "stalled time" "${out}" "stalled since boot   some 1457 s, full 879 s; 1.9 %, 1.1 % of the uptime"
	expect "kswapd" "${out}" "kswapd0 pid 61 cpus 0-7 cpuset / cpu_time 5691 s"
	expect "zone DMA32" "${out}" "DMA32    free 15000 min 1400 low 16000 high 16700 managed 700000 free_cma 3000"
	expect "zone Normal" "${out}" "Normal   free 7016 min 513 low 5700 high 5950 managed 235988 free_cma 72"
	expect "CMA area and what its owner holds" "${out}" "reserved: pages 98304 used 2048 maxchunk 4096"
	expect "CMA counters" "${out}" "reserved: alloc_pages_success 7 alloc_pages_fail 0"
	expect "graphics buffers" "${out}" "2 buffers, 12 MB"
	expect "GPU driver, the sum" "${out}" "mali0                  48128"
	expect "GPU driver, the largest user" "${out}" "30000 1000"
	expect "largest program" "${out}" "700000 300000 400000 -900 1000 system_server"
	expect "second program, a name with the letter n" "${out}" "150000 100000 50000 905 2000 com.android.systemui"
	expect "switch of this kernel" "${out}" "swapin_cma Y"
	expect "switch of Samsung" "${out}" "mem_boost_mode 0"
	expect "parameter of zram" "${out}" "zram_balance_ratio 25"
	expect "sysctl" "${out}" "vm.swappiness = 145"
	expect "sysctl that is not there" "${out}" "vm.extra_free_kbytes = not there"
	expect "sysctl of Samsung" "${out}" "vm.mmap_readaround_limit = 16"
	expect "dirty limit as a share" "${out}" "vm.dirty_ratio = 0"
	expect "dirty limit in bytes" "${out}" "vm.dirty_bytes = 419430400"
	expect "background limit in bytes" "${out}" "vm.dirty_background_bytes = 104857600"
	expect "property" "${out}" "[ro.lmk.swap_free_low_percentage]: [20]"
	expect "count of kills" "${out}" "kills in the log: 3"
	expect "kills for the first reason" "${out}" "2 low watermark is breached and swap is low (NkB < NkB)"
	expect "kills for the second reason" "${out}" "1 device is low on swap (NkB < NkB) and thrashing (N%)"
	expect "last line of lmkd" "${out}" "12-10 10:00:01.000   517   517 I lowmemorykiller: lmkd data connection established"
	expect "kill in the event log" "${out}" "12-10 10:00:00.000   517   517 I killinfo: [2002,10125,925,201,70000,3,250000,838860]"
	expect "count of alloc stall" "${out}" "lines with \"alloc stall\": 2"
	expect "count of low file" "${out}" "lines with \"low file detected\": 1"
	expect "count of drop_caches" "${out}" "lines with \"drop_caches: \": 1"
	expect "who emptied the page cache" "${out}" "[  104.0] cleaner.sh (4321): drop_caches: 1"
	if grep -q -e "kworker" -e "ro.unrelated" -e "unrelated line" -e "serialno" \
		-e "loglevel" -e "SECRET1" -e "gic_of_init" -e "nice-name" \
		-e "page cache emptied" -e "Movable" -e "beginning of" "${out}"; then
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
	android_quiet="${tmp}/android_quiet"
	mkdir -p "${android_quiet}"
	for applet in cat cut date grep head sed sort tail tr; do
		ln -s "${tools}/toybox" "${android_quiet}/${applet}"
	done
	ln -s "${tools}/one-true-awk" "${android_quiet}/awk"
	cp "${quiet}/getprop" "${quiet}/logcat" "${quiet}/dmesg" "${android_quiet}/"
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
	check_restart "${run}" "${quiet}:${PATH}" "${shell}"
	[ -z "${android}" ] || check "${run}" "${android}" "${shell}, toybox, one-true-awk"
	[ -z "${android}" ] || check_restart "${run}" "${android_quiet}" "${shell}, toybox, one-true-awk"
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
expect "length of the boot arguments" "${out}" "the whole line: 23 of at most 4095 characters"
expect "says where the CMA counters are" "${out}" "-- /sys/kernel/mm/cma: not there; cma_alloc_success and cma_alloc_fail of the vmstat part count all areas"
if [ "$(tail -n 1 "${out}")" = "== end of the report ==" ]; then
	echo "PASS  the end mark is there too"
else
	echo "FAIL  no end mark"
	rc=1
fi

[ "${rc}" = 0 ] && echo "all checks passed"
exit "${rc}"
