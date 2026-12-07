// SPDX-License-Identifier: GPL-2.0
/*
 * mm/mpc_endpoint.c
 *
 * handles the collection and reporting of the mpc curve for a cgroup.
 * puts page depths into bins (probably linearly spaced) and exports results to cgroup fs.
 */

#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/timekeeping.h>
#include <linux/printk.h>
#include <linux/uaccess.h>

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/memcontrol.h>
#include <linux/mm_inline.h>
#include <linux/mmzone.h>
#include <linux/swap.h>

#include <linux/mpc.h>
#include <linux/mpc_hist.h>
#include <linux/swap_cgroup.h>  /* per-swap-slot memcg id + mpc tick     */
#include <linux/seq_file.h>

#include "internal.h"          /* mm-internal helpers, already in mm/ */
#include <linux/pagewalk.h>     /* mm_walk_ops, walk_page_range      */

#include <linux/cgroup.h>       /* css_for_each_descendant_pre,
                                   css_task_iter_start/next/end            */
#include <linux/sched/mm.h>     /* get_task_mm(), mmput()                  */
#include <linux/mm.h>           /* mm_struct, mmap_read_lock/unlock        */
#include <linux/mutex.h>




/* ---------------------------------------------------------------------
 * definitions and Data structures
 * --------------------------------------------------------------------- */

 #define PAGE_WALK_INTERVAL_MS 5000

 //struct values automatically set to 0 by kzalloc
struct mpc_endpoint {
	atomic_t depth_bins[DEPTH_NR_BINS];
    atomic_t promotions;
    atomic_t new_pages;
    atomic_t accesses;

	u32 binwidth;
	u32 max_depth_bin;
	bool enabled;               /* toggled via memory.mpc_enabled, off by default */
    struct task_struct *thread; /* only running while enabled */
    struct mem_cgroup *memcg;   /* owning cgroup, passed to the thread */
    struct mutex lock;          /* serializes enable/disable */

    //histogram
    struct mpc_hist *hist;      /* self-balancing swapout histogram  */
};

/* ---------------------------------------------------------------------
 * MGLRU enabled checks
 * --------------------------------------------------------------------- */

#ifdef CONFIG_LRU_GEN

static bool mpc_mglru_active(void)
{
    return lru_gen_enabled();
}

#else

static inline bool mpc_mglru_active(void)
{
    return false;
}

#endif

/* ---------------------------------------------------------------------
 * buffer management
 * --------------------------------------------------------------------- */

 /* Maps a generation array index (0..MAX_NR_GENS-1) to its active sequence number */
static unsigned long mpc_gen_to_seq(struct lru_gen_folio *lrugen, int gen)
{
    unsigned long max_seq = READ_ONCE(lrugen->max_seq);
    unsigned long min_seq = READ_ONCE(lrugen->min_seq[LRU_GEN_ANON]);
    unsigned long seq;

    /* Search the active generation sequence window [min_seq, max_seq] */
    for (seq = min_seq; seq <= max_seq; seq++) {
        if (lru_gen_from_seq(seq) == gen)
            return seq;
    }

    /* Fallback if gen is out of active range */
    return min_seq;
}

//get total number of pages -- this may be too slow to run on every access
//in the future I may want to precalcuate this to save time
//nr_pages is updated lazily and can be briefly negative, so sum signed and
//clamp at 0; otherwise a negative sum wraps to a huge unsigned depth and
//lands in the overflow bin.
static unsigned long mpc_sum_anon_gens(struct lru_gen_folio *lrugen,
                                        unsigned long from_seq,
                                        unsigned long to_seq)
{
    long pages = 0;
    unsigned long seq;
    int zone;

    for (seq = from_seq; seq <= to_seq; seq++) {
        int g = lru_gen_from_seq(seq);
        for (zone = 0; zone < MAX_NR_ZONES; zone++)
            pages += READ_ONCE(lrugen->nr_pages[g][0][zone]);
    }
    return max(pages, 0L);
}


//I am trying to put as much logic that is specific to my mpc here, and avoid code duplication
//or extra checks inside of other kernel code pathways.
//This function should only return true when the folio is anonymous and the memcg has mpc enabled.
static inline bool mpc_should_track(struct folio *folio, struct mem_cgroup *memcg)
{
    if (folio_is_file_lru(folio))
        return false;
    if (!memcg || !memcg->mpc || !READ_ONCE(memcg->mpc->enabled))
        return false;
    return true;
}

//checks and clears the counted bit on a folio, returns true if it was not set.
inline bool mpc_page_already_counted(struct folio *folio)
{
    return folio_test_clear_counted(folio);
}

//called by all 3 out of mem accesses, plus other pathways in the kernel
inline void mpc_set_page_counted(struct folio *folio)
{
    folio_set_counted(folio);
}

static void record_depth(struct mpc_endpoint *mpc, u32 depth)
{
	u32 bin;

	if (!READ_ONCE(mpc->enabled))
		return;

	bin = depth / mpc->binwidth;
	if (bin > mpc->max_depth_bin)
		bin = mpc->max_depth_bin;

	atomic_inc(&mpc->depth_bins[bin]);
}

void mpc_hook_first_access(struct folio *folio)
{
    struct mem_cgroup *memcg = folio_memcg(folio);
    if (mpc_should_track(folio, memcg)) {
        record_depth(memcg->mpc, 0);
        atomic_inc(&memcg->mpc->new_pages);

        mpc_set_page_counted(folio);
    }
}

//Note that this function should be called for all found young pages
//it filters out file-backed and flagged pages itself, so no checks need to occur in hook points
void mpc_hook_from_gen(struct folio *folio, struct lru_gen_folio *lrugen, struct mem_cgroup *memcg, int old_gen)
{
    if (!mpc_should_track(folio, memcg))
        return;

    if (mpc_page_already_counted(folio))
        return;

    /* Convert old_gen index to its true sequence number */
    unsigned long old_seq = mpc_gen_to_seq(lrugen, old_gen);
    unsigned long max_seq = READ_ONCE(lrugen->max_seq);

    unsigned long depth = 0;

    /* 1. Sum pages in strictly younger generations (old_seq + 1 up to max_seq) */
    if (old_seq < max_seq)
        depth += mpc_sum_anon_gens(lrugen, old_seq + 1, max_seq);

    /* 2. Add half of its own generation */
    depth += mpc_sum_anon_gens(lrugen, old_seq, old_seq) / 2;

    record_depth(memcg->mpc, depth);

    atomic_inc(&memcg->mpc->accesses);
}

/* ---------------------------------------------------------------------
 * Swap tracking
 *
 * Each swap slot stores (in swap_cgroup) the id of the memcg that owns it
 * and the hist bin id + 1 the page was swapped out into (0 = no stamp).
 * Invariant: a nonzero stamp means there is exactly one event for that slot
 * in the histogram of the memcg named by the slot's id. Swap-out stamps and
 * records; refault and slot free each clear the stamp atomically, and
 * whichever gets there first removes the event.
 * --------------------------------------------------------------------- */

//called from __remove_mapping when an anon page actually leaves memory
void mpc_hook_swapout(struct folio *folio, swp_entry_t entry)
{
    struct mem_cgroup *memcg;

    //shmem also goes through the swap cache, but is swapped back in via
    //shmem_swapin_folio, never do_swap_page
    if (!folio_test_anon(folio))
        return;

    //a readahead page that was never faulted in is being evicted again:
    //it has been out since its first stamp, so keep that one. The folio is
    //locked, frozen and still in the swap cache, so nobody can refault or
    //free this slot under us.
    if (lookup_swap_cgroup_mpc_tick(entry))
        return;

    //use the slot's memcg, not folio_memcg(): slot free only knows the id,
    //so record and remove must use the same histogram
    rcu_read_lock();
    memcg = mem_cgroup_from_id(lookup_swap_cgroup_id(entry));
    if (memcg && memcg->mpc)
        swap_cgroup_xchg_mpc_tick(entry, mpc_hist_record(memcg->mpc->hist) + 1);
    rcu_read_unlock();
}

//called from do_swap_page before swap_free(), when a page that came from
//swap is mapped back in. The faulting memcg records the depth.
void mpc_hook_slow_refault(struct folio *folio, swp_entry_t entry)
{
    struct mem_cgroup *memcg = folio_memcg(folio);
    struct mem_cgroup *swap_memcg;
    struct lru_gen_folio *lrugen;
    unsigned long depth;
    mpc_tick_t stamp;
    u32 swap_depth = 0;
    bool have_swap_depth = false;

    //consume the stamp first, even if we won't record, so the event is
    //removed exactly once (slot free would otherwise remove it again)
    stamp = swap_cgroup_xchg_mpc_tick(entry, 0);
    if (stamp) {
        rcu_read_lock();
        swap_memcg = mem_cgroup_from_id(lookup_swap_cgroup_id(entry));
        if (swap_memcg && swap_memcg->mpc) {
            swap_depth = mpc_hist_remove_get_depth(swap_memcg->mpc->hist,
                                                   stamp - 1);
            //the bin id only means something in the histogram it was
            //recorded in
            have_swap_depth = (swap_memcg == memcg);
        }
        rcu_read_unlock();
    }

    if (!mpc_should_track(folio, memcg))
        return;

    //no stamp (most likely swapped out before this memcg existed), or
    //stamped by another memcg's histogram: treat it as an old event here
    if (!have_swap_depth)
        swap_depth = mpc_hist_get_depth_old(memcg->mpc->hist);

    lrugen = &folio_lruvec(folio)->lrugen;

    //all anon pages in memory + pages swapped out more recently than this one
    depth = mpc_sum_anon_gens(lrugen, lrugen->min_seq[0], lrugen->max_seq);
    depth += swap_depth;
    record_depth(memcg->mpc, depth);

    atomic_inc(&memcg->mpc->promotions);

    mpc_set_page_counted(folio);
}

//called from __mem_cgroup_uncharge_swap when a swap slot is freed. If the
//stamp is still there, the page never came back through do_swap_page (exit,
//munmap, dropped readahead, swapoff): remove its event without a depth.
//Caller holds rcu_read_lock and memcg's id reference.
void mpc_hook_swap_free(struct mem_cgroup *memcg, swp_entry_t entry)
{
    mpc_tick_t stamp = swap_cgroup_xchg_mpc_tick(entry, 0);

    if (stamp && memcg->mpc)
        mpc_hist_remove_get_depth(memcg->mpc->hist, stamp - 1);
}

/* ---------------------------------------------------------------------
 * Export to cgroup fs
 * --------------------------------------------------------------------- */

int mpc_seq_show(struct seq_file *m, struct mpc_endpoint *mpc)
{
	if (!mpc)
		return 0;

	seq_printf(m, "%d %u %u\n", DEPTH_NR_BINS, mpc->binwidth, mpc->max_depth_bin);

	for (int i = 0; i < DEPTH_NR_BINS; i++) {
		seq_printf(m, "%d\n", atomic_read(&mpc->depth_bins[i]));
	}

	seq_printf(m, "promotions %u\n", atomic_read(&mpc->promotions));
	seq_printf(m, "new_pages %u\n", atomic_read(&mpc->new_pages));
	seq_printf(m, "accesses %u\n", atomic_read(&mpc->accesses));

	return 0;
}

u64 mpc_promotions_read(struct mpc_endpoint *mpc)
{
	return mpc ? atomic_read(&mpc->promotions) : 0;
}

u64 mpc_new_pages_read(struct mpc_endpoint *mpc)
{
	return mpc ? atomic_read(&mpc->new_pages) : 0;
}

u64 mpc_accesses_read(struct mpc_endpoint *mpc)
{
	return mpc ? atomic_read(&mpc->accesses) : 0;
}

/* ---------------------------------------------------------------------
 * Thread stuff
 * --------------------------------------------------------------------- */

//callback for pte -- I try to follow the same workflow as lru_gen_look_around in vmscan.c.
static int page_logger_pte_entry(pte_t *pte, unsigned long addr,
                                 unsigned long next, struct mm_walk *walk)
{
    struct folio *folio;
    struct mem_cgroup *memcg = walk->private;
    struct lruvec *lruvec;
    struct vm_area_struct *vma = walk->vma;
    pte_t ptent = ptep_get(pte);
    unsigned long max_seq;
    int old_gen, new_gen;

    //check if the young bit is set, otherwise do nothing
    if (!pte_present(ptent))
        return 0;
    if (!pte_young(ptent))
		return 0;

    folio = vm_normal_folio(vma, addr, ptent);
	if (!folio)
		return 0;

    if (!ptep_test_and_clear_young(vma, addr, pte))
		VM_WARN_ON_ONCE(true);

    /*if we cleared the young bit, then we call the young page mpc handler first
    This is important since the mpc needs that page to be in it's old gen
    to properly count it. Once this is done, we can move the page to the new gen*/

    //mpc count folio and activate it
    //I am trying to copy the folio activation workflow from lru_gen_look_around in vmscan.c here
    lruvec = folio_lruvec(folio);
    old_gen = folio_lru_gen(folio);
    //DEFINE_MAX_SEQ is local to vmscan.c, so read max_seq directly
    max_seq = READ_ONCE(lruvec->lrugen.max_seq);
	new_gen = lru_gen_from_seq(max_seq);

    if (old_gen >= 0)
        mpc_hook_from_gen(folio, &lruvec->lrugen, memcg, old_gen);

    //Move PTE dirtiness to the folio (as MGLRU does)
	if (pte_dirty(ptent) && !folio_test_dirty(folio) &&
	    !(folio_test_anon(folio) && folio_test_swapbacked(folio) &&
	      !folio_test_swapcache(folio)))
		folio_mark_dirty(folio);
    
    if (old_gen < 0)
		folio_set_referenced(folio);
	else if (old_gen != new_gen)
		folio_activate(folio);

    return 0;
}


//walk_ops struct for walk_page_range, to be used in process_mm()
static const struct mm_walk_ops page_logger_walk_ops = {
    .pgd_entry = NULL,
    .p4d_entry = NULL,
    .pud_entry = NULL,
    .pmd_entry = NULL,
    .pte_entry = page_logger_pte_entry,
    .pte_hole = NULL,
    .hugetlb_entry = NULL,
    .test_walk = NULL,
    .pre_vma = NULL,
    .post_vma = NULL,
    .walk_lock = PGWALK_WRLOCK
};


//walk page tables for each process in cgroup
static void scan_memcg(struct mem_cgroup *memcg)
{
    struct css_task_iter it;
    struct task_struct  *task;
    struct mm_struct    *mm;

    css_task_iter_start(&memcg->css, CSS_TASK_ITER_PROCS, &it);

    while ((task = css_task_iter_next(&it))) {
        mm = get_task_mm(task);
        if (!mm)
            continue;

        mmap_write_lock(mm);
        walk_page_range(mm, 0, TASK_SIZE, &page_logger_walk_ops, memcg);
        mmap_write_unlock(mm);
        //TODO: talk to shaurya about this -- flushing tlb increases young bit accuracy for hot pages
        //but maybe changes linux behavior?
        flush_tlb_mm(mm);
        mmput(mm);
    }

    css_task_iter_end(&it);
}

//I decided to have one thread per cgroup to avoid going through every cgroup.
static int mpc_thread_fn(void *data) 
{
    struct mem_cgroup *memcg = data;

    pr_info("new cgroup created -- page logging thread started\n");

    while (!kthread_should_stop()) {
        //schedule_timeout (unlike msleep) returns early when kthread_stop wakes us,
        //so turning tracking off doesn't block for a full interval
        schedule_timeout_interruptible(msecs_to_jiffies(PAGE_WALK_INTERVAL_MS));
        if (kthread_should_stop())
            break;
        scan_memcg(memcg);
    }

    pr_info("page_logger: thread stopping\n");
    return 0;
}


/* ---------------------------------------------------------------------
 * Init / teardown 
 * --------------------------------------------------------------------- */

struct mpc_endpoint *mpc_endpoint_alloc(struct mem_cgroup *memcg)
{
    struct mpc_hist *hist;
    struct mpc_endpoint *mpc;

    if (!mpc_mglru_active())
        return NULL;

    hist = mpc_hist_init();
    if (!hist)
        return NULL;

    mpc = kzalloc(sizeof(struct mpc_endpoint), GFP_KERNEL);
    if (!mpc) {
        mpc_hist_free(hist);
        return NULL;
    }

    mpc->max_depth_bin = DEPTH_NR_BINS - 1;
    mpc->binwidth = MPC_MAX_DEPTH / DEPTH_NR_BINS;
    mpc->enabled = false;   //tracking starts when memory.mpc_enabled is set
    mpc->memcg = memcg;
    mpc->hist = hist;
    mutex_init(&mpc->lock);

    return mpc;
}

bool mpc_is_enabled(struct mpc_endpoint *mpc)
{
    return mpc && READ_ONCE(mpc->enabled);
}

//turning tracking on clears the bins so every run starts from zero
int mpc_set_enabled(struct mpc_endpoint *mpc, bool enable)
{
    struct task_struct *thread;
    int ret = 0;

    mutex_lock(&mpc->lock);

    if (enable == mpc->enabled)
        goto out;

    if (enable) {
        for (int i = 0; i < DEPTH_NR_BINS; i++)
            atomic_set(&mpc->depth_bins[i], 0);
        atomic_set(&mpc->new_pages, 0);
        atomic_set(&mpc->promotions, 0);
        atomic_set(&mpc->accesses, 0);

        thread = kthread_run(mpc_thread_fn, mpc->memcg, "mpc_thread");
        if (IS_ERR(thread)) {
            ret = PTR_ERR(thread);
            goto out;
        }
        mpc->thread = thread;
        WRITE_ONCE(mpc->enabled, true);
    } else {
        WRITE_ONCE(mpc->enabled, false);
        kthread_stop(mpc->thread);
        mpc->thread = NULL;
    }

out:
    mutex_unlock(&mpc->lock);
    return ret;
}

void mpc_endpoint_free(struct mpc_endpoint *mpc)
{
    if (!mpc)
        return;
    if (!IS_ERR_OR_NULL(mpc->thread))
        kthread_stop(mpc->thread);
    mpc_hist_free(mpc->hist);
    kfree(mpc);
}
