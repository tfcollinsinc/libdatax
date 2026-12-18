// SPDX-License-Identifier: MIT
/*
 * VITA 49.2 RX path internals shared by stream_vrt.c (the block source) and
 * vrt_bind.c (datax_device_bind_vrt: framer setup, time base, Tick
 * alignment).
 */
#ifndef DATAX_VRT_H
#define DATAX_VRT_H

#include <datax/datax_internal.h>

#include "tick_ops.h"

struct datax_device;

/* The vrt49 framer's IIO device name (iio-vrt49-buffer.c, RX direction). */
#define DATAX_VRT_FRAMER_NAME "vrt49_framer"

/* The framer whose v49_enable the source drives: 1 at start (after the
 * socket has drained), 0 at stop. NULL ops: the source leaves it alone. */
void datax_vrt_rx_set_framer(struct datax_vrt_rx *v, const struct datax_tick_ops *ops, void *h);

/* Unbind and free the device's VRT binding, if any (context destroy, after
 * its streams). */
void datax_vrt_free(struct datax_device *dev);

#endif
