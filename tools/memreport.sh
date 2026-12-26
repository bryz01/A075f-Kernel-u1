#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Prints the memory state of the phone as text: a summary first, then the
# numbers it comes from. What changes from hour to hour is at the top, the
# settings follow, and what is the same after every start is at the end.
# For a look at what a setting or a kernel changed, and for a report. Run
# it on the phone in a root shell (su):
#
#   sh /sdcard/Download/memreport.sh > /sdcard/Download/memreport.txt
#
# It reads files below /proc and /sys and the output of getprop, logcat and
# dmesg. It changes nothing. The report names the programs that hold the most
# memory and the ones the low memory killer ended last. Its last line is
# "== end of the report ==": a report without it was cut off on the way.
#
#   MEMREPORT_ROOT=<dir>  read <dir>/proc and <dir>/sys (tools/memreport_test)

R=${MEMREPORT_ROOT:-}

have() {
	command -v "$1" >/dev/null 2>&1
}

section() {
	echo
	echo "== $1 =="
}

# The files, each under its name. A file that is not there is said so.
show() {
	for f in "$@"; do
		if [ -r "$R$f" ]; then
			echo "-- $f"
			cat "$R$f" 2>/dev/null
		else
			echo "-- $f: not there"
		fi
	done
}

# One line "name value" for each file of a directory.
show_dir() {
	if [ ! -d "$R$1" ]; then
		echo "-- $1: not there"
		return
	fi
	echo "-- $1"
	for f in "$R$1"/*; do
		[ -f "$f" ] && [ -r "$f" ] || continue
		echo "${f##*/} $(head -n 1 "$f" 2>/dev/null)"
	done
}

# The threads with these names: where they may run and the processor time
# they took (fields 14 and 15 of stat, in 1/100 s).
show_threads() {
	threads=$(grep -H -x -E "$1" "$R"/proc/[0-9]*/comm 2>/dev/null)
	if [ -z "$threads" ]; then
		echo "none of $1 is running"
		return
	fi
	echo "$threads" | while IFS=: read -r path name; do
		d=${path%/comm}
		cpus=$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' "$d/status" 2>/dev/null)
		cpuset=$(cat "$d/cpuset" 2>/dev/null)
		# The name in stat is in brackets and may hold spaces: cut it off.
		secs=$(sed 's/^.*) //' "$d/stat" 2>/dev/null |
			awk '{ printf "%.0f", ($12 + $13) / 100 }')
		echo "$name pid ${d##*/} cpus ${cpus:-?} cpuset ${cpuset:-?} cpu_time ${secs:-?} s"
	done
}

echo "memreport 3"
date 2>/dev/null
echo "kernel: $(cat "$R/proc/sys/kernel/osrelease" 2>/dev/null)"
if have getprop; then
	echo "device: $(getprop ro.product.model) $(getprop ro.build.display.id)" \
		"Android $(getprop ro.build.version.release)"
	# The line above describes the system. With another system on the
	# phone than the one of its maker, this one still names the firmware
	# below it, which the device tree and the modules come from.
	echo "firmware: bootloader $(getprop ro.boot.bootloader), vendor $(getprop ro.vendor.build.version.incremental)"
	echo "RAM Plus (persist.sys.zram.ram_expand_size): $(getprop persist.sys.zram.ram_expand_size)"
fi

section "summary"
{
	for f in /proc/uptime /proc/meminfo /proc/vmstat /proc/pressure/memory \
		/proc/swaps /sys/block/zram0/mm_stat /sys/block/zram0/bd_stat \
		/sys/block/zram0/comp_algorithm /proc/memsize/reserved \
		/proc/modules /proc/loadavg; do
		echo "@$f"
		cat "$R$f" 2>/dev/null
	done
	# One line for each process, threads of the kernel included.
	echo "@processes"
	for d in "$R"/proc/[0-9]*; do
		[ -d "$d" ] && echo "${d##*/}"
	done
	echo "@dmabuf"
	cat "$R"/sys/kernel/dmabuf/buffers/*/size 2>/dev/null
	# The first line of the Mali driver of MediaTek: its name and its pages.
	echo "@gpu"
	head -n 1 "$R/proc/mtk_mali/gpu_memory" 2>/dev/null
} | awk '
function mb(kb) { return sprintf("%.0f MB", kb / 1024) }
function gb(pages) { return sprintf("%.1f GB", pages * 4 / 1048576) }
/^@/ { sec = substr($0, 2); n = 0; next }
{ n++ }
sec == "/proc/uptime" { up = $1 }
sec == "/proc/meminfo" { m[$1] = $2 }
sec == "/proc/vmstat" { v[$1] = $2; seen_vmstat = 1 }
sec == "/proc/pressure/memory" {
	for (i = 2; i <= NF; i++) {
		split($i, kv, "=")
		psi[$1 "." kv[1]] = kv[2]
	}
}
sec == "/proc/swaps" && n > 1 { swap_total += $3; swap_used += $4 }
# The list of what is reserved before Linux starts, which the kernels of
# Samsung have, ends with sums: "Reserved    : 123 KB", " .kernel    : 45 KB",
# " .unusable  : 78 KB", "Total       : 4194304 KB ( ... )".
sec == "/proc/memsize/reserved" && $2 == ":" { rsv[$1] = $3 }
sec == "/proc/modules" { mods++; mod_bytes += $2 }
# "1.50 1.20 1.00 3/3812 12345": the number after the slash is all threads.
sec == "/proc/loadavg" { split($4, la, "/"); threads = la[2] }
sec == "processes" { procs++ }
sec == "dmabuf" { dma += $1; dma_n++ }
sec == "gpu" && $2 ~ /^[0-9]+$/ { gpu_pages = $2; seen_gpu = 1 }
sec == "/sys/block/zram0/mm_stat" { orig = $1; used = $3; seen_mm = 1 }
# "lzo lzo-rle [lz4] zstd": the one in brackets is in use.
sec == "/sys/block/zram0/comp_algorithm" && match($0, /\[[^]]*\]/) {
	algo = substr($0, RSTART + 1, RLENGTH - 2)
}
sec == "/sys/block/zram0/bd_stat" {
	# 17 numbers: the zram of this kernel. The fifth is the pages that
	# were written to flash, the first is how many of them are gone.
	# 3 numbers: the zram of Linux, with the pages on flash in the first.
	if (NF == 17) { wb = $5 - $1; seen_bd = 1 }
	else if (NF == 3) { wb = $1; seen_bd = 1 }
	if (wb < 0)
		wb = 0
}
END {
	h = up / 3600
	if (up > 0)
		printf "uptime               %.1f h\n", h
	if ("MemTotal:" in m) {
		printf "RAM                  %s, free %s, available %s\n",
			mb(m["MemTotal:"]), mb(m["MemFree:"]), mb(m["MemAvailable:"])
		if ("CmaTotal:" in m)
			printf "CMA areas            %s, free %s\n",
				mb(m["CmaTotal:"]), mb(m["CmaFree:"])
		printf "page cache           %s\n",
			mb(m["Active(file):"] + m["Inactive(file):"])
		printf "kernel memory        slab %s (%s of it cannot be freed), stacks %s, page tables %s, vmalloc %s, per CPU %s\n",
			mb(m["Slab:"]), mb(m["SUnreclaim:"]), mb(m["KernelStack:"]),
			mb(m["PageTables:"]), mb(m["VmallocUsed:"]), mb(m["Percpu:"])
	}
	if (mods > 0)
		printf "kernel modules       %d, %s\n", mods, mb(mod_bytes / 1024)
	if (procs > 0 && threads > 0)
		printf "processes, threads   %d, %d (those of the kernel included)\n", procs, threads
	if (dma_n > 0 || seen_gpu) {
		printf "graphics            "
		sep = " "
		if (dma_n > 0) {
			printf "%s%s in %d buffers (dma-buf)", sep, mb(dma / 1024), dma_n
			sep = ", "
		}
		if ("DmaHeapPool:" in m) {
			printf "%s%s kept ready for more", sep, mb(m["DmaHeapPool:"])
			sep = ", "
		}
		if (seen_gpu)
			printf "%sthe GPU driver %s", sep, mb(gpu_pages * 4)
		printf "\n"
	}
	if ("Total" in rsv) {
		# .kernel is the image and what the kernel sets aside while it
		# starts (.etc): the array with an entry for every page of RAM,
		# the page tables for all of the RAM, hash tables.
		image = rsv[".text"] + rsv[".rwdata"] + rsv[".rodata"] + rsv[".bss"]
		printf "not for Linux        %s of %s: the kernel %s", mb(rsv["Reserved"]),
			mb(rsv["Total"]), mb(rsv[".kernel"])
		if (".etc" in rsv)
			printf " (its code and data %s, what it sets up at boot %s)",
				mb(image), mb(rsv[".etc"])
		printf ", firmware and hardware %s\n", mb(rsv[".unusable"])
	}
	if (swap_total > 0)
		printf "swap                 %s used of %s (%.0f %%)\n",
			mb(swap_used), mb(swap_total), 100 * swap_used / swap_total
	if (seen_mm) {
		in_ram = orig - wb * 4096
		if (in_ram < 0)
			in_ram = 0
		printf "zram                 %s of data in %s of RAM", mb(in_ram / 1024), mb(used / 1024)
		if (used > 0 && algo != "")
			printf " (%.1f : 1, %s)", in_ram / used, algo
		else if (used > 0)
			printf " (%.1f : 1)", in_ram / used
		if (seen_bd)
			printf ", %s more on flash", mb(wb * 4)
		printf "\n"
	}
	if (seen_vmstat) {
		printf "swapped out, in      %s, %s since boot", gb(v["pswpout"]), gb(v["pswpin"])
		if (h > 0)
			printf "; %.1f, %.1f GB per hour", v["pswpout"] * 4 / 1048576 / h,
				v["pswpin"] * 4 / 1048576 / h
		printf "\n"
		# Pages of files that reclaim dropped from the page cache and
		# that had to be read from flash again. What a program drops
		# through drop_caches is not in this number.
		if ("workingset_refault_file" in v) {
			printf "files read again     %s since boot", gb(v["workingset_refault_file"])
			if (h > 0)
				printf "; %.1f GB per hour", v["workingset_refault_file"] * 4 / 1048576 / h
			printf "\n"
		}
		if (v["drop_pagecache"] > 0)
			printf "page cache emptied   %d times, because a program asked for it (drop_caches)\n",
				v["drop_pagecache"]
		scan = v["pgscan_kswapd"] + v["pgscan_direct"]
		stall = 0
		for (k in v)
			if (k ~ /^allocstall/)
				stall += v[k]
		if (scan > 0)
			printf "reclaim by programs  %.1f %% of the scanned pages\n",
				100 * v["pgscan_direct"] / scan
		printf "waits for memory     %.0f", stall
		if (h > 0)
			printf "; %.0f per hour", stall / h
		printf "\n"
		if (v["pgscan_anon"] + v["pgscan_file"] > 0)
			printf "scanned pages        %.0f %% anonymous, %.0f %% page cache\n",
				100 * v["pgscan_anon"] / (v["pgscan_anon"] + v["pgscan_file"]),
				100 * v["pgscan_file"] / (v["pgscan_anon"] + v["pgscan_file"])
		if ("oom_kill" in v)
			printf "kills by the kernel  %.0f\n", v["oom_kill"]
	}
	if ("some.avg10" in psi) {
		printf "memory pressure      some %s %%, full %s %% (10 s); %s %%, %s %% (5 min)\n",
			psi["some.avg10"], psi["full.avg10"], psi["some.avg300"], psi["full.avg300"]
		if (up > 0)
			printf "stalled since boot   some %.0f s, full %.0f s; %.1f %%, %.1f %% of the uptime\n",
				psi["some.total"] / 1e6, psi["full.total"] / 1e6,
				psi["some.total"] / 1e4 / up, psi["full.total"] / 1e4 / up
	}
}'

if have logcat; then
	section "low memory killer"
	# lmkd writes one line for each program it ends, with the name in
	# single quotes: Kill <name> (<pid>), uid ..., oom_score_adj ... to
	# free ...kB rss, ...kB swap; reason: ... The numbers in the reason
	# differ from kill to kill; the count leaves them out. The last lines
	# of lmkd follow as they are, for an lmkd that words it differently.
	lmkd=$(logcat -d -s lowmemorykiller 2>/dev/null | grep -F "lowmemorykiller")
	kills=$(echo "$lmkd" | grep -e "Kill '" -e "Killing '")
	if [ -n "$kills" ]; then
		echo "kills in the log: $(echo "$kills" | grep -c "")"
		echo "by reason:"
		echo "$kills" | awk '{
	r = "(no reason given)"
	if (match($0, /reason: /))
		r = substr($0, RSTART + 8)
	gsub(/[0-9]+/, "N", r)
	count[r]++
}
END {
	for (r in count)
		printf "%d %s\n", count[r], r
}' | sort -rn | head -n 6
	else
		echo "kills in the log: 0"
	fi
	if [ -n "$lmkd" ]; then
		echo "the last lines of lmkd:"
		echo "$lmkd" | tail -n 10
	fi
	echo "the last kills in the event log (killinfo):"
	logcat -d -b events -s killinfo 2>/dev/null | grep -F "killinfo" | tail -n 4
fi

if have dmesg; then
	section "kernel log"
	log=$(dmesg 2>/dev/null)
	for p in "alloc stall" "low file detected" "psi: update_triggers" \
		"Out of memory" "cma: .*alloc failed" "page allocation failure" \
		"drop_caches: "; do
		echo "lines with \"$p\": $(echo "$log" | grep -c -e "$p")"
	done
	# The kernel names the program that empties the page cache.
	echo "$log" | grep -e "alloc stall" -e "Out of memory" -e "alloc failed" \
		-e "page allocation failure" -e "drop_caches: " | tail -n 16
fi

section "pressure"
show /proc/pressure/memory /proc/pressure/io /proc/pressure/cpu

section "swap and zram"
show /proc/swaps
for f in disksize comp_algorithm backing_dev mm_stat bd_stat writeback_limit \
	writeback_limit_enable; do
	if [ -r "$R/sys/block/zram0/$f" ]; then
		echo "zram0/$f: $(cat "$R/sys/block/zram0/$f" 2>/dev/null)"
	else
		echo "zram0/$f: not there"
	fi
done
echo "mm_stat is: orig_data_size compr_data_size mem_used_total mem_limit mem_used_max same_pages pages_compacted huge_pages"
show_dir /sys/module/zram/parameters

section "vmstat"
if [ -r "$R/proc/vmstat" ]; then
	grep -E '^(nr_free_pages|nr_free_cma|nr_zspages|nr_(in)?active_(anon|file)|nr_unevictable|nr_slab_|nr_kernel_stack|nr_page_table_pages|nr_shmem|nr_mapped|nr_file_pages|nr_dirty|nr_writeback|nr_isolated|pswp|pgpg|pgfault|pgmajfault|pgscan|pgsteal|pgrefill|pgactivate|pgdeactivate|pglazyfree|allocstall|pageoutrun|kswapd_|slabs_scanned|workingset_|compact_|oom_kill|pgmigrate|cma_alloc|drop_|swap_ra|pgskip)' \
		"$R/proc/vmstat"
else
	echo "-- /proc/vmstat: not there"
fi

section "zones (pages of 4 KB)"
if [ -r "$R/proc/zoneinfo" ]; then
	awk '
function out() {
	if (man == "0")
		return
	printf "%-8s free %s min %s low %s high %s managed %s free_cma %s\n",
		z, free, min, low, high, man, cma
}
/^Node/ { if (z != "") out(); z = $4; free = min = low = high = man = cma = "?" }
$1 == "pages" && $2 == "free" { free = $3 }
$1 == "min" { min = $2 }
$1 == "low" { low = $2 }
$1 == "high" { high = $2 }
$1 == "managed" { man = $2 }
$1 == "nr_free_cma" { cma = $2 }
END { if (z != "") out() }' "$R/proc/zoneinfo"
else
	echo "-- /proc/zoneinfo: not there"
fi

section "kernel threads and lmkd"
show_threads 'kswapd0|kcompactd0|zram0_wbd|lmkd'

section "programs with the most memory (kB): in RAM + in swap, in RAM, in swap, oom_score_adj, pid, name"
cat "$R"/proc/[0-9]*/status 2>/dev/null | awk '
function out() { if (rss + swp > 0) printf "%d %d %d %d\n", rss + swp, rss, swp, pid }
/^Name:/ { if (seen) out(); seen = 1; rss = 0; swp = 0; pid = 0 }
/^Pid:/ { pid = $2 }
/^VmRSS:/ { rss = $2 }
/^VmSwap:/ { swp = $2 }
END { if (seen) out() }' | sort -rn | head -n 25 | while read -r sum rss swp pid; do
	adj=$(cat "$R/proc/$pid/oom_score_adj" 2>/dev/null)
	name=""
	# All three digits for the zero byte and the newline: after "\0" the
	# tr of toybox takes the next backslash for one more digit, and then
	# it is the letter n that becomes a space.
	[ -r "$R/proc/$pid/cmdline" ] &&
		name=$(tr '\000\012' '  ' < "$R/proc/$pid/cmdline" | cut -d' ' -f1)
	[ -n "$name" ] || name=$(cat "$R/proc/$pid/comm" 2>/dev/null)
	echo "$sum $rss $swp ${adj:-?} $pid ${name:-?}"
done

section "memory"
show /proc/meminfo

section "kernel memory: the largest slab caches (kB)"
if [ -r "$R/proc/slabinfo" ]; then
	awk 'NR > 2 { printf "%.0f %s\n", $(NF - 1) * $6 * 4, $1 }' "$R/proc/slabinfo" |
		sort -rn | head -n 12
else
	echo "-- /proc/slabinfo: not there"
fi

section "vmalloc: who holds the most (kB)"
if [ -r "$R/proc/vmallocinfo" ]; then
	# Only what is backed by pages of RAM, by the function that asked.
	awk '{
	pages = 0
	for (i = 3; i <= NF; i++)
		if ($i ~ /^pages=/) {
			split($i, a, "=")
			pages = a[2]
		}
	if (pages == 0)
		next
	who = $3
	if (who ~ /^pages=/)
		who = "(not named)"
	sub(/\+0x.*/, "", who)
	kb[who] += pages * 4
	total += pages * 4
}
END {
	printf "%.0f in all\n", total
	for (w in kb)
		printf "%.0f %s\n", kb[w], w
}' "$R/proc/vmallocinfo" | sort -rn | head -n 16
else
	echo "-- /proc/vmallocinfo: not there"
fi

section "graphics buffers (dma-buf)"
if [ -d "$R/sys/kernel/dmabuf/buffers" ]; then
	cat "$R"/sys/kernel/dmabuf/buffers/*/size 2>/dev/null |
		awk '{ s += $1; n++ } END { printf "%d buffers, %.0f MB\n", n, s / 1048576 }'
else
	echo "-- /sys/kernel/dmabuf/buffers: not there"
fi

section "GPU driver (pages of 4 KB)"
if [ -r "$R/proc/mtk_mali/gpu_memory" ]; then
	# The first line is the sum; the others are one for each user of
	# the GPU, with the id of the program at the end.
	head -n 1 "$R/proc/mtk_mali/gpu_memory"
	tail -n +2 "$R/proc/mtk_mali/gpu_memory" | awk '{ print $2, $3 }' | sort -rn | head -n 8
else
	echo "-- /proc/mtk_mali/gpu_memory: not there"
fi

section "sysctl"
# A dirty ratio reads 0 while the limit is set in bytes, so both are shown.
for f in swappiness page-cluster watermark_scale_factor watermark_boost_factor \
	extra_free_kbytes min_free_kbytes compaction_proactiveness dirty_ratio \
	dirty_bytes dirty_background_ratio dirty_background_bytes \
	vfs_cache_pressure overcommit_memory mmap_readaround_limit; do
	echo "vm.$f = $(cat "$R/proc/sys/vm/$f" 2>/dev/null || echo "not there")"
done

section "kernel switches"
show_dir /sys/kernel/mm/vmscan
show_dir /sys/module/helioz_mm/parameters
show_dir /sys/module/trace_mmstat/parameters

if have getprop; then
	section "properties"
	getprop | grep -i -E 'lmk|zram|ram_expand|dha_|chimera|low_ram|config\.swap'
fi

section "boot arguments about memory"
if [ -r "$R/proc/cmdline" ]; then
	# Only these: the rest of the line holds serial numbers.
	tr ' ' '\n' < "$R/proc/cmdline" |
		grep -E '^(cma|mem|memmap|vmalloc|page_owner|page_pinner|slub_[a-z_]*|slab_[a-z_]*|kasan[.a-z_]*|init_on_alloc|init_on_free|log_buf_len|kswapd_per_node|transparent_hugepage|cgroup_disable|cgroup\.memory|swapaccount|stack_depot_disable|trace_buf_size|trace_event|rodata|swiotlb|helioz_mm\.[a-z_]*|zram\.[a-z_]*)=' ||
		echo "none of them is set"
	# The kernel keeps 4095 characters of what its configuration and the
	# bootloader give it, and drops what is behind them without a word.
	awk '{ n += length($0) } END { printf "the whole line: %d of at most 4095 characters\n", n }' \
		"$R/proc/cmdline"
else
	echo "-- /proc/cmdline: not there"
fi

section "memory cgroups"
if [ -r "$R/proc/cgroups" ]; then
	grep -E '^(#|memory)' "$R/proc/cgroups"
else
	echo "-- /proc/cgroups: not there"
fi

section "CMA areas"
# With debugfs mounted: the pages of each area, how many of them its owner
# has taken (what is lent to programs in the meantime does not count), and
# the largest piece the owner could still get.
found=""
for d in "$R"/sys/kernel/debug/cma/cma-*; do
	[ -r "$d/count" ] || continue
	found=1
	echo "${d##*/cma-}: pages $(cat "$d/count" 2>/dev/null) used $(cat "$d/used" 2>/dev/null)" \
		"maxchunk $(cat "$d/maxchunk" 2>/dev/null)"
done
[ -n "$found" ] || echo "-- /sys/kernel/debug/cma: not there (debugfs is not mounted)"
if [ -d "$R/sys/kernel/mm/cma" ]; then
	for d in "$R"/sys/kernel/mm/cma/*; do
		[ -d "$d" ] || continue
		echo "${d##*/}: alloc_pages_success $(cat "$d/alloc_pages_success" 2>/dev/null)" \
			"alloc_pages_fail $(cat "$d/alloc_pages_fail" 2>/dev/null)"
	done
else
	echo "-- /sys/kernel/mm/cma: not there; cma_alloc_success and cma_alloc_fail of the vmstat part count all areas"
fi

section "kernel modules"
if [ -r "$R/proc/modules" ]; then
	awk '{ n++; s += $2 } END { printf "%d modules, %.1f MB\n", n, s / 1048576 }' "$R/proc/modules"
	echo "the largest (kB):"
	awk '{ printf "%.0f %s\n", $2 / 1024, $1 }' "$R/proc/modules" | sort -rn | head -n 12
else
	echo "-- /proc/modules: not there"
fi

section "trace buffers (kB)"
found=""
for d in "$R"/sys/kernel/tracing "$R"/sys/kernel/tracing/instances/*; do
	[ -r "$d/buffer_total_size_kb" ] || continue
	found=1
	echo "${d#"$R"/sys/kernel/}: $(cat "$d/buffer_total_size_kb" 2>/dev/null)"
done
[ -n "$found" ] || echo "-- /sys/kernel/tracing: not there"

section "reserved before Linux starts"
show /proc/memsize/reserved

echo
echo "== end of the report =="
