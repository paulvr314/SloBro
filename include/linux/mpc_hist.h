/* SPDX-License-Identifier: GPL-2.0 */
/*
 * include/linux/mpc_hist.h
 *
 * A self-balancing histogram of swapout events, used to estimate how many
 * pages were swapped out after a given page and are still in swap (its
 * depth in the swap part of the LRU stack).
 *
 * Bins are defined by event count, not by time. Each bin has an id, and a
 * swapout is stamped with the id of the newest bin. A new bin opens once
 * the newest one has received about 1/MPC_HIST_NR_BINS of the live events,
 * and when every slot is in use the two adjacent bins with the smallest
 * combined count are merged. So bins stay roughly equal in size, whatever
 * the workload's swap rate or footprint, and the depth error (at most half
 * a bin) is about live_events / (2 * MPC_HIST_NR_BINS).
 *
 * Like mpc.h, this header stays thin. It needs only <linux/types.h>, so
 * it can be included anywhere mpc.h is.
 */

#ifndef _MPC_HIST_H
#define _MPC_HIST_H

#include <linux/types.h>

struct mpc_hist;

/*
 * A bin id, as returned by mpc_hist_record(). This is also the type callers
 * should use to store a stamp (e.g. per swap slot). Ids only go up, and are
 * compared by signed difference, so wraparound is harmless. A new id is
 * used at most once every MPC_HIST_MIN_BIN_EVENTS swapouts, so u32 does not
 * wrap in practice anyway.
 */
typedef u32 mpc_tick_t;

//add a new event to the histogram, return the id of the bin it went into
mpc_tick_t mpc_hist_record(struct mpc_hist *hist);

//remove an event recorded with the given id, returns the depth of that
//event in the histogram (never negative; matches record_depth()'s u32)
u32 mpc_hist_remove_get_depth(struct mpc_hist *hist, mpc_tick_t id);

//return the depth an event in the oldest bin would have, without removing
//anything (for accesses with no valid stamp)
u32 mpc_hist_get_depth_old(struct mpc_hist *hist);

//create a new, empty mpc_hist struct
struct mpc_hist *mpc_hist_init(void);

void mpc_hist_free(struct mpc_hist *hist);

#endif /* _MPC_HIST_H */
