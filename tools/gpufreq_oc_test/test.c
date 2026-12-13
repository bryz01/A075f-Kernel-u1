// SPDX-License-Identifier: GPL-2.0
/*
 * The GPU frequency driver of the MT6789, compiled for this machine and run
 * against a model of what it drives: the MFGPLL with its frequency hopping,
 * the two regulators of the PMIC, the power domains. See run.sh.
 *
 * The model does not know what a GPU can do. It knows the rules that the
 * driver has to keep whatever the tunables are set to, and stops at the first
 * one that is broken:
 *
 *   - 0 <= Vsram - Vgpu <= 200 mV whenever both regulators are on
 *   - Vgpu from 550 mV to 1100 mV, Vsram from 750 mV to 1100 mV
 *   - the VCO of the PLL from 1.5 to 3.8 GHz, the output not above 2.0 GHz
 *   - a frequency only with the voltage of a row that is at least as fast:
 *     voltage first on the way up, frequency first on the way down
 *   - no BUG_ON(), which is a kernel panic on the phone, no lock taken twice,
 *     no loop that does not end
 *   - after a commit and after a write to a tunable, the PLL and the
 *     regulators are exactly where the row says
 */
#include DRIVER

#ifdef BASELINE
/* the driver as it was before the overclock: the limits it had */
#define GPUFREQ_OC_MAX_VOLT 90000
#define GPUFREQ_OC_MAX_FREQ 1100000
static bool g_gpu_off_row;
#endif

/* ------------------------------------------------------------------ */
/* the run                                                            */
/* ------------------------------------------------------------------ */

static const char *scenario = "?";
static int verbose;
static char last_op[160] = "start";
static unsigned long op_steps;		/* what the driver did since the test last called it */
static unsigned long checks;

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void fail(const char *fmt, ...)
{
	va_list ap;

	printf("FAIL %s: ", scenario);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n     during: %s\n", last_op);
	exit(1);
}

#define expect(cond, ...) do { checks++; if (!(cond)) fail(__VA_ARGS__); } while (0)

static void op(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void mock_printk(const char *fmt, ...)
{
	va_list ap;

	if (!verbose)
		return;
	printf("  [kmsg] ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

/* set where the driver has to stop the kernel, as it did before */
static const char *bug_expected;

void mock_bug(const char *func, int line)
{
	if (bug_expected) {
		printf("%-7s %s\n", scenario, bug_expected);
		fflush(stdout);
		_exit(0);
	}
	fail("BUG_ON() in %s(), line %d: the kernel would stop here", func, line);
}

void mock_lock_misuse(const char *what)
{
	fail("%s", what);
}

/* a loop that does not end shows as work without end */
static void step(void)
{
	if (++op_steps > 200000)
		fail("the driver does not come back: a loop without end");
}

/* ------------------------------------------------------------------ */
/* the trace: everything the driver writes, in order                   */
/* ------------------------------------------------------------------ */

static u64 trace_hash = 0xcbf29ce484222325ull;
static unsigned long trace_len;

static void trace(unsigned int kind, u64 a, u64 b)
{
	u64 v[3] = { kind, a, b };
	const unsigned char *p = (const unsigned char *)v;
	size_t i;

	for (i = 0; i < sizeof(v); i++) {
		trace_hash ^= p[i];
		trace_hash *= 0x100000001b3ull;
	}
	trace_len++;
}

enum { T_REG, T_HOP, T_DELAY, T_VOLT, T_ENABLE, T_DISABLE };

/* ------------------------------------------------------------------ */
/* the hardware                                                        */
/* ------------------------------------------------------------------ */

enum {
	R_APMIXED, R_MALI, R_MFG_TOP, R_SLEEP, R_INFRACFG, R_INFRACFG_AO, R_AO_DEBUG,
	R_AO1_DEBUG, R_FMEM, R_TOPCKGEN, R_BCRM, R_EFUSE, R_NUM,
};
#define R_WORDS (0x1000 / 4)
static u32 sim_reg[R_NUM][R_WORDS];
/* the names the driver asks for: two nodes of the device tree, the rest by resource name */
static const char *const sim_reg_name[R_NUM] = {
	"mediatek,mt6789-apmixedsys", "mediatek,mali", "mfg_top_config", "sleep", "infracfg",
	"infracfg_ao", "infra_ao_debug_ctrl", "infra_ao1_debug_ctrl", "fmem_ao_debug_ctrl",
	"topckgen", "infra_bcrm", "efuse",
};

struct regulator {
	const char *name;
	int uV;
	int enabled;
};
static struct regulator sim_vgpu = { .name = "vgpu" };
static struct regulator sim_vsram = { .name = "vsram_gpu" };

static struct {
	s64 now_ns;
	bool custom;			/* a debug node fixed a frequency and voltage: the GPU is on no row */
	struct gpufreq_opp_info fixed;	/* what it fixed, if it did */
	struct gpufreq_opp_info asked;	/* what it is asked to fix */
	unsigned int fh_max_vco_khz;	/* the firmware does not hop above this, 0 = no limit */
	bool fh_clamp;			/* instead it goes as far as that */
	unsigned int fh_refused;	/* how often it did not */
	int dt_gpueb;			/* gpueb-support of the device tree */
	int dt_aging;			/* aging-load of the device tree, -1 = absent */
	int max_vgpu_uV;		/* highest Vgpu seen */
	unsigned int max_khz;		/* highest frequency seen */
	struct gpufreq_opp_info before[SIGNED_OPP_GPU_NUM];	/* the rows when the test called */
	int before_num;
	/* what the neighbours of the driver would report */
	int ppm_ceiling;
	unsigned int ppm_limiter;
} sim;

#define CON1 (sim_reg[R_APMIXED][0x26C / 4])

static unsigned int sim_vco_khz(u32 con1)
{
	return (unsigned int)(((u64)(con1 & 0x3FFFFF) * 26000 + 8192) / 16384);
}

/* the PCW has steps of 1.6 kHz */
static bool near(unsigned int khz, unsigned int want)
{
	return khz + 2 >= want && khz <= want + 2;
}

static unsigned int sim_pll_khz(void)
{
	return sim_vco_khz(CON1) >> ((CON1 >> 24) & 0x7);
}

static bool sim_gpu_on(void)
{
	/* MFG0 has power and both regulators are on */
	return (sim_reg[R_SLEEP][0x16C / 4] & BIT(2)) && sim_vgpu.enabled && sim_vsram.enabled;
}

/* is there a row at least as fast as @khz that asks for no more than @volt? */
static bool sim_covered(const struct gpufreq_opp_info *table, int num, unsigned int khz,
			unsigned int volt)
{
	int i;

	for (i = 0; i < num; i++)
		if (table[i].freq + 100 >= khz && table[i].volt <= volt)
			return true;
	return false;
}

/* called after every change of the PLL, of a regulator, of the power state */
static void sim_check(const char *what)
{
	unsigned int khz = sim_pll_khz(), vco = sim_vco_khz(CON1);
	int vgpu = sim_vgpu.uV, vsram = sim_vsram.uV;

	/* the PCW has steps of 1.6 kHz */
	expect(vco + 4 >= 1500000 && vco <= 3800000 + 4,
	       "%s: the VCO of the PLL at %u kHz, outside 1.5 to 3.8 GHz", what, vco);
	expect(khz <= 2000000 + 2, "%s: the PLL gives %u kHz, more than 2.0 GHz", what, khz);
	if (sim_vgpu.enabled && sim_vsram.enabled) {
		expect(vsram >= vgpu, "%s: Vsram %d uV below Vgpu %d uV", what, vsram, vgpu);
		expect(vsram - vgpu <= 200000,
		       "%s: Vsram %d uV is more than 200 mV above Vgpu %d uV", what, vsram, vgpu);
	}
	expect(vgpu <= 1100000, "%s: Vgpu %d uV, above 1100 mV", what, vgpu);
	expect(vsram <= 1100000, "%s: Vsram %d uV, above 1100 mV", what, vsram);
	expect(vgpu >= 550000, "%s: Vgpu %d uV, below 550 mV", what, vgpu);
	expect(vsram >= 750000, "%s: Vsram %d uV, below 750 mV", what, vsram);

	if (!sim_gpu_on() || !g_gpu.working_table)
		return;
	if (khz > sim.max_khz)
		sim.max_khz = khz;
	if (vgpu > sim.max_vgpu_uV)
		sim.max_vgpu_uV = vgpu;
	/* what a debug node fixed, or is about to, counts like a row */
	expect(sim_covered(g_gpu.working_table, g_gpu.opp_num, khz, vgpu / 10) ||
	       sim_covered(sim.before, sim.before_num, khz, vgpu / 10) ||
	       (sim.custom && (sim_covered(&sim.fixed, 1, khz, vgpu / 10) ||
			       sim_covered(&sim.asked, 1, khz, vgpu / 10))),
	       "%s: %u kHz at %d uV: no row that fast has a voltage this low", what, khz, vgpu);
}

/* registers */
static bool sim_locate(const void *addr, int *region, unsigned int *offset)
{
	const char *p = addr;
	int r;

	for (r = 0; r < R_NUM; r++) {
		const char *base = (const char *)sim_reg[r];

		if (p >= base && p < base + sizeof(sim_reg[r])) {
			*region = r;
			*offset = p - base;
			return true;
		}
	}
	return false;
}

u32 mock_readl(const void *addr)
{
	unsigned int offset;
	int region;

	step();
	if (!sim_locate(addr, &region, &offset))
		fail("readl() of %p, not a register of the model", addr);
	return sim_reg[region][offset / 4];
}

void mock_writel(u32 val, void *addr)
{
	unsigned int offset;
	int region;

	step();
	if (!sim_locate(addr, &region, &offset))
		fail("writel() to %p, not a register of the model", addr);
	trace(T_REG, (u64)region << 16 | offset, val);
	sim_reg[region][offset / 4] = val;

	if (region == R_SLEEP && offset >= 0x308 && offset <= 0x314) {
		/* MFG0..MFG3_PWR_CON: the SRAM answers, the power status follows */
		u32 bit = BIT(2 + (offset - 0x308) / 4);

		if (val & BIT(8))
			sim_reg[region][offset / 4] |= BIT(12);
		else
			sim_reg[region][offset / 4] &= ~BIT(12);
		if (val & BIT(2))
			sim_reg[R_SLEEP][0x16C / 4] |= bit;
		else
			sim_reg[R_SLEEP][0x16C / 4] &= ~bit;
		if (val & BIT(3))
			sim_reg[R_SLEEP][0x170 / 4] |= bit;
		else
			sim_reg[R_SLEEP][0x170 / 4] &= ~bit;
		sim_check("power domain");
	} else if (region == R_INFRACFG_AO) {
		/* bus protection: set and clear registers, and the state they act on */
		static const struct { unsigned int set, clear, state; } protect[] = {
			{ 0x2A0, 0x2A4, 0x228 }, { 0x2A8, 0x2AC, 0x258 }, { 0x714, 0x718, 0x724 },
		};
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(protect); i++) {
			if (offset == protect[i].set)
				sim_reg[region][protect[i].state / 4] |= val;
			else if (offset == protect[i].clear)
				sim_reg[region][protect[i].state / 4] &= ~val;
		}
	} else if (region == R_APMIXED && offset == 0x26C) {
		if (verbose > 1)
			printf("    CON1 = 0x%08x: %u kHz\n", val, sim_pll_khz());
		sim_check("PLL divider");
	}
}

/* frequency hopping: the firmware moves the VCO, the divider stays */
static bool sim_fh_set_rate(const char *name, unsigned long dds, int postdiv)
{
	step();
	expect(!strcmp(name, "mfgpll"), "hopping asked for \"%s\"", name);
	expect(dds && dds <= 0x3FFFFF, "hopping asked for PCW 0x%lx", dds);
	trace(T_HOP, dds, 0);
	if (sim.fh_max_vco_khz && sim_vco_khz(dds) > sim.fh_max_vco_khz) {
		/* the kernel side of the hopping reports success whatever the firmware did */
		sim.fh_refused++;
		if (!sim.fh_clamp)
			return true;
		dds = (u64)sim.fh_max_vco_khz * 16384 / 26000;
	}
	CON1 = (CON1 & ~0x3FFFFFu) | (u32)dds;
	if (verbose > 1)
		printf("    hop to PCW 0x%lx: %u kHz\n", dds, sim_pll_khz());
	sim_check("PLL hop");
	return true;
}
bool (*mtk_fh_set_rate)(const char *name, unsigned long dds, int postdiv) = sim_fh_set_rate;

unsigned int mt_get_abist_freq(unsigned int id)
{
	return sim_pll_khz();
}

/* the PMIC: MT6358, 500 mV to 1293.75 mV in steps of 6.25 mV */
int regulator_set_voltage(struct regulator *reg, int min_uV, int max_uV)
{
	int uV = 500000 + DIV_ROUND_UP(min_uV - 500000, 6250) * 6250;

	step();
	if (min_uV < 500000 || uV > max_uV || uV > 1293750)
		fail("%s: asked for %d to %d uV, which the regulator cannot give",
		     reg->name, min_uV, max_uV);
	trace(T_VOLT, reg == &sim_vgpu, uV);
	reg->uV = uV;
	if (verbose > 1)
		printf("    %s = %d uV\n", reg->name, uV);
	sim_check(reg->name);
	return 0;
}

int regulator_get_voltage(struct regulator *reg)
{
	step();
	return reg->uV;
}

int regulator_is_enabled(struct regulator *reg)
{
	return reg->enabled > 0;
}

int regulator_enable(struct regulator *reg)
{
	step();
	trace(T_ENABLE, reg == &sim_vgpu, 0);
	reg->enabled++;
	return 0;
}

int regulator_disable(struct regulator *reg)
{
	step();
	expect(reg->enabled > 0, "%s disabled once more than enabled", reg->name);
	trace(T_DISABLE, reg == &sim_vgpu, 0);
	reg->enabled--;
	return 0;
}

struct regulator *regulator_get_optional(struct device *dev, const char *id)
{
	return strcmp(id, "_vgpu") ? &sim_vsram : &sim_vgpu;
}

/* time */
void udelay(unsigned long us)
{
	step();
	trace(T_DELAY, us, 0);
	sim.now_ns += (s64)us * 1000;
}

ktime_t ktime_get(void)
{
	return sim.now_ns;
}

/* device tree and platform device */
static struct device_node *sim_node(int region)
{
	return (struct device_node *)&sim_reg_name[region];
}

struct device_node *of_find_compatible_node(void *from, void *type, const char *name)
{
	static const char *wrapper = "mediatek,gpufreq_wrapper";
	int r;

	if (!strcmp(name, wrapper))
		return (struct device_node *)&wrapper;
	for (r = 0; r < R_NUM; r++)
		if (!strcmp(name, sim_reg_name[r]))
			return sim_node(r);
	return NULL;
}

void *of_iomap(struct device_node *node, int idx)
{
	int r;

	for (r = 0; r < R_NUM; r++)
		if (node == sim_node(r))
			return sim_reg[r];
	return NULL;
}

int of_property_read_u32(const struct device_node *node, const char *name, u32 *out)
{
	if (!strcmp(name, "gpueb-support")) {
		*out = sim.dt_gpueb;
		return 0;
	}
	if (!strcmp(name, "aging-load") && sim.dt_aging >= 0) {
		*out = sim.dt_aging;
		return 0;
	}
	return -EINVAL;
}

struct resource *platform_get_resource_byname(struct platform_device *pdev, unsigned int type,
					      const char *name)
{
	static struct resource res[R_NUM];
	int r;

	for (r = 0; r < R_NUM; r++) {
		if (strcmp(name, sim_reg_name[r]))
			continue;
		res[r].start = 0x10000000 + r * 0x1000;
		res[r].end = res[r].start + 0xfff;
		return &res[r];
	}
	return NULL;
}

void *devm_ioremap(struct device *dev, u64 start, u64 size)
{
	return sim_reg[(start - 0x10000000) / 0x1000];
}

/* small things of the kernel */
int kstrtoint(const char *s, unsigned int base, int *res)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, base);
	if (end == s || (*end && strcmp(end, "\n")) || errno || v > 0x7fffffffL || v < -0x80000000L)
		return -EINVAL;
	*res = v;
	return 0;
}

int kstrtouint(const char *s, unsigned int base, unsigned int *res)
{
	char *end;
	unsigned long v;

	if (*s == '-')
		return -EINVAL;
	errno = 0;
	v = strtoul(s, &end, base);
	if (end == s || (*end && strcmp(end, "\n")) || errno || v > 0xffffffffUL)
		return -EINVAL;
	*res = v;
	return 0;
}

int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	if (n < 0 || !size)
		return 0;
	return (size_t)n >= size ? (int)size - 1 : n;
}

void get_random_bytes(void *buf, int nbytes)
{
	memset(buf, 0, nbytes);
}

/* the rest of the module, and its neighbours */
bool mtk_notify_gpu_freq_change(u32 clk_idx, u32 gpufreq) { return true; }
void gpufreq_register_gpufreq_fp(struct gpufreq_platform_fp *platform_fp) { }
int gpuppm_init(enum gpufreq_target target, unsigned int gpueb_support, unsigned int sramrc_vsafe)
{
	return 0;
}
unsigned int gpudfd_init(struct platform_device *pdev) { return 0; }
void gpufreq_set_history_state(unsigned int state) { }
void gpufreq_set_history_park_volt(unsigned int volt) { }
void __gpufreq_record_history_entry(void) { }
void __gpufreq_history_memory_init(void) { }
void __gpufreq_history_memory_reset(void) { }
void __gpufreq_history_memory_uninit(void) { }

static const struct gpuppm_limit_info sim_limit_table[LIMIT_NUM] = {
	[LIMIT_SEGMENT] = { .name = "SEGMENT" },
	[LIMIT_THERMAL_AP] = { .name = "THERMAL_AP" },
};
int gpuppm_get_ceiling(enum gpufreq_target target) { return sim.ppm_ceiling; }
unsigned int gpuppm_get_c_limiter(enum gpufreq_target target) { return sim.ppm_limiter; }
const struct gpuppm_limit_info *gpuppm_get_limit_table(enum gpufreq_target target)
{
	return sim_limit_table;
}

/* ------------------------------------------------------------------ */
/* the phone                                                           */
/* ------------------------------------------------------------------ */

/* what a chip has in its fuses for AVS: the voltage at 1100, 700 and 390 MHz, in PMIC steps */
struct chip {
	const char *name;
	unsigned int avs[3];
};
#define AVS(mhz, steps) ((((mhz) >> 8) << 16) | (((mhz) & 0xff) << 8) | (steps))
static const struct chip chips[] = {
	{ "no AVS fuses", { 0, 0, 0 } },
	{ "AVS 856/662/625 mV", { AVS(1100, 137), AVS(700, 106), AVS(390, 100) } },
	{ "AVS 800/631/600 mV", { AVS(1100, 128), AVS(700, 101), AVS(390, 96) } },
	{ "AVS above sign-off", { AVS(1100, 152), AVS(700, 120), AVS(390, 112) } },
};

static struct gpufreq_opp_info pristine[SIGNED_OPP_GPU_NUM];
static struct gpufreq_adj_info pristine_avs[AVS_ADJ_NUM];
static bool have_pristine;

/* the state of the hardware and of the driver before the module is loaded */
static void phone_reset(const struct chip *chip)
{
	int i;

	if (!have_pristine) {
		memcpy(pristine, g_default_gpu, sizeof(pristine));
		memcpy(pristine_avs, g_avs_adj, sizeof(pristine_avs));
		have_pristine = true;
	}
	memcpy(g_default_gpu, pristine, sizeof(pristine));
	memcpy(g_avs_adj, pristine_avs, sizeof(pristine_avs));
	memset(sim_reg, 0, sizeof(sim_reg));
	memset(&sim, 0, sizeof(sim));
	sim.dt_aging = -1;
	sim.ppm_limiter = LIMIT_NUM;
	for (i = 0; i < 3; i++)
		sim_reg[R_EFUSE][(0x5C0 + i * 4) / 4] = chip->avs[i];
	/* the clock mux reports the main clock */
	sim_reg[R_TOPCKGEN][0x50 / 4] = 0x40000;
	/* as the boot loader leaves it: 700 MHz, both regulators at 800 mV, off */
	CON1 = 0x80000000u | (POSDIV_POWER_4 << 24) | 0x1AEC4F;
	sim_vgpu.uV = sim_vsram.uV = 800000;
	sim_vgpu.enabled = sim_vsram.enabled = 0;
}

static void snapshot(void)
{
	sim.before_num = 0;
	if (g_gpu.working_table) {
		sim.before_num = g_gpu.opp_num;
		memcpy(sim.before, g_gpu.working_table,
		       g_gpu.opp_num * sizeof(struct gpufreq_opp_info));
	}
	op_steps = 0;
}

static void op(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(last_op, sizeof(last_op), fmt, ap);
	va_end(ap);
	if (verbose)
		printf("%s\n", last_op);
	snapshot();
}

static struct platform_device sim_pdev;

static void phone_probe(void)
{
	static const char *gpufreq_node = "mediatek,gpufreq";
	int ret;

	op("probe");
	sim_pdev.dev.of_node = (struct device_node *)&gpufreq_node;
	ret = __gpufreq_pdrv_probe(&sim_pdev);
	expect(!ret, "probe returns %d", ret);
	sim_check("after probe");
}

/* the PLL and the regulators are where the row says */
static void expect_on_row(const char *when)
{
	const struct gpufreq_opp_info *row;

	if (g_gpueb_support)
		return;
	expect(g_gpu.cur_oppidx >= 0 && g_gpu.cur_oppidx < g_gpu.opp_num,
	       "%s: the driver is on row %d", when, g_gpu.cur_oppidx);
	row = &g_gpu.working_table[g_gpu.cur_oppidx];
	expect(near(sim_pll_khz(), row->freq) && g_gpu.cur_freq == row->freq,
	       "%s: row %d is %u kHz, the PLL gives %u kHz, the driver has %u", when,
	       g_gpu.cur_oppidx, row->freq, sim_pll_khz(), g_gpu.cur_freq);
	expect(sim_vgpu.uV == (int)row->volt * 10 && g_gpu.cur_volt == row->volt,
	       "%s: row %d is %u0 uV, Vgpu is %d uV, the driver has %u0", when,
	       g_gpu.cur_oppidx, row->volt, sim_vgpu.uV, g_gpu.cur_volt);
	expect(sim_vsram.uV == (int)row->vsram * 10 && g_gpu.cur_vsram == row->vsram,
	       "%s: row %d has Vsram %u0 uV, the regulator %d uV, the driver %u0", when,
	       g_gpu.cur_oppidx, row->vsram, sim_vsram.uV, g_gpu.cur_vsram);
}

/* what holds for the table whatever the tunables are */
static void expect_table(const char *when)
{
	const struct gpufreq_opp_info *t = g_gpu.working_table;
	int i;

	for (i = 0; i < g_gpu.opp_num; i++) {
		expect(t[i].volt % PMIC_STEP == 0, "%s: row %d has %u, not a step of the PMIC",
		       when, i, t[i].volt);
		expect(t[i].volt >= 55000 && t[i].volt <= GPUFREQ_OC_MAX_VOLT,
		       "%s: row %d has Vgpu %u", when, i, t[i].volt);
		expect(t[i].vsram == __gpufreq_get_vsram_by_vgpu(t[i].volt),
		       "%s: row %d has Vsram %u for Vgpu %u", when, i, t[i].vsram, t[i].volt);
		if (i) {
			expect(t[i].freq == pristine[i].freq,
			       "%s: row %d is %u kHz, the table has %u", when, i, t[i].freq,
			       pristine[i].freq);
			/* the aging margin of MediaTek has steps of its own */
			expect(t[i].freq < t[i - 1].freq &&
			       (t[i].volt <= t[i - 1].volt || g_aging_enable),
			       "%s: row %d (%u kHz, %u) is not below row %d (%u kHz, %u)", when,
			       i, t[i].freq, t[i].volt, i - 1, t[i - 1].freq, t[i - 1].volt);
		}
	}
	expect(t[0].freq >= pristine[0].freq && t[0].freq <= GPUFREQ_OC_MAX_FREQ,
	       "%s: the top row is %u kHz", when, t[0].freq);
}

static int power_count;

static void gpu_power(bool on)
{
	int ret;

	if (!on && !power_count)
		return;
	op("power %s", on ? "on" : "off");
	ret = __gpufreq_power_control(on ? POWER_ON : POWER_OFF);
	power_count += on ? 1 : -1;
	expect(ret == power_count, "power control returns %d, expected %d", ret, power_count);
	sim_check("after power control");
}

static int commit(int row)
{
	bool act = power_count > 0 && !(g_dvfs_state & ~DVFS_FREE);
	int ret;

	op("commit row %d (from row %d)", row, g_gpu.cur_oppidx);
	ret = __gpufreq_generic_commit_gpu(row, DVFS_FREE);
	if (!ret && act) {
		expect(g_gpu.cur_oppidx == row, "the driver is on row %d after a commit of row %d",
		       g_gpu.cur_oppidx, row);
		expect_on_row("after a commit");
		sim.custom = false;
		memset(&sim.fixed, 0, sizeof(sim.fixed));
	}
	return ret;
}

static int set_param(const struct kernel_param_ops *ops, const char *name, long value)
{
	char text[32];
	int ret;

	snprintf(text, sizeof(text), "%ld\n", value);
	op("%s = %ld (on row %d, GPU %s)", name, value, g_gpu.cur_oppidx,
	   power_count ? "on" : "off");
	ret = ops->set(text, NULL);
	if (g_gpu_uv_ready) {
		expect_table("after a write");
		if (!(g_dvfs_state & DVFS_DEBUG_KEEP) && !g_gpu_off_row) {
			expect_on_row("after a write");
			sim.custom = false;
			memset(&sim.fixed, 0, sizeof(sim.fixed));
		}
	}
	return ret;
}

static long get_param(const struct kernel_param_ops *ops)
{
	static char page[PAGE_SIZE];
	int n = ops->get(page, NULL);

	expect(n > 0 && n < PAGE_SIZE && page[n - 1] == '\n', "a parameter reads as %d bytes", n);
	return atol(page);
}

#define set_steps(v) set_param(&gpufreq_uv_steps_ops, "volt_offset_steps", v)

/* the debug node that fixes a frequency (kHz) and a voltage (mV x 100) */
static int fix_point(unsigned int khz, unsigned int volt)
{
	int ret;

	op("fix %u kHz, %u (from %u kHz, %d uV)", khz, volt, sim_pll_khz(), sim_vgpu.uV);
	sim.custom = true;
	sim.asked.freq = khz;
	sim.asked.volt = volt;
	ret = __gpufreq_fix_custom_freq_volt_gpu(khz, volt);
	if (!ret)
		sim.fixed = sim.asked;
	memset(&sim.asked, 0, sizeof(sim.asked));
	return ret;
}

/*
 * The driver keeps what it knows in static variables, and probe expects them
 * as they are when the module is loaded: every case gets a process of its own.
 */
static void in_child(void (*fn)(unsigned int arg), unsigned int arg)
{
	int state = 0;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid < 0) {
		perror("fork");
		exit(2);
	}
	if (!pid) {
		fn(arg);
		fflush(stdout);
		_exit(0);
	}
	if (waitpid(pid, &state, 0) != pid || !WIFEXITED(state)) {
		printf("FAIL %s: the test itself stopped (state 0x%x)\n", scenario, state);
		exit(1);
	}
	if (WEXITSTATUS(state))
		exit(1);
}

/* a generator that gives the same numbers on every machine */
static u64 rnd_state;
static unsigned int rnd(unsigned int n)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return (rnd_state >> 16) % n;
}

/* ------------------------------------------------------------------ */
/* scenarios                                                           */
/* ------------------------------------------------------------------ */

/*
 * What the hardware gets to see while the tunables are at their defaults or
 * in the range they had before the overclock: this must not change. run.sh
 * compares the number with the one of the driver before the overclock.
 */
static void trace_chip(unsigned int c)
{
	unsigned int n;

	phone_reset(&chips[c]);
	rnd_state = 0x9e3779b97f4a7c15ull + c;
	power_count = 0;
	phone_probe();
	expect_on_row("after probe");
	for (n = 0; n < 20000; n++) {
		unsigned int what = rnd(100);

		if (what < 70) {
			commit(rnd(g_gpu.opp_num));
		} else if (what < 80) {
			gpu_power(true);
		} else if (what < 90) {
			gpu_power(false);
		} else {
			int ret = set_steps((int)rnd(21) - 20);

			expect(!ret, "volt_offset_steps returns %d", ret);
		}
	}
	while (power_count)
		gpu_power(false);
	printf("%-7s chip %u: %lu writes, delays and regulator calls, sum %016llx\n", scenario, c,
	       trace_len, (unsigned long long)trace_hash);
}

static void scenario_trace(void)
{
	unsigned int c;

	for (c = 0; c < ARRAY_SIZE(chips); c++)
		in_child(trace_chip, c);
}

/*
 * The same for the two debug nodes of the driver, as far as they did the
 * right thing before: a fixed row, and a fixed frequency and voltage that do
 * not go opposite ways.
 */
static const unsigned int node_khz[] = { 390000, 500000, 700000, 948000, 962000, 1100000,
					 1200000, 1500000, 1900000 };

static void trace_debug(unsigned int chain)
{
	unsigned int n;
	int ret;

	phone_reset(&chips[1]);
	rnd_state = 0x2545f4914f6cdd1dull + chain;
	power_count = 0;
	phone_probe();
	if (chain)
		gpu_power(true);
	for (n = 0; n < 20000; n++) {
		unsigned int what = rnd(100);

		if (chain) {
			unsigned int khz = node_khz[rnd(ARRAY_SIZE(node_khz))];
			unsigned int volt = g_gpu.cur_volt;

			if (khz > g_gpu.cur_freq)
				volt += rnd((110000 - volt) / PMIC_STEP + 1) * PMIC_STEP;
			else if (khz < g_gpu.cur_freq)
				volt -= rnd((volt - 55000) / PMIC_STEP + 1) * PMIC_STEP;
			else
				continue;
			ret = fix_point(khz, volt);
			expect(!ret, "fixing %u kHz at %u returns %d", khz, volt, ret);
			expect(near(sim_pll_khz(), khz) && sim_vgpu.uV == (int)volt * 10,
			       "%u kHz at %u was fixed: the PLL gives %u kHz, Vgpu is %d uV", khz,
			       volt, sim_pll_khz(), sim_vgpu.uV);
		} else if (what < 60) {
			commit(rnd(g_gpu.opp_num));
		} else if (what < 70) {
			gpu_power(true);
		} else if (what < 80) {
			gpu_power(false);
		} else {
			int row = (int)rnd(g_gpu.opp_num + 1) - 1;

			op("fix row %d", row);
			ret = __gpufreq_fix_target_oppidx_gpu(row);
			expect(!ret, "fixing row %d returns %d", row, ret);
			if (row >= 0)
				expect_on_row("after a row was fixed");
		}
	}
	printf("%-7s %s: %lu writes, delays and regulator calls, sum %016llx\n", scenario,
	       chain ? "frequencies" : "rows", trace_len, (unsigned long long)trace_hash);
}

static void scenario_trace_debug(void)
{
	in_child(trace_debug, 0);
	in_child(trace_debug, 1);
}

#ifndef BASELINE

#define set_khz(v) set_param(&gpufreq_oc_khz_ops, "oc_khz", v)
#define set_uv(v) set_param(&gpufreq_oc_uv_ops, "oc_uv", v)

static const char *status(void)
{
	static char page[PAGE_SIZE];
	int n = gpufreq_oc_status_ops.get(page, NULL);

	expect(n > 0 && n < PAGE_SIZE - 1 && page[n - 1] == '\n' && !page[n],
	       "oc_status reads as %d bytes", n);
	return page;
}

/* the voltage of the top row without oc_uv, in uV */
static int own_uv(void)
{
	return __gpufreq_row_volt_locked(0, g_aging_enable, g_gpu_uv_steps) * 10;
}

/*
 * Everything at once: the three tunables set to whatever they accept, at any
 * moment, while the GPU changes rows and goes on and off.
 */
static void random_chip(unsigned int c)
{
	unsigned long sets = 0, refused = 0, commits = 0;
	unsigned int n;

	phone_reset(&chips[c % ARRAY_SIZE(chips)]);
	/* the second round with the aging margin that some device trees ask for */
	sim.dt_aging = c >= ARRAY_SIZE(chips) ? 1 : -1;
	rnd_state = 0xd1b54a32d192ed03ull + c;
	power_count = 0;
	phone_probe();
	expect_table("after probe");
	for (n = 0; n < 60000; n++) {
		unsigned int what = rnd(100);
		int ret;

		if (what < 60) {
			/* the rows next to the top one more often than the others */
			int row = rnd(3) ? (int)rnd(g_gpu.opp_num) : (int)rnd(3);

			ret = commit(row);
			expect(!ret, "commit of row %d returns %d", row, ret);
			commits++;
		} else if (what < 70) {
			gpu_power(true);
		} else if (what < 80) {
			gpu_power(false);
		} else if (what < 87) {
			long khz = rnd(4) ? 1100000 + (long)rnd(900001) : 0;
			long want = khz >= 1101000 ? khz - khz % 1000 : 0;

			ret = set_khz(khz);
			expect(!ret, "oc_khz = %ld returns %d", khz, ret);
			expect(get_param(&gpufreq_oc_khz_ops) == want,
			       "oc_khz reads %ld after %ld was written",
			       get_param(&gpufreq_oc_khz_ops), khz);
			expect(g_gpu.working_table[0].freq == (want ? want : 1100000),
			       "the top row is %u kHz after oc_khz = %ld",
			       g_gpu.working_table[0].freq, khz);
			sets++;
		} else if (what < 94) {
			long uv = rnd(4) ? 780000 + (long)rnd(320001) : 0;
			long want = DIV_ROUND_UP(uv, 6250) * 6250;
			long had = get_param(&gpufreq_oc_uv_ops);
			int own = own_uv();

			ret = set_uv(uv);
			if (want == had) {
				/* what it is already: nothing to refuse */
				expect(!ret, "oc_uv = %ld once more returns %d", uv, ret);
			} else if (uv && want < own) {
				expect(ret == -EINVAL,
				       "oc_uv = %ld, below the %d uV of the row, returns %d", uv, own,
				       ret);
				refused++;
			} else {
				expect(!ret, "oc_uv = %ld returns %d", uv, ret);
				expect(get_param(&gpufreq_oc_uv_ops) == want,
				       "oc_uv reads %ld after %ld was written",
				       get_param(&gpufreq_oc_uv_ops), uv);
				expect((int)g_gpu.working_table[0].volt * 10 == (want > own ? want : own),
				       "the top row has %u0 uV after oc_uv = %ld, its own are %d",
				       g_gpu.working_table[0].volt, uv, own);
				sets++;
			}
		} else {
			int steps = (int)rnd(53) - 20;

			ret = set_steps(steps);
			expect(!ret, "volt_offset_steps = %d returns %d", steps, ret);
			expect(get_param(&gpufreq_uv_steps_ops) == steps,
			       "volt_offset_steps reads %ld after %d was written",
			       get_param(&gpufreq_uv_steps_ops), steps);
			sets++;
		}
		if (!(n % 997))
			status();
	}
	while (power_count)
		gpu_power(false);
	printf("%-7s chip %u%s: %lu commits, %lu settings (%lu refused), up to %u kHz and %d uV\n",
	       scenario, c % (unsigned int)ARRAY_SIZE(chips), sim.dt_aging > 0 ? " aging" : "",
	       commits, sets, refused, sim.max_khz, sim.max_vgpu_uV);
}

static void scenario_random(void)
{
	unsigned int c;

	for (c = 0; c < ARRAY_SIZE(chips) * 2; c++)
		in_child(random_chip, c);
}

/* every frequency that oc_khz accepts, reached from another row and left again */
static void sweep(unsigned int unused)
{
	unsigned int khz, n = 0;
	int ret;

	phone_reset(&chips[1]);
	power_count = 0;
	phone_probe();
	gpu_power(true);
	for (khz = 1101000; khz <= 2000000; khz += 1000) {
		int from = (khz / 1000) % g_gpu.opp_num;

		if ((khz / 1000) & 1) {
			/* set while the GPU is on another row, then go to the top row */
			ret = commit(from);
			expect(!ret, "commit returns %d", ret);
			ret = set_khz(khz);
			expect(!ret, "oc_khz = %u returns %d", khz, ret);
			ret = commit(0);
			expect(!ret, "commit of the top row at %u kHz returns %d", khz, ret);
		} else {
			/* set while the GPU is on the top row */
			ret = commit(0);
			expect(!ret, "commit returns %d", ret);
			ret = set_khz(khz);
			expect(!ret, "oc_khz = %u returns %d", khz, ret);
		}
		expect(near(sim_pll_khz(), khz), "the PLL gives %u kHz for oc_khz = %u",
		       sim_pll_khz(), khz);
		expect(((CON1 >> 24) & 7) == (khz > 1900000 ? POSDIV_POWER_1 : POSDIV_POWER_2),
		       "divider %u at %u kHz", (CON1 >> 24) & 7, khz);
		ret = commit(g_gpu.opp_num - 1 - from);
		expect(!ret, "commit returns %d", ret);
		n++;
	}
	ret = set_khz(0);
	expect(!ret && g_gpu.working_table[0].freq == 1100000, "oc_khz = 0 returns %d", ret);
	gpu_power(false);
	printf("%-7s %u frequencies, each one reached and left, up to %u kHz\n", scenario, n,
	       sim.max_khz);
}

static void scenario_sweep(void)
{
	in_child(sweep, 0);
}

/* what the tunables refuse, and that a refusal changes nothing */
static void limits(unsigned int unused)
{
	struct gpufreq_opp_info table[SIGNED_OPP_GPU_NUM];
	static const struct { int which; const char *text; } bad[] = {
		{ 0, "2000001" }, { 0, "2001000" }, { 0, "4000000" }, { 0, "1099999" },
		{ 0, "1000" }, { 0, "750000" }, { 0, "-1" }, { 0, "" }, { 0, "fast" },
		{ 0, "1200000 kHz" }, { 0, "99999999999" },
		{ 1, "1100001" }, { 1, "1293750" }, { 1, "500000" }, { 1, "1" }, { 1, "-5" },
		{ 1, "1.1" }, { 1, "" },
		{ 2, "33" }, { 2, "-21" }, { 2, "100" }, { 2, "x" }, { 2, "" },
	};
	const struct kernel_param_ops *ops[] = { &gpufreq_oc_khz_ops, &gpufreq_oc_uv_ops,
						 &gpufreq_uv_steps_ops };
	unsigned int i;
	int ret;

	phone_reset(&chips[1]);
	expect(pristine[0].volt == GPUFREQ_OC_SIGNOFF_VOLT && pristine[0].freq == 1100000,
	       "the top row of the table is %u kHz at %u, the limits are for 1100000 at %d",
	       pristine[0].freq, pristine[0].volt, GPUFREQ_OC_SIGNOFF_VOLT);
	expect(GPUFREQ_OC_MAX_VOLT == 110000 && GPUFREQ_OC_MAX_FREQ == 2000000 &&
	       GPUFREQ_UV_MAX_STEPS == 32, "the limits are %d, %d kHz, %d steps",
	       GPUFREQ_OC_MAX_VOLT, GPUFREQ_OC_MAX_FREQ, GPUFREQ_UV_MAX_STEPS);
	power_count = 0;
	phone_probe();
	gpu_power(true);
	set_khz(1300000);
	set_uv(1000000);
	set_steps(-3);
	commit(0);
	memcpy(table, g_gpu.working_table, sizeof(table));
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		u64 hash = trace_hash;

		op("write \"%s\" to tunable %d", bad[i].text, bad[i].which);
		ret = ops[bad[i].which]->set(bad[i].text, NULL);
		expect(ret == -EINVAL || ret == -ERANGE, "\"%s\" for tunable %d returns %d",
		       bad[i].text, bad[i].which, ret);
		expect(!memcmp(table, g_gpu.working_table, sizeof(table)) && hash == trace_hash,
		       "\"%s\" for tunable %d was refused and changed something", bad[i].text,
		       bad[i].which);
		expect(get_param(&gpufreq_oc_khz_ops) == 1300000 &&
		       get_param(&gpufreq_oc_uv_ops) == 1000000 &&
		       get_param(&gpufreq_uv_steps_ops) == -3,
		       "\"%s\" for tunable %d was refused and the tunables read differently",
		       bad[i].text, bad[i].which);
	}

	/*
	 * A limiter that names a frequency gets the slowest row that is at
	 * least as fast. The top of the stock table, which is how the heat
	 * limiter says "no limit", is still the top row.
	 */
	expect(__gpufreq_get_idx_by_fgpu(1100000) == 0 && __gpufreq_get_idx_by_fgpu(1300000) == 0 &&
	       __gpufreq_get_idx_by_fgpu(1500000) == 0 && __gpufreq_get_idx_by_fgpu(1086000) == 1 &&
	       __gpufreq_get_idx_by_fgpu(1087000) == 0 && __gpufreq_get_idx_by_fgpu(390000) == 44,
	       "rows for 1100, 1300, 1500, 1086, 1087 and 390 MHz: %d %d %d %d %d %d",
	       __gpufreq_get_idx_by_fgpu(1100000), __gpufreq_get_idx_by_fgpu(1300000),
	       __gpufreq_get_idx_by_fgpu(1500000), __gpufreq_get_idx_by_fgpu(1086000),
	       __gpufreq_get_idx_by_fgpu(1087000), __gpufreq_get_idx_by_fgpu(390000));
	/* and one that names a power gets the row of the table as it is now */
	expect(g_gpu.working_table[0].power > g_gpu.working_table[1].power &&
	       __gpufreq_get_idx_by_pgpu(g_gpu.working_table[0].power) == 0 &&
	       __gpufreq_get_idx_by_pgpu(g_gpu.working_table[1].power) == 1,
	       "power of the two top rows: %u and %u mW", g_gpu.working_table[0].power,
	       g_gpu.working_table[1].power);

	/* the extremes are accepted, and the rails stop at the limits */
	ret = set_khz(2000000);
	expect(!ret && g_gpu.working_table[0].freq == 2000000, "oc_khz = 2000000 returns %d", ret);
	ret = set_uv(1100000);
	expect(!ret && g_gpu.working_table[0].volt == 110000, "oc_uv = 1100000 returns %d", ret);
	ret = set_steps(32);
	expect(!ret, "volt_offset_steps = 32 returns %d", ret);
	for (i = 1; i < (unsigned int)g_gpu.opp_num; i++)
		expect(g_gpu.working_table[i].volt ==
		       min(g_gpu_base_volt[i] + 20000, (unsigned int)GPUFREQ_OC_MAX_VOLT),
		       "row %u has %u with 32 steps on %u", i, g_gpu.working_table[i].volt,
		       g_gpu_base_volt[i]);
	expect(g_gpu.working_table[0].volt == 110000, "the top row has %u with 32 steps",
	       g_gpu.working_table[0].volt);
	expect(near(sim_pll_khz(), 2000000) && sim_vgpu.uV == 1100000 && sim_vsram.uV == 1100000,
	       "at the limits: %u kHz, Vgpu %d uV, Vsram %d uV", sim_pll_khz(), sim_vgpu.uV,
	       sim_vsram.uV);
	ret = set_steps(-20);
	expect(!ret && sim_vgpu.uV == 1100000, "the top row keeps what oc_uv asks for: %d uV",
	       sim_vgpu.uV);
	commit(44);
	expect(sim_vgpu.uV == 550000, "the lowest row with -20 steps: %d uV", sim_vgpu.uV);

	/* 0 takes each of them back */
	set_khz(0);
	set_uv(0);
	set_steps(0);
	for (i = 0; i < (unsigned int)g_gpu.opp_num; i++)
		expect(g_gpu.working_table[i].volt == g_gpu_base_volt[i] &&
		       g_gpu.working_table[i].freq == pristine[i].freq &&
		       g_gpu.working_table[i].posdiv == pristine[i].posdiv,
		       "row %u is not what it was", i);
	gpu_power(false);
	printf("%-7s %zu values refused without effect, the extremes accepted\n", scenario,
	       ARRAY_SIZE(bad));
}

static void scenario_limits(void)
{
	in_child(limits, 0);
}

/*
 * A top row that is more than 200 mV above the next one: the rows of the
 * table are no stepping stones any more.
 */
static void gap_chip(unsigned int c)
{
	unsigned int n = 0;
	int row, ret;

	phone_reset(&chips[c]);
	power_count = 0;
	phone_probe();
	gpu_power(true);
	ret = set_khz(1400000);
	expect(!ret, "oc_khz returns %d", ret);
	ret = set_uv(1100000);
	expect(!ret, "oc_uv returns %d", ret);
	expect(g_gpu.working_table[0].volt - g_gpu.working_table[1].volt > MAX_BUCK_DIFF,
	       "only %u between the two top rows",
	       g_gpu.working_table[0].volt - g_gpu.working_table[1].volt);
	for (row = g_gpu.opp_num - 1; row >= 1; row--) {
		ret = commit(row);
		expect(!ret, "commit returns %d", ret);
		ret = commit(0);
		expect(!ret, "commit of the top row from row %d returns %d", row, ret);
		n++;
	}
	/* the same with every other row lowered as far as it goes */
	ret = set_steps(-20);
	expect(!ret, "volt_offset_steps returns %d", ret);
	for (row = 1; row < g_gpu.opp_num; row++) {
		ret = commit(row);
		expect(!ret, "commit returns %d", ret);
		ret = commit(0);
		expect(!ret, "commit of the top row from row %d returns %d", row, ret);
		n++;
	}
	gpu_power(false);
	printf("%-7s chip %u: %u times to a top row at 1100 mV and back, the next row %u.%02u mV below\n",
	       scenario, c, n,
	       (g_gpu.working_table[0].volt - g_gpu.working_table[1].volt) / 100,
	       (g_gpu.working_table[0].volt - g_gpu.working_table[1].volt) % 100);
}

static void scenario_gap(void)
{
	unsigned int c;

	for (c = 0; c < ARRAY_SIZE(chips); c++)
		in_child(gap_chip, c);
}

/* a PLL, or the firmware that sets it, which does not go above a frequency */
static void refuse(unsigned int unused)
{
	const char *text;
	int ret;

	phone_reset(&chips[1]);
	power_count = 0;
	phone_probe();
	gpu_power(true);
	/* nothing above 1.3 GHz: a VCO of 2.6 GHz with the divider by 2 */
	sim.fh_max_vco_khz = 2600000;

	/* 1. on the top row: the write fails and nothing has changed */
	commit(0);
	ret = set_khz(1250000);
	expect(!ret, "oc_khz = 1250000 returns %d", ret);
	ret = set_uv(950000);
	expect(!ret, "oc_uv = 950000 returns %d", ret);
	ret = set_khz(1500000);
	expect(ret == -ERANGE, "oc_khz = 1500000 on the top row returns %d", ret);
	expect(sim.fh_refused == 1, "the firmware refused %u times", sim.fh_refused);
	expect(get_param(&gpufreq_oc_khz_ops) == 1250000 && near(sim_pll_khz(), 1250000) &&
	       sim_vgpu.uV == 950000, "after the refusal: oc_khz %ld, %u kHz, %d uV",
	       get_param(&gpufreq_oc_khz_ops), sim_pll_khz(), sim_vgpu.uV);
	text = status();
	expect(strstr(text, "did not take 1500000 kHz"), "oc_status after a refusal:\n%s", text);
	ret = set_khz(1260000);
	expect(!ret && !strstr(status(), "did not take"), "oc_khz = 1260000 returns %d", ret);

	/* 2. on another row: the write is taken, the commit finds out */
	commit(5);
	ret = set_khz(1600000);
	expect(!ret, "oc_khz = 1600000 on row 5 returns %d", ret);
	ret = set_uv(1050000);
	expect(!ret, "oc_uv returns %d", ret);
	ret = commit(0);
	expect(ret, "the commit of a top row that the PLL does not take returns 0");
	expect(g_gpu.cur_oppidx == 5, "the driver is on row %d", g_gpu.cur_oppidx);
	expect_on_row("after the commit that was refused");
	expect(!get_param(&gpufreq_oc_khz_ops) && !get_param(&gpufreq_oc_uv_ops) &&
	       g_gpu.working_table[0].freq == 1100000 &&
	       g_gpu.working_table[0].volt == g_gpu_base_volt[0],
	       "the overclock is still there: oc_khz %ld, oc_uv %ld, top row %u kHz",
	       get_param(&gpufreq_oc_khz_ops), get_param(&gpufreq_oc_uv_ops),
	       g_gpu.working_table[0].freq);
	expect_table("after the commit that was refused");
	text = status();
	expect(strstr(text, "did not take 1600000 kHz"), "oc_status after a refusal:\n%s", text);
	/* the next commit gets the row of the table */
	ret = commit(0);
	expect(!ret && near(sim_pll_khz(), 1100000), "the top row afterwards: %d, %u kHz", ret,
	       sim_pll_khz());

	/* 3. from a row with the divider by 4 to one with the divider by 1: the divider stays */
	commit(44);
	ret = set_khz(1950000);
	expect(!ret, "oc_khz = 1950000 returns %d", ret);
	sim.fh_max_vco_khz = 1900000;
	ret = commit(0);
	expect(ret && g_gpu.cur_oppidx == 44, "commit returns %d, the driver is on row %d", ret,
	       g_gpu.cur_oppidx);
	expect_on_row("after the commit that was refused");
	expect(sim.max_khz <= 1260002, "the PLL gave %u kHz on the way", sim.max_khz);
	sim.fh_max_vco_khz = 0;
	ret = commit(0);
	expect(!ret, "commit returns %d", ret);

	/*
	 * 4. a debug node left the GPU between the rows, and the row above is
	 * one that the PLL does not take: the first commit still gets it home
	 */
	commit(9);
	sim.fh_max_vco_khz = 2600000;
	ret = set_khz(1700000);
	expect(!ret, "oc_khz = 1700000 on row 9 returns %d", ret);
	ret = fix_point(1250000, 100000);
	expect(!ret && near(sim_pll_khz(), 1250000), "fixing 1250000 kHz returns %d", ret);
	op("release");
	__gpufreq_fix_custom_freq_volt_gpu(0, 0);
	ret = commit(5);
	expect(!ret && !sim.custom, "the commit after the release returns %d", ret);
	expect(!get_param(&gpufreq_oc_khz_ops) && g_gpu.working_table[0].freq == 1100000 &&
	       strstr(status(), "did not take 1700000 kHz"),
	       "after the commit: oc_khz %ld, top row %u kHz\n%s", get_param(&gpufreq_oc_khz_ops),
	       g_gpu.working_table[0].freq, status());
	ret = commit(0);
	expect(!ret && near(sim_pll_khz(), 1100000), "the top row afterwards: %d, %u kHz", ret,
	       sim_pll_khz());

	/* 5. a firmware that goes as far as it wants to and stops there */
	sim.fh_clamp = true;
	commit(3);
	ret = set_khz(1500000);
	expect(!ret, "oc_khz = 1500000 on row 3 returns %d", ret);
	ret = commit(0);
	expect(ret && g_gpu.cur_oppidx == 3, "commit returns %d, the driver is on row %d", ret,
	       g_gpu.cur_oppidx);
	expect_on_row("after the commit that the firmware cut short");
	expect(!get_param(&gpufreq_oc_khz_ops) && strstr(status(), "did not take 1500000 kHz"),
	       "after the commit: oc_khz %ld\n%s", get_param(&gpufreq_oc_khz_ops), status());
	/* the same from a row with another divider, and on the top row itself */
	commit(40);
	ret = set_khz(1400000);
	expect(!ret, "oc_khz = 1400000 on row 40 returns %d", ret);
	ret = commit(0);
	expect(ret && g_gpu.cur_oppidx == 40, "commit returns %d, the driver is on row %d", ret,
	       g_gpu.cur_oppidx);
	expect_on_row("after the commit that the firmware cut short");
	ret = commit(0);
	expect(!ret && near(sim_pll_khz(), 1100000), "the top row afterwards: %d, %u kHz", ret,
	       sim_pll_khz());
	ret = set_khz(1450000);
	expect(ret == -ERANGE && near(sim_pll_khz(), 1100000) && !get_param(&gpufreq_oc_khz_ops),
	       "oc_khz = 1450000 on the top row returns %d, %u kHz", ret, sim_pll_khz());
	expect_on_row("after the write that the firmware cut short");
	expect(sim.max_khz <= 1300002, "the PLL gave %u kHz on the way", sim.max_khz);
	gpu_power(false);
	printf("%-7s a PLL that stays where it is costs the overclock and nothing else\n",
	       scenario);
}

/*
 * Only the overclocked row is forgiven. A PLL that is not where a row of the
 * table wants it stops the kernel, as it always did.
 */
static void fatal(unsigned int unused)
{
	int ret;

	phone_reset(&chips[1]);
	power_count = 0;
	phone_probe();
	gpu_power(true);
	commit(40);
	ret = set_khz(1300000);
	expect(!ret, "oc_khz returns %d", ret);
	/* row 1 has a VCO of 2172 MHz */
	sim.fh_max_vco_khz = 2000000;
	bug_expected = "a PLL that misses a row of the table stops the kernel, as before";
	commit(1);
	bug_expected = NULL;
	fail("the PLL is at %u kHz for a row of 1086000 kHz and the driver carries on",
	     sim_pll_khz());
}

static void scenario_refuse(void)
{
	in_child(refuse, 0);
	in_child(fatal, 0);
}

/* tunables given when the module is loaded */
static void early(unsigned int second)
{
	int ret;

	if (second == 2) {
		/* the overclock alone, as the first thing the driver hears of */
		phone_reset(&chips[3]);
		power_count = 0;
		op("parameters of the module");
		gpufreq_oc_khz_ops.set("1500000", NULL);
		gpufreq_oc_uv_ops.set("1050000", NULL);
		phone_probe();
		expect_table("after probe");
		expect_on_row("after probe");
		expect(g_gpu.working_table[0].freq == 1500000 &&
		       g_gpu.working_table[0].volt == 105000 &&
		       g_gpu.working_table[0].posdiv == POSDIV_POWER_2 &&
		       g_gpu.working_table[1].volt == g_gpu_base_volt[1],
		       "after probe: top row %u kHz at %u, row 1 at %u", g_gpu.working_table[0].freq,
		       g_gpu.working_table[0].volt, g_gpu.working_table[1].volt);
		gpu_power(true);
		ret = commit(0);
		expect(!ret && near(sim_pll_khz(), 1500000) && sim_vgpu.uV == 1050000,
		       "the top row: %d, %u kHz, %d uV", ret, sim_pll_khz(), sim_vgpu.uV);
		gpu_power(false);
		return;
	}
	if (second) {
		/* a frequency or a voltage below what the top row has is none */
		phone_reset(&chips[0]);
		power_count = 0;
		op("parameters of the module");
		gpufreq_oc_khz_ops.set("1000000", NULL);
		gpufreq_oc_uv_ops.set("800000", NULL);
		phone_probe();
		expect(!get_param(&gpufreq_oc_khz_ops) && g_gpu.working_table[0].freq == 1100000 &&
		       g_gpu.working_table[0].volt == 90000,
		       "after probe: oc_khz %ld, top row %u kHz at %u",
		       get_param(&gpufreq_oc_khz_ops), g_gpu.working_table[0].freq,
		       g_gpu.working_table[0].volt);
		expect_table("after probe");
		expect_on_row("after probe");
		return;
	}

	phone_reset(&chips[2]);
	power_count = 0;
	op("parameters of the module");
	ret = gpufreq_oc_khz_ops.set("1350500", NULL);
	expect(!ret, "oc_khz before probe returns %d", ret);
	ret = gpufreq_oc_uv_ops.set("1012000", NULL);
	expect(!ret, "oc_uv before probe returns %d", ret);
	ret = gpufreq_uv_steps_ops.set("-4", NULL);
	expect(!ret, "volt_offset_steps before probe returns %d", ret);
	/* out of range: the module has to load all the same, without them */
	ret = gpufreq_oc_khz_ops.set("2500000", NULL);
	expect(!ret && g_gpu_oc_khz == 1350000, "oc_khz = 2500000 before probe: %d, %u", ret,
	       g_gpu_oc_khz);
	ret = gpufreq_oc_uv_ops.set("1200000", NULL);
	expect(!ret && g_gpu_oc_volt == 101250, "oc_uv = 1200000 before probe: %d, %u", ret,
	       g_gpu_oc_volt);
	ret = gpufreq_uv_steps_ops.set("40", NULL);
	expect(!ret && g_gpu_uv_steps == -4, "volt_offset_steps = 40 before probe: %d, %d", ret,
	       g_gpu_uv_steps);
	expect(!trace_len, "the hardware was touched before probe");
	phone_probe();
	expect_table("after probe");
	expect_on_row("after probe");
	expect(g_gpu.working_table[0].freq == 1350000 && g_gpu.working_table[0].volt == 101250 &&
	       g_gpu.working_table[1].volt == g_gpu_base_volt[1] - 4 * PMIC_STEP,
	       "after probe: top row %u kHz at %u, row 1 at %u", g_gpu.working_table[0].freq,
	       g_gpu.working_table[0].volt, g_gpu.working_table[1].volt);
	gpu_power(true);
	ret = commit(0);
	expect(!ret && near(sim_pll_khz(), 1350000) && sim_vgpu.uV == 1012500,
	       "the top row: %d, %u kHz, %d uV", ret, sim_pll_khz(), sim_vgpu.uV);
	commit(30);
	gpu_power(false);
	printf("%-7s values given at load time are in the table from the start\n", scenario);
}

static void scenario_early(void)
{
	in_child(early, 2);
	in_child(early, 1);
	in_child(early, 0);
}

/* while a debug node of the driver holds the GPU, and after it lets go */
static void busy(unsigned int unused)
{
	int ret;

	phone_reset(&chips[1]);
	power_count = 0;
	phone_probe();
	gpu_power(true);
	op("fix row 3");
	ret = __gpufreq_fix_target_oppidx_gpu(3);
	expect(!ret, "fixing row 3 returns %d", ret);
	ret = set_khz(1300000);
	expect(ret == -EBUSY, "oc_khz while a row is fixed returns %d", ret);
	ret = set_uv(1000000);
	expect(ret == -EBUSY, "oc_uv while a row is fixed returns %d", ret);
	ret = set_steps(5);
	expect(ret == -EBUSY, "volt_offset_steps while a row is fixed returns %d", ret);
	expect(!get_param(&gpufreq_oc_khz_ops) && !get_param(&gpufreq_oc_uv_ops) &&
	       !get_param(&gpufreq_uv_steps_ops), "the tunables changed while a row was fixed");
	/* what is in effect already is no change, and nothing to refuse */
	ret = set_khz(0);
	expect(!ret, "oc_khz = 0 once more returns %d", ret);
	ret = set_khz(1100000);
	expect(!ret, "oc_khz = 1100000, the frequency of the row, returns %d", ret);
	ret = set_khz(1100999);
	expect(!ret, "oc_khz = 1100999, the frequency of the row, returns %d", ret);
	ret = set_uv(0);
	expect(!ret, "oc_uv = 0 once more returns %d", ret);
	ret = set_steps(0);
	expect(!ret, "volt_offset_steps = 0 once more returns %d", ret);
	op("release");
	__gpufreq_fix_target_oppidx_gpu(-1);

	/* a fixed frequency and voltage leave the GPU off every row */
	ret = fix_point(1000000, 100000);
	expect(!ret, "fixing a frequency returns %d", ret);
	ret = set_khz(1300000);
	expect(ret == -EBUSY, "oc_khz while a frequency is fixed returns %d", ret);
	op("release");
	__gpufreq_fix_custom_freq_volt_gpu(0, 0);
	ret = set_khz(1300000);
	expect(!ret && !sim.custom, "oc_khz after the release returns %d", ret);
	expect_on_row("after the first write that follows a fixed frequency");
	ret = commit(0);
	expect(!ret && near(sim_pll_khz(), 1300000), "commit returns %d, %u kHz", ret,
	       sim_pll_khz());
	gpu_power(false);
	printf("%-7s refused while a debug node holds the GPU, in order again after it\n",
	       scenario);
}

static void scenario_busy(void)
{
	in_child(busy, 0);
}

/* can the PLL be set to exactly this frequency: the arithmetic of the driver, done here */
static bool pll_exact(unsigned int khz)
{
	unsigned int posdiv = 0, pcw, back;
	int i;

	/* the divider of the row below, and below the last row the one by 8 */
	for (i = 0; i < (int)SIGNED_OPP_GPU_NUM; i++) {
		if (pristine[i].freq <= khz) {
			posdiv = pristine[i].posdiv;
			break;
		}
	}
	if (i == (int)SIGNED_OPP_GPU_NUM)
		posdiv = POSDIV_POWER_8;
	if (khz < 375000 || (khz << posdiv) < 1500000 || (khz << posdiv) > 3800000)
		return false;
	pcw = (((khz / 100 * (1u << posdiv)) << 14) / 26 + 5) / 10;
	back = (((pcw * 10 + 5) * 26) >> 14) / (1u << posdiv) * 100;
	return back == khz;
}

/*
 * The two debug nodes of the driver between everything else. Whatever is
 * written to them, the rules of the rails hold, and the GPU is back on a row
 * with the first commit after it.
 */
static void node_chip(unsigned int c)
{
	unsigned long fixed = 0, refused = 0, healed = 0;
	unsigned int n;

	phone_reset(&chips[c]);
	rnd_state = 0x8a5cd789635d2dffull + c;
	power_count = 0;
	phone_probe();
	for (n = 0; n < 60000; n++) {
		unsigned int what = rnd(100);
		bool held = g_dvfs_state & DVFS_DEBUG_KEEP;
		int ret;

		if (what < 35) {
			bool was_off_row = sim.custom;

			ret = commit(rnd(g_gpu.opp_num));
			expect(!ret, "commit returns %d", ret);
			healed += was_off_row && !sim.custom;
		} else if (what < 45) {
			gpu_power(true);
		} else if (what < 55) {
			gpu_power(false);
		} else if (what < 63) {
			int row = (int)rnd(g_gpu.opp_num + 1) - 1;

			op("fix row %d", row);
			ret = __gpufreq_fix_target_oppidx_gpu(row);
			expect(!ret, "fixing row %d returns %d", row, ret);
			if (row >= 0) {
				expect(g_gpu.cur_oppidx == row, "row %d was fixed, the driver is on row %d",
				       row, g_gpu.cur_oppidx);
				expect_on_row("after a row was fixed");
				sim.custom = false;
			}
		} else if (what < 85) {
			unsigned int khz = rnd(3) ? node_khz[rnd(ARRAY_SIZE(node_khz))] :
					   rnd(2) ? 150000 + rnd(1900) * 1000 : 150000 + rnd(1900000);
			unsigned int volt = rnd(8) ? 50000 + rnd(128) * PMIC_STEP : 50000 + rnd(80000);
			bool valid = khz >= 187500 && khz <= 1900000 && pll_exact(khz) &&
				     volt >= 55000 && volt <= 110000 && !(volt % PMIC_STEP);
			unsigned int pll = sim_pll_khz();
			int vgpu = sim_vgpu.uV, vsram = sim_vsram.uV;
			bool was = sim.custom;

			ret = fix_point(khz, volt);
			if (valid) {
				expect(!ret, "fixing %u kHz at %u returns %d", khz, volt, ret);
				expect(near(sim_pll_khz(), khz) && sim_vgpu.uV == (int)volt * 10 &&
				       sim_vsram.uV == (int)__gpufreq_get_vsram_by_vgpu(volt) * 10,
				       "%u kHz at %u was fixed: %u kHz, Vgpu %d uV, Vsram %d uV", khz,
				       volt, sim_pll_khz(), sim_vgpu.uV, sim_vsram.uV);
				fixed++;
			} else {
				expect(ret == -EINVAL, "fixing %u kHz at %u returns %d", khz, volt, ret);
				expect(sim_pll_khz() == pll && sim_vgpu.uV == vgpu && sim_vsram.uV == vsram,
				       "%u kHz at %u was refused and changed something", khz, volt);
				sim.custom = was;
				refused++;
			}
		} else if (what < 90) {
			op("release");
			ret = __gpufreq_fix_custom_freq_volt_gpu(0, 0);
			expect(!ret, "the release returns %d", ret);
		} else {
			long khz = rnd(4) ? 1100000 + (long)rnd(900001) : 0;
			long uv = rnd(4) ? 780000 + (long)rnd(320001) : 0;
			int steps = (int)rnd(53) - 20;
			bool same;

			switch (rnd(3)) {
			case 0:
				same = get_param(&gpufreq_oc_khz_ops) ==
				       (khz >= 1101000 ? khz - khz % 1000 : 0);
				ret = set_khz(khz);
				break;
			case 1:
				same = get_param(&gpufreq_oc_uv_ops) == DIV_ROUND_UP(uv, 6250) * 6250;
				ret = set_uv(uv);
				/* below the voltage of the row */
				if (ret == -EINVAL && !held)
					ret = 0;
				break;
			default:
				same = get_param(&gpufreq_uv_steps_ops) == steps;
				ret = set_steps(steps);
				break;
			}
			/* a value that is in effect already is not refused */
			expect(ret == (held && !same ? -EBUSY : 0),
			       "a tunable returns %d while the GPU is %s", ret, held ? "held" : "free");
		}
	}
	while (power_count)
		gpu_power(false);
	printf("%-7s chip %u: %lu frequencies fixed, %lu refused, %lu times back on a row by a commit\n",
	       scenario, c, fixed, refused, healed);
}

static void scenario_node(void)
{
	unsigned int c;

	for (c = 0; c < ARRAY_SIZE(chips); c++)
		in_child(node_chip, c);
}

/* oc_status: the rows, and the time on the top one */
static void status_text(unsigned int unused)
{
	unsigned long long on = 0, top = 0;
	unsigned int count = 0;
	const char *text, *line;
	int ret;

	phone_reset(&chips[1]);
	power_count = 0;
	phone_probe();
	text = status();
	expect(strstr(text, "top row: 1100000 kHz, 856.25 mV (without oc_khz and oc_uv: 1100000 kHz, 856.25 mV)\n") &&
	       strstr(text, "accepted: oc_khz 1100000 to 2000000, oc_uv 856250 to 1100000\n") &&
	       strstr(text, "now: row 32, 700000 kHz, 662.50 mV, GPU off\n") &&
	       strstr(text, "highest row allowed: 0 (no limit)\n"),
	       "oc_status after probe:\n%s", text);

	ret = set_khz(1234000);
	expect(!ret, "oc_khz returns %d", ret);
	ret = set_uv(987000);
	expect(!ret, "oc_uv returns %d", ret);
	gpu_power(true);
	commit(7);
	sim.now_ns += 3000 * 1000000ll;
	commit(0);
	sim.now_ns += 2000 * 1000000ll;
	commit(1);
	sim.now_ns += 500 * 1000000ll;
	commit(0);
	sim.now_ns += 1500 * 1000000ll;
	gpu_power(false);
	sim.now_ns += 60000 * 1000000ll;
	sim.ppm_ceiling = 9;
	sim.ppm_limiter = LIMIT_THERMAL_AP;
	text = status();
	if (verbose)
		printf("%s", text);
	line = strstr(text, "since the last change: ");
	expect(strstr(text, "top row: 1234000 kHz, 987.50 mV (without oc_khz and oc_uv: 1100000 kHz, 856.25 mV)\n") &&
	       strstr(text, "now: row 0, 1234000 kHz, 987.50 mV, GPU off\n") &&
	       strstr(text, "highest row allowed: 9 (THERMAL_AP)\n") && line &&
	       sscanf(line, "since the last change: GPU on %llu ms, on the top row %llu ms, went there %u times",
		      &on, &top, &count) == 3,
	       "oc_status:\n%s", text);
	/* 7 s with the GPU on, 3.5 s of them on the top row, and what the changes themselves took */
	expect(on >= 7000 && on <= 7005 && top >= 3500 && top <= 3502 && count == 2,
	       "oc_status counts %llu ms on, %llu ms on the top row, %u times", on, top, count);

	/* a change starts the count again */
	ret = set_uv(990000);
	expect(!ret, "oc_uv returns %d", ret);
	text = status();
	expect(strstr(text, "GPU on 0 ms, on the top row 0 ms, went there 0 times\n"),
	       "oc_status after a change:\n%s", text);
	printf("%-7s oc_status has the rows and counts the time on the top one\n", scenario);
}

static void scenario_status(void)
{
	in_child(status_text, 0);
}

/* a device tree that hands the GPU clock to the GPUEB firmware */
static void gpueb(unsigned int unused)
{
	int ret;

	phone_reset(&chips[1]);
	sim.dt_gpueb = 1;
	power_count = 0;
	phone_probe();
	ret = set_khz(1300000);
	expect(ret == -EOPNOTSUPP, "oc_khz returns %d", ret);
	ret = set_uv(1000000);
	expect(ret == -EOPNOTSUPP, "oc_uv returns %d", ret);
	ret = set_steps(-5);
	expect(ret == -EOPNOTSUPP, "volt_offset_steps returns %d", ret);
	expect(strstr(status(), "no OPP table"), "oc_status: %s", status());
	expect(!trace_len, "the driver wrote to the hardware %lu times", trace_len);
	printf("%-7s nothing is touched where the firmware sets the clock\n", scenario);
}

static void scenario_gpueb(void)
{
	in_child(gpueb, 0);
}

#endif /* BASELINE */

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} all[] = {
		{ "trace", scenario_trace },
		{ "debug", scenario_trace_debug },
#ifndef BASELINE
		{ "random", scenario_random },
		{ "sweep", scenario_sweep },
		{ "limits", scenario_limits },
		{ "gap", scenario_gap },
		{ "refuse", scenario_refuse },
		{ "early", scenario_early },
		{ "busy", scenario_busy },
		{ "node", scenario_node },
		{ "status", scenario_status },
		{ "gpueb", scenario_gpueb },
#endif
	};
	unsigned int i;

	if (argc < 2) {
		for (i = 0; i < ARRAY_SIZE(all); i++)
			printf("%s\n", all[i].name);
		return 0;
	}
	for (i = 2; i < (unsigned int)argc; i++)
		verbose += !strcmp(argv[i], "verbose") ? 1 : !strcmp(argv[i], "trace") ? 2 : 0;
	for (i = 0; i < ARRAY_SIZE(all); i++) {
		if (strcmp(argv[1], all[i].name))
			continue;
		scenario = all[i].name;
		all[i].run();
		return 0;
	}
	fprintf(stderr, "no scenario \"%s\"\n", argv[1]);
	return 2;
}
