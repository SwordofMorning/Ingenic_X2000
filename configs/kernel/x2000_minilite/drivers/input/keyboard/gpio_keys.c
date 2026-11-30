// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for keys on GPIO lines capable of generating interrupts.
 *
 * Copyright 2005 Phil Blundell
 * Copyright 2010, 2011 David Jander <david@protonic.nl>
 */

#include <linux/module.h>

#include <linux/init.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/pm.h>
#include <linux/reboot.h>
#include <linux/syscalls.h>
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/proc_fs.h>
#include <linux/delay.h>
#include <linux/platform_device.h>
#include <linux/input.h>
#include <linux/gpio_keys.h>
#include <linux/workqueue.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/spinlock.h>
#include <dt-bindings/input/gpio-keys.h>

struct gpio_keys_drvdata;

struct gpio_button_data {
	const struct gpio_keys_button *button;
	struct input_dev *input;
	struct gpio_keys_drvdata *ddata;
	struct gpio_desc *gpiod;

	unsigned short *code;

	struct timer_list release_timer;
	unsigned int release_delay;	/* in msecs, for IRQ-only buttons */

	struct delayed_work work;
	unsigned int software_debounce;	/* in msecs, for GPIO-driven buttons */

	unsigned int irq;
	unsigned int wakeup_trigger_type;
	spinlock_t lock;
	bool disabled;
	bool key_pressed;
	bool suspended;
};

struct gpio_keys_drvdata {
	const struct gpio_keys_platform_data *pdata;
	struct input_dev *input;
	struct mutex disable_lock;
	unsigned short *keymap;

	/* Mini-Lite button timing & zero-idle-cost repeat engine */
	spinlock_t rpt_lock;
	struct timer_list repeat_timer;
	unsigned int repeat_code;
	unsigned int long_press_ms;
	unsigned int power_long_press_ms;
	unsigned int power_force_off_ms;
	unsigned int rep_period_ms;
	unsigned int debounce_ms;
	unsigned int power_poll_ms;
	bool autorepeat;

	/* Two-stage 10s + 3s emergency kernel forced power-off for KEY_POWER */
	struct timer_list power_off_timer;
	struct work_struct power_off_work;
	struct task_struct *emerg_poweroff_task;
	bool emerg_poweroff_req;
	bool power_off_triggered;
	bool shutting_down;
	bool removing;
	unsigned int power_off_stage;

	/* Optional /sys/devices/platform/gpio_keys compat symlink if DT node differs */
	struct kobject *compat_link_parent;

	struct gpio_button_data data[];
};

/*
 * SYSFS interface for enabling/disabling keys and switches:
 *
 * There are 4 attributes under /sys/devices/platform/gpio-keys/
 *	keys [ro]              - bitmap of keys (EV_KEY) which can be
 *	                         disabled
 *	switches [ro]          - bitmap of switches (EV_SW) which can be
 *	                         disabled
 *	disabled_keys [rw]     - bitmap of keys currently disabled
 *	disabled_switches [rw] - bitmap of switches currently disabled
 *
 * Userland can change these values and hence disable event generation
 * for each key (or switch). Disabling a key means its interrupt line
 * is disabled.
 *
 * For example, if we have following switches set up as gpio-keys:
 *	SW_DOCK = 5
 *	SW_CAMERA_LENS_COVER = 9
 *	SW_KEYPAD_SLIDE = 10
 *	SW_FRONT_PROXIMITY = 11
 * This is read from switches:
 *	11-9,5
 * Next we want to disable proximity (11) and dock (5), we write:
 *	11,5
 * to file disabled_switches. Now proximity and dock IRQs are disabled.
 * This can be verified by reading the file disabled_switches:
 *	11,5
 * If we now want to enable proximity (11) switch we write:
 *	5
 * to disabled_switches.
 *
 * We can disable only those keys which don't allow sharing the irq.
 */

/**
 * get_n_events_by_type() - returns maximum number of events per @type
 * @type: type of button (%EV_KEY, %EV_SW)
 *
 * Return value of this function can be used to allocate bitmap
 * large enough to hold all bits for given type.
 */
static int get_n_events_by_type(int type)
{
	BUG_ON(type != EV_SW && type != EV_KEY);

	return (type == EV_KEY) ? KEY_CNT : SW_CNT;
}

/**
 * get_bm_events_by_type() - returns bitmap of supported events per @type
 * @input: input device from which bitmap is retrieved
 * @type: type of button (%EV_KEY, %EV_SW)
 *
 * Return value of this function can be used to allocate bitmap
 * large enough to hold all bits for given type.
 */
static const unsigned long *get_bm_events_by_type(struct input_dev *dev,
						  int type)
{
	BUG_ON(type != EV_SW && type != EV_KEY);

	return (type == EV_KEY) ? dev->keybit : dev->swbit;
}

/**
 * gpio_keys_disable_button() - disables given GPIO button
 * @bdata: button data for button to be disabled
 *
 * Disables button pointed by @bdata. This is done by masking
 * IRQ line. After this function is called, button won't generate
 * input events anymore. Note that one can only disable buttons
 * that don't share IRQs.
 *
 * Make sure that @bdata->disable_lock is locked when entering
 * this function to avoid races when concurrent threads are
 * disabling buttons at the same time.
 */
static void gpio_keys_disable_button(struct gpio_button_data *bdata)
{
	if (!bdata->disabled) {
		/*
		 * Disable IRQ and associated timer/work structure.
		 */
		disable_irq(bdata->irq);

		if (bdata->gpiod)
			cancel_delayed_work_sync(&bdata->work);
		else
			del_timer_sync(&bdata->release_timer);

		bdata->disabled = true;
	}
}

/**
 * gpio_keys_enable_button() - enables given GPIO button
 * @bdata: button data for button to be disabled
 *
 * Enables given button pointed by @bdata.
 *
 * Make sure that @bdata->disable_lock is locked when entering
 * this function to avoid races with concurrent threads trying
 * to enable the same button at the same time.
 */
static void gpio_keys_enable_button(struct gpio_button_data *bdata)
{
	if (bdata->disabled) {
		enable_irq(bdata->irq);
		bdata->disabled = false;
	}
}

/**
 * gpio_keys_attr_show_helper() - fill in stringified bitmap of buttons
 * @ddata: pointer to drvdata
 * @buf: buffer where stringified bitmap is written
 * @type: button type (%EV_KEY, %EV_SW)
 * @only_disabled: does caller want only those buttons that are
 *                 currently disabled or all buttons that can be
 *                 disabled
 *
 * This function writes buttons that can be disabled to @buf. If
 * @only_disabled is true, then @buf contains only those buttons
 * that are currently disabled. Returns 0 on success or negative
 * errno on failure.
 */
static ssize_t gpio_keys_attr_show_helper(struct gpio_keys_drvdata *ddata,
					  char *buf, unsigned int type,
					  bool only_disabled)
{
	int n_events = get_n_events_by_type(type);
	unsigned long *bits;
	ssize_t ret;
	int i;

	bits = bitmap_zalloc(n_events, GFP_KERNEL);
	if (!bits)
		return -ENOMEM;

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bdata = &ddata->data[i];

		if (bdata->button->type != type)
			continue;

		if (only_disabled && !bdata->disabled)
			continue;

		__set_bit(*bdata->code, bits);
	}

	ret = scnprintf(buf, PAGE_SIZE - 1, "%*pbl", n_events, bits);
	buf[ret++] = '\n';
	buf[ret] = '\0';

	bitmap_free(bits);

	return ret;
}

/**
 * gpio_keys_attr_store_helper() - enable/disable buttons based on given bitmap
 * @ddata: pointer to drvdata
 * @buf: buffer from userspace that contains stringified bitmap
 * @type: button type (%EV_KEY, %EV_SW)
 *
 * This function parses stringified bitmap from @buf and disables/enables
 * GPIO buttons accordingly. Returns 0 on success and negative error
 * on failure.
 */
static ssize_t gpio_keys_attr_store_helper(struct gpio_keys_drvdata *ddata,
					   const char *buf, unsigned int type)
{
	int n_events = get_n_events_by_type(type);
	const unsigned long *bitmap = get_bm_events_by_type(ddata->input, type);
	unsigned long *bits;
	ssize_t error;
	int i;

	bits = bitmap_zalloc(n_events, GFP_KERNEL);
	if (!bits)
		return -ENOMEM;

	error = bitmap_parselist(buf, bits, n_events);
	if (error)
		goto out;

	/* First validate */
	if (!bitmap_subset(bits, bitmap, n_events)) {
		error = -EINVAL;
		goto out;
	}

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bdata = &ddata->data[i];

		if (bdata->button->type != type)
			continue;

		if (test_bit(*bdata->code, bits) &&
		    !bdata->button->can_disable) {
			error = -EINVAL;
			goto out;
		}
	}

	mutex_lock(&ddata->disable_lock);

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bdata = &ddata->data[i];

		if (bdata->button->type != type)
			continue;

		if (test_bit(*bdata->code, bits))
			gpio_keys_disable_button(bdata);
		else
			gpio_keys_enable_button(bdata);
	}

	mutex_unlock(&ddata->disable_lock);

out:
	bitmap_free(bits);
	return error;
}

#define ATTR_SHOW_FN(name, type, only_disabled)				\
static ssize_t gpio_keys_show_##name(struct device *dev,		\
				     struct device_attribute *attr,	\
				     char *buf)				\
{									\
	struct platform_device *pdev = to_platform_device(dev);		\
	struct gpio_keys_drvdata *ddata = platform_get_drvdata(pdev);	\
									\
	return gpio_keys_attr_show_helper(ddata, buf,			\
					  type, only_disabled);		\
}

ATTR_SHOW_FN(keys, EV_KEY, false);
ATTR_SHOW_FN(switches, EV_SW, false);
ATTR_SHOW_FN(disabled_keys, EV_KEY, true);
ATTR_SHOW_FN(disabled_switches, EV_SW, true);

/*
 * ATTRIBUTES:
 *
 * /sys/devices/platform/gpio-keys/keys [ro]
 * /sys/devices/platform/gpio-keys/switches [ro]
 */
static DEVICE_ATTR(keys, S_IRUGO, gpio_keys_show_keys, NULL);
static DEVICE_ATTR(switches, S_IRUGO, gpio_keys_show_switches, NULL);

#define ATTR_STORE_FN(name, type)					\
static ssize_t gpio_keys_store_##name(struct device *dev,		\
				      struct device_attribute *attr,	\
				      const char *buf,			\
				      size_t count)			\
{									\
	struct platform_device *pdev = to_platform_device(dev);		\
	struct gpio_keys_drvdata *ddata = platform_get_drvdata(pdev);	\
	ssize_t error;							\
									\
	error = gpio_keys_attr_store_helper(ddata, buf, type);		\
	if (error)							\
		return error;						\
									\
	return count;							\
}

ATTR_STORE_FN(disabled_keys, EV_KEY);
ATTR_STORE_FN(disabled_switches, EV_SW);

/*
 * ATTRIBUTES:
 *
 * /sys/devices/platform/gpio-keys/disabled_keys [rw]
 * /sys/devices/platform/gpio-keys/disables_switches [rw]
 */
static DEVICE_ATTR(disabled_keys, S_IWUSR | S_IRUGO,
		   gpio_keys_show_disabled_keys,
		   gpio_keys_store_disabled_keys);
static DEVICE_ATTR(disabled_switches, S_IWUSR | S_IRUGO,
		   gpio_keys_show_disabled_switches,
		   gpio_keys_store_disabled_switches);

static int gpio_keys_match_evdev_child(struct device *dev, void *data)
{
	const char *name = dev_name(dev);

	(void)data;
	return name && strncmp(name, "event", 5) == 0;
}

static void gpio_keys_get_event_path(struct gpio_keys_drvdata *ddata,
				     char *buf, size_t size)
{
	struct device *edev = NULL;

	if (ddata && ddata->input)
		edev = device_find_child(&ddata->input->dev, NULL,
					 gpio_keys_match_evdev_child);
	if (edev) {
		scnprintf(buf, size, "/dev/input/%s", dev_name(edev));
		put_device(edev);
	} else {
		scnprintf(buf, size, "unbound");
	}
}

static void gpio_keys_stop_repeat(struct gpio_keys_drvdata *ddata)
{
	unsigned long flags;

	if (!ddata)
		return;
	spin_lock_irqsave(&ddata->rpt_lock, flags);
	ddata->repeat_code = 0;
	del_timer(&ddata->repeat_timer);
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
}

static void gpio_keys_repeat_timer_fn(struct timer_list *t)
{
	struct gpio_keys_drvdata *ddata = from_timer(ddata, t, repeat_timer);
	struct input_dev *input = ddata->input;
	unsigned long flags;
	unsigned int code, period_ms;

	spin_lock_irqsave(&ddata->rpt_lock, flags);
	code = ddata->repeat_code;
	period_ms = ddata->rep_period_ms;
	if (ddata->shutting_down || !ddata->autorepeat || !code || !period_ms ||
	    !test_bit(code, input->key)) {
		ddata->repeat_code = 0;
		spin_unlock_irqrestore(&ddata->rpt_lock, flags);
		return;
	}
	mod_timer(&ddata->repeat_timer, jiffies + msecs_to_jiffies(period_ms));
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);

	input_event(input, EV_KEY, code, 2);
	input_sync(input);
}

static void gpio_keys_update_repeat(struct gpio_keys_drvdata *ddata,
				    unsigned int code, bool is_press)
{
	unsigned long flags;
	unsigned int delay_ms;
	int i, pressed_cnt = 0;

	if (!ddata)
		return;

	spin_lock_irqsave(&ddata->rpt_lock, flags);
	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bd = &ddata->data[i];

		if ((bd->button->type ?: EV_KEY) == EV_KEY && bd->key_pressed)
			pressed_cnt++;
	}

	/*
	 * Suppress single-key value=2 autorepeat when released, when disabled,
	 * or when 2+ keys are pressed simultaneously (UI combo-key gesture).
	 */
	if (!is_press || pressed_cnt != 1 || !ddata->autorepeat ||
	    !ddata->rep_period_ms || ddata->power_off_triggered ||
	    ddata->shutting_down) {
		ddata->repeat_code = 0;
		del_timer(&ddata->repeat_timer);
		spin_unlock_irqrestore(&ddata->rpt_lock, flags);
		return;
	}

	delay_ms = (code == KEY_POWER) ?
		   ddata->power_long_press_ms : ddata->long_press_ms;
	if (delay_ms > 0) {
		ddata->repeat_code = code;
		mod_timer(&ddata->repeat_timer,
			  jiffies + msecs_to_jiffies(delay_ms));
	} else {
		ddata->repeat_code = 0;
		del_timer(&ddata->repeat_timer);
	}
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
}

static void gpio_keys_power_off_work_func(struct work_struct *work)
{
	struct gpio_keys_drvdata *ddata =
		container_of(work, struct gpio_keys_drvdata, power_off_work);

	if (READ_ONCE(ddata->removing) || READ_ONCE(ddata->shutting_down))
		return;
#ifndef MODULE
	/* Synchronously flush dirty filesystem pages before power-off (+3s fallback guards hangs) */
	ksys_sync();
#endif
	kernel_power_off();
}

static int gpio_keys_emerg_poweroff_kthread(void *data)
{
	struct gpio_keys_drvdata *ddata = data;

	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (READ_ONCE(ddata->emerg_poweroff_req) ||
		    kthread_should_stop()) {
			__set_current_state(TASK_RUNNING);
			break;
		}
		schedule();
	}
	__set_current_state(TASK_RUNNING);

	if (READ_ONCE(ddata->emerg_poweroff_req) && !kthread_should_stop()) {
		pr_emerg("gpio-keys: graceful shutdown timed out (+3s), forcing hardware poweroff from kthread!\n");
#ifdef CONFIG_SMP
		preempt_disable();
		smp_send_stop();
#endif
		if (pm_power_off) {
			local_irq_disable();
			pm_power_off();
		}
		machine_power_off();
	}

	return 0;
}

static bool gpio_keys_is_power_pressed_atomic(struct gpio_keys_drvdata *ddata)
{
	int i;

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bd = &ddata->data[i];

		if (*bd->code != KEY_POWER || bd->disabled)
			continue;
		if (bd->gpiod && !gpiod_cansleep(bd->gpiod))
			return gpiod_get_value(bd->gpiod) > 0;
		return bd->key_pressed;
	}
	return false;
}

static void gpio_keys_power_off_timer_fn(struct timer_list *t)
{
	struct gpio_keys_drvdata *ddata = from_timer(ddata, t, power_off_timer);
	struct task_struct *emerg_task;
	unsigned long flags;
	unsigned int force_ms;

	spin_lock_irqsave(&ddata->rpt_lock, flags);
	if (ddata->removing) {
		spin_unlock_irqrestore(&ddata->rpt_lock, flags);
		return;
	}
	if (ddata->power_off_stage == 0) {
		if (ddata->shutting_down) {
			spin_unlock_irqrestore(&ddata->rpt_lock, flags);
			return;
		}
		force_ms = ddata->power_force_off_ms;
		if (!force_ms || !gpio_keys_is_power_pressed_atomic(ddata)) {
			spin_unlock_irqrestore(&ddata->rpt_lock, flags);
			return;
		}
		WRITE_ONCE(ddata->power_off_triggered, true);
		ddata->power_off_stage = 1;
		ddata->repeat_code = 0;
		del_timer(&ddata->repeat_timer);
		mod_timer(&ddata->power_off_timer,
			  jiffies + msecs_to_jiffies(3000));
		spin_unlock_irqrestore(&ddata->rpt_lock, flags);

		pr_emerg("gpio-keys: KEY_POWER held >= %u ms, forcing system poweroff (+3s hard fallback)!\n",
			 force_ms);
		queue_work(system_highpri_wq, &ddata->power_off_work);
		return;
	}
	WRITE_ONCE(ddata->emerg_poweroff_req, true);
	emerg_task = ddata->emerg_poweroff_task;
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);

	if (emerg_task) {
		wake_up_process(emerg_task);
		return;
	}

	pr_emerg("gpio-keys: graceful shutdown timed out (+3s), invoking direct pm_power_off()!\n");
	if (pm_power_off) {
		local_irq_disable();
		pm_power_off();
	}
}

static void gpio_keys_update_power_off(struct gpio_keys_drvdata *ddata,
				       unsigned int code, bool is_press)
{
	unsigned long flags;

	if (!ddata || code != KEY_POWER)
		return;

	spin_lock_irqsave(&ddata->rpt_lock, flags);
	if (ddata->power_off_triggered || ddata->shutting_down) {
		spin_unlock_irqrestore(&ddata->rpt_lock, flags);
		return;
	}
	if (is_press) {
		if (ddata->power_force_off_ms >= 3000U) {
			ddata->power_off_stage = 0;
			mod_timer(&ddata->power_off_timer,
				  jiffies + msecs_to_jiffies(ddata->power_force_off_ms));
		} else {
			del_timer(&ddata->power_off_timer);
		}
	} else {
		del_timer(&ddata->power_off_timer);
	}
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
}

static ssize_t long_press_ms_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->long_press_ms);
}

static ssize_t long_press_ms_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	unsigned int val;
	unsigned long flags;
	int ret = kstrtouint(buf, 0, &val);

	if (ret || val > 60000U)
		return -EINVAL;
	spin_lock_irqsave(&ddata->rpt_lock, flags);
	ddata->long_press_ms = val;
	if (ddata->input)
		ddata->input->rep[REP_DELAY] = val;
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
	return count;
}
static DEVICE_ATTR_RW(long_press_ms);

static ssize_t power_long_press_ms_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->power_long_press_ms);
}

static ssize_t power_long_press_ms_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	unsigned int val;
	unsigned long flags;
	int ret = kstrtouint(buf, 0, &val);

	if (ret || val > 60000U)
		return -EINVAL;
	spin_lock_irqsave(&ddata->rpt_lock, flags);
	ddata->power_long_press_ms = val;
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
	return count;
}
static DEVICE_ATTR_RW(power_long_press_ms);

static ssize_t power_force_off_ms_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->power_force_off_ms);
}

static ssize_t power_force_off_ms_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	unsigned int val;
	unsigned long flags;
	int ret = kstrtouint(buf, 0, &val);

	if (ret || (val != 0 && (val < 3000U || val > 60000U)))
		return -EINVAL;
	spin_lock_irqsave(&ddata->rpt_lock, flags);
	ddata->power_force_off_ms = val;
	if (val == 0 && !ddata->power_off_triggered)
		del_timer(&ddata->power_off_timer);
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
	return count;
}
static DEVICE_ATTR_RW(power_force_off_ms);

static ssize_t rep_period_ms_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->rep_period_ms);
}

static ssize_t rep_period_ms_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	unsigned int val;
	unsigned long flags;
	int ret = kstrtouint(buf, 0, &val);

	if (ret || (val != 0 && (val < 10U || val > 5000U)))
		return -EINVAL;
	spin_lock_irqsave(&ddata->rpt_lock, flags);
	ddata->rep_period_ms = val;
	if (ddata->input)
		ddata->input->rep[REP_PERIOD] = val;
	if (val == 0) {
		ddata->repeat_code = 0;
		del_timer(&ddata->repeat_timer);
	}
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
	return count;
}
static DEVICE_ATTR_RW(rep_period_ms);

static ssize_t autorepeat_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->autorepeat ? 1 : 0);
}

static ssize_t autorepeat_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	bool en;
	unsigned long flags;
	int ret = kstrtobool(buf, &en);

	if (ret)
		return ret;
	spin_lock_irqsave(&ddata->rpt_lock, flags);
	ddata->autorepeat = en;
	if (!en) {
		ddata->repeat_code = 0;
		del_timer(&ddata->repeat_timer);
	}
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
	return count;
}
static DEVICE_ATTR_RW(autorepeat);

static ssize_t debounce_ms_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->debounce_ms);
}

static ssize_t debounce_ms_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	unsigned int val;
	int i, ret = kstrtouint(buf, 0, &val);

	if (ret || val > 1000U)
		return -EINVAL;
	mutex_lock(&ddata->disable_lock);
	ddata->debounce_ms = val;
	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		if (ddata->data[i].gpiod)
			ddata->data[i].software_debounce = val;
	}
	mutex_unlock(&ddata->disable_lock);
	return count;
}
static DEVICE_ATTR_RW(debounce_ms);

static ssize_t power_poll_ms_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ddata->power_poll_ms);
}

static ssize_t power_poll_ms_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	unsigned int val;
	int ret = kstrtouint(buf, 0, &val);

	if (ret || val < 10U || val > 1000U)
		return -EINVAL;
	mutex_lock(&ddata->disable_lock);
	ddata->power_poll_ms = val;
	mutex_unlock(&ddata->disable_lock);
	return count;
}
static DEVICE_ATTR_RW(power_poll_ms);

static ssize_t event_dev_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	char path[32];

	gpio_keys_get_event_path(ddata, path, sizeof(path));
	return scnprintf(buf, PAGE_SIZE, "%s\n", path);
}
static DEVICE_ATTR_RO(event_dev);

static int gpio_keys_live_pressed(struct gpio_button_data *bd)
{
	if (bd->disabled)
		return 0;
	if (bd->gpiod) {
		int s = gpiod_get_value_cansleep(bd->gpiod);

		return (s > 0) ? 1 : 0;
	}
	return bd->key_pressed ? 1 : 0;
}

static ssize_t key_state_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	int up = 0, down = 0, menu = 0, power = 0;
	unsigned int mask = 0;
	int i;

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bd = &ddata->data[i];
		int pressed = gpio_keys_live_pressed(bd);

		if (pressed)
			mask |= (1U << i);
		switch (*bd->code) {
		case KEY_UP:    up = pressed; break;
		case KEY_DOWN:  down = pressed; break;
		case KEY_MENU:  menu = pressed; break;
		case KEY_POWER: power = pressed; break;
		default: break;
		}
	}

	return scnprintf(buf, PAGE_SIZE,
			 "up=%d down=%d menu=%d power=%d mask=0x%X\n",
			 up, down, menu, power, mask);
}
static DEVICE_ATTR_RO(key_state);

static ssize_t status_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	char evpath[32];
	ssize_t len = 0;
	int i;

	gpio_keys_get_event_path(ddata, evpath, sizeof(evpath));
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"event_dev=%s nbuttons=%d autorepeat=%d\n"
		"long_press_ms=%u power_long_press_ms=%u power_force_off_ms=%u rep_period_ms=%u\n"
		"debounce_ms=%u power_poll_ms=%u\n",
		evpath, ddata->pdata->nbuttons, ddata->autorepeat ? 1 : 0,
		ddata->long_press_ms, ddata->power_long_press_ms,
		ddata->power_force_off_ms, ddata->rep_period_ms,
		ddata->debounce_ms, ddata->power_poll_ms);

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bd = &ddata->data[i];

		len += scnprintf(buf + len, PAGE_SIZE - len,
			"key[%d]: label=%s code=%u pressed=%d mode=%s interval_ms=%u\n",
			i, bd->button->desc ? bd->button->desc : "none",
			*bd->code, gpio_keys_live_pressed(bd),
			bd->gpiod ? "gpio-irq" : "irq",
			bd->software_debounce);
	}
	return len;
}
static DEVICE_ATTR_RO(status);

static struct attribute *gpio_keys_attrs[] = {
	&dev_attr_keys.attr,
	&dev_attr_switches.attr,
	&dev_attr_disabled_keys.attr,
	&dev_attr_disabled_switches.attr,
	&dev_attr_long_press_ms.attr,
	&dev_attr_power_long_press_ms.attr,
	&dev_attr_power_force_off_ms.attr,
	&dev_attr_rep_period_ms.attr,
	&dev_attr_autorepeat.attr,
	&dev_attr_debounce_ms.attr,
	&dev_attr_power_poll_ms.attr,
	&dev_attr_event_dev.attr,
	&dev_attr_key_state.attr,
	&dev_attr_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(gpio_keys);

static void gpio_keys_gpio_report_event(struct gpio_button_data *bdata)
{
	const struct gpio_keys_button *button = bdata->button;
	struct input_dev *input = bdata->input;
	unsigned int type = button->type ?: EV_KEY;
	int state;

	state = gpiod_get_value_cansleep(bdata->gpiod);
	if (state < 0) {
		dev_err(input->dev.parent,
			"failed to get gpio state: %d\n", state);
		return;
	}

	if (type == EV_ABS) {
		if (state)
			input_event(input, type, button->code, button->value);
		input_sync(input);
	} else {
		bool pressed = !!state;
		bool changed = (bdata->key_pressed != pressed);

		bdata->key_pressed = pressed;
		input_event(input, type, *bdata->code, pressed ? 1 : 0);
		input_sync(input);
		if (changed && type == EV_KEY && bdata->ddata) {
			gpio_keys_update_repeat(bdata->ddata, *bdata->code, pressed);
			gpio_keys_update_power_off(bdata->ddata, *bdata->code, pressed);
		}
	}
}

static void gpio_keys_gpio_work_func(struct work_struct *work)
{
	struct gpio_button_data *bdata =
		container_of(work, struct gpio_button_data, work.work);

	gpio_keys_gpio_report_event(bdata);

	if (bdata->button->wakeup)
		pm_relax(bdata->input->dev.parent);
}

static irqreturn_t gpio_keys_gpio_isr(int irq, void *dev_id)
{
	struct gpio_button_data *bdata = dev_id;

	BUG_ON(irq != bdata->irq);

	if (bdata->ddata && READ_ONCE(bdata->ddata->shutting_down))
		return IRQ_HANDLED;

	if (bdata->button->wakeup) {
		const struct gpio_keys_button *button = bdata->button;

		pm_stay_awake(bdata->input->dev.parent);
		if (bdata->suspended  &&
		    (button->type == 0 || button->type == EV_KEY)) {
			/*
			 * Simulate wakeup key press in case the key has
			 * already released by the time we got interrupt
			 * handler to run.
			 */
			input_report_key(bdata->input, button->code, 1);
		}
	}

	mod_delayed_work(system_wq,
			 &bdata->work,
			 msecs_to_jiffies(bdata->software_debounce));

	return IRQ_HANDLED;
}

static void gpio_keys_irq_timer(struct timer_list *t)
{
	struct gpio_button_data *bdata = from_timer(bdata, t, release_timer);
	struct input_dev *input = bdata->input;
	unsigned long flags;

	spin_lock_irqsave(&bdata->lock, flags);
	if (bdata->key_pressed) {
		input_event(input, EV_KEY, *bdata->code, 0);
		input_sync(input);
		bdata->key_pressed = false;
	}
	spin_unlock_irqrestore(&bdata->lock, flags);
}

static irqreturn_t gpio_keys_irq_isr(int irq, void *dev_id)
{
	struct gpio_button_data *bdata = dev_id;
	struct input_dev *input = bdata->input;
	unsigned long flags;

	BUG_ON(irq != bdata->irq);

	spin_lock_irqsave(&bdata->lock, flags);

	if (!bdata->key_pressed) {
		if (bdata->button->wakeup)
			pm_wakeup_event(bdata->input->dev.parent, 0);

		input_event(input, EV_KEY, *bdata->code, 1);
		input_sync(input);

		if (!bdata->release_delay) {
			input_event(input, EV_KEY, *bdata->code, 0);
			input_sync(input);
			goto out;
		}

		bdata->key_pressed = true;
	}

	if (bdata->release_delay)
		mod_timer(&bdata->release_timer,
			jiffies + msecs_to_jiffies(bdata->release_delay));
out:
	spin_unlock_irqrestore(&bdata->lock, flags);
	return IRQ_HANDLED;
}

static void gpio_keys_quiesce_key(void *data)
{
	struct gpio_button_data *bdata = data;

	if (bdata->gpiod)
		cancel_delayed_work_sync(&bdata->work);
	else
		del_timer_sync(&bdata->release_timer);
}

static int gpio_keys_setup_key(struct platform_device *pdev,
				struct input_dev *input,
				struct gpio_keys_drvdata *ddata,
				const struct gpio_keys_button *button,
				int idx,
				struct fwnode_handle *child)
{
	const char *desc = button->desc ? button->desc : "gpio_keys";
	struct device *dev = &pdev->dev;
	struct gpio_button_data *bdata = &ddata->data[idx];
	irq_handler_t isr;
	unsigned long irqflags;
	int irq;
	int error;

	bdata->input = input;
	bdata->ddata = ddata;
	bdata->button = button;
	spin_lock_init(&bdata->lock);

	if (child) {
		bdata->gpiod = devm_fwnode_gpiod_get(dev, child,
						     NULL, GPIOD_IN, desc);
		if (IS_ERR(bdata->gpiod)) {
			error = PTR_ERR(bdata->gpiod);
			if (error == -ENOENT) {
				/*
				 * GPIO is optional, we may be dealing with
				 * purely interrupt-driven setup.
				 */
				bdata->gpiod = NULL;
			} else {
				if (error != -EPROBE_DEFER)
					dev_err(dev, "failed to get gpio: %d\n",
						error);
				return error;
			}
		}
	} else if (gpio_is_valid(button->gpio)) {
		/*
		 * Legacy GPIO number, so request the GPIO here and
		 * convert it to descriptor.
		 */
		unsigned flags = GPIOF_IN;

		if (button->active_low)
			flags |= GPIOF_ACTIVE_LOW;

		error = devm_gpio_request_one(dev, button->gpio, flags, desc);
		if (error < 0) {
			dev_err(dev, "Failed to request GPIO %d, error %d\n",
				button->gpio, error);
			return error;
		}

		bdata->gpiod = gpio_to_desc(button->gpio);
		if (!bdata->gpiod)
			return -EINVAL;
	}

	if (bdata->gpiod) {
		bool active_low = gpiod_is_active_low(bdata->gpiod);

		if (button->debounce_interval) {
			error = gpiod_set_debounce(bdata->gpiod,
					button->debounce_interval * 1000);
			/* use timer if gpiolib doesn't provide debounce */
			if (error < 0)
				bdata->software_debounce =
						button->debounce_interval;
		}
		bdata->key_pressed = (gpiod_get_value_cansleep(bdata->gpiod) > 0);

		if (button->irq) {
			bdata->irq = button->irq;
		} else {
			irq = gpiod_to_irq(bdata->gpiod);
			if (irq < 0) {
				error = irq;
				dev_err(dev,
					"Unable to get irq number for GPIO %d, error %d\n",
					button->gpio, error);
				return error;
			}
			bdata->irq = irq;
		}

		INIT_DELAYED_WORK(&bdata->work, gpio_keys_gpio_work_func);

		isr = gpio_keys_gpio_isr;
		irqflags = IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING;

		switch (button->wakeup_event_action) {
		case EV_ACT_ASSERTED:
			bdata->wakeup_trigger_type = active_low ?
				IRQ_TYPE_EDGE_FALLING : IRQ_TYPE_EDGE_RISING;
			break;
		case EV_ACT_DEASSERTED:
			bdata->wakeup_trigger_type = active_low ?
				IRQ_TYPE_EDGE_RISING : IRQ_TYPE_EDGE_FALLING;
			break;
		case EV_ACT_ANY:
		default:
			/*
			 * For other cases, we are OK letting suspend/resume
			 * not reconfigure the trigger type.
			 */
			break;
		}
	} else {
		if (!button->irq) {
			dev_err(dev, "Found button without gpio or irq\n");
			return -EINVAL;
		}

		bdata->irq = button->irq;

		if (button->type && button->type != EV_KEY) {
			dev_err(dev, "Only EV_KEY allowed for IRQ buttons.\n");
			return -EINVAL;
		}

		bdata->release_delay = button->debounce_interval;
		timer_setup(&bdata->release_timer, gpio_keys_irq_timer, 0);

		isr = gpio_keys_irq_isr;
		irqflags = 0;

		/*
		 * For IRQ buttons, there is no interrupt for release.
		 * So we don't need to reconfigure the trigger type for wakeup.
		 */
	}

	bdata->code = &ddata->keymap[idx];
	*bdata->code = button->code;
	input_set_capability(input, button->type ?: EV_KEY, *bdata->code);

	/*
	 * Install custom action to cancel release timer and
	 * workqueue item.
	 */
	error = devm_add_action(dev, gpio_keys_quiesce_key, bdata);
	if (error) {
		dev_err(dev, "failed to register quiesce action, error: %d\n",
			error);
		return error;
	}

	/*
	 * If platform has specified that the button can be disabled,
	 * we don't want it to share the interrupt line.
	 */
	if (!button->can_disable)
		irqflags |= IRQF_SHARED;

	error = devm_request_any_context_irq(dev, bdata->irq, isr, irqflags,
					     desc, bdata);
	if (error < 0) {
		dev_err(dev, "Unable to claim irq %d; error %d\n",
			bdata->irq, error);
		return error;
	}

	return 0;
}

static void gpio_keys_report_state(struct gpio_keys_drvdata *ddata)
{
	struct input_dev *input = ddata->input;
	int i;

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		struct gpio_button_data *bdata = &ddata->data[i];
		if (bdata->gpiod)
			gpio_keys_gpio_report_event(bdata);
	}
	input_sync(input);
}

static int gpio_keys_open(struct input_dev *input)
{
	struct gpio_keys_drvdata *ddata = input_get_drvdata(input);
	const struct gpio_keys_platform_data *pdata = ddata->pdata;
	int error;

	if (pdata->enable) {
		error = pdata->enable(input->dev.parent);
		if (error)
			return error;
	}

	/* Report current state of buttons that are connected to GPIOs */
	gpio_keys_report_state(ddata);

	return 0;
}

static void gpio_keys_close(struct input_dev *input)
{
	struct gpio_keys_drvdata *ddata = input_get_drvdata(input);
	const struct gpio_keys_platform_data *pdata = ddata->pdata;

	gpio_keys_stop_repeat(ddata);
	if (pdata->disable)
		pdata->disable(input->dev.parent);
}

static int gpio_keys_input_event(struct input_dev *input, unsigned int type,
				 unsigned int code, int value)
{
	struct gpio_keys_drvdata *ddata = input_get_drvdata(input);
	unsigned long flags;

	if (type != EV_REP || !ddata || value < 0)
		return 0;

	spin_lock_irqsave(&ddata->rpt_lock, flags);
	if (code == REP_DELAY)
		ddata->long_press_ms = (unsigned int)value;
	else if (code == REP_PERIOD)
		ddata->rep_period_ms = (unsigned int)value;
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);
	return 0;
}

static void gpio_keys_quiesce_repeat(void *data)
{
	struct gpio_keys_drvdata *ddata = data;
	struct task_struct *emerg_task = NULL;
	unsigned long flags;

	spin_lock_irqsave(&ddata->rpt_lock, flags);
	WRITE_ONCE(ddata->removing, true);
	WRITE_ONCE(ddata->shutting_down, true);
	ddata->repeat_code = 0;
	if (!READ_ONCE(ddata->power_off_triggered)) {
		emerg_task = ddata->emerg_poweroff_task;
		ddata->emerg_poweroff_task = NULL;
	}
	spin_unlock_irqrestore(&ddata->rpt_lock, flags);

	del_timer_sync(&ddata->repeat_timer);
	if (!READ_ONCE(ddata->power_off_triggered))
		del_timer_sync(&ddata->power_off_timer);
	cancel_work_sync(&ddata->power_off_work);
	if (emerg_task)
		kthread_stop(emerg_task);
	if (ddata->compat_link_parent) {
		sysfs_remove_link(ddata->compat_link_parent, "gpio_keys");
		ddata->compat_link_parent = NULL;
	}
}

/*
 * Handlers for alternative sources of platform_data
 */

/*
 * Translate properties into platform_data
 */
static struct gpio_keys_platform_data *
gpio_keys_get_devtree_pdata(struct device *dev)
{
	struct gpio_keys_platform_data *pdata;
	struct gpio_keys_button *button;
	struct fwnode_handle *child;
	int nbuttons;

	nbuttons = device_get_child_node_count(dev);
	if (nbuttons == 0)
		return ERR_PTR(-ENODEV);

	pdata = devm_kzalloc(dev,
			     sizeof(*pdata) + nbuttons * sizeof(*button),
			     GFP_KERNEL);
	if (!pdata)
		return ERR_PTR(-ENOMEM);

	button = (struct gpio_keys_button *)(pdata + 1);

	pdata->buttons = button;
	pdata->nbuttons = nbuttons;

	pdata->rep = device_property_read_bool(dev, "autorepeat");

	device_property_read_string(dev, "label", &pdata->name);

	device_for_each_child_node(dev, child) {
		if (is_of_node(child))
			button->irq =
				irq_of_parse_and_map(to_of_node(child), 0);

		if (fwnode_property_read_u32(child, "linux,code",
					     &button->code)) {
			dev_err(dev, "Button without keycode\n");
			fwnode_handle_put(child);
			return ERR_PTR(-EINVAL);
		}

		fwnode_property_read_string(child, "label", &button->desc);

		if (fwnode_property_read_u32(child, "linux,input-type",
					     &button->type))
			button->type = EV_KEY;

		button->wakeup =
			fwnode_property_read_bool(child, "wakeup-source") ||
			/* legacy name */
			fwnode_property_read_bool(child, "gpio-key,wakeup");

		fwnode_property_read_u32(child, "wakeup-event-action",
					 &button->wakeup_event_action);

		button->can_disable =
			fwnode_property_read_bool(child, "linux,can-disable");

		if (fwnode_property_read_u32(child, "debounce-interval",
					 &button->debounce_interval))
			button->debounce_interval = 5;

		button++;
	}

	return pdata;
}

static const struct of_device_id gpio_keys_of_match[] = {
	{ .compatible = "gpio-keys", },
	{ },
};
MODULE_DEVICE_TABLE(of, gpio_keys_of_match);

static int gpio_keys_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct gpio_keys_platform_data *pdata = dev_get_platdata(dev);
	struct fwnode_handle *child = NULL;
	struct gpio_keys_drvdata *ddata;
	struct input_dev *input;
	int i, error;
	int wakeup = 0;

	if (!pdata) {
		pdata = gpio_keys_get_devtree_pdata(dev);
		if (IS_ERR(pdata))
			return PTR_ERR(pdata);
	}

	ddata = devm_kzalloc(dev, struct_size(ddata, data, pdata->nbuttons),
			     GFP_KERNEL);
	if (!ddata) {
		dev_err(dev, "failed to allocate state\n");
		return -ENOMEM;
	}

	ddata->keymap = devm_kcalloc(dev,
				     pdata->nbuttons, sizeof(ddata->keymap[0]),
				     GFP_KERNEL);
	if (!ddata->keymap)
		return -ENOMEM;

	input = devm_input_allocate_device(dev);
	if (!input) {
		dev_err(dev, "failed to allocate input device\n");
		return -ENOMEM;
	}

	ddata->pdata = pdata;
	ddata->input = input;
	mutex_init(&ddata->disable_lock);
	spin_lock_init(&ddata->rpt_lock);
	timer_setup(&ddata->repeat_timer, gpio_keys_repeat_timer_fn, 0);
	timer_setup(&ddata->power_off_timer, gpio_keys_power_off_timer_fn, 0);
	INIT_WORK(&ddata->power_off_work, gpio_keys_power_off_work_func);
	ddata->long_press_ms = 1000;
	ddata->power_long_press_ms = 1000;
	ddata->power_force_off_ms = 10000;
	ddata->rep_period_ms = 100;
	ddata->debounce_ms = 20;
	ddata->power_poll_ms = 50;
	ddata->autorepeat = pdata->rep;

	for (i = 0; i < pdata->nbuttons; i++) {
		if (pdata->buttons[i].code == KEY_POWER) {
			ddata->emerg_poweroff_task = kthread_create(
				gpio_keys_emerg_poweroff_kthread, ddata,
				"gpio_keys_pwroff");
			if (IS_ERR(ddata->emerg_poweroff_task)) {
				error = PTR_ERR(ddata->emerg_poweroff_task);
				ddata->emerg_poweroff_task = NULL;
				return error;
			}
			sched_set_fifo(ddata->emerg_poweroff_task);
			wake_up_process(ddata->emerg_poweroff_task);
			break;
		}
	}

	error = devm_add_action_or_reset(dev, gpio_keys_quiesce_repeat, ddata);
	if (error)
		return error;

	platform_set_drvdata(pdev, ddata);
	input_set_drvdata(input, ddata);

	input->name = pdata->name ? : "gpio_keys";
	input->phys = "gpio-keys/input0";
	input->dev.parent = dev;
	input->open = gpio_keys_open;
	input->close = gpio_keys_close;
	input->event = gpio_keys_input_event;

	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x0001;
	input->id.product = 0x0001;
	input->id.version = 0x0100;

	input->keycode = ddata->keymap;
	input->keycodesize = sizeof(ddata->keymap[0]);
	input->keycodemax = pdata->nbuttons;

	/*
	 * Pre-set REP_DELAY and REP_PERIOD before input_register_device() so
	 * input.c skips its single-threshold 250ms/33ms timer and lets
	 * gpio_keys drive per-key 1s (normal & power) value=2 repeats.
	 */
	if (pdata->rep) {
		__set_bit(EV_REP, input->evbit);
		input->rep[REP_DELAY] = ddata->long_press_ms;
		input->rep[REP_PERIOD] = ddata->rep_period_ms;
	}

	for (i = 0; i < pdata->nbuttons; i++) {
		const struct gpio_keys_button *button = &pdata->buttons[i];

		if (!dev_get_platdata(dev)) {
			child = device_get_next_child_node(dev, child);
			if (!child) {
				dev_err(dev,
					"missing child device node for entry %d\n",
					i);
				return -EINVAL;
			}
		}

		error = gpio_keys_setup_key(pdev, input, ddata,
					    button, i, child);
		if (error) {
			fwnode_handle_put(child);
			return error;
		}

		if (button->wakeup)
			wakeup = 1;
	}

	fwnode_handle_put(child);

	error = input_register_device(input);
	if (error) {
		dev_err(dev, "Unable to register input device, error: %d\n",
			error);
		return error;
	}

	/* Ensure /sys/devices/platform/gpio_keys always resolves even if DT node is gpio-keys */
	if (dev->parent && strcmp(dev_name(dev), "gpio_keys") != 0) {
		if (sysfs_create_link(&dev->parent->kobj, &dev->kobj,
				      "gpio_keys") == 0)
			ddata->compat_link_parent = &dev->parent->kobj;
	}

	for (i = 0; i < pdata->nbuttons; i++) {
		struct gpio_button_data *bdata = &ddata->data[i];

		if (*bdata->code == KEY_POWER && bdata->key_pressed)
			gpio_keys_update_power_off(ddata, KEY_POWER, true);
	}

	device_init_wakeup(dev, wakeup);

	return 0;
}

static int __maybe_unused
gpio_keys_button_enable_wakeup(struct gpio_button_data *bdata)
{
	int error;

	error = enable_irq_wake(bdata->irq);
	if (error) {
		dev_err(bdata->input->dev.parent,
			"failed to configure IRQ %d as wakeup source: %d\n",
			bdata->irq, error);
		return error;
	}

	if (bdata->wakeup_trigger_type) {
		error = irq_set_irq_type(bdata->irq,
					 bdata->wakeup_trigger_type);
		if (error) {
			dev_err(bdata->input->dev.parent,
				"failed to set wakeup trigger %08x for IRQ %d: %d\n",
				bdata->wakeup_trigger_type, bdata->irq, error);
			disable_irq_wake(bdata->irq);
			return error;
		}
	}

	return 0;
}

static void __maybe_unused
gpio_keys_button_disable_wakeup(struct gpio_button_data *bdata)
{
	int error;

	/*
	 * The trigger type is always both edges for gpio-based keys and we do
	 * not support changing wakeup trigger for interrupt-based keys.
	 */
	if (bdata->wakeup_trigger_type) {
		error = irq_set_irq_type(bdata->irq, IRQ_TYPE_EDGE_BOTH);
		if (error)
			dev_warn(bdata->input->dev.parent,
				 "failed to restore interrupt trigger for IRQ %d: %d\n",
				 bdata->irq, error);
	}

	error = disable_irq_wake(bdata->irq);
	if (error)
		dev_warn(bdata->input->dev.parent,
			 "failed to disable IRQ %d as wake source: %d\n",
			 bdata->irq, error);
}

static int __maybe_unused
gpio_keys_enable_wakeup(struct gpio_keys_drvdata *ddata)
{
	struct gpio_button_data *bdata;
	int error;
	int i;

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		bdata = &ddata->data[i];
		if (bdata->button->wakeup) {
			error = gpio_keys_button_enable_wakeup(bdata);
			if (error)
				goto err_out;
		}
		bdata->suspended = true;
	}

	return 0;

err_out:
	while (i--) {
		bdata = &ddata->data[i];
		if (bdata->button->wakeup)
			gpio_keys_button_disable_wakeup(bdata);
		bdata->suspended = false;
	}

	return error;
}

static void __maybe_unused
gpio_keys_disable_wakeup(struct gpio_keys_drvdata *ddata)
{
	struct gpio_button_data *bdata;
	int i;

	for (i = 0; i < ddata->pdata->nbuttons; i++) {
		bdata = &ddata->data[i];
		bdata->suspended = false;
		if (irqd_is_wakeup_set(irq_get_irq_data(bdata->irq)))
			gpio_keys_button_disable_wakeup(bdata);
	}
}

static int __maybe_unused gpio_keys_suspend(struct device *dev)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	struct input_dev *input = ddata->input;
	int error;

	gpio_keys_stop_repeat(ddata);
	if (device_may_wakeup(dev)) {
		error = gpio_keys_enable_wakeup(ddata);
		if (error)
			return error;
	} else {
		mutex_lock(&input->mutex);
		if (input->users)
			gpio_keys_close(input);
		mutex_unlock(&input->mutex);
	}

	return 0;
}

static int __maybe_unused gpio_keys_resume(struct device *dev)
{
	struct gpio_keys_drvdata *ddata = dev_get_drvdata(dev);
	struct input_dev *input = ddata->input;
	int error = 0;

	if (device_may_wakeup(dev)) {
		gpio_keys_disable_wakeup(ddata);
	} else {
		mutex_lock(&input->mutex);
		if (input->users)
			error = gpio_keys_open(input);
		mutex_unlock(&input->mutex);
	}

	if (error)
		return error;

	gpio_keys_report_state(ddata);
	return 0;
}

static SIMPLE_DEV_PM_OPS(gpio_keys_pm_ops, gpio_keys_suspend, gpio_keys_resume);

static int gpio_keys_remove(struct platform_device *pdev)
{
	struct gpio_keys_drvdata *ddata = platform_get_drvdata(pdev);

	if (ddata)
		gpio_keys_quiesce_repeat(ddata);
	return 0;
}

static void gpio_keys_shutdown(struct platform_device *pdev)
{
	struct gpio_keys_drvdata *ddata = platform_get_drvdata(pdev);
	unsigned long flags;
	int ret;

	if (ddata) {
		spin_lock_irqsave(&ddata->rpt_lock, flags);
		WRITE_ONCE(ddata->shutting_down, true);
		ddata->repeat_code = 0;
		spin_unlock_irqrestore(&ddata->rpt_lock, flags);

		del_timer_sync(&ddata->repeat_timer);
		/*
		 * Keep the +3s emergency hang timer armed when a 10s KEY_POWER
		 * forced shutdown is in progress so hangs in later I2C/eMMC/USB
		 * .shutdown() callbacks still trigger hardware poweroff.
		 */
		if (!READ_ONCE(ddata->power_off_triggered))
			del_timer_sync(&ddata->power_off_timer);
	}

	ret = gpio_keys_suspend(&pdev->dev);
	if (ret)
		dev_err(&pdev->dev, "failed to shutdown\n");
}

static struct platform_driver gpio_keys_device_driver = {
	.probe		= gpio_keys_probe,
	.remove		= gpio_keys_remove,
	.shutdown	= gpio_keys_shutdown,
	.driver		= {
		.name	= "gpio-keys",
		.pm	= &gpio_keys_pm_ops,
		.of_match_table = gpio_keys_of_match,
		.dev_groups	= gpio_keys_groups,
	}
};

static int __init gpio_keys_init(void)
{
	return platform_driver_register(&gpio_keys_device_driver);
}

static void __exit gpio_keys_exit(void)
{
	platform_driver_unregister(&gpio_keys_device_driver);
}

late_initcall(gpio_keys_init);
module_exit(gpio_keys_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Phil Blundell <pb@handhelds.org>");
MODULE_DESCRIPTION("Keyboard driver for GPIOs");
MODULE_ALIAS("platform:gpio-keys");
