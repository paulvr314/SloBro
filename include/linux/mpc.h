/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mm/mpc.h
 *
 * Declarations for MPC (memory performance curve) tracking.
 *
 * This header is intentionally thin: it only forward-declares the types
 * it needs and exposes function prototypes that take pointers. It must
 * NOT include <linux/memcontrol.h>, since this header is included from
 * <linux/mm_inline.h>, which is included from memcontrol.c itself --
 * pulling the full memcontrol.h in here would risk a circular include.
 * Any code that needs the full definition of struct mem_cgroup (or
 * needs to dereference memcg->mpc) belongs in mpc.c, not in this header.
 */

#ifndef _MPC_H
#define _MPC_H

#include <linux/mm_types.h>    /* swp_entry_t; mm_inline.h already pulls it in via swap.h */

#define DEPTH_NR_BINS         1000
#define MPC_MAX_DEPTH         200000

/* Forward declarations only -- these types are used exclusively as
 * pointers in this header, so we never need their full definitions
 * here. Full definitions are pulled in by mpc.c as needed.
 */
struct folio;
struct mem_cgroup;
struct lru_gen_folio;
struct mpc_endpoint;

/* ---------------------------------------------------------------------
 * folio counted flag helpers
 * --------------------------------------------------------------------- */

//check page counted and clear
bool mpc_page_already_counted(struct folio *folio);

//set page counted
void mpc_set_page_counted(struct folio *folio);

/* ---------------------------------------------------------------------
 * Access-recording hooks
 *
 * These are called from the various MGLRU access/refault paths
 * (memory.c, vmscan.c, mpc.c) to record a page-access depth sample.
 * Each hook internally checks mpc_should_track() (anon-only, mpc
 * enabled) before doing any real work, so callers do not need to
 * pre-filter -- just call unconditionally at the relevant hook site.
 * --------------------------------------------------------------------- */

/* Case 4: first-time access (folio just assigned its first generation) */
void mpc_hook_first_access(struct folio *folio);

/* Case 1: in-memory re-access; old_gen is the generation the folio was
 * accessed from (younger gens + half own gen gives the depth).
 */
void mpc_hook_from_gen(struct folio *folio, struct lru_gen_folio *lrugen,
			struct mem_cgroup *memcg, int old_gen);

/* Case 2: refault -- a swapped-out page was accessed and mapped back in.
 * Called from do_swap_page before swap_free(entry), while the slot (and its
 * stamp) still exists.
 */
void mpc_hook_slow_refault(struct folio *folio, swp_entry_t entry);

/* Swap tracking: stamp the swap-out hist bin id in the slot (__remove_mapping), and
 * drop the event if the slot is freed without a refault (swap uncharge).
 */
void mpc_hook_swapout(struct folio *folio, swp_entry_t entry);
void mpc_hook_swap_free(struct mem_cgroup *memcg, swp_entry_t entry);

/* Display MPC metrics in cgroup seq_file */
int mpc_seq_show(struct seq_file *m, struct mpc_endpoint *mpc);

u64 mpc_promotions_read(struct mpc_endpoint *mpc);
u64 mpc_new_pages_read(struct mpc_endpoint *mpc);
u64 mpc_accesses_read(struct mpc_endpoint *mpc);

/* memory.mpc_enabled switch. Tracking is off by default; turning it on
 * clears the bins and starts the page walk thread, turning it off stops it.
 */
bool mpc_is_enabled(struct mpc_endpoint *mpc);
int mpc_set_enabled(struct mpc_endpoint *mpc, bool enable);

//use for testing
void mpc_log_skip(struct folio *folio);

/* ---------------------------------------------------------------------
 * Init / teardown
 *
 * Called from mem_cgroup_css_alloc()/mem_cgroup_css_free() (or
 * equivalent) in memcontrol.c. That file already includes the full
 * memcontrol.h itself, so passing struct mem_cgroup * here by pointer
 * is safe -- mpc.h only needs the forward declaration above.
 * --------------------------------------------------------------------- */

struct mpc_endpoint *mpc_endpoint_alloc(struct mem_cgroup *memcg);
void mpc_endpoint_free(struct mpc_endpoint *mpc);

#endif /* _MPC_H */
