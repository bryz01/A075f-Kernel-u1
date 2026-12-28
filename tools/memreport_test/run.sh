#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Runs tools/memreport.sh on this machine, against four copies of /proc and
# /sys that this script writes, and compares the summary with numbers worked
# out by hand.
#
# The first copy: the counters of /proc/vmstat, /proc/pressure/memory and
# /proc/swaps are the ones a Galaxy A07 with 4 GB showed after a day of use,
# but for workingset_refault_file and drop_pagecache. Those two, the uptime,
# /proc/meminfo, the zram numbers, the logs, the graphics buffers and their
# names, all that is about sleep and all that is about the kernel's own
# memory are made up.
#
# The second copy is what the same phone printed with this kernel, 73
# minutes after a restart and with RAM Plus off: /proc/meminfo, the sums and
# the first lines of /proc/memsize/reserved, the counters and the zram
# numbers as they were. Its uptime is worked back from the rates of that
# report. With it the script must print the summary that the phone printed,
# but for the lines that are new and the ones made from /proc/meminfo,
# which the phone read a moment earlier for the summary than for the list.
#
# The third copy is the same phone after 41.6 hours, when it stuttered:
# /proc/meminfo, the counters, the zram numbers, the properties about swap
# and the lines of lmkd and of the event log as that report has them. Here
# too the uptime is worked back from the rates.
#
# The fourth copy is the same phone five hours later, 46.5 hours after its
# start: /proc/meminfo, the counters and the zram numbers as that report has
# them, and a /proc/stat that gives the hours awake and the rates the phone
# printed. That report was of version 4 and had nothing about sleep: the
# files about sleep in this copy, and its logs, are made up.
#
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
	"${root}/sys/kernel/dmabuf/buffers/13" "${root}/sys/kernel/dmabuf/buffers/14" \
	"${root}/sys/kernel/debug/cma/cma-reserved" "${root}/proc/dma_heap" \
	"${root}/data/system" "${root}/sys/kernel/dmabuf/buffers/15" \
	"${root}/sys/power/suspend_stats" "${root}/sys/kernel/wakeup_reasons"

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
# The phone was awake for 10.8 of its 21.5 hours: that is what the clock of
# the kernel shows, in the third line of a list of all timers. 2160000
# processes and threads are 200000 for each hour awake.
cat > "${root}/proc/timer_list" <<'END'
Timer List Version: v0.9
HRTIMER_MAX_CLOCK_BASES: 8
now at 38880000000000 nsecs

cpu: 0
 clock 0:
  .base:       0000000000000000
  .index:      0
  .resolution: 1 nsecs
  .get_time:   ktime_get
  .offset:     0 nsecs
active timers:
 #0: <0000000000000000>, tick_sched_timer, S:01
 # expires at 38880004000000-38880004000000 nsecs [in 4000000 to 4000000 nsecs]
END
# The processors count a little less, 10.5 hours: the second one has 3780000
# hundredths of a second in its first eight states. The two numbers behind
# them are part of the first two and do not count. The other two processors
# were switched off for a while. The report takes the clock.
cat > "${root}/proc/stat" <<'END'
cpu  3000000 40000 1500000 4610000 70000 20000 20000 0 111 222
cpu0 1000000 10000 500000 1500000 20000 5000 5000 0 0 0
cpu1 1200000 20000 600000 1910000 30000 10000 10000 0 111 222
cpu2 800000 10000 400000 1200000 20000 5000 5000 0 0 0
END
# The line with the count of every interrupt has more than a thousand
# numbers on a phone.
awk 'BEGIN { printf "intr 123456789"; for (i = 0; i < 1500; i++) printf " %d", i % 7; printf "\n" }' \
	>> "${root}/proc/stat"
cat >> "${root}/proc/stat" <<'END'
ctxt 987654321
btime 1796000000
processes 2160000
procs_running 3
procs_blocked 0
softirq 1000 0 0 0
END
# The packages by user id: two that share one, and one of the system.
cat > "${root}/data/system/packages.list" <<'END'
com.example.app 10123 0 /data/user/0/com.example.app default:targetSdkVersion=34 none 0 0 1 @null
com.example.two 10124 0 /data/user/0/com.example.two default:targetSdkVersion=34 none 0 0 1 @null
com.example.shared.one 10125 0 /data/user/0/com.example.shared.one platform:privapp:targetSdkVersion=34 none 0 0 1 @system
com.example.shared.two 10125 0 /data/user/0/com.example.shared.two platform:privapp:targetSdkVersion=34 none 0 0 1 @system
com.android.settings 1000 0 /data/user/0/com.android.settings platform:privapp:targetSdkVersion=36 none 0 0 1 @system
END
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
pgpgin 226492416
pgpgout 44092784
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
# Five graphics buffers of three kinds, the last one small. The directory of
# each is named by its number, which the programs that have it open show in
# their fdinfo.
echo 8388608 > "${root}/sys/kernel/dmabuf/buffers/11/size"
echo mtk_mm > "${root}/sys/kernel/dmabuf/buffers/11/exporter_name"
echo 4194304 > "${root}/sys/kernel/dmabuf/buffers/12/size"
echo system > "${root}/sys/kernel/dmabuf/buffers/12/exporter_name"
echo 4194304 > "${root}/sys/kernel/dmabuf/buffers/13/size"
echo system > "${root}/sys/kernel/dmabuf/buffers/13/exporter_name"
echo 8388608 > "${root}/sys/kernel/dmabuf/buffers/14/size"
echo mtk_mm > "${root}/sys/kernel/dmabuf/buffers/14/exporter_name"
echo 65536 > "${root}/sys/kernel/dmabuf/buffers/15/size"
echo system > "${root}/sys/kernel/dmabuf/buffers/15/exporter_name"
# What the module of MediaTek prints: for each program the kB it holds,
# then the sums. The buffer that no program holds is the fourth MB here.
cat > "${root}/proc/dma_heap/stats" <<'END'
PID     PSS(KB)   RSS(KB)
1000    8192      12288
2000    12288     16384
-----EGL memtrack data end
--sum: userspace_pss:20480 KB rss:28672 KB
--sum: kernel rss: 4096 KB

pid table:
	pid:1000   name:system_server
	pid:2000   name:ndroid.systemui
END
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
# Sleep: 41 times asleep, 1234 tries that failed, at two of the steps. The
# reason of the last one has no newline at its end, as the kernel prints it.
for f in failed_freeze failed_prepare failed_suspend_late failed_resume \
	failed_resume_early failed_resume_noirq; do
	echo 0 > "${root}/sys/power/suspend_stats/${f}"
done
echo 41 > "${root}/sys/power/suspend_stats/success"
echo 1234 > "${root}/sys/power/suspend_stats/fail"
echo 1200 > "${root}/sys/power/suspend_stats/failed_suspend"
echo 34 > "${root}/sys/power/suspend_stats/failed_suspend_noirq"
echo "11201000.usb0" > "${root}/sys/power/suspend_stats/last_failed_dev"
echo "-16" > "${root}/sys/power/suspend_stats/last_failed_errno"
echo "suspend" > "${root}/sys/power/suspend_stats/last_failed_step"
printf 'Abort: Pending Wakeup Sources: gauge coulomb wakelock event4 ' \
	> "${root}/sys/kernel/wakeup_reasons/last_resume_reason"
echo "0.512345678 310.270000000" > "${root}/sys/kernel/wakeup_reasons/last_suspend_time"
# $1: number, $2: name, $3: ms held since boot, $4: times, $5: ms held now
wakeup_source() {
	mkdir -p "${root}/sys/class/wakeup/wakeup$1"
	echo "$2" > "${root}/sys/class/wakeup/wakeup$1/name"
	echo "$3" > "${root}/sys/class/wakeup/wakeup$1/total_time_ms"
	echo "$4" > "${root}/sys/class/wakeup/wakeup$1/active_count"
	echo "$5" > "${root}/sys/class/wakeup/wakeup$1/active_time_ms"
	echo "$3" > "${root}/sys/class/wakeup/wakeup$1/prevent_suspend_time_ms"
}
# Seven: two that are held now, two with one name, one with spaces and one
# with colons in its name, and one that was never held.
wakeup_source 0 alarmtimer 3600000 500 0
wakeup_source 1 "gauge coulomb wakelock" 36000000 81234 512345
wakeup_source 2 event4 720000 7 0
wakeup_source 3 event4 1800000 9 3400
wakeup_source 4 unused_lock 0 0 0
wakeup_source 5 mmc1:0001:2 108000 3 0
wakeup_source 12 NETLINK 5400000 4000 0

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
# Its part of the pages it shares with others.
cat > "${root}/proc/1000/smaps_rollup" <<'END'
5500000000-7fff00000000 ---p 00000000 00:00 0                            [rollup]
Rss:              300000 kB
Pss:              250000 kB
Pss_Anon:         200000 kB
Pss_File:          45000 kB
Pss_Shmem:          5000 kB
Shared_Clean:      60000 kB
Swap:             400000 kB
SwapPss:          380000 kB
Locked:                0 kB
END
# $1: pid, $2: number of the open file, $3: number of the buffer, $4: its
# size, $5: who made it, $6: the name of the buffer, where it has one. As
# the kernel prints an open graphics buffer.
fdinfo_buffer() {
	mkdir -p "${root}/proc/$1/fdinfo"
	printf 'pos:\t0\nflags:\t02000002\nmnt_id:\t9\nino:\t%s\nsize:\t%s\ncount:\t3\nexp_name:\t%s\n' \
		"$3" "$4" "$5" > "${root}/proc/$1/fdinfo/$2"
	[ $# -lt 6 ] || printf 'name:\t%s\n' "$6" >> "${root}/proc/$1/fdinfo/$2"
}
# The first program has the first buffer open twice, the second once and
# the small one, and a file that is no buffer but has the number of the
# third, and a name. The first buffer has the name of a window, with a
# number that differs from window to window, and the kernel has kept 32
# characters of it. The second has a name with two numbers and spaces, the
# small one an empty name.
fdinfo_buffer 1000 5 11 8388608 mtk_mm "VRI[StatusBar]#2(BLAST Consumer)"
fdinfo_buffer 1000 6 11 8388608 mtk_mm "VRI[StatusBar]#2(BLAST Consumer)"
fdinfo_buffer 1000 7 12 4194304 system "Wallpaper 2 of 3"
fdinfo_buffer 1000 9 15 65536 system ""
printf 'pos:\t0\nflags:\t0100002\nmnt_id:\t30\nino:\t13\nname:\tno buffer\n' > "${root}/proc/1000/fdinfo/8"
# A name with the letter n, and an argument after it: version 2 gave the
# zero byte to tr as "\0\n", which the tr of toybox reads as the byte 5 and
# the letter n, and the phone showed "com.a" for this program.
process 2000 ndroid.systemui "$(printf 'VmRSS:\t  100000 kB\nVmSwap:\t   50000 kB\n')"
printf 'com.android.systemui\0--nice-name\0' > "${root}/proc/2000/cmdline"
echo 905 > "${root}/proc/2000/oom_score_adj"
# The second program has the first and the fourth buffer, which is for
# another window of the same name: its number has one digit more, and the
# name one character less at its end. Nobody has the third. And it has one
# that was made after the list of buffers was read: that one is in no count.
fdinfo_buffer 2000 3 11 8388608 mtk_mm "VRI[StatusBar]#2(BLAST Consumer)"
fdinfo_buffer 2000 4 14 8388608 mtk_mm "VRI[StatusBar]#17(BLAST Consumer"
fdinfo_buffer 2000 5 99 33554432 mtk_mm "late"
# A thread of the kernel has no memory of its own and is not listed.
process 3000 "kworker/0:1" ""
# A program that ended while the report was made: its numbers were read,
# and then nothing else of it is there.
mkdir -p "${root}/proc/4000"
printf 'Name:\tgone\nPid:\t4000\nVmRSS:\t   60000 kB\nVmSwap:\t   40000 kB\n' > "${root}/proc/4000/status"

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
# Eleven lines of the list, of which the report leaves out the smallest,
# and all of its sums.
cat > "${root2}/proc/memsize/reserved" <<'END'
v2
0x000000000-0x000000000 0x00001000 (       4 KB ) xxxxx unusable dramc-rk1
0x000000000-0x000000000 0x2a000000 (  688128 KB ) xxxxx reusable ssmr-reserved-cma_memory
0x000000000-0x000000000 0x00e10000 (   14400 KB ) xxxxx unusable framebuffer
0x000000000-0x000000000 0x00100000 (    1024 KB ) xxxxx unusable platform-debug_dfdmcu_dump
0x000000000-0x000000000 0x04000000 (   65536 KB ) xxxxx reusable dma_cma
0x000000000-0x000000000 0x00e00000 (   14336 KB ) xxxxx unusable md_mem_usage
0x000000000-0x000000000 0x03070000 (   49600 KB ) xxxxx unusable md_mem_usage
0x000000000-0x000000000 0x01300000 (   19456 KB ) xxxxx unusable RKP_NS
0x000000000-0x000000000 0x02200000 (   34816 KB ) xxxxx unusable gz
0x000000000-0x000000000 0x00900000 (    9216 KB ) xxxxx unusable tee-secmem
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
# Not from that report: the file about the last sleep of a phone that has
# not slept yet. It is empty.
mkdir -p "${root2}/sys/kernel/wakeup_reasons"
: > "${root2}/sys/kernel/wakeup_reasons/last_resume_reason"

# The third copy: the phone after 41.6 hours, when it stuttered.
root3="${tmp}/phone3"
mkdir -p "${root3}/proc/pressure" "${root3}/proc/sys/kernel" "${root3}/sys/block/zram0"
echo "5.10.233-android12-9-HeliosKernel" > "${root3}/proc/sys/kernel/osrelease"
# 523006 waits were 12561 per hour. There is no /proc/stat in this copy, as
# there was none in that report: what happened in an hour is for an hour of
# uptime.
echo "149894.00 300000.00" > "${root3}/proc/uptime"
cat > "${root3}/proc/meminfo" <<'END'
MemTotal:        3674388 kB
MemFree:          125208 kB
MemAvailable:     963660 kB
Buffers:            1776 kB
Cached:           990280 kB
SwapCached:        21940 kB
Active:           628472 kB
Inactive:        1151204 kB
Active(anon):     207476 kB
Inactive(anon):   609548 kB
Active(file):     420996 kB
Inactive(file):   541656 kB
Unevictable:        4700 kB
Mlocked:            4700 kB
SwapTotal:       3670012 kB
SwapFree:        1894844 kB
Dirty:               352 kB
Writeback:             0 kB
AnonPages:        788076 kB
Mapped:           556004 kB
Shmem:             28664 kB
KReclaimable:     115652 kB
Slab:             391328 kB
SReclaimable:     106716 kB
SUnreclaim:       284612 kB
KernelStack:       57472 kB
ShadowCallStack:   14408 kB
PageTables:        99120 kB
NFS_Unstable:          0 kB
Bounce:                0 kB
WritebackTmp:          0 kB
CommitLimit:     5507204 kB
Committed_AS:   129997932 kB
VmallocTotal:   263061440 kB
VmallocUsed:      231800 kB
VmallocChunk:          0 kB
Percpu:             6080 kB
AnonHugePages:         0 kB
ShmemHugePages:        0 kB
ShmemPmdMapped:        0 kB
FileHugePages:         0 kB
FilePmdMapped:         0 kB
CmaTotal:         753664 kB
CmaFree:           23988 kB
System:           504140 kB
DmaHeapPool:        8816 kB
zram0:            363976 kB
END
cat > "${root3}/proc/vmstat" <<'END'
nr_free_pages 26926
nr_page_table_pages 24756
nr_zspages 91085
nr_free_cma 3770
nr_inactive_anon 156428
nr_active_anon 51744
nr_inactive_file 135049
nr_active_file 105182
nr_unevictable 1175
nr_slab_reclaimable 26676
nr_slab_unreclaimable 71177
nr_isolated_anon 0
nr_isolated_file 0
workingset_nodes 20318
workingset_refault_anon 55350725
workingset_refault_file 100327265
workingset_activate_anon 26805158
workingset_activate_file 32361433
workingset_restore_anon 8877814
workingset_restore_file 15843480
workingset_nodereclaim 626
nr_mapped 138667
nr_file_pages 253054
nr_dirty 35
nr_writeback 0
nr_writeback_temp 0
nr_shmem 7127
nr_shmem_hugepages 0
nr_shmem_pmdmapped 0
nr_kernel_stack 57440
nr_dirty_threshold 25600
nr_dirty_background_threshold 6400
pgpgin 539721591
pgpgout 44092784
pswpin 55350984
pswpout 81358870
allocstall_dma32 0
allocstall_normal 171660
allocstall_movable 351346
pgskip_dma32 0
pgskip_normal 0
pgskip_movable 0
pgactivate 108218841
pgdeactivate 132330276
pglazyfree 1296101
pgfault 172880181
pgmajfault 62011652
pglazyfreed 986846
pgrefill 166049695
pgsteal_kswapd 190832668
pgsteal_direct 26878139
pgscan_kswapd 449050652
pgscan_direct 36025615
pgscan_direct_throttle 0
pgscan_anon 306971599
pgscan_file 178104668
pgsteal_anon 82463384
pgsteal_file 135247423
slabs_scanned 106548386
kswapd_inodesteal 12145691
kswapd_low_wmark_hit_quickly 47788
kswapd_high_wmark_hit_quickly 7527
pageoutrun 82175
drop_pagecache 26
drop_slab 2
oom_kill 5
pgmigrate_success 3547610
pgmigrate_fail 23641
compact_migrate_scanned 31591860
compact_free_scanned 193280276
compact_isolated 7176005
compact_stall 29977
compact_fail 25627
compact_success 4350
compact_daemon_wake 8860
compact_daemon_migrate_scanned 19826678
compact_daemon_free_scanned 189834414
cma_alloc_success 69
cma_alloc_fail 0
swap_ra 0
swap_ra_hit 7937
END
cat > "${root3}/proc/pressure/memory" <<'END'
some avg10=2.54 avg60=6.63 avg300=5.53 total=1705394382
full avg10=1.44 avg60=3.79 avg300=3.34 total=1054032275
END
printf 'Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/block/zram0                        partition\t3670012\t\t1784960\t\t0\n' \
	> "${root3}/proc/swaps"
echo "1827069952 354706738 373420032        0 661889024    32928  3177299     4656" \
	> "${root3}/sys/block/zram0/mm_stat"
echo "       0        0        0        0        0        0        0        0        0        0        0        0        0        0        0        0        0" \
	> "${root3}/sys/block/zram0/bd_stat"
echo 3758096384 > "${root3}/sys/block/zram0/disksize"
echo "lzo lzo-rle lz4 [zstd] " > "${root3}/sys/block/zram0/comp_algorithm"
echo "none" > "${root3}/sys/block/zram0/backing_dev"
# Not from that report: a list of timers whose first lines do not have the
# clock, as another kernel could print it.
printf 'Timer List Version: v1.0\ncpu: 0\n clock 0:\n  .base: 0\nnow at 5 nsecs\n' > "${root3}/proc/timer_list"

# The fourth copy: the phone after 46.5 hours.
root4="${tmp}/phone4"
mkdir -p "${root4}/proc/pressure" "${root4}/proc/sys/kernel" "${root4}/sys/block/zram0" \
	"${root4}/sys/power/suspend_stats" "${root4}/sys/kernel/wakeup_reasons"
echo "5.10.233-android12-9-HeliosKernel" > "${root4}/proc/sys/kernel/osrelease"
echo "167400.00 900000.00" > "${root4}/proc/uptime"
# The first processor has 16695300 hundredths of a second in its first eight
# states, 46.4 hours: with them 999083 processes and threads are 21543 for
# each hour awake and 838422 waits are 18079, as the phone printed. The
# second processor was switched off again and again. There is no clock of
# the kernel in this copy.
cat > "${root4}/proc/stat" <<'END'
cpu  3000000 150000 2200000 17895300 210000 40000 30000 0 0 0
cpu0 2000000 100000 1500000 12895300 150000 30000 20000 0 0 0
cpu1 1000000 50000 700000 5000000 60000 10000 10000 0 0 0
intr 123456789 1 2 3
ctxt 987654321
btime 1798300000
processes 999083
procs_running 2
procs_blocked 0
END
cat > "${root4}/proc/meminfo" <<'END'
MemTotal:        3674388 kB
MemFree:           24588 kB
MemAvailable:     550656 kB
Buffers:            1744 kB
Cached:           687704 kB
SwapCached:        21936 kB
Active:           699752 kB
Inactive:        1055036 kB
Active(anon):     374312 kB
Inactive(anon):   727064 kB
Active(file):     325440 kB
Inactive(file):   327972 kB
Unevictable:        4700 kB
Mlocked:            4700 kB
SwapTotal:       3670012 kB
SwapFree:        2051452 kB
Dirty:                72 kB
Writeback:             0 kB
AnonPages:       1067588 kB
Mapped:           457876 kB
Shmem:             35764 kB
KReclaimable:     109368 kB
Slab:             402020 kB
SReclaimable:     109184 kB
SUnreclaim:       292836 kB
KernelStack:       57360 kB
ShadowCallStack:   14404 kB
PageTables:        99792 kB
NFS_Unstable:          0 kB
Bounce:                0 kB
WritebackTmp:          0 kB
CommitLimit:     5507204 kB
Committed_AS:   134164816 kB
VmallocTotal:   263061440 kB
VmallocUsed:      231788 kB
VmallocChunk:          0 kB
Percpu:             6080 kB
AnonHugePages:         0 kB
ShmemHugePages:        0 kB
ShmemPmdMapped:        0 kB
FileHugePages:         0 kB
FilePmdMapped:         0 kB
CmaTotal:         753664 kB
CmaFree:            4836 kB
System:           629760 kB
DmaHeapPool:           0 kB
zram0:            315380 kB
END
cat > "${root4}/proc/vmstat" <<'END'
nr_free_pages 28386
nr_page_table_pages 25830
nr_zspages 80540
nr_free_cma 1686
nr_inactive_anon 173264
nr_active_anon 86202
nr_inactive_file 73896
nr_active_file 79850
nr_unevictable 1175
nr_slab_reclaimable 28937
nr_slab_unreclaimable 73246
nr_isolated_anon 0
nr_isolated_file 0
workingset_nodes 14995
workingset_refault_anon 76841880
workingset_refault_file 128903482
workingset_activate_anon 36278985
workingset_activate_file 42697001
workingset_restore_anon 12556760
workingset_restore_file 21351415
workingset_nodereclaim 626
nr_mapped 110241
nr_file_pages 168057
nr_dirty 11
nr_writeback 0
nr_writeback_temp 0
nr_shmem 8924
nr_shmem_hugepages 0
nr_shmem_pmdmapped 0
nr_kernel_stack 58144
nr_dirty_threshold 25600
nr_dirty_background_threshold 6400
pgpgin 676385802
pgpgout 50476480
pswpin 76842404
pswpout 107957241
allocstall_dma32 0
allocstall_normal 279950
allocstall_movable 558472
pgskip_dma32 0
pgskip_normal 0
pgskip_movable 0
pgactivate 147901228
pgdeactivate 180994106
pglazyfree 1585878
pgfault 222990591
pgmajfault 85572637
pglazyfreed 1205288
pgrefill 228085961
pgsteal_kswapd 237602749
pgsteal_direct 42550398
pgscan_kswapd 574974667
pgscan_direct 59860337
pgscan_direct_throttle 0
pgscan_anon 410035629
pgscan_file 224799375
pgsteal_anon 109525231
pgsteal_file 170627916
slabs_scanned 135718650
kswapd_inodesteal 14835575
kswapd_low_wmark_hit_quickly 57314
kswapd_high_wmark_hit_quickly 9895
pageoutrun 100416
drop_pagecache 32
drop_slab 2
oom_kill 6
pgmigrate_success 4240423
pgmigrate_fail 28677
compact_migrate_scanned 38915525
compact_free_scanned 227856149
compact_isolated 8572615
compact_stall 43817
compact_fail 38545
compact_success 5272
compact_daemon_wake 10976
compact_daemon_migrate_scanned 24655017
compact_daemon_free_scanned 220954378
cma_alloc_success 69
cma_alloc_fail 0
swap_ra 0
swap_ra_hit 9741
END
cat > "${root4}/proc/pressure/memory" <<'END'
some avg10=0.00 avg60=0.06 avg300=0.72 total=2467542082
full avg10=0.00 avg60=0.04 avg300=0.46 total=1468087662
END
printf 'Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/block/zram0                        partition\t3670012\t\t1646872\t\t0\n' \
	> "${root4}/proc/swaps"
echo "1685516288 313997053 329891840        0 748527616    34586  4871641     4270" \
	> "${root4}/sys/block/zram0/mm_stat"
echo "       0        0        0        0        0        0        0        0        0        0        0        0        0        0        0        0        0" \
	> "${root4}/sys/block/zram0/bd_stat"
echo 3758096384 > "${root4}/sys/block/zram0/disksize"
echo "lzo lzo-rle lz4 [zstd] " > "${root4}/sys/block/zram0/comp_algorithm"
echo "none" > "${root4}/sys/block/zram0/backing_dev"
# Made up: a phone that sleeps. Seven times asleep and no try that failed,
# two interrupts that ended the last sleep, no list of wakeup sources.
for f in fail failed_freeze failed_prepare failed_suspend failed_suspend_late \
	failed_suspend_noirq failed_resume failed_resume_early failed_resume_noirq \
	last_failed_errno; do
	echo 0 > "${root4}/sys/power/suspend_stats/${f}"
done
echo 7 > "${root4}/sys/power/suspend_stats/success"
echo "" > "${root4}/sys/power/suspend_stats/last_failed_dev"
echo "" > "${root4}/sys/power/suspend_stats/last_failed_step"
printf '193 mt6358-irq\n307 alarm-rtc\n' > "${root4}/sys/kernel/wakeup_reasons/last_resume_reason"
echo "0.431000000 1820.000000000" > "${root4}/sys/kernel/wakeup_reasons/last_suspend_time"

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
"")
	echo "[persist.vendor.camera3.pipeline.bufnum.min.low_ram.imgo]: [6]"
	echo "[ro.config.low_ram]: [false]"
	echo "[ro.lmk.swap_free_low_percentage]: [20]"
	echo "[ro.unrelated]: [1]"
	echo "[sys.lmk.slmk_16up_swap_used_threshold_kb]: [1966080]"
	;;
esac
END
# The event log: ten kills. Behind the first six numbers are numbers of
# /proc/meminfo; the size of the swap of this copy is among them, with the
# free swap after it, but for the last kill. The fourth and the ninth are
# isolated processes, the fifth is of the system, the sixth has a user id
# that two packages share and a reason without a name, the seventh belongs
# to a second user of the phone and to a package that is not in the list.
# And six processes that Android started, four of them of one package, three
# of these for one service; the first of these entries is the oldest of the
# event log. The first kill and the first start are of the evening before
# the others.
# The log of lmkd: three kills, two of them for one reason, a line about a
# reaped process and one that is neither.
cat > "${bin}/logcat" <<'END'
#!/bin/sh
kills() {
	echo "12-09 23:50:00.100   517   517 I killinfo: [3001,10123,905,850,102400,3,3743952,80000,8388604,4194302,1,2]"
	echo "12-10 09:50:05.200   517   517 I killinfo: [3002,10124,915,850,51200,3,3743952,80000,8388604,4110416,1,2]"
	echo "12-10 09:51:00.300   517   517 I killinfo: [3003,10123,905,850,204800,3,3743952,80000,8388604,4026530,1,2]"
	echo "12-10 09:52:00.400   517   517 I killinfo: [3004,90001,701,251,307200,2,3743952,70000,8388604,3942644,1,2]"
	echo "12-10 09:53:00.500   517   517 I killinfo: [3005,1000,905,850,76800,3,3743952,80000,8388604,3858758,1,2]"
	echo "12-10 09:54:00.600   517   517 I killinfo: [3006,10125,925,850,70000,12,3743952,80000,8388604,3774872,1,2]"
	echo "12-10 09:55:00.700   517   517 I killinfo: [3007,1010126,900,850,65536,3,3743952,80000,8388604,3690986,1,2]"
	echo "12-10 09:56:00.800   517   517 I killinfo: [3008,10123,905,850,40960,3,3743952,80000,8388604,3607100,1,2]"
	echo "12-10 09:57:00.900   517   517 I killinfo: [3009,90002,701,251,153600,2,3743952,80000,8388604,3523214,1,2]"
	echo "12-10 09:58:01.000   517   517 I killinfo: [3010,10124,915,850,25600,3,250000,838860]"
}
starts() {
	echo "12-09 23:30:15.250  1000  1100 I am_proc_start: [0,3000,10123,com.example.app,activity,{com.example.app/.Main}]"
	echo "12-10 08:00:00.000  1000  1100 I am_proc_start: [0,3100,10124,com.example.two,content provider,{com.example.two/.Provider}]"
	echo "12-10 09:49:00.000  1000  1100 I am_proc_start: [0,3001,10123,com.example.app,service,{com.example.app/.Push}]"
	echo "12-10 09:50:30.000  1000  1100 I am_proc_start: [0,3003,10123,com.example.app,service,{com.example.app/.Push}]"
	echo "12-10 09:55:30.000  1000  1100 I am_proc_start: [10,3007,1010126,com.example.work:remote,broadcast,{com.example.work/.Receiver}]"
	echo "12-10 09:55:40.000  1000  1100 I am_proc_start: [0,3008,10123,com.example.app,service,{com.example.app/.Push}]"
}
case " $* " in
*" events "*)
	echo "--------- beginning of events"
	case " $* " in
	*" -s killinfo "*) kills ;;
	*" -s am_proc_start "*) starts ;;
	*) starts; kills ;;
	esac
	;;
*)
	echo "--------- beginning of main"
	echo "12-10 09:58:00.000   517   517 I lowmemorykiller: Kill 'com.example.app' (2000), uid 10123, oom_score_adj 905 to free 150000kB rss, 50000kB swap; reason: low watermark is breached and swap is low (300000kB < 838860kB)"
	echo "12-10 09:59:00.000   517   517 I lowmemorykiller: Kill 'com.example.two' (2001), uid 10124, oom_score_adj 915 to free 90000kB rss, 40000kB swap; reason: low watermark is breached and swap is low (280000kB < 838860kB)"
	echo "12-10 10:00:00.000   517   517 I lowmemorykiller: Kill 'com.example.three' (2002), uid 10125, oom_score_adj 925 to free 70000kB rss, 30000kB swap; reason: device is low on swap (250000kB < 838860kB) and thrashing (45%)"
	echo "12-10 10:00:00.500   517   525 I lowmemorykiller: Process 2002 was reaped in 68ms"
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
echo "[  200.0] PM: suspend entry (deep)"
echo "[  200.5] PM: Pending Wakeup Sources: gauge coulomb wakelock "
echo "[  200.6] PM: Some devices failed to suspend, or early wake event detected"
echo "[  200.7] PM: suspend exit"
echo "[  300.0] PM: suspend entry (deep)"
echo "[  300.1] Freezing of tasks aborted after 0.002 seconds"
echo "[  300.2] PM: Last active Wakeup Source: alarmtimer"
echo "[  300.3] PM: Device 11201000.usb0 failed to suspend: error -16"
echo "[  300.4] PM: suspend exit"
END
# What Android prints about power, with the two lists the report takes: each
# starts with its size and ends with an empty line.
cat > "${bin}/dumpsys" <<'END'
#!/bin/sh
# The table of the service that sends the kernel to sleep: Android's own
# blockers, one of another program, and a wakeup source of the kernel that
# the report has already.
if [ "${1:-}" = "suspend_control_internal" ]; then
	echo "----- Suspend Stats -----"
	echo "success: 41"
	echo
	echo " | NAME                          | PID  | TYPE   | STATUS   | ACTIVE COUNT | TOTAL TIME  | MAX TIME   |"
	echo " | PowerManagerService.WakeLocks | 1000 | Native | Active   |        81234 |  36000000ms |   512345ms |"
	echo " | alarmtimer                    | ---- | Kernel | Inactive |          500 |   3600000ms |     1000ms |"
	echo " | PowerManagerService.Display   | 1000 | Native | Inactive |          150 |  14400000ms |  3600000ms |"
	echo " | radio-interface               |  900 | Native | Inactive |         9000 |    180000ms |      400ms |"
	exit 0
fi
[ "${1:-}" = "power" ] || exit 0
echo "POWER MANAGER (dumpsys power)"
echo
echo "Power Manager State:"
echo "  mDirty=0x0"
echo "  mWakefulness=Awake"
echo "  mIsPowered=true"
echo "  mPlugType=2"
echo "  mBatteryLevel=77"
echo "  mStayOn=true"
echo "  mStayOnWhilePluggedInSetting=7"
echo
echo "Wake Locks: size=2"
echo "  PARTIAL_WAKE_LOCK              'AudioMix' ACQ=-5h12m3s456ms (uid=1041 pid=700 ws=WorkSource{10123 com.example.app})"
echo "  PARTIAL_WAKE_LOCK              '*job*/com.example.two/.Sync' ACQ=-1s272ms (uid=1000 pid=1000 ws=WorkSource{10124})"
echo
echo "Suspend Blockers: size=3"
echo "  PowerManagerService.WakeLocks: ref count=1"
echo "  PowerManagerService.Display: ref count=1"
echo "  PowerManagerService.Broadcasts: ref count=0"
echo
echo "Display Power: state=ON"
END
chmod +x "${bin}/getprop" "${bin}/logcat" "${bin}/dmesg" "${bin}/dumpsys"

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
# An output about power without the two lists.
cat > "${quiet}/dumpsys" <<'END'
#!/bin/sh
[ "${1:-}" = "power" ] || exit 0
echo "POWER MANAGER (dumpsys power)"
echo
echo "Power Manager State:"
echo "  mWakefulness=Asleep"
END
chmod +x "${quiet}/logcat" "${quiet}/dmesg" "${quiet}/dumpsys"

# For the third copy: the properties about swap, the last lines of lmkd and
# the last kills of the event log as the phone had them.
slow="${tmp}/slow"
mkdir -p "${slow}"
cat > "${slow}/getprop" <<'END'
#!/bin/sh
case "${1:-}" in
ro.product.model) echo "SM-A075F" ;;
ro.build.display.id) echo "TEST.A075FXXU1AYG5" ;;
ro.build.version.release) echo "15" ;;
ro.boot.bootloader) echo "A075FXXU1AYG5" ;;
ro.vendor.build.version.incremental) echo "A075FXXU1AYG5" ;;
persist.sys.zram.ram_expand_size) echo "0" ;;
"")
	echo "[ro.lmk.swap_free_low_percentage]: [20]"
	echo "[ro.lmk.swap_util_max]: [90]"
	echo "[ro.lmk.thrashing_limit]: [30]"
	echo "[ro.slmk.2nd.swap_free_low_percentage]: [35]"
	echo "[ro.slmk.swap_free_low_percentage]: [25]"
	echo "[sys.lmk.slmk_16up_swap_free_low_percentage]: [53]"
	echo "[sys.lmk.slmk_16up_swap_used_threshold_kb]: [1966080]"
	;;
esac
END
cat > "${slow}/logcat" <<'END'
#!/bin/sh
case " $* " in
*" -s am_proc_start "*)
	echo "--------- beginning of events"
	;;
*" events "*)
	echo "--------- beginning of events"
	echo "12-28 18:31:16.246   518   518 I killinfo: [27910,1000,905,850,77972,3,3674388,80108,728640,778416,19864,1548,26960,4700,0,0,0,0,3670012,1864288,242772,748708,356176,395252,158260,106996,284700,56400,97816,0,0,0,3072,236,32,18,0,38248,0,0,0,7.520000,4.860000,2.330000,1.300000,7.940000,97,1,0,1,0,0]"
	echo "12-28 18:31:19.797   518   518 I killinfo: [28171,10280,905,850,72500,3,3674388,43360,798208,792904,19676,1416,27564,4700,0,0,0,0,3670012,1854488,235176,797400,364108,401004,107760,107580,284920,57120,101528,0,0,0,6616,0,1696,0,0,40628,0,0,1,9.060000,5.310000,2.930000,1.310000,11.540000,43,1,0,1,0,0]"
	echo "12-28 18:31:20.418   518   518 I killinfo: [27912,10182,900,850,275144,3,3674388,70676,776360,830700,19856,1532,27852,4700,0,0,0,0,3670012,1855776,236664,714364,385660,417308,169484,106700,284840,57008,100720,0,0,0,5008,620,12,50,0,32824,0,5,5,9.060000,5.310000,2.930000,1.310000,11.540000,97,1,0,2,0,0]"
	echo "12-28 18:31:21.526   518   518 I killinfo: [27539,90000,701,251,238140,3,3674388,68856,786916,864800,20448,1544,32088,4700,0,0,0,0,3670012,1837576,280800,664752,409268,423544,134548,106788,285028,57072,101812,0,0,0,292,0,0,0,0,33756,0,2,4,8.690000,4.890000,3.120000,1.440000,12.710000,97,2,0,0,0,0]"
	;;
*)
	echo "--------- beginning of main"
	echo "12-28 18:30:40.641   518   525 I lowmemorykiller: Process 26768 was reaped in 68ms"
	echo "12-28 18:30:42.150   518   526 I lowmemorykiller: Process 27553 was reaped in 32ms"
	echo "12-28 18:31:05.746   518   525 I lowmemorykiller: Process 25692 was reaped in 16ms"
	echo "12-28 18:31:10.938   518   526 I lowmemorykiller: Process 25721 was reaped in 12ms"
	echo "12-28 18:31:10.993   518   525 I lowmemorykiller: Process 26828 was reaped in 44ms"
	echo "12-28 18:31:15.103   518   526 I lowmemorykiller: Process 27916 was reaped in 20ms"
	echo "12-28 18:31:16.230   518   525 I lowmemorykiller: Process 27960 was reaped in 16ms"
	echo "12-28 18:31:19.808   518   525 I lowmemorykiller: Process 28171 was reaped in 12ms"
	echo "12-28 18:31:20.447   518   525 I lowmemorykiller: Process 27912 was reaped in 28ms"
	echo "12-28 18:31:21.565   518   525 I lowmemorykiller: Process 27539 was reaped in 40ms"
	;;
esac
END
cp "${quiet}/dmesg" "${slow}/"
chmod +x "${slow}/getprop" "${slow}/logcat"

# For the fourth copy, made up in the layout of that phone: two kills a month
# and ten seconds apart, the second for the reason 100 that the phone showed;
# one process that was started; and an Android that holds no wake lock.
late="${tmp}/late"
mkdir -p "${late}"
cp "${slow}/getprop" "${quiet}/dmesg" "${late}/"
cat > "${late}/logcat" <<'END'
#!/bin/sh
kills() {
	echo "11-30 23:59:50.120   518   518 I killinfo: [18885,10157,965,850,67584,3,3674388,80108,728640,778416,19864,1548,26960,4700,0,0,0,0,3670012,1945106,242772,748708,356176,395252,158260,106996,284700,56400,97816,0,0,0,3072,236,32,18,0,38248,0,0,0,7.520000,4.860000,2.330000,1.300000,7.940000,97,1,0,1,0,0]"
	echo "12-31 00:00:00.480   518   518 I killinfo: [18760,10203,955,850,100352,100,3674388,43360,798208,792904,19676,1416,27564,4700,0,0,0,0,3670012,1908406,235176,797400,364108,401004,107760,107580,284920,57120,101528,0,0,0,6616,0,1696,0,0,40628,0,0,1,9.060000,5.310000,2.930000,1.310000,11.540000,43,1,0,1,0,0]"
}
starts() {
	echo "11-30 23:59:40.000  2012  2100 I am_proc_start: [0,18760,10203,com.example.late,service,{com.example.late/.Sync}]"
}
case " $* " in
*" events "*)
	echo "--------- beginning of events"
	case " $* " in
	*" -s killinfo "*) kills ;;
	*" -s am_proc_start "*) starts ;;
	*) starts; kills ;;
	esac
	;;
*)
	echo "--------- beginning of main"
	echo "11-30 23:59:50.140   518   525 I lowmemorykiller: Process 18885 was reaped in 16ms"
	echo "12-31 00:00:00.500   518   526 I lowmemorykiller: Process 18760 was reaped in 24ms"
	;;
esac
END
cat > "${late}/dumpsys" <<'END'
#!/bin/sh
[ "${1:-}" = "power" ] || exit 0
echo "POWER MANAGER (dumpsys power)"
echo
echo "Wake Locks: size=0"
echo
echo "Suspend Blockers: size=2"
echo "  PowerManagerService.WakeLocks: ref count=0"
echo "  PowerManagerService.Display: ref count=1"
echo
echo "Display Power: state=ON"
END
chmod +x "${late}/logcat" "${late}/dumpsys"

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

# $1: what is checked, $2: the report, $3: a line, $4: a line that must
# come after it
expect_order() {
	first=$(grep -n -x -F -e "$3" "$2" | head -n 1 | cut -d: -f1)
	second=$(grep -n -x -F -e "$4" "$2" | head -n 1 | cut -d: -f1)
	if [ -n "${first}" ] && [ -n "${second}" ] && [ "${first}" -lt "${second}" ]; then
		echo "PASS  $1"
	else
		echo "FAIL  $1: \"$3\" is not in front of \"$4\""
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
	if [ "$(head -n 1 "${out}")" = "memreport 5" ] &&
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
	expect "zram, nothing on flash" "${out}" "zram                 1402 MB of data in 474 MB of RAM (3.0 : 1, lz4), 0 MB more on flash; 670 MB of RAM when it held the most"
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
	expect "no kills in the event log" "${out}" "kills in the event log: 0"
	expect "no kills in the log of lmkd" "${out}" "kills in the log of lmkd: 0"
	expect "free swap" "${out}" "free swap now: 66 % of its size"
	expect "the largest area that is reserved" "${out}" "688128 reusable ssmr-reserved-cma_memory"
	expect "the tenth area that is reserved" "${out}" "1024 unusable platform-debug_dfdmcu_dump"
	expect "a sum of what is reserved" "${out}" " .unusable  :  409238 KB"
	expect "no graphics buffers" "${out}" "-- /sys/kernel/dmabuf/buffers: not there"
	expect "no alloc stall" "${out}" "lines with \"alloc stall\": 0"
	expect "no debugfs" "${out}" "-- /sys/kernel/debug/cma: not there (debugfs is not mounted)"
	expect "no clock of the kernel" "${out}" "-- /proc/timer_list: not there"
	expect "no counts of sleep" "${out}" "-- /sys/power/suspend_stats: not there"
	expect "the last sleep of a phone that has not slept" "${out}" "what ended the last sleep, or stopped the last try:"
	expect "no reason for the end of a sleep" "${out}" "nothing is named"
	expect_order "the reason below its title" "${out}" "what ended the last sleep, or stopped the last try:" \
		"nothing is named"
	expect "no wakeup sources" "${out}" "-- /sys/class/wakeup: not there"
	expect "no wake locks in what Android prints" "${out}" "the output of \"dumpsys power\" has no list of wake locks"
	expect "no table of blockers in what Android prints" "${out}" "the output of \"dumpsys suspend_control_internal\" has no table of blockers"
	expect "no try to sleep in the kernel log" "${out}" "lines of the kernel log with \"PM: suspend entry\": 0"
	if grep -q -e "^graphics" -e "^processes, threads" -e "^kernel modules" \
		-e "^by reason" -e "^by the reason" -e "last lines of lmkd" -e "beginning of" \
		-e "^started since boot" -e "^read from flash" -e "awake" -e "^ended most often" \
		-e "was reaped" -e "dramc-rk1" -e "event log goes back" \
		-e "^started most often" -e "^asleep" -e "the last sleep:" -e "mWakefulness" \
		-e "what Android holds" -e "^times the phone" -e "its own blockers" "${out}"; then
		echo "FAIL  a line of the summary for which there are no numbers"
		rc=1
	else
		echo "PASS  no line of the summary without numbers"
	fi
}

# The third copy. $1 to $3 as for report.
check_slow() {
	report "$1" "$2" "$3, after 41.6 hours" "${root3}"
	expect "uptime" "${out}" "uptime               41.6 h"
	expect "RAM" "${out}" "RAM                  3588 MB, free 122 MB, available 941 MB"
	expect "CMA areas" "${out}" "CMA areas            736 MB, free 23 MB"
	expect "page cache" "${out}" "page cache           940 MB"
	expect "kernel memory" "${out}" "kernel memory        slab 382 MB (278 MB of it cannot be freed), stacks 56 MB, page tables 97 MB, vmalloc 226 MB, per CPU 6 MB"
	expect "swap" "${out}" "swap                 1743 MB used of 3584 MB (49 %)"
	expect "zram with zstd" "${out}" "zram                 1742 MB of data in 356 MB of RAM (4.9 : 1, zstd), 0 MB more on flash; 631 MB of RAM when it held the most"
	expect "swapped out and in" "${out}" "swapped out, in      310.4 GB, 211.1 GB since boot; 7.5, 5.1 GB per hour"
	expect "files read again" "${out}" "files read again     382.7 GB since boot; 9.2 GB per hour"
	expect "read from flash" "${out}" "read from flash      514.7 GB since boot; 12.4 GB per hour"
	expect "page cache emptied" "${out}" "page cache emptied   26 times, because a program asked for it (drop_caches)"
	expect "share of the programs" "${out}" "reclaim by programs  7.4 % of the scanned pages"
	expect "waits" "${out}" "waits for memory     523006; 12561 per hour"
	expect "what was scanned" "${out}" "scanned pages        63 % anonymous, 37 % page cache"
	expect "kills by the kernel" "${out}" "kills by the kernel  5"
	expect "pressure" "${out}" "memory pressure      some 2.54 %, full 1.44 % (10 s); 5.53 %, 3.34 % (5 min)"
	expect "stalled time" "${out}" "stalled since boot   some 1705 s, full 1054 s; 1.1 %, 0.7 % of the uptime"
	expect "kills in the event log, five seconds" "${out}" "kills in the event log: 4 in 0.1 minutes, from 12-28 18:31:16 to 12-28 18:31:21"
	expect "how far back the event log goes" "${out}" "the event log goes back to 12-28 18:31:16"
	expect "no process starts in the event log" "${out}" "processes that Android started, in the event log: 0"
	expect "the reason of the kills" "${out}" "4 reason 3: little free memory and little free swap"
	expect "an isolated process that was ended" "${out}" "1 an isolated process of an app"
	expect "a process of the system that was ended" "${out}" "1 user id 1000 of the system"
	expect "an app that was ended, without the list of packages" "${out}" "1 user id 10280"
	expect "the first kill" "${out}" "12-28 18:31:16 27910 1000 905 850 76 3 51 %"
	expect "the second kill" "${out}" "12-28 18:31:19 28171 10280 905 850 71 3 51 %"
	expect "the third kill" "${out}" "12-28 18:31:20 27912 10182 900 850 269 3 51 %"
	expect "the fourth kill" "${out}" "12-28 18:31:21 27539 90000 701 251 233 3 50 %"
	expect "no kills in the words of Android" "${out}" "kills in the log of lmkd: 0"
	expect "reaped processes" "${out}" "lines of lmkd that say a process was reaped: 10"
	expect "the last line of lmkd" "${out}" "12-28 18:31:21.565   518   525 I lowmemorykiller: Process 27539 was reaped in 40ms"
	expect "free swap" "${out}" "free swap now: 52 % of its size"
	expect "the limit of Android for free swap" "${out}" "[ro.lmk.swap_free_low_percentage]: [20]"
	expect "the limit that fits the kills" "${out}" "[sys.lmk.slmk_16up_swap_free_low_percentage]: [53]"
	expect "how much of what can be swapped may be in swap" "${out}" "[ro.lmk.swap_util_max]: [90]"
	expect "a list of timers without the clock" "${out}" "-- /proc/timer_list: the clock of the kernel is not in its first lines"
	expect "no reason for the end of a sleep" "${out}" "-- /sys/kernel/wakeup_reasons: not there"
	if grep -q -e "awake" -e "^started since boot" -e "^by the reason" \
		-e "18:30:40.641" -e "beginning of" -e "dumpsys" -e "^asleep" "${out}"; then
		echo "FAIL  the report holds what it should leave out"
		rc=1
	else
		echo "PASS  nothing that should be left out"
	fi
	# The properties about the swap are with the kills, and once more
	# with the other properties of lmkd; the one about thrashing is only
	# with those.
	if [ "$(grep -c -F "[ro.lmk.swap_util_max]" "${out}")" = 2 ] &&
			[ "$(grep -c -F "swap_used_threshold_kb]" "${out}")" = 2 ] &&
			[ "$(grep -c -F "swap_free_low_percentage]" "${out}")" = 8 ] &&
			[ "$(grep -c -F "[ro.lmk.thrashing_limit]" "${out}")" = 1 ]; then
		echo "PASS  the properties about the swap are with the kills too"
	else
		echo "FAIL  the properties about the swap are not shown twice, or others are"
		rc=1
	fi
}

# The fourth copy. $1 to $3 as for report.
check_late() {
	report "$1" "$2" "$3, after 46.5 hours" "${root4}"
	expect "uptime and the time awake, by the processors" "${out}" "uptime               46.5 h, awake 46.4 h of them"
	expect "RAM" "${out}" "RAM                  3588 MB, free 24 MB, available 538 MB"
	expect "CMA areas" "${out}" "CMA areas            736 MB, free 5 MB"
	expect "page cache" "${out}" "page cache           638 MB"
	expect "kernel memory" "${out}" "kernel memory        slab 393 MB (286 MB of it cannot be freed), stacks 56 MB, page tables 97 MB, vmalloc 226 MB, per CPU 6 MB"
	expect "processes and threads that were started" "${out}" "started since boot   999083 processes and threads; 21543 per hour awake"
	expect "swap" "${out}" "swap                 1608 MB used of 3584 MB (45 %)"
	expect "zram and the most it took" "${out}" "zram                 1607 MB of data in 315 MB of RAM (5.1 : 1, zstd), 0 MB more on flash; 714 MB of RAM when it held the most"
	expect "swapped out and in" "${out}" "swapped out, in      411.8 GB, 293.1 GB since boot; 8.9, 6.3 GB per hour awake"
	expect "files read again" "${out}" "files read again     491.7 GB since boot; 10.6 GB per hour awake"
	expect "read from flash" "${out}" "read from flash      645.1 GB since boot; 13.9 GB per hour awake"
	expect "page cache emptied" "${out}" "page cache emptied   32 times, because a program asked for it (drop_caches)"
	expect "share of the programs" "${out}" "reclaim by programs  9.4 % of the scanned pages"
	expect "waits" "${out}" "waits for memory     838422; 18079 per hour awake"
	expect "what was scanned" "${out}" "scanned pages        65 % anonymous, 35 % page cache"
	expect "kills by the kernel" "${out}" "kills by the kernel  6"
	expect "pressure" "${out}" "memory pressure      some 0.00 %, full 0.00 % (10 s); 0.72 %, 0.46 % (5 min)"
	expect "stalled time" "${out}" "stalled since boot   some 2468 s, full 1468 s; 1.5 %, 0.9 % of the time awake"
	expect "kills a month apart, without the minutes" "${out}" "kills in the event log: 2, from 11-30 23:59:50 to 12-31 00:00:00"
	expect "the reason of the first kill" "${out}" "1 reason 3: little free memory and little free swap"
	expect "the reason 100 of the phone" "${out}" "1 reason 100: not known to this script"
	expect "the first kill" "${out}" "11-30 23:59:50 18885 10157 965 850 66 3 53 %"
	expect "the second kill" "${out}" "12-31 00:00:00 18760 10203 955 850 98 100 52 %"
	expect "how far back the event log goes" "${out}" "the event log goes back to 11-30 23:59:40"
	expect "one process that was started, without the minutes" "${out}" "processes that Android started, in the event log: 1"
	expect "the process that was started" "${out}" "1 com.example.late"
	expect "what it was started for" "${out}" "    1 for service {com.example.late/.Sync}"
	expect "reaped processes" "${out}" "lines of lmkd that say a process was reaped: 2"
	expect "free swap" "${out}" "free swap now: 56 % of its size"
	expect "no clock of the kernel" "${out}" "-- /proc/timer_list: not there"
	expect "times asleep, no try that failed" "${out}" "times the phone went to sleep: 7, tries that failed: 0"
	expect "title of what ended the last sleep" "${out}" "what ended the last sleep, or stopped the last try:"
	expect "the first interrupt that ended the last sleep" "${out}" "193 mt6358-irq"
	expect "the second interrupt" "${out}" "307 alarm-rtc"
	expect_order "the interrupts in their order" "${out}" "193 mt6358-irq" "307 alarm-rtc"
	expect "the last sleep" "${out}" "the last sleep: 0.4 s on the way down and up, 1820.0 s asleep"
	expect "no wakeup sources" "${out}" "-- /sys/class/wakeup: not there"
	expect "title of what Android holds" "${out}" "what Android holds at this moment (dumpsys power):"
	expect "no wake lock" "${out}" "Wake Locks: size=0"
	expect "count of blockers" "${out}" "Suspend Blockers: size=2"
	expect "a blocker" "${out}" "  PowerManagerService.Display: ref count=1"
	expect_order "the blockers right below the empty list" "${out}" "Wake Locks: size=0" "Suspend Blockers: size=2"
	expect "no table of blockers in what Android prints" "${out}" "the output of \"dumpsys suspend_control_internal\" has no table of blockers"
	expect "no try to sleep in the kernel log" "${out}" "lines of the kernel log with \"PM: suspend entry\": 0"
	if grep -q -e "minutes" -e "^failed_" -e "the last try that failed" -e "Display Power" \
		-e "^asleep" -e "^graphics" -e "beginning of" -e "nothing is named" \
		-e "has no list" -e "its own blockers" -e "mStayOn" "${out}"; then
		echo "FAIL  the report holds what it should leave out"
		rc=1
	else
		echo "PASS  nothing that should be left out"
	fi
}

# The first copy. $1 to $3 as for report.
check() {
	report "$1" "$2" "$3" "${root}"
	expect "kernel" "${out}" "kernel: 5.10.233-android12-9-HeliosKernel"
	expect "device" "${out}" "device: SM-A075F TEST.A075FXXU1AYG5 Android 15"
	expect "firmware" "${out}" "firmware: bootloader A075FXXU1AYG5, vendor A075FXXU2AYK1"
	expect "uptime and the time awake, by the clock of the kernel" "${out}" "uptime               21.5 h, awake 10.8 h of them"
	expect "RAM" "${out}" "RAM                  3656 MB, free 86 MB, available 812 MB"
	expect "CMA areas" "${out}" "CMA areas            384 MB, free 12 MB"
	expect "page cache" "${out}" "page cache           456 MB"
	expect "kernel memory" "${out}" "kernel memory        slab 400 MB (200 MB of it cannot be freed), stacks 60 MB, page tables 100 MB, vmalloc 150 MB, per CPU 20 MB"
	expect "modules in the summary" "${out}" "kernel modules       3, 3 MB"
	expect "processes and threads" "${out}" "processes, threads   5, 3812 (those of the kernel included)"
	expect "processes and threads that were started" "${out}" "started since boot   2160000 processes and threads; 200000 per hour awake"
	expect "graphics" "${out}" "graphics             24 MB in 5 buffers (dma-buf), 41 MB kept ready for more, the GPU driver 188 MB"
	expect "what Linux does not get" "${out}" "not for Linux        441 MB of 4096 MB: the kernel 41 MB, firmware and hardware 400 MB"
	expect "the largest area that is reserved" "${out}" "327680 reusable ssmr-reserved-cma_memory"
	expect "the second area that is reserved" "${out}" "196608 unusable ccci"
	expect_order "the largest area first" "${out}" "327680 reusable ssmr-reserved-cma_memory" "196608 unusable ccci"
	expect "a sum of what is reserved" "${out}" " .kernel    :   41984 KB"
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
	expect "zram" "${out}" "zram                 2304 MB of data in 960 MB of RAM (2.4 : 1, lz4), 768 MB more on flash; 1049 MB of RAM when it held the most"
	expect "swapped out and in" "${out}" "swapped out, in      274.1 GB, 249.9 GB since boot; 25.4, 23.1 GB per hour awake"
	expect "files read again" "${out}" "files read again     131.9 GB since boot; 12.2 GB per hour awake"
	expect "read from flash" "${out}" "read from flash      216.0 GB since boot; 20.0 GB per hour awake"
	expect "share of the programs" "${out}" "reclaim by programs  11.3 % of the scanned pages"
	expect "waits" "${out}" "waits for memory     592441; 54856 per hour awake"
	expect "what was scanned" "${out}" "scanned pages        70 % anonymous, 30 % page cache"
	expect "kills by the kernel" "${out}" "kills by the kernel  0"
	expect "pressure" "${out}" "memory pressure      some 26.12 %, full 10.61 % (10 s); 4.02 %, 2.43 % (5 min)"
	expect "stalled time" "${out}" "stalled since boot   some 1457 s, full 879 s; 3.7 %, 2.3 % of the time awake"
	expect "kswapd" "${out}" "kswapd0 pid 61 cpus 0-7 cpuset / cpu_time 5691 s"
	expect "zone DMA32" "${out}" "DMA32    free 15000 min 1400 low 16000 high 16700 managed 700000 free_cma 3000"
	expect "zone Normal" "${out}" "Normal   free 7016 min 513 low 5700 high 5950 managed 235988 free_cma 72"
	expect "CMA area and what its owner holds" "${out}" "reserved: pages 98304 used 2048 maxchunk 4096"
	expect "CMA counters" "${out}" "reserved: alloc_pages_success 7 alloc_pages_fail 0"
	expect "graphics buffers, without one that is only in a list of open files" "${out}" "5 buffers, 24 MB"
	expect "the kind of buffer that takes the most" "${out}" "16 MB: 2 of 8192 kB from mtk_mm"
	expect "the second kind of buffer" "${out}" "8 MB: 2 of 4096 kB from system"
	expect "a small kind of buffer" "${out}" "0 MB: 1 of 64 kB from system"
	expect "the program with the most buffers" "${out}" "16 2 2000 com.android.systemui"
	expect "the kind of buffer it has" "${out}" "    16 MB: 2 of 8192 kB from mtk_mm"
	expect "the name of the buffers it has" "${out}" "    16 MB: 2 named VRI[StatusBar]#N"
	expect "a program that has a buffer open twice" "${out}" "12 3 1000 system_server"
	expect "the largest kind of buffer it has" "${out}" "    8 MB: 1 of 8192 kB from mtk_mm"
	expect "the second kind of buffer it has" "${out}" "    4 MB: 1 of 4096 kB from system"
	expect "the name of its largest buffer" "${out}" "    8 MB: 1 named VRI[StatusBar]#N"
	expect "the name of its second buffer" "${out}" "    4 MB: 1 named Wallpaper N of N"
	expect "buffers with a name" "${out}" "buffers with a name: 3; the names that add up to the most, with N for every number and cut after the first #N:"
	expect "two windows of one name together" "${out}" "16 MB: 2 named VRI[StatusBar]#N"
	expect "a name with two numbers" "${out}" "4 MB: 1 named Wallpaper N of N"
	expect_order "the names below the kinds" "${out}" "0 MB: 1 of 64 kB from system" \
		"16 MB: 2 named VRI[StatusBar]#N"
	expect_order "the name that takes the most first" "${out}" "16 MB: 2 named VRI[StatusBar]#N" \
		"4 MB: 1 named Wallpaper N of N"
	expect_order "the names in front of the programs" "${out}" "4 MB: 1 named Wallpaper N of N" \
		"16 2 2000 com.android.systemui"
	expect_order "the names of a program below its kinds" "${out}" "    16 MB: 2 of 8192 kB from mtk_mm" \
		"    16 MB: 2 named VRI[StatusBar]#N"
	expect_order "the names of the second program below its kinds" "${out}" "    4 MB: 1 of 4096 kB from system" \
		"    8 MB: 1 named VRI[StatusBar]#N"
	expect_order "the largest name of a program first" "${out}" "    8 MB: 1 named VRI[StatusBar]#N" \
		"    4 MB: 1 named Wallpaper N of N"
	expect_order "the kind that takes the most first" "${out}" "16 MB: 2 of 8192 kB from mtk_mm" \
		"8 MB: 2 of 4096 kB from system"
	expect_order "the kinds of a program below it" "${out}" "16 2 2000 com.android.systemui" \
		"    16 MB: 2 of 8192 kB from mtk_mm"
	expect_order "the program with the most first" "${out}" "    16 MB: 2 of 8192 kB from mtk_mm" \
		"12 3 1000 system_server"
	expect_order "the kinds of the second program below it" "${out}" "12 3 1000 system_server" \
		"    8 MB: 1 of 8192 kB from mtk_mm"
	expect_order "the largest kind of a program first" "${out}" "    8 MB: 1 of 8192 kB from mtk_mm" \
		"    4 MB: 1 of 4096 kB from system"
	expect "buffers that no program has open" "${out}" "buffers that no program has open and a driver alone holds: 1, 4 MB"
	expect "the kind of those buffers" "${out}" "4 MB: 1 of 4096 kB from system"
	expect "the count of MediaTek" "${out}" "by the count of MediaTek (/proc/dma_heap/stats) no program holds: 4 MB"
	expect "GPU driver, the sum" "${out}" "mali0                  48128"
	expect "GPU driver, the largest user" "${out}" "30000 1000"
	expect "largest program, with its part of shared pages" "${out}" "300000 400000 250000 380000 -900 1000 system_server"
	expect "second program, a name with the letter n" "${out}" "100000 50000 ? ? 905 2000 com.android.systemui"
	expect "a program that ended meanwhile" "${out}" "60000 40000 ? ? ? 4000 (ended while the report was made)"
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
	expect "property about a phone with little RAM" "${out}" "[ro.config.low_ram]: [false]"
	expect "kills in the event log, over midnight, and in how many minutes" "${out}" "kills in the event log: 10 in 608.0 minutes, from 12-09 23:50:00 to 12-10 09:58:01"
	expect "how far back the event log goes" "${out}" "the event log goes back to 12-09 23:30:15"
	expect "processes that were started, and in how many minutes" "${out}" "processes that Android started, in the event log: 6 in 625.4 minutes"
	expect "the process that was started most often" "${out}" "4 com.example.app"
	expect "what it was started for most often" "${out}" "    3 for service {com.example.app/.Push}"
	expect "a process that was started for a content provider" "${out}" "    1 for content provider {com.example.two/.Provider}"
	expect "a process with a colon in its name" "${out}" "1 com.example.work:remote"
	expect "what that one was started for" "${out}" "    1 for broadcast {com.example.work/.Receiver}"
	expect_order "what was started most often first" "${out}" "4 com.example.app" "1 com.example.two"
	expect_order "what a process was started for is below it" "${out}" "4 com.example.app" \
		"    3 for service {com.example.app/.Push}"
	expect_order "and above the next process" "${out}" "    3 for service {com.example.app/.Push}" \
		"1 com.example.two"
	expect_order "each process with its own" "${out}" "1 com.example.two" \
		"    1 for content provider {com.example.two/.Provider}"
	expect "kills for the first reason number" "${out}" "7 reason 3: little free memory and little free swap"
	expect "kills for the second reason number" "${out}" "2 reason 2: little free swap, and files are read again and again"
	expect "kills for a reason number without a name" "${out}" "1 reason 12: not known to this script"
	expect "the package that was ended most often" "${out}" "3 com.example.app"
	expect "isolated processes that were ended" "${out}" "2 an isolated process of an app"
	expect "a package that was ended twice" "${out}" "2 com.example.two"
	expect "a user id that packages share" "${out}" "1 com.example.shared.one and others with its user id"
	expect "a user id of the system" "${out}" "1 user id 1000 of the system"
	expect "a package of another user that is not in the list" "${out}" "1 user id 10126"
	expect_order "the most frequent reason first" "${out}" "7 reason 3: little free memory and little free swap" \
		"2 reason 2: little free swap, and files are read again and again"
	expect_order "what was ended most often first" "${out}" "3 com.example.app" "2 com.example.two"
	expect_order "equally often: by name" "${out}" "1 user id 1000 of the system" "1 user id 10126"
	expect "the first of the last eight kills" "${out}" "12-10 09:51:00 3003 10123 905 850 200 3 48 %"
	expect "a kill of an isolated process" "${out}" "12-10 09:52:00 3004 90001 701 251 300 2 47 %"
	expect "a kill with a reason without a name" "${out}" "12-10 09:54:00 3006 10125 925 850 68 12 45 %"
	expect "a kill without the numbers of the swap" "${out}" "12-10 09:58:01 3010 10124 915 850 25 3"
	expect "count of kills in the log of lmkd" "${out}" "kills in the log of lmkd: 3"
	expect "kills for the first reason" "${out}" "2 low watermark is breached and swap is low (NkB < NkB)"
	expect "kills for the second reason" "${out}" "1 device is low on swap (NkB < NkB) and thrashing (N%)"
	expect "reaped processes" "${out}" "lines of lmkd that say a process was reaped: 1"
	expect "last line of lmkd" "${out}" "12-10 10:00:01.000   517   517 I lowmemorykiller: lmkd data connection established"
	expect "free swap" "${out}" "free swap now: 60 % of its size"
	expect "the properties about the swap" "${out}" "what the properties say about the swap:"
	expect "a property about the swap" "${out}" "[sys.lmk.slmk_16up_swap_used_threshold_kb]: [1966080]"
	expect "count of alloc stall" "${out}" "lines with \"alloc stall\": 2"
	expect "count of low file" "${out}" "lines with \"low file detected\": 1"
	expect "count of drop_caches" "${out}" "lines with \"drop_caches: \": 1"
	expect "who emptied the page cache" "${out}" "[  104.0] cleaner.sh (4321): drop_caches: 1"
	expect "asleep, by the clock of the kernel" "${out}" "asleep for 10.7 h of the 21.5 h since boot"
	expect "times asleep and tries that failed" "${out}" "times the phone went to sleep: 41, tries that failed: 1234"
	expect "a step at which tries failed" "${out}" "failed_suspend 1200"
	expect "a second step at which tries failed" "${out}" "failed_suspend_noirq 34"
	expect "the last try that failed" "${out}" "the last try that failed: error -16, at the step suspend, at the device 11201000.usb0"
	expect "what stopped the last try, from a file without a newline" "${out}" "Abort: Pending Wakeup Sources: gauge coulomb wakelock event4 "
	expect "the last sleep" "${out}" "the last sleep: 0.5 s on the way down and up, 310.3 s asleep"
	expect "count of wakeup sources" "${out}" "wakeup sources of the kernel: 7, held at this moment: 2"
	expect "a wakeup source that is held now, with spaces in its name" "${out}" "held now: 512 s gauge coulomb wakelock"
	expect "a second one that is held now" "${out}" "held now: 3 s event4"
	expect_order "the one held for longer first" "${out}" "held now: 512 s gauge coulomb wakelock" \
		"held now: 3 s event4"
	expect "the wakeup source that was held the longest" "${out}" "10.00 81234 gauge coulomb wakelock"
	expect "a wakeup source in a directory with two digits" "${out}" "1.50 4000 NETLINK"
	expect "the third wakeup source" "${out}" "1.00 500 alarmtimer"
	expect "one of two wakeup sources with one name" "${out}" "0.50 9 event4"
	expect "the other of the two" "${out}" "0.20 7 event4"
	expect "a wakeup source with colons in its name" "${out}" "0.03 3 mmc1:0001:2"
	expect_order "the wakeup source held the longest first" "${out}" "10.00 81234 gauge coulomb wakelock" \
		"1.50 4000 NETLINK"
	expect_order "the second in front of the third" "${out}" "1.50 4000 NETLINK" "1.00 500 alarmtimer"
	expect_order "the two with one name by their time" "${out}" "0.50 9 event4" "0.20 7 event4"
	expect "on a charger" "${out}" "  mIsPowered=true"
	expect "kept awake on the charger" "${out}" "  mStayOn=true"
	expect "the setting that keeps it awake there" "${out}" "  mStayOnWhilePluggedInSetting=7"
	expect "title of what Android holds" "${out}" "what Android holds at this moment (dumpsys power):"
	expect "count of wake locks" "${out}" "Wake Locks: size=2"
	expect "a wake lock that is five hours old" "${out}" "  PARTIAL_WAKE_LOCK              'AudioMix' ACQ=-5h12m3s456ms (uid=1041 pid=700 ws=WorkSource{10123 com.example.app})"
	expect "count of blockers" "${out}" "Suspend Blockers: size=3"
	expect "a blocker" "${out}" "  PowerManagerService.Display: ref count=1"
	expect "the last blocker" "${out}" "  PowerManagerService.Broadcasts: ref count=0"
	expect_order "wake locks in front of blockers" "${out}" "Wake Locks: size=2" "Suspend Blockers: size=3"
	if [ "$(grep -c -F "what Android holds at this moment" "${out}")" = 1 ]; then
		echo "PASS  one title for the two lists of Android"
	else
		echo "FAIL  the two lists of Android do not have one title"
		rc=1
	fi
	expect "title of the times of Android's blockers" "${out}" "how long Android held its own blockers (dumpsys suspend_control_internal):"
	expect "the head of that table" "${out}" " | NAME                          | PID  | TYPE   | STATUS   | ACTIVE COUNT | TOTAL TIME  | MAX TIME   |"
	expect "the blocker for the wake locks of programs" "${out}" " | PowerManagerService.WakeLocks | 1000 | Native | Active   |        81234 |  36000000ms |   512345ms |"
	expect "the blocker for the screen" "${out}" " | PowerManagerService.Display   | 1000 | Native | Inactive |          150 |  14400000ms |  3600000ms |"
	expect "a blocker of another program" "${out}" " | radio-interface               |  900 | Native | Inactive |         9000 |    180000ms |      400ms |"
	expect "tries to sleep in the kernel log" "${out}" "lines of the kernel log with \"PM: suspend entry\": 2"
	expect "what stopped a try, in the kernel log" "${out}" "[  200.5] PM: Pending Wakeup Sources: gauge coulomb wakelock "
	expect "a try that failed, in the kernel log" "${out}" "[  200.6] PM: Some devices failed to suspend, or early wake event detected"
	expect "the second try, in the kernel log" "${out}" "[  300.0] PM: suspend entry (deep)"
	expect "tasks that did not freeze" "${out}" "[  300.1] Freezing of tasks aborted after 0.002 seconds"
	expect "the last wakeup source, in the kernel log" "${out}" "[  300.2] PM: Last active Wakeup Source: alarmtimer"
	expect "a device that did not sleep" "${out}" "[  300.3] PM: Device 11201000.usb0 failed to suspend: error -16"
	expect "the last line about sleep" "${out}" "[  300.4] PM: suspend exit"
	if grep -q -e "kworker" -e "ro.unrelated" -e "unrelated line" -e "serialno" \
		-e "loglevel" -e "SECRET1" -e "gic_of_init" -e "nice-name" \
		-e "page cache emptied" -e "Movable" -e "beginning of" -e "camera3" \
		-e "23:50:00 3001" -e "09:50:05 3002" -e "com.android.settings" -e "/.Main" \
		-e "shared.two" -e "0x000000000" -e "am_proc_start" -e "unused_lock" \
		-e "failed_freeze" -e "failed_resume" -e "mWakefulness" -e "Display Power" \
		-e "200.0] PM" -e "    0 MB" -e "32768 kB" -e "/proc/timer_list" \
		-e "/sys/power/suspend_stats" -e "/sys/kernel/wakeup_reasons" \
		-e "/sys/class/wakeup" -e "has no list" -e "has no table" -e "| alarmtimer" \
		-e "none of them was held" -e "no buffer" -e "named late" -e " named\$" \
		-e "BLAST" -e "none of the buffers" \
		-e "mBatteryLevel" -e "Suspend Stats" "${out}"; then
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
# $1: the directory to make, $2: the directory with getprop, logcat, dmesg
# and, in some, dumpsys
android_tools() {
	mkdir -p "$1"
	for applet in cat cut date grep head sed sort tail tr; do
		ln -s "${tools}/toybox" "$1/${applet}"
	done
	ln -s "${tools}/one-true-awk" "$1/awk"
	cp "$2/getprop" "$2/logcat" "$2/dmesg" "$1/"
	if [ -x "$2/dumpsys" ]; then
		cp "$2/dumpsys" "$1/"
	fi
}
android=""
if [ -x "${tools}/toybox" ] && [ -x "${tools}/one-true-awk" ]; then
	android="${tmp}/android"
	android_tools "${android}" "${bin}"
	android_tools "${tmp}/android_quiet" "${quiet}"
	android_tools "${tmp}/android_slow" "${slow}"
	android_tools "${tmp}/android_late" "${late}"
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
	check_slow "${run}" "${slow}:${PATH}" "${shell}"
	check_late "${run}" "${late}:${PATH}" "${shell}"
	[ -n "${android}" ] || continue
	check "${run}" "${android}" "${shell}, toybox, one-true-awk"
	check_restart "${run}" "${tmp}/android_quiet" "${shell}, toybox, one-true-awk"
	check_slow "${run}" "${tmp}/android_slow" "${shell}, toybox, one-true-awk"
	check_late "${run}" "${tmp}/android_late" "${shell}, toybox, one-true-awk"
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
expect "says that the clock of the kernel is missing" "${out}" "-- /proc/timer_list: not there"
expect "says that the wakeup sources are missing" "${out}" "-- /sys/class/wakeup: not there"
if [ "$(tail -n 1 "${out}")" = "== end of the report ==" ]; then
	echo "PASS  the end mark is there too"
else
	echo "FAIL  no end mark"
	rc=1
fi

# The clock of the kernel is read after the uptime: on a phone that has not
# slept it can be ahead. Here it is ahead by minutes, which shows in a
# number with one decimal: the report takes the uptime for both. And one
# wakeup source that was never held, and one graphics buffer, which a
# program has open and which has no name.
mkdir -p "${tmp}/ahead/proc/700/fdinfo" "${tmp}/ahead/sys/class/wakeup/wakeup0" \
	"${tmp}/ahead/sys/kernel/dmabuf/buffers/21"
echo 2097152 > "${tmp}/ahead/sys/kernel/dmabuf/buffers/21/size"
echo system > "${tmp}/ahead/sys/kernel/dmabuf/buffers/21/exporter_name"
echo composer > "${tmp}/ahead/proc/700/comm"
printf 'pos:\t0\nflags:\t02000002\nmnt_id:\t9\nino:\t21\nsize:\t2097152\ncount:\t1\nexp_name:\tsystem\n' \
	> "${tmp}/ahead/proc/700/fdinfo/3"
echo "alarmtimer" > "${tmp}/ahead/sys/class/wakeup/wakeup0/name"
echo 0 > "${tmp}/ahead/sys/class/wakeup/wakeup0/total_time_ms"
echo 0 > "${tmp}/ahead/sys/class/wakeup/wakeup0/active_count"
echo 0 > "${tmp}/ahead/sys/class/wakeup/wakeup0/active_time_ms"
echo "4384.00 20000.00" > "${tmp}/ahead/proc/uptime"
printf 'Timer List Version: v0.9\nHRTIMER_MAX_CLOCK_BASES: 8\nnow at 4700000000000 nsecs\n\n' \
	> "${tmp}/ahead/proc/timer_list"
out="${tmp}/report.ahead"
MEMREPORT_ROOT="${tmp}/ahead" PATH="${tmp}/nobin:/usr/bin:/bin" sh "${script}" > "${out}" 2> "${out}.err" || rc=1
expect "a clock ahead of the uptime, in the summary" "${out}" "uptime               1.2 h, awake 1.2 h of them"
expect "a clock ahead of the uptime, in the part about sleep" "${out}" "asleep for 0.0 h of the 1.2 h since boot"
expect "one wakeup source" "${out}" "wakeup sources of the kernel: 1, held at this moment: 0"
expect "wakeup sources that were never held" "${out}" "none of them was held since boot"
if grep -q -e "held the longest" -e "alarmtimer" "${out}"; then
	echo "FAIL  a list of wakeup sources where none was held"
	rc=1
else
	echo "PASS  no list of wakeup sources where none was held"
fi
expect "the program that has the buffer" "${out}" "2 1 700 composer"
expect "the kind of its buffer" "${out}" "    2 MB: 1 of 2048 kB from system"
expect "buffers without a name" "${out}" "none of the buffers has a name"
if grep -q -e "named" -e "with a name" "${out}"; then
	echo "FAIL  names of buffers where none has one"
	rc=1
else
	echo "PASS  no names of buffers where none has one"
fi

[ "${rc}" = 0 ] && echo "all checks passed"
exit "${rc}"
