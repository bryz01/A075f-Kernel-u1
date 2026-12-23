// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2021 MediaTek Inc.
 */

/**
 * @file    mtk_gpuppm.c
 * @brief   Performance power management for GPU-DVFS
 */

/**
 * ===============================================
 * Include
 * ===============================================
 */
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/jiffies.h>
#include <linux/thermal.h>

#include <gpufreq_v2.h>
#include <gpufreq_debug.h>
#include <gpuppm.h>
#include <gpufreq_common.h>
#include <gpufreq_history_common.h>

/**
 * ===============================================
 * Local Function Declaration
 * ===============================================
 */
static void __gpuppm_sort_limit(enum gpufreq_target target);
static int __gpuppm_limit_effective(enum gpufreq_target target);
static int __gpuppm_convert_limit_to_idx(enum gpufreq_target target, enum gpuppm_limiter limiter,
	int ceiling_info, int floor_info, int *ceiling_idx, int *floor_idx);

/**
 * ===============================================
 * Local Variable Definition
 * ===============================================
 */
static DEFINE_MUTEX(gpuppm_lock);
static DEFINE_MUTEX(gpuppm_therm_lock);
static struct gpuppm_status g_gpu;
static struct gpuppm_status g_stack;
unsigned int g_gpueb_support;

#define GPUPPM_THERMAL_CEIL_DEFAULT_MC	(85000)
#define GPUPPM_THERMAL_CEIL_MIN_MC	(60000)
/* 3.5 C below the reset by the sensor hardware (113.5 C, soc_temp_lvts.c) */
#define GPUPPM_THERMAL_CEIL_MAX_MC	(110000)
#define GPUPPM_THERMAL_HYST_MC		(2000)
#define GPUPPM_THERMAL_POLL_MS		(500)

static unsigned int g_gpu_thermal_ceiling_mc = GPUPPM_THERMAL_CEIL_DEFAULT_MC;
static bool g_gpu_thermal_bypass;
static bool g_gpu_last_sorted_bypass;
static bool g_gpu_thermal_inited;
static bool g_gpu_ppm_ready;
static unsigned long g_gpu_thermal_last_jiffies;

static struct gpuppm_limit_info g_gpu_limit_table[] = {
	LIMITOP(LIMIT_SEGMENT, "SEGMENT", GPUPPM_PRIO_9,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_DEBUG, "DEBUG", GPUPPM_PRIO_8,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_THERMAL_AP, "THERMAL_AP", GPUPPM_PRIO_7,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_THERMAL_EB, "THERMAL_EB", GPUPPM_PRIO_7,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_SRAMRC, "SRAMRC", GPUPPM_PRIO_6,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_BATT_OC, "BATT_OC", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_BATT_PERCENT, "BATT_PERCENT", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_LOW_BATT, "LOW_BATT", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_PBM, "PBM", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_APIBOOST, "APIBOOST", GPUPPM_PRIO_4,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_FPSGO, "FPSGO", GPUPPM_PRIO_4,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
};

static struct gpuppm_limit_info g_stack_limit_table[] = {
	LIMITOP(LIMIT_SEGMENT, "SEGMENT", GPUPPM_PRIO_9,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_DEBUG, "DEBUG", GPUPPM_PRIO_8,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_THERMAL_AP, "THERMAL_AP", GPUPPM_PRIO_7,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_THERMAL_EB, "THERMAL_EB", GPUPPM_PRIO_7,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_SRAMRC, "SRAMRC", GPUPPM_PRIO_6,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_BATT_OC, "BATT_OC", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_BATT_PERCENT, "BATT_PERCENT", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_LOW_BATT, "LOW_BATT", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_PBM, "PBM", GPUPPM_PRIO_5,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_APIBOOST, "APIBOOST", GPUPPM_PRIO_4,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
	LIMITOP(LIMIT_FPSGO, "FPSGO", GPUPPM_PRIO_4,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE,
		GPUPPM_DEFAULT_IDX, LIMIT_ENABLE),
};

static struct gpuppm_platform_fp platform_ap_fp = {
	.limited_commit = gpuppm_limited_commit,
	.set_limit = gpuppm_set_limit,
	.switch_limit = gpuppm_switch_limit,
	.get_ceiling = gpuppm_get_ceiling,
	.get_floor = gpuppm_get_floor,
	.get_c_limiter = gpuppm_get_c_limiter,
	.get_f_limiter = gpuppm_get_f_limiter,
	.get_limit_table = gpuppm_get_limit_table,
	.get_debug_limit_info = gpuppm_get_debug_limit_info,
};

static struct gpuppm_platform_fp platform_eb_fp = {};

/**
 * ===============================================
 * Function Definition
 * ===============================================
 */
/*
 * Evaluate soc_max against g_gpu_thermal_ceiling_mc with 2 C hysteresis.
 * Fail-safe: disables bypass if thermal zone cannot be read or ceiling == 0.
 * Must NOT be called with gpuppm_lock held.
 */
static bool __gpuppm_update_thermal_gate(bool force)
{
	unsigned int ceiling = READ_ONCE(g_gpu_thermal_ceiling_mc);
	struct thermal_zone_device *tz;
	int temp_mc = 0;
	int temp_ret = -ENODEV;
	bool old_bypass, new_bypass, changed = false;

	if (ceiling == 0) {
		mutex_lock(&gpuppm_therm_lock);
		if (g_gpu_thermal_bypass) {
			WRITE_ONCE(g_gpu_thermal_bypass, false);
			changed = true;
		}
		WRITE_ONCE(g_gpu_thermal_inited, true);
		mutex_unlock(&gpuppm_therm_lock);
		return changed;
	}

	if (!force && READ_ONCE(g_gpu_thermal_inited) &&
	    time_before(jiffies, READ_ONCE(g_gpu_thermal_last_jiffies) +
			msecs_to_jiffies(GPUPPM_THERMAL_POLL_MS)))
		return false;

	tz = thermal_zone_get_zone_by_name("soc_max");
	if (!IS_ERR(tz))
		temp_ret = thermal_zone_get_temp(tz, &temp_mc);

	mutex_lock(&gpuppm_therm_lock);
	ceiling = READ_ONCE(g_gpu_thermal_ceiling_mc);
	old_bypass = g_gpu_thermal_bypass;

	if (ceiling == 0 || temp_ret != 0) {
		new_bypass = false;
	} else if (old_bypass) {
		new_bypass = (temp_mc < (int)ceiling);
	} else {
		new_bypass = g_gpu_thermal_inited ?
			(temp_mc <= (int)ceiling - GPUPPM_THERMAL_HYST_MC) :
			(temp_mc < (int)ceiling);
	}

	WRITE_ONCE(g_gpu_thermal_bypass, new_bypass);
	WRITE_ONCE(g_gpu_thermal_last_jiffies, jiffies);
	WRITE_ONCE(g_gpu_thermal_inited, true);
	changed = (old_bypass != new_bypass);
	mutex_unlock(&gpuppm_therm_lock);

	if (changed)
		GPUFREQ_LOGI("GPU thermal gate bypass=%d (soc_max=%d mC, ret=%d, ceiling=%u mC)",
			new_bypass, temp_mc, temp_ret, ceiling);

	return changed;
}

static int gpuppm_thermal_ceiling_set(const char *val,
	const struct kernel_param *kp)
{
	unsigned int new_ceil = 0;
	int ret;

	ret = kstrtouint(val, 10, &new_ceil);
	if (ret)
		return ret;

	if (new_ceil != 0 &&
	    (new_ceil < GPUPPM_THERMAL_CEIL_MIN_MC ||
	     new_ceil > GPUPPM_THERMAL_CEIL_MAX_MC))
		return -EINVAL;

	mutex_lock(&gpuppm_therm_lock);
	WRITE_ONCE(g_gpu_thermal_ceiling_mc, new_ceil);
	WRITE_ONCE(g_gpu_thermal_inited, false);
	mutex_unlock(&gpuppm_therm_lock);

	__gpuppm_update_thermal_gate(true);

	mutex_lock(&gpuppm_lock);
	if (g_gpu_ppm_ready && !g_gpueb_support && g_gpu.opp_num > 0) {
		__gpuppm_sort_limit(TARGET_GPU);
		__gpuppm_limit_effective(TARGET_GPU);
	}
	mutex_unlock(&gpuppm_lock);

	return 0;
}

static int gpuppm_thermal_ceiling_get(char *buffer,
	const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%u\n",
		READ_ONCE(g_gpu_thermal_ceiling_mc));
}

static const struct kernel_param_ops gpuppm_thermal_ceiling_ops = {
	.set = gpuppm_thermal_ceiling_set,
	.get = gpuppm_thermal_ceiling_get,
};
module_param_cb(thermal_ceiling_mc, &gpuppm_thermal_ceiling_ops,
	&g_gpu_thermal_ceiling_mc, 0644);
MODULE_PARM_DESC(thermal_ceiling_mc,
	"SoC temp ceiling in mC before GPU thermal limits apply (0=stock, 60000..110000, default 85000)");

static void __gpuppm_sort_limit(enum gpufreq_target target)
{
	struct gpuppm_limit_info *limit_table = NULL;
	struct gpuppm_status *cur_status = NULL;
	int cur_ceiling = 0, cur_floor = 0;
	int opp_num = 0, max_oppidx = 0, min_oppidx = 0;
	unsigned int cur_c_limiter = LIMIT_NUM;
	unsigned int cur_f_limiter = LIMIT_NUM;
	unsigned int cur_c_priority = GPUPPM_PRIO_NONE;
	unsigned int cur_f_priority = GPUPPM_PRIO_NONE;
	bool bypass_thermal = READ_ONCE(g_gpu_thermal_bypass);
	int i = 0;

	if (target == TARGET_STACK) {
		opp_num = g_stack.opp_num;
		max_oppidx = 0;
		min_oppidx = opp_num - 1;
		limit_table = g_stack_limit_table;
		cur_status = &g_stack;
		cur_ceiling = -1;
		cur_floor = opp_num;
	} else {
		opp_num = g_gpu.opp_num;
		max_oppidx = 0;
		min_oppidx = opp_num - 1;
		limit_table = g_gpu_limit_table;
		cur_status = &g_gpu;
		cur_ceiling = -1;
		cur_floor = opp_num;
	}

	/* sort ceiling among valid limiters except SEGMENT  */
	g_gpu_last_sorted_bypass = bypass_thermal;
	for (i = 1; i < LIMIT_NUM; i++) {
		if (bypass_thermal &&
		    (i == LIMIT_THERMAL_AP || i == LIMIT_THERMAL_EB))
			continue;

		/* skip default value and check enable */
		if (limit_table[i].ceiling != GPUPPM_DEFAULT_IDX &&
			limit_table[i].ceiling != max_oppidx &&
			limit_table[i].c_enable == LIMIT_ENABLE) {
			/* use the largest ceiling with its limiter */
			if (limit_table[i].ceiling > cur_ceiling) {
				cur_ceiling = limit_table[i].ceiling;
				cur_c_limiter = limit_table[i].limiter;
			}
			/* use the largest priority to cover all valid limiters */
			if (limit_table[i].priority > cur_c_priority)
				cur_c_priority = limit_table[i].priority;
		}
	}
	/* sort floor among valid limiters except SEGMENT  */
	for (i = 1; i < LIMIT_NUM; i++) {
		/* skip default value and check enable */
		if (limit_table[i].floor != GPUPPM_DEFAULT_IDX &&
			limit_table[i].floor != min_oppidx &&
			limit_table[i].f_enable == LIMIT_ENABLE) {
			/* use the smallest floor with its limiter */
			if (limit_table[i].floor < cur_floor) {
				cur_floor = limit_table[i].floor;
				cur_f_limiter = limit_table[i].limiter;
			}
			/* use the largest priority to cover all valid limiters */
			if (limit_table[i].priority > cur_f_priority)
				cur_f_priority = limit_table[i].priority;
		}
	}

	/* if no valid limitation, use SEGMENT */
	if (cur_ceiling == -1) {
		cur_ceiling = limit_table[LIMIT_SEGMENT].ceiling;
		cur_c_limiter = limit_table[LIMIT_SEGMENT].limiter;
		cur_c_priority = limit_table[LIMIT_SEGMENT].priority;
	}
	if (cur_floor == opp_num) {
		cur_floor = limit_table[LIMIT_SEGMENT].floor;
		cur_f_limiter = limit_table[LIMIT_SEGMENT].limiter;
		cur_f_priority = limit_table[LIMIT_SEGMENT].priority;
	}

	/* if limit interval with intersection */
	if (cur_ceiling > cur_floor) {
		GPUFREQ_LOGD("exist intersection in limited interval: [%d, %d]",
			cur_ceiling, cur_floor);
		/*
		 * floor_priority > ceiling_priority: align floor
		 * floor_priority < ceiling_priority: align ceiling
		 * floor_priority = ceiling_priority: align ceiling
		 */
		if (cur_f_priority > cur_c_priority)
			cur_ceiling = cur_floor;
		else
			cur_floor = cur_ceiling;
	}

	/* only update if both limiter of ceiling/floor are found */
	if (cur_c_limiter != LIMIT_NUM && cur_f_limiter != LIMIT_NUM) {
		GPUFREQ_LOGD("[%s ceiling] index: %d, limiter: %s, priority: %d",
			(target == TARGET_STACK) ? "STACK" : "GPU",
			cur_ceiling, limit_table[cur_c_limiter].name, cur_c_priority);
		GPUFREQ_LOGD("[%s floor] index: %d, limiter: %s, priority: %d",
			(target == TARGET_STACK) ? "STACK" : "GPU",
			cur_floor, limit_table[cur_f_limiter].name, cur_f_priority);

		cur_status->ceiling = cur_ceiling;
		cur_status->c_limiter = cur_c_limiter;
		cur_status->c_priority = cur_c_priority;
		cur_status->floor = cur_floor;
		cur_status->f_limiter = cur_f_limiter;
		cur_status->f_priority = cur_f_priority;
	}
}

static int __gpuppm_limit_effective(enum gpufreq_target target)
{
	int cur_oppidx = 0, cur_ceiling = 0, cur_floor = 0;
	int ret = GPUFREQ_SUCCESS;

	if (target == TARGET_STACK) {
		cur_oppidx = __gpufreq_get_cur_idx_stack();
		cur_ceiling = g_stack.ceiling;
		cur_floor = g_stack.floor;

		if (cur_oppidx < cur_ceiling)
			ret = __gpufreq_generic_commit_stack(cur_ceiling, DVFS_FREE);
		else if (cur_oppidx > cur_floor)
			ret = __gpufreq_generic_commit_stack(cur_floor, DVFS_FREE);
	} else {
		cur_oppidx = __gpufreq_get_cur_idx_gpu();
		cur_ceiling = g_gpu.ceiling;
		cur_floor = g_gpu.floor;

		if (cur_oppidx < cur_ceiling)
			ret = __gpufreq_generic_commit_gpu(cur_ceiling, DVFS_FREE);
		else if (cur_oppidx > cur_floor)
			ret = __gpufreq_generic_commit_gpu(cur_floor, DVFS_FREE);
	}

	return ret;
}

static int __gpuppm_convert_limit_to_idx(enum gpufreq_target target, enum gpuppm_limiter limiter,
	int ceiling_info, int floor_info, int *ceiling_idx, int *floor_idx)
{
	int ret = GPUFREQ_SUCCESS;

	switch (limiter)
	{
		case LIMIT_SEGMENT:
			/* limit info: OPP index */
			*ceiling_idx = ceiling_info;
			*floor_idx = floor_info;
			break;
		case LIMIT_DEBUG:
			/* limit info: OPP index */
			*ceiling_idx = ceiling_info;
			*floor_idx = floor_info;
			break;
		case LIMIT_THERMAL_AP:
			/* limit info: freq */
			if (ceiling_info > 0)
				if (target == TARGET_STACK)
					*ceiling_idx = __gpufreq_get_idx_by_fstack(
						(unsigned int)ceiling_info);
				else
					*ceiling_idx = __gpufreq_get_idx_by_fgpu(
						(unsigned int)ceiling_info);
			else
				*ceiling_idx = GPUPPM_RESET_IDX;
			*floor_idx = GPUPPM_KEEP_IDX;
			break;
		case LIMIT_THERMAL_EB:
			/* limit info: power */
			if (ceiling_info > 0)
				if (target == TARGET_STACK)
					*ceiling_idx = __gpufreq_get_idx_by_pstack(
						(unsigned int)ceiling_info);
				else
					*ceiling_idx = __gpufreq_get_idx_by_pgpu(
						(unsigned int)ceiling_info);
			else
				*ceiling_idx = GPUPPM_RESET_IDX;
			*floor_idx = GPUPPM_KEEP_IDX;
			break;
		case LIMIT_SRAMRC:
			/* limit info: volt */
			*ceiling_idx = GPUPPM_KEEP_IDX;
			if (floor_info > 0)
				if (target == TARGET_STACK)
					*floor_idx = __gpufreq_get_idx_by_vstack(
						(unsigned int)floor_info);
				else
					*floor_idx = __gpufreq_get_idx_by_vgpu(
						(unsigned int)floor_info);
			else
				*floor_idx = GPUPPM_RESET_IDX;
			break;
		case LIMIT_BATT_OC:
			/* limit info: batt_oc_level */
			*ceiling_idx = __gpufreq_get_batt_oc_idx(ceiling_info);
			*floor_idx = GPUPPM_KEEP_IDX;
			break;
		case LIMIT_BATT_PERCENT:
			/* limit info: batt_percent_level */
			*ceiling_idx = __gpufreq_get_batt_percent_idx(ceiling_info);
			*floor_idx = GPUPPM_KEEP_IDX;
			break;
		case LIMIT_LOW_BATT:
			/* limit info: low_batt_level */
			*ceiling_idx = __gpufreq_get_low_batt_idx(ceiling_info);
			*floor_idx = GPUPPM_KEEP_IDX;
			break;
		case LIMIT_PBM:
			/* limit info: power */
			if (ceiling_info > 0)
				if (target == TARGET_STACK)
					*ceiling_idx = __gpufreq_get_idx_by_pstack(
						(unsigned int)ceiling_info);
				else
					*ceiling_idx = __gpufreq_get_idx_by_pgpu(
						(unsigned int)ceiling_info);
			else
				*ceiling_idx = GPUPPM_RESET_IDX;
			*floor_idx = GPUPPM_KEEP_IDX;
			break;
		case LIMIT_APIBOOST:
			/* limit info: OPP index */
			*ceiling_idx = ceiling_info;
			*floor_idx = floor_info;
			break;
		case LIMIT_FPSGO:
			/* limit info: OPP index */
			*ceiling_idx = ceiling_info;
			*floor_idx = floor_info;
			break;
		default:
			GPUFREQ_LOGE("invalid limiter: %d (EINVAL)", limiter);
			ret = GPUFREQ_EINVAL;
			break;
	}

	GPUFREQ_LOGD("[%s limiter: %d] ceiling_info: %d (idx: %d), floor_info: %d, (idx: %d)",
		(target == TARGET_STACK) ? "STACK" : "GPU",
		limiter, ceiling_info, *ceiling_idx, floor_info, *floor_idx);

	return ret;
}

int gpuppm_get_ceiling(enum gpufreq_target target)
{
	if (target == TARGET_STACK)
		return g_stack.ceiling;
	else
		return g_gpu.ceiling;
}

int gpuppm_get_floor(enum gpufreq_target target)
{
	if (target == TARGET_STACK)
		return g_stack.floor;
	else
		return g_gpu.floor;
}

unsigned int gpuppm_get_c_limiter(enum gpufreq_target target)
{
	if (target == TARGET_STACK)
		return g_stack.c_limiter;
	else
		return g_gpu.c_limiter;
}

unsigned int gpuppm_get_f_limiter(enum gpufreq_target target)
{
	if (target == TARGET_STACK)
		return g_stack.f_limiter;
	else
		return g_gpu.f_limiter;
}

const struct gpuppm_limit_info *gpuppm_get_limit_table(enum gpufreq_target target)
{
	if (target == TARGET_STACK)
		return g_stack_limit_table;
	else
		return g_gpu_limit_table;
}

struct gpufreq_debug_limit_info gpuppm_get_debug_limit_info(enum gpufreq_target target)
{
	struct gpufreq_debug_limit_info limit_info = {};

	mutex_lock(&gpuppm_lock);

	if (target == TARGET_STACK) {
		limit_info.ceiling = g_stack.ceiling;
		limit_info.c_limiter = g_stack.c_limiter;
		limit_info.c_priority = g_stack.c_priority;
		limit_info.floor = g_stack.floor;
		limit_info.f_limiter = g_stack.f_limiter;
		limit_info.f_priority = g_stack.f_priority;
	} else {
		limit_info.ceiling = g_gpu.ceiling;
		limit_info.c_limiter = g_gpu.c_limiter;
		limit_info.c_priority = g_gpu.c_priority;
		limit_info.floor = g_gpu.floor;
		limit_info.f_limiter = g_gpu.f_limiter;
		limit_info.f_priority = g_gpu.f_priority;
	}

	mutex_unlock(&gpuppm_lock);

	return limit_info;
}

struct gpufreq_debug_limit_info gpuppm_get_debug_limit_info_stack(void)
{
	struct gpufreq_debug_limit_info limit_info = {};

	mutex_lock(&gpuppm_lock);

	limit_info.ceiling = g_stack.ceiling;
	limit_info.c_limiter = g_stack.c_limiter;
	limit_info.c_priority = g_stack.c_priority;
	limit_info.floor = g_stack.floor;
	limit_info.f_limiter = g_stack.f_limiter;
	limit_info.f_priority = g_stack.f_priority;

	mutex_unlock(&gpuppm_lock);

	return limit_info;
}

int gpuppm_set_limit(enum gpufreq_target target, enum gpuppm_limiter limiter,
	int ceiling_info, int floor_info)
{
	struct gpuppm_limit_info *limit_table = NULL;
	int opp_num = 0, ceiling_idx = 0, floor_idx = 0;
	int ret = GPUFREQ_SUCCESS;

	GPUFREQ_TRACE_START("target=%d, limiter=%d, ceiling_info=%d, floor_info=%d",
		target, limiter, ceiling_info, floor_info);

	if (limiter < 0 || limiter >= LIMIT_NUM) {
		GPUFREQ_LOGE("invalid limiter: %d (EINVAL)", limiter);
		ret = GPUFREQ_EINVAL;
		goto done;
	}

	if (target == TARGET_STACK) {
		limit_table = g_stack_limit_table;
		opp_num = g_stack.opp_num;
	} else {
		limit_table = g_gpu_limit_table;
		opp_num = g_gpu.opp_num;
	}

	if (limiter == LIMIT_THERMAL_AP || limiter == LIMIT_THERMAL_EB)
		__gpuppm_update_thermal_gate(true);
	else
		__gpuppm_update_thermal_gate(false);

	mutex_lock(&gpuppm_lock);

	/* convert input limit info to OPP index */
	ret = __gpuppm_convert_limit_to_idx(target, limiter,
		ceiling_info, floor_info, &ceiling_idx, &floor_idx);
	if (unlikely(ret)) {
		GPUFREQ_LOGE("fail to convert limit info to OPP index (%d)", ret);
		goto done_unlock;
	}

	if (ceiling_idx == GPUPPM_RESET_IDX || ceiling_idx == GPUPPM_DEFAULT_IDX)
		limit_table[limiter].ceiling = GPUPPM_DEFAULT_IDX;
	else if (ceiling_idx >= 0 && ceiling_idx < opp_num)
		limit_table[limiter].ceiling = ceiling_idx;

	if (floor_idx == GPUPPM_RESET_IDX || floor_idx == GPUPPM_DEFAULT_IDX)
		limit_table[limiter].floor = GPUPPM_DEFAULT_IDX;
	else if (floor_idx >= 0 && floor_idx < opp_num)
		limit_table[limiter].floor = floor_idx;

	/* update current limit status */
	__gpuppm_sort_limit(target);

	/* update current OPP if necessary */
	ret = __gpuppm_limit_effective(target);

done_unlock:
	mutex_unlock(&gpuppm_lock);

done:
	GPUFREQ_TRACE_END();

	return ret;
}

int gpuppm_switch_limit(enum gpufreq_target target, enum gpuppm_limiter limiter,
	int c_enable, int f_enable)
{
	struct gpuppm_limit_info *limit_table = NULL;
	int ret = GPUFREQ_SUCCESS;

	if (limiter < 0 || limiter >= LIMIT_NUM) {
		GPUFREQ_LOGE("invalid limiter: %d (EINVAL)", limiter);
		ret = GPUFREQ_EINVAL;
		goto done;
	}

	if (target == TARGET_STACK)
		limit_table = g_stack_limit_table;
	else
		limit_table = g_gpu_limit_table;

	mutex_lock(&gpuppm_lock);

	if (c_enable == LIMIT_ENABLE)
		limit_table[limiter].c_enable = LIMIT_ENABLE;
	else if (c_enable == LIMIT_DISABLE)
		limit_table[limiter].c_enable = LIMIT_DISABLE;

	if (f_enable == LIMIT_ENABLE)
		limit_table[limiter].f_enable = LIMIT_ENABLE;
	else if (f_enable == LIMIT_DISABLE)
		limit_table[limiter].f_enable = LIMIT_DISABLE;

	/* update current limit status */
	__gpuppm_sort_limit(target);

	/* update current OPP if necessary */
	ret = __gpuppm_limit_effective(target);

	mutex_unlock(&gpuppm_lock);

done:
	return ret;
}

int gpuppm_limited_commit(enum gpufreq_target target, int oppidx)
{
	int limited_idx = 0;
	int cur_ceiling = 0, cur_floor = 0;
	int ret = GPUFREQ_SUCCESS;

	GPUFREQ_TRACE_START("target=%d, oppidx=%d", target, oppidx);

	__gpuppm_update_thermal_gate(false);

	mutex_lock(&gpuppm_lock);

	if (g_gpu_last_sorted_bypass != READ_ONCE(g_gpu_thermal_bypass))
		__gpuppm_sort_limit(target);

	/* fit to limited interval */
	if (target == TARGET_STACK) {
		cur_ceiling = g_stack.ceiling;
		cur_floor = g_stack.floor;
	} else {
		cur_ceiling = g_gpu.ceiling;
		cur_floor = g_gpu.floor;
	}

	if (oppidx < cur_ceiling)
		limited_idx = cur_ceiling;
	else if (oppidx > cur_floor)
		limited_idx = cur_floor;
	else
		limited_idx = oppidx;

	GPUFREQ_LOGD("[%s] restrict OPP index: (%d->%d), limited interval: [%d, %d]",
		(target == TARGET_STACK) ? "STACK" : "GPU",
		oppidx, limited_idx, cur_ceiling, cur_floor);

#if GPUFREQ_HISTORY_COMMON_ENABLE
	gpufreq_set_history_target_opp(target, oppidx);
#endif

	if (target == TARGET_STACK)
		ret = __gpufreq_generic_commit_stack(limited_idx, DVFS_FREE);
	else
		ret = __gpufreq_generic_commit_gpu(limited_idx, DVFS_FREE);

	mutex_unlock(&gpuppm_lock);

	GPUFREQ_TRACE_END();

	return ret;
}

int gpuppm_init(enum gpufreq_target target,
	unsigned int gpueb_support, unsigned int sramrc_vsafe)
{
	int max_oppidx = 0, min_oppidx = 0, opp_num = 0;
	int ret = GPUFREQ_SUCCESS;

	g_gpueb_support = gpueb_support;

	if (g_gpueb_support)
		gpufreq_register_gpuppm_fp(&platform_eb_fp);
	/* init only in AP mode */
	else {
		if (target == TARGET_STACK) {
			opp_num = __gpufreq_get_opp_num_stack();
			max_oppidx = 0;
			min_oppidx = opp_num - 1;
			g_stack.opp_num = opp_num;
		} else {
			opp_num = __gpufreq_get_opp_num_gpu();
			max_oppidx = 0;
			min_oppidx = opp_num - 1;
			g_gpu.opp_num = opp_num;
		}

		/* set basic limit at boot time */
		gpuppm_set_limit(target, LIMIT_SEGMENT, max_oppidx, min_oppidx);
		gpuppm_set_limit(target, LIMIT_SRAMRC, GPUPPM_KEEP_IDX, sramrc_vsafe);

		mutex_lock(&gpuppm_lock);
		g_gpu_ppm_ready = true;
		mutex_unlock(&gpuppm_lock);

		gpufreq_register_gpuppm_fp(&platform_ap_fp);
	}

	return ret;
}
