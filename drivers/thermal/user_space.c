/*
 *  user_space.c - A simple user space Thermal events notifier
 *
 *  Copyright (C) 2012 Intel Corp
 *  Copyright (C) 2012 Durgadoss R <durgadoss.r@intel.com>
 *
 *  ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; version 2 of the License.
 *
 *  This program is distributed in the hope that it will be useful, but
 *  WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  59 Temple Place, Suite 330, Boston, MA 02111-1307 USA.
 *
 * ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 */

#include <linux/moduleparam.h>
#include <linux/thermal.h>
#include <linux/slab.h>
#include "thermal_core.h"

/*
 * s22: polled zones (the PMIC ADC thermistors, every 5 s) sent one uevent
 * per trip on every poll, even far below the trip.  ueventd and every
 * uevent listener (thermal-engine, health HAL) woke up for each one.  For
 * polled zones, notify only what a trip interrupt would report: the first
 * evaluation, a trip temperature or hysteresis change, every poll while at
 * or above the trip (stock behaviour there), and each change of region
 * (above trip / between trip - hyst and trip / below trip - hyst).
 * Interrupt-driven zones (polling_delay == 0) and events other than
 * THERMAL_EVENT_UNSPECIFIED keep the stock behaviour.
 * /sys/module/thermal_sys/parameters/s22_uevent_filter=0 restores it all.
 *
 * v23 s22_uevent_filter_irq (default N): the same region filter also for
 * interrupt-driven zones (the TSENS sensors with the user_space governor).
 * Their trip interrupts report a region change and still go through; what
 * is dropped is the re-evaluation of every zone after each resume
 * (thermal_pm_notify(PM_POST_SUSPEND), THERMAL_EVENT_UNSPECIFIED), ~10
 * uevents per suspend cycle in the 04-10-2026 forensics, each waking
 * ueventd and the health HAL, when no zone changed region.
 */
#define S22_USPACE_ZONES	64
#define S22_USPACE_TRIPS	4

enum s22_uspace_region { S22_BELOW, S22_BAND, S22_ABOVE };

struct s22_uspace_trip {
	bool valid;
	u8 region;
	int temp;
	int hyst;
};

static struct s22_uspace_trip s22_uspace[S22_USPACE_ZONES][S22_USPACE_TRIPS];

static bool s22_uevent_filter = true;
module_param(s22_uevent_filter, bool, 0644);
static bool s22_uevent_filter_irq = true;	/* v24b: Y by default */
static int s22_uevent_filter_irq_set(const char *val,
				     const struct kernel_param *kp);
static const struct kernel_param_ops s22_uevent_filter_irq_ops = {
	.set = s22_uevent_filter_irq_set,
	.get = param_get_bool,
};
module_param_cb(s22_uevent_filter_irq, &s22_uevent_filter_irq_ops,
		&s22_uevent_filter_irq, 0644);
static unsigned long s22_uevent_sent;
module_param(s22_uevent_sent, ulong, 0444);
static unsigned long s22_uevent_skipped;
module_param(s22_uevent_skipped, ulong, 0444);

/*
 * Interrupt zones are not tracked while s22_uevent_filter_irq is off: on
 * every write, forget them all (polled ones too, harmless: one stock-like
 * notification each) so a stale region never hides a real change.
 */
static int s22_uevent_filter_irq_set(const char *val,
				     const struct kernel_param *kp)
{
	int i, j, rc = param_set_bool(val, kp);

	if (!rc)
		for (i = 0; i < S22_USPACE_ZONES; i++)
			for (j = 0; j < S22_USPACE_TRIPS; j++)
				WRITE_ONCE(s22_uspace[i][j].valid, false);
	return rc;
}

/* Called with tz->lock held. */
static bool s22_uspace_should_notify(struct thermal_zone_device *tz,
				     int trip, int trip_temp, int hyst)
{
	struct s22_uspace_trip *st;
	u8 region;
	bool notify;

	if (!s22_uevent_filter ||
	    (!tz->polling_delay && !READ_ONCE(s22_uevent_filter_irq)) ||
	    tz->notify_event != THERMAL_EVENT_UNSPECIFIED ||
	    tz->id < 0 || tz->id >= S22_USPACE_ZONES ||
	    trip < 0 || trip >= S22_USPACE_TRIPS ||
	    tz->temperature == THERMAL_TEMP_INVALID)
		return true;

	if (tz->temperature >= trip_temp)
		region = S22_ABOVE;
	else if (tz->temperature >= trip_temp - hyst)
		region = S22_BAND;
	else
		region = S22_BELOW;

	st = &s22_uspace[tz->id][trip];
	notify = !st->valid || st->temp != trip_temp || st->hyst != hyst ||
		 st->region != region || region == S22_ABOVE;
	st->valid = true;
	st->region = region;
	st->temp = trip_temp;
	st->hyst = hyst;
	return notify;
}

/**
 * notify_user_space - Notifies user space about thermal events
 * @tz - thermal_zone_device
 * @trip - Trip point index
 *
 * This function notifies the user space through UEvents.
 */
static int notify_user_space(struct thermal_zone_device *tz, int trip)
{
	char *thermal_prop[5];
	int i, trip_temp = 0, hyst = 0;
	bool have_trip;

	have_trip = !tz->ops->get_trip_temp ||
		    !tz->ops->get_trip_temp(tz, trip, &trip_temp);
	if (tz->ops->get_trip_hyst && tz->ops->get_trip_hyst(tz, trip, &hyst))
		hyst = 0;
	if (hyst < 0)
		hyst = 0;

	mutex_lock(&tz->lock);
	if (have_trip && tz->ops->get_trip_temp &&
	    !s22_uspace_should_notify(tz, trip, trip_temp, hyst)) {
		s22_uevent_skipped++;
		mutex_unlock(&tz->lock);
		return 0;
	}
	s22_uevent_sent++;
	thermal_prop[0] = kasprintf(GFP_KERNEL, "NAME=%s", tz->type);
	thermal_prop[1] = kasprintf(GFP_KERNEL, "TEMP=%d", tz->temperature);
	thermal_prop[2] = kasprintf(GFP_KERNEL, "TRIP=%d", trip);
	thermal_prop[3] = kasprintf(GFP_KERNEL, "EVENT=%d", tz->notify_event);
	thermal_prop[4] = NULL;
	kobject_uevent_env(&tz->device.kobj, KOBJ_CHANGE, thermal_prop);
	for (i = 0; i < 4; ++i)
		kfree(thermal_prop[i]);
	mutex_unlock(&tz->lock);
	return 0;
}

static struct thermal_governor thermal_gov_user_space = {
	.name		= "user_space",
	.throttle	= notify_user_space,
};

int thermal_gov_user_space_register(void)
{
	return thermal_register_governor(&thermal_gov_user_space);
}

void thermal_gov_user_space_unregister(void)
{
	thermal_unregister_governor(&thermal_gov_user_space);
}
