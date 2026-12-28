/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HelioZ limits (drivers/cpufreq/helioz_limits.c): what the cpufreq core
 * needs to know of it.
 */
#ifndef _LINUX_HELIOZ_LIMITS_H
#define _LINUX_HELIOZ_LIMITS_H

#include <linux/compiler.h>
#include <linux/pm_qos.h>
#include <linux/types.h>

struct cpufreq_policy;

#ifdef CONFIG_HELIOZ_CPU_OC
/*
 * The limit that the overclock code holds on @policy itself, or
 * FREQ_QOS_MAX_DEFAULT_VALUE. See drivers/cpufreq/helioz_cpu_oc.c.
 */
s32 helioz_cpu_oc_own_limit(struct cpufreq_policy *policy);
#else
static inline s32 helioz_cpu_oc_own_limit(struct cpufreq_policy *policy)
{
	return FREQ_QOS_MAX_DEFAULT_VALUE;
}
#endif

#ifdef CONFIG_HELIOZ_LIMITS
extern bool helioz_no_freq_limits;

/* True while /sys/module/helioz_limits/parameters/freq_limits is N. */
static inline bool helioz_freq_limits_ignored(void)
{
	return READ_ONCE(helioz_no_freq_limits);
}
#else
static inline bool helioz_freq_limits_ignored(void)
{
	return false;
}
#endif

/*
 * The highest frequency that cpufreq_set_policy() takes for @policy when
 * @asked is the lowest that anybody asks for. With freq_limits at N the
 * requests of others do not count. The one of the overclock code still does:
 * it keeps a domain off a row that is being rewritten.
 */
static inline s32 helioz_limits_max(struct cpufreq_policy *policy, s32 asked)
{
	return helioz_freq_limits_ignored() ? helioz_cpu_oc_own_limit(policy) : asked;
}

#endif /* _LINUX_HELIOZ_LIMITS_H */
