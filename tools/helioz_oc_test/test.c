// SPDX-License-Identifier: GPL-2.0
/*
 * Runs kernel-5.10/drivers/cpufreq/helioz_cpu_oc.c in user space, against a
 * simulated firmware table, cpufreq core and governor. See run.sh.
 *
 * This tests the logic of the file: which bits of the firmware's table it
 * changes and when, what it tells cpufreq, and that it leaves everything
 * alone when it should. What a real firmware does with a changed table is
 * not modelled.
 *
 *   test runtime | boot | early | limit | bootlimit | nolimits | ceiling |
 *        nodomain | wrongdriver | badvolt [verbose]
 */
#include "mock.h"

/* The real one, see run.sh: how cpufreq takes its maximum frequency. */
#include <linux/helioz_limits.h>

/* ---- the simulated machine ------------------------------------------- */

int log_on;
struct cpumask possible_mask = { 0xff };
struct cpumask online_mask = { 0xff };

#define NDOM 2
static u32 csram[NDOM][0x120 / 4];		/* one register block per domain */
static u32 apmixed[0x1000 / 4];
static u32 mcucfg[0x10000 / 4];
static u32 therm[0x400 / 4];
#define CSRAM_PHYS(k) ((k) ? 0x11bd30UL : 0x11bc10UL)
#define APMIXED_PHYS 0x1000c000UL
#define MCUCFG_PHYS 0x0c520100UL
#define THERM_PHYS 0x114000UL
#define IDX(k) csram[k][0x88 / 4]

/* Time passes with sleeps and with the passes of the timing loop. */
static u64 now_ns = 1000000000ULL;

/*
 * The firmware: it runs a domain at the frequency of the row that is asked
 * for, as the table has it at that moment, unless it limits the domain:
 *   fw_limit      no frequency above this one,
 *   fw_row_limit  no row above this one,
 *   fw_top_every  a top row that is not its own for one timed run in so
 *                 many, counted from when the row was written; the next row
 *                 for the others.
 */
static const unsigned int fw_stock_mhz[NDOM] = { 2000, 2200 };
static unsigned int fw_limit[NDOM] = { UINT_MAX, UINT_MAX };
static unsigned int fw_row_limit[NDOM], fw_top_every[NDOM], fw_runs[NDOM];
static unsigned int fw_khz(int k)
{
	unsigned int row = max(min(IDX(k), 31u), fw_row_limit[k]);

	if (!row && fw_top_every[k] && (csram[k][0] & 0xfff) != fw_stock_mhz[k] &&
	    (fw_runs[k] - 1) % fw_top_every[k])
		row = 1;
	return min((csram[k][row] & 0xfff) * 1000, fw_limit[k]);
}

static u64 passes;
static int cur_dom;
static const unsigned int loop_ppm[NDOM] = { 2000000, 1000000 };	/* cycles per pass */
static unsigned long busy_cpus;
static int this_cpu;			/* where the code under test runs */
static int probes, sleeps;

/*
 * The governor moves a domain to another row while it is looked at: in the
 * timed run that comes after flip_run - 1 others, at pass flip_pass of it,
 * or with flip_pass 0 before that run starts.
 */
static int flip_run[NDOM];
static u64 flip_pass[NDOM], flip_armed;
static int flips;

void mock_pass(void)
{
	if (++passes == flip_armed) {
		IDX(cur_dom) = 3;
		flips++;
	}
}
u64 ktime_get_mono_fast_ns(void)
{
	now_ns += passes * loop_ppm[cur_dom] / fw_khz(cur_dom);
	passes = 0;
	return now_ns;
}
unsigned long mock_jiffies(void) { return now_ns / (1000000000 / HZ); }
/* The CPU the code under test runs on is not idle: it runs that code. */
int idle_cpu(int cpu) { return cpu != this_cpu && !(busy_cpus >> cpu & 1); }
int raw_smp_processor_id(void) { return this_cpu; }
bool single_task_running(void) { return !(busy_cpus >> this_cpu & 1); }
int smp_call_function_single(int cpu, void (*fn)(void *), void *info, int wait)
{
	if (!cpumask_test_cpu(cpu, &online_mask))
		return -ENXIO;
	cur_dom = cpu < 6 ? 0 : 1;
	if (flip_run[cur_dom] && !--flip_run[cur_dom]) {
		flip_armed = flip_pass[cur_dom];
		if (!flip_armed) {
			IDX(cur_dom) = 3;
			flips++;
		}
	}
	probes++;
	fw_runs[cur_dom]++;
	fn(info);
	flip_armed = 0;
	return 0;
}

static int violations;		/* row 0 written while the domain is on row 0 */
static int allow_violation;
static int row0_writes[NDOM];
static unsigned int row0_limit[NDOM];	/* policy->max when row 0 was last written */
static unsigned int cur_limit(int k);

u32 readl(const void *addr) { return *(const u32 *)addr; }
void writel(u32 val, void *addr)
{
	int k;

	for (k = 0; k < NDOM; k++) {
		if (addr == &csram[k][0]) {
			row0_writes[k]++;
			row0_limit[k] = cur_limit(k);
			fw_runs[k] = 0;
			if (IDX(k) == 0 && !allow_violation) {
				violations++;
				printf("  !! row 0 of domain %d written while in use\n", k);
			}
		}
		/* nothing but row 0 and the row request may ever be written */
		if ((u32 *)addr > &csram[k][0] && (u32 *)addr < &csram[k][0x120 / 4])
			assert(addr == &IDX(k));
	}
	*(u32 *)addr = val;
}

void *ioremap(unsigned long phys, unsigned long size)
{
	int k;

	for (k = 0; k < NDOM; k++)
		if (phys == CSRAM_PHYS(k) && size == 0x120)
			return csram[k];
	if (phys >= APMIXED_PHYS && phys + size <= APMIXED_PHYS + sizeof(apmixed))
		return (char *)apmixed + (phys - APMIXED_PHYS);
	if (phys >= MCUCFG_PHYS && phys + size <= MCUCFG_PHYS + sizeof(mcucfg))
		return (char *)mcucfg + (phys - MCUCFG_PHYS);
	if (phys == THERM_PHYS && size == sizeof(therm))
		return therm;
	assert(!"unexpected ioremap");
	return NULL;
}

int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return n >= (int)size ? (int)size - 1 : n;
}

int kstrtouint(const char *s, unsigned int base, unsigned int *res)
{
	char *end;
	unsigned long v = strtoul(s, &end, base);

	if (end == s || (*end && *end != '\n'))
		return -EINVAL;
	if (v > UINT_MAX)
		return -ERANGE;
	*res = v;
	return 0;
}

/* device tree */
static int dt_no_domain;
static struct device_node cpu_node[8], perf_node, hvfs_node, apmixed_node, mcucfg_node, reg_node[2];
static struct device_node therm_node;

struct device_node *of_cpu_device_node_get(int cpu) { return &cpu_node[cpu]; }
int of_parse_phandle_with_args(struct device_node *np, const char *list, const char *cells,
			       int index, struct of_phandle_args *args)
{
	if (dt_no_domain)
		return -ENOENT;
	assert(!strcmp(list, "performance-domains") && !index);
	args->np = &perf_node;
	args->args_count = 1;
	args->args[0] = (np - cpu_node) < 6 ? 0 : 1;
	return 0;
}
void of_node_put(struct device_node *np) { }
bool of_device_is_compatible(struct device_node *np, const char *compat)
{
	return np == &perf_node && !strcmp(compat, "mediatek,cpufreq-hw");
}
int of_address_to_resource(struct device_node *np, int index, struct resource *res)
{
	if (np == &perf_node) {
		res->start = CSRAM_PHYS(index);
		res->end = res->start + 0x120 - 1;
	} else if (np == &apmixed_node) {
		res->start = APMIXED_PHYS;
		res->end = res->start + 0x1000 - 1;
	} else if (np == &mcucfg_node) {
		res->start = MCUCFG_PHYS;
		res->end = res->start + 0x10000 - 1;
	} else if (np == &therm_node) {
		res->start = THERM_PHYS;
		res->end = res->start + sizeof(therm) - 1;
	} else {
		return -EINVAL;
	}
	return 0;
}
struct device_node *of_find_compatible_node(struct device_node *from, const char *type,
					    const char *compat)
{
	if (!strcmp(compat, "mediatek,therm_intf"))
		return &therm_node;
	return !strcmp(compat, "mediatek,cpufreq-hybrid") ? &hvfs_node : NULL;
}
struct device_node *of_parse_phandle(struct device_node *np, const char *name, int index)
{
	if (!strcmp(name, "apmixedsys"))
		return &apmixed_node;
	if (!strcmp(name, "clk-div-base"))
		return &mcucfg_node;
	if (!strcmp(name, "proc1-supply"))
		return &reg_node[0];
	if (!strcmp(name, "proc2-supply"))
		return &reg_node[1];
	return NULL;
}
int of_property_read_u32(struct device_node *np, const char *name, u32 *out)
{
	if (!strcmp(name, "mcucfg-ver")) {
		*out = 0;
		return 0;
	}
	return -EINVAL;
}
int of_property_read_u32_index(struct device_node *np, const char *name, u32 index, u32 *out)
{
	static const u32 pll[] = { 0x20c, 0x21c, 0x25c }, div[] = { 0xa2a0, 0xa2a4, 0xa2e0 };

	if (!strcmp(name, "pll-con"))
		*out = pll[index];
	else if (!strcmp(name, "clk-div"))
		*out = div[index];
	else
		return -EINVAL;
	return 0;
}
int of_property_read_string(struct device_node *np, const char *name, const char **out)
{
	if (strcmp(name, "regulator-name"))
		return -EINVAL;
	*out = np == &reg_node[0] ? "vproc11" : "vproc12";
	return 0;
}

static int rail_uv[2] = { 987500, 1037500 };
static struct regulator rails[2] = { { "vproc11" }, { "vproc12" } };
static int rail_refs;
struct regulator *regulator_get_optional(void *dev, const char *id)
{
	int i;

	for (i = 0; i < 2; i++)
		if (!strcmp(id, rails[i].name)) {
			rail_refs++;
			return &rails[i];
		}
	return ERR_PTR(-ENODEV);
}
int regulator_get_voltage(struct regulator *r) { return rail_uv[r - rails]; }
void regulator_put(struct regulator *r) { rail_refs--; }

/* frequency limits */
static qos_hook_t qos_hook;
static qos_add_hook_t qos_add_hook;
static qos_remove_hook_t qos_remove_hook;
int register_trace_android_vh_freq_qos_update_request(qos_hook_t fn, void *data) { qos_hook = fn; return 0; }
int register_trace_android_vh_freq_qos_add_request(qos_add_hook_t fn, void *data) { qos_add_hook = fn; return 0; }
int register_trace_android_vh_freq_qos_remove_request(qos_remove_hook_t fn, void *data) { qos_remove_hook = fn; return 0; }

static struct task_struct task_leader = { .comm = "some-daemon", .tgid = 812 };
static struct task_struct task_thread = { .comm = "Binder:812_3", .group_leader = &task_leader, .tgid = 812 };
struct task_struct *current = &task_thread;

int vscnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
	int n = vsnprintf(buf, size, fmt, args);

	return n < 0 ? 0 : n >= (int)size ? (int)size - 1 : n;
}
int freq_qos_add_request(struct freq_constraints *qos, struct freq_qos_request *req,
			 enum freq_qos_req_type type, s32 value)
{
	unsigned int i;

	assert(!req->qos);
	for (i = 0; i < ARRAY_SIZE(qos->req) && qos->req[i]; i++)
		;
	assert(i < ARRAY_SIZE(qos->req));
	qos->req[i] = req;
	req->qos = qos;
	req->type = type;
	req->pnode.prio = value;
	if (qos_add_hook)
		qos_add_hook(NULL, qos, req, type, value, 1);
	return 1;
}
int freq_qos_update_request(struct freq_qos_request *req, s32 value)
{
	assert(req->qos);
	if (qos_hook)
		qos_hook(NULL, req, value);
	if (req->pnode.prio == value)
		return 0;
	req->pnode.prio = value;
	return 1;
}
int freq_qos_remove_request(struct freq_qos_request *req)
{
	unsigned int i;

	assert(req->qos);
	if (qos_remove_hook)
		qos_remove_hook(NULL, req);
	for (i = 0; i < ARRAY_SIZE(req->qos->req); i++)
		if (req->qos->req[i] == req)
			req->qos->req[i] = NULL;
	req->qos = NULL;
	return 1;
}
s32 freq_qos_read_value(struct freq_constraints *qos, enum freq_qos_req_type type)
{
	s32 v = type == FREQ_QOS_MAX ? INT_MAX : 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(qos->req); i++) {
		if (!qos->req[i] || qos->req[i]->type != type)
			continue;
		v = type == FREQ_QOS_MAX ? min(v, qos->req[i]->pnode.prio) : max(v, qos->req[i]->pnode.prio);
	}
	return v;
}
static unsigned int qos_max(struct cpufreq_policy *p)
{
	unsigned int i, v = INT_MAX;

	for (i = 0; i < ARRAY_SIZE(p->constraints.req); i++)
		if (p->constraints.req[i] && p->constraints.req[i]->type == FREQ_QOS_MAX)
			v = min(v, (unsigned int)p->constraints.req[i]->pnode.prio);
	return v;
}
static unsigned int qos_min(struct cpufreq_policy *p)
{
	unsigned int i, v = 0;

	for (i = 0; i < ARRAY_SIZE(p->constraints.req); i++)
		if (p->constraints.req[i] && p->constraints.req[i]->type == FREQ_QOS_MIN)
			v = max(v, (unsigned int)p->constraints.req[i]->pnode.prio);
	return v;
}
static int qos_count(struct cpufreq_policy *p)
{
	unsigned int i, n = 0;

	for (i = 0; i < ARRAY_SIZE(p->constraints.req); i++)
		n += p->constraints.req[i] != NULL;
	return n;
}

/* the stock driver, the cpufreq core and a governor */
static const char *driver_name = "mtk-cpufreq-hw";
static struct cpufreq_frequency_table tbl[NDOM][33];
static unsigned int em_freq[NDOM][33];		/* the Energy Model keeps the stock values */
static int em_done[NDOM];
static struct cpufreq_policy pol[NDOM];
static struct cpumask pol_cpus[NDOM], pol_related[NDOM];
static struct freq_qos_request core_max_req[NDOM];
static int pol_live[NDOM], pol_refs[NDOM];
static int wish[NDOM];				/* the row the governor would like */
static int gov_dead;
static unsigned int cur_limit(int k) { return pol[k].max; }
static struct notifier_block *policy_nb, *pm_nb;
static switch_hook_t fast_hook, target_hook;

const char *cpufreq_get_current_driver(void) { return driver_name; }
int cpufreq_register_notifier(struct notifier_block *nb, unsigned int list) { policy_nb = nb; return 0; }
int register_pm_notifier(struct notifier_block *nb) { pm_nb = nb; return 0; }
int register_trace_android_vh_cpufreq_fast_switch(switch_hook_t fn, void *data) { fast_hook = fn; return 0; }
int register_trace_android_vh_cpufreq_target(switch_hook_t fn, void *data) { target_hook = fn; return 0; }

static int dom_of_cpu(int cpu) { return cpu < 6 ? 0 : 1; }
static int dom_of(struct cpufreq_policy *p) { return p - pol; }

/* Called once, by the next look-up of a policy: before any lock is taken. */
static void (*get_hook)(void);

struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu)
{
	int k = dom_of_cpu(cpu);
	void (*hook)(void) = get_hook;

	get_hook = NULL;
	if (hook)
		hook();
	if (!pol_live[k] || !cpumask_test_cpu(cpu, pol[k].cpus))
		return NULL;
	pol_refs[k]++;
	return &pol[k];
}
void cpufreq_cpu_put(struct cpufreq_policy *p) { pol_refs[dom_of(p)]--; }

static int nrows(int k)
{
	int i;

	for (i = 0; tbl[k][i].frequency != CPUFREQ_TABLE_END; i++)
		;
	return i;
}

/* drivers/cpufreq/helioz_limits.c: freq_limits is N */
bool helioz_no_freq_limits;

void refresh_frequency_limits(struct cpufreq_policy *p)
{
	int k = dom_of(p);

	assert(p->rwsem.held);
	/* as cpufreq_set_policy() takes its maximum */
	p->max = min((unsigned int)helioz_limits_max(p, qos_max(p)), p->cpuinfo.max_freq);
	p->max = max(p->max, tbl[k][nrows(k) - 1].frequency);
	p->min = min(max(qos_min(p), p->cpuinfo.min_freq), p->max);
}

/* One run of the governor: MediaTek's picks a row and hands over the EM frequency. */
static void gov_run(int k)
{
	struct cpufreq_policy *p = &pol[k];
	unsigned int target;
	int row, allowed = 0, needed = nrows(k) - 1;

	if (gov_dead || !pol_live[k])
		return;
	while (allowed < nrows(k) - 1 && tbl[k][allowed].frequency > p->max)
		allowed++;
	while (needed > allowed && tbl[k][needed].frequency < p->min)
		needed--;
	row = min(max(wish[k], allowed), needed);
	target = min(max(em_freq[k][row], p->min), p->max);
	fast_hook(NULL, p, target, target);
	IDX(k) = row;				/* the driver */
	p->cur = tbl[k][row].frequency;
}

static struct work_struct *works[8];
bool schedule_work(struct work_struct *w)
{
	unsigned int i;

	if (w->pending)
		return false;
	w->pending = 1;
	for (i = 0; i < ARRAY_SIZE(works) && works[i]; i++)
		;
	assert(i < ARRAY_SIZE(works));
	works[i] = w;
	return true;
}
bool cancel_work_sync(struct work_struct *w)
{
	unsigned int i;
	bool was = w->pending;

	w->pending = 0;
	for (i = 0; i < ARRAY_SIZE(works); i++)
		if (works[i] == w)
			works[i] = NULL;
	return was;
}
long work_on_cpu(int cpu, long (*fn)(void *), void *arg)
{
	long ret = fn(arg);

	gov_run(dom_of_cpu(cpu));		/* a wake-up runs the governor */
	return ret;
}
static int rcu_syncs;
void synchronize_rcu(void) { rcu_syncs++; now_ns += 10000000; }
void usleep_range(unsigned long lo, unsigned long hi) { sleeps++; now_ns += lo * 1000; }

struct workqueue_struct *system_freezable_power_efficient_wq;
static struct delayed_work *delayed;
bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
	assert(!delayed || delayed == dw);
	if (dw->work.pending)
		return false;
	dw->work.pending = 1;
	dw->due = jiffies + delay;
	delayed = dw;
	return true;
}

/* ---- the code under test ---------------------------------------------- */

#include "helioz_cpu_oc.c"

/* ---- helpers ---------------------------------------------------------- */

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { fails++; printf("  FAIL %s:%d: %s\n", __func__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { long _a = (long)(a), _b = (long)(b); checks++; \
	if (_a != _b) { fails++; printf("  FAIL %s:%d: %s = %ld, expected %s = %ld\n", __func__, __LINE__, #a, _a, #b, _b); } } while (0)

static void run_works(void)
{
	unsigned int i;

	assert(!oc_lock.held);
	for (i = 0; i < ARRAY_SIZE(works); i++) {
		struct work_struct *w = works[i];

		if (!w)
			continue;
		works[i] = NULL;
		w->pending = 0;
		w->fn(w);
	}
}

/* What the cpufreq core does some time after a limit changed. */
static void core_sync(int k)
{
	if (!pol_live[k])
		return;
	down_write(&pol[k].rwsem);
	refresh_frequency_limits(&pol[k]);
	up_write(&pol[k].rwsem);
}

static void settle(void)
{
	int k;

	run_works();
	for (k = 0; k < NDOM; k++)
		core_sync(k);
	for (k = 0; k < NDOM; k++) {
		CHECK(!pol[k].rwsem.held);
		CHECK_EQ(pol_refs[k], 0);
	}
	CHECK(!oc_lock.held);
	CHECK_EQ(rail_refs, 0);
}

/* Let @ms pass: the watch runs when it is due, the rest follows. */
static void pass_ms(unsigned int ms)
{
	u64 end = now_ns + (u64)ms * 1000000;

	while (now_ns < end) {
		now_ns += 4000000;
		if (delayed && delayed->work.pending && time_after_eq(jiffies, delayed->due)) {
			assert(!oc_lock.held);
			delayed->work.pending = 0;
			delayed->work.fn(&delayed->work);
		}
		settle();
		gov_run(0);			/* there is load: the governor keeps running */
		gov_run(1);
	}
}

#define ROW(mhz, uv) (0x60000000u | ((u32)((uv) / 10) << 12) | (mhz))

static void firmware_boot(void)
{
	static const struct { u32 mhz, uv; } t0[] = {
		{ 2000, 1000000 }, { 1900, 962500 }, { 1800, 925000 }, { 1650, 868750 },
		{ 1500, 818750 }, { 1250, 743750 }, { 1000, 687500 }, { 800, 650000 },
		{ 500, 650000 },
	}, t1[] = {
		{ 2200, 1050000 }, { 2100, 1012500 }, { 2000, 975000 }, { 1800, 906250 },
		{ 1500, 812500 }, { 1200, 737500 }, { 900, 681250 }, { 725, 650000 },
	};
	unsigned int i;

	memset(csram, 0, sizeof(csram));
	for (i = 0; i < 32; i++) {
		csram[0][i] = ROW(t0[min(i, (unsigned int)ARRAY_SIZE(t0) - 1)].mhz,
				  t0[min(i, (unsigned int)ARRAY_SIZE(t0) - 1)].uv);
		csram[1][i] = ROW(t1[min(i, (unsigned int)ARRAY_SIZE(t1) - 1)].mhz,
				  t1[min(i, (unsigned int)ARRAY_SIZE(t1) - 1)].uv);
	}
	csram[0][0x8c / 4] = csram[1][0x8c / 4] = 3;
	csram[0][0x114 / 4] = csram[1][0x114 / 4] = 500;
}

/* The stock driver is probed and the core creates the policy. */
static void driver_probe(int k)
{
	struct cpufreq_policy *p = &pol[k];
	u32 prev = 0;
	int i;

	for (i = 0; i < 32; i++) {
		u32 f = (csram[k][i] & 0xfff) * 1000;

		if (f == prev)
			break;
		tbl[k][i].frequency = f;
		prev = f;
	}
	tbl[k][i].frequency = CPUFREQ_TABLE_END;
	if (!em_done[k]) {
		for (i = 0; i < 33; i++)
			em_freq[k][i] = tbl[k][i].frequency;
		em_done[k] = 1;
	}

	memset(p, 0, sizeof(*p));
	memset(&core_max_req[k], 0, sizeof(core_max_req[k]));
	pol_cpus[k].bits = pol_related[k].bits = k ? 0xc0 : 0x3f;
	p->cpus = &pol_cpus[k];
	p->related_cpus = &pol_related[k];
	p->cpu = k ? 6 : 0;
	p->freq_table = tbl[k];
	p->freq_table_sorted = CPUFREQ_TABLE_SORTED_DESCENDING;
	p->cpuinfo.max_freq = p->max = tbl[k][0].frequency;
	p->cpuinfo.min_freq = p->min = tbl[k][nrows(k) - 1].frequency;

	down_write(&p->rwsem);
	pol_live[k] = 1;
	p->max_freq_req = &core_max_req[k];
	freq_qos_add_request(&p->constraints, p->max_freq_req, FREQ_QOS_MAX, p->max);
	policy_nb->notifier_call(policy_nb, CPUFREQ_CREATE_POLICY, p);
	p->cur = tbl[k][min(IDX(k), 31u)].frequency;
	refresh_frequency_limits(p);		/* cpufreq_init_policy() */
	up_write(&p->rwsem);
}

static void driver_remove(int k)
{
	struct cpufreq_policy *p = &pol[k];

	pol_live[k] = 0;
	policy_nb->notifier_call(policy_nb, CPUFREQ_REMOVE_POLICY, p);
	CHECK_EQ(qos_count(p), 1);		/* only the core's own request is left */
	freq_qos_remove_request(p->max_freq_req);
}

/* scaling_max_freq written from user space */
static void sysfs_max(int k, unsigned int khz)
{
	down_write(&pol[k].rwsem);
	freq_qos_update_request(pol[k].max_freq_req, khz);
	up_write(&pol[k].rwsem);
	settle();
}

static int set(const struct kernel_param *kp, const char *val)
{
	int ret = kp->ops->set(val, kp);

	settle();
	return ret;
}

static void go(int k, int row)
{
	wish[k] = row;
	gov_run(k);
}

static char status_buf[PAGE_SIZE];
static const char *status(void)
{
	int n = param_status.ops->get(status_buf, &param_status);

	CHECK(n > 0 && n < PAGE_SIZE - 1);
	status_buf[n] = 0;
	return status_buf;
}

static char log_buf[PAGE_SIZE + 1];
static const char *logtext(void)
{
	int n = param_log.ops->get(log_buf, &param_log);

	CHECK(n > 0 && n < PAGE_SIZE - 1);
	log_buf[n] = 0;
	return log_buf;
}

#define MHZ(k) (csram[k][0] & 0xfff)
#define UV(k) (((csram[k][0] >> 12) & 0x1ffff) * 10)
#define TOPBITS(k) (csram[k][0] >> 29)

/* ---- scenarios -------------------------------------------------------- */

static void test_runtime(void)
{
	u32 snap[NDOM][0x120 / 4];
	struct oc_dom *lit = &oc_doms[0], *big = &oc_doms[1];
	int w;

	firmware_boot();
	CHECK_EQ(oc_init(), 0);
	CHECK_EQ(oc_state, 1);
	CHECK_EQ(lit->cpus.bits, 0x3f);
	CHECK_EQ(big->cpus.bits, 0xc0);
	CHECK_EQ(lit->index, 0);
	CHECK_EQ(big->index, 1);
	CHECK(strstr(status(), "waiting for the cpufreq driver") != NULL);

	/* the driver is loaded: nothing may be written */
	IDX(0) = IDX(1) = 0;
	memcpy(snap, csram, sizeof(csram));
	driver_probe(0);
	driver_probe(1);
	settle();
	CHECK(!memcmp(snap, csram, sizeof(csram)));
	CHECK(lit->known && lit->attached && big->known && big->attached);
	CHECK_EQ(lit->stock_khz, 2000000);
	CHECK_EQ(big->stock_khz, 2200000);
	CHECK_EQ(big->stock_uv, 1050000);
	CHECK_EQ(big->row1_khz, 2100000);
	CHECK_EQ(big->rows, 8);
	CHECK_EQ(lit->rows, 9);
	CHECK(big->volt_ok && lit->volt_ok);

	/* an idle hook and an idle suspend cycle write nothing either */
	go(1, 0); go(1, 3); go(1, 0);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	CHECK(!memcmp(snap, csram, 0x80) && !memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(row0_writes[0] + row0_writes[1], 0);

	/* requests that must be refused */
	CHECK_EQ(set(&param_big_khz, "3300000"), -ERANGE);
	CHECK_EQ(set(&param_big_khz, "2100000"), -ERANGE);
	CHECK_EQ(set(&param_little_khz, "2900000"), -ERANGE);
	CHECK_EQ(set(&param_big_khz, "fast"), -EINVAL);
	CHECK_EQ(set(&param_big_uv, "1160000"), -ERANGE);	/* more than 100 mV over stock */
	CHECK_EQ(set(&param_big_uv, "1000000"), -ERANGE);	/* below stock */
	CHECK_EQ(row0_writes[0] + row0_writes[1], 0);
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(qos_count(&pol[1]), 1);

	/* raise the big cluster while it sits on its top row */
	go(1, 0);
	CHECK_EQ(IDX(1), 0);
	CHECK_EQ(set(&param_big_khz, "2300999"), 0);
	CHECK_EQ(MHZ(1), 2300);
	CHECK_EQ(UV(1), 1050000);
	CHECK_EQ(TOPBITS(1), 3);
	CHECK_EQ(tbl[1][0].frequency, 2300000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2300000);
	CHECK_EQ(pol[1].max, 2300000);
	CHECK_EQ(core_max_req[1].pnode.prio, 2300000);
	CHECK_EQ(qos_count(&pol[1]), 1);			/* the hold is gone */
	CHECK_EQ(big->want_khz, 2300000);
	CHECK(!memcmp(&snap[1][1], &csram[1][1], 0x7c));	/* the other rows */
	CHECK(!memcmp(snap[0], csram[0], 0x80));		/* the other domain */
	CHECK_EQ(violations, 0);
	CHECK(rcu_syncs > 0);

	/* the governor goes up: the Energy Model still says 2.2 GHz for row 0 */
	go(1, 0);
	CHECK_EQ(IDX(1), 0);
	CHECK_EQ(pol[1].cur, 2300000);
	CHECK_EQ(big->freq_rewrites, 0);

	/* the firmware writes its table again while the cluster is elsewhere */
	go(1, 4);
	allow_violation = 1; csram[1][0] = snap[1][0]; allow_violation = 0;
	CHECK(strstr(status(), "note: row 0 holds the firmware's values") != NULL);
	w = row0_writes[1];
	go(1, 2);
	CHECK_EQ(MHZ(1), 2200);					/* not touched for other rows */
	go(1, 0);
	CHECK_EQ(MHZ(1), 2300);
	CHECK_EQ(row0_writes[1], w + 1);
	CHECK_EQ(big->freq_rewrites, 1);

	/* ... and while the cluster is on the row: left alone until it comes back */
	csram[1][0] = snap[1][0];
	gov_run(1);
	CHECK_EQ(MHZ(1), 2200);
	go(1, 1);
	go(1, 0);
	CHECK_EQ(MHZ(1), 2300);
	CHECK_EQ(big->freq_rewrites, 2);
	CHECK_EQ(violations, 0);

	/* a program resets scaling_max_freq to the stock maximum */
	sysfs_max(1, 2200000);
	CHECK_EQ(core_max_req[1].pnode.prio, 2300000);
	CHECK_EQ(pol[1].max, 2300000);
	CHECK(strstr(status(), "at most was asked for") == NULL);	/* that was no limit */
	sysfs_max(1, 1800000);					/* a real limit stays */
	CHECK_EQ(core_max_req[1].pnode.prio, 1800000);
	CHECK_EQ(pol[1].max, 1800000);
	go(1, 0);
	CHECK_EQ(IDX(1), 3);
	CHECK(strstr(status(), "note: a limit of 1800000 kHz keeps the top row out of use") != NULL);
	/* and status names who asked for it */
	CHECK(strstr(status(), "  1800000 kHz at most was asked for 0 s ago through scaling_max_freq, by some-daemon (pid 812)\n") != NULL);
	CHECK(strstr(status(), "scaling_max_freq says 1800000 kHz, all requests together 1800000 kHz") != NULL);
	CHECK(strstr(status(), "by a driver") == NULL);
	sysfs_max(1, 2300000);
	CHECK(strstr(status(), "at most was asked for") == NULL);
	CHECK(strstr(status(), "scaling_max_freq says 2300000 kHz, all requests together 2300000 kHz") != NULL);

	/* a limit from the Energy Model (PBM) at the stock top: the row stays out */
	{
		struct freq_qos_request pbm = { 0 };

		freq_qos_add_request(&pol[1].constraints, &pbm, FREQ_QOS_MAX, 2200000);
		settle();
		CHECK_EQ(pol[1].max, 2200000);
		go(1, 0);
		CHECK_EQ(IDX(1), 1);
		CHECK(strstr(status(), "  2200000 kHz at most was asked for 0 s ago by a driver, by some-daemon (pid 812) in ") != NULL);
		CHECK(strstr(status(), "scaling_max_freq says 2300000 kHz, all requests together 2200000 kHz") != NULL);
		CHECK(strstr(status(), "through scaling_max_freq") == NULL);
		/* scaling_max_freq written meanwhile is still carried along */
		sysfs_max(1, 2200000);
		CHECK_EQ(core_max_req[1].pnode.prio, 2300000);
		/* the driver lowers its limit, lifts it, lowers it and goes */
		freq_qos_update_request(&pbm, 1500000);
		CHECK(strstr(status(), "  1500000 kHz at most was asked for 0 s ago by a driver") != NULL);
		freq_qos_update_request(&pbm, INT_MAX);
		CHECK(strstr(status(), "at most was asked for") == NULL);
		freq_qos_update_request(&pbm, 2100000);
		CHECK(strstr(status(), "  2100000 kHz at most was asked for 0 s ago by a driver") != NULL);
		freq_qos_remove_request(&pbm);
		settle();
		CHECK_EQ(pol[1].max, 2300000);
		CHECK(strstr(status(), "at most was asked for") == NULL);
		/* a minimum is nobody's limit */
		freq_qos_add_request(&pol[1].constraints, &pbm, FREQ_QOS_MIN, 1000000);
		CHECK(strstr(status(), "at most was asked for") == NULL);
		freq_qos_remove_request(&pbm);
		settle();
	}

	/* the newest messages are kept for reading */
	CHECK(strstr(logtext(), " s ago: big: top row 2200000 kHz -> 2300000 kHz, voltage left to the firmware\n") != NULL);
	CHECK(strstr(logtext(), "helioz_cpu_oc") == NULL);

	/* a second step, up and down */
	go(1, 0);
	CHECK_EQ(set(&param_big_khz, "2500000"), 0);
	CHECK_EQ(MHZ(1), 2500);
	CHECK_EQ(core_max_req[1].pnode.prio, 2500000);
	go(1, 0);
	CHECK_EQ(pol[1].cur, 2500000);
	CHECK_EQ(set(&param_big_khz, "2400000"), 0);
	CHECK_EQ(MHZ(1), 2400);
	CHECK_EQ(pol[1].max, 2400000);
	CHECK_EQ(violations, 0);

	/* the governor does not react: refused, nothing changed, no hold left */
	go(1, 0);
	gov_dead = 1;
	w = row0_writes[1];
	CHECK_EQ(set(&param_big_khz, "2600000"), -EBUSY);
	gov_dead = 0;
	CHECK_EQ(row0_writes[1], w);
	CHECK_EQ(MHZ(1), 2400);
	CHECK_EQ(tbl[1][0].frequency, 2400000);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].max, 2400000);
	CHECK_EQ(big->want_khz, 2400000);
	CHECK_EQ(big->error, -EBUSY);

	/* suspend: the firmware sleeps with its own row, the cluster below it */
	go(1, 0);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK_EQ(csram[1][0], snap[1][0]);
	CHECK(IDX(1) != 0);
	CHECK_EQ(big->park, OC_PARKED);
	CHECK_EQ(qos_count(&pol[1]), 2);
	go(1, 0);						/* stays below while parked */
	CHECK_EQ(IDX(1), 1);
	CHECK_EQ(csram[1][0], snap[1][0]);
	/* the limit of this code is called by its name, and is nobody else's */
	CHECK(strstr(status(), "note: this code holds the domain at 2100000 kHz itself, for a suspend") != NULL);
	CHECK(strstr(status(), "at most was asked for") == NULL);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK(strstr(status(), "holds the domain") == NULL);
	CHECK_EQ(pol[1].max, 2400000);
	CHECK_EQ(big->park, OC_RESUMED);
	CHECK_EQ(csram[1][0], snap[1][0]);			/* not before it is used */
	w = big->freq_rewrites;
	go(1, 0);
	CHECK_EQ(MHZ(1), 2400);
	CHECK_EQ(big->park, OC_ACTIVE);
	CHECK_EQ(big->freq_rewrites, w);			/* a resume is no rewrite */
	CHECK_EQ(violations, 0);

	/* voltage: a floor for the top row */
	CHECK_EQ(set(&param_big_uv, "1100000"), 0);
	CHECK_EQ(UV(1), 1100000);
	CHECK_EQ(MHZ(1), 2400);
	CHECK_EQ(TOPBITS(1), 3);
	go(1, 0);
	/* the firmware recalculates downwards: put back before the next use */
	go(1, 3);
	allow_violation = 1; csram[1][0] = ROW(2400, 1043750); allow_violation = 0;
	go(1, 0);
	CHECK_EQ(UV(1), 1100000);
	CHECK_EQ(big->volt_rewrites, 1);
	/* the firmware wants more than the floor: its value stays */
	go(1, 3);
	allow_violation = 1; csram[1][0] = ROW(2400, 1118750); allow_violation = 0;
	go(1, 0);
	CHECK_EQ(UV(1), 1118750);
	CHECK_EQ(big->volt_rewrites, 1);
	CHECK_EQ(set(&param_big_uv, "1075000"), 0);		/* a lower floor keeps it too */
	CHECK_EQ(UV(1), 1118750);
	CHECK_EQ(big->cur_uv, 1075000);
	/* suspend with a voltage that is the firmware's: only the frequency goes back */
	go(1, 0);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK_EQ(MHZ(1), 2200);
	CHECK_EQ(UV(1), 1118750);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	go(1, 0);
	CHECK_EQ(MHZ(1), 2400);
	/* our own voltage in the row: stock voltage for the sleep, ours afterwards */
	CHECK_EQ(set(&param_big_uv, "1150000"), 0);
	CHECK_EQ(UV(1), 1150000);
	go(1, 0);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK_EQ(csram[1][0], snap[1][0]);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	go(1, 0);
	CHECK_EQ(csram[1][0], ROW(2400, 1150000));
	CHECK_EQ(violations, 0);

	/* status with the hardware read back */
	apmixed[0x21c / 4] = 0x1713b1;				/* 2400 MHz, post divider 1 */
	mcucfg[0xa2a4 / 4] = 8 << 17;
	rail_uv[1] = 1150000;
	if (log_on)
		printf("%s", status());
	CHECK(strstr(status(), "top row set to: 2400000 kHz, at least 1150000 uV") != NULL);
	CHECK(strstr(status(), "csram row 0: 2400 MHz, 1150000 uV") != NULL);
	CHECK(strstr(status(), "now: row 0 asked for, cores measured at about 2400000 kHz, pll 2399999 kHz (0x001713b1 0x00100000), vproc12 1150000 uV") != NULL);
	CHECK(strstr(status(), "little (cpu") != NULL && strstr(status(), "stock 2000000 kHz, up to 2800000 kHz accepted") != NULL);
	CHECK(strstr(status(), "voltage: 1050000 uV at boot, up to 1150000 uV accepted") != NULL);
	mcucfg[0xa2a4 / 4] = 10 << 17;				/* the divider halves the clock */
	CHECK(strstr(status(), "pll 1199999 kHz (0x001713b1 0x00140000)") != NULL);

	/* the little cluster, independent of the big one */
	go(0, 5);
	CHECK_EQ(set(&param_little_khz, "2800000"), 0);
	CHECK_EQ(MHZ(0), 2800);
	CHECK_EQ(UV(0), 1000000);
	CHECK_EQ(tbl[0][0].frequency, 2800000);
	CHECK_EQ(pol[0].max, 2800000);
	CHECK_EQ(csram[1][0], ROW(2400, 1150000));
	go(0, 0);
	CHECK_EQ(pol[0].cur, 2800000);

	/* the driver goes away and comes back: table and CSRAM stay in agreement */
	driver_remove(1);
	CHECK(!big->attached && big->user_max == NULL);
	CHECK_EQ(set(&param_big_khz, "2500000"), -ENODEV);
	CHECK_EQ(csram[1][0], ROW(2400, 1150000));
	driver_probe(1);
	settle();
	CHECK(big->attached);
	CHECK_EQ(big->error, 0);
	CHECK_EQ(tbl[1][0].frequency, 2400000);
	CHECK_EQ(pol[1].max, 2400000);
	CHECK_EQ(big->stock_khz, 2200000);
	go(1, 0);
	CHECK_EQ(pol[1].cur, 2400000);

	/* everything back to stock: the firmware's table, bit for bit */
	go(1, 0); go(0, 0);
	CHECK_EQ(set(&param_big_uv, "0"), 0);
	CHECK_EQ(csram[1][0], ROW(2400, 1050000));
	CHECK_EQ(set(&param_big_khz, "0"), 0);
	CHECK_EQ(set(&param_little_khz, "0"), 0);
	CHECK(!memcmp(snap[0], csram[0], 0x80) && !memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(tbl[1][0].frequency, 2200000);
	CHECK_EQ(tbl[0][0].frequency, 2000000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2200000);
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(core_max_req[1].pnode.prio, 2200000);
	CHECK_EQ(core_max_req[0].pnode.prio, 2000000);
	CHECK_EQ(big->set_mhz | big->set_volt | lit->set_mhz | lit->set_volt, 0);
	CHECK_EQ(big->want_khz | big->want_uv | lit->want_khz, 0);
	w = row0_writes[0] + row0_writes[1];
	go(1, 3); go(1, 0); go(0, 2); go(0, 0);
	sysfs_max(1, 2200000);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	CHECK_EQ(row0_writes[0] + row0_writes[1], w);		/* inert again */
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(violations, 0);
	/* the log keeps the newest lines and no more */
	{
		const char *t;
		int i, lines = 0;

		CHECK_EQ(set(&param_big_khz, "0"), 0);
		for (i = 0; i < 40; i++)
			CHECK_EQ(set(&param_big_khz, i & 1 ? "0" : "2300000"), 0);
		t = logtext();
		CHECK(strstr(t, "0 s ago: big: top row 2300000 kHz -> 2200000 kHz, voltage left to the firmware\n") != NULL);
		CHECK(strstr(t, "rows, stock top row") == NULL);	/* long gone */
		for (; *t; t++)
			lines += *t == '\n';
		CHECK_EQ(lines, OC_LOG_LINES);
	}

}

static void test_boot(void)
{
	struct oc_dom *lit = &oc_doms[0], *big = &oc_doms[1];
	char buf[32];

	firmware_boot();
	/* the kernel command line is parsed before the initcalls run */
	CHECK_EQ(param_big_khz.ops->set("2500000", &param_big_khz), 0);
	CHECK_EQ(param_big_uv.ops->set("1100000", &param_big_uv), 0);
	CHECK_EQ(param_little_khz.ops->set("9900000", &param_little_khz), 0);
	CHECK_EQ(oc_init(), 0);
	param_big_khz.ops->get(buf, &param_big_khz);
	CHECK(!strcmp(buf, "2500000\n"));

	IDX(0) = 3;
	IDX(1) = 0;			/* the firmware starts on its top row */
	driver_probe(1);
	settle();
	CHECK_EQ(csram[1][0], ROW(2500, 1100000));
	CHECK_EQ(violations, 0);	/* the second row was asked for first */
	CHECK_EQ(tbl[1][0].frequency, 2500000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2500000);
	CHECK_EQ(pol[1].max, 2500000);
	CHECK_EQ(pol[1].cur, 2100000);	/* what the core reads back afterwards */
	CHECK_EQ(core_max_req[1].pnode.prio, 2500000);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(big->stock_khz, 2200000);
	CHECK_EQ(big->stock_uv, 1050000);
	CHECK_EQ(big->error, 0);
	CHECK_EQ(em_freq[1][0], 2200000);
	go(1, 0);
	CHECK_EQ(IDX(1), 0);
	CHECK_EQ(pol[1].cur, 2500000);

	/* a boot value outside the limits: stock, and said so */
	driver_probe(0);
	settle();
	CHECK_EQ(csram[0][0], ROW(2000, 1000000));
	CHECK_EQ(lit->error, -ERANGE);
	CHECK_EQ(lit->want_khz, 0);
	CHECK_EQ(tbl[0][0].frequency, 2000000);
	CHECK(lit->attached);
	CHECK_EQ(set(&param_little_khz, "2100000"), 0);	/* still usable at run time */
	CHECK_EQ(MHZ(0), 2100);
	CHECK_EQ(violations, 0);
}

/* A value written through sysfs before the cpufreq driver is loaded. */
static void test_early(void)
{
	firmware_boot();
	CHECK_EQ(oc_init(), 0);
	CHECK_EQ(set(&param_little_khz, "2100000"), 0);
	CHECK_EQ(set(&param_big_uv, "1075000"), 0);
	CHECK_EQ(row0_writes[0] + row0_writes[1], 0);
	IDX(0) = 0;
	IDX(1) = 5;
	driver_probe(0);
	driver_probe(1);
	settle();
	CHECK_EQ(csram[0][0], ROW(2100, 1000000));
	CHECK_EQ(csram[1][0], ROW(2200, 1075000));
	CHECK_EQ(IDX(1), 5);			/* a row that is not in use is not left */
	CHECK_EQ(tbl[0][0].frequency, 2100000);
	CHECK_EQ(tbl[1][0].frequency, 2200000);
	CHECK_EQ(pol[0].max, 2100000);
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(violations, 0);
	/* with all CPUs of a cluster offline a request cannot be carried out */
	pol_cpus[1].bits = 0;
	CHECK_EQ(set(&param_big_khz, "2300000"), -ENODEV);
	pol_cpus[1].bits = 0xc0;
	CHECK_EQ(set(&param_big_khz, "2300000"), 0);
	CHECK_EQ(csram[1][0], ROW(2300, 1075000));
	CHECK_EQ(violations, 0);
}

/* Let time pass until @d was looked at @n more times. */
static void looks(struct oc_dom *d, unsigned int n)
{
	unsigned int i, last = d->nseen;

	for (i = 0; i < 5000 && n; i++) {
		pass_ms(4);
		if (d->nseen < last)		/* started over */
			last = 0;
		if (d->nseen > last) {
			n -= d->nseen - last;
			last = d->nseen;
		}
	}
	CHECK_EQ(n, 0);
}

static int hooked, hook_ret;
static void user_asks(void)
{
	hooked++;
	hook_ret = param_big_khz.ops->set("2600000", &param_big_khz);
}

/* The firmware does not run what the table says. */
static void test_limit(void)
{
	struct oc_dom *lit = &oc_doms[0], *big = &oc_doms[1];
	u32 snap[NDOM][0x120 / 4];
	int w, n;

	firmware_boot();
	CHECK_EQ(oc_init(), 0);
	IDX(0) = IDX(1) = 3;
	driver_probe(0);
	driver_probe(1);
	settle();
	memcpy(snap, csram, sizeof(csram));
	go(0, 4);
	go(1, 4);

	/*
	 * While the firmware limits even the stock rows the loop cannot be
	 * timed: 2000 and 1800 MHz are asked for, 1900 and 1800 run. Then a
	 * frequency is taken without a look.
	 */
	fw_limit[1] = 1900000;
	CHECK_EQ(set(&param_big_khz, "2500000"), 0);
	CHECK_EQ(big->spin_ppm, 0);
	CHECK(big->timing_tried);
	CHECK_EQ(MHZ(1), 2500);
	CHECK_EQ(row0_limit[1], 2100000);	/* written under the limit at the second row */
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].min, 725000);
	CHECK_EQ(pol[1].max, 2500000);
	CHECK(strstr(status(), "the clock cannot be measured yet") != NULL);
	/* what cannot be measured is not judged; the timing is tried again later */
	busy_cpus = 0xc0;
	go(1, 0);
	n = probes;
	pass_ms(30000);
	CHECK_EQ(probes, n);
	CHECK(!big->paused);
	fw_limit[1] = UINT_MAX;
	pass_ms(35000);
	CHECK_EQ(big->spin_ppm, 1000000);
	CHECK(probes > n);
	CHECK_EQ(MHZ(1), 2500);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].min, 725000);
	CHECK_EQ(pol[1].max, 2500000);
	CHECK(strstr(status(), "the clock cannot be measured yet") == NULL);
	pass_ms(6000);
	CHECK(big->top_khz > 2495000 && big->top_khz < 2505000);
	CHECK(strstr(status(), "top row under load: about 2500000 kHz") != NULL ||
	      strstr(status(), "top row under load: about 2499") != NULL);
	CHECK(strstr(status(), "now: row 0 asked for, cores measured at about 2500000 kHz") != NULL ||
	      strstr(status(), "now: row 0 asked for, cores measured at about 2499") != NULL);
	CHECK(!big->paused);
	CHECK_EQ(set(&param_big_khz, "0"), 0);
	CHECK_EQ(violations, 0);
	busy_cpus = 0;
	go(1, 4);

	/* a frequency the firmware does not run is not taken, and the cores' is told */
	fw_limit[0] = 2200000;
	fw_limit[1] = 2075000;
	w = row0_writes[1];
	CHECK_EQ(set(&param_big_khz, "3000000"), -EREMOTEIO);
	CHECK_EQ(row0_writes[1], w + 2);		/* in, and out again */
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(tbl[1][0].frequency, 2200000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2200000);
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(pol[1].min, 725000);
	CHECK_EQ(core_max_req[1].pnode.prio, 2200000);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(big->want_khz, 0);
	CHECK_EQ(big->error, -EREMOTEIO);
	CHECK_EQ(big->refused_khz, 3000000);
	CHECK(big->refused_seen > 2070000 && big->refused_seen < 2080000);
	CHECK(!big->paused);
	CHECK(strstr(status(), "last request: -121") != NULL);
	CHECK(strstr(status(), "not taken: 3000000 kHz, the cores ran at about 207") != NULL);
	CHECK_EQ(set(&param_little_khz, "2800000"), -EREMOTEIO);
	CHECK(lit->refused_seen > 2195000 && lit->refused_seen < 2205000);
	CHECK_EQ(lit->spin_ppm, 2000000);
	CHECK(!memcmp(snap[0], csram[0], 0x80));
	CHECK_EQ(violations, 0);
	/* what it does run is taken */
	CHECK_EQ(set(&param_little_khz, "2200000"), 0);
	CHECK_EQ(MHZ(0), 2200);
	CHECK_EQ(row0_limit[0], 1900000);
	CHECK_EQ(lit->want_khz, 2200000);
	CHECK_EQ(qos_count(&pol[0]), 1);
	CHECK_EQ(pol[0].min, 500000);
	CHECK_EQ(set(&param_little_khz, "0"), 0);
	pass_ms(2000);
	CHECK(!delayed->work.pending);		/* nothing set: nobody watches */

	/* status has the words of the firmware's heat control next to it */
	therm[0x100 / 4] = 85000;
	therm[0x110 / 4] = 0x27bc86aa;
	therm[0x200 / 4 + 1] = 2075000;
	therm[0x210 / 4 + 1] = 2074000;
	therm[0x220 / 4 + 1] = 84123;
	therm[0x260 / 4 + 1] = 2;
	CHECK(strstr(status(), "firmware heat control: limit 2075000, running 2074000, row limit 2, hottest core 84123; target 85000, power budget -1") != NULL);

	/*
	 * Heat. Both rows are delivered when they are asked for. Under load the
	 * firmware takes the big cores to the second row, 2100 MHz where the
	 * stock top row is 2200: both overclocked rows go out.
	 */
	fw_limit[0] = fw_limit[1] = UINT_MAX;
	CHECK_EQ(set(&param_little_khz, "2800000"), 0);
	CHECK_EQ(set(&param_big_khz, "3000000"), 0);
	busy_cpus = 0xff;
	go(0, 0);
	go(1, 0);
	pass_ms(6000);
	CHECK(!lit->paused && !big->paused);
	CHECK(lit->top_khz > 2795000 && lit->top_khz < 2805000);
	CHECK(big->top_khz > 2995000 && big->top_khz < 3005000);
	fw_row_limit[1] = 1;
	pass_ms(2500);				/* the mean of four looks decides, not one */
	CHECK(!lit->paused && !big->paused);
	pass_ms(3000);
	CHECK(lit->paused && big->paused);
	CHECK(lit->held == big && big->held == big);
	CHECK(big->held_khz >= 2100000 && big->held_khz < 2134000);
	CHECK(!memcmp(snap[0], csram[0], 0x80) && !memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(tbl[0][0].frequency, 2000000);
	CHECK_EQ(tbl[1][0].frequency, 2200000);
	CHECK_EQ(pol[0].cpuinfo.max_freq, 2000000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2200000);
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(core_max_req[1].pnode.prio, 2200000);
	CHECK_EQ(lit->want_khz, 2800000);
	CHECK_EQ(big->want_khz, 3000000);
	CHECK_EQ(lit->retry, 30);
	CHECK_EQ(big->retry, 30);
	CHECK_EQ(qos_count(&pol[0]), 1);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK(strstr(status(), "stock row for now, 2800000 kHz waits: the firmware held big at about 21") != NULL);
	CHECK(strstr(status(), "stock row for now, 3000000 kHz waits: the firmware held big at about 21") != NULL);
	CHECK_EQ(violations, 0);
	pass_ms(1000);
	CHECK_EQ(pol[1].cur, 2200000);		/* what cpufreq says is what there is to have */

	/* as long as a stock row is held back too, nothing is tried */
	w = row0_writes[0] + row0_writes[1];
	pass_ms(60000);
	CHECK_EQ(row0_writes[0] + row0_writes[1], w);
	CHECK(lit->paused && big->paused);
	CHECK(big->top_khz >= 2095000 && big->top_khz < 2105000);
	/* the firmware lets go: both rows come back */
	fw_row_limit[1] = 0;
	pass_ms(6000);
	CHECK(!lit->paused && !big->paused);
	CHECK_EQ(MHZ(0), 2800);
	CHECK_EQ(MHZ(1), 3000);
	CHECK_EQ(tbl[1][0].frequency, 3000000);
	CHECK_EQ(pol[1].max, 3000000);
	CHECK_EQ(core_max_req[1].pnode.prio, 3000000);
	CHECK_EQ(qos_count(&pol[0]), 1);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].min, 725000);
	/* held back again soon after: the wait doubles */
	fw_row_limit[1] = 2;
	pass_ms(6000);
	CHECK(lit->paused && big->paused);
	CHECK_EQ(big->retry, 60);
	CHECK_EQ(lit->retry, 60);

	/* the user asks again meanwhile: looked at at once, and the wait goes on */
	CHECK_EQ(set(&param_big_khz, "3000000"), -EREMOTEIO);
	CHECK(big->paused);
	CHECK_EQ(big->want_khz, 3000000);
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	/* back to stock by hand: nothing is left to try on that domain */
	CHECK_EQ(set(&param_big_khz, "0"), 0);
	CHECK(!big->paused);
	CHECK_EQ(big->want_khz, 0);
	CHECK(lit->paused);
	/* a domain that is not overclocked itself still counts when it is held back */
	w = row0_writes[0];
	pass_ms(70000);
	CHECK_EQ(row0_writes[0], w);
	CHECK(lit->paused);
	fw_row_limit[1] = 0;
	pass_ms(6000);
	CHECK(!lit->paused);
	CHECK_EQ(MHZ(0), 2800);
	/* delivered for two minutes: the next wait starts short again */
	pass_ms(125000);
	CHECK(!lit->paused);
	CHECK_EQ(lit->retry, 0);
	fw_row_limit[1] = 3;
	pass_ms(6000);
	CHECK(lit->paused);
	CHECK(lit->held == big);
	CHECK_EQ(lit->retry, 30);
	CHECK(!memcmp(snap[0], csram[0], 0x80));
	fw_row_limit[1] = 0;
	CHECK_EQ(set(&param_little_khz, "0"), 0);
	CHECK(!lit->paused);
	/* nothing overclocked any more: nothing is measured either */
	n = probes;
	pass_ms(70000);
	CHECK_EQ(probes, n);
	CHECK(!delayed->work.pending);
	CHECK(!memcmp(snap[0], csram[0], 0x80) && !memcmp(snap[1], csram[1], 0x80));

	/*
	 * A row that arrives, but no faster than the stock row: that row goes
	 * out, the other domain keeps its own.
	 */
	CHECK_EQ(set(&param_little_khz, "2300000"), 0);
	CHECK_EQ(set(&param_big_khz, "2500000"), 0);
	go(0, 0);
	go(1, 0);
	fw_limit[1] = 2210000;
	pass_ms(6000);
	CHECK(big->paused);
	CHECK(big->held == big);
	CHECK(!lit->paused);
	CHECK_EQ(MHZ(0), 2300);
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(big->retry, 30);
	/* the try after the wait looks first, and finds the same */
	w = row0_writes[1];
	pass_ms(26000);
	CHECK_EQ(row0_writes[1], w);
	pass_ms(4000);
	CHECK_EQ(row0_writes[1], w + 2);
	CHECK(big->paused);
	CHECK_EQ(big->retry, 60);
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].min, 725000);
	CHECK(strstr(status(), "stock row for now, 2500000 kHz waits: the firmware held big at about 22") != NULL);
	/* a frequency the firmware runs ends the wait */
	fw_limit[1] = 2300000;
	CHECK_EQ(set(&param_big_khz, "2150000"), -ERANGE);
	CHECK(big->paused);
	CHECK_EQ(set(&param_big_khz, "2300000"), 0);
	CHECK(!big->paused);
	CHECK_EQ(big->want_khz, 2300000);
	CHECK_EQ(big->retry, 0);
	CHECK_EQ(MHZ(1), 2300);
	go(1, 0);
	pass_ms(6000);
	CHECK(!big->paused && !lit->paused);
	fw_limit[1] = UINT_MAX;

	/*
	 * The firmware runs an overclocked row for one run in three and the
	 * next row for the others. It can run the frequency, so a request is
	 * taken; what arrives on average beats the stock row, so it stays.
	 */
	fw_top_every[0] = 3;
	CHECK_EQ(set(&param_little_khz, "2800000"), 0);
	go(0, 0);
	pass_ms(8000);
	CHECK(!lit->paused);
	CHECK(lit->top_khz > 2100000 && lit->top_khz < 2300000);
	CHECK_EQ(MHZ(0), 2800);
	/* one in ten is no gain: 1900 MHz mostly, where the stock row is 2000 */
	fw_top_every[0] = 10;
	pass_ms(8000);
	CHECK(lit->paused);
	CHECK(lit->held == lit);
	CHECK(lit->held_khz > 1900000 && lit->held_khz < 2040000);
	CHECK_EQ(lit->retry, 30);
	CHECK(!memcmp(snap[0], csram[0], 0x80));
	CHECK(!big->paused);
	/*
	 * The try after the wait is judged by what arrives on average too:
	 * one run of the eight at 2800 MHz does not bring the row back.
	 */
	w = row0_writes[0];
	pass_ms(31000);
	CHECK_EQ(row0_writes[0], w + 2);
	CHECK(lit->paused);
	CHECK_EQ(lit->retry, 60);
	CHECK(lit->held == lit);
	CHECK(lit->held_khz > 1900000 && lit->held_khz < 2040000);
	CHECK_EQ(lit->error, 0);			/* the request itself was taken */
	CHECK(strstr(status(), "not taken") == NULL);
	CHECK(!memcmp(snap[0], csram[0], 0x80));
	/*
	 * The wait doubles up to eight minutes, also while the stock row is in
	 * use and delivered all the time.
	 */
	pass_ms(60000);
	CHECK_EQ(lit->retry, 120);
	pass_ms(120000);
	CHECK_EQ(lit->retry, 240);
	pass_ms(240000);
	CHECK_EQ(lit->retry, 480);
	CHECK_EQ(row0_writes[0], w + 8);		/* four tries so far, in and out */
	pass_ms(480000);
	CHECK_EQ(lit->retry, 480);
	CHECK_EQ(row0_writes[0], w + 10);
	CHECK(lit->paused);
	CHECK(lit->top_khz > 1995000 && lit->top_khz < 2005000);	/* the stock row, as measured */
	CHECK_EQ(qos_count(&pol[0]), 1);
	CHECK_EQ(pol[0].min, 500000);
	CHECK_EQ(pol[0].max, 2000000);
	fw_top_every[0] = 0;
	CHECK_EQ(set(&param_little_khz, "0"), 0);
	CHECK_EQ(violations, 0);

	/*
	 * The governor moves the domain while it is looked at. Runs that were
	 * not on the top row from start to end say nothing about it.
	 */
	CHECK_EQ(set(&param_big_khz, "2500000"), 0);
	go(1, 0);
	pass_ms(6000);
	CHECK(big->top_khz > 2495000 && big->top_khz < 2505000);
	n = flips;
	for (w = 0; w < 6; w++) {
		flip_run[1] = 5;			/* before the last four runs of a look */
		looks(big, 1);
	}
	CHECK_EQ(flips, n + 6);
	CHECK(!big->paused);
	CHECK(big->top_khz > 2495000 && big->top_khz < 2505000);
	for (w = 0; w < 6; w++) {
		flip_run[1] = 8;			/* in the middle of the last run */
		flip_pass[1] = 100000;
		looks(big, 1);
	}
	flip_pass[1] = 0;
	CHECK_EQ(flips, n + 12);
	CHECK(!big->paused);
	CHECK(big->top_khz > 2495000 && big->top_khz < 2505000);
	/* a look with too few runs left is no look at all */
	w = big->nseen;
	flip_run[1] = 3;
	pass_ms(1100);
	CHECK_EQ(flips, n + 13);
	CHECK_EQ(big->nseen, w);
	looks(big, 1);

	/* looks that lie far apart do not add up: four new ones are needed */
	fw_row_limit[1] = 1;
	looks(big, 2);
	CHECK(!big->paused);
	go(1, 4);				/* off the top row for a while */
	pass_ms(11000);
	go(1, 0);
	looks(big, 2);
	CHECK(!big->paused);
	fw_row_limit[1] = 0;
	pass_ms(6000);
	CHECK(!big->paused);
	CHECK(big->top_khz > 2495000 && big->top_khz < 2505000);

	/*
	 * A request arrives after the looks have condemned a row, and before
	 * the row is taken out: the new row has not been looked at, it stays.
	 */
	fw_top_every[1] = 10;
	hooked = 0;
	get_hook = user_asks;
	for (w = 0; w < 2000 && !hooked; w++)
		pass_ms(4);
	CHECK_EQ(hooked, 1);
	CHECK_EQ(hook_ret, 0);
	CHECK(!big->paused);
	CHECK_EQ(MHZ(1), 2600);
	CHECK_EQ(big->want_khz, 2600000);
	pass_ms(6000);				/* judged on its own account then */
	CHECK(big->paused);
	fw_top_every[1] = 0;
	CHECK_EQ(set(&param_big_khz, "2400000"), 0);
	CHECK(!big->paused);

	/* a top row that is asked for by an idle cluster is not measured */
	go(1, 0);
	go(0, 4);
	busy_cpus = 0x3f;
	this_cpu = 6;				/* running this code there is no load */
	n = probes;
	w = sleeps;
	pass_ms(5000);
	CHECK_EQ(probes, n);
	CHECK_EQ(sleeps, w);
	this_cpu = 0;
	busy_cpus = 0xff;
	pass_ms(1100);
	CHECK(probes > n);

	/*
	 * From the notice of a suspend to its end nothing is looked at, no
	 * row comes back, and no request is taken.
	 */
	fw_row_limit[1] = 2;
	pass_ms(6000);
	CHECK(big->paused);
	fw_row_limit[1] = 0;
	pass_ms(25000);
	CHECK(big->paused);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	n = probes;
	w = row0_writes[1];
	pass_ms(10000);				/* the wait ends meanwhile */
	CHECK_EQ(probes, n);
	CHECK_EQ(row0_writes[1], w);
	CHECK(big->paused);
	CHECK_EQ(set(&param_big_khz, "2300000"), -EBUSY);
	CHECK_EQ(set(&param_little_uv, "1050000"), -EBUSY);
	CHECK_EQ(row0_writes[0] + row0_writes[1], w + row0_writes[0]);
	CHECK_EQ(big->want_khz, 2400000);
	CHECK(!memcmp(snap[0], csram[0], 0x80) && !memcmp(snap[1], csram[1], 0x80));
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	pass_ms(1500);
	CHECK(!big->paused);
	CHECK_EQ(MHZ(1), 2400);
	CHECK(probes > n);
	/* looks from before a suspend say nothing after it */
	looks(big, 4);
	fw_row_limit[1] = 1;
	looks(big, 2);				/* a third one would decide */
	CHECK(!big->paused);
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	looks(big, 1);
	CHECK(!big->paused);
	fw_row_limit[1] = 0;
	pass_ms(6000);
	CHECK(!big->paused);
	/* with a row in: the firmware sleeps with its own, and ours is back when used */
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK_EQ(big->park, OC_PARKED);
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	n = probes;
	pass_ms(5000);
	CHECK_EQ(probes, n);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	pass_ms(3000);
	CHECK(probes > n);
	CHECK_EQ(MHZ(1), 2400);
	CHECK_EQ(big->park, OC_ACTIVE);
	CHECK(!big->paused);
	CHECK_EQ(violations, 0);

	/* check=N: a frequency is kept without a look, whatever the firmware does */
	oc_check = false;
	fw_limit[1] = 2075000;
	CHECK_EQ(set(&param_big_khz, "3000000"), 0);
	CHECK_EQ(MHZ(1), 3000);
	go(1, 0);
	n = probes;
	pass_ms(10000);
	CHECK_EQ(probes, n);
	CHECK(!big->paused);
	oc_check = true;			/* switched on: looked at again */
	pass_ms(6000);
	CHECK(big->paused);
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	oc_check = false;			/* switched off: the row goes in at once */
	pass_ms(1100);
	CHECK(!big->paused);
	CHECK_EQ(MHZ(1), 3000);
	CHECK_EQ(violations, 0);
	oc_check = true;
	fw_limit[1] = UINT_MAX;

	/*
	 * A limit that allows the stock top row and not ours, here the power
	 * budget at its highest step: the governor would be left with the row
	 * before the top one. The stock row goes in until the limit is gone.
	 */
	{
		struct freq_qos_request pbm = { 0 };

		CHECK_EQ(set(&param_big_khz, "2400000"), 0);
		go(1, 0);
		pass_ms(3000);
		CHECK_EQ(MHZ(1), 2400);
		freq_qos_add_request(&pol[1].constraints, &pbm, FREQ_QOS_MAX, 2200000);
		settle();
		CHECK_EQ(pol[1].max, 2200000);
		w = row0_writes[1];
		pass_ms(1100);
		CHECK(big->paused);
		CHECK_EQ(big->limit_khz, 2200000);
		CHECK_EQ(big->retry, 30);
		CHECK_EQ(row0_writes[1], w + 1);
		CHECK(!memcmp(snap[1], csram[1], 0x80));
		CHECK_EQ(tbl[1][0].frequency, 2200000);
		CHECK_EQ(pol[1].cpuinfo.max_freq, 2200000);
		go(1, 0);
		CHECK_EQ(IDX(1), 0);			/* the top row, as the limit means it */
		CHECK_EQ(pol[1].cur, 2200000);
		CHECK_EQ(big->want_khz, 2400000);
		CHECK(strstr(status(), "2400000 kHz waits: a limit of 2200000 kHz is in force") != NULL);
		/* tried again after the wait, and taken out again */
		pass_ms(30000);
		CHECK_EQ(row0_writes[1], w + 3);
		CHECK(big->paused);
		CHECK_EQ(big->retry, 60);
		CHECK_EQ(big->limit_khz, 2200000);
		CHECK(!memcmp(snap[1], csram[1], 0x80));
		/* the wait is kept with check=N too: nothing was measured here */
		oc_check = false;
		pass_ms(10000);
		CHECK_EQ(row0_writes[1], w + 3);
		CHECK(big->paused);
		oc_check = true;
		/* a request is not taken meanwhile, and says why */
		CHECK_EQ(set(&param_big_khz, "2500000"), -EAGAIN);
		CHECK_EQ(row0_writes[1], w + 5);
		CHECK(big->paused);
		CHECK_EQ(big->want_khz, 2400000);
		CHECK(!memcmp(snap[1], csram[1], 0x80));
		CHECK(strstr(status(), "not taken: 2500000 kHz, a limit of 2200000 kHz was in force") != NULL);
		/* the limit goes: back at the next try */
		freq_qos_remove_request(&pbm);
		settle();
		pass_ms(60000);
		CHECK(!big->paused);
		CHECK_EQ(big->limit_khz, 0);
		CHECK_EQ(MHZ(1), 2400);
		CHECK_EQ(pol[1].max, 2400000);
		CHECK_EQ(qos_count(&pol[1]), 1);

		/* why a row stays out is what the newest try found */
		CHECK_EQ(set(&param_big_khz, "2400000"), 0);
		fw_row_limit[1] = 2;
		go(1, 0);
		pass_ms(6000);
		CHECK(big->paused);
		CHECK_EQ(big->limit_khz, 0);
		fw_row_limit[1] = 0;
		freq_qos_add_request(&pol[1].constraints, &pbm, FREQ_QOS_MAX, 2200000);
		settle();
		pass_ms(31000);
		CHECK(big->paused);
		CHECK_EQ(big->limit_khz, 2200000);
		CHECK(strstr(status(), "a limit of 2200000 kHz is in force") != NULL);
		fw_top_every[1] = 10;
		freq_qos_remove_request(&pbm);
		settle();
		pass_ms(61000);
		CHECK(big->paused);
		CHECK_EQ(big->limit_khz, 0);
		CHECK(big->held == big);
		CHECK(strstr(status(), "the firmware held big at about") != NULL);
		CHECK(strstr(status(), "not taken") == NULL);
		fw_top_every[1] = 0;
		CHECK_EQ(set(&param_big_khz, "2400000"), 0);
		CHECK(!big->paused);
		CHECK_EQ(MHZ(1), 2400);
		go(1, 0);
		pass_ms(3000);

		/* a limit below the stock frequency shuts every top row out: nothing to do */
		freq_qos_add_request(&pol[1].constraints, &pbm, FREQ_QOS_MAX, 1800000);
		settle();
		w = row0_writes[1];
		pass_ms(5000);
		CHECK(!big->paused);
		CHECK_EQ(row0_writes[1], w);
		CHECK(strstr(status(), "note: a limit of 1800000 kHz keeps the top row out of use") != NULL);
		freq_qos_remove_request(&pbm);
		settle();

		/* a limit of user space between the two does the same */
		sysfs_max(1, 2300000);
		pass_ms(1100);
		CHECK(big->paused);
		CHECK_EQ(big->limit_khz, 2300000);
		CHECK_EQ(MHZ(1), 2200);
		go(1, 0);
		CHECK_EQ(IDX(1), 0);
		/* a request above the limit is not taken, one below it is */
		CHECK_EQ(set(&param_big_khz, "2400000"), -EAGAIN);
		CHECK(big->paused);
		CHECK_EQ(set(&param_big_khz, "2300000"), 0);
		CHECK(!big->paused);
		CHECK_EQ(big->limit_khz, 0);
		CHECK_EQ(MHZ(1), 2300);
		go(1, 0);
		CHECK_EQ(IDX(1), 0);
		pass_ms(3000);
		CHECK(!big->paused);
		sysfs_max(1, 2350000);
		CHECK_EQ(set(&param_big_khz, "2400000"), -EAGAIN);	/* the old row stays */
		CHECK_EQ(MHZ(1), 2300);
		CHECK_EQ(core_max_req[1].pnode.prio, 2350000);
		pass_ms(3000);
		CHECK(!big->paused);
		/* "no limit" as programs say it: the stock top frequency */
		sysfs_max(1, 2200000);
		CHECK_EQ(core_max_req[1].pnode.prio, 2300000);
		CHECK_EQ(set(&param_big_khz, "3000000"), 0);
		CHECK_EQ(core_max_req[1].pnode.prio, 3000000);
		pass_ms(3000);
		CHECK(!big->paused);
		CHECK_EQ(MHZ(1), 3000);
		CHECK_EQ(violations, 0);
	}

	/* a policy that goes and comes back starts over with the value */
	fw_row_limit[1] = 2;
	pass_ms(6000);
	CHECK(big->paused);
	fw_row_limit[1] = 0;
	driver_remove(1);
	driver_probe(1);
	settle();
	CHECK(!big->paused);
	CHECK_EQ(MHZ(1), 3000);
	CHECK_EQ(tbl[1][0].frequency, 3000000);
	CHECK_EQ(qos_count(&pol[1]), 1);
	/* a row that stays in while the policy is away is watched again afterwards */
	driver_remove(1);
	pass_ms(2000);
	CHECK(!delayed->work.pending);
	driver_probe(1);
	settle();
	CHECK_EQ(MHZ(1), 3000);
	CHECK(delayed->work.pending);
	go(1, 0);
	fw_row_limit[1] = 2;
	pass_ms(6000);
	CHECK(big->paused);
	fw_row_limit[1] = 0;

	/* the CPUs to measure on are gone: taken unmeasured rather than refused */
	CHECK_EQ(set(&param_big_khz, "0"), 0);
	big->spin_ppm = 0;
	online_mask.bits = 0x3f;
	go(1, 4);
	CHECK_EQ(set(&param_big_khz, "2600000"), 0);
	CHECK_EQ(MHZ(1), 2600);
	CHECK_EQ(big->spin_ppm, 0);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].min, 725000);
	online_mask.bits = 0xff;
	CHECK_EQ(set(&param_big_khz, "0"), 0);
	CHECK(!memcmp(snap[0], csram[0], 0x80) && !memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(violations, 0);
}

/*
 * helioz_limits has cpufreq ignore the requests for a lower maximum. The one
 * of this code is not among them: without it a row would be rewritten while
 * it is in use, and a cluster would sleep on a row that is not the firmware's.
 */
static struct freq_qos_request battery_req;

static void test_nolimits(void)
{
	struct oc_dom *big = &oc_doms[1];

	firmware_boot();
	CHECK_EQ(oc_init(), 0);
	IDX(0) = IDX(1) = 3;
	driver_probe(0);
	driver_probe(1);
	settle();
	go(1, 4);
	CHECK_EQ(helioz_cpu_oc_own_limit(&pol[0]), INT_MAX);
	CHECK_EQ(helioz_cpu_oc_own_limit(&pol[1]), INT_MAX);

	/* a driver limits the big cluster, as the protection of a weak battery does */
	down_write(&pol[1].rwsem);
	freq_qos_add_request(&pol[1].constraints, &battery_req, FREQ_QOS_MAX, 1200000);
	up_write(&pol[1].rwsem);
	settle();
	CHECK_EQ(pol[1].max, 1200000);
	CHECK(strstr(status(), "these requests are ignored") == NULL);

	helioz_no_freq_limits = true;
	settle();
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(pol[0].max, 2000000);
	CHECK(strstr(status(), "all requests together 1200000 kHz\n"
		     "  note: these requests are ignored, helioz_limits.freq_limits is N\n") != NULL);

	/* a frequency is taken as without that limit, under the limit of this code */
	CHECK_EQ(set(&param_big_khz, "2500000"), 0);
	CHECK_EQ(MHZ(1), 2500);
	CHECK_EQ(row0_limit[1], 2100000);
	CHECK_EQ(pol[1].max, 2500000);
	CHECK_EQ(qos_count(&pol[1]), 2);
	CHECK_EQ(helioz_cpu_oc_own_limit(&pol[1]), INT_MAX);
	CHECK_EQ(violations, 0);
	go(1, 0);
	CHECK_EQ(IDX(1), 0);

	/* a suspend: the cluster is kept below its top row all the same */
	pm_nb->notifier_call(pm_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK_EQ(helioz_cpu_oc_own_limit(&pol[1]), 2100000);
	CHECK_EQ(helioz_cpu_oc_own_limit(&pol[0]), INT_MAX);
	CHECK_EQ(pol[1].max, 2100000);
	CHECK_EQ(MHZ(1), 2200);
	CHECK_EQ(big->park, OC_PARKED);
	go(1, 0);
	CHECK_EQ(IDX(1), 1);
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	CHECK_EQ(helioz_cpu_oc_own_limit(&pol[1]), INT_MAX);
	CHECK_EQ(pol[1].max, 2500000);
	go(1, 0);
	CHECK_EQ(MHZ(1), 2500);
	CHECK_EQ(violations, 0);

	/* back to stock, still with the limits ignored */
	go(1, 4);
	CHECK_EQ(set(&param_big_khz, "0"), 0);
	CHECK_EQ(MHZ(1), 2200);
	CHECK_EQ(row0_limit[1], 2100000);
	CHECK_EQ(pol[1].max, 2200000);

	/* the limits count again: the low one is back */
	helioz_no_freq_limits = false;
	settle();
	CHECK_EQ(pol[1].max, 1200000);
	CHECK(strstr(status(), "these requests are ignored") == NULL);

	down_write(&pol[1].rwsem);
	freq_qos_remove_request(&battery_req);
	up_write(&pol[1].rwsem);
	settle();
	CHECK_EQ(pol[1].max, 2200000);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(violations, 0);
}

/* Values from boot are not looked at when they go in; the watch does that. */
static void test_bootlimit(void)
{
	struct oc_dom *lit = &oc_doms[0], *big = &oc_doms[1];
	u32 snap[NDOM][0x120 / 4];
	int n;

	firmware_boot();
	memcpy(snap, csram, sizeof(csram));
	CHECK_EQ(param_big_khz.ops->set("2500000", &param_big_khz), 0);
	CHECK_EQ(oc_init(), 0);
	fw_limit[1] = 2100000;
	IDX(0) = IDX(1) = 0;
	driver_probe(0);
	driver_probe(1);
	settle();
	CHECK_EQ(MHZ(1), 2500);
	CHECK_EQ(big->spin_ppm, 0);
	CHECK(delayed && delayed->work.pending);

	/* idle: nothing is measured, and the loop is not timed for nothing */
	n = probes;
	go(0, 5);
	go(1, 5);
	pass_ms(5000);
	CHECK_EQ(probes, n);
	CHECK(!big->timing_tried);
	/* busy on the top row: the loop is timed on two stock rows, then the row is judged */
	busy_cpus = 0xc0;
	go(1, 0);
	pass_ms(1500);
	CHECK_EQ(big->spin_ppm, 1000000);
	CHECK_EQ(qos_count(&pol[1]), 1);
	CHECK_EQ(pol[1].min, 725000);
	CHECK_EQ(pol[1].max, 2500000);
	CHECK(!big->paused);
	pass_ms(5000);
	CHECK(big->paused);
	CHECK(big->held == big);
	CHECK(!memcmp(snap[1], csram[1], 0x80));
	CHECK_EQ(tbl[1][0].frequency, 2200000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2200000);
	CHECK_EQ(big->want_khz, 2500000);
	CHECK_EQ(violations, 0);

	/*
	 * The little cores were never overclocked. Busy on their top row, they
	 * are measured as well, and while the firmware holds them back the big
	 * row does not come back.
	 */
	fw_limit[1] = UINT_MAX;
	fw_row_limit[0] = 2;
	busy_cpus = 0xff;
	go(0, 0);
	n = row0_writes[1];
	pass_ms(70000);
	CHECK_EQ(lit->spin_ppm, 2000000);
	CHECK(lit->top_khz >= 1795000 && lit->top_khz < 1805000);
	CHECK(big->paused);
	CHECK_EQ(row0_writes[1], n);
	CHECK_EQ(row0_writes[0], 0);		/* never written at all */
	CHECK_EQ(qos_count(&pol[0]), 1);
	CHECK_EQ(pol[0].min, 500000);
	CHECK_EQ(pol[0].max, 2000000);
	fw_row_limit[0] = 0;
	pass_ms(6000);
	CHECK(!big->paused);
	CHECK_EQ(MHZ(1), 2500);
	CHECK(!memcmp(snap[0], csram[0], 0x80));
	CHECK_EQ(violations, 0);
}

/* The highest values the configuration accepts, through a whole cycle. */
static void test_ceiling(void)
{
	const struct kernel_param *khz_param[NDOM] = { &param_little_khz, &param_big_khz };
	const struct kernel_param *uv_param[NDOM] = { &param_little_uv, &param_big_uv };
	const unsigned int cfg_khz[NDOM] = { CONFIG_HELIOZ_CPU_OC_LITTLE_MAX_KHZ,
					     CONFIG_HELIOZ_CPU_OC_BIG_MAX_KHZ };
	struct oc_dom *lit = &oc_doms[0], *big = &oc_doms[1], *d;
	unsigned int top[NDOM], uv;
	u32 snap[NDOM][0x120 / 4];
	char val[32], want[160];
	int k;

	firmware_boot();
	lit->want_khz = lit->want_uv = big->want_khz = big->want_uv = 0;
	CHECK_EQ(oc_init(), 0);
	IDX(0) = IDX(1) = 3;
	driver_probe(0);
	driver_probe(1);
	settle();
	memcpy(snap, csram, sizeof(csram));
	go(0, 4);
	go(1, 4);

	for (k = 0; k < NDOM; k++) {
		d = &oc_doms[k];
		CHECK(d->stock_khz && d->stock_uv);
		/* the limits below are placed between stock and the highest value */
		if (d->max_khz >= d->stock_khz / 100 * 105 && oc_max_uv(d) >= d->stock_uv + 10)
			continue;
		printf("  not run: for %s this configuration accepts up to %u kHz and %u uV, stock is %u kHz and %u uV\n",
		       d->name, d->max_khz, oc_max_uv(d), d->stock_khz, d->stock_uv);
		return;
	}

	for (k = 0; k < NDOM; k++) {
		d = &oc_doms[k];
		top[k] = d->max_khz;
		CHECK_EQ(top[k], min(cfg_khz[k], 3500000U));
		CHECK(top[k] > d->stock_khz && top[k] % 1000 == 0);
		uv = oc_max_uv(d);
		CHECK(uv > d->stock_uv && uv <= 1200000 && uv % 10 == 0);
		CHECK_EQ(uv, min(d->stock_uv + CONFIG_HELIOZ_CPU_OC_MAX_BOOST_UV, 1200000U));

		/*
		 * The voltage alone, with the stock frequency: how the README
		 * finds out whether the firmware uses the voltage of a row.
		 */
		snprintf(val, sizeof(val), "%u", uv);
		CHECK_EQ(set(uv_param[k], val), 0);
		CHECK_EQ(MHZ(k), fw_stock_mhz[k]);
		CHECK_EQ(UV(k), uv);
		CHECK_EQ(tbl[k][0].frequency, fw_stock_mhz[k] * 1000);
		CHECK_EQ(pol[k].max, fw_stock_mhz[k] * 1000);
		snprintf(want, sizeof(want), "  top row set to: %u kHz, at least %u uV\n",
			 fw_stock_mhz[k] * 1000, uv);
		CHECK(strstr(status(), want) != NULL);
		CHECK_EQ(set(uv_param[k], "0"), 0);
		CHECK(!memcmp(snap[k], csram[k], 0x80));

		/* one MHz more is refused; the value itself is taken, and measured */
		snprintf(val, sizeof(val), "%u", top[k] + 1000);
		CHECK_EQ(set(khz_param[k], val), -ERANGE);
		CHECK_EQ(MHZ(k), fw_stock_mhz[k]);
		snprintf(val, sizeof(val), "%u", top[k]);
		CHECK_EQ(set(khz_param[k], val), 0);
		CHECK_EQ(MHZ(k), top[k] / 1000);
		CHECK_EQ(tbl[k][0].frequency, top[k]);
		CHECK_EQ(pol[k].cpuinfo.max_freq, top[k]);
		CHECK_EQ(pol[k].max, top[k]);
		CHECK_EQ(d->spin_ppm, loop_ppm[k]);
		CHECK(d->tried_khz > top[k] / 1000 * 998 && d->tried_khz <= top[k]);
		snprintf(want, sizeof(want), "  when %u kHz was set the cores reached about %u kHz\n",
			 top[k], d->tried_khz);
		CHECK(strstr(status(), want) != NULL);

		/* the voltage: as far as the limit and not a step further */
		snprintf(val, sizeof(val), "%u", uv + 10);
		CHECK_EQ(set(uv_param[k], val), -ERANGE);
		CHECK_EQ(UV(k), d->stock_uv);
		snprintf(val, sizeof(val), "%u", uv);
		CHECK_EQ(set(uv_param[k], val), 0);
		CHECK_EQ(UV(k), uv);
		CHECK_EQ(MHZ(k), top[k] / 1000);
		snprintf(want, sizeof(want), "  top row set to: %u kHz, at least %u uV\n", top[k], uv);
		CHECK(strstr(status(), want) != NULL);
	}
	CHECK_EQ(violations, 0);

	/* under load both are seen to run at it */
	busy_cpus = 0xff;
	go(0, 0);
	go(1, 0);
	pass_ms(6000);
	for (k = 0; k < NDOM; k++) {
		d = &oc_doms[k];
		CHECK_EQ(IDX(k), 0);
		CHECK(d->top_khz > top[k] / 1000 * 998 && d->top_khz < top[k] / 1000 * 1002);
		CHECK(!d->paused);
		snprintf(want, sizeof(want), " kHz with %u kHz set, ", top[k]);
		CHECK(strstr(status(), want) != NULL);
	}

	/*
	 * The firmware gives the big cores a little more than their stock
	 * frequency: that row goes, the other one stays, and it comes back when
	 * the firmware delivers again.
	 */
	fw_limit[1] = 2230000;
	pass_ms(8000);
	CHECK(big->paused);
	CHECK(!lit->paused);
	CHECK_EQ(MHZ(1), 2200);
	CHECK_EQ(MHZ(0), top[0] / 1000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, 2200000);
	snprintf(want, sizeof(want),
		 "big: stock row for 30 s: of %u kHz the cores get about 22", top[1]);
	CHECK(strstr(logtext(), want) != NULL);
	fw_limit[1] = UINT_MAX;
	pass_ms(40000);
	CHECK(!big->paused);
	CHECK_EQ(MHZ(1), top[1] / 1000);
	CHECK_EQ(pol[1].cpuinfo.max_freq, top[1]);
	snprintf(want, sizeof(want), "big: top row at %u kHz again\n", top[1]);
	CHECK(strstr(logtext(), want) != NULL);
	pass_ms(6000);
	CHECK(big->top_khz > top[1] / 1000 * 998 && big->top_khz < top[1] / 1000 * 1002);
	CHECK_EQ(violations, 0);

	/* and back to stock */
	busy_cpus = 0;
	go(0, 4);
	go(1, 4);
	for (k = 0; k < NDOM; k++) {
		CHECK_EQ(set(uv_param[k], "0"), 0);
		CHECK_EQ(set(khz_param[k], "0"), 0);
		CHECK(!memcmp(snap[k], csram[k], 0x80));
		CHECK_EQ(pol[k].cpuinfo.max_freq, fw_stock_mhz[k] * 1000);
		CHECK_EQ(pol[k].max, fw_stock_mhz[k] * 1000);
		CHECK_EQ(qos_count(&pol[k]), 1);
	}
	CHECK_EQ(violations, 0);
}

static void test_nodomain(void)
{
	dt_no_domain = 1;
	CHECK_EQ(oc_init(), 0);
	CHECK_EQ(oc_state, -ENODEV);
	CHECK(policy_nb == NULL && fast_hook == NULL);
	CHECK_EQ(param_big_khz.ops->set("2500000", &param_big_khz), -ENODEV);
	CHECK(strstr(status(), "not available") != NULL);
}

static void test_wrongdriver(void)
{
	u32 snap[NDOM][0x120 / 4];

	firmware_boot();
	CHECK_EQ(oc_init(), 0);
	memcpy(snap, csram, sizeof(csram));

	/* another cpufreq driver */
	driver_name = "cpufreq-dt";
	driver_probe(1);
	settle();
	CHECK(!oc_doms[1].known && !oc_doms[1].attached);
	CHECK_EQ(set(&param_big_khz, "2500000"), -ENODEV);
	CHECK(strstr(status(), "frequency table not recognised (-19)") != NULL);
	driver_name = "mtk-cpufreq-hw";

	/* a table that is not the CSRAM table */
	driver_probe(0);
	driver_remove(0);
	csram[0][2] = ROW(1750, 925000);
	pol_live[0] = 1;
	down_write(&pol[0].rwsem);
	freq_qos_add_request(&pol[0].constraints, pol[0].max_freq_req, FREQ_QOS_MAX, pol[0].max);
	policy_nb->notifier_call(policy_nb, CPUFREQ_CREATE_POLICY, &pol[0]);
	up_write(&pol[0].rwsem);
	settle();
	CHECK(!oc_doms[0].attached);
	CHECK_EQ(oc_doms[0].error, -EINVAL);
	CHECK_EQ(set(&param_little_khz, "2100000"), -EINVAL);
	csram[0][2] = snap[0][2];
	CHECK(!memcmp(snap, csram, sizeof(csram)));
	CHECK_EQ(row0_writes[0] + row0_writes[1], 0);
}

static void test_badvolt(void)
{
	firmware_boot();
	csram[1][3] = ROW(1800, 1200000);	/* a column that does not fall: not voltages */
	CHECK_EQ(oc_init(), 0);
	driver_probe(1);
	settle();
	CHECK(oc_doms[1].attached && !oc_doms[1].volt_ok);
	CHECK_EQ(set(&param_big_uv, "1100000"), -EOPNOTSUPP);
	CHECK_EQ(set(&param_big_khz, "2300000"), 0);	/* the frequency still works */
	CHECK_EQ(csram[1][0], ROW(2300, 1050000));
	CHECK(strstr(status(), "voltage: column not recognised") != NULL);
	CHECK_EQ(violations, 0);
}

int main(int argc, char **argv)
{
	const char *t = argc > 1 ? argv[1] : "";

	log_on = argc > 2;
	if (!strcmp(t, "runtime"))
		test_runtime();
	else if (!strcmp(t, "boot"))
		test_boot();
	else if (!strcmp(t, "early"))
		test_early();
	else if (!strcmp(t, "limit"))
		test_limit();
	else if (!strcmp(t, "bootlimit"))
		test_bootlimit();
	else if (!strcmp(t, "nolimits"))
		test_nolimits();
	else if (!strcmp(t, "ceiling"))
		test_ceiling();
	else if (!strcmp(t, "nodomain"))
		test_nodomain();
	else if (!strcmp(t, "wrongdriver"))
		test_wrongdriver();
	else if (!strcmp(t, "badvolt"))
		test_badvolt();
	else
		return 2;

	printf("%-12s %d checks, %d failed\n", t, checks, fails);
	return fails != 0;
}
