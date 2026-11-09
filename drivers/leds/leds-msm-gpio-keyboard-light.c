/*
 * GPIO keypad backlight for the CAT S22 Flip.
 *
 * Copyright (c) 2013-2014, 2017, 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2026 cat-s22 (CAT S22 Flip changes)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * Reimplementation of the "qcom,leds-gpio-keyboard_light" driver found in
 * the stock S22 v30 kernel, which is a trimmed copy of leds-msm-gpio-flash.c
 * (same strings and helper names). Behaviour recovered from its
 * disassembly: one GPIO from "qcom,keyboard_light", LED name from
 * "linux,name", trigger from "linux,default-trigger" (default "none"),
 * max_brightness 255, any brightness > 0 drives the GPIO high, registered
 * at late_initcall. Userspace writes /sys/class/leds/keyboard_light/brightness
 * (chowned to system by the vendor init.target.rc).
 *
 * S22 addition: the LineageOS light HAL publishes no keyboard/button light,
 * so nothing in userspace drives it. With follow_lid=Y (default) the driver
 * drives it itself: on while the lid is open and the primary display (fb0)
 * is unblanked, off otherwise. The lid state comes from the hall driver via
 * s22_kbd_light_lid(); the display state from FB_EVENT_BLANK on fb0.
 * Manual brightness writes still work and last until the next lid/blank
 * change; follow_lid=N hands the light back to userspace.
 *
 * v23 kbl_timeout_ms (v24 default 5000, v26 8000; 0 = the rule above): with N > 0 the light
 * also needs a recent key: it goes on at a press of the matrix keypad and
 * off N ms after the last press, and stays off with the lid closed or fb0
 * blanked.  A press with fb0 blanked (the one that wakes the screen) only
 * stores its time: at unblank the light goes on for what is left of the N
 * ms.  The input handler that sees the keypad is registered only while
 * N > 0, and no work is queued with fb0 blanked or the lid closed.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/leds.h>
#include <linux/platform_device.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/fb.h>
#include <linux/mutex.h>
#include <linux/moduleparam.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define LED_GPIO_KBD_DRIVER_NAME	"qcom,leds-gpio-keyboard_light"
#define LED_TRIGGER_DEFAULT		"none"

struct led_gpio_kbd_data {
	int gpio;
	int brightness;
	struct led_classdev cdev;
	struct notifier_block fb_notif;
};

static DEFINE_MUTEX(kbd_auto_lock);
static struct led_gpio_kbd_data *kbd_auto_led;
static int kbd_lid_open = -1;	/* -1 until the hall driver reports */
static bool kbd_fb_on = true;	/* fb0 is unblanked at boot */
static bool follow_lid = true;

/* v24: 5000 by default (K0 16-10-2026: the light costs 28 mA); v26: 8000 (Axel 19-10) */
static unsigned int kbl_timeout_ms = 8000;
static bool kbd_ready;			/* probe done: handler may register */
static bool kbd_handler_on;
static bool kbd_recent;			/* a key within kbl_timeout_ms */
static unsigned long kbd_last_key;	/* jiffies of the last press */
static bool kbd_key_seen;
static unsigned int kbd_key_n, kbd_off_n;
static void kbd_key_fn(struct work_struct *work);
static void kbd_off_fn(struct work_struct *work);
static DECLARE_WORK(kbd_key_work, kbd_key_fn);
static DECLARE_DELAYED_WORK(kbd_off_work, kbd_off_fn);

/*
 * N (default): a 0 written to brightness from userspace changes nothing
 * for the keypress light.  Y: with fb0 unblanked it keeps the light off
 * until the next lid or fb0 blank change, or until userspace writes a
 * value above 0.
 */
static bool userspace_zero_inhibits;
module_param(userspace_zero_inhibits, bool, 0644);
MODULE_PARM_DESC(userspace_zero_inhibits,
	"a 0 written to brightness with fb0 on keeps the keypress light off until the next lid/fb0 change or a write above 0 (default N)");
static bool kbd_userspace_inhibit;

static void led_gpio_brightness_set(struct led_classdev *led_cdev,
				    enum led_brightness value);

static void kbd_auto_apply_locked(void)
{
	bool on;

	if (!kbd_auto_led || !follow_lid || kbd_lid_open < 0)
		return;
	on = kbd_lid_open && kbd_fb_on;
	if (on && kbl_timeout_ms)
		on = kbd_recent && !kbd_userspace_inhibit;
	if (!!kbd_auto_led->brightness == on)
		return;
	/* the driver function, not led_set_brightness(): the userspace hook
	 * below takes kbd_auto_lock, which every caller here already holds */
	led_gpio_brightness_set(&kbd_auto_led->cdev, on ? LED_FULL : LED_OFF);
	pr_info("keyboard_light: lid %s, fb0 %s -> %s\n",
		kbd_lid_open ? "open" : "closed", kbd_fb_on ? "on" : "off",
		on ? "on" : "off");
}

/* Time left of the window opened by the last press, 0 = closed. */
static unsigned long kbd_left_locked(void)
{
	unsigned long due;

	if (!kbl_timeout_ms || !kbd_key_seen)
		return 0;
	due = kbd_last_key + msecs_to_jiffies(kbl_timeout_ms);
	return time_before(jiffies, due) ? due - jiffies : 0;
}

/* Lid, fb0 or timeout changed: recompute the window, arm or drop the off. */
static void kbd_window_locked(void)
{
	unsigned long left = 0;

	if (kbl_timeout_ms && kbd_lid_open == 1 && kbd_fb_on)
		left = kbd_left_locked();
	kbd_recent = left != 0;
	if (left)
		mod_delayed_work(system_wq, &kbd_off_work, left);
	else
		cancel_delayed_work(&kbd_off_work);
}

static void kbd_key_fn(struct work_struct *work)
{
	mutex_lock(&kbd_auto_lock);
	if (kbl_timeout_ms && follow_lid && kbd_lid_open == 1 && kbd_fb_on) {
		kbd_window_locked();
		kbd_auto_apply_locked();
	}
	mutex_unlock(&kbd_auto_lock);
}

static void kbd_off_fn(struct work_struct *work)
{
	mutex_lock(&kbd_auto_lock);
	kbd_window_locked();	/* re-arms if a press came meanwhile */
	if (!kbd_recent)
		kbd_off_n++;
	kbd_auto_apply_locked();
	mutex_unlock(&kbd_auto_lock);
}

/* Input core, dev->event_lock held: timestamp and queue only. */
static void kbd_input_event(struct input_handle *handle, unsigned int type,
			    unsigned int code, int value)
{
	if (type != EV_KEY || !value)
		return;
	WRITE_ONCE(kbd_last_key, jiffies);
	WRITE_ONCE(kbd_key_seen, true);
	kbd_key_n++;
	if (READ_ONCE(follow_lid) && READ_ONCE(kbd_fb_on) &&
	    READ_ONCE(kbd_lid_open) == 1)
		schedule_work(&kbd_key_work);
}

static int kbd_input_connect(struct input_handler *handler,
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
	handle->name = "keyboard_light";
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

static void kbd_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

/* the matrix keypad: the only input device with KEY_NUMERIC_POUND */
static const struct input_device_id kbd_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			 INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_NUMERIC_POUND)] =
			    BIT_MASK(KEY_NUMERIC_POUND) },
	},
	{ },
};

static struct input_handler kbd_input_handler = {
	.event = kbd_input_event,
	.connect = kbd_input_connect,
	.disconnect = kbd_input_disconnect,
	.name = "keyboard_light",
	.id_table = kbd_input_ids,
};

static void kbd_handler_sync_locked(void)
{
	bool want = kbd_ready && kbl_timeout_ms;

	if (want == kbd_handler_on)
		return;
	if (want) {
		if (!input_register_handler(&kbd_input_handler))
			kbd_handler_on = true;
	} else {
		input_unregister_handler(&kbd_input_handler);
		kbd_handler_on = false;
	}
}

static int kbl_timeout_ms_set(const char *val, const struct kernel_param *kp)
{
	int rc;

	mutex_lock(&kbd_auto_lock);
	rc = param_set_uint(val, kp);
	if (!rc) {
		kbd_handler_sync_locked();
		kbd_window_locked();
		kbd_auto_apply_locked();
	}
	mutex_unlock(&kbd_auto_lock);
	return rc;
}

static const struct kernel_param_ops kbl_timeout_ms_ops = {
	.set = kbl_timeout_ms_set,
	.get = param_get_uint,
};
module_param_cb(kbl_timeout_ms, &kbl_timeout_ms_ops, &kbl_timeout_ms, 0644);
MODULE_PARM_DESC(kbl_timeout_ms,
	"light on at a keypad press, off this long after the last (0 = lid+fb0 rule)");

static int kbl_state_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"handler %d\nlid %d\nfb0 %d\nrecent %d\nled %d\nkeys %u\n"
		"timeouts %u\ninhibit %d\n", kbd_handler_on, READ_ONCE(kbd_lid_open),
		READ_ONCE(kbd_fb_on), READ_ONCE(kbd_recent),
		kbd_auto_led ? !!kbd_auto_led->brightness : -1,
		kbd_key_n, kbd_off_n, READ_ONCE(kbd_userspace_inhibit));
}

static const struct kernel_param_ops kbl_state_ops = {
	.get = kbl_state_get,
};
module_param_cb(kbl_state, &kbl_state_ops, NULL, 0444);

static int follow_lid_set(const char *val, const struct kernel_param *kp)
{
	int rc;

	mutex_lock(&kbd_auto_lock);
	rc = param_set_bool(val, kp);
	if (!rc)
		kbd_auto_apply_locked();
	mutex_unlock(&kbd_auto_lock);
	return rc;
}

static const struct kernel_param_ops follow_lid_ops = {
	.set = follow_lid_set,
	.get = param_get_bool,
};
module_param_cb(follow_lid, &follow_lid_ops, &follow_lid, 0644);
MODULE_PARM_DESC(follow_lid,
	"drive the light from lid open + fb0 unblanked (N: userspace only)");

/* Called by the hall driver from its work function and probe; may sleep. */
void s22_kbd_light_lid(int open)
{
	mutex_lock(&kbd_auto_lock);
	WRITE_ONCE(kbd_lid_open, !!open);
	kbd_userspace_inhibit = false;
	if (kbl_timeout_ms)
		kbd_window_locked();
	kbd_auto_apply_locked();
	mutex_unlock(&kbd_auto_lock);
}

static int kbd_fb_notifier_cb(struct notifier_block *nb, unsigned long event,
			      void *data)
{
	struct fb_event *evdata = data;

	if (event != FB_EVENT_BLANK || !evdata || !evdata->info ||
	    !evdata->data || evdata->info->node != 0)
		return 0;

	mutex_lock(&kbd_auto_lock);
	WRITE_ONCE(kbd_fb_on, *(int *)evdata->data == FB_BLANK_UNBLANK);
	kbd_userspace_inhibit = false;
	if (kbl_timeout_ms)
		kbd_window_locked();
	kbd_auto_apply_locked();
	mutex_unlock(&kbd_auto_lock);
	return 0;
}

static void led_gpio_brightness_set(struct led_classdev *led_cdev,
				    enum led_brightness value)
{
	struct led_gpio_kbd_data *led =
		container_of(led_cdev, struct led_gpio_kbd_data, cdev);
	int rc;

	rc = gpio_direction_output(led->gpio, value > LED_OFF ? 1 : 0);
	if (rc) {
		pr_err("%s: Failed to set gpio %d\n", __func__, led->gpio);
		return;
	}
	led->brightness = value;
}

static void kbd_userspace_brightness_set(struct led_classdev *led_cdev,
					 enum led_brightness value)
{
	mutex_lock(&kbd_auto_lock);
	if (value > LED_OFF)
		kbd_userspace_inhibit = false;
	else if (userspace_zero_inhibits && kbd_fb_on)
		kbd_userspace_inhibit = true;
	mutex_unlock(&kbd_auto_lock);
	led_gpio_brightness_set(led_cdev, value);
}

static enum led_brightness led_gpio_brightness_get(struct led_classdev *led_cdev)
{
	struct led_gpio_kbd_data *led =
		container_of(led_cdev, struct led_gpio_kbd_data, cdev);

	return led->brightness;
}

static int led_gpio_keyboard_light_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	struct led_gpio_kbd_data *led;
	const char *temp_str;
	int rc;

	led = devm_kzalloc(&pdev->dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->cdev.default_trigger = LED_TRIGGER_DEFAULT;
	rc = of_property_read_string(node, "linux,default-trigger", &temp_str);
	if (!rc)
		led->cdev.default_trigger = temp_str;

	led->gpio = of_get_named_gpio(node, "qcom,keyboard_light", 0);
	if (led->gpio < 0) {
		dev_err(&pdev->dev,
			"Looking up %s property in node %s failed. rc =  %d\n",
			"qcom,keyboard_light", node->full_name, led->gpio);
		return led->gpio;
	}

	rc = devm_gpio_request(&pdev->dev, led->gpio, "keyboard_light");
	if (rc) {
		dev_err(&pdev->dev, "%s: Failed to request gpio %d,rc = %d\n",
			__func__, led->gpio, rc);
		return rc;
	}

	rc = of_property_read_string(node, "linux,name", &led->cdev.name);
	if (rc) {
		dev_err(&pdev->dev, "%s: Failed to read linux name. rc = %d\n",
			__func__, rc);
		return rc;
	}

	platform_set_drvdata(pdev, led);
	led->cdev.max_brightness = LED_FULL;
	led->cdev.brightness_set = kbd_userspace_brightness_set;
	led->cdev.brightness_get = led_gpio_brightness_get;

	rc = led_classdev_register(&pdev->dev, &led->cdev);
	if (rc) {
		dev_err(&pdev->dev, "%s: Failed to register led dev. rc = %d\n",
			__func__, rc);
		return rc;
	}

	led->fb_notif.notifier_call = kbd_fb_notifier_cb;
	rc = fb_register_client(&led->fb_notif);
	if (rc)
		dev_warn(&pdev->dev, "fb notifier failed (%d): lid only\n", rc);

	mutex_lock(&kbd_auto_lock);
	kbd_auto_led = led;
	kbd_ready = true;
	kbd_handler_sync_locked();
	if (kbl_timeout_ms)
		kbd_window_locked();
	kbd_auto_apply_locked();
	mutex_unlock(&kbd_auto_lock);

	return 0;
}

static int led_gpio_keyboard_light_remove(struct platform_device *pdev)
{
	struct led_gpio_kbd_data *led = platform_get_drvdata(pdev);

	fb_unregister_client(&led->fb_notif);
	mutex_lock(&kbd_auto_lock);
	kbd_auto_led = NULL;
	kbd_ready = false;
	kbd_handler_sync_locked();
	mutex_unlock(&kbd_auto_lock);
	cancel_work_sync(&kbd_key_work);
	cancel_delayed_work_sync(&kbd_off_work);
	led_classdev_unregister(&led->cdev);
	return 0;
}

static const struct of_device_id led_gpio_keyboard_light_of_match[] = {
	{ .compatible = LED_GPIO_KBD_DRIVER_NAME, },
	{ },
};
MODULE_DEVICE_TABLE(of, led_gpio_keyboard_light_of_match);

static struct platform_driver led_gpio_keyboard_light_driver = {
	.probe = led_gpio_keyboard_light_probe,
	.remove = led_gpio_keyboard_light_remove,
	.driver = {
		.name = LED_GPIO_KBD_DRIVER_NAME,
		.owner = THIS_MODULE,
		.of_match_table = led_gpio_keyboard_light_of_match,
	},
};

static int __init led_gpio_keyboard_light_init(void)
{
	return platform_driver_register(&led_gpio_keyboard_light_driver);
}

static void __exit led_gpio_keyboard_light_exit(void)
{
	platform_driver_unregister(&led_gpio_keyboard_light_driver);
}

late_initcall(led_gpio_keyboard_light_init);
module_exit(led_gpio_keyboard_light_exit);

MODULE_DESCRIPTION("GPIO keypad backlight (CAT S22 Flip)");
MODULE_LICENSE("GPL v2");
