/* SPDX-License-Identifier: GPL-2.0 */
/* REVIEW CANDIDATE: Melfas delta-event DT2W, not an F11/S7301 protocol port. */
#ifndef _MELFAS_DT2W_H
#define _MELFAS_DT2W_H
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/bitops.h>
#include <linux/wakelock.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>

struct melfas_dt2w {
 struct mutex lock;
 struct delayed_work timeout_work;
 struct work_struct cable_work;
 struct wake_lock wake;
 struct device *dev;
 struct input_dev *input;
 int *irq;
 bool *running;
 int (*suspend)(struct device *);
 int (*resume)(struct device *);
 void (*release)(void *);
 void *owner;
 bool initialized, enabled, active, screen_off, eligible, charging, armed;
 bool first, down, invalid;
 int cable;
 unsigned int timeout;
 unsigned long deadline, press, last_release;
 unsigned long fingers;
 u16 x, y;
};
static void melfas_dt2w_clear(struct melfas_dt2w *d)
{
 d->fingers = 0;
 d->first = d->down = d->invalid = false;
}
/* IRQ owns recognition state; lifecycle changes synchronize with disable_irq. */
static void melfas_dt2w_packet(struct melfas_dt2w *d, const u8 *buf,
                             int size, int stride, bool palm_valid)
{
 int n;
 unsigned long now = jiffies;
 if (stride < 6 || size <= 0 || size % stride) {
  melfas_dt2w_clear(d);
  return;
 }
 for (n = 0; n < size; n += stride) {
  const u8 *p = buf + n;
  int id = (p[0] & 15) - 1;
  u16 x = p[2] | ((p[1] & 15) << 8);
  u16 y = p[3] | ((p[1] >> 4) << 8);
  bool pressed = p[0] & 0x80;
  unsigned long old = d->fingers;
  if (id < 0 || id >= 10) {
   melfas_dt2w_clear(d);
   return;
  }
  if (pressed) {
   d->fingers |= 1UL << id;
   if (hweight_long(d->fingers) != 1 || (palm_valid && (p[0] & 0x10))) {
    d->first = false;
    d->invalid = true;
   }
   if (!old) {
    if (!d->first || time_after(now, d->last_release + msecs_to_jiffies(400)) ||
        abs((int)x - d->x) > 100 || abs((int)y - d->y) > 100)
     d->first = false;
    d->press = now;
    d->x = x; d->y = y; d->down = true;
   } else if (abs((int)x - d->x) > 100 || abs((int)y - d->y) > 100) {
    d->first = false; d->invalid = true;
   }
  } else {
   d->fingers &= ~(1UL << id);
   /* Duplicate idle releases must not consume a pending first tap. */
   if (!old || d->fingers)
    continue;
   if (d->down && !d->invalid &&
       time_after_eq(now, d->press + msecs_to_jiffies(20)) &&
       time_before_eq(now, d->press + msecs_to_jiffies(180))) {
    if (d->first && time_before_eq(now, d->last_release + msecs_to_jiffies(400))) {
     input_report_key(d->input, KEY_WAKEUP, 1); input_sync(d->input);
     input_report_key(d->input, KEY_WAKEUP, 0); input_sync(d->input);
     d->first = false;
    } else {
     d->first = true; d->last_release = now;
    }
   } else {
    d->first = false;
   }
   d->down = d->invalid = false;
  }
 }
}
/* Caller holds lock. No IRQ handler takes this mutex. */
static void melfas_dt2w_window(struct melfas_dt2w *d)
{
 cancel_delayed_work(&d->timeout_work);
 d->armed = d->active && !d->charging && d->timeout;
 if (d->armed) {
  d->deadline = jiffies + d->timeout * HZ;
  schedule_delayed_work(&d->timeout_work, d->timeout * HZ);
 }
}
static void melfas_dt2w_timeout(struct work_struct *work)
{
 struct melfas_dt2w *d = container_of(work, struct melfas_dt2w, timeout_work.work);
 mutex_lock(&d->lock);
 if (d->screen_off && d->active && !d->charging && d->armed) {
  if (time_before(jiffies, d->deadline)) {
   schedule_delayed_work(&d->timeout_work, d->deadline - jiffies);
  } else {
   d->suspend(d->dev);
   d->active = d->armed = false;
   wake_unlock(&d->wake);
  }
 }
 mutex_unlock(&d->lock);
}
static void melfas_dt2w_cable_work(struct work_struct *work)
{
 struct melfas_dt2w *d = container_of(work, struct melfas_dt2w, cable_work);
 cancel_delayed_work_sync(&d->timeout_work);
 mutex_lock(&d->lock);
 if (d->screen_off) {
  bool charging = d->cable < 0 ? power_supply_is_system_supplied() > 0 : d->cable;
  if (charging == d->charging) {
   /* Repeated battery notifications must not extend the window. */
   if (d->armed)
    schedule_delayed_work(&d->timeout_work,
      time_before(jiffies, d->deadline) ? d->deadline - jiffies : 0);
   goto out;
  }
  d->charging = charging;
  if (d->charging && d->eligible && d->enabled && !d->active) {
   wake_lock(&d->wake);
   /* The original resume enables IRQ: publish the filtered path first. */
   melfas_dt2w_clear(d); d->active = true;
   d->resume(d->dev);
   if (!*d->running) {
    d->active = false; wake_unlock(&d->wake);
   }
  }
  melfas_dt2w_window(d);
 }
out:
 mutex_unlock(&d->lock);
}
static void melfas_dt2w_init(struct melfas_dt2w *d, struct device *dev,
 struct input_dev *input, int *irq, bool *running, void *owner,
 int (*suspend)(struct device *), int (*resume)(struct device *), void (*release)(void *))
{
 mutex_init(&d->lock);
 INIT_DELAYED_WORK(&d->timeout_work, melfas_dt2w_timeout);
 INIT_WORK(&d->cable_work, melfas_dt2w_cable_work);
 wake_lock_init(&d->wake, WAKE_LOCK_SUSPEND, "melfas_dt2w");
 d->dev = dev; d->input = input; d->irq = irq; d->running = running;
 d->owner = owner; d->suspend = suspend; d->resume = resume; d->release = release;
 d->timeout = 300; d->cable = -1; d->initialized = true;
 input_set_capability(input, EV_KEY, KEY_WAKEUP);
}
static void melfas_dt2w_destroy(struct melfas_dt2w *d)
{
 if (!d->initialized) return;
 cancel_work_sync(&d->cable_work);
 cancel_delayed_work_sync(&d->timeout_work);
 wake_unlock(&d->wake); wake_lock_destroy(&d->wake);
 d->initialized = false;
}
static void melfas_dt2w_blank(struct melfas_dt2w *d)
{
 mutex_lock(&d->lock);
 d->screen_off = true; d->eligible = *d->running;
 d->charging = d->cable < 0 ? power_supply_is_system_supplied() > 0 : d->cable;
 if (d->enabled && d->eligible) {
  wake_lock(&d->wake);
  disable_irq(*d->irq); d->release(d->owner); melfas_dt2w_clear(d);
  d->active = true; melfas_dt2w_window(d); enable_irq(*d->irq);
 } else {
  d->suspend(d->dev);
 }
 mutex_unlock(&d->lock);
}
static void melfas_dt2w_unblank(struct melfas_dt2w *d)
{
 cancel_work_sync(&d->cable_work);
 cancel_delayed_work_sync(&d->timeout_work);
 mutex_lock(&d->lock);
 d->screen_off = false; d->armed = false;
 if (d->active) {
  disable_irq(*d->irq); d->active = false; melfas_dt2w_clear(d); enable_irq(*d->irq);
 }
 d->resume(d->dev); wake_unlock(&d->wake);
 mutex_unlock(&d->lock);
}
/* Expand after the driver's mms_ts_info definition; factory tsp retains drvdata. */
#define MELFAS_DT2W_ATTRIBUTES \
static ssize_t dt2w_enable_show(struct device *dev, struct device_attribute *a, char *buf) \
{ struct mms_ts_info *i = dev_get_drvdata(dev); return scnprintf(buf, PAGE_SIZE, "%u\n", i->dt2w.enabled); } \
static ssize_t dt2w_enable_store(struct device *dev, struct device_attribute *a, const char *buf, size_t count) \
{ struct mms_ts_info *i = dev_get_drvdata(dev); unsigned int v; if (kstrtouint(buf, 10, &v) || v > 1) return -EINVAL; \
 mutex_lock(&i->dt2w.lock); i->dt2w.enabled = v; mutex_unlock(&i->dt2w.lock); return count; } \
static ssize_t dt2w_timeout_show(struct device *dev, struct device_attribute *a, char *buf) \
{ struct mms_ts_info *i = dev_get_drvdata(dev); return scnprintf(buf, PAGE_SIZE, "%u\n", i->dt2w.timeout); } \
static ssize_t dt2w_timeout_store(struct device *dev, struct device_attribute *a, const char *buf, size_t count) \
{ struct mms_ts_info *i = dev_get_drvdata(dev); unsigned int v; if (kstrtouint(buf, 10, &v) || v > 86400) return -EINVAL; \
 mutex_lock(&i->dt2w.lock); i->dt2w.timeout = v; mutex_unlock(&i->dt2w.lock); return count; } \
static DEVICE_ATTR(dt2w_enable, 0664, dt2w_enable_show, dt2w_enable_store); \
static DEVICE_ATTR(dt2w_timeout, 0664, dt2w_timeout_show, dt2w_timeout_store)
#endif
