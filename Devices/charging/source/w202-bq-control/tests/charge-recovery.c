// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the production policy and verified write path with a simulated chip. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "../charge-recovery.h"

#define W202_BQ_CHARGER_H
#define BIT(n) (1U << (n))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define dev_info(...) ((void)0)
#define dev_warn(...) ((void)0)
#define EXTCON_USB 1
#define CHARGE_ENABLE BIT(4)
#define WATCHDOG_STROBE BIT(6)
#define CHARGE_CURRENT_UA 1500000
#define MAX_CHARGE_CURRENT_UA 2640000
#define CHARGE_VOLTAGE_UV 4400000
#define TERM_CURRENT_UA 420000

enum power_supply_property {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_CURRENT_MAX, POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
};
enum {
	POWER_SUPPLY_HEALTH_UNKNOWN, POWER_SUPPLY_HEALTH_GOOD,
	POWER_SUPPLY_HEALTH_OVERVOLTAGE, POWER_SUPPLY_HEALTH_COLD,
	POWER_SUPPLY_HEALTH_OVERHEAT, POWER_SUPPLY_HEALTH_DEAD,
	POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE, POWER_SUPPLY_HEALTH_UNSPEC_FAILURE,
};
struct i2c_client { int dev; };
struct w202_bq {
	struct i2c_client *client;
	int *extcon;
	int lock, stop_work, psy;
	int device_id, vendor_id, max_input_uv, input_limit, charge_current_ua;
	int temperature, voltage, health, fault_history, fault;
	bool slave, suspended, shutting_down, stop_requested, thermal_blocked;
	bool otg_active, otg_saved_valid, pps_inhibited, timer_retry_used;
	bool full_hold, cycle_tracking;
	enum w202_charge_latch fault_latched;
	enum w202_replug_state replug;
	unsigned long replug_since;
	unsigned long cycle_since, cycle_last;
};
unsigned long jiffies;
static struct w202_bq bq;
static struct i2c_client client;
static int regs[12], cable, cc, online, vbus, nominal, temp, vbat, ibat;
static int history, live_fault, fault_reads, fail_fault_read, enable_writes;
static bool fail_enable_verify, pending_verify_error;

static int extcon_get_state(int *extcon, int id)
{
	assert(extcon == &cable && id == EXTCON_USB);
	return *extcon;
}

static int i2c_smbus_read_byte_data(struct i2c_client *chip, int reg)
{
	assert(chip == &client && bq.lock);
	if (reg == 1 && pending_verify_error) {
		pending_verify_error = false;
		return -EIO;
	}
	if (reg != 9)
		return regs[reg];
	if (++fault_reads == fail_fault_read)
		return -EIO;
	if (history) {
		int first = history;

		history = 0;
		return first;
	}
	return live_fault;
}

static int i2c_smbus_write_byte_data(struct i2c_client *chip, int reg, int value)
{
	assert(chip == &client && bq.lock);
	if (reg == 1 && (value & CHARGE_ENABLE)) {
		assert((regs[5] & 0x8e) == 0x8c);
		enable_writes++;
		pending_verify_error = fail_enable_verify;
	}
	regs[reg] = value;
	return 0;
}

static int w202_bq_supply_property(const char *name, enum power_supply_property prop, int *out)
{
	assert(!strcmp(name, "w202-usb-c"));
	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
		if (cc < 0)
			return cc;
		*out = cc;
		return 0;
	case POWER_SUPPLY_PROP_ONLINE: *out = online; return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: *out = vbus; return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX: *out = nominal; return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX: *out = online ? 2000000 : 0; return 0;
	default: assert(0); return -EINVAL;
	}
}

static int w202_bq_battery_property(enum power_supply_property prop, int *out)
{
	switch (prop) {
	case POWER_SUPPLY_PROP_TEMP: *out = temp; return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: *out = vbat; return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW: *out = ibat; return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX: *out = 4430000; return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX: *out = 3000000; return 0;
	default: assert(0); return -EINVAL;
	}
}

static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
#define mod_delayed_work(queue, work, delay) ((void)0)
#define power_supply_changed(psy) ((void)0)

static int w202_bq_ovp_bits(const struct w202_bq *charger)
{
	assert(charger->max_input_uv == 12000000);
	return 0xc0;
}

#include "../registers.c"
#include "../policy.c"

static void connect_input(bool attached)
{
	cable = cc = online = attached;
	vbus = nominal = attached ? 9000000 : 0;
	regs[8] = attached ? BIT(2) : 0;
	regs[10] = attached ? BIT(7) : 0;
}

static void poll(unsigned int elapsed, bool worker)
{
	jiffies += elapsed;
	mutex_lock(&bq.lock);
	assert(w202_bq_charge_locked(&bq, worker) == 0);
	mutex_unlock(&bq.lock);
}

static void reset(void)
{
	bq = (struct w202_bq) {
		.client = &client, .extcon = &cable, .device_id = 0x14, .vendor_id = 5,
		.max_input_uv = 12000000, .charge_current_ua = MAX_CHARGE_CURRENT_UA,
	};
	memset(regs, 0, sizeof(regs));
	history = live_fault = fault_reads = fail_fault_read = enable_writes = 0;
	fail_enable_verify = pending_verify_error = false;
	jiffies = 10000;
	temp = 250;
	vbat = 3800000;
	ibat = 1500000;
	connect_input(true);
	poll(0, true);
	assert(enable_writes == 1);
}

static void expect_stopped(int writes)
{
	assert(!(regs[1] & CHARGE_ENABLE) && enable_writes == writes);
}

static void timeout(void)
{
	history = 0x30;
	poll(2000, true);
	expect_stopped(1);
}

static void unplug(void)
{
	connect_input(false);
	poll(0, true);
	poll(2000, true);
}

static void plug(void)
{
	connect_input(true);
	poll(0, true);
	poll(2000, true);
}

static void observe_seconds(int seconds)
{
	for (; seconds >= 0; seconds -= 2)
		poll(seconds ? 2000 : 0, true);
}

static void full_cycle(void)
{
	reset();
	vbat = 4340000;
	regs[8] |= 0x18;
	observe_seconds(64);
	assert(!bq.full_hold); /* A hardware done bit alone is insufficient. */
	ibat = -1500;
	observe_seconds(30);
	poll(60000, true);
	assert(!bq.full_hold); /* A long sampling gap starts the window again. */
	observe_seconds(58);
	assert(!bq.full_hold && (regs[1] & CHARGE_ENABLE));
	observe_seconds(2);
	expect_stopped(1);
	assert(bq.full_hold && bq.health == POWER_SUPPLY_HEALTH_GOOD);
	observe_seconds(120);
	expect_stopped(1);
	vbat = 4290000;
	observe_seconds(40);
	vbat = 4320000;
	poll(2000, true);
	vbat = 4290000;
	observe_seconds(40);
	expect_stopped(1);
	for (int i = 0; i < 20; i++)
		poll(2000, false);
	expect_stopped(1); /* A setter cannot advance the observation window. */
	regs[8] &= ~0x18;
	observe_seconds(64);
	assert(!bq.full_hold && !bq.fault_latched && enable_writes == 2);
	assert((regs[1] & CHARGE_ENABLE) && (regs[5] & 0x8e) == 0x8c);

	reset();
	vbat = 4340000;
	ibat = -1500;
	regs[8] |= 0x18;
	observe_seconds(60);
	history = 0x30;
	poll(2000, true);
	expect_stopped(1);
	assert(!bq.full_hold && bq.fault_latched == W202_CHARGE_TIMER);
	observe_seconds(120);
	expect_stopped(1);
	puts("PASS: full confirmation, interrupted observations, voltage-dependent recharge and timeout priority");
}

int main(void)
{
	reset();
	timeout();
	/* Full VBUS loss with CC still attached models a PD reset. */
	connect_input(false);
	cc = 1;
	poll(0, true);
	poll(6000, true);
	plug();
	expect_stopped(1);
	/* A short detach and a detach with an unavailable CC read both fail closed. */
	connect_input(false);
	poll(100, true);
	plug();
	expect_stopped(1);
	connect_input(false);
	cc = -ENODATA;
	poll(0, true);
	poll(2000, true);
	plug();
	expect_stopped(1);

	unplug();
	connect_input(true);
	poll(5000, false);
	poll(5000, false);
	expect_stopped(1); /* Synchronous setters cannot spend the retry. */
	poll(0, true);
	expect_stopped(1); /* First good sample alone cannot spend it either. */
	history = 0x10; /* Input loss recorded during unplug. */
	poll(2000, true);
	expect_stopped(1);
	poll(2000, true);
	assert((regs[1] & CHARGE_ENABLE) && enable_writes == 2);
	assert(bq.timer_retry_used && bq.fault_history == 0x30);
	history = 0x30;
	poll(2000, true);
	unplug();
	plug();
	expect_stopped(2);
	assert(bq.fault_latched == W202_CHARGE_MANUAL);
	puts("PASS: physical replug only, stable input, two clear reads and one retry");

	reset();
	history = 0x38;
	poll(0, true);
	unplug();
	plug();
	expect_stopped(1);
	reset();
	timeout();
	unplug();
	history = 0x20;
	plug();
	expect_stopped(1);
	assert(bq.fault_latched == W202_CHARGE_MANUAL);
	reset();
	history = 0x10;
	live_fault = 0x20;
	poll(0, true);
	expect_stopped(1);
	assert(bq.fault_latched != W202_CHARGE_TIMER);
	puts("PASS: mixed, newly observed and encoded non-timer faults");

	reset();
	timeout();
	unplug();
	assert(!w202_bq_set_stopped(&bq, true));
	plug();
	expect_stopped(1);
	assert(!w202_bq_set_stopped(&bq, false));
	assert((regs[1] & CHARGE_ENABLE) && enable_writes == 2 && !bq.timer_retry_used);

	reset();
	timeout();
	unplug();
	temp = 450;
	plug();
	expect_stopped(1);
	temp = 410;
	poll(2000, true);
	expect_stopped(1);
	temp = 250;
	vbat = 4450000;
	poll(2000, true);
	expect_stopped(1);
	vbat = 3800000;
	bq.pps_inhibited = true;
	poll(2000, true);
	expect_stopped(1);
	bq.pps_inhibited = false;
	poll(2000, true);
	nominal = 13000000;
	poll(2000, true);
	expect_stopped(1);
	nominal = 9000000;
	fail_fault_read = fault_reads + 2;
	poll(2000, true);
	expect_stopped(1);
	fail_enable_verify = true;
	poll(2000, true);
	expect_stopped(2); /* Write occurred, the following read failed, then it stopped. */
	unplug();
	plug();
	expect_stopped(2);
	assert(bq.timer_retry_used && bq.fault_latched == W202_CHARGE_MANUAL);
	puts("PASS: manual inhibit, temperature/voltage/PPS guards and failed enable verification");
	full_cycle();
	return 0;
}
