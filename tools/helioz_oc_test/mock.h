/* SPDX-License-Identifier: GPL-2.0 */
/*
 * User-space stand-ins for the kernel interfaces that
 * kernel-5.10/drivers/cpufreq/helioz_cpu_oc.c uses. See run.sh.
 */
#ifndef OC_MOCK_H
#define OC_MOCK_H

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

typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;

#define __init
#define __iomem
#define PAGE_SIZE 4096
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define GENMASK(h, l) (((~0UL) << (l)) & (~0UL >> (63 - (h))))
#define FIELD_GET(mask, val) (((val) & (mask)) >> __builtin_ctzl(mask))
#define FIELD_PREP(mask, val) (((unsigned long)(val) << __builtin_ctzl(mask)) & (mask))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define cmpxchg(ptr, o, n) ({ __typeof__(*(ptr)) __o = *(ptr); if (__o == (o)) *(ptr) = (n); __o; })
#define min(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define min_t(t, a, b) ({ t _a = (a); t _b = (b); _a < _b ? _a : _b; })
#define clamp_t(t, v, lo, hi) ({ t _v = (v); t _lo = (lo); t _hi = (hi); _v < _lo ? _lo : _v > _hi ? _hi : _v; })
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define ERR_PTR(e) ((void *)(long)(e))
#define U32_MAX 0xffffffffu
#define noinline __attribute__((noinline))
#define module_param_named(name, var, type, perm)
static inline u64 div_u64(u64 a, u32 b) { return a / b; }
static inline u64 div64_u64(u64 a, u64 b) { return a / b; }

/* time: a simulated clock, moved by sleeps and by the work the CPUs do */
#define HZ 250
u64 ktime_get_mono_fast_ns(void);
unsigned long mock_jiffies(void);
#define jiffies mock_jiffies()
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
void mock_pass(void);
#define barrier() mock_pass()

extern int log_on;
#define pr_info(fmt, ...) do { if (log_on) printf("  [kmsg] " pr_fmt(fmt), ##__VA_ARGS__); } while (0)
#define pr_warn pr_info
#define pr_err pr_info
#define pr_warn_ratelimited pr_info

int scnprintf(char *buf, size_t size, const char *fmt, ...);
int kstrtouint(const char *s, unsigned int base, unsigned int *res);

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
extern struct cpumask possible_mask;
#define cpu_possible_mask (&possible_mask)
#define nr_cpu_ids 8
#define cpumask_pr_args(m) 8, (void *)(m)
static inline bool cpumask_test_cpu(int cpu, const struct cpumask *m) { return m->bits >> cpu & 1; }
static inline void cpumask_set_cpu(int cpu, struct cpumask *m) { m->bits |= 1UL << cpu; }
static inline bool cpumask_empty(const struct cpumask *m) { return !m->bits; }
static inline bool cpumask_intersects(const struct cpumask *a, const struct cpumask *b) { return a->bits & b->bits; }
static inline int cpumask_next(int n, const struct cpumask *m)
{
	for (n++; n < nr_cpu_ids; n++)
		if (m->bits >> n & 1)
			return n;
	return nr_cpu_ids;
}
static inline int cpumask_first(const struct cpumask *m) { return cpumask_next(-1, m); }
static inline int cpumask_last(const struct cpumask *m)
{
	int n, last = nr_cpu_ids;

	for (n = 0; n < nr_cpu_ids; n++)
		if (m->bits >> n & 1)
			last = n;
	return last;
}
#define cpumask_any(m) cpumask_first(m)
#define for_each_cpu(cpu, m) for ((cpu) = cpumask_first(m); (cpu) < nr_cpu_ids; (cpu) = cpumask_next(cpu, m))
#define for_each_possible_cpu(cpu) for_each_cpu(cpu, cpu_possible_mask)
extern struct cpumask online_mask;
#define cpu_online_mask (&online_mask)
#define for_each_cpu_and(cpu, a, b) \
	for ((cpu) = 0; (cpu) < nr_cpu_ids; (cpu)++) \
		if (cpumask_test_cpu(cpu, a) && cpumask_test_cpu(cpu, b))
int idle_cpu(int cpu);
int raw_smp_processor_id(void);
bool single_task_running(void);
int smp_call_function_single(int cpu, void (*fn)(void *), void *info, int wait);

/* notifiers, work */
struct notifier_block {
	int (*notifier_call)(struct notifier_block *nb, unsigned long event, void *data);
	int priority;
};
#define NOTIFY_DONE 0
#define NOTIFY_OK 1
#define PM_SUSPEND_PREPARE 3
#define PM_POST_SUSPEND 4
int register_pm_notifier(struct notifier_block *nb);

struct work_struct { void (*fn)(struct work_struct *w); int pending; };
#define INIT_WORK(w, f) do { (w)->fn = (f); (w)->pending = 0; } while (0)
bool schedule_work(struct work_struct *w);
bool cancel_work_sync(struct work_struct *w);
struct delayed_work { struct work_struct work; unsigned long due; };
#define DECLARE_DEFERRABLE_WORK(n, f) struct delayed_work n = { .work = { .fn = f } }
struct workqueue_struct;
extern struct workqueue_struct *system_freezable_power_efficient_wq;
bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay);
long work_on_cpu(int cpu, long (*fn)(void *), void *arg);
void synchronize_rcu(void);
void usleep_range(unsigned long lo, unsigned long hi);

/* frequency limits */
enum freq_qos_req_type { FREQ_QOS_MIN = 1, FREQ_QOS_MAX };
#define FREQ_QOS_MAX_DEFAULT_VALUE INT_MAX
struct plist_node { int prio; };
struct freq_qos_request;
struct freq_constraints { struct freq_qos_request *req[16]; };
struct freq_qos_request {
	enum freq_qos_req_type type;
	struct plist_node pnode;
	struct freq_constraints *qos;
};
int freq_qos_add_request(struct freq_constraints *qos, struct freq_qos_request *req,
			 enum freq_qos_req_type type, s32 value);
int freq_qos_update_request(struct freq_qos_request *req, s32 value);
int freq_qos_remove_request(struct freq_qos_request *req);
static inline int freq_qos_request_active(struct freq_qos_request *req) { return req->qos != NULL; }

/* cpufreq */
#define CPUFREQ_TABLE_END (~1u)
#define CPUFREQ_CREATE_POLICY 0
#define CPUFREQ_REMOVE_POLICY 1
#define CPUFREQ_POLICY_NOTIFIER 1
enum { CPUFREQ_TABLE_UNSORTED, CPUFREQ_TABLE_SORTED_ASCENDING, CPUFREQ_TABLE_SORTED_DESCENDING };
struct cpufreq_frequency_table { unsigned int flags, driver_data, frequency; };
struct cpufreq_cpuinfo { unsigned int max_freq, min_freq; };
struct cpufreq_policy {
	struct cpumask *cpus, *related_cpus;
	unsigned int cpu;
	struct cpufreq_cpuinfo cpuinfo;
	unsigned int min, max, cur;
	struct cpufreq_frequency_table *freq_table;
	int freq_table_sorted;
	struct rw_semaphore rwsem;
	struct freq_constraints constraints;
	struct freq_qos_request *min_freq_req, *max_freq_req;
};
const char *cpufreq_get_current_driver(void);
struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu);
void cpufreq_cpu_put(struct cpufreq_policy *policy);
void refresh_frequency_limits(struct cpufreq_policy *policy);
int cpufreq_register_notifier(struct notifier_block *nb, unsigned int list);
static inline bool policy_is_inactive(struct cpufreq_policy *p) { return cpumask_empty(p->cpus); }

typedef void (*switch_hook_t)(void *, struct cpufreq_policy *, unsigned int, unsigned int);
typedef void (*qos_hook_t)(void *, struct freq_qos_request *, int);
int register_trace_android_vh_cpufreq_fast_switch(switch_hook_t fn, void *data);
int register_trace_android_vh_cpufreq_target(switch_hook_t fn, void *data);
int register_trace_android_vh_freq_qos_update_request(qos_hook_t fn, void *data);
typedef void (*qos_add_hook_t)(void *, struct freq_constraints *, struct freq_qos_request *,
			       enum freq_qos_req_type, int, int);
typedef void (*qos_remove_hook_t)(void *, struct freq_qos_request *);
int register_trace_android_vh_freq_qos_add_request(qos_add_hook_t fn, void *data);
int register_trace_android_vh_freq_qos_remove_request(qos_remove_hook_t fn, void *data);
s32 freq_qos_read_value(struct freq_constraints *qos, enum freq_qos_req_type type);

/* the task that runs the code, spinlocks, formatting */
#define TASK_COMM_LEN 16
struct task_struct {
	char comm[TASK_COMM_LEN];
	struct task_struct *group_leader;
	int tgid;
};
extern struct task_struct *current;
static inline int task_tgid_nr(struct task_struct *t) { return t->tgid; }
typedef struct { int held; } spinlock_t;
#define DEFINE_SPINLOCK(name) spinlock_t name
#define spin_lock_irqsave(lock, flags) do { assert(!(lock)->held); (lock)->held = 1; (flags) = 0; } while (0)
#define spin_unlock_irqrestore(lock, flags) do { assert((lock)->held); (lock)->held = 0; (void)(flags); } while (0)
#ifndef __printf
#define __printf(a, b) __attribute__((format(printf, a, b)))
#endif
int vscnprintf(char *buf, size_t size, const char *fmt, va_list args);
#ifndef strscpy
#define strscpy(dst, src, size) ((void)snprintf(dst, size, "%s", src))
#endif
/* nothing to walk here */
#define __builtin_return_address(level) ((void *)0)

/* memory mapped registers */
u32 readl(const void *addr);
void writel(u32 val, void *addr);
void *ioremap(unsigned long phys, unsigned long size);

/* device tree */
struct device_node { int id; };
struct of_phandle_args { struct device_node *np; int args_count; u32 args[4]; };
struct resource { unsigned long start, end; };
static inline unsigned long resource_size(const struct resource *r) { return r->end - r->start + 1; }
struct device_node *of_cpu_device_node_get(int cpu);
int of_parse_phandle_with_args(struct device_node *np, const char *list, const char *cells,
			       int index, struct of_phandle_args *args);
void of_node_put(struct device_node *np);
bool of_device_is_compatible(struct device_node *np, const char *compat);
int of_address_to_resource(struct device_node *np, int index, struct resource *res);
struct device_node *of_find_compatible_node(struct device_node *from, const char *type,
					    const char *compat);
struct device_node *of_parse_phandle(struct device_node *np, const char *name, int index);
int of_property_read_u32(struct device_node *np, const char *name, u32 *out);
int of_property_read_u32_index(struct device_node *np, const char *name, u32 index, u32 *out);
int of_property_read_string(struct device_node *np, const char *name, const char **out);

/* regulators */
struct regulator { const char *name; };
struct regulator *regulator_get_optional(void *dev, const char *id);
int regulator_get_voltage(struct regulator *r);
void regulator_put(struct regulator *r);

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
