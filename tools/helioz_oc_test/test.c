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
 *   test runtime | boot | early | nodomain | wrongdriver | badvolt [verbose]
 */
#include "mock.h"

/* ---- the simulated machine ------------------------------------------- */

int log_on;
struct cpumask possible_mask = { 0xff };

#define NDOM 2
static u32 csram[NDOM][0x120 / 4];		/* one register block per domain */
static u32 apmixed[0x1000 / 4];
static u32 mcucfg[0x10000 / 4];
#define CSRAM_PHYS(k) ((k) ? 0x11bd30UL : 0x11bc10UL)
#define APMIXED_PHYS 0x1000c000UL
#define MCUCFG_PHYS 0x0c520100UL
#define IDX(k) csram[k][0x88 / 4]

static int violations;		/* row 0 written while the domain is on row 0 */
static int allow_violation;
static int row0_writes[NDOM];

u32 readl(const void *addr) { return *(const u32 *)addr; }
void writel(u32 val, void *addr)
{
	int k;

	for (k = 0; k < NDOM; k++) {
		if (addr == &csram[k][0]) {
			row0_writes[k]++;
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
	} else {
		return -EINVAL;
	}
	return 0;
}
struct device_node *of_find_compatible_node(struct device_node *from, const char *type,
					    const char *compat)
{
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
int register_trace_android_vh_freq_qos_update_request(qos_hook_t fn, void *data) { qos_hook = fn; return 0; }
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
	for (i = 0; i < ARRAY_SIZE(req->qos->req); i++)
		if (req->qos->req[i] == req)
			req->qos->req[i] = NULL;
	req->qos = NULL;
	return 1;
}
static unsigned int qos_max(struct cpufreq_policy *p)
{
	unsigned int i, v = INT_MAX;

	for (i = 0; i < ARRAY_SIZE(p->constraints.req); i++)
		if (p->constraints.req[i] && p->constraints.req[i]->type == FREQ_QOS_MAX)
			v = min(v, (unsigned int)p->constraints.req[i]->pnode.prio);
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
static struct notifier_block *policy_nb, *pm_nb;
static switch_hook_t fast_hook, target_hook;

const char *cpufreq_get_current_driver(void) { return driver_name; }
int cpufreq_register_notifier(struct notifier_block *nb, unsigned int list) { policy_nb = nb; return 0; }
int register_pm_notifier(struct notifier_block *nb) { pm_nb = nb; return 0; }
int register_trace_android_vh_cpufreq_fast_switch(switch_hook_t fn, void *data) { fast_hook = fn; return 0; }
int register_trace_android_vh_cpufreq_target(switch_hook_t fn, void *data) { target_hook = fn; return 0; }

static int dom_of_cpu(int cpu) { return cpu < 6 ? 0 : 1; }
static int dom_of(struct cpufreq_policy *p) { return p - pol; }

struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu)
{
	int k = dom_of_cpu(cpu);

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

void refresh_frequency_limits(struct cpufreq_policy *p)
{
	int k = dom_of(p);

	assert(p->rwsem.held);
	p->max = min(qos_max(p), p->cpuinfo.max_freq);
	p->max = max(p->max, tbl[k][nrows(k) - 1].frequency);
	p->min = min(p->min, p->max);
}

/* One run of the governor: MediaTek's picks a row and hands over the EM frequency. */
static void gov_run(int k)
{
	struct cpufreq_policy *p = &pol[k];
	unsigned int target;
	int row, allowed = 0;

	if (gov_dead || !pol_live[k])
		return;
	while (allowed < nrows(k) - 1 && tbl[k][allowed].frequency > p->max)
		allowed++;
	row = max(wish[k], allowed);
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
void synchronize_rcu(void) { rcu_syncs++; }
void usleep_range(unsigned long lo, unsigned long hi) { }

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
	sysfs_max(1, 1800000);					/* a real limit stays */
	CHECK_EQ(core_max_req[1].pnode.prio, 1800000);
	CHECK_EQ(pol[1].max, 1800000);
	go(1, 0);
	CHECK_EQ(IDX(1), 3);
	CHECK(strstr(status(), "note: a limit of 1800000 kHz keeps the top row out of use") != NULL);
	sysfs_max(1, 2300000);

	/* a limit from the Energy Model (PBM) at the stock top: the row stays out */
	{
		struct freq_qos_request pbm = { 0 };

		freq_qos_add_request(&pol[1].constraints, &pbm, FREQ_QOS_MAX, 2200000);
		settle();
		CHECK_EQ(pol[1].max, 2200000);
		go(1, 0);
		CHECK_EQ(IDX(1), 1);
		/* scaling_max_freq written meanwhile is still carried along */
		sysfs_max(1, 2200000);
		CHECK_EQ(core_max_req[1].pnode.prio, 2300000);
		freq_qos_remove_request(&pbm);
		settle();
		CHECK_EQ(pol[1].max, 2300000);
	}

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
	pm_nb->notifier_call(pm_nb, PM_POST_SUSPEND, NULL);
	settle();
	CHECK_EQ(qos_count(&pol[1]), 1);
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
	CHECK(strstr(status(), "now: row 0 asked for, cpu clock 2399999 kHz, vproc12 1150000 uV") != NULL ||
	      strstr(status(), "now: row 0 asked for, cpu clock 2400000 kHz, vproc12 1150000 uV") != NULL);
	CHECK(strstr(status(), "little (cpu") != NULL && strstr(status(), "stock 2000000 kHz, up to 2800000 kHz accepted") != NULL);
	CHECK(strstr(status(), "voltage: stock 1050000 uV, up to 1150000 uV accepted") != NULL);
	mcucfg[0xa2a4 / 4] = 10 << 17;				/* the divider halves the clock */
	CHECK(strstr(status(), "cpu clock 1199999 kHz") != NULL || strstr(status(), "cpu clock 1200000 kHz") != NULL);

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
