/* SPDX-License-Identifier: GPL-2.0 */
/*
 * User-space stand-ins for the kernel interfaces that
 * kernel-5.10/drivers/gpu/mediatek/gpufreq/v2/gpufreq_mt6789.c uses.
 * See run.sh.
 */
#ifndef GPUFREQ_OC_MOCK_H
#define GPUFREQ_OC_MOCK_H

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef s64 ktime_t;

#define __init
#define __exit
#define __iomem
#define PAGE_SIZE 4096
#define BIT(n) (1UL << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define likely(x) (x)
#define unlikely(x) (x)
#define GFP_KERNEL 0
#define THIS_MODULE NULL
#define EXPORT_SYMBOL(x)
#define MODULE_DEVICE_TABLE(type, name)
#define MODULE_DESCRIPTION(x)
#define MODULE_LICENSE(x)
#define MODULE_PARM_DESC(name, text)
#define module_init(fn)
#define module_exit(fn)
#define min(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define PTR_ERR(p) ((long)(p))

/*
 * IS_ENABLED(CONFIG_X) becomes MOCK_CONFIG_X, and a name that is not defined
 * counts as 0 in #if. The options that decide how the clock and the voltage
 * are set are as the phone has them; the others only reach code that the test
 * does not run.
 */
#define IS_ENABLED(option) MOCK_##option
#define MOCK_CONFIG_COMMON_CLK_MTK_FREQ_HOPPING 1
#define MOCK_CONFIG_COMMON_CLK_MT6789 1
#define MOCK_CONFIG_THERMAL 1

/* messages */
void mock_printk(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define pr_err(fmt, ...) mock_printk(fmt, ##__VA_ARGS__)
#define pr_info(fmt, ...) mock_printk(fmt, ##__VA_ARGS__)
#define pr_debug(fmt, ...) mock_printk(fmt, ##__VA_ARGS__)

/* BUG_ON() ends the run: on the phone it is a kernel panic */
void mock_bug(const char *func, int line) __attribute__((noreturn));
#define BUG_ON(cond) do { if (cond) mock_bug(__func__, __LINE__); } while (0)

/* locks: a lock taken twice, or released without being held, ends the run */
struct mutex { int held; };
#define DEFINE_MUTEX(n) struct mutex n
void mock_lock_misuse(const char *what) __attribute__((noreturn));
static inline void mutex_lock(struct mutex *m)
{
	if (m->held)
		mock_lock_misuse("mutex_lock() on a mutex that is held");
	m->held = 1;
}
static inline void mutex_unlock(struct mutex *m)
{
	if (!m->held)
		mock_lock_misuse("mutex_unlock() on a mutex that is not held");
	m->held = 0;
}

/* memory */
static inline void *kcalloc(size_t n, size_t size, int gfp) { return calloc(n, size); }
static inline void *kzalloc(size_t size, int gfp) { return calloc(1, size); }
static inline void kfree(const void *p) { free((void *)p); }

/* time: a simulated clock that only delays move */
void udelay(unsigned long us);
ktime_t ktime_get(void);
static inline s64 ktime_to_ns(ktime_t t) { return t; }
static inline s64 ktime_to_ms(ktime_t t) { return t / 1000000; }
static inline ktime_t ktime_sub(ktime_t a, ktime_t b) { return a - b; }
static inline u64 div_u64(u64 a, u32 b) { return a / b; }
#define NSEC_PER_MSEC 1000000L

/* registers: test.c keeps them and reacts to what is written */
u32 mock_readl(const void *addr);
void mock_writel(u32 val, void *addr);
#define readl(addr) mock_readl(addr)
#define writel(val, addr) mock_writel(val, addr)
static inline void iounmap(void *addr) { }

/* the PMIC */
struct regulator;
struct device;
int regulator_set_voltage(struct regulator *reg, int min_uV, int max_uV);
int regulator_get_voltage(struct regulator *reg);
int regulator_is_enabled(struct regulator *reg);
int regulator_enable(struct regulator *reg);
int regulator_disable(struct regulator *reg);
struct regulator *regulator_get_optional(struct device *dev, const char *id);

/* clocks: the framework is not part of the test */
struct clk;
static inline int clk_prepare_enable(struct clk *clk) { return 0; }
static inline void clk_disable_unprepare(struct clk *clk) { }
static inline int clk_set_parent(struct clk *clk, struct clk *parent) { return 0; }
static inline struct clk *devm_clk_get(struct device *dev, const char *id) { return NULL; }

/* frequency hopping (clk-mtk.h) and the frequency meter (clk-fmeter.h) */
extern bool (*mtk_fh_set_rate)(const char *name, unsigned long dds, int postdiv);
#define FM_MFGPLL_CK 0
unsigned int mt_get_abist_freq(unsigned int id);

/* thermal */
struct thermal_zone_device;
static inline struct thermal_zone_device *thermal_zone_get_zone_by_name(const char *name)
{
	return (struct thermal_zone_device *)(long)-ENODEV;
}
static inline int thermal_zone_get_temp(struct thermal_zone_device *tz, int *temp)
{
	return -ENODEV;
}

/* device tree and platform device: test.c hands out its own registers */
struct device_node;
struct device { struct device_node *of_node; };
struct platform_device { struct device dev; };
struct resource { u64 start; u64 end; };
#define IORESOURCE_MEM 0
struct of_device_id { const char *compatible; };
struct platform_driver {
	int (*probe)(struct platform_device *pdev);
	int (*remove)(struct platform_device *pdev);
	struct {
		const char *name;
		void *owner;
		const struct of_device_id *of_match_table;
	} driver;
};
static inline int platform_driver_register(struct platform_driver *drv) { return 0; }
static inline void platform_driver_unregister(struct platform_driver *drv) { }
struct device_node *of_find_compatible_node(void *from, void *type, const char *name);
void *of_iomap(struct device_node *node, int idx);
static inline void of_node_put(struct device_node *node) { }
int of_property_read_u32(const struct device_node *node, const char *name, u32 *out);
struct resource *platform_get_resource_byname(struct platform_device *pdev, unsigned int type,
					      const char *name);
static inline u64 resource_size(const struct resource *res) { return res->end - res->start + 1; }
void *devm_ioremap(struct device *dev, u64 start, u64 size);

/* module parameters: test.c calls the functions of the driver itself */
struct kernel_param;
struct kernel_param_ops {
	int (*set)(const char *val, const struct kernel_param *kp);
	int (*get)(char *buffer, const struct kernel_param *kp);
};
#define module_param_cb(name, ops, arg, perm)
int kstrtoint(const char *s, unsigned int base, int *res);
int kstrtouint(const char *s, unsigned int base, unsigned int *res);
int scnprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void get_random_bytes(void *buf, int nbytes);

/* the rest of the module and its neighbours: gpufreq_v2.c, mtk_gpu_utility.h */
bool mtk_notify_gpu_freq_change(u32 clk_idx, u32 gpufreq);

#endif /* GPUFREQ_OC_MOCK_H */
