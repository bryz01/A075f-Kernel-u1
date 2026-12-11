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
 * there is to it. Whether the firmware follows the row can only be seen on
 * the phone; "status" shows the CPU clock and the voltage rail for that.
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
 * only faster. A power budget worked out from the Energy Model ends below
 * the new top frequency, so the top row is not used while one is in force.
 *
 * Nothing is written until a frequency or a voltage is asked for.
 *
 *   /sys/module/helioz_cpu_oc/parameters/
 *     little_khz, big_khz   frequency of the top row in kHz, 0 = stock
 *     little_uv, big_uv     lowest voltage of the top row in uV, 0 = leave
 *                           the voltage to the firmware
 *     status                what is set and what the hardware reports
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
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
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
	struct freq_qos_request *user_max;	/* scaling_max_freq of the policy */
	struct work_struct follow;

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
static bool oc_readback_tried;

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
		pr_info("%s (cpu %*pbl): %u rows, stock top row %u kHz, up to %u kHz accepted\n",
			d->name, cpumask_pr_args(&d->cpus), row, d->stock_khz,
			d->max_khz);
	}
	d->rows = row;

	return 0;
}

/* Turn a request into the values for row 0, or say why it cannot be done. */
static int oc_check(struct oc_dom *d, unsigned int *khz, unsigned int *uv)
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
		cpu = cpumask_next(cpu, policy->cpus);
		if (cpu >= nr_cpu_ids)
			cpu = cpumask_first(policy->cpus);
		work_on_cpu(cpu, oc_nop, NULL);
		usleep_range(1000, 2000);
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
 * Set row 0 to @khz and, if @uv is not 0, to at least @uv. The caller holds
 * policy->rwsem and oc_lock, and oc_check() has passed the values.
 *
 * The domain is taken off row 0 first, so that the firmware is not using
 * the row while it changes and reads the new values when the row is asked
 * for again. A step down takes effect at once that way.
 *
 * @live is false while the cpufreq core is still creating the policy: no
 * governor runs yet, so the second row is asked for here, and the core takes
 * the frequency and its limits from the table afterwards.
 */
static int oc_apply(struct oc_dom *d, struct cpufreq_policy *policy,
		    unsigned int khz, unsigned int uv, bool live)
{
	struct freq_qos_request *user_max = policy->max_freq_req;
	u32 mhz = khz == d->stock_khz ? 0 : khz / 1000, volt = uv / 10;
	unsigned int old_khz = d->cur_khz;
	u32 put_mhz, put_volt;
	int ret;

	if (khz == old_khz && uv == d->cur_uv)
		return 0;

	if (live) {
		ret = oc_hold(d, policy);
		if (ret)
			goto release;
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
		pr_err("%s: CSRAM did not take the new top row\n", d->name);
		goto release;
	}

	WRITE_ONCE(d->set_mhz, mhz);
	WRITE_ONCE(d->set_volt, volt);
	WRITE_ONCE(d->park, OC_ACTIVE);
	WRITE_ONCE(d->cur_khz, khz);
	d->cur_uv = uv;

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
		pr_info("%s: top row %u kHz -> %u kHz, at least %u uV\n",
			d->name, old_khz, khz, uv);
	else
		pr_info("%s: top row %u kHz -> %u kHz, voltage left to the firmware\n",
			d->name, old_khz, khz);

release:
	if (live)
		oc_release(d, policy);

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
	else
		ret = oc_discover(d, policy);
	if (!ret)
		ret = oc_check(d, &khz, &uv);
	if (!ret)
		ret = oc_apply(d, policy, khz, uv, true);
	if (!ret) {
		d->want_khz = khz == d->stock_khz ? 0 : khz;
		d->want_uv = uv;
	}
	if (d->attached)
		d->error = ret;
	mutex_unlock(&oc_lock);
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);

	return ret;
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
	struct freq_qos_request *req;

	if (!policy)
		return;

	/* Whoever wrote the value holds policy->rwsem until it is in. */
	down_write(&policy->rwsem);
	mutex_lock(&oc_lock);
	req = d->user_max;
	if (req && d->cur_khz > d->stock_khz && req->pnode.prio == d->stock_khz)
		freq_qos_update_request(req, d->cur_khz);
	mutex_unlock(&oc_lock);
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);
}

/* Called for every change of a frequency limit, before it takes effect. */
static void oc_qos_hook(void *unused, struct freq_qos_request *req, int value)
{
	struct oc_dom *d;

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
			d->pm_cap = false;
			WRITE_ONCE(d->user_max, NULL);
			if (freq_qos_request_active(&d->cap))
				freq_qos_remove_request(&d->cap);
			mutex_unlock(&oc_lock);
			/* The limits are freed as soon as this returns. */
			cancel_work_sync(&d->follow);
			return NOTIFY_OK;
		}

		ret = oc_discover(d, policy);
		if (ret) {
			pr_warn("%s: frequency table not recognised (%d), leaving it alone\n",
				d->name, ret);
		} else {
			d->attached = true;
			WRITE_ONCE(d->user_max, policy->max_freq_req);
		}

		if (!ret && (d->want_khz || d->want_uv)) {
			khz = d->want_khz;
			uv = d->want_uv;
			ret = oc_check(d, &khz, &uv);
			if (!ret)
				ret = oc_apply(d, policy, khz, uv, false);
			if (ret) {
				pr_err("%s: cannot start with %u kHz / %u uV (%d), staying at stock\n",
				       d->name, d->want_khz, d->want_uv, ret);
				d->want_khz = 0;
				d->want_uv = 0;
			}
		}
		d->error = ret;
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
 * "status" reports what the hardware does: the clock of a domain and the
 * voltage of its rail. Both are found through the node of MediaTek's debug
 * driver (cpufreq_v1), which reads the same registers and regulators.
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

static unsigned int oc_clock_khz(struct oc_dom *d)
{
	u32 con, div, den, num;
	u64 khz;

	if (!d->pll || !d->clk_div)
		return 0;

	con = readl(d->pll);
	khz = ((u64)FIELD_GET(PLL_PCW, con) * 26000) >> 14;
	khz >>= min_t(u32, FIELD_GET(PLL_POSDIV, con), 4);

	/* 8, 16 and 24 pass the clock on; above each, steps of 1/4, 1/5, 1/6 go. */
	div = FIELD_GET(CLK_DIV, readl(d->clk_div));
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
	struct oc_dom *d;
	int n = 0, uv;
	u32 raw;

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
				       "  voltage: stock %u uV, up to %u uV accepted\n",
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

		raw = readl(d->base + REG_LUT);
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "  csram row 0: %u MHz, %u uV (word 0x%08x, hw state 0x%x)\n",
			       lut_mhz(raw), lut_volt(raw) * 10, raw,
			       readl(d->base + REG_HW_STATE));
		if ((d->set_mhz && lut_mhz(raw) != d->set_mhz) ||
		    (d->set_volt && lut_volt(raw) < d->set_volt))
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  note: row 0 holds the firmware's values; ours are written when the row is next used\n");

		n += scnprintf(buf + n, PAGE_SIZE - n, "  now: row %u asked for",
			       readl(d->base + REG_PERF_STATE));
		khz = oc_clock_khz(d);
		if (khz)
			n += scnprintf(buf + n, PAGE_SIZE - n, ", cpu clock %u kHz", khz);
		uv = oc_rail_uv(d);
		if (uv)
			n += scnprintf(buf + n, PAGE_SIZE - n, ", %s %d uV", d->rail, uv);
		n += scnprintf(buf + n, PAGE_SIZE - n, "\n");

		policy = oc_policy_get(d);
		if (policy) {
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  cpufreq: %u kHz, limits %u - %u kHz\n",
				       policy->cur, policy->min, policy->max);
			if (policy->max < d->cur_khz)
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "  note: a limit of %u kHz keeps the top row out of use\n",
					       policy->max);
			cpufreq_cpu_put(policy);
		} else {
			n += scnprintf(buf + n, PAGE_SIZE - n, "  cpufreq: all CPUs offline\n");
		}

		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "  last request: %d; firmware values replaced: frequency %u times, voltage %u times\n",
			       d->error, d->freq_rewrites, d->volt_rewrites);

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
		pr_info("no cpufreq-hw performance domain, nothing to do\n");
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
		ret = cpufreq_register_notifier(&oc_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		pr_err("cannot hook into cpufreq (%d), the top row stays as it is\n", ret);
		oc_state = ret;
		return 0;
	}
	register_pm_notifier(&oc_pm_nb);
	oc_state = 1;

	return 0;
}
late_initcall(oc_init);
