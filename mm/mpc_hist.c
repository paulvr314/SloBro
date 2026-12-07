// SPDX-License-Identifier: GPL-2.0
/*
 * mm/mpc_hist.c
 *
 * A self-balancing, count-based histogram of swapout events. See
 * include/linux/mpc_hist.h for the idea.
 *
 * Layout: bins[0..nr_bins-1] is ordered oldest to newest, and bins[i] covers
 * every id from bins[i].first_id up to bins[i+1].first_id - 1. The newest
 * bin, bins[nr_bins-1], is the only one that receives new events, and its id
 * is cur_id. Merging two bins keeps the older first_id, so the merged bin
 * covers both id ranges and stamps already handed out still resolve.
 *
 * Nothing ages out: the oldest bin just keeps absorbing merges. So there is
 * no clock and no separate old-events counter.
 *
 * Locking: merges move counts between bins, so every operation takes
 * hist->lock. It is irqsave because mpc_hist_record() is called under
 * xa_lock_irq(i_pages) (via mpc_hook_swapout), and an IRQ-safe lock must
 * never be taken with IRQs on elsewhere. Each operation is one scan of at
 * most MPC_HIST_NR_BINS bins, once per swapout or swapin.
 */

#include <linux/jiffies.h>		//for jiffies, HZ, time_after
#include <linux/compiler.h>		//for READ_ONCE
#include <linux/slab.h>			//for kzalloc, kfree
#include <linux/spinlock.h>		//for spinlock_t
#include <linux/printk.h>		//for pr_info
#include <linux/kernel.h>		//for scnprintf, max
#include <linux/string.h>		//for memmove, memcpy
#include <linux/bug.h>			//for WARN_ON_ONCE

#include <linux/mpc_hist.h>

//number of bins, and so the resolution: depth error <= live / (2 * NR_BINS)
#define MPC_HIST_NR_BINS		32
//a bin is never closed before receiving this many events, so tiny workloads
//do not churn through ids and merges on every swapout
#define MPC_HIST_MIN_BIN_EVENTS		32
//debug: how often to log the bin layout
#define MPC_HIST_PRINT_JIFFIES		(60 * HZ)

struct mpc_hist_bin {
	mpc_tick_t first_id;	//oldest id this bin covers
	int count;		//live events in this bin
};

struct mpc_hist {
	spinlock_t lock;
	struct mpc_hist_bin bins[MPC_HIST_NR_BINS];	//oldest first
	int nr_bins;			//bins in use, always >= 1
	mpc_tick_t cur_id;		//id of the newest bin
	int cur_received;		//events the newest bin has received in total
	int live;			//sum of all bin counts
	unsigned long next_print;	//debug: jiffies of the next layout log
};

/* ---------------------------------------------------------------------
 * histogram upkeep (caller holds hist->lock)
 * --------------------------------------------------------------------- */

//merge the adjacent pair with the smallest combined count, freeing one slot.
//The newest bin may take part too: it is full by the time we get here.
static void mpc_hist_merge_smallest(struct mpc_hist *hist)
{
	int best = 0;
	int best_sum = INT_MAX;

	for (int i = 0; i + 1 < hist->nr_bins; i++) {
		int sum = hist->bins[i].count + hist->bins[i + 1].count;

		//<= prefers the newer pair on ties, which keeps old bins
		//(already merged, larger id ranges) from growing on empty ties
		if (sum <= best_sum) {
			best = i;
			best_sum = sum;
		}
	}

	//bins[best] keeps its first_id, so it now covers both id ranges
	hist->bins[best].count = best_sum;
	memmove(&hist->bins[best + 1], &hist->bins[best + 2],
		(hist->nr_bins - best - 2) * sizeof(hist->bins[0]));
	hist->nr_bins--;
}

//open a new newest bin, merging first if every slot is in use
static void mpc_hist_open_bin(struct mpc_hist *hist)
{
	if (hist->nr_bins == MPC_HIST_NR_BINS)
		mpc_hist_merge_smallest(hist);

	hist->cur_id++;
	hist->bins[hist->nr_bins].first_id = hist->cur_id;
	hist->bins[hist->nr_bins].count = 0;
	hist->nr_bins++;
	hist->cur_received = 0;
}

//the newest bin is full once it has received its share of the live events
static bool mpc_hist_cur_full(struct mpc_hist *hist)
{
	int target = max(MPC_HIST_MIN_BIN_EVENTS, hist->live / MPC_HIST_NR_BINS);

	return hist->cur_received >= target;
}

//find the bin covering id: the newest bin whose first_id is not after it.
//Ids are compared by signed difference, so wraparound is harmless. An id
//older than every bin cannot happen (bins[0] covers everything back to the
//first id), but if it does, it falls into the oldest bin.
static int mpc_hist_find_bin(struct mpc_hist *hist, mpc_tick_t id)
{
	for (int i = hist->nr_bins - 1; i > 0; i--) {
		if ((s32)(id - hist->bins[i].first_id) >= 0)
			return i;
	}
	return 0;
}

/* ---------------------------------------------------------------------
 * depth calculation (caller holds hist->lock)
 * --------------------------------------------------------------------- */

//depth of an event in the given bin: all events in newer bins, plus half
//of the events in its own bin. Never negative.
static u32 mpc_hist_bin_depth(struct mpc_hist *hist, int bin)
{
	int depth = hist->bins[bin].count / 2;

	for (int i = bin + 1; i < hist->nr_bins; i++)
		depth += hist->bins[i].count;

	return depth < 0 ? 0 : depth;
}

/* ---------------------------------------------------------------------
 * debug
 * --------------------------------------------------------------------- */

struct mpc_hist_snapshot {
	int counts[MPC_HIST_NR_BINS];
	int nr_bins;
	int live;
	mpc_tick_t cur_id;
};

//called with hist->lock held: returns true (and fills snap) at most once
//per MPC_HIST_PRINT_JIFFIES, so the caller can log it after unlocking
static bool mpc_hist_snapshot_due(struct mpc_hist *hist,
				  struct mpc_hist_snapshot *snap)
{
	if (!time_after_eq(jiffies, hist->next_print))
		return false;

	hist->next_print = jiffies + MPC_HIST_PRINT_JIFFIES;
	for (int i = 0; i < hist->nr_bins; i++)
		snap->counts[i] = hist->bins[i].count;
	snap->nr_bins = hist->nr_bins;
	snap->live = hist->live;
	snap->cur_id = hist->cur_id;
	return true;
}

//debug: log a layout snapshot, newest bin first. Not under hist->lock, so
//printk never runs with IRQs off on our account.
static void mpc_hist_print(struct mpc_hist *hist, struct mpc_hist_snapshot *snap)
{
	char buf[MPC_HIST_NR_BINS * 12 + 1];
	int len = 0;

	for (int i = snap->nr_bins - 1; i >= 0; i--)
		len += scnprintf(buf + len, sizeof(buf) - len, " %d",
				 snap->counts[i]);

	pr_info("mpc_hist %p: cur_id=%u live=%d nr_bins=%d bins(newest first):%s\n",
		hist, snap->cur_id, snap->live, snap->nr_bins, buf);
}

/* ---------------------------------------------------------------------
 * record / remove
 * --------------------------------------------------------------------- */

//records an event in the newest bin, opening a new one first if it is full.
//Returns the id of the bin the event went into.
mpc_tick_t mpc_hist_record(struct mpc_hist *hist)
{
	struct mpc_hist_snapshot snap;
	unsigned long flags;
	bool print;
	mpc_tick_t id;

	spin_lock_irqsave(&hist->lock, flags);
	if (mpc_hist_cur_full(hist))
		mpc_hist_open_bin(hist);

	hist->bins[hist->nr_bins - 1].count++;
	hist->cur_received++;
	hist->live++;
	id = hist->cur_id;
	print = mpc_hist_snapshot_due(hist, &snap);
	spin_unlock_irqrestore(&hist->lock, flags);

	if (print)
		mpc_hist_print(hist, &snap);	//debug

	return id;
}

//removes an event recorded with the given id, and returns its depth
//(computed after the removal, as before)
u32 mpc_hist_remove_get_depth(struct mpc_hist *hist, mpc_tick_t id)
{
	unsigned long flags;
	u32 depth;
	int bin;

	spin_lock_irqsave(&hist->lock, flags);
	bin = mpc_hist_find_bin(hist, id);

	//every remove pairs with one record (the stamp is consumed by xchg),
	//so an empty bin here means a stamp from somewhere else
	if (!WARN_ON_ONCE(hist->bins[bin].count <= 0)) {
		hist->bins[bin].count--;
		hist->live--;
	}
	depth = mpc_hist_bin_depth(hist, bin);
	spin_unlock_irqrestore(&hist->lock, flags);

	return depth;
}

//returns the depth of an event in the oldest bin without removing anything.
//Used for accesses we have no valid stamp for (no stamp, or the page was
//stamped by a different cgroup's histogram).
u32 mpc_hist_get_depth_old(struct mpc_hist *hist)
{
	unsigned long flags;
	u32 depth;

	spin_lock_irqsave(&hist->lock, flags);
	depth = mpc_hist_bin_depth(hist, 0);
	spin_unlock_irqrestore(&hist->lock, flags);

	return depth;
}

/* ---------------------------------------------------------------------
 * struct lifecycle
 * --------------------------------------------------------------------- */

//create a new mpc_hist struct with one empty bin (id 0)
struct mpc_hist *mpc_hist_init(void)
{
	struct mpc_hist *hist = kzalloc(sizeof(struct mpc_hist), GFP_KERNEL);

	if (!hist)
		return NULL;

	spin_lock_init(&hist->lock);
	hist->nr_bins = 1;	//bins[0] = { first_id 0, count 0 } from kzalloc
	hist->next_print = jiffies + MPC_HIST_PRINT_JIFFIES;

	return hist;
}

void mpc_hist_free(struct mpc_hist *hist)
{
	if (!hist)
		return;

	kfree(hist);
}
