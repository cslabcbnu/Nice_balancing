/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_NICEBAL_H
#define _LINUX_NICEBAL_H

#include <linux/types.h>

struct task_struct;

#ifdef CONFIG_NUMA_BALANCING
extern unsigned int sysctl_numa_balancing_nice;

/* A promotion of @nr_pages into node @nid by current failed: node is full. */
void nicebal_promote_failed(int nid, int nr_pages);
/* Must @p hold back its promotion into @nid for a more important task? */
bool nicebal_promote_denied(struct task_struct *p, int nid);
/* A user page is about to be allocated for current: which node to prefer? */
int nicebal_alloc_node(int nid, gfp_t gfp);
#else
static inline int nicebal_alloc_node(int nid, gfp_t gfp)
{
	return nid;
}
static inline void nicebal_promote_failed(int nid, int nr_pages) {}
static inline bool nicebal_promote_denied(struct task_struct *p, int nid)
{
	return false;
}
#endif

#endif /* _LINUX_NICEBAL_H */
