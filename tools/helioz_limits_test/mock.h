/* SPDX-License-Identifier: GPL-2.0 */
/*
 * User-space stand-ins for the kernel interfaces that
 * kernel-5.10/drivers/cpufreq/helioz_limits.c uses. See run.sh.
 */
#ifndef HL_MOCK_H
#define HL_MOCK_H

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int32_t s32;

#define __init
#define __iomem
#define __read_mostly
#define PAGE_SIZE 4096
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define min_t(t, a, b) ({ t _a = (a); t _b = (b); _a < _b ? _a : _b; })
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define IS_ERR_OR_NULL(p) (!(p) || (unsigned long)(p) >= (unsigned long)-4095)
#define ERR_PTR(e) ((void *)(long)(e))

/* IS_ENABLED() as include/linux/kconfig.h has it: 0 for a macro that is not defined */
#define __ARG_PLACEHOLDER_1 0,
#define __take_second_arg(__ignored, val, ...) val
#define ____is_defined(arg1_or_junk) __take_second_arg(arg1_or_junk 1, 0)
#define ___is_defined(val) ____is_defined(__ARG_PLACEHOLDER_##val)
#define __is_defined(x) ___is_defined(x)
#define IS_ENABLED(option) __is_defined(option)

/* time: moved by the test */
#define HZ 250
extern unsigned long mock_jiffies;
#define jiffies mock_jiffies
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
static inline unsigned int jiffies_to_msecs(unsigned long j) { return j * (1000 / HZ); }

extern int log_on;
#define pr_info(fmt, ...) do { if (log_on) printf("  [kmsg] " pr_fmt(fmt), ##__VA_ARGS__); } while (0)
#define pr_warn pr_info
#define pr_info_ratelimited pr_info

int scnprintf(char *buf, size_t size, const char *fmt, ...);
int kstrtouint(const char *s, unsigned int base, unsigned int *res);
int kstrtobool(const char *s, bool *res);

/* locks: catch a lock taken twice or released without being held */
struct mutex { int held; };
#define DEFINE_MUTEX(n) struct mutex n
static inline void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static inline void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }
struct rw_semaphore { int held; };
static inline void down_write(struct rw_semaphore *s) { assert(!s->held); s->held = 1; }
static inline void up_write(struct rw_semaphore *s) { assert(s->held); s->held = 0; }

/* cpumask: 8 CPUs */
struct cpumask { unsigned long bits; };
#define nr_cpu_ids 8
extern struct cpumask mock_online, mock_possible;
#define cpu_online_mask (&mock_online)
#define cpumask_pr_args(m) nr_cpu_ids, (m)
static inline void cpumask_clear(struct cpumask *m) { m->bits = 0; }
static inline bool cpumask_test_cpu(unsigned int cpu, const struct cpumask *m) { return m->bits >> cpu & 1; }
static inline void cpumask_or(struct cpumask *d, const struct cpumask *a, const struct cpumask *b) { d->bits = a->bits | b->bits; }
static inline unsigned int cpumask_first(const struct cpumask *m) { return m->bits ? __builtin_ctzl(m->bits) : nr_cpu_ids; }
#define for_each_cpu_of(cpu, m) for ((cpu) = 0; (cpu) < nr_cpu_ids; (cpu)++) if (cpumask_test_cpu(cpu, m))
#define for_each_online_cpu(cpu) for_each_cpu_of(cpu, &mock_online)
#define for_each_possible_cpu(cpu) for_each_cpu_of(cpu, &mock_possible)

/* notifiers and work: the test says when they run */
struct notifier_block {
	int (*notifier_call)(struct notifier_block *nb, unsigned long event, void *data);
};
#define NOTIFY_OK 1

struct work_struct { void (*fn)(struct work_struct *w); int pending; };
#define DECLARE_WORK(n, f) struct work_struct n = { .fn = f }
bool schedule_work(struct work_struct *w);
struct delayed_work { struct work_struct work; unsigned long due; };
#define DECLARE_DELAYED_WORK(n, f) struct delayed_work n = { .work = { .fn = f } }
struct workqueue_struct;
extern struct workqueue_struct *system_freezable_power_efficient_wq;
bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay);
bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay);
bool cancel_delayed_work(struct delayed_work *dw);

/* frequency limits and cpufreq */
enum freq_qos_req_type { FREQ_QOS_MIN = 1, FREQ_QOS_MAX };
#define FREQ_QOS_MAX_DEFAULT_VALUE INT_MAX
struct freq_constraints { s32 max; };
s32 freq_qos_read_value(struct freq_constraints *qos, enum freq_qos_req_type type);

#define CPUFREQ_CREATE_POLICY 0
#define CPUFREQ_POLICY_NOTIFIER 1
struct cpufreq_cpuinfo { unsigned int max_freq; };
struct cpufreq_policy {
	struct cpumask *related_cpus;
	unsigned int cpu;
	struct cpufreq_cpuinfo cpuinfo;
	unsigned int max;
	struct freq_constraints constraints;
	struct rw_semaphore rwsem;
};
struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu);
void cpufreq_cpu_put(struct cpufreq_policy *policy);
void refresh_frequency_limits(struct cpufreq_policy *policy);
int cpufreq_register_notifier(struct notifier_block *nb, unsigned int list);

/* thermal zones */
enum thermal_trip_type { THERMAL_TRIP_ACTIVE, THERMAL_TRIP_PASSIVE, THERMAL_TRIP_HOT, THERMAL_TRIP_CRITICAL };
struct thermal_zone_device;
struct thermal_zone_device_ops {
	int (*get_trip_type)(struct thermal_zone_device *tz, int trip, enum thermal_trip_type *type);
	int (*get_trip_temp)(struct thermal_zone_device *tz, int trip, int *temp);
	int (*set_trip_temp)(struct thermal_zone_device *tz, int trip, int temp);
};
struct thermal_zone_device { int trips; struct thermal_zone_device_ops *ops; };
struct thermal_zone_device *thermal_zone_get_zone_by_name(const char *name);
enum thermal_notify_event { THERMAL_EVENT_UNSPECIFIED };
void thermal_zone_device_update(struct thermal_zone_device *tz, enum thermal_notify_event event);

/* memory mapped registers and the device tree */
u32 readl(const void *addr);
void writel(u32 val, void *addr);
void *ioremap(unsigned long phys, unsigned long size);
struct device_node { int id; };
struct resource { unsigned long start, end; };
static inline unsigned long resource_size(const struct resource *r) { return r->end - r->start + 1; }
struct device_node *of_find_compatible_node(struct device_node *from, const char *type, const char *compat);
int of_address_to_resource(struct device_node *np, int index, struct resource *res);
void of_node_put(struct device_node *np);

/* module parameters: kept as objects the test can call */
struct kernel_param;
struct kernel_param_ops {
	int (*set)(const char *val, const struct kernel_param *kp);
	int (*get)(char *buf, const struct kernel_param *kp);
};
struct kernel_param { const struct kernel_param_ops *ops; void *arg; };
#define module_param_cb(name, o, a, perm) \
	static const struct kernel_param param_##name = { .ops = (o), .arg = (a) }
#define late_initcall(fn) static int (*const initcall_##fn)(void) = fn

#endif
