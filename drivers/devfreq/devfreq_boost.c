// SPDX-License-Identifier: GPL-2.0
/*
 * Devfreq (GPU) input boost: hold the GPU's frequency floor up for a short
 * window after touchscreen, touchpad or keypad input.
 *
 * Companion to drivers/cpufreq/cpu_input_boost.c: the same input events, the
 * same window length, but applied to the GPU instead of the CPUs, because a
 * scroll can be limited by either.
 *
 * Original devfreq_boost: Copyright (C) 2018-2019 Sultan Alsawaf
 * <sultan@kerneltoast.com> (kerneltoast/android_kernel_google_floral,
 * drivers/devfreq/devfreq_boost.c). This is a reimplementation of its idea,
 * not a port, because the original depends on three things a GKI kernel does
 * not have:
 *
 *  - msm_drm notifications (dropped, as in cpu_input_boost: input cannot
 *    arrive while the panel is off).
 *  - devfreq_boost's own devfreq_boost.h interface and DEVFREQ_MSM_CPUBW /
 *    DEVFREQ_MAX enumerations, which only exist in kernels carrying the
 *    matching device-side code.
 *  - An exported way to reach a devfreq device. devfreq_class is static in
 *    this tree, so a driver outside drivers/devfreq cannot enumerate instances.
 *
 * What it uses instead is the mechanism devfreq itself uses for its own
 * min_freq sysfs attribute: get_freq_range() reads
 * DEV_PM_QOS_MIN_FREQUENCY from the devfreq device's parent, and clamps the
 * result to the device's maximum ("if (*min_freq > *max_freq) *min_freq =
 * *max_freq"). So a very large minimum request means "run at the top OPP",
 * with no per-device frequency table and no hardcoded numbers.
 */

#define pr_fmt(fmt) "devfreq_boost: " fmt

#include <linux/device.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

/* 9.99 GHz in kHz: larger than any OPP, so devfreq clamps it to the real max. */
#define BOOST_MIN_KHZ	9999999
/* How long to keep looking for the GPU device before giving up. */
#define PROBE_TRIES	60
#define PROBE_INTERVAL_MS 2000

struct devfreq_boost {
	struct device *dev;
	struct dev_pm_qos_request qos;
	bool qos_active;
	unsigned int tries;
	unsigned long deadline;
	unsigned long last_boost;
	struct work_struct probe_work;
	struct delayed_work probe_retry;
	struct work_struct boost_work;
	struct delayed_work unboost_work;
};

static struct devfreq_boost *boost_g;
static struct workqueue_struct *boost_wq;

/* Escape hatches, settable at runtime under /sys/module/devfreq_boost/... */
static unsigned int boost_ms = CONFIG_DEVFREQ_BOOST_DURATION_MS;
module_param(boost_ms, uint, 0644);
MODULE_PARM_DESC(boost_ms, "How long the GPU floor stays raised after input (ms)");

/* Same duty-cycle cap as the CPU driver; a runtime knob, not a measured value. */
static unsigned int cooldown_ms = 200;
module_param(cooldown_ms, uint, 0644);
MODULE_PARM_DESC(cooldown_ms, "Minimum gap between two GPU boosts (ms); 0 = no gap");

/* Off by default for the same reason as the CPU driver; echo 1 to enable. */
static bool enabled;
module_param(enabled, bool, 0644);
MODULE_PARM_DESC(enabled, "Master switch for the GPU input boost (default off)");

static int boost_match(struct device *dev, void *data)
{
	struct devfreq_boost *b = data;

	if (!dev->of_node && !dev_name(dev))
		return 0;

	if ((dev_name(dev) && strstr(dev_name(dev), "kgsl")) ||
	    (dev->of_node && of_device_is_compatible(dev->of_node, "qcom,kgsl-3d0")) ||
	    (dev->of_node && of_device_is_compatible(dev->of_node, "qcom,adreno"))) {
		b->dev = get_device(dev);
		return 1;
	}

	return 0;
}

static void boost_probe_try(struct devfreq_boost *b)
{
	int ret;

	if (b->qos_active)
		return;

	bus_for_each_dev(&platform_bus_type, NULL, b, boost_match);
	if (!b->dev) {
		if (++b->tries <= PROBE_TRIES)
			queue_delayed_work(boost_wq, &b->probe_retry,
					   msecs_to_jiffies(PROBE_INTERVAL_MS));
		else
			pr_warn("no GPU devfreq device found, GPU boost disabled\n");
		return;
	}

	ret = dev_pm_qos_add_request(b->dev, &b->qos,
				     DEV_PM_QOS_MIN_FREQUENCY, 0);
	if (ret) {
		pr_warn("cannot add pm_qos request on %s: %d\n",
			dev_name(b->dev), ret);
		put_device(b->dev);
		b->dev = NULL;
		if (++b->tries <= PROBE_TRIES)
			queue_delayed_work(boost_wq, &b->probe_retry,
					   msecs_to_jiffies(PROBE_INTERVAL_MS));
		return;
	}

	b->qos_active = true;
	pr_info("GPU boost attached to %s\n", dev_name(b->dev));
}

static void boost_probe(struct work_struct *work)
{
	struct devfreq_boost *b = container_of(work, typeof(*b), probe_work);

	boost_probe_try(b);
}

static void boost_probe_retry_fn(struct work_struct *work)
{
	struct devfreq_boost *b = container_of(to_delayed_work(work),
					       typeof(*b), probe_retry);

	boost_probe_try(b);
}

static void boost_apply(bool on)
{
	struct devfreq_boost *b = READ_ONCE(boost_g);

	if (!b || !b->qos_active)
		return;

	dev_pm_qos_update_request(&b->qos, on ? BOOST_MIN_KHZ : 0);
}

static void boost_work_fn(struct work_struct *work)
{
	boost_apply(true);
}

static void unboost_work_fn(struct work_struct *work)
{
	struct devfreq_boost *b = READ_ONCE(boost_g);
	unsigned long deadline;

	if (!b)
		return;

	deadline = READ_ONCE(b->deadline);
	if (time_before(jiffies, deadline)) {
		mod_delayed_work(boost_wq, &b->unboost_work, deadline - jiffies);
		return;
	}

	boost_apply(false);
}

static void boost_kick(void)
{
	struct devfreq_boost *b = READ_ONCE(boost_g);
	unsigned long now = jiffies, dur;
	unsigned long last;

	if (!READ_ONCE(enabled) || !b || !b->qos_active || !boost_wq)
		return;

	if (cooldown_ms) {
		last = READ_ONCE(b->last_boost);
		if (time_before(now, last + msecs_to_jiffies(cooldown_ms)))
			return;
	}

	dur = msecs_to_jiffies(boost_ms);
	WRITE_ONCE(b->last_boost, now);
	WRITE_ONCE(b->deadline, now + dur);
	queue_work(boost_wq, &b->boost_work);
	mod_delayed_work(boost_wq, &b->unboost_work, dur);
}

static void boost_input_event(struct input_handle *handle, unsigned int type,
			      unsigned int code, int value)
{
	boost_kick();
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
	handle->name = "devfreq_boost";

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
	/* No keypad entry: a key press must not put the GPU at its ceiling. */
	{ }
};

static struct input_handler boost_input_handler = {
	.event		= boost_input_event,
	.connect	= boost_input_connect,
	.disconnect	= boost_input_disconnect,
	.name		= "devfreq_boost",
	.id_table	= boost_input_ids,
};

static int __init devfreq_boost_init(void)
{
	struct devfreq_boost *b;
	int ret;

	boost_wq = alloc_ordered_workqueue("devfreq_boost", WQ_UNBOUND);
	if (!boost_wq)
		return -ENOMEM;

	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b) {
		destroy_workqueue(boost_wq);
		return -ENOMEM;
	}

	INIT_WORK(&b->probe_work, boost_probe);
	INIT_DELAYED_WORK(&b->probe_retry, boost_probe_retry_fn);
	INIT_WORK(&b->boost_work, boost_work_fn);
	INIT_DELAYED_WORK(&b->unboost_work, unboost_work_fn);

	WRITE_ONCE(boost_g, b);

	ret = input_register_handler(&boost_input_handler);
	if (ret) {
		pr_err("failed to register input handler: %d\n", ret);
		WRITE_ONCE(boost_g, NULL);
		destroy_workqueue(boost_wq);
		kfree(b);
		return ret;
	}

	/* The GPU may still be probing, so keep looking in the background. */
	queue_work(boost_wq, &b->probe_work);

	pr_info("input boost enabled, %d ms window\n",
		CONFIG_DEVFREQ_BOOST_DURATION_MS);
	return 0;
}
late_initcall(devfreq_boost_init);
