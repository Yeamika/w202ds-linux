// SPDX-License-Identifier: GPL-2.0-only
/* Main-only charging limits, protection and requested operating mode. */
#include <linux/jiffies.h>
#include "charger.h"

#define CHARGE_FAULT_MASK	0x30
#define CHARGE_FAULT_INPUT	0x10
#define CHARGE_FAULT_TIMER	0x30
#define CHARGE_FAULT_HARD	0xc8 /* Watchdog, boost and battery OVP. */
#define REPLUG_SETTLE_MS	1500
#define VBUS_OFF_UV		800000
#define VBUS_ON_UV		4000000
/* Match the W202DS fuel gauge's DT full thresholds; give its 30 s
 * calibration time to finish before dropping CHG_CONFIG. Start a new
 * cycle 100 mV below the 4.4 V regulation target, after sustained droop.
 */
#define FULL_VOLTAGE_UV		4330000
#define FULL_CURRENT_UA		120000
#define FULL_DISCHARGE_UA	(-5000)
#define RECHARGE_VOLTAGE_UV	4300000
#define CYCLE_SETTLE_MS		60000
#define CYCLE_MAX_GAP_MS	10000

enum replug_sample {
	REPLUG_UNKNOWN,
	REPLUG_OFF,
	REPLUG_ON,
};

static enum replug_sample replug_sample_locked(struct w202_bq *bq)
{
	int cable, present, online, uv, status, input;

	if (!bq->extcon)
		return REPLUG_UNKNOWN;
	cable = extcon_get_state(bq->extcon, EXTCON_USB);
	if (cable < 0 ||
	    w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_PRESENT, &present) ||
	    w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_ONLINE, &online) ||
	    w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv))
		return REPLUG_UNKNOWN;
	status = i2c_smbus_read_byte_data(bq->client, 8);
	input = i2c_smbus_read_byte_data(bq->client, 10);
	if (status < 0 || input < 0)
		return REPLUG_UNKNOWN;
	/* The GPIO extcon follows VBUS, which also drops during PD hard reset.
	 * Require the independent PMIC CC detector to report detach as well.
	 */
	if (!cable && !present && !online && uv >= 0 && uv < VBUS_OFF_UV &&
	    !(status & BIT(2)) && !(input & BIT(7)))
		return REPLUG_OFF;
	if (cable && present && online && uv >= VBUS_ON_UV &&
	    uv <= bq->max_input_uv * 11 / 10 && (status & BIT(2)) &&
	    (input & BIT(7)) && !bq->pps_inhibited)
		return REPLUG_ON;
	return REPLUG_UNKNOWN;
}

static bool replug_ready_locked(struct w202_bq *bq)
{
	enum replug_sample sample = replug_sample_locked(bq);
	unsigned long now = jiffies;
	bool settled = !time_before(now, bq->replug_since + msecs_to_jiffies(REPLUG_SETTLE_MS));

	switch (bq->replug) {
	case W202_REPLUG_WAIT_OFF:
		if (sample == REPLUG_OFF) {
			bq->replug = W202_REPLUG_OFF_SETTLING;
			bq->replug_since = now;
		}
		break;
	case W202_REPLUG_OFF_SETTLING:
		if (sample != REPLUG_OFF) {
			bq->replug = W202_REPLUG_WAIT_OFF;
		} else if (settled) {
			bq->replug = W202_REPLUG_OFF_CONFIRMED;
			dev_info(&bq->client->dev, "Charge timer: unplug confirmed; waiting for stable input\n");
		}
		break;
	case W202_REPLUG_OFF_CONFIRMED:
		if (sample == REPLUG_ON) {
			bq->replug = W202_REPLUG_ON_SETTLING;
			bq->replug_since = now;
		}
		break;
	case W202_REPLUG_ON_SETTLING:
		if (sample != REPLUG_ON)
			bq->replug = W202_REPLUG_OFF_CONFIRMED;
		else if (settled)
			return true;
		break;
	}
	return false;
}

static bool timer_fault(int fault)
{
	return fault >= 0 && (fault & CHARGE_FAULT_MASK) == CHARGE_FAULT_TIMER;
}

static bool other_fault(int fault)
{
	return fault > 0 && fault != CHARGE_FAULT_TIMER && fault != CHARGE_FAULT_INPUT;
}

static void record_fault_locked(struct w202_bq *bq, int history, int fault)
{
	enum w202_charge_latch prev = bq->fault_latched;
	int observed = (history < 0 ? 0 : history) | (fault < 0 ? 0 : fault);

	bq->fault_history |= observed;
	if (fault >= 0)
		bq->fault = fault;
	if (prev == W202_CHARGE_MANUAL || (observed & CHARGE_FAULT_HARD) ||
	    (prev == W202_CHARGE_TIMER && (other_fault(history) || other_fault(fault)))) {
		bq->fault_latched = W202_CHARGE_MANUAL;
	} else if (prev == W202_CHARGE_CLEAR && (timer_fault(history) || timer_fault(fault))) {
		/* Use the two individual reads; OR-ing the charge-fault field can
		 * turn an input fault and a thermal shutdown into a false timeout.
		 */
		if (!bq->timer_retry_used &&
		    (history == 0 || history == CHARGE_FAULT_TIMER) &&
		    (fault == 0 || fault == CHARGE_FAULT_TIMER))
			bq->fault_latched = W202_CHARGE_TIMER;
		else
			bq->fault_latched = W202_CHARGE_MANUAL;
	}
	if (prev == bq->fault_latched)
		return;
	bq->replug = W202_REPLUG_WAIT_OFF;
	dev_warn(&bq->client->dev, "Charge fault latched (history=%d live=%d): %s\n",
		 history, fault, bq->fault_latched == W202_CHARGE_TIMER ?
		 "retry once after unplug/replug" : "manual stop/start required");
}

static bool cycle_ready_locked(struct w202_bq *bq, bool eligible)
{
	unsigned long now = jiffies;

	if (!eligible) {
		bq->cycle_tracking = false;
		return false;
	}
	if (!bq->cycle_tracking ||
	    time_after(now, bq->cycle_last + msecs_to_jiffies(CYCLE_MAX_GAP_MS))) {
		bq->cycle_since = now;
		bq->cycle_tracking = true;
	}
	bq->cycle_last = now;
	return time_after_eq(now, bq->cycle_since + msecs_to_jiffies(CYCLE_SETTLE_MS));
}

static int input_limit_locked(struct w202_bq *bq)
{
	int available, ret, source_ret, nominal_uv, board_limit;

	source_ret = w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_CURRENT_MAX, &available);
	/* Always reconcile the system input, including during manual stop.
	 * Removal/unknown providers return to 500 mA before another attachment.
	 */
	/* Stock Android battery DT: DCP input 2 A, fchg/flash input 1.25 A.
	 * REG00 uses 100 mA steps, so the fast-charge ceiling becomes 1.2 A.
	 * The PD contract advertises source capability; it is not a demand
	 * that this buck charger draw all of that current.
	 */
	ret = w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_VOLTAGE_MAX, &nominal_uv);
	board_limit = !ret && nominal_uv <= 6500000 ? 2000000 : 1250000;
	bq->input_limit = source_ret || available < 100000 ? 500000 :
		min(available, board_limit) / 100000 * 100000;
	ret = i2c_smbus_read_byte_data(bq->client, 0);
	if (ret < 0)
		return ret;
	if ((ret & 0x1f) != bq->input_limit / 100000 - 1) {
		ret = w202_bq_stop_locked(bq);
		if (!ret)
			ret = w202_bq_update_locked(bq, 0, 0x1f, bq->input_limit / 100000 - 1);
		if (ret)
			return ret;
	}
	return source_ret ? source_ret : available < 100000 ? -ENODEV : 0;
}

int w202_bq_charge_locked(struct w202_bq *bq, bool worker)
{
	int status, input, config, timer, path, old_fault, fault, ret, max_uv, max_ua;
	int current_config, voltage_config, term_config, input_config, source_uv, input_uv;
	int charge_current, battery_current;
	int health = POWER_SUPPLY_HEALTH_UNKNOWN;
	bool retry = false, recharge = false, profile_changed;

	if (bq->slave || bq->shutting_down || bq->suspended || bq->otg_active || bq->otg_saved_valid)
		goto inhibit;
	if (bq->device_id != 0x14 || bq->vendor_id != 5)
		goto inhibit;
	/* Observe the disconnected interval before the normal input gate. A
	 * setter or queued notifier alone cannot advance the automatic retry.
	 */
	if (worker && !bq->stop_requested && bq->fault_latched == W202_CHARGE_TIMER)
		retry = replug_ready_locked(bq);
	ret = input_limit_locked(bq);
	if (ret)
		goto inhibit;
	if (bq->stop_requested || bq->pps_inhibited)
		goto inhibit;
	ret = w202_bq_prepare_input_locked(bq);
	if (!ret)
		ret = w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_VOLTAGE_MAX, &source_uv);
	if (!ret)
		ret = w202_bq_supply_property("w202-usb-c", POWER_SUPPLY_PROP_VOLTAGE_NOW, &input_uv);
	if (ret)
		goto inhibit;
	if (source_uv > bq->max_input_uv || input_uv > bq->max_input_uv * 11 / 10) {
		health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		goto inhibit;
	}
	if (retry && (source_uv < VBUS_ON_UV || input_uv < VBUS_ON_UV))
		goto inhibit;
	ret = w202_bq_battery_property(POWER_SUPPLY_PROP_TEMP, &bq->temperature);
	if (!ret)
		ret = w202_bq_battery_property(POWER_SUPPLY_PROP_VOLTAGE_NOW, &bq->voltage);
	if (!ret)
		ret = w202_bq_battery_property(POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX, &max_uv);
	if (!ret)
		ret = w202_bq_battery_property(POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, &max_ua);
	if (ret)
		goto inhibit;
	/* A conservative subset of the board's JEITA table: 10..43 C, with
	 * 3 C recovery hysteresis. No reduced-voltage warm/cold charging yet.
	 */
	if (bq->temperature < 100 || bq->temperature > 430)
		bq->thermal_blocked = true;
	else if (bq->temperature >= 130 && bq->temperature <= 400)
		bq->thermal_blocked = false;
	if (bq->thermal_blocked) {
		health = bq->temperature < 130 ? POWER_SUPPLY_HEALTH_COLD :
			POWER_SUPPLY_HEALTH_OVERHEAT;
		goto inhibit;
	}
	/* The default maximum current is confined to the central normal-temperature
	 * band, below stock's 15..45 C high-current JEITA interval. Retain the
	 * conservative 1.5 A profile outside it, and never enable the slave.
	 */
	charge_current = min(bq->charge_current_ua,
		bq->temperature >= 180 && bq->temperature <= 400 ?
		MAX_CHARGE_CURRENT_UA : CHARGE_CURRENT_UA);
	if (bq->voltage < 3000000 || bq->voltage > max_uv ||
	    max_uv < CHARGE_VOLTAGE_UV || max_ua < charge_current) {
		health = bq->voltage < 3000000 ? POWER_SUPPLY_HEALTH_DEAD :
			POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		goto inhibit;
	}
	status = i2c_smbus_read_byte_data(bq->client, 8);
	input = i2c_smbus_read_byte_data(bq->client, 10);
	config = i2c_smbus_read_byte_data(bq->client, 1);
	timer = i2c_smbus_read_byte_data(bq->client, 5);
	path = i2c_smbus_read_byte_data(bq->client, 7);
	input_config = i2c_smbus_read_byte_data(bq->client, 0);
	if (status < 0 || input < 0 || config < 0 || timer < 0 || path < 0 || input_config < 0)
		goto inhibit;
	if (!(status & BIT(2)) || !(input & BIT(7)))
		goto inhibit;
	/* Refuse HIZ, OTG, disabled BATFET or an unexpected charge watchdog.
	 * A watchdog expiry resets registers; it is NOT fail-safe charge-off.
	 */
	if ((input_config & BIT(7)) || (config & BIT(5)) || (path & BIT(5)) || (timer & 0x30))
		goto inhibit;
	/* Only charging and OTG policy read REG09. The first read takes the
	 * latched history, the second samples the current fault.
	 */
	old_fault = i2c_smbus_read_byte_data(bq->client, 9);
	fault = old_fault < 0 ? old_fault : i2c_smbus_read_byte_data(bq->client, 9);
	record_fault_locked(bq, old_fault, fault);
	if (old_fault < 0 || fault < 0)
		goto inhibit;
	/* History of input loss alone need not veto future retries, but this
	 * pass must have two clean reads. Never bypass a manual-only latch.
	 */
	retry = retry && bq->fault_latched == W202_CHARGE_TIMER && !old_fault && !fault;
	if ((bq->fault_latched && !retry) || fault) {
		health = (fault & BIT(3)) ? POWER_SUPPLY_HEALTH_OVERVOLTAGE :
			timer_fault(fault) || bq->fault_latched == W202_CHARGE_TIMER ?
			POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE :
			POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
		goto inhibit;
	}
	/* Reconcile after replug/reset using the source's live input limit.
	 * 4.400 V is below the pack's 4.430 V maximum; the old
	 * 4.432 V setting rounded above it. Retain hardware charge termination,
	 * enable its 10 h timer and lower die thermal regulation to 90 C.
	 */
	current_config = i2c_smbus_read_byte_data(bq->client, 2);
	term_config = i2c_smbus_read_byte_data(bq->client, 3);
	voltage_config = i2c_smbus_read_byte_data(bq->client, 4);
	if (current_config < 0 || term_config < 0 || voltage_config < 0)
		goto inhibit;
	profile_changed = (current_config & 0x3f) != charge_current / 60000 ||
	    (term_config & 0x0f) != TERM_CURRENT_UA / 60000 - 1 ||
	    (voltage_config & 0xf8) != ((CHARGE_VOLTAGE_UV - 3856000) / 32000) << 3 ||
	    (timer & 0x8e) != 0x8c;
	if (bq->full_hold) {
		if (worker)
			recharge = cycle_ready_locked(bq, !old_fault && !fault &&
						      bq->voltage <= RECHARGE_VOLTAGE_UV);
		if (!recharge) {
			ret = w202_bq_stop_locked(bq);
			if (ret)
				goto inhibit;
			bq->health = POWER_SUPPLY_HEALTH_GOOD;
			return 0;
		}
	} else if (worker && cycle_ready_locked(bq,
		   !profile_changed && !old_fault && !fault && (config & CHARGE_ENABLE) &&
		   (status & 0x18) == 0x18 && bq->voltage >= FULL_VOLTAGE_UV &&
		   !w202_bq_battery_property(POWER_SUPPLY_PROP_CURRENT_NOW, &battery_current) &&
		   battery_current >= FULL_DISCHARGE_UA && battery_current <= FULL_CURRENT_UA)) {
		/* End the completed cycle, leaving external power and termination intact. */
		ret = w202_bq_stop_locked(bq);
		if (ret)
			goto inhibit;
		bq->full_hold = true;
		bq->cycle_tracking = false;
		bq->health = POWER_SUPPLY_HEALTH_GOOD;
		dev_info(&bq->client->dev, "Charge complete: holding for battery recharge threshold\n");
		return 0;
	}
	/* Reprogram a changed/reset profile only while charging is off. */
	if (retry || recharge || profile_changed) {
		bq->cycle_tracking = false;
		ret = w202_bq_stop_locked(bq);
		if (ret)
			goto inhibit;
	}
	ret = w202_bq_update_locked(bq, 2, 0x3f, charge_current / 60000);
	if (!ret)
		ret = w202_bq_update_locked(bq, 3, 0x0f, TERM_CURRENT_UA / 60000 - 1);
	if (!ret)
		ret = w202_bq_update_locked(bq, 4, 0xf8, ((CHARGE_VOLTAGE_UV - 3856000) / 32000) << 3);
	if (!ret)
		ret = w202_bq_update_locked(bq, 5, 0x8e, 0x8c);
	if (!ret && retry && replug_sample_locked(bq) != REPLUG_ON) {
		bq->replug = W202_REPLUG_OFF_CONFIRMED;
		goto inhibit;
	}
	if (!ret && retry) {
		/* Consume the attempt before enabling. A failed verification
		 * cannot tell us whether the write already took effect.
		 */
		bq->timer_retry_used = true;
		bq->replug = W202_REPLUG_WAIT_OFF;
	}
	if (!ret) {
		ret = w202_bq_update_locked(bq, 1, CHARGE_ENABLE | WATCHDOG_STROBE, CHARGE_ENABLE);
		if (retry && ret) {
			bq->fault_latched = W202_CHARGE_MANUAL;
			dev_warn(&bq->client->dev, "Charge timer: retry not confirmed (%d); manual stop/start required\n",
				 ret);
		} else if (retry) {
			bq->fault_latched = W202_CHARGE_CLEAR;
			dev_info(&bq->client->dev, "Charge timer: charging enabled once after replug\n");
		}
		if (recharge && ret) {
			bq->fault_latched = W202_CHARGE_MANUAL;
			dev_warn(&bq->client->dev, "Recharge: enable not confirmed (%d); manual stop/start required\n", ret);
		} else if (recharge) {
			bq->full_hold = false;
			dev_info(&bq->client->dev, "Recharge: started a new guarded charge cycle\n");
		}
	}
	if (!ret) {
		bq->health = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	}
inhibit:
	bq->cycle_tracking = false;
	bq->health = health;
	return w202_bq_stop_locked(bq);
}

/* Shared by the standard charge_behaviour ABI and legacy stop_charge sysfs. */
int w202_bq_set_stopped(struct w202_bq *bq, bool stopped)
{
	int ret;

	if (!stopped && (bq->slave || bq->device_id != 0x14 || bq->vendor_id != 5))
		return -EOPNOTSUPP;
	mutex_lock(&bq->lock);
	if (stopped)
		bq->replug = W202_REPLUG_WAIT_OFF;
	else if (bq->stop_requested) {
		bq->fault_latched = W202_CHARGE_CLEAR;
		bq->timer_retry_used = false;
	}
	bq->stop_requested = stopped;
	ret = w202_bq_charge_locked(bq, false);
	mutex_unlock(&bq->lock);
	mod_delayed_work(system_wq, &bq->stop_work, 0);
	power_supply_changed(bq->psy);
	return ret;
}
