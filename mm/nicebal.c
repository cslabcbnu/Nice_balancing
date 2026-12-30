// SPDX-License-Identifier: GPL-2.0
/*
 * Nice Balancing: priority aware memory tiering.
 *
 * With memory tiering (TPP), a hot page in the slow tier is promoted only
 * if the fast tier has room, and room is made only by demoting pages that
 * look cold.  When the fast tier is full of pages that are all in use,
 * whoever came first keeps it, no matter how important the newcomer is.
 *
 * Here the nice value decides who gives way:
 *
 *  - When a promotion fails because the fast node is full, the nice value
 *    of the faulting task is recorded on that node as unmet demand.
 *  - A worker demotes pages of processes with a higher nice value (less
 *    important) by about the amount that failed.  It takes their coldest
 *    pages first (oldest LRU generation) and reaches for hotter ones only
 *    when that is not enough.
 *  - When a task allocates and the fast node is nearly full, room is made
 *    ahead of it the same way, and the allocation is held back until the
 *    room is there, so its new pages start in the fast tier as long as
 *    anyone less important still has pages to give.
 *  - While that demand is active, tasks less important than the demander
 *    may not promote into the node, so the demoted pages do not bounce
 *    straight back.
 *
 * With every task at the same nice value nothing here ever triggers.
 */
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/pagewalk.h>
#include <linux/mempolicy.h>
#include <linux/memory-tiers.h>
#include <linux/migrate.h>
#include <linux/huge_mm.h>
#include <linux/mm_inline.h>
#include <linux/memcontrol.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/gfp.h>
#include <linux/vmstat.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/nicebal.h>
#include "internal.h"

unsigned int sysctl_numa_balancing_nice __read_mostly;

/* Demand is forgotten this long after the last failed promotion. */
#define NB_DEMAND_TTL		HZ
/* Pages demoted per worker pass: at least / at most. */
#define NB_PASS_MIN		((unsigned long)SZ_16M >> PAGE_SHIFT)
#define NB_PASS_MAX		((unsigned long)SZ_256M >> PAGE_SHIFT)
/* Pages isolated under one mmap_lock hold before they are migrated. */
#define NB_CHUNK		2048UL
/* Victim processes tried in one pass. */
#define NB_MAX_TRIED		16
/* Free memory kept ahead of an allocating task. */
#define NB_HEADROOM		((unsigned long)SZ_256M >> PAGE_SHIFT)
/* Below this much above the low watermark an allocation may spill over. */
#define NB_TIGHT		((unsigned long)SZ_16M >> PAGE_SHIFT)
/* An allocation waiting for room rechecks this often, for at most this long. */
#define NB_ALLOC_WAIT		(HZ / 20)
#define NB_ALLOC_WAIT_MAX	(10 * HZ)
/* Coldness levels of a page: 0 is in use right now, NB_LEVELS - 1 coldest. */
#define NB_LEVELS		4
/* Give a dormant kswapd another chance this often. */
#define NB_REVIVE_PERIOD	(10 * HZ)

struct nb_node {
	int			prio;	/* nice of the most important demander */
	unsigned long		stamp;	/* jiffies of its last failed promotion */
	atomic_long_t		pages;	/* pages that failed since last pass */
	unsigned long		revive;	/* jiffies of last kswapd revival */
	unsigned long		alloc_check;	/* jiffies of last headroom check */
	unsigned long		alloc_stamp;	/* jiffies of last allocation short of room */
	unsigned long		novictim;	/* jiffies of last pass that found nothing */
	wait_queue_head_t	wq;		/* allocations waiting for room */
	/* Scan state, used by the worker only. */
	pid_t			victim;	/* process being scanned */
	unsigned long		cursor;	/* where to continue in that process */
	int			level;	/* take pages at least this cold */
	int			seen;	/* coldest level skipped in this sweep */
	unsigned long		last;	/* jiffies of the last scan */
	struct delayed_work	work;
};

static struct nb_node *nb_nodes __read_mostly;

static inline bool nb_demand_active(struct nb_node *nb)
{
	return time_before(jiffies, READ_ONCE(nb->stamp) + NB_DEMAND_TTL);
}

bool nicebal_promote_denied(struct task_struct *p, int nid)
{
	struct nb_node *nb;

	if (!sysctl_numa_balancing_nice || !nb_nodes)
		return false;

	nb = &nb_nodes[nid];
	if (!nb_demand_active(nb) || task_nice(p) <= READ_ONCE(nb->prio))
		return false;

	count_vm_event(NICEBAL_PROMOTE_DENY);
	return true;
}

/* Record that current wants @nr_pages of room. False if outranked. */
static bool nb_add_demand(struct nb_node *nb, int nr_pages)
{
	int prio = task_nice(current);

	/* A less important task does not override active demand. */
	if (nb_demand_active(nb) && prio > READ_ONCE(nb->prio))
		return false;

	WRITE_ONCE(nb->prio, prio);
	WRITE_ONCE(nb->stamp, jiffies);
	if (nr_pages) {
		atomic_long_add(nr_pages, &nb->pages);
		count_vm_events(NICEBAL_DEMAND, nr_pages);
	}
	if (!delayed_work_pending(&nb->work))
		queue_delayed_work(system_unbound_wq, &nb->work, 1);
	return true;
}

/* Pages missing in the top zone of @nid to have @headroom free. */
static unsigned long nb_shortfall(int nid, unsigned long headroom)
{
	pg_data_t *pgdat = NODE_DATA(nid);
	unsigned long free, mark;
	struct zone *zone;
	int z;

	for (z = pgdat->nr_zones - 1; z >= 0; z--)
		if (managed_zone(pgdat->node_zones + z))
			break;
	if (z < 0)
		return 0;

	zone = pgdat->node_zones + z;
	free = zone_page_state(zone, NR_FREE_PAGES);
	mark = high_wmark_pages(zone) + headroom;
	return free < mark ? mark - free : 0;
}

/* Would an allocation from the top zone of @nid spill to another node? */
static bool nb_tight(int nid)
{
	pg_data_t *pgdat = NODE_DATA(nid);
	struct zone *zone;
	int z;

	for (z = pgdat->nr_zones - 1; z >= 0; z--)
		if (managed_zone(pgdat->node_zones + z))
			break;
	if (z < 0)
		return false;

	zone = pgdat->node_zones + z;
	return zone_page_state(zone, NR_FREE_PAGES) <
		low_wmark_pages(zone) + NB_TIGHT;
}

static inline bool nb_no_victim(struct nb_node *nb)
{
	return time_before(jiffies, READ_ONCE(nb->novictim) + HZ);
}

/*
 * A user page is about to be allocated for current, preferably on @nid.
 * Returns the node to prefer instead.
 */
int nicebal_alloc_node(int nid, gfp_t gfp)
{
	struct nb_node *nb;
	unsigned long now = jiffies;
	int target;

	if (!sysctl_numa_balancing_nice || !nb_nodes || !current->mm)
		return nid;

	nb = &nb_nodes[nid];

	/* Room is being made for a more important task: start in the slow tier. */
	if (nb_demand_active(nb) && task_nice(current) > READ_ONCE(nb->prio)) {
		target = next_demotion_node(nid);
		if (target != NUMA_NO_NODE) {
			count_vm_event(NICEBAL_ALLOC_SLOW);
			return target;
		}
		return nid;
	}

	/* Ask for room ahead of us; look at the watermarks once per tick. */
	if (READ_ONCE(nb->alloc_check) != now) {
		WRITE_ONCE(nb->alloc_check, now);
		if (nb_shortfall(nid, NB_HEADROOM / 2) &&
		    next_demotion_node(nid) != NUMA_NO_NODE &&
		    nb_add_demand(nb, 0))
			WRITE_ONCE(nb->alloc_stamp, now);
	}

	/*
	 * The node is about to overflow.  Hold the allocation back until room
	 * has been made, so the page starts in the fast tier.  Give up only
	 * when nobody less important has pages left to take, when outranked,
	 * or after NB_ALLOC_WAIT_MAX as a safety net.
	 */
	if (gfpflags_allow_blocking(gfp) &&
	    next_demotion_node(nid) != NUMA_NO_NODE) {
		unsigned long timeout = jiffies + NB_ALLOC_WAIT_MAX;
		bool waited = false;

		while (nb_tight(nid) && !nb_no_victim(nb) &&
		       time_before(jiffies, timeout) &&
		       !fatal_signal_pending(current)) {
			/* Keep the demand alive while we wait. */
			if (!nb_add_demand(nb, 0))
				break;
			WRITE_ONCE(nb->alloc_stamp, jiffies);
			waited = true;
			wait_event_timeout(nb->wq,
					   !nb_tight(nid) || nb_no_victim(nb),
					   NB_ALLOC_WAIT);
		}
		if (waited)
			count_vm_event(NICEBAL_ALLOC_WAIT);
	}

	return nid;
}

/* May be called with a page table lock held. */
void nicebal_promote_failed(int nid, int nr_pages)
{
	struct nb_node *nb;
	pg_data_t *pgdat = NODE_DATA(nid);
	unsigned long now = jiffies;

	if (!sysctl_numa_balancing_nice || !nb_nodes)
		return;

	nb = &nb_nodes[nid];

	/*
	 * kswapd stops answering wakeups for a node after too many passes
	 * that reclaimed nothing, and only a successful reclaim revives it.
	 * For tiering that means demotion silently stays off even after the
	 * node gets cold pages again.  Let it retry now and then.
	 */
	if (pgdat->kswapd_failures >= MAX_RECLAIM_RETRIES &&
	    time_after(now, READ_ONCE(nb->revive) + NB_REVIVE_PERIOD)) {
		WRITE_ONCE(nb->revive, now);
		pgdat->kswapd_failures = 0;
	}

	nb_add_demand(nb, nr_pages);
}

/*
 * How cold a page is: 0 for the youngest LRU generation up to NB_LEVELS - 1
 * for one that has not been used for three generations or more.
 */
static int nb_folio_age(struct folio *folio)
{
#ifdef CONFIG_LRU_GEN
	if (lru_gen_enabled()) {
		unsigned long max_seq;
		int gen = folio_lru_gen(folio);

		if (gen < 0)
			return 0;
		rcu_read_lock();
		max_seq = READ_ONCE(folio_lruvec(folio)->lrugen.max_seq);
		rcu_read_unlock();
		return (lru_gen_from_seq(max_seq) - gen + MAX_NR_GENS) %
			MAX_NR_GENS;
	}
#endif
	if (folio_test_active(folio))
		return 0;
	return folio_test_referenced(folio) ? 1 : NB_LEVELS - 1;
}

struct nb_walk {
	int			nid;
	int			level;	/* take pages at least this cold */
	int			seen;	/* coldest level passed over */
	unsigned long		nr;	/* pages isolated in this chunk */
	unsigned long		max;
	unsigned long		next;	/* where the walk stopped */
	bool			stopped;
	struct list_head	list;
};

static void nb_isolate(struct folio *folio, bool young, struct nb_walk *w)
{
	int age;

	if (folio_nid(folio) != w->nid)
		return;
	if (folio_is_zone_device(folio) || folio_test_ksm(folio))
		return;
	/* Keep pages other processes may depend on. */
	if (folio_maybe_mapped_shared(folio))
		return;
	if (!folio_test_lru(folio))
		return;

	/* Touched since the last aging pass: as hot as it gets. */
	age = young ? 0 : nb_folio_age(folio);
	if (age < w->level) {
		w->seen = max(w->seen, age);
		return;
	}
	if (!folio_isolate_lru(folio))
		return;

	list_add_tail(&folio->lru, &w->list);
	node_stat_mod_folio(folio, NR_ISOLATED_ANON + folio_is_file_lru(folio),
			    folio_nr_pages(folio));
	w->nr += folio_nr_pages(folio);
}

static int nb_pmd_entry(pmd_t *pmd, unsigned long addr, unsigned long end,
			struct mm_walk *walk)
{
	struct nb_walk *w = walk->private;
	struct vm_area_struct *vma = walk->vma;
	pte_t *start_pte, *pte;
	spinlock_t *ptl;

	ptl = pmd_trans_huge_lock(pmd, vma);
	if (ptl) {
		pmd_t pmdval = pmdp_get(pmd);

		if (pmd_present(pmdval) && pmd_trans_huge(pmdval) &&
		    !is_huge_zero_pmd(pmdval))
			nb_isolate(pmd_folio(pmdval), pmd_young(pmdval), w);
		spin_unlock(ptl);
		addr = end;
		goto out;
	}

	start_pte = pte = pte_offset_map_lock(walk->mm, pmd, addr, &ptl);
	if (!pte)
		return 0;
	for (; addr != end; pte++, addr += PAGE_SIZE) {
		pte_t ptent = ptep_get(pte);
		struct folio *folio;

		if (!pte_present(ptent))
			continue;
		folio = vm_normal_folio(vma, addr, ptent);
		if (!folio)
			continue;
		nb_isolate(folio, pte_young(ptent), w);
		if (w->nr >= w->max) {
			addr += PAGE_SIZE;
			break;
		}
	}
	pte_unmap_unlock(start_pte, ptl);
out:
	cond_resched();
	if (w->nr >= w->max) {
		w->next = addr;
		w->stopped = true;
		return 1;
	}
	return 0;
}

static int nb_test_walk(unsigned long start, unsigned long end,
			struct mm_walk *walk)
{
	struct vm_area_struct *vma = walk->vma;

	if (!vma_migratable(vma) || (vma->vm_flags & VM_LOCKED))
		return 1;
	return 0;
}

static const struct mm_walk_ops nb_walk_ops = {
	.pmd_entry	= nb_pmd_entry,
	.test_walk	= nb_test_walk,
	.walk_lock	= PGWALK_RDLOCK,
};

/*
 * Demote up to @want pages of @mm from node @nid.
 *
 * The address space is swept once per coldness level, coldest first; a
 * sweep that ends short moves on to the coldest level it passed over.  The
 * position is kept across calls.  Returns the number demoted; fewer than
 * @want means there is nothing left to take.
 */
static unsigned long nb_demote_mm(struct nb_node *nb, int nid,
				  struct mm_struct *mm, pid_t pid,
				  unsigned long want)
{
	unsigned long limit = mm->task_size;
	unsigned long demoted = 0;
	struct nb_walk w = { .nid = nid };

	INIT_LIST_HEAD(&w.list);

	if (nb->victim != pid || nb->cursor >= limit ||
	    time_after(jiffies, nb->last + NB_DEMAND_TTL)) {
		nb->victim = pid;
		nb->cursor = 0;
		nb->level = NB_LEVELS - 1;
		nb->seen = -1;
	}

	while (demoted < want) {
		w.nr = 0;
		w.max = min(want - demoted, NB_CHUNK);
		w.stopped = false;
		w.level = nb->level;
		w.seen = nb->seen;

		mmap_read_lock(mm);
		walk_page_range(mm, nb->cursor, limit, &nb_walk_ops, &w);
		mmap_read_unlock(mm);
		nb->seen = w.seen;

		if (!list_empty(&w.list)) {
			demoted += demote_folio_list(&w.list, NODE_DATA(nid));
			putback_movable_pages(&w.list);
			wake_up_all(&nb->wq);
		}

		if (w.stopped && w.next < limit) {
			nb->cursor = w.next;
		} else {
			/* Sweep complete: go on with hotter pages, if any. */
			nb->cursor = 0;
			if (nb->seen < 0) {
				nb->level = NB_LEVELS - 1;
				break;
			}
			nb->level = nb->seen;
			nb->seen = -1;
		}
		cond_resched();
	}

	nb->last = jiffies;
	return demoted;
}

/* The least important process above @prio that was not tried yet. */
static struct mm_struct *nb_pick_victim(int prio, pid_t *tried, int nr_tried,
					pid_t *pidp)
{
	struct task_struct *p, *best = NULL;
	struct mm_struct *mm;
	int best_nice = prio;

	rcu_read_lock();
	for_each_process(p) {
		int i, n;

		if (p->flags & (PF_KTHREAD | PF_EXITING))
			continue;
		n = task_nice(p);
		if (n <= best_nice)
			continue;
		for (i = 0; i < nr_tried; i++)
			if (tried[i] == p->pid)
				break;
		if (i < nr_tried)
			continue;
		best = p;
		best_nice = n;
	}
	if (best)
		get_task_struct(best);
	rcu_read_unlock();

	if (!best)
		return NULL;

	*pidp = best->pid;
	mm = get_task_mm(best);
	put_task_struct(best);
	return mm;
}

static unsigned long nb_demote(struct nb_node *nb, int nid, int prio,
			       unsigned long want)
{
	pid_t tried[NB_MAX_TRIED];
	unsigned long done = 0;
	int nr_tried = 0;

	while (done < want && nr_tried < NB_MAX_TRIED) {
		struct mm_struct *mm;
		pid_t pid = 0;

		mm = nb_pick_victim(prio, tried, nr_tried, &pid);
		if (!pid)
			break;
		if (mm) {
			done += nb_demote_mm(nb, nid, mm, pid, want - done);
			mmput(mm);
			if (done >= want)
				break;
		}
		/* Nothing more to take from this one. */
		tried[nr_tried++] = pid;
	}
	return done;
}

static void nb_work_fn(struct work_struct *work)
{
	struct nb_node *nb = container_of(to_delayed_work(work),
					  struct nb_node, work);
	int nid = nb - nb_nodes;
	unsigned long want, done;

	want = atomic_long_xchg(&nb->pages, 0);
	if (!sysctl_numa_balancing_nice || !nb_demand_active(nb))
		return;
	if (next_demotion_node(nid) == NUMA_NO_NODE)
		return;

	if (want)
		want = max(want, NB_PASS_MIN);
	/* Keep room ahead of a task that is allocating. */
	if (time_before(jiffies, READ_ONCE(nb->alloc_stamp) + NB_DEMAND_TTL))
		want = max(want, nb_shortfall(nid, NB_HEADROOM));
	if (!want) {
		queue_delayed_work(system_unbound_wq, &nb->work, 1);
		return;
	}
	want = min(want, NB_PASS_MAX);
	done = nb_demote(nb, nid, READ_ONCE(nb->prio), want);
	if (done) {
		count_vm_events(NICEBAL_DEMOTE, done);
		/* There is room again: kswapd need not stay dormant. */
		NODE_DATA(nid)->kswapd_failures = 0;
	} else {
		WRITE_ONCE(nb->novictim, jiffies);
	}
	wake_up_all(&nb->wq);

	/* No victim had anything left: do not spin on page table walks. */
	if (nb_demand_active(nb))
		queue_delayed_work(system_unbound_wq, &nb->work,
				   done ? 1 : HZ / 10);
}

static int __init nicebal_init(void)
{
	struct nb_node *nodes;
	int nid;

	nodes = kcalloc(nr_node_ids, sizeof(*nodes), GFP_KERNEL);
	if (!nodes)
		return -ENOMEM;

	for (nid = 0; nid < nr_node_ids; nid++) {
		nodes[nid].prio = MAX_NICE + 1;
		nodes[nid].stamp = jiffies - 2 * NB_DEMAND_TTL;
		nodes[nid].revive = jiffies;
		nodes[nid].alloc_stamp = jiffies - 2 * NB_DEMAND_TTL;
		nodes[nid].last = jiffies;
		nodes[nid].novictim = jiffies - 2 * HZ;
		init_waitqueue_head(&nodes[nid].wq);
		atomic_long_set(&nodes[nid].pages, 0);
		INIT_DELAYED_WORK(&nodes[nid].work, nb_work_fn);
	}
	nb_nodes = nodes;
	return 0;
}
subsys_initcall(nicebal_init);
