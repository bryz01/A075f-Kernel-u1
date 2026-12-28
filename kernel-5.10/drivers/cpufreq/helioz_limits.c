// SPDX-License-Identifier: GPL-2.0
/*
 * HelioZ limits: lets the MT6789 (Helio G99) keep its speed under load, by
 * raising the temperature that its heat control aims for and by ignoring
 * requests for a lower CPU frequency. Nothing is changed until it is asked
 * for.
 *
 * Heat. On this SoC the kernel does not slow the CPUs down when they get
 * hot. The MCUPM firmware does: it keeps the hottest sensor at a target
 * junction temperature (TTJ), 95 C as shipped, and inside a power budget.
 * Target and budgets are words in a memory that the firmware shares with the
 * kernel ("mediatek,therm_intf"). The heat service of the vendor writes them
 * through thermal_interface.ko, which stays the module the device ships
 * with, and lowers them when the phone gets warm to the touch. The kernel
 * has trip points of its own; the device tree of the Galaxy A07 has one that
 * slows something down, 85 C at a GPU sensor for the GPU.
 *
 * "ttj_mc" is the lowest target that the firmware is left with. While it is
 * set, this code looks at the words, every 50 ms while the SoC is warm:
 *   - a target below ttj_mc is replaced by ttj_mc,
 *   - a power budget is replaced by what the word held before the heat
 *     service started, which is no budget ("hold_budget"),
 *   - trip points of the SoC sensors below ttj_mc are moved up to it.
 * With ttj_mc back at 0 every word and trip point gets the value back that
 * somebody else gave it last.
 *
 * Two protections are left alone, and ttj_mc ends 3.5 C below them, at
 * 110 C. The sensor hardware resets the SoC at 113.5 C (soc_temp_lvts.ko
 * programs that), and the thermal zone "soc_max" has a critical trip point
 * at the same temperature, where the kernel powers the phone off when it
 * looks. That driver takes the temperature of the hardware reset from the
 * critical trip point whenever one is written, so a critical trip point is
 * never written here.
 *
 * Frequency limits. Drivers and programs ask cpufreq for a lower maximum
 * frequency: the power budget manager with the battery at 15 % or less, the
 * protection against a low battery voltage and against too much current,
 * the heat service, a power saving mode, a write to scaling_max_freq. With
 * "freq_limits" at N, cpufreq takes its maximum from none of them, see
 * cpufreq_set_policy(); the requests stay where they are and count again
 * with Y. The limits for a weak battery keep its voltage up: without them a
 * phone at low charge can switch off under load.
 *
 *   /sys/module/helioz_limits/parameters/
 *     ttj_mc        lowest target junction temperature in mC, 0 = stock
 *     hold_budget   N: leave the power budgets to the heat service
 *     freq_limits   N: ignore requests for a lower maximum CPU frequency
 *     status        what is set, what was replaced, what the firmware says
 *
 * The first three are also accepted on the kernel command line with the
 * prefix "helioz_limits.", and Kconfig can give ttj_mc and freq_limits a
 * value for boot.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cache.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/helioz_limits.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_qos.h>
#include <linux/rwsem.h>
#include <linux/string.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

/*
 * The memory of the firmware's heat control, as thermal_interface.ko lays it
 * out (drivers/thermal/mediatek/thermal_interface.h). One 32 bit word each,
 * temperatures in mC.
 */
#define THERM_TTJ		0x100	/* target: CPU, GPU, APU */
#define THERM_BUDGET		0x110	/* power budget: CPU, GPU, APU */
#define THERM_GPU_TEMP		0x180
#define THERM_LIMIT_FREQ	0x200	/* per cluster: the frequency it limits to, */
#define THERM_MAX_TEMP		0x220	/* the hottest core, */
#define THERM_LIMIT_OPP		0x260	/* and the row it limits to */
#define THERM_MIN_SIZE		0x270
#define THERM_UNSET		0x27bc86aa	/* what a word holds until it is set */
#define THERM_USERS		3	/* CPU, GPU, APU */
#define THERM_CLUSTERS		3

#define HL_TTJ_STOCK		95000	/* the target while none is set */
#define HL_TTJ_MIN		60000
/*
 * soc_temp_lvts.c has the sensor hardware of the MT6789 reset the SoC at
 * 113.5 C. A target keeps HL_RESET_GAP away from that whatever Kconfig says,
 * and as far away from the critical trip point of "soc_max", which is the
 * same temperature unless a device tree says otherwise.
 */
#define HL_HW_RESET		113500
#define HL_RESET_GAP		3500
#define HL_TTJ_TOP		(HL_HW_RESET - HL_RESET_GAP)

#define HL_FAST			(HZ / 20)	/* between two looks while the SoC is warm, */
#define HL_SLOW			HZ		/* and while it is not */
#define HL_WARM			70000
#define HL_TRIPS_EVERY		(2 * HZ)	/* the trip points are looked at this often */
#define HL_NO_TEMP		INT_MIN
#define HL_TRIPS		16

/* The thermal zones of the SoC sensors in the device tree of the MT6789. */
static const char * const hl_zones[] = {
	"soc_max", "cpu_little1", "cpu_little2", "cpu_little3", "cpu_little4",
	"cpu_big1", "cpu_big2", "cpu_big3", "cpu_big4", "gpu1", "gpu2", "soc1", "soc2",
};

static const char * const hl_user[THERM_USERS] = { "cpu", "gpu", "apu" };
static const char * const hl_part[THERM_CLUSTERS + 1] = { "little", "big", "prime", "gpu" };

/* One word of the shared memory that this code may replace. */
struct hl_word {
	u32 boot;		/* what it held when it was first seen */
	u32 theirs;		/* the newest value that somebody else wrote */
	u32 ours;		/* what this code wrote, */
	bool held;		/* and the word still holds */
	unsigned int fixes;	/* times a value of theirs was replaced, */
	unsigned long when;	/* the last time, */
	u32 from;		/* and what it replaced */
};

/* A trip point that was moved up. */
struct hl_trip {
	u8 zone;		/* in hl_zones */
	u8 trip;
	bool raised;		/* it was given "ours", */
	int ours;
	int stock;		/* and was this before */
};

/* helioz_limits.h: read by cpufreq_set_policy(). */
bool helioz_no_freq_limits __read_mostly = IS_ENABLED(CONFIG_HELIOZ_LIMITS_FREQ_BOOT_OFF);

/* Everything below; never taken with the rwsem of a policy held. */
static DEFINE_MUTEX(hl_lock);
static bool hl_ready;			/* past the kernel command line */
static bool hl_setup_done;
static bool hl_boot_seen;		/* "boot" of a word is from before the heat service */
static void __iomem *hl_therm;
static unsigned int hl_floor = CONFIG_HELIOZ_LIMITS_TTJ_BOOT_MC;
static bool hl_hold_budget = true;
static struct hl_word hl_ttj[THERM_USERS];
static struct hl_word hl_budget[THERM_USERS];
static struct hl_trip hl_trips[HL_TRIPS];
static unsigned int hl_ntrips;
static bool hl_trips_full;
static unsigned long hl_trips_due;
static int hl_peak = HL_NO_TEMP;	/* the hottest reading since ttj_mc was set */

static void hl_tick(struct work_struct *work);
static DECLARE_DELAYED_WORK(hl_work, hl_tick);

static const char *hl_val(char *buf, size_t size, u32 val)
{
	if (val == THERM_UNSET)
		return "unset";
	scnprintf(buf, size, "%d", (int)val);
	return buf;
}

/*
 * Is the power budget @val tighter than @boot, the one the firmware started
 * with? A word that was never set or is 0 at boot is taken for "no budget",
 * and every other value is a budget then. Otherwise the smaller number is
 * the tighter budget.
 */
static bool hl_budget_tighter(u32 val, u32 boot)
{
	if (boot == THERM_UNSET || !boot)
		return val != boot;

	return val < boot;
}

/*
 * Brings one word to what it should hold: a target of at least @floor, or a
 * budget that is no tighter than the one of boot while @hold. With neither,
 * the word gets back what somebody else wrote last.
 *
 * A value that this code wrote and that is still there is not taken for
 * theirs. If they write that very value it passes for ours: the two cannot
 * be told apart.
 */
static void hl_word_sync(struct hl_word *w, unsigned int off, const char *what,
			 const char *user, unsigned int floor, bool hold)
{
	void __iomem *addr = hl_therm + off;
	u32 now = readl(addr), want;
	bool fresh = !w->held || now != w->ours;
	char a[12], b[12];

	if (fresh) {
		w->theirs = now;
		w->held = false;
	}

	want = w->theirs;
	if (floor && (want == THERM_UNSET ? HL_TTJ_STOCK : want) < floor)
		want = floor;
	if (hold && hl_budget_tighter(want, w->boot))
		want = w->boot;
	if (want == now)
		return;

	writel(want, addr);
	if (want == w->theirs) {
		w->held = false;
		return;
	}

	if (fresh) {
		/* The same value again and again is said once. */
		if (!w->fixes || w->from != now)
			pr_info_ratelimited("%s %s was %s, now %s\n", user, what,
					    hl_val(a, sizeof(a), now),
					    hl_val(b, sizeof(b), want));
		w->fixes++;
		w->when = jiffies;
		w->from = now;
	}
	w->ours = want;
	w->held = true;
}

/* The words of the firmware, for the values that are set. */
static void hl_heat_sync(void)
{
	bool hold = hl_floor && hl_hold_budget && hl_boot_seen;
	unsigned int i;

	for (i = 0; i < THERM_USERS; i++) {
		hl_word_sync(&hl_ttj[i], THERM_TTJ + 4 * i, "target", hl_user[i],
			     hl_floor, false);
		hl_word_sync(&hl_budget[i], THERM_BUDGET + 4 * i, "power budget",
			     hl_user[i], 0, hold);
	}
}

static struct hl_trip *hl_trip_find(unsigned int zone, int trip)
{
	unsigned int n;

	for (n = 0; n < hl_ntrips; n++)
		if (hl_trips[n].zone == zone && hl_trips[n].trip == trip)
			return &hl_trips[n];

	return NULL;
}

/*
 * The trip points of the SoC sensors: one below @floor is moved up to it,
 * one that was moved gets back what it had as far as @floor allows, all of
 * it with @floor 0. The zones come with soc_temp_lvts.ko and are looked up
 * by name every time. A critical trip point is not written, see the top of
 * this file.
 */
static void hl_trips_sync(unsigned int floor)
{
	struct thermal_zone_device *tz;
	enum thermal_trip_type type;
	struct hl_trip *t;
	unsigned int z;
	int trip, temp, want;
	bool changed;

	for (z = 0; z < ARRAY_SIZE(hl_zones); z++) {
		tz = thermal_zone_get_zone_by_name(hl_zones[z]);
		if (IS_ERR_OR_NULL(tz) || !tz->ops || !tz->ops->get_trip_type ||
		    !tz->ops->get_trip_temp || !tz->ops->set_trip_temp)
			continue;
		changed = false;

		for (trip = 0; trip < tz->trips; trip++) {
			if (tz->ops->get_trip_type(tz, trip, &type) ||
			    type == THERMAL_TRIP_CRITICAL ||
			    tz->ops->get_trip_temp(tz, trip, &temp))
				continue;

			t = hl_trip_find(z, trip);
			if (!t || !t->raised || temp != t->ours) {
				/* As the device tree or somebody else set it. */
				if (!floor || temp >= (int)floor) {
					if (t)
						t->raised = false;
					continue;
				}
				if (!t) {
					if (hl_ntrips == HL_TRIPS) {
						hl_trips_full = true;
						continue;
					}
					t = &hl_trips[hl_ntrips++];
					t->zone = z;
					t->trip = trip;
				}
				t->stock = temp;
			}

			want = max(t->stock, (int)floor);
			if (want != temp) {
				if (tz->ops->set_trip_temp(tz, trip, want))
					continue;
				pr_info("trip point %d of %s was %d mC, now %d mC\n",
					trip, hl_zones[z], temp, want);
				changed = true;
			}
			t->ours = want;
			t->raised = want != t->stock;
		}

		/* As a write to trip_point_N_temp ends: the zone looks again. */
		if (changed)
			thermal_zone_device_update(tz, THERMAL_EVENT_UNSPECIFIED);
	}
}

/* The critical trip point of "soc_max", or 0 while the zone is not there. */
static int hl_critical(void)
{
	struct thermal_zone_device *tz = thermal_zone_get_zone_by_name(hl_zones[0]);
	enum thermal_trip_type type;
	int trip, temp;

	if (IS_ERR_OR_NULL(tz) || !tz->ops || !tz->ops->get_trip_type ||
	    !tz->ops->get_trip_temp)
		return 0;

	for (trip = 0; trip < tz->trips; trip++)
		if (!tz->ops->get_trip_type(tz, trip, &type) &&
		    type == THERMAL_TRIP_CRITICAL &&
		    !tz->ops->get_trip_temp(tz, trip, &temp) && temp > 0)
			return temp;

	return 0;
}

/* The highest target that Kconfig and the hardware reset leave. */
static unsigned int hl_ttj_cap(void)
{
	return min_t(unsigned int, CONFIG_HELIOZ_LIMITS_TTJ_MAX_MC, HL_TTJ_TOP);
}

/* The highest target that is accepted. */
static unsigned int hl_ttj_max(void)
{
	unsigned int top = hl_ttj_cap();
	int critical = hl_critical();

	if (critical > HL_RESET_GAP)
		top = min_t(unsigned int, top, critical - HL_RESET_GAP);

	return top;
}

/*
 * The hottest core of every cluster and the GPU as the firmware reports
 * them, HL_NO_TEMP where it does not. Returns the hottest of them.
 */
static int hl_temps(int temp[THERM_CLUSTERS + 1])
{
	int hottest = HL_NO_TEMP, t;
	unsigned int i;

	for (i = 0; i <= THERM_CLUSTERS; i++) {
		t = (int)readl(hl_therm + (i < THERM_CLUSTERS ?
					   THERM_MAX_TEMP + 4 * i : THERM_GPU_TEMP));
		if (t == THERM_UNSET || t < -50000 || t > 200000)
			t = HL_NO_TEMP;
		temp[i] = t;
		hottest = max(hottest, t);
	}

	return hottest;
}

/*
 * A target from boot is taken before the thermal zones are there. Once the
 * critical trip point can be read, the target has to keep its distance; one
 * that cannot goes.
 */
static void hl_floor_check(void)
{
	unsigned int top = hl_ttj_max();

	if (hl_floor <= top)
		return;

	if (top < HL_TTJ_MIN)
		top = 0;
	pr_warn("target of %u mC is too close to the critical trip point of %s, now %u\n",
		hl_floor, hl_zones[0], top);
	hl_floor = top;
}

/* ttj_mc changed. The caller holds hl_lock. */
static void hl_heat_apply(void)
{
	hl_heat_sync();
	hl_trips_sync(hl_floor);
	hl_trips_due = jiffies + HL_TRIPS_EVERY;

	if (hl_floor)
		mod_delayed_work(system_freezable_power_efficient_wq, &hl_work, HL_FAST);
	else
		cancel_delayed_work(&hl_work);
}

/* While a target is set: put back what others changed, and look again soon. */
static void hl_tick(struct work_struct *work)
{
	int temp[THERM_CLUSTERS + 1], hottest;

	mutex_lock(&hl_lock);
	if (hl_floor && hl_therm) {
		if (time_after_eq(jiffies, hl_trips_due)) {
			hl_floor_check();
			hl_trips_sync(hl_floor);
			hl_trips_due = jiffies + HL_TRIPS_EVERY;
		}
		hl_heat_sync();
	}

	/* Not if the target just went: another look is not needed then. */
	if (hl_floor && hl_therm) {
		hottest = hl_temps(temp);
		hl_peak = max(hl_peak, hottest);
		queue_delayed_work(system_freezable_power_efficient_wq, &hl_work,
				   hottest == HL_NO_TEMP || hottest >= HL_WARM ?
				   HL_FAST : HL_SLOW);
	}
	mutex_unlock(&hl_lock);
}

/*
 * Finds the memory of the firmware's heat control and notes what its words
 * hold. @early: only the firmware has written them so far. The caller holds
 * hl_lock.
 */
static void hl_setup(bool early)
{
	struct device_node *np;
	struct resource res;
	unsigned int i;

	if (hl_setup_done)
		return;
	hl_setup_done = true;

	np = of_find_compatible_node(NULL, NULL, "mediatek,therm_intf");
	if (np && !of_address_to_resource(np, 0, &res) &&
	    resource_size(&res) >= THERM_MIN_SIZE)
		hl_therm = ioremap(res.start, resource_size(&res));
	of_node_put(np);
	if (!hl_therm) {
		pr_info("the heat control of the firmware was not found, ttj_mc is not available\n");
		return;
	}

	hl_boot_seen = early;
	for (i = 0; i < THERM_USERS; i++) {
		hl_ttj[i].boot = readl(hl_therm + THERM_TTJ + 4 * i);
		hl_ttj[i].theirs = hl_ttj[i].boot;
		hl_budget[i].boot = readl(hl_therm + THERM_BUDGET + 4 * i);
		hl_budget[i].theirs = hl_budget[i].boot;
	}
}

/*
 * The first cpufreq policy is there: the stock driver has just read its
 * table from the memory next to this one, and no program runs yet. Now is
 * the time to see the words as the firmware starts with them, and to put a
 * target in that was given for boot.
 */
static void hl_boot_fn(struct work_struct *work)
{
	bool first;

	mutex_lock(&hl_lock);
	first = !hl_setup_done;
	hl_setup(true);
	if (first && hl_therm && hl_floor)
		hl_floor_check();
	if (first && hl_therm && hl_floor) {
		pr_info("target of %u mC or more from boot\n", hl_floor);
		hl_heat_apply();
	}
	mutex_unlock(&hl_lock);
}

static DECLARE_WORK(hl_boot_work, hl_boot_fn);

/* Called with the rwsem of the policy held, so the work is done elsewhere. */
static int hl_policy_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	if (event == CPUFREQ_CREATE_POLICY)
		schedule_work(&hl_boot_work);

	return NOTIFY_OK;
}

static struct notifier_block hl_policy_nb = {
	.notifier_call = hl_policy_notify,
};

/* Has every policy work out its limits again. The caller holds hl_lock. */
static void hl_policies_refresh(void)
{
	static struct cpumask done;
	struct cpufreq_policy *policy;
	unsigned int cpu;

	cpumask_clear(&done);
	for_each_online_cpu(cpu) {
		if (cpumask_test_cpu(cpu, &done))
			continue;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		cpumask_or(&done, &done, policy->related_cpus);
		down_write(&policy->rwsem);
		refresh_frequency_limits(policy);
		up_write(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
}

static int hl_ttj_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v, i;
	int ret;

	ret = kstrtouint(val, 0, &v);
	if (ret)
		return ret;

	/* The kernel command line: kept until the first policy appears. */
	if (!hl_ready) {
		if (v && (v < HL_TTJ_MIN || v > hl_ttj_cap()))
			return -ERANGE;
		hl_floor = v;
		return 0;
	}

	mutex_lock(&hl_lock);
	hl_setup(false);
	if (v && (v < HL_TTJ_MIN || v > hl_ttj_max())) {
		ret = -ERANGE;
	} else if (!hl_therm) {
		ret = v ? -ENODEV : 0;
	} else if (v != hl_floor) {
		/* What status counts starts again when a target is set. */
		if (!hl_floor) {
			hl_peak = HL_NO_TEMP;
			for (i = 0; i < THERM_USERS; i++) {
				hl_ttj[i].fixes = 0;
				hl_budget[i].fixes = 0;
			}
		}
		hl_floor = v;
		if (v)
			pr_info("target of %u mC or more\n", v);
		else
			pr_info("target back to stock\n");
		hl_heat_apply();
	}
	mutex_unlock(&hl_lock);

	return ret;
}

static int hl_ttj_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", hl_floor);
}

static const struct kernel_param_ops hl_ttj_ops = {
	.set = hl_ttj_set,
	.get = hl_ttj_get,
};
module_param_cb(ttj_mc, &hl_ttj_ops, NULL, 0644);

static int hl_budget_set(const char *val, const struct kernel_param *kp)
{
	bool hold;
	int ret;

	ret = kstrtobool(val, &hold);
	if (ret)
		return ret;

	if (!hl_ready) {
		hl_hold_budget = hold;
		return 0;
	}

	mutex_lock(&hl_lock);
	hl_hold_budget = hold;
	if (hl_therm && hl_floor)
		hl_heat_sync();
	mutex_unlock(&hl_lock);

	return 0;
}

static int hl_budget_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%c\n", hl_hold_budget ? 'Y' : 'N');
}

static const struct kernel_param_ops hl_budget_ops = {
	.set = hl_budget_set,
	.get = hl_budget_get,
};
module_param_cb(hold_budget, &hl_budget_ops, NULL, 0644);

static int hl_freq_set(const char *val, const struct kernel_param *kp)
{
	bool limits;
	int ret;

	ret = kstrtobool(val, &limits);
	if (ret)
		return ret;

	if (!hl_ready) {
		helioz_no_freq_limits = !limits;
		return 0;
	}

	mutex_lock(&hl_lock);
	if (helioz_no_freq_limits == limits) {
		WRITE_ONCE(helioz_no_freq_limits, !limits);
		pr_info("requests for a lower maximum frequency %s\n",
			limits ? "count again" : "are ignored");
		hl_policies_refresh();
	}
	mutex_unlock(&hl_lock);

	return 0;
}

static int hl_freq_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%c\n", helioz_no_freq_limits ? 'N' : 'Y');
}

static const struct kernel_param_ops hl_freq_ops = {
	.set = hl_freq_set,
	.get = hl_freq_get,
};
module_param_cb(freq_limits, &hl_freq_ops, NULL, 0644);

/* The three words of a kind, as they are and as they were first seen. */
static int hl_status_words(char *buf, int n, const char *what, struct hl_word *w,
			   unsigned int off)
{
	char now[THERM_USERS][12], boot[THERM_USERS][12], from[12];
	const char *v[2 * THERM_USERS];
	unsigned int i;

	for (i = 0; i < THERM_USERS; i++) {
		v[i] = hl_val(now[i], sizeof(now[i]), readl(hl_therm + off + 4 * i));
		v[THERM_USERS + i] = hl_val(boot[i], sizeof(boot[i]), w[i].boot);
	}
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "  %s, cpu/gpu/apu: %s %s %s; %s: %s %s %s\n",
		       what, v[0], v[1], v[2],
		       hl_boot_seen ? "before the heat service started" :
				      "when this code first looked",
		       v[3], v[4], v[5]);

	for (i = 0; i < THERM_USERS; i++)
		if (w[i].fixes)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "    %s: replaced %u time%s, last %u s ago, it was %s\n",
				       hl_user[i], w[i].fixes, w[i].fixes == 1 ? "" : "s",
				       jiffies_to_msecs(jiffies - w[i].when) / 1000,
				       hl_val(from, sizeof(from), w[i].from));

	return n;
}

static int hl_status_heat(char *buf, int n)
{
	int temp[THERM_CLUSTERS + 1];
	unsigned int i;
	u32 opp;

	if (hl_floor)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "heat: the firmware gets a target of %u mC or more (ttj_mc)\n",
			       hl_floor);
	else
		n += scnprintf(buf + n, PAGE_SIZE - n, "heat: stock (ttj_mc is 0)\n");

	n = hl_status_words(buf, n, "target of the firmware in mC", hl_ttj, THERM_TTJ);
	n = hl_status_words(buf, n, "power budget", hl_budget, THERM_BUDGET);
	if (!hl_boot_seen)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "    left alone: the budgets were not seen before the heat service started\n");
	else if (!hl_hold_budget)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "    left to the heat service (hold_budget is N)\n");

	for (i = 0; i < hl_ntrips; i++)
		if (hl_trips[i].raised)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  trip point %u of %s: %d mC, was %d mC\n",
				       hl_trips[i].trip, hl_zones[hl_trips[i].zone],
				       hl_trips[i].ours, hl_trips[i].stock);
	if (hl_trips_full)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "  note: there are more trip points than this code keeps\n");

	hl_peak = max(hl_peak, hl_temps(temp));
	n += scnprintf(buf + n, PAGE_SIZE - n, "  hottest sensor now, in mC:");
	for (i = 0; i <= THERM_CLUSTERS; i++)
		if (temp[i] != HL_NO_TEMP)
			n += scnprintf(buf + n, PAGE_SIZE - n, " %s %d", hl_part[i], temp[i]);
	if (hl_floor && hl_peak != HL_NO_TEMP)
		n += scnprintf(buf + n, PAGE_SIZE - n, "; highest since ttj_mc was set: %d",
			       hl_peak);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");

	/* A row above 0 that is set is a limit, as thermal_interface.c reads it. */
	for (i = 0; i < THERM_CLUSTERS; i++) {
		if (temp[i] == HL_NO_TEMP)
			continue;
		opp = readl(hl_therm + THERM_LIMIT_OPP + 4 * i);
		if ((int)opp > 0 && opp != THERM_UNSET)
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  the firmware holds %s at row %d, %u kHz\n",
				       hl_part[i], (int)opp,
				       readl(hl_therm + THERM_LIMIT_FREQ + 4 * i));
		else
			n += scnprintf(buf + n, PAGE_SIZE - n,
				       "  the firmware does not hold %s back\n", hl_part[i]);
	}

	return n;
}

static int hl_status_freq(char *buf, int n)
{
	struct cpufreq_policy *policy;
	unsigned int cpu;
	int asked;

	n += scnprintf(buf + n, PAGE_SIZE - n, "frequency limits: %s\n",
		       helioz_no_freq_limits ? "ignored (freq_limits is N)" :
					       "in force (freq_limits is Y)");

	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (policy->cpu == cpu) {
			asked = freq_qos_read_value(&policy->constraints, FREQ_QOS_MAX);
			n += scnprintf(buf + n, PAGE_SIZE - n, "  cpu %*pbl: ",
				       cpumask_pr_args(policy->related_cpus));
			if (asked >= (int)policy->cpuinfo.max_freq)
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "nobody asks for less than %u kHz\n",
					       policy->cpuinfo.max_freq);
			else
				n += scnprintf(buf + n, PAGE_SIZE - n,
					       "%d kHz at most is asked for, cpufreq goes up to %u kHz\n",
					       asked, policy->max);
		}
		cpufreq_cpu_put(policy);
	}

	return n;
}

static int hl_status_get(char *buf, const struct kernel_param *kp)
{
	int n = 0, critical;

	if (!hl_ready)
		return scnprintf(buf, PAGE_SIZE, "starting\n");

	mutex_lock(&hl_lock);
	hl_setup(false);
	if (hl_therm)
		n = hl_status_heat(buf, n);
	else
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "heat: the heat control of the firmware was not found, ttj_mc is not available\n");
	n = hl_status_freq(buf, n);

	critical = hl_critical();
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "ttj_mc takes %u to %u mC. Not touched: the hardware reset at %u mC",
		       HL_TTJ_MIN, hl_ttj_max(), HL_HW_RESET);
	if (critical)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       ", the power-off of the kernel at %d mC", critical);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	mutex_unlock(&hl_lock);

	return n;
}

static const struct kernel_param_ops hl_status_ops = {
	.get = hl_status_get,
};
module_param_cb(status, &hl_status_ops, NULL, 0444);

static int __init hl_init(void)
{
	struct cpufreq_policy *policy;
	int ret;

	/* A value of Kconfig; one of the command line was checked when it came. */
	if (hl_floor && (hl_floor < HL_TTJ_MIN || hl_floor > hl_ttj_cap())) {
		pr_warn("a target of %u mC from boot is not accepted\n", hl_floor);
		hl_floor = 0;
	}

	ret = cpufreq_register_notifier(&hl_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		pr_warn("cannot watch for the cpufreq driver (%d), values from boot wait for the first use\n",
			ret);
	hl_ready = true;

	/* A cpufreq driver that is part of the kernel image has its policies by now. */
	policy = cpufreq_cpu_get(cpumask_first(cpu_online_mask));
	if (policy) {
		cpufreq_cpu_put(policy);
		schedule_work(&hl_boot_work);
	}

	return 0;
}
late_initcall(hl_init);
