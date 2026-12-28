// SPDX-License-Identifier: GPL-2.0
/*
 * Runs kernel-5.10/drivers/cpufreq/helioz_limits.c against a simulated
 * firmware memory, heat service, thermal zones and cpufreq core. See run.sh.
 *
 *   test SCENARIO [verbose]
 */

#include "helioz_limits.c"

/* ---- the world ---------------------------------------------------------- */

unsigned long mock_jiffies = 100000;
int log_on;
struct cpumask mock_online = { 0xff }, mock_possible = { 0xff };
struct workqueue_struct *system_freezable_power_efficient_wq;

static int failed, checks;
#define check(cond) do { \
	checks++; \
	if (!(cond)) { \
		failed++; \
		printf("  FAILED line %d: %s\n", __LINE__, #cond); \
	} \
} while (0)

/* The memory of the firmware's heat control: one page of 32 bit words. */
#define MEM_SIZE 0x400
static u32 mem[MEM_SIZE / 4];
#define W(off) mem[(off) / 4]
static bool has_node = true;
static unsigned long node_size = MEM_SIZE;
static unsigned int n_writes, n_maps;

u32 readl(const void *addr)
{
	return *(const u32 *)addr;
}

void writel(u32 val, void *addr)
{
	unsigned long off = (char *)addr - (char *)mem;

	/* Only the three targets and the three budgets may ever be written. */
	check(off == 0x100 || off == 0x104 || off == 0x108 ||
	      off == 0x110 || off == 0x114 || off == 0x118);
	*(u32 *)addr = val;
	n_writes++;
}

void *ioremap(unsigned long phys, unsigned long size)
{
	check(phys == 0x114000 && size == node_size);
	n_maps++;
	return mem;
}

static struct device_node node;

struct device_node *of_find_compatible_node(struct device_node *from, const char *type,
					    const char *compat)
{
	return has_node && !strcmp(compat, "mediatek,therm_intf") ? &node : NULL;
}

int of_address_to_resource(struct device_node *np, int index, struct resource *res)
{
	if (np != &node || index)
		return -EINVAL;
	res->start = 0x114000;
	res->end = res->start + node_size - 1;
	return 0;
}

void of_node_put(struct device_node *np)
{
}

/* work: immediate work runs when the test says so, delayed work as time passes */
static struct work_struct *queued[8];
static unsigned int n_queued, n_ticks;
static struct delayed_work *timer;

bool schedule_work(struct work_struct *w)
{
	if (w->pending)
		return false;
	w->pending = 1;
	assert(n_queued < ARRAY_SIZE(queued));
	queued[n_queued++] = w;
	return true;
}

static void run_works(void)
{
	struct work_struct *w;

	while (n_queued) {
		w = queued[0];
		memmove(queued, queued + 1, --n_queued * sizeof(queued[0]));
		w->pending = 0;
		w->fn(w);
	}
}

bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
	if (dw->work.pending)
		return false;
	dw->work.pending = 1;
	dw->due = jiffies + delay;
	timer = dw;
	return true;
}

bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
	bool was = dw->work.pending;

	dw->work.pending = 1;
	dw->due = jiffies + delay;
	timer = dw;
	return was;
}

bool cancel_delayed_work(struct delayed_work *dw)
{
	bool was = dw->work.pending;

	dw->work.pending = 0;
	return was;
}

static bool timer_pending(void)
{
	return timer && timer->work.pending;
}

static void advance(unsigned long ticks)
{
	while (ticks--) {
		mock_jiffies++;
		if (timer_pending() && time_after_eq(jiffies, timer->due)) {
			timer->work.pending = 0;
			n_ticks++;
			timer->work.fn(&timer->work);
		}
	}
}

/* cpufreq: two policies, as mediatek-cpufreq-hw makes them on the MT6789 */
static struct cpumask little_cpus = { 0x3f }, big_cpus = { 0xc0 };
static struct cpufreq_policy pol[2] = {
	{ .related_cpus = &little_cpus, .cpu = 0, .cpuinfo = { 2000000 },
	  .max = 2000000, .constraints = { FREQ_QOS_MAX_DEFAULT_VALUE } },
	{ .related_cpus = &big_cpus, .cpu = 6, .cpuinfo = { 2200000 },
	  .max = 2200000, .constraints = { FREQ_QOS_MAX_DEFAULT_VALUE } },
};
static bool have_policies;
static unsigned int n_updates[2];
static struct notifier_block *policy_nb;
static int register_ret;
static unsigned int pol_refs;

/* The limit that the overclock code holds on a policy itself. */
static s32 own_limit[2] = { FREQ_QOS_MAX_DEFAULT_VALUE, FREQ_QOS_MAX_DEFAULT_VALUE };

s32 helioz_cpu_oc_own_limit(struct cpufreq_policy *policy)
{
	return own_limit[policy - pol];
}

/* How cpufreq_set_policy() takes its maximum: through linux/helioz_limits.h. */
static void policy_limits(struct cpufreq_policy *p)
{
	s32 max = helioz_limits_max(p, freq_qos_read_value(&p->constraints, FREQ_QOS_MAX));

	p->max = min_t(unsigned int, max, p->cpuinfo.max_freq);
}

s32 freq_qos_read_value(struct freq_constraints *qos, enum freq_qos_req_type type)
{
	check(type == FREQ_QOS_MAX);
	return qos->max;
}

struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu)
{
	if (!have_policies || !cpumask_test_cpu(cpu, &mock_online))
		return NULL;
	pol_refs++;
	return &pol[cpu >= 6];
}

void cpufreq_cpu_put(struct cpufreq_policy *policy)
{
	check(pol_refs > 0);
	pol_refs--;
}

void refresh_frequency_limits(struct cpufreq_policy *p)
{
	check(p->rwsem.held);
	n_updates[p - pol]++;
	policy_limits(p);
}

int cpufreq_register_notifier(struct notifier_block *nb, unsigned int list)
{
	check(list == CPUFREQ_POLICY_NOTIFIER);
	if (!register_ret)
		policy_nb = nb;
	return register_ret;
}

/* A limit as a driver or a program asks for it. */
static void ask_max(unsigned int p, s32 khz)
{
	pol[p].constraints.max = khz;
	policy_limits(&pol[p]);
}

/* mediatek-cpufreq-hw.ko is loaded: the policies appear, one after the other. */
static void driver_probe(void)
{
	unsigned int i;

	have_policies = true;
	for (i = 0; i < 2; i++) {
		policy_limits(&pol[i]);
		if (policy_nb)
			check(policy_nb->notifier_call(policy_nb, CPUFREQ_CREATE_POLICY,
						       &pol[i]) == NOTIFY_OK);
	}
}

/* thermal zones */
struct zone {
	const char *name;
	bool there;
	struct thermal_zone_device tz;
	struct { enum thermal_trip_type type; int temp; } trip[4];
	unsigned int sets, updates, update_calls;
	int fail_set;
};

static int z_type(struct thermal_zone_device *tz, int trip, enum thermal_trip_type *type);
static int z_temp(struct thermal_zone_device *tz, int trip, int *temp);
static int z_set(struct thermal_zone_device *tz, int trip, int temp);
static struct thermal_zone_device_ops z_ops = { z_type, z_temp, z_set };

enum { Z_SOC_MAX, Z_GPU2, Z_GPU1, Z_BIG1, Z_BOARD };
static struct zone zones[] = {
	[Z_SOC_MAX] = { "soc_max", true, { 1, &z_ops }, { { THERMAL_TRIP_CRITICAL, 113500 } } },
	[Z_GPU2] = { "gpu2", true, { 1, &z_ops }, { { THERMAL_TRIP_PASSIVE, 85000 } } },
	[Z_GPU1] = { "gpu1", true, { 2, &z_ops },
		     { { THERMAL_TRIP_HOT, 100000 }, { THERMAL_TRIP_ACTIVE, 90000 } } },
	/* a critical trip point below the targets that are set: never written either */
	[Z_BIG1] = { "cpu_big1", true, { 1, &z_ops }, { { THERMAL_TRIP_CRITICAL, 98000 } } },
	/* not a sensor of the SoC: nothing may ever write it */
	[Z_BOARD] = { "ap_ntc", true, { 1, &z_ops }, { { THERMAL_TRIP_PASSIVE, 45000 } } },
};

static struct zone *zone_of(struct thermal_zone_device *tz)
{
	return (struct zone *)((char *)tz - offsetof(struct zone, tz));
}

static int z_type(struct thermal_zone_device *tz, int trip, enum thermal_trip_type *type)
{
	check(trip >= 0 && trip < tz->trips);
	*type = zone_of(tz)->trip[trip].type;
	return 0;
}

static int z_temp(struct thermal_zone_device *tz, int trip, int *temp)
{
	check(trip >= 0 && trip < tz->trips);
	*temp = zone_of(tz)->trip[trip].temp;
	return 0;
}

static int z_set(struct thermal_zone_device *tz, int trip, int temp)
{
	struct zone *z = zone_of(tz);

	check(trip >= 0 && trip < tz->trips);
	/* soc_temp_lvts.ko would move the hardware reset with it. */
	check(z->trip[trip].type != THERMAL_TRIP_CRITICAL);
	check(z != &zones[Z_BOARD]);
	if (z->fail_set)
		return z->fail_set;
	z->trip[trip].temp = temp;
	z->sets++;
	return 0;
}

void thermal_zone_device_update(struct thermal_zone_device *tz, enum thermal_notify_event event)
{
	struct zone *z = zone_of(tz);

	/* Only a zone of which a trip point was just written. */
	check(event == THERMAL_EVENT_UNSPECIFIED && z->sets > z->updates);
	z->updates = z->sets;
	z->update_calls++;
}

struct thermal_zone_device *thermal_zone_get_zone_by_name(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(zones); i++)
		if (zones[i].there && !strcmp(zones[i].name, name))
			return &zones[i].tz;

	return ERR_PTR(-ENODEV);
}

static void zones_there(bool there)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(zones); i++)
		zones[i].there = there;
}

/* ---- formatting --------------------------------------------------------- */

/* The conversions that the code uses: %s %d %u %c %% and %*pbl. */
int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	char piece[64];
	size_t n = 0;
	va_list ap;

	if (!size)
		return 0;

	va_start(ap, fmt);
	while (*fmt) {
		const char *text = piece;

		if (*fmt != '%') {
			piece[0] = *fmt++;
			piece[1] = '\0';
		} else if (!strncmp(fmt, "%*pbl", 5)) {
			const struct cpumask *m;
			int first = -1, cpu, len = 0;

			va_arg(ap, int);
			m = va_arg(ap, const struct cpumask *);
			piece[0] = '\0';
			for (cpu = 0; cpu <= nr_cpu_ids; cpu++) {
				bool set = cpu < nr_cpu_ids && cpumask_test_cpu(cpu, m);

				if (set && first < 0)
					first = cpu;
				if (!set && first >= 0) {
					len += snprintf(piece + len, sizeof(piece) - len,
							first == cpu - 1 ? "%s%d" : "%s%d-%d",
							len ? "," : "", first, cpu - 1);
					first = -1;
				}
			}
			fmt += 5;
		} else {
			switch (fmt[1]) {
			case 's':
				text = va_arg(ap, const char *);
				break;
			case 'd':
				snprintf(piece, sizeof(piece), "%d", va_arg(ap, int));
				break;
			case 'u':
				snprintf(piece, sizeof(piece), "%u", va_arg(ap, unsigned int));
				break;
			case 'c':
				piece[0] = va_arg(ap, int);
				piece[1] = '\0';
				break;
			case '%':
				strcpy(piece, "%");
				break;
			default:
				printf("  FAILED: conversion %%%c is not known here\n", fmt[1]);
				failed++;
				piece[0] = '\0';
			}
			fmt += 2;
		}

		while (*text && n < size - 1)
			buf[n++] = *text++;
	}
	va_end(ap);
	buf[n] = '\0';

	return n;
}

int kstrtouint(const char *s, unsigned int base, unsigned int *res)
{
	unsigned long long v;
	char *end;

	if (!*s || *s == '-' || *s == ' ')
		return -EINVAL;
	errno = 0;
	v = strtoull(s, &end, base);
	if (end == s || (*end && strcmp(end, "\n")))
		return -EINVAL;
	if (errno || v > UINT_MAX)
		return -ERANGE;
	*res = v;
	return 0;
}

int kstrtobool(const char *s, bool *res)
{
	switch (s[0]) {
	case 'y': case 'Y': case '1':
		*res = true;
		return 0;
	case 'n': case 'N': case '0':
		*res = false;
		return 0;
	}
	return -EINVAL;
}

/* ---- helpers ------------------------------------------------------------ */

#define UNSET 0x27bc86aau
#define TTJ(i) W(0x100 + 4 * (i))
#define BUDGET(i) W(0x110 + 4 * (i))
enum { CPU, GPU, APU };

static char page[PAGE_SIZE];

static int set(const struct kernel_param *p, const char *val)
{
	return p->ops->set(val, p);
}

static const char *get(const struct kernel_param *p)
{
	int n = p->ops->get(page, p);

	check(n >= 0 && n < PAGE_SIZE && page[n] == '\0' && (size_t)n == strlen(page));
	return page;
}

static const char *status(void)
{
	const char *s = get(&param_status);

	check(strlen(s) < PAGE_SIZE - 200);
	if (log_on)
		printf("%s", s);
	return s;
}

static void temps(int little, int big, int gpu)
{
	W(0x220) = little;
	W(0x224) = big;
	W(0x228) = UNSET;	/* no third cluster on the MT6789 */
	W(0x180) = gpu;
}

/* The memory as the firmware starts with it. */
static void world(u32 ttj, u32 budget)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mem); i++)
		mem[i] = UNSET;
	for (i = 0; i < 3; i++) {
		TTJ(i) = ttj;
		BUDGET(i) = budget;
	}
	temps(45000, 47000, 44000);
}

/* The kernel starts, then the module of the cpufreq driver is loaded. */
static void boot(void)
{
	check(initcall_hl_init() == 0);
	run_works();
	driver_probe();
	run_works();
}

/* ---- scenarios ---------------------------------------------------------- */

/* Nothing is asked for: nothing is written, nothing runs. */
static void sc_stock(void)
{
	const char *s;

	world(95000, UNSET);
	boot();
	check(n_maps == 1);
	advance(20 * HZ);
	check(n_writes == 0 && n_ticks == 0 && !timer_pending());
	check(zones[Z_GPU2].sets == 0 && zones[Z_GPU1].sets == 0);
	check(n_updates[0] == 0 && n_updates[1] == 0);
	check(!helioz_freq_limits_ignored());
	check(!strcmp(get(&param_ttj_mc), "0\n"));
	check(!strcmp(get(&param_freq_limits), "Y\n"));
	check(!strcmp(get(&param_hold_budget), "Y\n"));

	s = status();
	check(strstr(s, "heat: stock (ttj_mc is 0)\n"));
	check(strstr(s, "cpu/gpu/apu: 95000 95000 95000; before the heat service started: 95000 95000 95000\n"));
	check(strstr(s, "power budget, cpu/gpu/apu: unset unset unset;"));
	check(strstr(s, "hottest sensor now, in mC: little 45000 big 47000 gpu 44000\n"));
	check(!strstr(s, "prime"));
	check(strstr(s, "the firmware does not hold little back\n"));
	check(strstr(s, "frequency limits: in force (freq_limits is Y)\n"));
	check(strstr(s, "cpu 0-5: nobody asks for less than 2000000 kHz\n"));
	check(strstr(s, "cpu 6-7: nobody asks for less than 2200000 kHz\n"));
	check(strstr(s, "ttj_mc takes 60000 to 110000 mC. Not touched: the hardware reset at 113500 mC, the power-off of the kernel at 113500 mC\n"));
	check(n_writes == 0);

	/* 0 again, and the two switches at their stock value: still nothing. */
	check(set(&param_ttj_mc, "0") == 0);
	check(set(&param_freq_limits, "Y") == 0);
	check(set(&param_hold_budget, "Y") == 0);
	advance(5 * HZ);
	check(n_writes == 0 && n_ticks == 0 && n_updates[0] == 0);
}

/* A target at run time, a heat service that lowers it, and back to stock. */
static void sc_runtime(void)
{
	const char *s;
	unsigned int n;

	world(95000, UNSET);
	temps(91000, 93000, 90000);
	boot();

	check(set(&param_ttj_mc, "110000\n") == 0);
	check(TTJ(CPU) == 110000 && TTJ(GPU) == 110000 && TTJ(APU) == 110000);
	check(BUDGET(CPU) == UNSET && BUDGET(GPU) == UNSET && BUDGET(APU) == UNSET);
	check(n_writes == 3);
	check(zones[Z_GPU2].trip[0].temp == 110000);
	check(zones[Z_GPU1].trip[0].temp == 110000 && zones[Z_GPU1].trip[1].temp == 110000);
	check(zones[Z_SOC_MAX].trip[0].temp == 113500 && zones[Z_SOC_MAX].sets == 0);
	check(zones[Z_BIG1].trip[0].temp == 98000 && zones[Z_BIG1].sets == 0);
	check(zones[Z_BOARD].trip[0].temp == 45000);
	/* Each zone looked at its trip points again, once, after the last write. */
	check(zones[Z_GPU2].update_calls == 1 && zones[Z_GPU2].updates == 1);
	check(zones[Z_GPU1].update_calls == 1 && zones[Z_GPU1].updates == 2);
	check(zones[Z_SOC_MAX].update_calls == 0 && zones[Z_BOARD].update_calls == 0);
	check(timer_pending() && timer->due == jiffies + HZ / 20);
	check(!strcmp(get(&param_ttj_mc), "110000\n"));

	/* The heat service lowers the targets: put back at the next look. */
	advance(3);
	TTJ(CPU) = 75000;
	TTJ(GPU) = 75000;
	advance(HZ / 20);
	check(TTJ(CPU) == 110000 && TTJ(GPU) == 110000);

	/* It sets a power budget: back to what the firmware started with. */
	BUDGET(CPU) = 3000;
	advance(HZ / 20);
	check(BUDGET(CPU) == UNSET);

	/* A target above ours is theirs to choose. */
	TTJ(APU) = 112000;
	n = n_writes;
	advance(HZ);
	check(TTJ(APU) == 112000 && n_writes == n);

	s = status();
	check(strstr(s, "heat: the firmware gets a target of 110000 mC or more (ttj_mc)\n"));
	check(strstr(s, "cpu/gpu/apu: 110000 110000 112000; before the heat service started: 95000 95000 95000\n"));
	check(strstr(s, "    cpu: replaced 2 times, last 1 s ago, it was 75000\n"));
	check(strstr(s, "    apu: replaced 1 time, last 1 s ago, it was 95000\n"));
	check(strstr(s, "power budget, cpu/gpu/apu: unset unset unset;"));
	check(strstr(s, "    cpu: replaced 1 time, last 1 s ago, it was 3000\n"));
	check(strstr(s, "  trip point 0 of gpu2: 110000 mC, was 85000 mC\n"));
	check(strstr(s, "  trip point 1 of gpu1: 110000 mC, was 90000 mC\n"));
	check(strstr(s, "highest since ttj_mc was set: 93000\n"));

	/* The firmware limits a cluster all the same: status says so. Row 0 is no limit. */
	W(0x260) = 3;
	W(0x200) = 1500000;
	W(0x264) = 0;
	W(0x204) = 2200000;
	s = status();
	check(strstr(s, "  the firmware holds little at row 3, 1500000 kHz\n"));
	check(strstr(s, "  the firmware does not hold big back\n"));

	/* A lower target: ours go down with it, theirs stays. */
	check(set(&param_ttj_mc, "100000") == 0);
	check(TTJ(CPU) == 100000 && TTJ(GPU) == 100000 && TTJ(APU) == 112000);
	check(zones[Z_GPU2].trip[0].temp == 100000);
	check(zones[Z_GPU1].trip[0].temp == 100000 && zones[Z_GPU1].trip[1].temp == 100000);
	check(BUDGET(CPU) == UNSET);

	/* And up again: the hot trip point of gpu1 was 100000 before. */
	check(set(&param_ttj_mc, "104000") == 0);
	check(TTJ(CPU) == 104000 && zones[Z_GPU1].trip[0].temp == 104000);

	/* Stock: everybody gets back what they wrote last. */
	check(set(&param_ttj_mc, "0") == 0);
	check(TTJ(CPU) == 75000 && TTJ(GPU) == 75000 && TTJ(APU) == 112000);
	check(BUDGET(CPU) == 3000 && BUDGET(GPU) == UNSET);
	check(zones[Z_GPU2].trip[0].temp == 85000);
	check(zones[Z_GPU1].trip[0].temp == 100000 && zones[Z_GPU1].trip[1].temp == 90000);
	check(zones[Z_SOC_MAX].sets == 0 && zones[Z_BOARD].sets == 0 && zones[Z_BIG1].sets == 0);
	check(zones[Z_GPU2].updates == zones[Z_GPU2].sets);
	check(zones[Z_GPU1].updates == zones[Z_GPU1].sets);
	check(!timer_pending());
	n = n_writes;
	TTJ(CPU) = 70000;
	BUDGET(GPU) = 1000;
	advance(10 * HZ);
	check(n_writes == n && TTJ(CPU) == 70000 && BUDGET(GPU) == 1000);
	/* A look that was already on its way when the target went: it does nothing. */
	hl_tick(&hl_work.work);
	check(n_writes == n && !timer_pending());
	s = status();
	check(strstr(s, "heat: stock (ttj_mc is 0)\n"));
	check(!strstr(s, "trip point"));
	check(!strstr(s, "highest since"));
	/* What was replaced the last time stays to be read. */
	check(strstr(s, "    cpu: replaced 2 times, last 11 s ago, it was 75000\n"));
	check(n_updates[0] == 0 && n_updates[1] == 0);

	/* A target again: the counts and the highest reading start anew. */
	temps(60000, 61000, 59000);
	check(set(&param_ttj_mc, "100000") == 0);
	check(TTJ(CPU) == 100000 && BUDGET(CPU) == UNSET && BUDGET(GPU) == UNSET);
	s = status();
	check(strstr(s, "    cpu: replaced 1 time, last 0 s ago, it was 70000\n"));
	check(strstr(s, "    gpu: replaced 1 time, last 0 s ago, it was 1000\n"));
	check(!strstr(s, "apu: replaced"));
	check(strstr(s, "highest since ttj_mc was set: 61000\n"));
}

/* Words that nobody has set: the firmware works with 95 C then. */
static void sc_unset(void)
{
	world(UNSET, UNSET);
	boot();

	/* Below what the firmware starts with there is nothing to raise. */
	check(set(&param_ttj_mc, "90000") == 0);
	advance(3 * HZ);
	check(n_writes == 0 && TTJ(CPU) == UNSET);
	check(zones[Z_GPU2].trip[0].temp == 90000);

	/* The heat service goes below it: raised. */
	TTJ(CPU) = 70000;
	advance(HZ);
	check(TTJ(CPU) == 90000 && TTJ(GPU) == UNSET);

	check(set(&param_ttj_mc, "110000") == 0);
	check(TTJ(CPU) == 110000 && TTJ(GPU) == 110000 && TTJ(APU) == 110000);
	check(strstr(status(), "before the heat service started: unset unset unset\n"));

	check(set(&param_ttj_mc, "0") == 0);
	check(TTJ(CPU) == 70000 && TTJ(GPU) == UNSET && TTJ(APU) == UNSET);
	check(BUDGET(CPU) == UNSET);
}

/* What is accepted. */
static void sc_range(void)
{
	world(95000, UNSET);
	boot();

	check(set(&param_ttj_mc, "59999") == -ERANGE);
	check(set(&param_ttj_mc, "110001") == -ERANGE);
	check(set(&param_ttj_mc, "115000") == -ERANGE);
	check(set(&param_ttj_mc, "4294967295") == -ERANGE);
	check(set(&param_ttj_mc, "abc") == -EINVAL);
	check(set(&param_ttj_mc, "") == -EINVAL);
	check(set(&param_ttj_mc, "-1") == -EINVAL);
	check(set(&param_ttj_mc, "100000 C") == -EINVAL);
	check(set(&param_freq_limits, "maybe") == -EINVAL);
	check(set(&param_hold_budget, "") == -EINVAL);
	check(n_writes == 0 && !timer_pending() && zones[Z_GPU2].sets == 0);
	check(!strcmp(get(&param_ttj_mc), "0\n"));

	check(set(&param_ttj_mc, "60000") == 0);
	check(set(&param_ttj_mc, "110000") == 0);
	check(TTJ(CPU) == 110000);
	/* A refused value changes nothing. */
	check(set(&param_ttj_mc, "111000") == -ERANGE);
	check(TTJ(CPU) == 110000 && !strcmp(get(&param_ttj_mc), "110000\n"));
	check(set(&param_ttj_mc, "0x186a0") == 0);
	check(TTJ(CPU) == 100000);

	/* A device tree with a lower critical trip point: 3.5 C below that. */
	zones[Z_SOC_MAX].trip[0].temp = 108000;
	check(set(&param_ttj_mc, "104501") == -ERANGE);
	check(set(&param_ttj_mc, "104500") == 0);
	check(strstr(status(), "ttj_mc takes 60000 to 104500 mC. Not touched: the hardware reset at 113500 mC, the power-off of the kernel at 108000 mC\n"));

	/* No zones (soc_temp_lvts.ko not loaded): what Kconfig allows. */
	zones_there(false);
	check(set(&param_ttj_mc, "110000") == 0);
	check(set(&param_ttj_mc, "110001") == -ERANGE);
	check(strstr(status(), "ttj_mc takes 60000 to 110000 mC. Not touched: the hardware reset at 113500 mC\n"));
	check(zones[Z_SOC_MAX].sets == 0);
}

/*
 * The same built with a maximum that Kconfig does not let through (116 C, see
 * run.sh): 110 C stays the most, with the thermal zones and without them.
 */
static void sc_rangewide(void)
{
	world(95000, UNSET);

	/* on the kernel command line */
	check(set(&param_ttj_mc, "110001") == -ERANGE);
	check(set(&param_ttj_mc, "113000") == -ERANGE);
	boot();

	check(set(&param_ttj_mc, "110001") == -ERANGE);
	check(set(&param_ttj_mc, "110000") == 0);
	zones_there(false);
	check(set(&param_ttj_mc, "110001") == -ERANGE);
	check(set(&param_ttj_mc, "113000") == -ERANGE);
	check(set(&param_ttj_mc, "113500") == -ERANGE);
	check(set(&param_ttj_mc, "116000") == -ERANGE);
	check(TTJ(CPU) == 110000);
	check(strstr(status(), "ttj_mc takes 60000 to 110000 mC. Not touched: the hardware reset at 113500 mC\n"));
}

/*
 * A target that was taken before the thermal zones were there, and a device
 * tree with a critical trip point below the one of the MT6789.
 */
static void sc_lowcrit(void)
{
	world(95000, UNSET);
	temps(80000, 82000, 79000);
	zones_there(false);
	boot();
	check(set(&param_ttj_mc, "110000") == 0);
	check(TTJ(CPU) == 110000);
	advance(3 * HZ);

	/* soc_temp_lvts.ko is loaded: critical at 108 C, so 104.5 C at most. */
	zones[Z_SOC_MAX].trip[0].temp = 108000;
	zones_there(true);
	advance(2 * HZ + 1);
	check(!strcmp(get(&param_ttj_mc), "104500\n"));
	check(TTJ(CPU) == 104500 && TTJ(GPU) == 104500 && TTJ(APU) == 104500);
	check(zones[Z_GPU2].trip[0].temp == 104500);
	check(zones[Z_SOC_MAX].trip[0].temp == 108000 && zones[Z_SOC_MAX].sets == 0);
	check(timer_pending());
	check(set(&param_ttj_mc, "104501") == -ERANGE);

	/* A critical trip point that leaves no room at all: the target goes. */
	zones[Z_SOC_MAX].trip[0].temp = 62000;
	advance(2 * HZ + 1);
	check(!strcmp(get(&param_ttj_mc), "0\n"));
	check(TTJ(CPU) == 95000 && TTJ(GPU) == 95000);
	check(zones[Z_GPU2].trip[0].temp == 85000);
	check(!timer_pending());
	check(set(&param_ttj_mc, "60000") == -ERANGE);
	check(zones[Z_SOC_MAX].sets == 0);
}

/* Zones that come later, and trip points that somebody else writes. */
static void sc_zones(void)
{
	const char *s;

	world(95000, UNSET);
	zones_there(false);
	boot();

	check(set(&param_ttj_mc, "105000") == 0);
	check(zones[Z_GPU2].sets == 0);
	advance(HZ);

	/* soc_temp_lvts.ko is loaded. */
	zones_there(true);
	advance(2 * HZ + 1);
	check(zones[Z_GPU2].trip[0].temp == 105000);
	check(zones[Z_GPU1].trip[0].temp == 105000 && zones[Z_GPU1].trip[1].temp == 105000);
	check(zones[Z_SOC_MAX].sets == 0 && zones[Z_BOARD].sets == 0);

	/* The heat service puts its own value in: raised again. */
	zones[Z_GPU2].trip[0].temp = 80000;
	advance(2 * HZ + 1);
	check(zones[Z_GPU2].trip[0].temp == 105000);
	s = status();
	check(strstr(s, "  trip point 0 of gpu2: 105000 mC, was 80000 mC\n"));

	/* A value above ours is left, also when ttj_mc goes away. */
	zones[Z_GPU2].trip[0].temp = 120000;
	advance(2 * HZ + 1);
	check(zones[Z_GPU2].trip[0].temp == 120000);
	check(!strstr(status(), "of gpu2"));

	/* A write that fails leaves the entry as it was. */
	zones[Z_GPU1].trip[1].temp = 70000;
	zones[Z_GPU1].fail_set = -EIO;
	advance(2 * HZ + 1);
	check(zones[Z_GPU1].trip[1].temp == 70000);
	zones[Z_GPU1].fail_set = 0;
	advance(2 * HZ + 1);
	check(zones[Z_GPU1].trip[1].temp == 105000);

	check(set(&param_ttj_mc, "0") == 0);
	check(zones[Z_GPU2].trip[0].temp == 120000);
	check(zones[Z_GPU1].trip[0].temp == 100000 && zones[Z_GPU1].trip[1].temp == 70000);

	/* The zones go while trip points are raised: nothing to do, no crash. */
	check(set(&param_ttj_mc, "105000") == 0);
	check(zones[Z_GPU1].trip[1].temp == 105000);
	zones_there(false);
	check(set(&param_ttj_mc, "0") == 0);
	advance(5 * HZ);
	check(zones[Z_GPU1].trip[1].temp == 105000);
	check(zones[Z_SOC_MAX].sets == 0 && zones[Z_BOARD].sets == 0);
}

/* Values of Kconfig for boot (built with them, see run.sh). */
static void sc_boot(void)
{
	unsigned int n;

	world(95000, UNSET);
	ask_max(0, 1500000);
	check(helioz_freq_limits_ignored());

	check(initcall_hl_init() == 0);
	run_works();
	/* No policy yet: the memory is not even looked for. */
	check(n_maps == 0 && n_writes == 0 && !timer_pending());

	driver_probe();
	/* The limit never counted. */
	check(pol[0].max == 2000000 && pol[1].max == 2200000);
	check(n_writes == 0);
	run_works();
	check(n_maps == 1);
	check(TTJ(CPU) == 105000 && TTJ(GPU) == 105000 && TTJ(APU) == 105000);
	check(zones[Z_GPU2].trip[0].temp == 105000);
	check(timer_pending());
	check(!strcmp(get(&param_ttj_mc), "105000\n"));
	check(!strcmp(get(&param_freq_limits), "N\n"));

	/* The heat service starts later and writes its budget. */
	advance(30 * HZ);
	BUDGET(CPU) = 2500;
	TTJ(CPU) = 80000;
	advance(HZ);
	check(BUDGET(CPU) == UNSET && TTJ(CPU) == 105000);

	/* A policy that appears again later (a cluster back online) changes nothing. */
	n = n_writes;
	driver_probe();
	run_works();
	check(n_writes == n && n_maps == 1);

	check(set(&param_ttj_mc, "0") == 0);
	check(set(&param_freq_limits, "Y") == 0);
	check(pol[0].max == 1500000 && TTJ(CPU) == 80000 && BUDGET(CPU) == 2500);
}

/* The same values on the kernel command line, before anything is set up. */
static void sc_cmdline(void)
{
	world(95000, UNSET);

	check(set(&param_ttj_mc, "200000") == -ERANGE);
	check(set(&param_ttj_mc, "50000") == -ERANGE);
	check(set(&param_ttj_mc, "108000") == 0);
	check(set(&param_freq_limits, "N") == 0);
	check(set(&param_hold_budget, "N") == 0);
	check(!strcmp(get(&param_status), "starting\n"));
	check(n_maps == 0 && n_writes == 0 && n_queued == 0 && !timer_pending());

	ask_max(1, 1800000);
	check(pol[1].max == 2200000);
	boot();
	check(TTJ(CPU) == 108000 && zones[Z_GPU2].trip[0].temp == 108000);
	check(pol[1].max == 2200000);

	/* hold_budget=N: the budget stays as the heat service writes it. */
	BUDGET(GPU) = 3000;
	advance(3 * HZ);
	check(BUDGET(GPU) == 3000);
	check(strstr(status(), "    left to the heat service (hold_budget is N)\n"));
}

/* Frequency limits. */
static void sc_freq(void)
{
	const char *s;

	world(95000, UNSET);
	boot();

	/* The power budget manager, a low battery, a program: all the same here. */
	ask_max(0, 1500000);
	check(pol[0].max == 1500000 && pol[1].max == 2200000);
	s = status();
	check(strstr(s, "  cpu 0-5: 1500000 kHz at most is asked for, cpufreq goes up to 1500000 kHz\n"));

	check(set(&param_freq_limits, "N\n") == 0);
	check(helioz_freq_limits_ignored());
	check(pol[0].max == 2000000 && pol[1].max == 2200000);
	/* One refresh for each policy, not for each CPU. */
	check(n_updates[0] == 1 && n_updates[1] == 1);
	s = status();
	check(strstr(s, "frequency limits: ignored (freq_limits is N)\n"));
	check(strstr(s, "  cpu 0-5: 1500000 kHz at most is asked for, cpufreq goes up to 2000000 kHz\n"));
	check(strstr(s, "  cpu 6-7: nobody asks for less than 2200000 kHz\n"));

	/* A new limit while they are ignored does not count either. */
	ask_max(1, 900000);
	check(pol[1].max == 2200000);

	/* N again: nothing to do. */
	check(set(&param_freq_limits, "0") == 0);
	check(n_updates[0] == 1 && n_updates[1] == 1);

	check(set(&param_freq_limits, "Y") == 0);
	check(!helioz_freq_limits_ignored());
	check(pol[0].max == 1500000 && pol[1].max == 900000);
	check(n_updates[0] == 2 && n_updates[1] == 2);

	/* The little cluster is offline: only the other policy is refreshed. */
	mock_online.bits = 0xc0;
	check(set(&param_freq_limits, "N") == 0);
	check(n_updates[0] == 2 && n_updates[1] == 3 && pol[1].max == 2200000);
	check(!strstr(status(), "cpu 0-5"));
	mock_online.bits = 0xff;

	/*
	 * The overclock code keeps a cluster off its top row while it rewrites
	 * the row: that limit is not one of those that are ignored.
	 */
	own_limit[1] = 2100000;
	down_write(&pol[1].rwsem);
	refresh_frequency_limits(&pol[1]);
	up_write(&pol[1].rwsem);
	check(pol[1].max == 2100000);
	own_limit[1] = FREQ_QOS_MAX_DEFAULT_VALUE;
	down_write(&pol[1].rwsem);
	refresh_frequency_limits(&pol[1]);
	up_write(&pol[1].rwsem);
	check(pol[1].max == 2200000);
	/* With the limits in force it is one request among the others. */
	check(set(&param_freq_limits, "Y") == 0);
	check(pol[1].max == 900000);

	/* Heat was never asked for. */
	check(n_writes == 0 && !timer_pending() && zones[Z_GPU2].sets == 0);
}

/* No heat control in the device tree, or not the one this code knows. */
static void sc_nonode(void)
{
	world(95000, UNSET);
	if (node_size == MEM_SIZE)
		has_node = false;
	boot();

	check(set(&param_ttj_mc, "100000") == -ENODEV);
	check(set(&param_ttj_mc, "0") == 0);
	check(set(&param_ttj_mc, "200000") == -ERANGE);
	check(set(&param_hold_budget, "N") == 0);
	check(!strcmp(get(&param_ttj_mc), "0\n"));
	check(strstr(status(), "heat: the heat control of the firmware was not found, ttj_mc is not available\n"));
	check(n_maps == 0 && n_writes == 0 && !timer_pending() && zones[Z_GPU2].sets == 0);

	ask_max(0, 1200000);
	check(set(&param_freq_limits, "N") == 0);
	check(pol[0].max == 2000000);
	check(strstr(status(), "frequency limits: ignored (freq_limits is N)\n"));
}

/* Power budgets. */
static void sc_budget(void)
{
	world(95000, UNSET);
	temps(80000, 82000, 79000);
	boot();
	check(set(&param_ttj_mc, "100000") == 0);

	BUDGET(CPU) = 3000;
	BUDGET(GPU) = 2000;
	advance(HZ / 20);
	check(BUDGET(CPU) == UNSET && BUDGET(GPU) == UNSET && BUDGET(APU) == UNSET);

	/* N hands them back at once, and leaves what comes later. */
	check(set(&param_hold_budget, "N") == 0);
	check(BUDGET(CPU) == 3000 && BUDGET(GPU) == 2000);
	check(!strcmp(get(&param_hold_budget), "N\n"));
	BUDGET(CPU) = 2500;
	advance(HZ);
	check(BUDGET(CPU) == 2500 && TTJ(CPU) == 100000);

	check(set(&param_hold_budget, "Y") == 0);
	check(BUDGET(CPU) == UNSET && BUDGET(GPU) == UNSET);

	/* Without a target the budgets are not held. */
	check(set(&param_ttj_mc, "0") == 0);
	check(BUDGET(CPU) == 2500 && BUDGET(GPU) == 2000);
	BUDGET(CPU) = 1000;
	advance(3 * HZ);
	check(BUDGET(CPU) == 1000);
}

/* A firmware that starts with 0 for "no budget": every number is a budget. */
static void sc_budgetzero(void)
{
	world(95000, 0);
	temps(80000, 82000, 79000);
	boot();
	check(set(&param_ttj_mc, "100000") == 0);
	check(n_writes == 3 && BUDGET(CPU) == 0);

	BUDGET(CPU) = 3000;
	BUDGET(GPU) = UNSET;
	advance(HZ / 20);
	check(BUDGET(CPU) == 0 && BUDGET(GPU) == 0 && BUDGET(APU) == 0);
	check(strstr(status(), "power budget, cpu/gpu/apu: 0 0 0; before the heat service started: 0 0 0\n"));
	check(strstr(status(), "    cpu: replaced 1 time, last 0 s ago, it was 3000\n"));
	check(strstr(status(), "    gpu: replaced 1 time, last 0 s ago, it was unset\n"));

	check(set(&param_ttj_mc, "0") == 0);
	check(BUDGET(CPU) == 3000 && BUDGET(GPU) == UNSET && BUDGET(APU) == 0);
}

/* A target for boot above the maximum (built so, see run.sh) is not taken. */
static void sc_badboot(void)
{
	world(95000, UNSET);
	boot();
	advance(5 * HZ);
	check(n_writes == 0 && !timer_pending() && zones[Z_GPU2].sets == 0);
	check(!strcmp(get(&param_ttj_mc), "0\n"));
	check(set(&param_ttj_mc, "100001") == -ERANGE);
	check(set(&param_ttj_mc, "100000") == 0);
	check(TTJ(CPU) == 100000);
}

/* A firmware that starts with a number as budget: only a tighter one is replaced. */
static void sc_budgetnum(void)
{
	world(95000, 5000);
	temps(80000, 82000, 79000);
	boot();
	check(set(&param_ttj_mc, "100000") == 0);
	check(n_writes == 3);

	BUDGET(CPU) = 6000;
	advance(HZ);
	check(BUDGET(CPU) == 6000);
	BUDGET(CPU) = 4000;
	advance(HZ / 20);
	check(BUDGET(CPU) == 5000);
	check(strstr(status(), "power budget, cpu/gpu/apu: 5000 5000 5000; before the heat service started: 5000 5000 5000\n"));
	check(set(&param_ttj_mc, "0") == 0);
	check(BUDGET(CPU) == 4000);
}

/*
 * The words were not seen before the heat service: what they held at boot
 * is not known, so the budgets are left alone. The targets are not.
 */
static void sc_latelook(void)
{
	world(95000, UNSET);
	register_ret = -EINVAL;
	check(initcall_hl_init() == 0);
	run_works();
	driver_probe();
	run_works();
	check(n_maps == 0);

	TTJ(CPU) = 85000;
	BUDGET(CPU) = 3000;
	check(set(&param_ttj_mc, "105000") == 0);
	check(n_maps == 1);
	check(TTJ(CPU) == 105000 && TTJ(GPU) == 105000);
	advance(2 * HZ);
	check(BUDGET(CPU) == 3000);
	BUDGET(CPU) = 2000;
	BUDGET(GPU) = 1500;
	advance(2 * HZ);
	check(BUDGET(CPU) == 2000 && BUDGET(GPU) == 1500);
	check(strstr(status(), "    left alone: the budgets were not seen before the heat service started\n"));
	check(strstr(status(), "when this code first looked: 85000 95000 95000\n"));
	check(set(&param_ttj_mc, "0") == 0);
	check(TTJ(CPU) == 85000 && TTJ(GPU) == 95000);
}

/* A cpufreq driver inside the kernel image: its policies are there at init. */
static void sc_builtin(void)
{
	world(95000, UNSET);
	have_policies = true;
	check(initcall_hl_init() == 0);
	check(n_queued == 1);
	run_works();
	check(n_maps == 1);
	BUDGET(CPU) = 3000;
	check(set(&param_ttj_mc, "100000") == 0);
	advance(2 * HZ);
	check(BUDGET(CPU) == UNSET);
}

/* How often it looks. */
static void sc_pace(void)
{
	unsigned int n;

	world(95000, UNSET);
	boot();
	check(set(&param_ttj_mc, "100000") == 0);

	/* Cool: once a second after the first look. */
	n = n_ticks;
	advance(10 * HZ);
	check(n_ticks - n >= 10 && n_ticks - n <= 11);

	/* Warm: every 48 ms. */
	temps(69999, 70000, 60000);
	advance(HZ);
	n = n_ticks;
	advance(10 * HZ);
	check(n_ticks - n >= 200 && n_ticks - n <= 210);

	/* Just below: slow again. */
	temps(69999, 69999, 69999);
	advance(HZ);
	n = n_ticks;
	advance(10 * HZ);
	check(n_ticks - n >= 10 && n_ticks - n <= 11);

	/* The firmware reports no temperature: look often, to be sure. */
	temps(UNSET, UNSET, UNSET);
	advance(HZ);
	n = n_ticks;
	advance(HZ);
	check(n_ticks - n >= 20);
	check(strstr(status(), "hottest sensor now, in mC:; highest since ttj_mc was set: 70000\n"));

	/* A reading that cannot be one is not taken for a temperature. */
	temps(900000, -80000, 45000);
	advance(HZ);
	check(strstr(status(), "hottest sensor now, in mC: gpu 45000; highest since ttj_mc was set: 70000\n"));

	check(set(&param_ttj_mc, "0") == 0);
	n = n_ticks;
	advance(10 * HZ);
	check(n_ticks == n);
}

/* Everything at once: the text of status still fits. */
static void sc_full(void)
{
	unsigned int i;

	world(95000, UNSET);
	temps(109000, 109500, 108000);
	W(0x228) = 107000;
	boot();
	check(set(&param_ttj_mc, "110000") == 0);
	check(set(&param_freq_limits, "N") == 0);
	for (i = 0; i < 3; i++) {
		TTJ(i) = 60000;
		BUDGET(i) = 1234567;
		W(0x260 + 4 * i) = 15;
		W(0x200 + 4 * i) = 1234567;
	}
	advance(HZ);
	ask_max(0, 500000);
	ask_max(1, 500000);
	check(strlen(status()) > 1000);
	check(strstr(status(), "hottest sensor now, in mC: little 109000 big 109500 prime 107000 gpu 108000;"));
	check(strstr(status(), "  the firmware holds prime at row 15, 1234567 kHz\n"));
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "stock", sc_stock }, { "runtime", sc_runtime }, { "unset", sc_unset },
	{ "range", sc_range }, { "rangewide", sc_rangewide }, { "lowcrit", sc_lowcrit },
	{ "zones", sc_zones },
	{ "boot", sc_boot }, { "cmdline", sc_cmdline }, { "freq", sc_freq },
	{ "nonode", sc_nonode }, { "smallnode", sc_nonode }, { "budget", sc_budget },
	{ "budgetzero", sc_budgetzero }, { "badboot", sc_badboot },
	{ "budgetnum", sc_budgetnum }, { "latelook", sc_latelook },
	{ "builtin", sc_builtin }, { "pace", sc_pace }, { "full", sc_full },
};

int main(int argc, char **argv)
{
	unsigned int i;

	if (argc < 2) {
		for (i = 0; i < ARRAY_SIZE(scenarios); i++)
			printf("%s\n", scenarios[i].name);
		return 2;
	}
	log_on = argc > 2;

	for (i = 0; i < ARRAY_SIZE(scenarios); i++) {
		if (strcmp(argv[1], scenarios[i].name))
			continue;
		if (!strcmp(argv[1], "smallnode"))
			node_size = 0x200;
		scenarios[i].fn();
		check(!hl_lock.held && !pol[0].rwsem.held && !pol[1].rwsem.held);
		check(pol_refs == 0 && n_queued == 0);
		printf("%-11s %d checks, %d failed\n", argv[1], checks, failed);
		return failed ? 1 : 0;
	}

	printf("no scenario \"%s\"\n", argv[1]);
	return 2;
}
