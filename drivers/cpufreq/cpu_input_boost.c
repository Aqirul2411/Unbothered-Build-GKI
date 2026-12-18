// SPDX-License-Identifier: GPL-2.0
/*
 * CPU input boost: hold the CPU above its idle frequencies for a short window
 * after touchscreen, touchpad or keypad input.
 *
 * Original driver: Copyright (C) 2018-2019 Sultan Alsawaf
 * <sultan@kerneltoast.com>, drivers/cpufreq/cpu_input_boost.c in
 * kerneltoast/android_kernel_google_bluecross.
 *
 * Differences from that file, and why:
 *
 *  - Its msm_drm notifier is not ported. A GKI kernel has no msm_drm, and that
 *    notifier only existed to stop boosting while the panel is off and to
 *    boost once on wake. Touch and key input cannot arrive with the panel off,
 *    so the gate has nothing to guard, and the wake boost has nothing to hook.
 *
 *  - The floor is a freq_qos PM_QOS_MIN request on the policy, not an
 *    assignment to policy->min from a CPUFREQ_ADJUST notifier. The original
 *    resets policy->min to cpuinfo.min_freq when it unboosts, which discards
 *    any floor the vendor power HAL asked for; a qos request composes with the
 *    other limits instead of replacing them. cpufreq already registers a
 *    FREQ_QOS_MIN notifier on the policy, so an update is applied without an
 *    explicit cpufreq_update_policy() call.
 *
 *  - The floor is the policy's own cpuinfo.max_freq. The original uses
 *    per-cluster constants (CONFIG_INPUT_BOOST_FREQ_LP/PERF, defaulting to 0 =
 *    no boost) that would have to be invented for each device and cluster
 *    layout; the ceiling the firmware advertises needs no per-device numbers.
 *
 *  - Boost state is a deadline plus one ordered workqueue. The original uses a
 *    SCHED_FIFO kthread woken through a waitqueue; the same effect, with no
 *    extra thread and no realtime scheduling, since the only work is raising
 *    or dropping a qos value.
 */

#define pr_fmt(fmt) "cpu_input_boost: " fmt

#include <linux/cpu.h>
#include <linux/cpu_input_boost.h>
#include <linux/cpufreq.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

struct boost_policy {
	struct freq_qos_request qos;
	unsigned int cpu;
};

/* Escape hatches, settable at runtime under /sys/module/cpu_input_boost/... */
static unsigned int boost_ms = CONFIG_INPUT_BOOST_DURATION_MS;
module_param(boost_ms, uint, 0644);
MODULE_PARM_DESC(boost_ms, "How long the CPU floor stays raised after input (ms)");

/*
 * A scrolling finger produces events every few milliseconds, and every event
 * used to re-arm the window, so in practice the floor never dropped: the boost
 * was on for as long as the user kept touching. A gap between boosts caps that
 * duty cycle. 200 ms is a starting policy, not a measured optimum - it is a
 * runtime knob so it can be A/B tested without a rebuild.
 */
static unsigned int cooldown_ms = 200;
module_param(cooldown_ms, uint, 0644);
MODULE_PARM_DESC(cooldown_ms, "Minimum gap between two boosts (ms); 0 = no gap");

static bool perf_only = true;
module_param(perf_only, bool, 0644);
MODULE_PARM_DESC(perf_only, "Skip the lowest-frequency cluster when boosting");

/*
 * Off by default since 2026-12-19: reported heat while charging and on mobile
 * data. The boost was the only power consumer we added, so the default has to
 * be the kernel without it; echo 1 into enabled to bring it back.
 */
static bool enabled;
module_param(enabled, bool, 0644);
MODULE_PARM_DESC(enabled, "Master switch for the CPU input boost (default off)");

/* One entry per policy, indexed by the policy's own CPU. */
static struct boost_policy *boost_policies[NR_CPUS] __read_mostly;
static unsigned long boost_deadline;
static unsigned long last_boost;
static struct workqueue_struct *boost_wq;
static struct work_struct boost_work;
static struct delayed_work unboost_work;

static void boost_set_floor(bool on)
{
	unsigned int cpu;
	u32 min_max = UINT_MAX, max_max = 0;

	/*
	 * Find the cluster boundaries by their advertised ceilings rather than
	 * by index: the little cluster is the one with the lowest maximum, and
	 * lifting it to its own ceiling buys latency at a real power cost.
	 * When every policy has the same ceiling, there is nothing to skip.
	 */
	if (perf_only) {
		for_each_possible_cpu(cpu) {
			struct cpufreq_policy *policy;

			if (!READ_ONCE(boost_policies[cpu]))
				continue;

			policy = cpufreq_cpu_get(cpu);
			if (!policy)
				continue;

			min_max = min(min_max, policy->cpuinfo.max_freq);
			max_max = max(max_max, policy->cpuinfo.max_freq);
			cpufreq_cpu_put(policy);
		}
	}

	for_each_possible_cpu(cpu) {
		struct boost_policy *bp = READ_ONCE(boost_policies[cpu]);
		struct cpufreq_policy *policy;
		s32 floor;

		if (!bp)
			continue;

		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;

		if (perf_only && max_max > min_max &&
		    policy->cpuinfo.max_freq == min_max) {
			cpufreq_cpu_put(policy);
			continue;
		}

		floor = on ? (s32)policy->cpuinfo.max_freq : 0;
		freq_qos_update_request(&bp->qos, floor);
		cpufreq_cpu_put(policy);
	}
}

static void boost_work_fn(struct work_struct *work)
{
	boost_set_floor(true);
}

static void unboost_work_fn(struct work_struct *work)
{
	unsigned long deadline = READ_ONCE(boost_deadline);

	/* A later kick moved the deadline, so stay boosted until then. */
	if (time_before(jiffies, deadline)) {
		mod_delayed_work(boost_wq, &unboost_work, deadline - jiffies);
		return;
	}

	boost_set_floor(false);
}

void cpu_input_boost_kick(void)
{
	unsigned long now = jiffies, dur;
	unsigned long last;

	if (!READ_ONCE(enabled) || !READ_ONCE(boost_wq))
		return;

	if (cooldown_ms) {
		last = READ_ONCE(last_boost);
		if (time_before(now, last + msecs_to_jiffies(cooldown_ms)))
			return;
	}

	dur = msecs_to_jiffies(boost_ms);
	WRITE_ONCE(last_boost, now);
	WRITE_ONCE(boost_deadline, now + dur);
	queue_work(boost_wq, &boost_work);
	mod_delayed_work(boost_wq, &unboost_work, dur);
}

static void boost_input_event(struct input_handle *handle, unsigned int type,
			      unsigned int code, int value)
{
	cpu_input_boost_kick();
}

static int boost_input_connect(struct input_handler *handler,
			       struct input_dev *dev,
			       const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "cpu_input_boost";

	ret = input_register_handle(handle);
	if (ret)
		goto err_free;

	ret = input_open_device(handle);
	if (ret)
		goto err_unregister;

	return 0;

err_unregister:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void boost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id boost_input_ids[] = {
	/* Multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			 INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
				BIT_MASK(ABS_MT_POSITION_X) |
				BIT_MASK(ABS_MT_POSITION_Y) }
	},
	/* Touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			 INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
				BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) }
	},
	/*
	 * No keypad entry on purpose: Sultan's original boosts on every key too,
	 * but a volume press does not need eight CPUs at their ceiling, and on
	 * this phone the key handler was firing for input that never draws a
	 * frame.
	 */
	{ }
};

static struct input_handler boost_input_handler = {
	.event		= boost_input_event,
	.connect	= boost_input_connect,
	.disconnect	= boost_input_disconnect,
	.name		= "cpu_input_boost",
	.id_table	= boost_input_ids,
};

static int boost_policy_add(struct cpufreq_policy *policy)
{
	struct boost_policy *bp;

	if (policy->cpu >= ARRAY_SIZE(boost_policies))
		return -EINVAL;

	if (READ_ONCE(boost_policies[policy->cpu]))
		return 0;

	bp = kzalloc(sizeof(*bp), GFP_KERNEL);
	if (!bp)
		return -ENOMEM;

	bp->cpu = policy->cpu;

	if (freq_qos_add_request(&policy->constraints, &bp->qos,
				 FREQ_QOS_MIN, 0)) {
		kfree(bp);
		return -EINVAL;
	}

	WRITE_ONCE(boost_policies[policy->cpu], bp);
	return 0;
}

static int boost_policy_notify(struct notifier_block *nb, unsigned long action,
			       void *data)
{
	struct cpufreq_policy *policy = data;

	if (action == CPUFREQ_CREATE_POLICY)
		boost_policy_add(policy);

	return NOTIFY_OK;
}

static struct notifier_block boost_policy_nb = {
	.notifier_call = boost_policy_notify,
};

static int __init cpu_input_boost_init(void)
{
	unsigned int cpu;
	int ret;

	boost_wq = alloc_ordered_workqueue("cpu_input_boost", WQ_UNBOUND);
	if (!boost_wq)
		return -ENOMEM;

	INIT_WORK(&boost_work, boost_work_fn);
	INIT_DELAYED_WORK(&unboost_work, unboost_work_fn);

	/* Policies that already exist never produce a CREATE notification. */
	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

		if (!policy)
			continue;

		boost_policy_add(policy);
		cpufreq_cpu_put(policy);
	}

	ret = cpufreq_register_notifier(&boost_policy_nb,
					CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		pr_err("failed to register cpufreq notifier: %d\n", ret);
		goto err_wq;
	}

	ret = input_register_handler(&boost_input_handler);
	if (ret) {
		pr_err("failed to register input handler: %d\n", ret);
		goto err_notifier;
	}

	pr_info("input boost enabled, %d ms window\n",
		CONFIG_INPUT_BOOST_DURATION_MS);
	return 0;

err_notifier:
	cpufreq_unregister_notifier(&boost_policy_nb, CPUFREQ_POLICY_NOTIFIER);
err_wq:
	destroy_workqueue(boost_wq);
	boost_wq = NULL;
	return ret;
}
late_initcall(cpu_input_boost_init);
