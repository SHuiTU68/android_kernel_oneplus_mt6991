/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_KCOMPRESSD_H
#define _LINUX_KCOMPRESSD_H

#include <linux/types.h>

struct kcompressd_job {
	const char *alg;
	const void *src;
	size_t len;
	void *dst;
	size_t dst_len;
	size_t out_len;
	int ret;
};

/*
 * Submit one compression job to the bounded kcompressd queue.  The caller
 * owns @job and must keep it alive until this returns.  Returns 0 on success,
 * -EBUSY if the queue is full, -ETIMEDOUT if a worker did not finish in time.
 */
int kcompressd_submit(struct kcompressd_job *job, unsigned int timeout_ms);

int kcompressd_init(void);
void kcompressd_exit(void);

#endif /* _LINUX_KCOMPRESSD_H */
