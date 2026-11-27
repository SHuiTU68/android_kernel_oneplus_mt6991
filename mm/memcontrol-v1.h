/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Minimal 6.6 backport of the cgroup v1 memcg helper header.
 *
 * Linux 6.12 moved the legacy (cgroup v1) memcg helpers into this header so
 * out-of-tree consumers such as the memcomp KUnit tests can reach them.  This
 * tree keeps the implementation in mm/memcontrol.c, so only the symbols the
 * tests actually use are declared here.
 */
#ifndef _MM_MEMCONTROL_V1_H
#define _MM_MEMCONTROL_V1_H

#include <linux/memcontrol.h>

#ifdef CONFIG_MEMCG
unsigned long memcg_events(struct mem_cgroup *memcg, int event);
#else
static inline unsigned long memcg_events(struct mem_cgroup *memcg, int event)
{
	return 0;
}
#endif

#endif /* _MM_MEMCONTROL_V1_H */
