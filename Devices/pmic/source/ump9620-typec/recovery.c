// SPDX-License-Identifier: GPL-2.0
/* Bounded protocol recovery; never reset the machine; source control belongs to the regulator. */
#include "controller.h"

/* Two consecutive resets are enough to restart a stale source session.
 * Refill only after a contract survives 60 seconds, or CC really detaches.
 * PPS renewals must not restart the stable-contract interval.
 */
int w202_pd_begin_reset(struct w202_typec *pd)
{
	int ret;

	lockdep_assert_held(&pd->lock);
	if (pd->faulted)
		return -ESHUTDOWN;
	/* A bouncing detector must not refill the physical reset budget.
	 * This ceiling survives cable events, unlike the per-session budget.
	 */
	if (!pd->reset_window_valid ||
	    time_after_eq(jiffies, pd->reset_window_start + 60 * HZ)) {
		pd->reset_window_start = jiffies;
		pd->reset_window_attempts = 0;
		pd->reset_window_valid = true;
	}
	if (pd->contract_valid &&
	    time_after_eq(jiffies, pd->contract_since + 60 * HZ))
		pd->reset_attempts = 0;
	pd->contract_valid = false;
	if (pd->reset_attempts >= 2 || pd->reset_window_attempts >= 2) {
		w202_pd_latch_fault(pd, "hard-reset-budget-exhausted");
		return -ESHUTDOWN;
	}
	pd->reset_attempts++;
	pd->reset_window_attempts++;
	pd->reset_count++;
	pd->nr_source_caps = 0;
	ret = w202_pd_flush(pd, true);
	if (!ret)
		ret = regmap_update_bits(pd->regmap,
			pd->typec_base + SC27XX_TYPEC_PD_CFG,
			SC27XX_TYPEC_PD_CONSTRACT, 0);
	if (ret)
		w202_pd_latch_fault(pd, "hard-reset-io-error");
	return ret;
}

void w202_pd_contract_established(struct w202_typec *pd)
{
	lockdep_assert_held(&pd->lock);
	if (!pd->contract_valid) {
		pd->contract_since = jiffies;
		pd->contract_valid = true;
	}
}

static int reset_session(struct w202_typec *pd)
{
	int ret;

	lockdep_assert_held(&pd->lock);
	pd->contract_valid = false;
	pd->reset_attempts = 0;
	pd->nr_source_caps = 0;
	ret = w202_pd_flush(pd, true);
	if (!ret)
		ret = regmap_update_bits(pd->regmap,
			pd->typec_base + SC27XX_TYPEC_PD_CFG,
			SC27XX_TYPEC_PD_CONSTRACT, 0);
	if (ret)
		return ret;
	pd->tx_pending = false;
	if (!pd->faulted)
		return 0;
	ret = regmap_write(pd->regmap, pd->base + SC27XX_INT_CLR,
			   SC27XX_INT_CLR_MASK);
	if (!ret)
		ret = regmap_write(pd->regmap, pd->base + SC27XX_INT_EN,
			SC27XX_INT_EN_MASK);
	if (ret)
		return ret;
	pd->faulted = false;
	pd->fault_reason = NULL;
	pd->rearm_count++;
	return 1;
}

/* The Type-C detector remains active even when PD IRQs are disabled. */
int w202_pd_detached(struct w202_typec *pd)
{
	int ret;

	lockdep_assert_held(&pd->lock);
	/* A detach cannot rearm the port while our VBUS shutdown is uncertain. */
	ret = w202_typec_stop_source(pd);
	if (ret) {
		w202_pd_latch_fault(pd, "detach-vbus-off-error");
		return ret;
	}
	ret = reset_session(pd);
	if (ret < 0)
		w202_pd_latch_fault(pd, "detach-io-error");
	return ret;
}

bool w202_pd_fault_retryable(struct w202_typec *pd)
{
	return pd->faulted && pd->fault_reason &&
		(!strcmp(pd->fault_reason, "hard-reset-budget-exhausted") ||
		 !strcmp(pd->fault_reason, "previous-tx-incomplete"));
}

int w202_pd_sink_reset_allowed(struct w202_typec *pd, u32 status, u32 debug)
{
	if (pd->vbus_on || pd->cc_forced ||
	    (pd->attached && pd->power_role != TYPEC_SINK))
		return -EBUSY;
	if ((status & SC27XX_STATE_MASK) != 2 || !(debug & SC27XX_TYPEC_VBUS_OK))
		return -ENOTCONN;
	if (pd->faulted && !w202_pd_fault_retryable(pd))
		return -EOPNOTSUPP;
	return 0;
}

int w202_pd_reset_sink(struct w202_typec *pd)
{
	u32 status, debug;
	int ret;

	lockdep_assert_held(&pd->lock);
	ret = regmap_read(pd->regmap, pd->typec_base + SC27XX_TYPEC_STATUS, &status);
	if (!ret)
		ret = regmap_read(pd->regmap, pd->typec_base + SC27XX_TYPEC_DBG1, &debug);
	if (!ret)
		ret = w202_pd_sink_reset_allowed(pd, status, debug);
	if (ret)
		return ret;

	/* Restart TCPM's session while retaining the global Hard Reset limit. */
	ret = reset_session(pd);
	if (ret < 0) {
		w202_pd_latch_fault(pd, "sink-reset-io-error");
		pd->fault_reason = "sink-reset-io-error";
		pd->last_fault_reason = pd->fault_reason;
		return ret;
	}
	return 0;
}

int w202_pd_cc_event(struct w202_typec *pd, u32 events, u32 status)
{
	lockdep_assert_held(&pd->lock);
	/* Stock detector states 0/3 are detached sink/source; 2/5 are attached.
	 * DBG1[9] has no validated detach semantics in the stock driver.
	 * An attached sample or VBUS-only event never unlocks a PD fault.
	 */
	if (!(events & BIT(1)) || ((status & SC27XX_STATE_MASK) != 0 &&
	    (status & SC27XX_STATE_MASK) != 3))
		return 0;
	return w202_pd_detached(pd);
}
