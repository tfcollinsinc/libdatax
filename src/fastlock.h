// SPDX-License-Identifier: MIT
/*
 * AD936x FastLock timed tunes (fastlock.c): the hop table as FastLock
 * profiles selected by Tick through CTRL_IN, queue_tune and the timed
 * set_frequency path. SDK specs/2026-12-06-libdatax-p4-ad936x-fastlock-design.md.
 */
#ifndef DATAX_FASTLOCK_H
#define DATAX_FASTLOCK_H

#include <stdbool.h>

#include <datax/datax.h>

#include "internal.h"
#include "tick_ops.h"

/* Tick gpio_out[2:0] drives AD9361 CTRL_IN[3:1]: the profile code. Only
 * queue_tune drives these lines (the scheduler reserves them, sched.c). */
#define DATAX_FASTLOCK_LINES 0x7u
/* The AD9361 holds eight FastLock profiles per LO. */
#define DATAX_FASTLOCK_PROFILES 8u

/*
 * The phy seam (datax_tick_ops shape). Attribute names carry a prefix:
 *   "rx_lo/<attr>"  output channel altvoltage0 of ad9361-phy (RX LO)
 *   "tx_lo/<attr>"  output channel altvoltage1 (TX LO)
 *   "debug/<attr>"  ad9361-phy debug attribute (direct_reg_access, the
 *                   adi,{rx,tx}-fastlock-pincontrol-enable switches)
 * The real ops' h is the struct iio_device * of ad9361-phy.
 */
extern const struct datax_tick_ops datax_fastlock_iio_ops;

/* Bind ops/h as dev's FastLock phy seam and say whether Tick's GPIO is
 * wired to CTRL_IN on this board (NULL ops detaches). 0, -EINVAL, or
 * -EBUSY while dev has a scheduler. Re-probes the capability. */
int datax_fastlock_bind(struct datax_device *dev, const struct datax_tick_ops *ops, void *h,
			bool wired);

/* True when a carrier is known to route Tick gpio_out[2:0] to CTRL_IN[3:1]
 * (platform table, spec decision 7). */
bool datax_fastlock_carrier_wired(const char *hw_carrier);

/* stage_hop_table, queue_tune and timed set_frequency for the AD936x. */
int datax_fastlock_stage(struct datax_device *dev, const unsigned long long *freqs_hz,
			 size_t count);
long datax_fastlock_queue_tune(struct datax_sched *s, datax_time when, unsigned int ch,
			       unsigned long long hz);
int datax_fastlock_timed_set_frequency(struct datax_device *dev, unsigned int ch,
				       unsigned long long hz, datax_time when);

/* True while profile pin select is on: an immediate LO write would turn it
 * off behind the scheduler's back (spec decision 6). */
bool datax_fastlock_staged(const struct datax_device *dev);

/* Context destroy, after the schedulers are gone: pin select off, profile 0
 * recalled, the driver's pin-control switches restored. Best effort. */
void datax_fastlock_free(struct datax_device *dev);

#endif
