/* SPDX-License-Identifier: GPL-2.0 */
/*
 * include/linux/mpc_hist.h
 *
 * A coarse tick clock for MPC tracking. It starts at 0 when reset and
 * goes up by one every MPC_HIST_TICK_SECS seconds.
 *
 * Nothing ticks the clock. It stores only the jiffies value from its
 * last reset, and mpc_clock_now() works out the current tick from the
 * time elapsed since then. So there is no thread or timer to manage, the
 * clock never drifts, and reading it costs one load and one division by
 * a constant.
 *
 * Like mpc.h, this header stays thin. It needs only <linux/types.h>, so
 * it can be included anywhere mpc.h is.
 */

#ifndef _MPC_HIST_H
#define _MPC_HIST_H

#include <linux/types.h>

struct mpc_hist;

/*
 * A clock tick. This is also the type callers should use to store a tick
 * (e.g. per swap slot). All tick subtraction is done in this type, so a
 * stored tick and the current tick are always truncated to the same width.
 * With 60 s ticks, u32 wraps after ~8000 years.
 */
typedef u32 mpc_tick_t;

//return the current tick
mpc_tick_t mpc_clock_now(struct mpc_hist *hist);

//return the difference between the current tick and a previous tick
mpc_tick_t mpc_clock_elapsed(struct mpc_hist *hist, mpc_tick_t prev_tick);

//add a new event to the histogram at the current tick, return the current tick
mpc_tick_t mpc_hist_record(struct mpc_hist *hist);

//remove an event that occurred at a previous tick, returns the depth of
//that tick in the histogram (never negative; matches record_depth()'s u32)
u32 mpc_hist_remove_get_depth(struct mpc_hist *hist, mpc_tick_t prev_tick);

//return the depth an event in the old events bin would have, without
//removing anything (for accesses with no valid tick)
u32 mpc_hist_get_depth_old(struct mpc_hist *hist);

//create a new mpc_hist struct and initialize everything to 0, including the clock
struct mpc_hist *mpc_hist_init(void);

void mpc_hist_free(struct mpc_hist *hist);

#endif /* _MPC_HIST_H */
