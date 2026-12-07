// SPDX-License-Identifier: GPL-2.0
/*
 * mm/mpc_hist.c
 *
 * A coarse tick clock for MPC tracking. See include/linux/mpc_hist.h.
 *
 * The clock is computed when it is read: the current tick is
 * (jiffies - start_jiffies) / (MPC_HIST_TICK_SECS * HZ). jiffies has a
 * resolution of 1/HZ (1-10 ms), far finer than a tick measured in
 * seconds, and reading it is just a memory load, so this is cheap enough
 * for hot paths such as the MGLRU hooks.
 *
 * Unsigned subtraction keeps the elapsed time correct across a jiffies
 * wraparound, as long as one run stays shorter than a full wrap. That is
 * no concern on 64-bit; on 32-bit with HZ=1000 it is about 49 days.
 *
 * jiffies stops while the system is suspended, so the clock does too.
 */ 

#include <linux/jiffies.h>      //for jiffies, HZ
#include <linux/compiler.h>	 	//for WRITE_ONCE, READ_ONCE	
#include <linux/build_bug.h>	//for static_assert
#include <linux/atomic.h>		//for atomic_t
#include <linux/slab.h>		//for kzalloc, kfree
#include <linux/spinlock.h>		//for spinlock_t
#include <linux/printk.h>		//for pr_info
#include <linux/kernel.h>		//for scnprintf

#include <linux/mpc_hist.h>

#define MPC_HIST_TICK_SECS	    60
#define MPC_HIST_TICK_JIFFIES	((unsigned long)MPC_HIST_TICK_SECS * HZ)
#define HISTOGRAM_NR_BINS        10


struct mpc_hist {
	unsigned long start_jiffies;			//jiffies when we started counting
	mpc_tick_t last_tick;					//last tick we recorded an event at
	atomic_t histogram[HISTOGRAM_NR_BINS];	//histogram of events on by tick count, circular
	int histogram_top;						//index of the top bin in the histogram
	atomic_t old_events;		    		//tracks pages that have moved through all bins above
	spinlock_t lock;						//serializes advancing; record/remove stay lock-free
};

/*How to manage histograms: Events will always be placed in the bin calculated as
 (tick % HISTOGRAM_NR_BINS). Since we start at tick 0, histogram top points to 0.
 It then increases untill it raps around.*/

/* ---------------------------------------------------------------------
 * clock management
 * --------------------------------------------------------------------- */

// Current tick: whole MPC_HIST_TICK_SECS periods since the last reset
mpc_tick_t mpc_clock_now(struct mpc_hist *hist)
{
	unsigned long elapsed = jiffies - hist->start_jiffies;

	return (mpc_tick_t)(elapsed / MPC_HIST_TICK_JIFFIES);
}

// Get the difference between current tick of the clock and a previous tick.
mpc_tick_t mpc_clock_elapsed(struct mpc_hist *hist, mpc_tick_t prev_tick)
{
	mpc_tick_t now = mpc_clock_now(hist);

	return now - prev_tick;
}

/* ---------------------------------------------------------------------
 * histogram upkeep
 * --------------------------------------------------------------------- */

//advance the histogram to the current tick, and move any bin that has left
//the histogram into the bottom_bin counter.
//sets last_tick to now, and histogram_top to the new top bin
static void mpc_hist_advance(struct mpc_hist *hist, mpc_tick_t now)
{
	int top = hist->histogram_top;
	int new_top = now % HISTOGRAM_NR_BINS;
	mpc_tick_t elapsed = now - hist->last_tick;

	//if more ticks have occurred than bins, just clear everything
	if (elapsed >= HISTOGRAM_NR_BINS) {
		int total = 0;
		for (int i = 0; i < HISTOGRAM_NR_BINS; i++) {
			total += atomic_xchg(&hist->histogram[i], 0);
		}
		atomic_add(total, &hist->old_events);
		top = new_top;
	} else {
		//advance the top bin to the current tick, clearing any bins we skip
		while (top != new_top) {
			top = (top + 1) % HISTOGRAM_NR_BINS;
			atomic_add(atomic_xchg(&hist->histogram[top], 0), &hist->old_events);
		}
	}

	WRITE_ONCE(hist->histogram_top, new_top);
	WRITE_ONCE(hist->last_tick, now);
}

//debug: log the histogram as it is right before an advance. Bins are printed
//newest first, starting at histogram_top, so position i holds events from
//i ticks before last_tick. Caller holds hist->lock, so the layout is stable
//(counts can still change under us, since record/remove are lock-free).
static void mpc_hist_print(struct mpc_hist *hist, mpc_tick_t now)
{
	char buf[HISTOGRAM_NR_BINS * 12 + 1];
	int len = 0;
	int bin = hist->histogram_top;

	for (int i = 0; i < HISTOGRAM_NR_BINS; i++) {
		len += scnprintf(buf + len, sizeof(buf) - len, " %d",
				 atomic_read(&hist->histogram[bin]));
		bin = (bin + HISTOGRAM_NR_BINS - 1) % HISTOGRAM_NR_BINS;
	}

	pr_info("mpc_hist %p: last_tick=%u now=%u top=%d bins(newest first):%s old_events=%d\n",
		hist, hist->last_tick, now, hist->histogram_top, buf,
		atomic_read(&hist->old_events));
}

//advances at most once per tick. The common case (already at this tick) is a
//single lock-free read. Otherwise take the lock and recheck, since another CPU
//may have advanced already -- possibly past us, if our now is stale. Only ever
//advance forward: a stale now would otherwise look like a huge elapsed time
//and dump every bin into old_events.
static void mpc_hist_advance_if_needed(struct mpc_hist *hist, mpc_tick_t now)
{
	unsigned long flags;

	if (likely(READ_ONCE(hist->last_tick) == now))
		return;

	//irqsave: reachable under xa_lock_irq(i_pages) via mpc_hook_swapout.
	spin_lock_irqsave(&hist->lock, flags);
	if ((s32)(now - hist->last_tick) > 0) {
		mpc_hist_print(hist, now);	//debug
		mpc_hist_advance(hist, now);
	}
	spin_unlock_irqrestore(&hist->lock, flags);
}

/* ---------------------------------------------------------------------
 * depth calculation
 * --------------------------------------------------------------------- */

//counts are kept signed, and small races can leave a bin slightly negative.
//clamp to 0 here so that can't become a huge u32 depth that lands in the MPC
//overflow bin.
static u32 depth_clamp(int depth)
{
	return depth < 0 ? 0 : depth;
}

//get the depth from a bin in the histogram.
//returns the number of events in all bins above the given bin,
//plus half of the number of events in the given bin.
static int get_depth(struct mpc_hist *hist, int hist_bin)
{
	//get half of current bin
	int depth = atomic_read(&hist->histogram[hist_bin]) / 2;

	//add number of events in all bins above, stopping once we've added the top bin
	int bin = hist_bin;
	int top = READ_ONCE(hist->histogram_top);
	while (bin != top) {
		bin = (bin + 1) % HISTOGRAM_NR_BINS;
		depth += atomic_read(&hist->histogram[bin]);
	}

	return depth;
}

//get the depth of an event in the old events bin
//returns the total number of events in the histogram, 
//plus half of the number of events in the old events bin.
static int get_depth_old(struct mpc_hist *hist)
{
	int depth = atomic_read(&hist->old_events) / 2;

	for (int i = 0; i < HISTOGRAM_NR_BINS; i++) {
		depth += atomic_read(&hist->histogram[i]);
	}

	return depth;
}

/* ---------------------------------------------------------------------
 * record events
 * --------------------------------------------------------------------- */

 //records a time stamp in the histogram at the current tick
 //also does upkeep on the histogram if needed
 mpc_tick_t mpc_hist_record(struct mpc_hist *hist) {
	//upkeep
	mpc_tick_t now = mpc_clock_now(hist);
	mpc_hist_advance_if_needed(hist, now);

	//add to the bin for the tick we return (not histogram_top, which another
	//CPU may have moved), so record and remove always touch the same bin
	atomic_inc(&hist->histogram[now % HISTOGRAM_NR_BINS]);

	return now;
 }

 //removes an event from the histogram at the given tick
 //also does upkeep on the histogram if needed
 u32 mpc_hist_remove_get_depth(struct mpc_hist *hist, mpc_tick_t tick) {
	//upkeep
	mpc_tick_t now = mpc_clock_now(hist);
	mpc_hist_advance_if_needed(hist, now);

	//remove from the correct bin, checking first whether tick falls in the
	//histogram or old events bin
	//unsigned, so a tick from the future wraps to a huge value and is
	//treated as old rather than decrementing an unrelated bin
	mpc_tick_t elapsed = now - tick;
	if (elapsed >= HISTOGRAM_NR_BINS) {
		//tick is in old_events
		atomic_dec(&hist->old_events);
		return depth_clamp(get_depth_old(hist));
	}
	atomic_dec(&hist->histogram[tick % HISTOGRAM_NR_BINS]);
	return depth_clamp(get_depth(hist, tick % HISTOGRAM_NR_BINS));
}

//returns the depth of an event in the old events bin without removing
//anything. Used for accesses we have no valid tick for (no stamp, or the
//page was stamped by a different cgroup's histogram).
u32 mpc_hist_get_depth_old(struct mpc_hist *hist)
{
	//upkeep, so events that have aged out are counted in old_events
	mpc_hist_advance_if_needed(hist, mpc_clock_now(hist));

	return depth_clamp(get_depth_old(hist));
}

/* ---------------------------------------------------------------------
 * struct lifecycle
 * --------------------------------------------------------------------- */

//create a new mpc_hist struct and initialize everything to 0, including the clock
struct mpc_hist *mpc_hist_init(void) {
	
	struct mpc_hist *hist = kzalloc(sizeof(struct mpc_hist), GFP_KERNEL);
	if (!hist)
		return NULL;

	hist->start_jiffies = jiffies;
	hist->histogram_top = 0;
	atomic_set(&hist->old_events, 0);
	spin_lock_init(&hist->lock);

	return hist;
}

void mpc_hist_free(struct mpc_hist *hist)
{
	if (!hist)
		return;

	kfree(hist);
}	