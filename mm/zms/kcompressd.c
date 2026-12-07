// SPDX-License-Identifier: GPL-2.0
/*
 * kcompressd - two bounded compression workers for HDDC/ZMS.
 *
 * This is deliberately independent of memcomp and of the swap cache.  The
 * foreground caller only enqueues a job; a worker owns the crypto_comp and
 * fills the destination buffer.  A full queue returns -EBUSY immediately so
 * reclaim never waits behind an unbounded backlog.
 */
#include <linux/completion.h>
#include <linux/crypto.h>
#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <crypto/algapi.h>
#include "kcompressd.h"

#define KCOMPRESSD_MAX_QUEUE	8
#define KCOMPRESSD_WORKERS	2

struct kcompressd_job_node {
	struct list_head node;
	struct kcompressd_job *job;
	struct completion done;
};

static LIST_HEAD(kcompressd_queue);
static DEFINE_SPINLOCK(kcompressd_lock);
static DECLARE_WAIT_QUEUE_HEAD(kcompressd_wait);
static struct task_struct *kcompressd_workers[KCOMPRESSD_WORKERS];
static unsigned int kcompressd_queue_len;
static bool kcompressd_stopping;

static int kcompressd_run_job(struct kcompressd_job *job)
{
	struct crypto_comp *tfm;
	unsigned int dst_len;
	int ret;

	tfm = crypto_alloc_comp(job->alg, 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);

	dst_len = job->dst_len;
	ret = crypto_comp_compress(tfm, job->src, job->len, job->dst,
				   &dst_len);
	if (!ret)
		job->out_len = dst_len;

	crypto_free_comp(tfm);
	return ret;
}

static int kcompressd_fn(void *data)
{
	unsigned int id = (unsigned long)data;

	while (!READ_ONCE(kcompressd_stopping)) {
		struct kcompressd_job_node *node;
		struct kcompressd_job *job;

		wait_event_interruptible(kcompressd_wait,
					 !list_empty(&kcompressd_queue) ||
					 READ_ONCE(kcompressd_stopping));
		if (READ_ONCE(kcompressd_stopping))
			break;

		spin_lock(&kcompressd_lock);
		if (list_empty(&kcompressd_queue)) {
			spin_unlock(&kcompressd_lock);
			continue;
		}
		node = list_first_entry(&kcompressd_queue,
					struct kcompressd_job_node, node);
		list_del_init(&node->node);
		kcompressd_queue_len--;
		spin_unlock(&kcompressd_lock);

		job = node->job;
		job->ret = kcompressd_run_job(job);
		complete(&node->done);
		pr_debug_ratelimited("kcompressd/%u: alg=%s len=%zu ret=%d\n",
				     id, job->alg, job->len, job->ret);
	}

	return 0;
}

int kcompressd_submit(struct kcompressd_job *job, unsigned int timeout_ms)
{
	struct kcompressd_job_node node;
	unsigned long left;

	if (!job || !job->alg || !job->src || !job->dst || !job->len ||
	    !job->dst_len)
		return -EINVAL;

	init_completion(&node.done);
	node.job = job;
	job->ret = -EINPROGRESS;

	spin_lock(&kcompressd_lock);
	if (kcompressd_queue_len >= KCOMPRESSD_MAX_QUEUE) {
		spin_unlock(&kcompressd_lock);
		return -EBUSY;
	}
	list_add_tail(&node.node, &kcompressd_queue);
	kcompressd_queue_len++;
	spin_unlock(&kcompressd_lock);
	wake_up(&kcompressd_wait);

	left = wait_for_completion_timeout(&node.done,
					   msecs_to_jiffies(timeout_ms));
	if (!left) {
		/*
		 * The worker may have already taken the node.  If it is still
		 * queued, remove it while holding the queue lock and return;
		 * otherwise wait for the in-flight worker to finish before the
		 * stack node goes away.
		 */
		spin_lock(&kcompressd_lock);
		if (!list_empty(&node.node)) {
			list_del_init(&node.node);
			kcompressd_queue_len--;
			spin_unlock(&kcompressd_lock);
			return -ETIMEDOUT;
		}
		spin_unlock(&kcompressd_lock);
		wait_for_completion(&node.done);
	}

	return job->ret;
}

int kcompressd_init(void)
{
	int i;

	kcompressd_stopping = false;
	kcompressd_queue_len = 0;

	for (i = 0; i < KCOMPRESSD_WORKERS; i++) {
		kcompressd_workers[i] = kthread_run(kcompressd_fn,
						    (void *)(unsigned long)i,
						    "kcompressd/%d", i);
		if (IS_ERR(kcompressd_workers[i])) {
			int ret = PTR_ERR(kcompressd_workers[i]);

			kcompressd_workers[i] = NULL;
			kcompressd_exit();
			return ret;
		}
	}

	pr_info("kcompressd: %d workers, queue %d\n",
		KCOMPRESSD_WORKERS, KCOMPRESSD_MAX_QUEUE);
	return 0;
}

void kcompressd_exit(void)
{
	int i;

	WRITE_ONCE(kcompressd_stopping, true);
	wake_up_all(&kcompressd_wait);

	for (i = 0; i < KCOMPRESSD_WORKERS; i++) {
		if (kcompressd_workers[i]) {
			kthread_stop(kcompressd_workers[i]);
			kcompressd_workers[i] = NULL;
		}
	}
}

late_initcall(kcompressd_init);
