// SPDX-License-Identifier: GPL-2.0
/*
 * HelioZ CPU overclock for MediaTek SoCs whose CPU frequency is set by
 * firmware ("mediatek,cpufreq-hw"). Written for the MT6789 (Helio G99).
 *
 * The MCUPM firmware owns the CPU PLLs and the CPU voltage rails. For every
 * performance domain it publishes a table of operating points in a shared
 * SRAM (CSRAM): one 32 bit word per row, frequency in bits 11:0 (MHz),
 * voltage in bits 28:12 (10 uV). The cpufreq driver, mediatek-cpufreq-hw,
 * copies the frequencies once when it is probed. From then on the kernel
 * only writes the number of the row it wants, and the firmware does the rest.
 *
 * Row 0 is the fastest operating point. This code rewrites the frequency of
 * row 0 in CSRAM, and on request raises its voltage, so that the firmware
 * finds the new values when row 0 is asked for. One row per domain is all
 * there is to it.
 *
 * The firmware has the last word: its heat and power control may run a
 * domain slower than the row that is asked for, and nothing in the kernel
 * shows that. So the clock is measured, with a timed loop on the CPUs. A
 * frequency is taken only if the cores are seen to run at it, and while the
 * firmware does not deliver it the stock row is put back: an overclock that
 * exists in the table only costs the speed of the stock row.
 *
 * The phone keeps its stock mediatek-cpufreq-hw.ko (vendor_boot ramdisk).
 * This code is part of the kernel image and changes, in this order,
 *   - row 0 in CSRAM: what the hardware is asked to do, and
 *   - row 0 of the stock driver's frequency table and cpuinfo.max_freq:
 *     what cpufreq and user space see.
 * Row 0 is only written while the domain is on another row.
 *
 * The Energy Model is left alone on purpose. The scheduler and the MediaTek
 * governor pick a row by capacity, from a table the firmware publishes
 * separately, so the top row is used in the same situations as before; it is
 * only faster. A frequency limit that used to allow the top row, such as a
 * power budget worked out from the Energy Model, now ends below it and would
 * leave the governor the row before, which is slower than the stock top row.
 * While such a limit is in force the stock row is put back as well.
 *
 * Nothing is written until a frequency or a voltage is asked for.
 *
 *   /sys/module/helioz_cpu_oc/parameters/
 *     little_khz, big_khz   frequency of the top row in kHz, 0 = stock
 *     little_uv, big_uv     lowest voltage of the top row in uV, 0 = leave
 *                           the voltage to the firmware
 *     check                 N: keep a frequency without measuring the clock
 *     status                what is set and what the hardware reports
 *     log                   the newest messages of this code
 *
 * The four values are also accepted on the kernel command line with the
 * prefix "helioz_cpu_oc.", and Kconfig can give them a value for boot.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/helioz_limits.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/pm_qos.h>
#include <linux/rcupdate.h>
#include <linux/regulator/consumer.h>
#include <linux/sched.h>
#include <linux/sched/stat.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <trace/hooks/cpufreq.h>
#include <trace/hooks/power.h>

/* The register block of one domain, as mediatek-cpufreq-hw.c lays it out. */
#define REG_LUT			0x00	/* up to 32 rows of 4 bytes, fastest first */
#define REG_PERF_STATE		0x88	/* the row the kernel asks for */
#define REG_HW_STATE		0x8c	/* bit 0: DVFS on, bit 1: SVS on */
#define REG_LATENCY		0x114	/* time a change of the row takes, in us */
#define DOMAIN_MIN_SIZE		0x118

#define LUT_ROWS		32
#define LUT_ROW_SIZE		4
#define LUT_FREQ		GENMASK(11, 0)	/* MHz */
#define LUT_VOLT		GENMASK(28, 12)	/* 10 uV */

/* Limits that hold whatever Kconfig says: they catch a mistyped digit. */
#define OC_ABS_MAX_KHZ		3500000U
#define OC_ABS_MAX_UV		1200000U
/* What a CPU rail can plausibly be at; used to recognise the voltage column. */
#define OC_SANE_MIN_UV		300000U
#define OC_SANE_MAX_UV		1300000U

/* How often to look whether the domain has left the top row, 1 to 2 ms apart. */
#define OC_HOLD_TRIES		150

#define STOCK_DRIVER		"mtk-cpufreq-hw"

/* The newest messages are kept for "log": the kernel log is soon overwritten. */
#define OC_LOG_LINES		16
#define OC_LOG_LEN		160

/* Measuring the clock, see oc_look(). */
#define OC_SPIN_NS		100000	/* length of one timed run of the loop */
#define OC_SPIN_PPM		1000000	/* cycles per pass in millionths, a first guess */
#define OC_WARM			3	/* runs of that length before a timed one */
#define OC_RUNS			8	/* timed runs of one look */
#define OC_RUN_GAP_US		2000	/* from one run to the next */
#define OC_LOOKS		4	/* looks that a verdict takes */
#define OC_LOOK_AGE		(10 * HZ)	/* further apart they say nothing together */
#define OC_WATCH		HZ	/* a top row in use is looked at this often */
#define OC_TIMING_RETRY		(60 * HZ)	/* from one try to time the loop to the next */

/* What a look has to show, in per cent. */
#define OC_ASKED_PCT		97	/* of the frequency asked for: the firmware runs it */
#define OC_GAIN_PCT		102	/* of the stock frequency: worth having */
#define OC_STARVED_PCT		97	/* of the stock frequency, or the firmware holds back */

/* A row that was taken out is tried again after so many seconds. */
#define OC_RETRY_MIN		30
#define OC_RETRY_MAX		480	/* doubled each time up to this */
#define OC_CALM			(120 * HZ)	/* delivered this long: OC_RETRY_MIN again */

/*
 * What the firmware's heat control says, in the memory it shares with
 * thermal_interface.ko (drivers/thermal/mediatek/thermal_interface.h). The
 * values are read for "status" and for nothing else.
 */
#define THERM_TTJ		0x100	/* temperature it keeps the CPUs below */
#define THERM_BUDGET		0x110	/* power it may let the CPUs use */
#define THERM_LIMIT_FREQ	0x200	/* per cluster: the frequency it limits to, */
#define THERM_CUR_FREQ		0x210	/* the frequency it runs, */
#define THERM_MAX_TEMP		0x220	/* the hottest core, */
#define THERM_LIMIT_OPP		0x260	/* and the row it limits to */
#define THERM_MIN_SIZE		0x270
#define THERM_UNSET		0x27bc86aa	/* what a value holds until it is set */

/*
 * The clock a domain runs at, read the way MediaTek's debug driver does
 * (cpufreq_v1): ARMPLL_*_CON1 holds a 22 bit divider with 14 fraction bits
 * for 26 MHz and a post divider; a second divider sits behind the PLL.
 */
#define PLL_PCW			GENMASK(21, 0)
#define PLL_POSDIV		GENMASK(26, 24)
#define CLK_DIV			GENMASK(21, 17)

/* Around a suspend the firmware gets its own row back. */
enum {
	OC_ACTIVE,		/* the switch hook keeps row 0 as asked for */
	OC_PARKED,		/* row 0 is the firmware's, the hook stays away */
	OC_RESUMED,		/* the hook puts the row back on its next use */
};

/* A request for a maximum below the top row, see oc_who_note(). */
struct oc_who {
	struct freq_qos_request *req;	/* only compared, never followed */
	int khz;
	unsigned long when;
	unsigned long caller[2];	/* where the request was made */
	pid_t pid;
	char comm[TASK_COMM_LEN];
};

struct oc_dom {
	const char *name;
	struct cpumask cpus;
	struct device_node *np;		/* the performance controller */
	int index;			/* domain number, also its "reg" entry */
	void __iomem *base;
	unsigned int max_khz;		/* highest frequency that is accepted */
	unsigned int want_khz;		/* asked for, 0 = stock */
	unsigned int want_uv;		/* asked for, 0 = the firmware's */

	/* Learnt from the driver's table; valid once @known is set. */
	bool known;
	bool attached;			/* a policy of the stock driver exists */
	bool volt_ok;			/* the voltage column looks like one */
	unsigned int rows;
	unsigned int stock_khz;		/* row 0 as the firmware wrote it */
	unsigned int stock_uv;
	unsigned int row1_khz;

	/*
	 * What row 0 has to hold, as field values; 0 leaves a field to the
	 * firmware. The switch hook reads these without a lock: they only
	 * change while the domain cannot ask for row 0.
	 */
	u32 set_mhz;
	u32 set_volt;
	int park;			/* OC_ACTIVE, OC_PARKED or OC_RESUMED */
	unsigned int cur_khz;		/* row 0 of the driver's table */
	unsigned int cur_uv;		/* 0 = the firmware's */
	unsigned int freq_rewrites;	/* times the firmware had put its */
	unsigned int volt_rewrites;	/* own value back */

	int error;			/* result of the last request */
	struct freq_qos_request cap;	/* keeps the domain off row 0 */
	bool pm_cap;			/* @cap is held for a suspend */
	struct cpufreq_policy *policy;	/* while @attached, under oc_lock */
	struct freq_constraints *qos;	/* its limits; only compared */
	struct freq_qos_request *user_max;	/* scaling_max_freq of the policy */
	struct work_struct follow;
	/* Who last asked for less than the top row: a driver, user space. */
	struct oc_who who[2];

	/* The clock as measured, see oc_look(). */
	unsigned int spin_ppm;		/* cycles per pass of the loop, in millionths */
	bool timing_tried;
	unsigned long timing_at;	/* when timing the loop was last tried */
	struct freq_qos_request push;	/* takes the domain to a row for a look */
	unsigned int seen[OC_LOOKS];	/* the clock on the top row, newest looks */
	unsigned int nseen;
	unsigned long seen_at;
	unsigned int top_khz;		/* their mean, 0 until there are enough */
	unsigned int top_set_khz;	/* the row they were taken on */
	unsigned long top_at;
	unsigned int tried_khz;		/* what the cores reached when the row was set */

	/* A top row that does not pay goes out for a while, see oc_watch(). */
	bool paused;			/* the stock row is in, @want_khz waits */
	unsigned int limit_khz;		/* the limit that is in the way, or 0: */
	struct oc_dom *held;		/* the domain the firmware held back, */
	unsigned int held_khz;		/* and at what */
	unsigned int retry;		/* seconds between two tries */
	unsigned long retry_at;
	unsigned long since;		/* when the row was last put in */
	unsigned int refused_khz;	/* a request that was not taken, and */
	unsigned int refused_seen;	/* what the cores ran at or the limit */

	/* For "status" only; any of them may be missing. */
	void __iomem *pll;
	void __iomem *clk_div;
	const char *rail;
};

static struct oc_dom oc_doms[] = {
	{
		.name = "little",
		.max_khz = CONFIG_HELIOZ_CPU_OC_LITTLE_MAX_KHZ,
		.want_khz = CONFIG_HELIOZ_CPU_OC_LITTLE_BOOT_KHZ,
		.want_uv = CONFIG_HELIOZ_CPU_OC_LITTLE_BOOT_UV,
	},
	{
		.name = "big",
		.max_khz = CONFIG_HELIOZ_CPU_OC_BIG_MAX_KHZ,
		.want_khz = CONFIG_HELIOZ_CPU_OC_BIG_BOOT_KHZ,
		.want_uv = CONFIG_HELIOZ_CPU_OC_BIG_BOOT_UV,
	},
};

#define for_each_oc_dom(d) \
	for ((d) = oc_doms; (d) < oc_doms + ARRAY_SIZE(oc_doms); (d)++)

/*
 * Lock order: policy->rwsem, then oc_lock. The cpufreq core calls the policy
 * notifier with policy->rwsem held, so every other path takes it first too.
 */
static DEFINE_MUTEX(oc_lock);
static int oc_state;		/* 0: booting, 1: ready, < 0: not available */
static bool oc_suspending;	/* from the notice of a suspend to its end */
static unsigned int oc_changes;	/* times a row 0 was set */
static bool oc_readback_tried;
static void __iomem *oc_therm;	/* the firmware's heat control, for "status" */

/*
 * A frequency stays in the top row only while the CPUs are measured to run
 * at it. Off, a row is kept whatever the firmware makes of it.
 */
static bool oc_check = true;
module_param_named(check, oc_check, bool, 0644);

static void oc_watch(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(oc_watch_work, oc_watch);

static DEFINE_SPINLOCK(oc_who_lock);	/* oc_dom.who */
static DEFINE_SPINLOCK(oc_log_lock);
static unsigned int oc_log_next;
static struct {
	unsigned long when;
	char text[OC_LOG_LEN];
} oc_log[OC_LOG_LINES];

/* A message for the kernel log and for "log". */
static __printf(2, 3) void oc_log_add(int level, const char *fmt, ...)
{
	char text[OC_LOG_LEN];
	unsigned long flags;
	unsigned int slot;
	va_list args;
	int len;

	va_start(args, fmt);
	len = vscnprintf(text, sizeof(text), fmt, args);
	va_end(args);
	if (len && text[len - 1] == '\n')
		text[--len] = '\0';

	if (level <= 3)
		pr_err("%s\n", text);
	else if (level == 4)
		pr_warn("%s\n", text);
	else
		pr_info("%s\n", text);

	spin_lock_irqsave(&oc_log_lock, flags);
	slot = oc_log_next++ % OC_LOG_LINES;
	oc_log[slot].when = jiffies;
	memcpy(oc_log[slot].text, text, len + 1);
	spin_unlock_irqrestore(&oc_log_lock, flags);
}

#define oc_err(fmt, ...)	oc_log_add(3, fmt, ##__VA_ARGS__)
#define oc_warn(fmt, ...)	oc_log_add(4, fmt, ##__VA_ARGS__)
#define oc_info(fmt, ...)	oc_log_add(6, fmt, ##__VA_ARGS__)

static inline u32 lut_mhz(u32 raw)
{
	return FIELD_GET(LUT_FREQ, raw);
}

static inline u32 lut_volt(u32 raw)
{
	return FIELD_GET(LUT_VOLT, raw);
}

static inline bool oc_on_top_row(struct oc_dom *d)
{
	return readl(d->base + REG_PERF_STATE) == 0;
}

static unsigned int oc_max_uv(struct oc_dom *d)
{
	return min(d->stock_uv + CONFIG_HELIOZ_CPU_OC_MAX_BOOST_UV, OC_ABS_MAX_UV);
}

/*
 * Make sure row 0 holds what was asked for, and return the bits that had to
 * be put back. A voltage is a lower bound: where the firmware has set more,
 * for instance in the cold, its value stays.
 */
static u32 oc_row0_assert(struct oc_dom *d)
{
	u32 mhz = READ_ONCE(d->set_mhz), volt = READ_ONCE(d->set_volt);
	void __iomem *reg = d->base + REG_LUT;
	u32 raw = readl(reg), new = raw;

	if (mhz && lut_mhz(raw) != mhz)
		new = (new & ~LUT_FREQ) | FIELD_PREP(LUT_FREQ, mhz);
	if (volt && lut_volt(raw) < volt)
		new = (new & ~LUT_VOLT) | FIELD_PREP(LUT_VOLT, volt);
	if (new != raw)
		writel(new, reg);

	return raw ^ new;
}

/*
 * Called by the cpufreq core just before the driver is given a new frequency.
 * A frequency above row 1 means row 0.
 *
 * The firmware may write its own table again at any time, for instance when
 * a cluster was switched off, or when it adjusts the voltages. The kernel
 * would then count on a frequency that the hardware does not run at. So the
 * row is checked at the one moment that matters: right before it is used.
 * Runs with interrupts off, for every change of frequency.
 */
static void oc_switch_hook(void *unused, struct cpufreq_policy *policy,
			   unsigned int target_freq, unsigned int old_target_freq)
{
	struct oc_dom *d;
	int park;
	u32 diff;

	for_each_oc_dom(d) {
		if (!(READ_ONCE(d->set_mhz) | READ_ONCE(d->set_volt)) ||
		    target_freq <= READ_ONCE(d->row1_khz) ||
		    !cpumask_test_cpu(policy->cpu, &d->cpus))
			continue;

		park = READ_ONCE(d->park);
		if (park == OC_PARKED || oc_on_top_row(d))
			return;

		diff = oc_row0_assert(d);
		if (park == OC_RESUMED) {
			/* Putting the row back after a suspend is no rewrite. */
			cmpxchg(&d->park, OC_RESUMED, OC_ACTIVE);
			return;
		}
		if (diff & LUT_FREQ)
			d->freq_rewrites++;
		if (diff & LUT_VOLT)
			d->volt_rewrites++;
		return;
	}
}

/*
 * Put @mhz and @volt into row 0; 0 leaves a field as it is. The fields are
 * read back, and row 0 is restored if they did not arrive.
 */
static int oc_row0_put(struct oc_dom *d, u32 mhz, u32 volt)
{
	void __iomem *reg = d->base + REG_LUT;
	u32 raw = readl(reg), new = raw;

	if (mhz)
		new = (new & ~LUT_FREQ) | FIELD_PREP(LUT_FREQ, mhz);
	if (volt)
		new = (new & ~LUT_VOLT) | FIELD_PREP(LUT_VOLT, volt);
	if (new == raw)
		return 0;

	writel(new, reg);
	if (readl(reg) == new)
		return 0;

	writel(raw, reg);
	return -EIO;
}

/*
 * The voltage the firmware has for row 0: what the row holds, or the stock
 * value where the row holds ours.
 */
static u32 oc_fw_volt(struct oc_dom *d)
{
	u32 volt = lut_volt(readl(d->base + REG_LUT));

	return d->set_volt && volt == d->set_volt ? d->stock_uv / 10 : volt;
}

/* Give the fields this code has set back to the firmware. */
static int oc_row0_restore(struct oc_dom *d)
{
	return oc_row0_put(d, d->set_mhz ? d->stock_khz / 1000 : 0,
			   d->set_volt ? oc_fw_volt(d) : 0);
}

/*
 * Learn the table of a domain, or refuse it. The stock driver must be the
 * one in charge and its table must be the CSRAM table, row for row: only
 * then is it certain that its row 0 is the row this code rewrites.
 */
static int oc_discover(struct oc_dom *d, struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *table = policy->freq_table;
	const char *driver = cpufreq_get_current_driver();
	unsigned int row, khz, uv, prev_khz = 0, prev_uv = UINT_MAX;
	unsigned int top_uv = 0;
	bool volt_ok = true;
	struct resource res;
	u32 raw;

	if (!driver || strcmp(driver, STOCK_DRIVER) || !table)
		return -ENODEV;
	if (policy->freq_table_sorted != CPUFREQ_TABLE_SORTED_DESCENDING)
		return -EINVAL;
	if (d->known && table[0].frequency != d->cur_khz)
		return -EINVAL;

	if (!d->base) {
		if (of_address_to_resource(d->np, d->index, &res) ||
		    resource_size(&res) < DOMAIN_MIN_SIZE)
			return -ENXIO;
		/* Not requested: the stock driver claims this region itself. */
		d->base = ioremap(res.start, resource_size(&res));
		if (!d->base)
			return -ENOMEM;
	}

	/* The driver stops at the first frequency that repeats; so does this. */
	for (row = 0; row < LUT_ROWS; row++) {
		raw = readl(d->base + REG_LUT + row * LUT_ROW_SIZE);
		khz = lut_mhz(raw) * 1000;
		uv = lut_volt(raw) * 10;
		if (khz == prev_khz)
			break;
		prev_khz = khz;

		/*
		 * Row 0 of a table that is already known may differ: then it
		 * holds the firmware's values at the moment, and the switch
		 * hook writes ours again when the row is used.
		 */
		if (table[row].frequency != khz && (row || !d->known))
			return -EINVAL;

		if (uv < OC_SANE_MIN_UV || uv > OC_SANE_MAX_UV || uv > prev_uv)
			volt_ok = false;
		prev_uv = uv;
		if (row == 0)
			top_uv = uv;
	}

	if (row < 2 || table[row].frequency != CPUFREQ_TABLE_END)
		return -EINVAL;

	if (!d->known) {
		d->stock_khz = table[0].frequency;
		d->stock_uv = top_uv;
		d->volt_ok = volt_ok;
		d->row1_khz = table[1].frequency;
		d->cur_khz = d->stock_khz;
		d->known = true;
		oc_info("%s (cpu %*pbl): %u rows, stock top row %u kHz, up to %u kHz accepted\n",
			d->name, cpumask_pr_args(&d->cpus), row, d->stock_khz,
			d->max_khz);
	}
	d->rows = row;

	return 0;
}

/* Turn a request into the values for row 0, or say why it cannot be done. */
static int oc_valid(struct oc_dom *d, unsigned int *khz, unsigned int *uv)
{
	*khz -= *khz % 1000;		/* a row holds MHz */
	if (!*khz)
		*khz = d->stock_khz;
	if (*khz < d->stock_khz || *khz > d->max_khz)
		return -ERANGE;

	*uv -= *uv % 10;
	if (*uv) {
		if (!d->volt_ok)
			return -EOPNOTSUPP;
		if (*uv < d->stock_uv || *uv > oc_max_uv(d))
			return -ERANGE;
	}

	return 0;
}

static long oc_nop(void *unused)
{
	return 0;
}

/* Give the firmware time to finish a change of the row. */
static void oc_settle(struct oc_dom *d)
{
	u32 us = clamp_t(u32, readl(d->base + REG_LATENCY), 1000, 10000) * 2;

	usleep_range(us, us + 1000);
}

/* Wake the next CPU of the policy, so that its governor runs. */
static void oc_poke(struct cpufreq_policy *policy, int *cpu)
{
	*cpu = cpumask_next(*cpu, policy->cpus);
	if (*cpu >= nr_cpu_ids)
		*cpu = cpumask_first(policy->cpus);
	work_on_cpu(*cpu, oc_nop, NULL);
	usleep_range(1000, 2000);
}

/*
 * The clock of a domain is measured, not read from a register: a short loop
 * is timed on one of its CPUs with interrupts off. What a pass of the loop
 * costs in cycles is learnt on stock rows, where the frequency is known
 * (oc_time_loop()). From then on the time the loop takes gives the frequency
 * the cores really run at, whatever the firmware does to get there.
 */
struct oc_probe {
	struct oc_dom *d;
	unsigned long warm;	/* passes before the time is taken */
	unsigned long passes;
	u64 ns;
	u32 row;		/* the row asked for from start to end, or U32_MAX */
};

/* What a look found. */
struct oc_seen {
	unsigned int runs;	/* runs that count */
	unsigned long passes;	/* length of a run */
	u64 ns_min;		/* the fastest run */
	unsigned int khz;	/* the clock: mean of the runs, */
	unsigned int khz_max;	/* and the fastest of them */
};

static noinline void oc_spin(unsigned long passes)
{
	while (passes--)
		barrier();
}

static void oc_probe_fn(void *data)
{
	struct oc_probe *p = data;
	u32 row = readl(p->d->base + REG_PERF_STATE);
	u64 start;

	oc_spin(p->warm);
	start = ktime_get_mono_fast_ns();
	oc_spin(p->passes);
	p->ns = ktime_get_mono_fast_ns() - start;
	p->row = readl(p->d->base + REG_PERF_STATE) == row ? row : U32_MAX;
}

/* Has @cpu work to do? Running this code is none. */
static bool oc_cpu_busy(int cpu)
{
	if (cpu == raw_smp_processor_id())
		return !single_task_running();

	return !idle_cpu(cpu);
}

/* A CPU of the domain to measure on: one that is busy, if there is one. */
static int oc_pick_cpu(struct oc_dom *d, bool busy_only)
{
	int cpu, any = -1;

	for_each_cpu_and(cpu, &d->cpus, cpu_online_mask) {
		if (oc_cpu_busy(cpu))
			return cpu;
		any = cpu;
	}

	return busy_only ? -1 : any;
}

/* The frequency of a row as the firmware has it. */
static unsigned int oc_row_khz(struct oc_dom *d, u32 row)
{
	return lut_mhz(readl(d->base + REG_LUT + row * LUT_ROW_SIZE)) * 1000;
}

/*
 * Look at the clock of a domain that is on @row: the loop is timed @runs
 * times, a few milliseconds apart, because the firmware may move the clock
 * in between. A run during which another row was asked for does not count.
 *
 * With @wake a CPU that is idle will do. It then runs the loop for a while
 * before the time is taken, so that it is well past waking up. Without, only
 * a CPU that is busy anyway is used.
 *
 * False if fewer than half of the runs count.
 */
static bool oc_look(struct oc_dom *d, u32 row, bool wake, unsigned int runs,
		    struct oc_seen *s)
{
	unsigned int ppm = d->spin_ppm ?: OC_SPIN_PPM, khz, i;
	struct oc_probe p = { .d = d };
	u64 sum = 0;
	int cpu;

	memset(s, 0, sizeof(*s));
	p.passes = clamp_t(u64, div_u64((u64)oc_row_khz(d, row) * OC_SPIN_NS, ppm),
			   10000, 1000000);
	p.warm = wake ? p.passes * OC_WARM : 0;
	s->passes = p.passes;

	for (i = 0; i < runs; i++) {
		if (i)
			usleep_range(OC_RUN_GAP_US, OC_RUN_GAP_US + 500);
		cpu = oc_pick_cpu(d, !wake);
		if (cpu < 0 || smp_call_function_single(cpu, oc_probe_fn, &p, 1))
			continue;
		if (p.row != row || !p.ns)
			continue;

		khz = div64_u64((u64)ppm * p.passes, p.ns);
		sum += khz;
		s->khz_max = max(s->khz_max, khz);
		s->ns_min = s->runs ? min(s->ns_min, p.ns) : p.ns;
		s->runs++;
	}
	if (!s->runs || s->runs * 2 < runs)
		return false;
	s->khz = div_u64(sum, s->runs);

	return true;
}

/*
 * Move the domain off row 0 and keep it off. The caller holds policy->rwsem
 * and oc_lock.
 *
 * A limit at row 1 does it: the governor obeys it the next time it runs, and
 * the switch hook is no longer interested in the domain. A governor that
 * follows the scheduler only runs when one of its CPUs has something to do,
 * so give them a piece of work in turn until the request for row 0 is gone.
 */
static int oc_hold(struct oc_dom *d, struct cpufreq_policy *policy)
{
	int i, ret, cpu = -1;

	if (policy_is_inactive(policy))
		return -ENODEV;

	if (!freq_qos_request_active(&d->cap)) {
		ret = freq_qos_add_request(&policy->constraints, &d->cap,
					   FREQ_QOS_MAX, d->row1_khz);
		if (ret < 0)
			return ret;
	}

	refresh_frequency_limits(policy);
	if (policy->max > d->row1_khz)
		return -EBUSY;
	/* Frequency changes that began under the old limit end here. */
	synchronize_rcu();

	for (i = 0; oc_on_top_row(d); i++) {
		if (i == OC_HOLD_TRIES) {
			pr_warn_ratelimited("%s: the governor does not leave the top row\n",
					    d->name);
			return -EBUSY;
		}
		oc_poke(policy, &cpu);
	}
	oc_settle(d);

	return 0;
}

static void oc_release(struct oc_dom *d, struct cpufreq_policy *policy)
{
	if (!d->pm_cap && freq_qos_request_active(&d->cap))
		freq_qos_remove_request(&d->cap);
	if (policy)
		refresh_frequency_limits(policy);
}

/*
 * helioz_limits.c can have cpufreq ignore the requests for a lower maximum
 * frequency. @cap is not one of them: the row it keeps the domain off is
 * being rewritten, or is not to be used over a suspend. cpufreq_set_policy()
 * asks for it here, with policy->rwsem held as it is wherever @cap changes.
 */
s32 helioz_cpu_oc_own_limit(struct cpufreq_policy *policy)
{
	struct oc_dom *d;

	for_each_oc_dom(d)
		if (READ_ONCE(d->cap.qos) == &policy->constraints)
			return READ_ONCE(d->cap.pnode.prio);

	return FREQ_QOS_MAX_DEFAULT_VALUE;
}

/* Take the domain to @row and see it arrive there; for oc_time_loop(). */
static bool oc_goto(struct oc_dom *d, struct cpufreq_policy *policy, u32 row)
{
	unsigned int khz = policy->freq_table[row].frequency;
	int i, cpu = -1;

	freq_qos_update_request(&d->cap, khz);
	freq_qos_update_request(&d->push, khz);
	refresh_frequency_limits(policy);
	if (policy->min != khz || policy->max != khz)
		return false;

	for (i = 0; readl(d->base + REG_PERF_STATE) != row && i < OC_HOLD_TRIES; i++)
		oc_poke(policy, &cpu);
	if (readl(d->base + REG_PERF_STATE) != row)
		return false;
	oc_settle(d);

	return true;
}

/*
 * Learn what a pass of the timing loop costs on the CPUs of the domain, in
 * millionths of a cycle. The domain is taken to two stock rows in turn and
 * the loop is timed on each. The two results have to agree. They do not if
 * the firmware runs one of the rows at another frequency than its table
 * says, which it does while it limits the domain; then nothing is learnt,
 * and nothing is measured until a later try works.
 *
 * The caller holds policy->rwsem and oc_lock and has the domain off row 0
 * with @cap in place, see oc_hold().
 */
static void oc_time_loop(struct oc_dom *d, struct cpufreq_policy *policy)
{
	u32 row = min_t(u32, 2, d->rows - 2);
	unsigned int cost[2] = { 0, 0 };
	bool first = !d->timing_tried;
	struct oc_seen s;
	int i;

	d->timing_tried = true;
	d->timing_at = jiffies;
	if (d->rows < 3 ||
	    freq_qos_add_request(&policy->constraints, &d->push, FREQ_QOS_MIN, 0) < 0)
		return;

	for (i = 0; i < 2; i++) {
		if (!oc_goto(d, policy, row + i) ||
		    !oc_look(d, row + i, true, OC_RUNS, &s))
			break;
		cost[i] = div64_u64((u64)oc_row_khz(d, row + i) * s.ns_min, s.passes);
	}

	freq_qos_remove_request(&d->push);
	freq_qos_update_request(&d->cap, d->row1_khz);
	refresh_frequency_limits(policy);

	if (!cost[0] || !cost[1] ||
	    (u64)(max(cost[0], cost[1]) - min(cost[0], cost[1])) * 50 > max(cost[0], cost[1])) {
		if (first)
			oc_info("%s: the clock cannot be measured yet (loop timed at %u and %u), trying again under load\n",
				d->name, cost[0], cost[1]);
		return;
	}
	d->spin_ppm = cost[0] / 2 + cost[1] / 2;
}

/*
 * Set row 0 to @khz and, if @uv is not 0, to at least @uv. The caller holds
 * policy->rwsem and oc_lock, and oc_valid() has passed the values.
 *
 * The domain is taken off row 0 first, so that the firmware is not using
 * the row while it changes and reads the new values when the row is asked
 * for again. A step down takes effect at once that way.
 *
 * @live is false while the cpufreq core is still creating the policy: no
 * governor runs yet, so the second row is asked for here, and the core takes
 * the frequency and its limits from the table afterwards.
 */
static int oc_set_row(struct oc_dom *d, struct cpufreq_policy *policy,
		      unsigned int khz, unsigned int uv, bool live)
{
	struct freq_qos_request *user_max = policy->max_freq_req;
	u32 mhz = khz == d->stock_khz ? 0 : khz / 1000, volt = uv / 10;
	unsigned int old_khz = d->cur_khz;
	u32 put_mhz, put_volt;
	struct oc_dom *o;
	int ret;

	if (khz == old_khz && uv == d->cur_uv)
		return 0;

	if (live) {
		ret = oc_hold(d, policy);
		if (ret)
			goto release;
		/* The new frequency will be measured; that takes the loop timed. */
		if (khz != old_khz && khz != d->stock_khz && !d->spin_ppm &&
		    READ_ONCE(oc_check))
			oc_time_loop(d, policy);
	} else if (oc_on_top_row(d)) {
		writel(1, d->base + REG_PERF_STATE);
		oc_settle(d);
	}

	/*
	 * A field that goes back to the firmware gets the firmware's value,
	 * and a voltage never lowers what the firmware has set.
	 */
	put_mhz = mhz ?: (d->set_mhz ? d->stock_khz / 1000 : 0);
	put_volt = volt || d->set_volt ? max(volt, oc_fw_volt(d)) : 0;
	ret = oc_row0_put(d, put_mhz, put_volt);
	if (ret) {
		oc_err("%s: CSRAM did not take the new top row\n", d->name);
		goto release;
	}

	WRITE_ONCE(d->set_mhz, mhz);
	WRITE_ONCE(d->set_volt, volt);
	WRITE_ONCE(d->park, OC_ACTIVE);
	WRITE_ONCE(d->cur_khz, khz);
	d->cur_uv = uv;
	d->since = jiffies;
	if (khz != old_khz)
		d->tried_khz = 0;
	/* What was seen so far was seen with other rows. */
	oc_changes++;
	for_each_oc_dom(o)
		o->nseen = 0;
	if (mhz)
		queue_delayed_work(system_freezable_power_efficient_wq,
				   &oc_watch_work, OC_WATCH);

	if (khz != old_khz) {
		policy->freq_table[0].frequency = khz;
		policy->cpuinfo.max_freq = khz;
		if (!live && policy->max == old_khz)
			policy->max = khz;
		/* A limit of user space that sat on the top row follows it. */
		if (user_max && freq_qos_request_active(user_max) &&
		    user_max->pnode.prio == old_khz)
			freq_qos_update_request(user_max, khz);
	}

	if (uv)
		oc_info("%s: top row %u kHz -> %u kHz, at least %u uV\n",
			d->name, old_khz, khz, uv);
	else
		oc_info("%s: top row %u kHz -> %u kHz, voltage left to the firmware\n",
			d->name, old_khz, khz);

release:
	if (live)
		oc_release(d, policy);

	return ret;
}

/*
 * A frequency limit at or above the stock top frequency used to mean "the
 * top row may be used". With a faster top row such a limit lies below the
 * row, and what is left to the governor is the row before it, which is
 * slower than the stock top row. Returns such a limit, or 0.
 *
 * Whoever sets the limit means the stock row; that is what the domain gets,
 * see oc_apply() and oc_watch().
 */
static unsigned int oc_limit_between(struct oc_dom *d, struct cpufreq_policy *policy)
{
	unsigned int max = READ_ONCE(policy->max);

	return max >= d->stock_khz && max < d->cur_khz ? max : 0;
}

/* The clock from which an overclocked top row is worth having. */
static unsigned int oc_worth_khz(struct oc_dom *d)
{
	return min(d->stock_khz / 100 * OC_GAIN_PCT, d->cur_khz / 100 * OC_ASKED_PCT);
}

/*
 * Take the domain to its top row for a moment and look at the clock there.
 * False if that cannot be done: another limit keeps the row out, or what
 * the loop costs is not known. The caller holds policy->rwsem and oc_lock.
 */
static bool oc_try_top(struct oc_dom *d, struct cpufreq_policy *policy, struct oc_seen *s)
{
	unsigned int khz = d->cur_khz;
	bool seen = false;
	int i, cpu = -1;

	if (!d->spin_ppm || policy_is_inactive(policy))
		return false;
	if (freq_qos_add_request(&policy->constraints, &d->push, FREQ_QOS_MIN, khz) < 0)
		return false;

	refresh_frequency_limits(policy);
	if (policy->min >= khz) {
		for (i = 0; !oc_on_top_row(d) && i < OC_HOLD_TRIES; i++)
			oc_poke(policy, &cpu);
		if (oc_on_top_row(d)) {
			oc_settle(d);
			seen = oc_look(d, 0, true, OC_RUNS, s);
		}
	}

	freq_qos_remove_request(&d->push);
	refresh_frequency_limits(policy);

	return seen;
}

/*
 * Set row 0 and, with a governor running, look whether the cores get the
 * new frequency. What the look has to show depends on who asks:
 *   - user space names a frequency. The firmware must be able to run it, or
 *     the request fails and the log says what the cores ran at instead;
 *   - a row that comes back after a pause (@again) has to beat the stock row
 *     at that moment, no more.
 * If it does not, row 0 gets back what it held. The caller holds
 * policy->rwsem and oc_lock, and oc_valid() has passed the values.
 */
static int oc_apply(struct oc_dom *d, struct cpufreq_policy *policy,
		    unsigned int khz, unsigned int uv, bool live, bool again)
{
	unsigned int old_khz = d->cur_khz, old_uv = d->cur_uv, seen, limit;
	struct oc_seen s;
	int ret;

	ret = oc_set_row(d, policy, khz, uv, live);
	if (ret || !live || khz == old_khz || khz == d->stock_khz)
		return ret;

	limit = oc_limit_between(d, policy);
	if (limit) {
		seen = limit;
		ret = -EAGAIN;
	} else {
		if (!READ_ONCE(oc_check) || !oc_try_top(d, policy, &s))
			return 0;
		seen = again ? s.khz : s.khz_max;
		if (seen >= (again ? oc_worth_khz(d) : khz / 100 * OC_ASKED_PCT)) {
			d->tried_khz = seen;
			return 0;
		}
		ret = -EREMOTEIO;
	}

	/* If the old row cannot go back in now, oc_watch() deals with this one. */
	if (oc_set_row(d, policy, old_khz, old_uv, true))
		return 0;

	if (again) {
		/* For "status": what keeps the row out now. */
		d->limit_khz = limit;
		d->held = d;
		d->held_khz = seen;
	} else if (limit) {
		d->refused_khz = khz;
		d->refused_seen = limit;
		oc_info("%s: %u kHz asked for while a limit of %u kHz is in force; top row back to %u kHz\n",
			d->name, khz, limit, old_khz);
	} else {
		d->refused_khz = khz;
		d->refused_seen = seen;
		oc_info("%s: %u kHz asked for, the cores run at about %u kHz; top row back to %u kHz\n",
			d->name, khz, seen, old_khz);
	}

	return ret;
}

static struct cpufreq_policy *oc_policy_get(struct oc_dom *d)
{
	struct cpufreq_policy *policy;
	int cpu;

	for_each_cpu(cpu, &d->cpus) {
		policy = cpufreq_cpu_get(cpu);
		if (policy)
			return policy;
	}

	return NULL;
}

/* A request from sysfs: a new frequency, or a new voltage if @is_uv. */
static int oc_request(struct oc_dom *d, bool is_uv, unsigned int val)
{
	struct cpufreq_policy *policy;
	unsigned int khz, uv;
	int ret;

	if (cpumask_empty(&d->cpus))
		return -ENODEV;

	policy = oc_policy_get(d);
	if (!policy) {
		/*
		 * Before the cpufreq driver is loaded the request is kept for
		 * the moment the policy appears. Later it means that all CPUs
		 * of the domain are offline.
		 */
		mutex_lock(&oc_lock);
		ret = d->known ? -ENODEV : 0;
		if (!ret && is_uv)
			d->want_uv = val;
		else if (!ret)
			d->want_khz = val;
		mutex_unlock(&oc_lock);
		return ret;
	}

	down_write(&policy->rwsem);
	mutex_lock(&oc_lock);
	khz = is_uv ? d->want_khz : val;
	uv = is_uv ? val : d->want_uv;
	if (!d->attached)
		ret = d->error ?: -ENODEV;
	else if (oc_suspending)
		ret = -EBUSY;
	else
		ret = oc_discover(d, policy);
	if (!ret)
		ret = oc_valid(d, &khz, &uv);
	if (!ret)
		ret = oc_apply(d, policy, khz, uv, true, false);
	if (!ret) {
		d->want_khz = khz == d->stock_khz ? 0 : khz;
		d->want_uv = uv;
		d->paused = false;
		d->limit_khz = 0;
		d->retry = 0;
	}
	if (d->attached)
		d->error = ret;
	mutex_unlock(&oc_lock);
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);

	return ret;
}

/* What the newest looks at a domain say, and what is done about it. */
enum { OC_FINE, OC_UNTIMED, OC_NO_GAIN, OC_STARVED };
enum { OC_TIME = 1, OC_PAUSE, OC_YIELD, OC_RESUME };

/*
 * Look at a domain that is busy on its top row, the stock one or ours, and
 * say what the newest looks add up to.
 */
static int oc_judge(struct oc_dom *d)
{
	unsigned int i, sum = 0;
	struct oc_seen s;

	if (!oc_on_top_row(d) || oc_pick_cpu(d, true) < 0)
		return OC_FINE;
	if (!d->spin_ppm)
		return OC_UNTIMED;
	/* A change of the row may still be under way. */
	oc_settle(d);
	if (!oc_on_top_row(d) || !oc_look(d, 0, false, OC_RUNS, &s))
		return OC_FINE;

	if (d->nseen && time_after(jiffies, d->seen_at + OC_LOOK_AGE))
		d->nseen = 0;
	d->seen[d->nseen++ % OC_LOOKS] = s.khz;
	d->seen_at = jiffies;
	if (d->nseen < OC_LOOKS)
		return OC_FINE;

	for (i = 0; i < OC_LOOKS; i++)
		sum += d->seen[i];
	d->top_khz = sum / OC_LOOKS;
	d->top_set_khz = d->cur_khz;
	d->top_at = jiffies;

	if (d->top_khz < d->stock_khz / 100 * OC_STARVED_PCT)
		return OC_STARVED;
	if (!d->set_mhz)
		return OC_FINE;
	if (d->top_khz < oc_worth_khz(d))
		return OC_NO_GAIN;
	if (time_after(jiffies, d->since + OC_CALM))
		d->retry = 0;

	return OC_FINE;
}

/* The limit of user space that sits on the stock top frequency goes up. */
static void oc_follow(struct oc_dom *d, struct cpufreq_policy *policy)
{
	struct freq_qos_request *req = policy->max_freq_req;

	if (req && freq_qos_request_active(req) && d->cur_khz > d->stock_khz &&
	    req->pnode.prio == d->stock_khz)
		freq_qos_update_request(req, d->cur_khz);
}

/*
 * Do what oc_watch() found necessary: time the loop, take our row out
 * because the firmware holds @held back (OC_PAUSE) or a limit lies between
 * the stock frequency and ours (OC_YIELD), or put it in again. Not if
 * somebody else has set a row since oc_watch() looked: @changes is
 * oc_changes as it was then, and as this leaves it.
 */
static void oc_turn(struct oc_dom *d, int what, struct oc_dom *held, unsigned int *changes)
{
	struct cpufreq_policy *policy = oc_policy_get(d);
	unsigned int khz, uv, limit;
	int ret;

	if (!policy)
		return;

	down_write(&policy->rwsem);
	mutex_lock(&oc_lock);
	if (!d->attached || oc_suspending || *changes != oc_changes ||
	    oc_discover(d, policy))
		goto unlock;

	switch (what) {
	case OC_TIME:
		d->timing_tried = true;
		d->timing_at = jiffies;
		if (!d->spin_ppm && !oc_hold(d, policy))
			oc_time_loop(d, policy);
		oc_release(d, policy);
		break;
	case OC_PAUSE:
		if (d->paused || !d->set_mhz ||
		    oc_set_row(d, policy, d->stock_khz, 0, true))
			break;
		d->paused = true;
		d->limit_khz = 0;
		d->held = held;
		d->held_khz = held->top_khz;
		d->retry = clamp_t(unsigned int, d->retry * 2, OC_RETRY_MIN, OC_RETRY_MAX);
		d->retry_at = jiffies + d->retry * HZ;
		if (held->top_khz < held->stock_khz / 100 * OC_STARVED_PCT)
			oc_info("%s: stock row for %u s: the firmware runs %s at about %u kHz, its stock top row is %u kHz\n",
				d->name, d->retry, held->name, held->top_khz, held->stock_khz);
		else
			oc_info("%s: stock row for %u s: of %u kHz the cores get about %u kHz, the stock row gives %u kHz\n",
				d->name, d->retry, d->want_khz, held->top_khz, d->stock_khz);
		break;
	case OC_YIELD:
		if (d->paused || !d->set_mhz)
			break;
		/* What user space wrote a moment ago may not have gone up yet. */
		oc_follow(d, policy);
		refresh_frequency_limits(policy);
		limit = oc_limit_between(d, policy);
		if (!limit || oc_set_row(d, policy, d->stock_khz, 0, true))
			break;
		d->paused = true;
		d->limit_khz = limit;
		d->retry = clamp_t(unsigned int, d->retry * 2, OC_RETRY_MIN, OC_RETRY_MAX);
		d->retry_at = jiffies + d->retry * HZ;
		oc_info("%s: stock row for %u s: a limit of %u kHz is in force, it lets the stock top row through and not %u kHz\n",
			d->name, d->retry, limit, d->want_khz);
		break;
	case OC_RESUME:
		if (!d->paused)
			break;
		khz = d->want_khz;
		uv = d->want_uv;
		ret = oc_valid(d, &khz, &uv);
		if (!ret)
			ret = oc_apply(d, policy, khz, uv, true, true);
		if (!ret) {
			d->paused = false;
			d->limit_khz = 0;
			oc_info("%s: top row at %u kHz again\n", d->name, khz);
			break;
		}
		d->retry = clamp_t(unsigned int, d->retry * 2, OC_RETRY_MIN, OC_RETRY_MAX);
		d->retry_at = jiffies + d->retry * HZ;
		break;
	}

	*changes = oc_changes;

unlock:
	mutex_unlock(&oc_lock);
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);
}

/*
 * Runs once a second while a frequency is set, and stops by itself.
 *
 * The firmware limits a domain when the chip gets too hot or draws too much,
 * and cpufreq does not see it: the row that is asked for stays the top one.
 * So every domain that is busy on its top row is measured. Two findings take
 * an overclocked row out, to be tried again later:
 *   - it runs no faster than the stock row would: that one row goes;
 *   - a domain runs below its stock frequency: every overclocked row goes.
 *     The heat is shared, and a top row that the firmware does not let the
 *     cores use costs speed: the next row is slower than the stock top row.
 * A third one needs no measuring: a frequency limit that allows the stock
 * top row and not ours, see oc_limit_between().
 */
static void oc_watch(struct work_struct *work)
{
	bool check = READ_ONCE(oc_check), any = false, asleep;
	int verdict[ARRAY_SIZE(oc_doms)], what;
	struct oc_dom *d, *starved = NULL;
	unsigned int changes;

	mutex_lock(&oc_lock);
	asleep = oc_suspending;
	changes = oc_changes;
	for_each_oc_dom(d)
		any |= d->attached && (d->set_mhz || d->paused);
	for_each_oc_dom(d) {
		verdict[d - oc_doms] = OC_FINE;
		if (any && check && !asleep && d->attached)
			verdict[d - oc_doms] = oc_judge(d);
		if (verdict[d - oc_doms] == OC_STARVED && !starved)
			starved = d;
	}
	mutex_unlock(&oc_lock);
	if (!any)
		return;

	for_each_oc_dom(d) {
		what = 0;
		mutex_lock(&oc_lock);
		if (!d->attached) {
			/* nothing to do */
		} else if (d->paused) {
			if ((!check && !d->limit_khz) ||
			    (!starved && time_after_eq(jiffies, d->retry_at)))
				what = OC_RESUME;
		} else if (check && d->set_mhz &&
			   (starved || verdict[d - oc_doms] == OC_NO_GAIN)) {
			what = OC_PAUSE;
		} else if (d->set_mhz && oc_limit_between(d, d->policy)) {
			what = OC_YIELD;
		}
		if (!what && verdict[d - oc_doms] == OC_UNTIMED &&
		    (!d->timing_tried || time_after(jiffies, d->timing_at + OC_TIMING_RETRY)))
			what = OC_TIME;
		mutex_unlock(&oc_lock);

		if (what)
			oc_turn(d, what, starved ?: d, &changes);
	}

	queue_delayed_work(system_freezable_power_efficient_wq, &oc_watch_work, OC_WATCH);
}

/*
 * Programs written for the stock table say "no limit" by writing the stock
 * top frequency to scaling_max_freq, some of them again and again. With a
 * faster top row that value has become a limit below it, which would shut
 * the row out for good. So a limit of user space at exactly the stock top
 * frequency is moved up to the top row; every other value is left alone.
 */
static void oc_follow_work(struct work_struct *work)
{
	struct oc_dom *d = container_of(work, struct oc_dom, follow);
	struct cpufreq_policy *policy = oc_policy_get(d);

	if (!policy)
		return;

	/* Whoever wrote the value holds policy->rwsem until it is in. */
	down_write(&policy->rwsem);
	mutex_lock(&oc_lock);
	if (d->user_max)
		oc_follow(d, policy);
	mutex_unlock(&oc_lock);
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);
}

/*
 * A limit has no name: cpufreq only knows the lowest maximum that anybody
 * asked for. So remember who asks for one below the top row, the newest
 * request of user space (scaling_max_freq) and the newest of a driver, for
 * "status". @req has let go when it asks for the top row or is removed.
 */
static void oc_who_note(struct freq_constraints *qos, struct freq_qos_request *req,
			bool limit, int value, void *caller0, void *caller1)
{
	char comm[TASK_COMM_LEN];
	struct oc_who *who;
	unsigned long flags;
	struct oc_dom *d;

	strscpy(comm, current->group_leader->comm, sizeof(comm));

	for_each_oc_dom(d) {
		if (!qos || qos != READ_ONCE(d->qos) || req == &d->cap)
			continue;

		who = &d->who[req == READ_ONCE(d->user_max)];
		spin_lock_irqsave(&oc_who_lock, flags);
		if (limit && value < (int)max(READ_ONCE(d->cur_khz), d->stock_khz)) {
			who->req = req;
			who->khz = value;
			who->when = jiffies;
			who->caller[0] = (unsigned long)caller0;
			who->caller[1] = (unsigned long)caller1;
			who->pid = task_tgid_nr(current);
			memcpy(who->comm, comm, sizeof(comm));
		} else if (who->req == req) {
			who->req = NULL;
		}
		spin_unlock_irqrestore(&oc_who_lock, flags);
		return;
	}
}

static void oc_qos_add_hook(void *unused, struct freq_constraints *qos,
			    struct freq_qos_request *req, enum freq_qos_req_type type,
			    int value, int ret)
{
	if (ret >= 0 && type == FREQ_QOS_MAX)
		oc_who_note(qos, req, true, value, __builtin_return_address(1),
			    __builtin_return_address(2));
}

static void oc_qos_remove_hook(void *unused, struct freq_qos_request *req)
{
	if (req->type == FREQ_QOS_MAX)
		oc_who_note(req->qos, req, false, 0, NULL, NULL);
}

/* Called for every change of a frequency limit, before it takes effect. */
static void oc_qos_hook(void *unused, struct freq_qos_request *req, int value)
{
	struct oc_dom *d;

	if (req->type == FREQ_QOS_MAX)
		oc_who_note(req->qos, req, true, value, __builtin_return_address(1),
			    __builtin_return_address(2));

	for_each_oc_dom(d) {
		if (req == READ_ONCE(d->user_max) && value == d->stock_khz &&
		    READ_ONCE(d->cur_khz) > d->stock_khz) {
			schedule_work(&d->follow);
			return;
		}
	}
}

/*
 * A policy was created: the stock driver has just read the table. This is
 * where the table is learnt, and where values that were given for boot are
 * put in, before the governor starts and before the core, the statistics and
 * user space take anything from the table.
 *
 * A policy that is removed takes its limits with it. Row 0 stays as it is,
 * in CSRAM and in the driver's table, so that the next policy finds the two
 * in agreement whether the driver reads the table again or not.
 */
static int oc_policy_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned int khz, uv;
	struct oc_dom *d;
	int ret;

	if (event != CPUFREQ_CREATE_POLICY && event != CPUFREQ_REMOVE_POLICY)
		return NOTIFY_DONE;

	for_each_oc_dom(d) {
		if (!cpumask_intersects(policy->related_cpus, &d->cpus))
			continue;

		mutex_lock(&oc_lock);
		if (event == CPUFREQ_REMOVE_POLICY) {
			d->attached = false;
			d->policy = NULL;
			d->pm_cap = false;
			WRITE_ONCE(d->qos, NULL);
			WRITE_ONCE(d->user_max, NULL);
			if (freq_qos_request_active(&d->cap))
				freq_qos_remove_request(&d->cap);
			if (freq_qos_request_active(&d->push))
				freq_qos_remove_request(&d->push);
			mutex_unlock(&oc_lock);
			/* The limits are freed as soon as this returns. */
			cancel_work_sync(&d->follow);
			return NOTIFY_OK;
		}

		ret = oc_discover(d, policy);
		if (ret) {
			oc_warn("%s: frequency table not recognised (%d), leaving it alone\n",
				d->name, ret);
		} else {
			d->attached = true;
			d->policy = policy;
			WRITE_ONCE(d->qos, &policy->constraints);
			WRITE_ONCE(d->user_max, policy->max_freq_req);
		}

		if (!ret && (d->want_khz || d->want_uv)) {
			khz = d->want_khz;
			uv = d->want_uv;
			ret = oc_valid(d, &khz, &uv);
			if (!ret)
				ret = oc_apply(d, policy, khz, uv, false, false);
			if (ret) {
				oc_err("%s: cannot start with %u kHz / %u uV (%d), staying at stock\n",
				       d->name, d->want_khz, d->want_uv, ret);
				d->want_khz = 0;
				d->want_uv = 0;
			}
			d->paused = false;
			d->limit_khz = 0;
		}
		d->error = ret;
		/* A row that outlived the last policy is watched again. */
		if (d->attached && d->set_mhz)
			queue_delayed_work(system_freezable_power_efficient_wq,
					   &oc_watch_work, OC_WATCH);
		mutex_unlock(&oc_lock);
		return NOTIFY_OK;
	}

	return NOTIFY_DONE;
}

/* Last in the chain: the others still see the table the firmware made. */
static struct notifier_block oc_policy_nb = {
	.notifier_call = oc_policy_notify,
	.priority = INT_MIN,
};

/*
 * Go to sleep with the firmware's own row 0. What the firmware does with
 * its table while the system sleeps is not known; this way it finds what it
 * wrote. The domain stays off the row until the system is awake again, and
 * the switch hook puts the row back right before its next use.
 */
static int oc_pm_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct cpufreq_policy *policy;
	struct oc_dom *d;

	if (event != PM_SUSPEND_PREPARE && event != PM_POST_SUSPEND)
		return NOTIFY_DONE;

	/* No request is taken and no row is looked at or changed meanwhile. */
	mutex_lock(&oc_lock);
	oc_suspending = event == PM_SUSPEND_PREPARE;
	for_each_oc_dom(d)
		d->nseen = 0;
	mutex_unlock(&oc_lock);

	for_each_oc_dom(d) {
		if (!(READ_ONCE(d->set_mhz) | READ_ONCE(d->set_volt)) && !d->pm_cap)
			continue;

		policy = oc_policy_get(d);
		if (policy)
			down_write(&policy->rwsem);
		mutex_lock(&oc_lock);
		if (event == PM_POST_SUSPEND) {
			if (d->park == OC_PARKED)
				WRITE_ONCE(d->park, OC_RESUMED);
			if (d->pm_cap) {
				d->pm_cap = false;
				oc_release(d, policy);
			}
		} else if (policy && d->attached && (d->set_mhz | d->set_volt) &&
			   !d->pm_cap) {
			/* A row that is in use is not touched; the limit stays. */
			if (!oc_hold(d, policy) && !oc_row0_restore(d))
				WRITE_ONCE(d->park, OC_PARKED);
			d->pm_cap = freq_qos_request_active(&d->cap);
		}
		mutex_unlock(&oc_lock);
		if (policy) {
			up_write(&policy->rwsem);
			cpufreq_cpu_put(policy);
		}
	}

	return NOTIFY_DONE;
}

static struct notifier_block oc_pm_nb = {
	.notifier_call = oc_pm_notify,
};

/*
 * "status" also reports what the registers say: the PLL of a domain and the
 * voltage of its rail, found through the node of MediaTek's debug driver
 * (cpufreq_v1), which reads the same registers and regulators, and what the
 * heat control of the firmware reports.
 */
static void oc_readback_setup(void)
{
	struct device_node *hvfs, *np;
	struct resource res;
	struct oc_dom *d;
	char prop[16];
	u32 off, ver = 0;

	if (oc_readback_tried)
		return;
	oc_readback_tried = true;

	np = of_find_compatible_node(NULL, NULL, "mediatek,therm_intf");
	if (np && !of_address_to_resource(np, 0, &res) &&
	    resource_size(&res) >= THERM_MIN_SIZE)
		oc_therm = ioremap(res.start, resource_size(&res));
	of_node_put(np);

	hvfs = of_find_compatible_node(NULL, NULL, "mediatek,cpufreq-hybrid");
	if (!hvfs)
		return;
	of_property_read_u32(hvfs, "mcucfg-ver", &ver);

	for_each_oc_dom(d) {
		if (cpumask_empty(&d->cpus))
			continue;

		np = of_parse_phandle(hvfs, "apmixedsys", 0);
		if (np && !of_address_to_resource(np, 0, &res) &&
		    !of_property_read_u32_index(hvfs, "pll-con", d->index, &off) &&
		    off + sizeof(u32) <= resource_size(&res))
			d->pll = ioremap(res.start + off, sizeof(u32));
		of_node_put(np);

		/* The layout of the second divider is known for version 0 only. */
		np = of_parse_phandle(hvfs, "clk-div-base", 0);
		if (np && !ver && !of_address_to_resource(np, 0, &res) &&
		    !of_property_read_u32_index(hvfs, "clk-div", d->index, &off) &&
		    off + sizeof(u32) <= resource_size(&res))
			d->clk_div = ioremap(res.start + off, sizeof(u32));
		of_node_put(np);

		/* The node is kept: the name of the rail is part of it. */
		snprintf(prop, sizeof(prop), "proc%d-supply", d->index + 1);
		np = of_parse_phandle(hvfs, prop, 0);
		if (np && of_property_read_string(np, "regulator-name", &d->rail))
			of_node_put(np);
	}
	of_node_put(hvfs);
}

/* A value of the firmware's heat control; -1 until the firmware has set it. */
static int oc_therm_val(unsigned int offset)
{
	u32 val = readl(oc_therm + offset);

	return val == THERM_UNSET ? -1 : (int)val;
}

/* What the PLL of the domain is set to, and the two registers that say so. */
static unsigned int oc_pll_khz(struct oc_dom *d, u32 *con, u32 *cfg)
{
	u32 div, den, num;
	u64 khz;

	if (!d->pll || !d->clk_div)
		return 0;

	*con = readl(d->pll);
	*cfg = readl(d->clk_div);
	khz = ((u64)FIELD_GET(PLL_PCW, *con) * 26000) >> 14;
	khz >>= min_t(u32, FIELD_GET(PLL_POSDIV, *con), 4);

	/* 8, 16 and 24 pass the clock on; above each, steps of 1/4, 1/5, 1/6 go. */
	div = FIELD_GET(CLK_DIV, *cfg);
	den = 3 + (div >> 3);
	num = div & 7;
	if (div >= 8 && num && num < den)
		khz = khz * (den - num) / den;

	return khz;
}

/* The rail is read through a consumer that exists for the reading only. */
static int oc_rail_uv(struct oc_dom *d)
{
	struct regulator *rail;
	int uv;

	if (!d->rail)
		return 0;

	rail = regulator_get_optional(NULL, d->rail);
	if (IS_ERR(rail))
		return 0;
	uv = regulator_get_voltage(rail);
	regulator_put(rail);

	return max(uv, 0);
}

static int oc_status_get(char *buf, const struct kernel_param *kp)
{
	struct cpufreq_policy *policy;
	unsigned int row, khz;
	struct oc_seen seen;
	unsigned long left, flags;
	struct oc_who who;
	struct oc_dom *d;
	int n = 0, uv, i;
	u32 raw, con, cfg, at;

	mutex_lock(&oc_lock);
	oc_readback_setup();

	if (oc_state < 0)
		n += scnprintf(buf + n, PAGE_SIZE - n, "not available (%d)\n", oc_state);

	for_each_oc_dom(d) {
		if (cpumask_empty(&d->cpus))
			continue;

		n += scnprintf(buf + n, PAGE_SIZE - n, "%s (cpu %*pbl): ",
			       d->name, cpumask_pr_args(&d->cpus));
		if (!d->known) {
			if (d->error)
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "frequency table not recognised (%d)\n",
					       d->error);
			else
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "waiting for the cpufreq driver\n");
			continue;
		}

		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "stock %u kHz, up to %u kHz accepted\n",
			       d->stock_khz, d->max_khz);
		if (d->volt_ok)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  voltage: %u uV at boot, up to %u uV accepted\n",
				       d->stock_uv, oc_max_uv(d));
		else
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  voltage: column not recognised, cannot be set\n");

		if (d->cur_uv)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  top row set to: %u kHz, at least %u uV\n",
				       d->cur_khz, d->cur_uv);
		else
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  top row set to: %u kHz, voltage left to the firmware\n",
				       d->cur_khz);
		left = time_after(d->retry_at, jiffies) ? (d->retry_at - jiffies) / HZ : 0;
		if (d->paused && d->limit_khz)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  stock row for now, %u kHz waits: a limit of %u kHz is in force; next try in %lu s\n",
				       d->want_khz, d->limit_khz, left);
		else if (d->paused)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  stock row for now, %u kHz waits: the firmware held %s at about %u kHz; next try in %lu s\n",
				       d->want_khz, (d->held ?: d)->name, d->held_khz, left);

		raw = readl(d->base + REG_LUT);
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "  csram row 0: %u MHz, %u uV (word 0x%08x, hw state 0x%x)\n",
			       lut_mhz(raw), lut_volt(raw) * 10, raw,
			       readl(d->base + REG_HW_STATE));
		if ((d->set_mhz && lut_mhz(raw) != d->set_mhz) ||
		    (d->set_volt && lut_volt(raw) < d->set_volt))
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  note: row 0 holds the firmware's values; ours are written when the row is next used\n");

		/* The clock as the cores run it, then as the registers have it. */
		at = readl(d->base + REG_PERF_STATE);
		n += scnprintf(buf + n, PAGE_SIZE - n, "  now: row %u asked for", at);
		if (d->spin_ppm && at < d->rows && oc_look(d, at, true, 3, &seen))
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       ", cores measured at about %u kHz", seen.khz);
		khz = oc_pll_khz(d, &con, &cfg);
		if (khz)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       ", pll %u kHz (0x%08x 0x%08x)", khz, con, cfg);
		uv = oc_rail_uv(d);
		if (uv)
			n += scnprintf(buf + n, PAGE_SIZE - n, ", %s %d uV", d->rail, uv);
		n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
		if (d->top_khz)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  top row under load: about %u kHz with %u kHz set, %lu s ago\n",
				       d->top_khz, d->top_set_khz, (jiffies - d->top_at) / HZ);
		if (d->tried_khz)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  when %u kHz was set the cores reached about %u kHz\n",
				       d->cur_khz, d->tried_khz);
		else if (d->set_mhz && d->top_set_khz != d->cur_khz)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  note: nobody has seen the cores run at %u kHz yet, the row has not been in use since it was set\n",
				       d->cur_khz);
		if (d->timing_tried && !d->spin_ppm)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  note: the clock cannot be measured yet, the firmware did not run two stock rows as its table says\n");

		if (oc_therm)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  firmware heat control: limit %d, running %d, row limit %d, hottest core %d; target %d, power budget %d\n",
				       oc_therm_val(THERM_LIMIT_FREQ + 4 * d->index),
				       oc_therm_val(THERM_CUR_FREQ + 4 * d->index),
				       oc_therm_val(THERM_LIMIT_OPP + 4 * d->index),
				       oc_therm_val(THERM_MAX_TEMP + 4 * d->index),
				       oc_therm_val(THERM_TTJ), oc_therm_val(THERM_BUDGET));

		policy = oc_policy_get(d);
		if (policy) {
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  cpufreq: %u kHz, limits %u - %u kHz\n",
				       policy->cur, policy->min, policy->max);
			if (policy->max < d->cur_khz)
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "  note: a limit of %u kHz keeps the top row out of use\n",
					       policy->max);
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  highest frequency allowed: scaling_max_freq says %d kHz, all requests together %d kHz\n",
				       policy->max_freq_req->pnode.prio,
				       freq_qos_read_value(&policy->constraints, FREQ_QOS_MAX));
			if (helioz_freq_limits_ignored())
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "  note: these requests are ignored, helioz_limits.freq_limits is N\n");
			if (freq_qos_request_active(&d->cap))
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "  note: this code holds the domain at %u kHz itself, for a suspend\n",
					       d->row1_khz);
			cpufreq_cpu_put(policy);
		} else {
			n += scnprintf(buf + n, PAGE_SIZE - n, "  cpufreq: all CPUs offline\n");
		}

		for (i = 0; i < ARRAY_SIZE(d->who); i++) {
			spin_lock_irqsave(&oc_who_lock, flags);
			who = d->who[i];
			spin_unlock_irqrestore(&oc_who_lock, flags);
			if (!who.req)
				continue;
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  %d kHz at most was asked for %lu s ago %s, by %s (pid %d)",
				       who.khz, (jiffies - who.when) / HZ,
				       i ? "through scaling_max_freq" : "by a driver",
				       who.comm, who.pid);
			if (!i)
				n += scnprintf(buf + n, PAGE_SIZE - n, " in %pS <- %pS",
					       (void *)who.caller[0], (void *)who.caller[1]);
			n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
		}

		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "  last request: %d; firmware values replaced: frequency %u times, voltage %u times\n",
			       d->error, d->freq_rewrites, d->volt_rewrites);
		if (d->error == -EREMOTEIO)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  not taken: %u kHz, the cores ran at about %u kHz\n",
				       d->refused_khz, d->refused_seen);
		else if (d->error == -EAGAIN)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  not taken: %u kHz, a limit of %u kHz was in force\n",
				       d->refused_khz, d->refused_seen);

		n += scnprintf(buf + n, PAGE_SIZE - n, "  table kHz/uV:");
		for (row = 0; row < d->rows; row++) {
			raw = readl(d->base + REG_LUT + row * LUT_ROW_SIZE);
			n += scnprintf(buf + n, PAGE_SIZE - n, " %u/%u",
				       lut_mhz(raw) * 1000, lut_volt(raw) * 10);
		}
		n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	}

	if (!n)
		n = scnprintf(buf, PAGE_SIZE, "no cpufreq-hw performance domain found\n");
	mutex_unlock(&oc_lock);

	return n;
}

static const struct kernel_param_ops oc_status_ops = {
	.get = oc_status_get,
};
module_param_cb(status, &oc_status_ops, NULL, 0444);

static int oc_log_get(char *buf, const struct kernel_param *kp)
{
	unsigned int i, next, slot;
	unsigned long flags;
	int n = 0;

	spin_lock_irqsave(&oc_log_lock, flags);
	next = oc_log_next;
	for (i = next > OC_LOG_LINES ? next - OC_LOG_LINES : 0; i != next; i++) {
		slot = i % OC_LOG_LINES;
		n += scnprintf(buf + n, PAGE_SIZE - n, "%lu s ago: %s\n",
			       (jiffies - oc_log[slot].when) / HZ, oc_log[slot].text);
	}
	spin_unlock_irqrestore(&oc_log_lock, flags);
	if (!n)
		n = scnprintf(buf, PAGE_SIZE, "nothing yet\n");

	return n;
}

static const struct kernel_param_ops oc_log_ops = {
	.get = oc_log_get,
};
module_param_cb(log, &oc_log_ops, NULL, 0444);

static int oc_param_set(const char *val, struct oc_dom *d, bool is_uv)
{
	unsigned int v;
	int ret;

	ret = kstrtouint(val, 0, &v);
	if (ret)
		return ret;

	if (oc_state < 0)
		return oc_state;
	if (oc_state)
		return oc_request(d, is_uv, v);

	/* The kernel command line: kept until the policy appears. */
	if (is_uv)
		d->want_uv = v;
	else
		d->want_khz = v;

	return 0;
}

static int oc_khz_set(const char *val, const struct kernel_param *kp)
{
	return oc_param_set(val, kp->arg, false);
}

static int oc_khz_get(char *buf, const struct kernel_param *kp)
{
	struct oc_dom *d = kp->arg;

	return scnprintf(buf, PAGE_SIZE, "%u\n", d->want_khz);
}

static int oc_uv_set(const char *val, const struct kernel_param *kp)
{
	return oc_param_set(val, kp->arg, true);
}

static int oc_uv_get(char *buf, const struct kernel_param *kp)
{
	struct oc_dom *d = kp->arg;

	return scnprintf(buf, PAGE_SIZE, "%u\n", d->want_uv);
}

static const struct kernel_param_ops oc_khz_ops = {
	.set = oc_khz_set,
	.get = oc_khz_get,
};

static const struct kernel_param_ops oc_uv_ops = {
	.set = oc_uv_set,
	.get = oc_uv_get,
};

module_param_cb(little_khz, &oc_khz_ops, &oc_doms[0], 0644);
module_param_cb(big_khz, &oc_khz_ops, &oc_doms[1], 0644);
module_param_cb(little_uv, &oc_uv_ops, &oc_doms[0], 0644);
module_param_cb(big_uv, &oc_uv_ops, &oc_doms[1], 0644);

/* The performance domain of a CPU, with a reference to its controller. */
static bool __init oc_cpu_domain(int cpu, struct device_node **np, int *index)
{
	struct device_node *cpu_np = of_cpu_device_node_get(cpu);
	struct of_phandle_args args;
	int ret;

	if (!cpu_np)
		return false;
	ret = of_parse_phandle_with_args(cpu_np, "performance-domains",
					 "#performance-domain-cells", 0, &args);
	of_node_put(cpu_np);
	if (ret)
		return false;

	if (args.args_count != 1 ||
	    !of_device_is_compatible(args.np, "mediatek,cpufreq-hw")) {
		of_node_put(args.np);
		return false;
	}

	*np = args.np;
	*index = args.args[0];
	return true;
}

static int __init oc_init(void)
{
	struct oc_dom *little = &oc_doms[0], *big = &oc_doms[1], *d;
	struct device_node *np;
	int cpu, index, ret;

	/* "little" is the domain of the first CPU, "big" that of the last. */
	if (!oc_cpu_domain(cpumask_first(cpu_possible_mask), &little->np, &little->index)) {
		oc_info("no cpufreq-hw performance domain, nothing to do\n");
		oc_state = -ENODEV;
		return 0;
	}
	if (oc_cpu_domain(cpumask_last(cpu_possible_mask), &np, &index)) {
		if (np == little->np && index == little->index) {
			of_node_put(np);
		} else {
			big->np = np;
			big->index = index;
		}
	}

	for_each_possible_cpu(cpu) {
		if (!oc_cpu_domain(cpu, &np, &index))
			continue;
		for_each_oc_dom(d) {
			if (d->np == np && d->index == index)
				cpumask_set_cpu(cpu, &d->cpus);
		}
		of_node_put(np);
	}

	for_each_oc_dom(d) {
		d->max_khz = min(d->max_khz, OC_ABS_MAX_KHZ);
		INIT_WORK(&d->follow, oc_follow_work);
	}

	/* The hooks do nothing as long as no row is set. */
	ret = register_trace_android_vh_cpufreq_fast_switch(oc_switch_hook, NULL);
	if (!ret)
		ret = register_trace_android_vh_cpufreq_target(oc_switch_hook, NULL);
	if (!ret)
		ret = register_trace_android_vh_freq_qos_update_request(oc_qos_hook, NULL);
	if (!ret)
		ret = register_trace_android_vh_freq_qos_add_request(oc_qos_add_hook, NULL);
	if (!ret)
		ret = register_trace_android_vh_freq_qos_remove_request(oc_qos_remove_hook, NULL);
	if (!ret)
		ret = cpufreq_register_notifier(&oc_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		oc_err("cannot hook into cpufreq (%d), the top row stays as it is\n", ret);
		oc_state = ret;
		return 0;
	}
	register_pm_notifier(&oc_pm_nb);
	oc_state = 1;

	return 0;
}
late_initcall(oc_init);
