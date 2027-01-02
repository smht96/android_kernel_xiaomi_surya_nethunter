/*
 * Copyright (c) 2014-2019 The Linux Foundation. All rights reserved.
 *
 * Permission to use, copy, modify, and/or distribute this software for
 * any purpose with or without fee is hereby granted, provided that the
 * above copyright notice and this permission notice appear in all
 * copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 * DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
 * PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <scheduler_core.h>
#include <linux/barrier.h>
#include <linux/wait.h>
#include <qdf_atomic.h>
#include "qdf_flex_mem.h"

static struct scheduler_ctx g_sched_ctx;
static struct scheduler_ctx *gp_sched_ctx;

DEFINE_QDF_FLEX_MEM_POOL(sched_pool, sizeof(struct scheduler_msg),
			 WLAN_SCHED_REDUCTION_LIMIT);

#ifdef WLAN_SCHED_HISTORY_SIZE

/**
 * struct sched_history_item - metrics for a scheduler message
 * @callback: the message's execution callback
 * @type_id: the message's type_id
 * @queue_id: Id of the queue the message was added to
 * @queue_start_us: timestamp when the message was queued in microseconds
 * @queue_duration_us: duration the message was queued in microseconds
 * @queue_depth: depth of the queue when the message was queued
 * @run_start_us: timesatmp when the message started execution in microseconds
 * @run_duration_us: duration the message was executed in microseconds
 */
struct sched_history_item {
	void *callback;
	uint32_t type_id;
	QDF_MODULE_ID queue_id;
	uint64_t queue_start_us;
	uint32_t queue_duration_us;
	uint32_t queue_depth;
	uint64_t run_start_us;
	uint32_t run_duration_us;
};

static struct sched_history_item sched_history[WLAN_SCHED_HISTORY_SIZE];
static uint32_t sched_history_index;

static void sched_history_queue(struct scheduler_mq_type *queue,
				struct scheduler_msg *msg)
{
	msg->queue_id = queue->qid;
	msg->queue_depth = qdf_list_size(&queue->mq_list);
	msg->queued_at_us = qdf_get_log_timestamp_usecs();
}

static void sched_history_start(struct scheduler_msg *msg)
{
	uint64_t started_at_us = qdf_get_log_timestamp_usecs();
	struct sched_history_item hist = {
		.callback = msg->callback,
		.type_id = msg->type,
		.queue_start_us = msg->queued_at_us,
		.queue_duration_us = started_at_us - msg->queued_at_us,
		.queue_depth = msg->queue_depth,
		.run_start_us = started_at_us,
	};

	sched_history[sched_history_index] = hist;
}

static void sched_history_stop(void)
{
	struct sched_history_item *hist = &sched_history[sched_history_index];
	uint64_t stopped_at_us = qdf_get_log_timestamp_usecs();

	hist->run_duration_us = stopped_at_us - hist->run_start_us;

	sched_history_index++;
	sched_history_index %= WLAN_SCHED_HISTORY_SIZE;
}

#else /* WLAN_SCHED_HISTORY_SIZE */

static inline void sched_history_queue(struct scheduler_mq_type *queue,
				       struct scheduler_msg *msg) { }
static inline void sched_history_start(struct scheduler_msg *msg) { }
static inline void sched_history_stop(void) { }

#endif /* WLAN_SCHED_HISTORY_SIZE */

QDF_STATUS scheduler_create_ctx(struct scheduler_ctx **sched_ctx)
{
	static bool post_gate_inited;
	int i;

	if (!sched_ctx)
		return QDF_STATUS_E_INVAL;

	/*
	 * post_lock and post_drained_wq are initialised exactly
	 * once for the life of the static context: a late
	 * producer may still hold or wait on post_lock across a
	 * deinit/reinit cycle to discover the closed gate, and
	 * re-initialising a spinlock another CPU holds breaks
	 * mutual exclusion. Field updates below take the lock
	 * for the same reason. post_generation is monotonic
	 * across init cycles, so a producer that captured a
	 * generation before deinit is rejected after re-init
	 * instead of delivering a stale message into the new
	 * epoch.
	 *
	 * The context is deliberately NOT published here:
	 * queues, mappings, events, waitqueue and timer are
	 * initialised by scheduler_init_locked() afterwards, and
	 * scheduler_publish_ctx() exposes gp_sched_ctx only as
	 * the final init step. Concurrent public callers see
	 * either no context or a fully initialised one.
	 */
	if (!post_gate_inited) {
		qdf_spinlock_create(&g_sched_ctx.post_lock);
		qdf_init_waitqueue_head(&g_sched_ctx.post_drained_wq);
		for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++)
			qdf_init_waitqueue_head(
				&g_sched_ctx.queue_ctx.slot_drained_wq[i]);
		post_gate_inited = true;
	}
	qdf_spin_lock_irqsave(&g_sched_ctx.post_lock);
	g_sched_ctx.initialized = false;
	g_sched_ctx.accepting = false;
	g_sched_ctx.post_generation++;
	g_sched_ctx.sch_thread = NULL;
	g_sched_ctx.sch_last_qidx = 0;
	g_sched_ctx.sch_event_flag = 0;
	g_sched_ctx.watchdog_callback = NULL;
	g_sched_ctx.hdd_callback = NULL;
	g_sched_ctx.legacy_wma_handler = NULL;
	g_sched_ctx.legacy_sys_handler = NULL;
	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++) {
		g_sched_ctx.queue_ctx.scheduler_msg_process_fn[i] = NULL;
		g_sched_ctx.queue_ctx.sch_msg_q[i].qid =
			QDF_MODULE_ID_MAX;
		/*
		 * slot_active is deliberately not reset: it must
		 * already be zero (deinit drains post_inflight,
		 * which deregistration/flush accounting holds, and
		 * lifecycle serialisation excludes a concurrent
		 * disable/deinit flush), and resetting it would
		 * mask a leaked dispatch/flush reference.
		 */
		g_sched_ctx.queue_ctx.slot_state[i] =
			SCHEDULER_SLOT_FREE;
		qdf_mem_zero(g_sched_ctx.queue_ctx.flush_owners[i],
			     sizeof(g_sched_ctx.queue_ctx.flush_owners[i]));
		/* slot_generation deliberately not reset (monotonic). */
	}
	for (i = 0; i < QDF_MODULE_ID_MAX; i++)
		g_sched_ctx.queue_ctx.scheduler_msg_qid_to_qidx[i] =
					SCHEDULER_NUMBER_OF_MSG_QUEUE;
	qdf_spin_unlock_irqrestore(&g_sched_ctx.post_lock);
	qdf_flex_mem_init(&sched_pool);
	*sched_ctx = &g_sched_ctx;

	return QDF_STATUS_SUCCESS;
}

void scheduler_publish_ctx(void)
{
	/*
	 * Mark initialized under post_lock, then publish with a
	 * release store so a caller that observes gp_sched_ctx
	 * also observes queues/events/timer initialised before
	 * this point.
	 */
	qdf_spin_lock_irqsave(&g_sched_ctx.post_lock);
	g_sched_ctx.initialized = true;
	qdf_spin_unlock_irqrestore(&g_sched_ctx.post_lock);
	smp_store_release(&gp_sched_ctx, &g_sched_ctx);
}

void scheduler_unpublish_ctx(void)
{
	smp_store_release(&gp_sched_ctx, NULL);
}

QDF_STATUS scheduler_destroy_ctx(void)
{
	/*
	 * Unpublish first. A producer that already fetched the
	 * (static) context then observes accepting == false under
	 * post_lock and rejects without touching queues or the pool.
	 * post_lock itself is intentionally not destroyed: the
	 * context memory outlives deinit and a late producer may
	 * still take the lock to discover the closed gate.
	 */
	scheduler_unpublish_ctx();
	qdf_flex_mem_deinit(&sched_pool);

	return QDF_STATUS_SUCCESS;
}

struct scheduler_ctx *scheduler_get_context(void)
{
	/*
	 * No QDF_BUG on NULL: public operations explicitly
	 * handle a NULL context so late callers before init or
	 * after deinit reject cleanly instead of panicking in
	 * PANIC_ON_BUG builds.
	 */
	return smp_load_acquire(&gp_sched_ctx);
}

static QDF_STATUS scheduler_mq_init(struct scheduler_mq_type *msg_q)
{
	sched_enter();

	qdf_spinlock_create(&msg_q->mq_lock);
	qdf_list_create(&msg_q->mq_list, SCHEDULER_CORE_MAX_MESSAGES);

	sched_exit();

	return QDF_STATUS_SUCCESS;
}

static void scheduler_mq_deinit(struct scheduler_mq_type *msg_q)
{
	sched_enter();

	qdf_list_destroy(&msg_q->mq_list);
	qdf_spinlock_destroy(&msg_q->mq_lock);

	sched_exit();
}

static qdf_atomic_t __sched_queue_depth;
static qdf_atomic_t __sched_dup_fail_count;

static QDF_STATUS scheduler_all_queues_init(struct scheduler_ctx *sched_ctx)
{
	QDF_STATUS status;
	int i;

	sched_enter();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	qdf_atomic_set(&__sched_queue_depth, 0);

	/* Initialize all message queues */
	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++) {
		status = scheduler_mq_init(&sched_ctx->queue_ctx.sch_msg_q[i]);
		if (QDF_STATUS_SUCCESS != status)
			return status;
	}

	/* Initialize all qid to qidx mapping to invalid values */
	for (i = 0; i < QDF_MODULE_ID_MAX; i++)
		sched_ctx->queue_ctx.scheduler_msg_qid_to_qidx[i] =
					SCHEDULER_NUMBER_OF_MSG_QUEUE;

	sched_exit();

	return status;
}

static QDF_STATUS scheduler_all_queues_deinit(struct scheduler_ctx *sched_ctx)
{
	int i;

	sched_enter();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	/*
	 * Invalidate mappings/handlers first, under post_lock,
	 * so no concurrent lookup can resolve a queue that is
	 * about to be destroyed.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	for (i = 0; i < QDF_MODULE_ID_MAX; i++)
		sched_ctx->queue_ctx.scheduler_msg_qid_to_qidx[i] =
					SCHEDULER_NUMBER_OF_MSG_QUEUE;
	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++) {
		sched_ctx->queue_ctx.scheduler_msg_process_fn[i] = NULL;
		sched_ctx->queue_ctx.sch_msg_q[i].qid =
			QDF_MODULE_ID_MAX;
		sched_ctx->queue_ctx.slot_state[i] =
			SCHEDULER_SLOT_FREE;
	}
	sched_ctx->sch_last_qidx = 0;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	/* De-Initialize all message queues */
	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++)
		scheduler_mq_deinit(&sched_ctx->queue_ctx.sch_msg_q[i]);

	sched_exit();

	return QDF_STATUS_SUCCESS;
}

void scheduler_mq_put(struct scheduler_mq_type *msg_q,
		      struct scheduler_msg *msg)
{
	qdf_spin_lock_irqsave(&msg_q->mq_lock);
	sched_history_queue(msg_q, msg);
	qdf_list_insert_back(&msg_q->mq_list, &msg->node);
	qdf_spin_unlock_irqrestore(&msg_q->mq_lock);
}

void scheduler_mq_put_front(struct scheduler_mq_type *msg_q,
			    struct scheduler_msg *msg)
{
	qdf_spin_lock_irqsave(&msg_q->mq_lock);
	sched_history_queue(msg_q, msg);
	qdf_list_insert_front(&msg_q->mq_list, &msg->node);
	qdf_spin_unlock_irqrestore(&msg_q->mq_lock);
}

struct scheduler_msg *scheduler_mq_get(struct scheduler_mq_type *msg_q)
{
	QDF_STATUS status;
	qdf_list_node_t *node;

	qdf_spin_lock_irqsave(&msg_q->mq_lock);
	status = qdf_list_remove_front(&msg_q->mq_list, &node);
	qdf_spin_unlock_irqrestore(&msg_q->mq_lock);

	if (QDF_IS_STATUS_ERROR(status))
		return NULL;

	return qdf_container_of(node, struct scheduler_msg, node);
}

QDF_STATUS scheduler_queues_deinit(struct scheduler_ctx *sched_ctx)
{
	return scheduler_all_queues_deinit(sched_ctx);
}

QDF_STATUS scheduler_queues_init(struct scheduler_ctx *sched_ctx)
{
	QDF_STATUS status;

	sched_enter();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	status = scheduler_all_queues_init(sched_ctx);
	if (QDF_IS_STATUS_ERROR(status)) {
		scheduler_all_queues_deinit(sched_ctx);
		sched_err("Failed to initialize the msg queues");
		return status;
	}

	sched_debug("Queue init passed");

	sched_exit();

	return QDF_STATUS_SUCCESS;
}

struct scheduler_msg *scheduler_core_msg_dup(struct scheduler_msg *msg)
{
	struct scheduler_msg *dup;

	if (qdf_atomic_inc_return(&__sched_queue_depth) >
	    SCHEDULER_CORE_MAX_MESSAGES)
		goto buffer_full;

	dup = qdf_flex_mem_alloc(&sched_pool);
	if (!dup) {
		sched_err("out of memory");
		goto dec_queue_count;
	}

	qdf_mem_copy(dup, msg, sizeof(*dup));

	qdf_atomic_set(&__sched_dup_fail_count, 0);

	return dup;

buffer_full:
	if (qdf_atomic_inc_return(&__sched_dup_fail_count) >
	    SCHEDULER_WRAPPER_MAX_FAIL_COUNT)
		QDF_DEBUG_PANIC("Scheduler buffer is full");


dec_queue_count:
	qdf_atomic_dec(&__sched_queue_depth);

	return NULL;
}

void scheduler_core_msg_free(struct scheduler_msg *msg)
{
	qdf_flex_mem_free(&sched_pool, msg);
	qdf_atomic_dec(&__sched_queue_depth);
}

int scheduler_core_pool_occupancy(void)
{
	return qdf_atomic_read(&__sched_queue_depth);
}

static void scheduler_thread_process_queues(struct scheduler_ctx *sch_ctx,
					    bool *shutdown)
{
	int i;
	QDF_STATUS status;
	struct scheduler_msg *msg;
	scheduler_msg_process_fn_t process_fn;
	hdd_suspend_callback hdd_callback;
	QDF_MODULE_ID qid;

	if (!sch_ctx) {
		QDF_DEBUG_PANIC("sch_ctx is null");
		return;
	}

	/* start with highest priority queue : timer queue at index 0 */
	i = 0;
	while (i < SCHEDULER_NUMBER_OF_MSG_QUEUE) {
		/* Check if MC needs to shutdown */
		if (qdf_atomic_test_bit(MC_SHUTDOWN_EVENT_MASK,
					&sch_ctx->sch_event_flag)) {
			sched_debug("scheduler thread signaled to shutdown");
			*shutdown = true;

			/* Check for any Suspend Indication */
			if (qdf_atomic_test_and_clear_bit(MC_SUSPEND_EVENT_MASK,
						&sch_ctx->sch_event_flag)) {
				/* Unblock anyone waiting on suspend */
				qdf_spin_lock_irqsave(&sch_ctx->post_lock);
				hdd_callback = sch_ctx->hdd_callback;
				qdf_spin_unlock_irqrestore(
						&sch_ctx->post_lock);
				if (hdd_callback)
					hdd_callback();
			}

			break;
		}

		/*
		 * Honour a suspend request between messages, not
		 * only once every queue has drained: a busy queue
		 * otherwise starves the suspend handshake until
		 * the HDD timeout. Queued messages stay queued
		 * (exactly as for messages posted while suspended)
		 * and the POST bit re-arms processing after
		 * resume, including if resume clears the suspend
		 * bit before the suspend block below runs.
		 */
		if (qdf_atomic_test_bit(MC_SUSPEND_EVENT_MASK,
					&sch_ctx->sch_event_flag)) {
			qdf_atomic_set_bit(MC_POST_EVENT_MASK,
					   &sch_ctx->sch_event_flag);
			break;
		}

		/*
		 * Snapshot handler/qid and take a slot_active
		 * reference under post_lock, only while REGISTERED.
		 * Deregistration marks the slot DRAINING under the
		 * same lock before flushing and waiting for
		 * slot_active == 0, so either this dispatch is
		 * counted (deregistration waits for it, handler
		 * context stays alive) or the slot is already
		 * DRAINING/FREE and the queue is skipped with its
		 * messages left for the deregister flush. The
		 * handler itself runs unlocked below; no callback
		 * ever runs under post_lock.
		 */
		qdf_spin_lock_irqsave(&sch_ctx->post_lock);
		if (sch_ctx->queue_ctx.slot_state[i] !=
		    SCHEDULER_SLOT_REGISTERED ||
		    !sch_ctx->queue_ctx.scheduler_msg_process_fn[i]) {
			qdf_spin_unlock_irqrestore(&sch_ctx->post_lock);
			i++;
			continue;
		}
		process_fn = sch_ctx->queue_ctx.scheduler_msg_process_fn[i];
		qid = sch_ctx->queue_ctx.sch_msg_q[i].qid;
		qdf_atomic_inc(&sch_ctx->queue_ctx.slot_active[i]);
		qdf_spin_unlock_irqrestore(&sch_ctx->post_lock);

		msg = scheduler_mq_get(&sch_ctx->queue_ctx.sch_msg_q[i]);
		if (!msg) {
			scheduler_slot_active_dec(sch_ctx, i);
			/* check next queue */
			i++;
			continue;
		}

		sch_ctx->watchdog_msg_type = msg->type;
		sch_ctx->watchdog_callback = msg->callback;

		sched_history_start(msg);
		qdf_timer_start(&sch_ctx->watchdog_timer,
				SCHEDULER_WATCHDOG_TIMEOUT);
		status = process_fn(msg);
		qdf_timer_stop(&sch_ctx->watchdog_timer);
		sched_history_stop();

		if (QDF_IS_STATUS_ERROR(status))
			sched_err("Failed processing Qid[%d] message", qid);

		scheduler_core_msg_free(msg);
		scheduler_slot_active_dec(sch_ctx, i);

		/*
		 * Start again with the highest priority queue
		 * (index 0 = SYS timer queue; registration order
		 * in cds_api.c gives SYS > TARGET_IF > PE > SME >
		 * OS_IF > SCAN). This strict-priority restart is
		 * the existing ordering contract: timer expiries
		 * (including the heartbeat probe timer) and PE
		 * control messages are never delayed behind a
		 * quantum of lower-queue work. A per-pass quantum
		 * to bound SCAN/OS_IF starvation would change
		 * that contract (a handler may post to a higher
		 * queue expecting it to run before the next
		 * lower-queue message), and no queue-depth /
		 * dispatch-latency instrumentation exists yet to
		 * prove a quantum safe or size it. Instrument
		 * first (per-queue depth, wait and run time under
		 * flood), then revisit; do not drive-by a quantum.
		 * The SC-D per-queue depth caps bound how much
		 * lower-queue work can accumulate meanwhile.
		 */
		i = 0;
	}

	/*
	 * Check for any Suspend Indication. Test-and-clear and
	 * the resume-event reset run under sch_thread_lock,
	 * serialised against scheduler_resume() (which clears
	 * the bit and sets the event under the same lock), so
	 * a resume racing suspend entry cannot be lost.
	 * Lock order: sch_thread_lock -> post_lock.
	 */
	qdf_spin_lock(&sch_ctx->sch_thread_lock);
	if (qdf_atomic_test_and_clear_bit(MC_SUSPEND_EVENT_MASK,
			&sch_ctx->sch_event_flag)) {
		qdf_event_reset(&sch_ctx->resume_sch_event);
		/* controller thread suspend completion callback */
		qdf_spin_lock_irqsave(&sch_ctx->post_lock);
		hdd_callback = sch_ctx->hdd_callback;
		qdf_spin_unlock_irqrestore(&sch_ctx->post_lock);
		if (hdd_callback)
			hdd_callback();
		qdf_spin_unlock(&sch_ctx->sch_thread_lock);
		/* Wait for resume indication */
		qdf_wait_single_event(&sch_ctx->resume_sch_event, 0);
		/* Re-arm processing for anything left queued. */
		qdf_atomic_set_bit(MC_POST_EVENT_MASK,
				   &sch_ctx->sch_event_flag);
	} else {
		qdf_spin_unlock(&sch_ctx->sch_thread_lock);
	}

	return;  /* Nothing to process wait on wait queue */
}

int scheduler_thread(void *arg)
{
	struct scheduler_ctx *sch_ctx = (struct scheduler_ctx *)arg;
	int retWaitStatus = 0;
	bool shutdown = false;

	if (!arg) {
		QDF_DEBUG_PANIC("arg is null");
		return 0;
	}
	qdf_set_user_nice(current, -2);

	/* Ack back to the context from which the main controller thread
	 * has been created
	 */
	qdf_event_set(&sch_ctx->sch_start_event);
	sched_debug("scheduler thread %d (%s) starting up",
		    current->pid, current->comm);

	while (!shutdown) {
		/* This implements the execution model algorithm */
		retWaitStatus = qdf_wait_queue_interruptible(
					sch_ctx->sch_wait_queue,
					qdf_atomic_test_bit(MC_POST_EVENT_MASK,
						&sch_ctx->sch_event_flag) ||
					qdf_atomic_test_bit(MC_SUSPEND_EVENT_MASK,
						&sch_ctx->sch_event_flag));

		if (retWaitStatus == -ERESTARTSYS)
			QDF_DEBUG_PANIC("Scheduler received -ERESTARTSYS");

		qdf_atomic_clear_bit(MC_POST_EVENT_MASK, &sch_ctx->sch_event_flag);
		scheduler_thread_process_queues(sch_ctx, &shutdown);
	}

	/* If we get here the scheduler thread must exit */
	sched_debug("Scheduler thread exiting");
	qdf_event_set(&sch_ctx->sch_shutdown);
	qdf_exit_thread(QDF_STATUS_SUCCESS);

	return 0;
}

void scheduler_slot_active_dec(struct scheduler_ctx *sched_ctx, int qidx)
{
	if (qdf_atomic_dec_and_test(
		    &sched_ctx->queue_ctx.slot_active[qidx]))
		wake_up_all(&sched_ctx->queue_ctx.slot_drained_wq[qidx]);
}

/*
 * Claim a slot for flushing: count in slot_active and record
 * the caller in the slot's flush-owner set, atomically under
 * post_lock. Every concurrent claimant is recorded (with a
 * per-task depth for nested flushes), so deregistration can
 * reject any of them; recording only the first flusher left
 * a second flusher's callback able to deregister the slot
 * and wait on its own slot_active reference forever. If the
 * owner set is full the claim waits (process context only:
 * deregistration/disable/deinit/cds flush) for a claimant to
 * release instead of flushing unrecorded; release wakes the
 * slot waitqueue. With @check_generation, claim only if the
 * slot generation still matches the snapshot (queues_flush),
 * re-checked after any wait: deregistration waits for
 * slot_active == 0 before the slot can be reused and
 * registration refuses a FREE slot with slot_active != 0, so
 * a claimed slot cannot be re-registered under the flush.
 */
static bool scheduler_flush_claimable(struct scheduler_ctx *sched_ctx,
				      int qidx, bool check_generation,
				      uint32_t generation)
{
	bool claimable;
	int i;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	claimable = check_generation &&
		sched_ctx->queue_ctx.slot_generation[qidx] != generation;
	for (i = 0; !claimable && i < SCHEDULER_FLUSH_OWNERS_MAX; i++) {
		if (!sched_ctx->queue_ctx.flush_owners[qidx][i].owner ||
		    sched_ctx->queue_ctx.flush_owners[qidx][i].owner ==
						(void *)current)
			claimable = true;
	}
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	return claimable;
}

static bool scheduler_flush_claim(struct scheduler_ctx *sched_ctx,
				  int qidx, bool check_generation,
				  uint32_t generation)
{
	for (;;) {
		int empty = -1;
		int i;

		qdf_spin_lock_irqsave(&sched_ctx->post_lock);
		if (check_generation &&
		    sched_ctx->queue_ctx.slot_generation[qidx] !=
						generation) {
			qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
			return false;
		}
		for (i = 0; i < SCHEDULER_FLUSH_OWNERS_MAX; i++) {
			if (sched_ctx->queue_ctx.flush_owners[qidx][i].owner ==
						(void *)current) {
				sched_ctx->queue_ctx
					.flush_owners[qidx][i].depth++;
				qdf_atomic_inc(&sched_ctx->queue_ctx
							.slot_active[qidx]);
				qdf_spin_unlock_irqrestore(&sched_ctx
								->post_lock);
				return true;
			}
			if (empty < 0 &&
			    !sched_ctx->queue_ctx.flush_owners[qidx][i].owner)
				empty = i;
		}
		if (empty >= 0) {
			sched_ctx->queue_ctx.flush_owners[qidx][empty].owner =
							(void *)current;
			sched_ctx->queue_ctx.flush_owners[qidx][empty].depth =
									1;
			qdf_atomic_inc(&sched_ctx->queue_ctx.slot_active[qidx]);
			qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
			return true;
		}
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		/* Owner set full: serialize behind a claimant. */
		wait_event(sched_ctx->queue_ctx.slot_drained_wq[qidx],
			   scheduler_flush_claimable(sched_ctx, qidx,
						     check_generation,
						     generation));
	}
}

static void scheduler_flush_release(struct scheduler_ctx *sched_ctx,
				    int qidx)
{
	int i;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	for (i = 0; i < SCHEDULER_FLUSH_OWNERS_MAX; i++) {
		if (sched_ctx->queue_ctx.flush_owners[qidx][i].owner ==
						(void *)current &&
		    sched_ctx->queue_ctx.flush_owners[qidx][i].depth &&
		    --sched_ctx->queue_ctx.flush_owners[qidx][i].depth == 0)
			sched_ctx->queue_ctx.flush_owners[qidx][i].owner =
								NULL;
	}
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	/* Wake owner-set waiters as well as slot_active waiters. */
	wake_up_all(&sched_ctx->queue_ctx.slot_drained_wq[qidx]);
	scheduler_slot_active_dec(sched_ctx, qidx);
}

/* Flush a claimed slot; callbacks run unlocked. */
static void scheduler_flush_claimed_queue(struct scheduler_ctx *sched_ctx,
					 int qidx)
{
	struct scheduler_mq_type *mq = &sched_ctx->queue_ctx.sch_msg_q[qidx];
	struct scheduler_msg *msg;
	QDF_STATUS (*flush_cb)(struct scheduler_msg *);

	while ((msg = scheduler_mq_get(mq))) {
		if (msg->flush_callback) {
			sched_debug("Calling flush callback; type: %x",
				    msg->type);
			flush_cb = msg->flush_callback;
			flush_cb(msg);
		} else if (msg->bodyptr) {
			sched_debug("Freeing scheduler msg bodyptr; type: %x",
				    msg->type);
			qdf_mem_free(msg->bodyptr);
		}

		scheduler_core_msg_free(msg);
	}
	scheduler_flush_release(sched_ctx, qidx);
}

void scheduler_flush_single_queue(struct scheduler_ctx *sched_ctx, int qidx)
{
	/*
	 * Count the whole flush in slot_active: deregistration
	 * waits for zero before freeing the slot for reuse, so
	 * this flush can never retire a re-registered module's
	 * messages, and concurrent flushes of the same slot
	 * (deregister vs disable/deinit) each retire only the
	 * messages they dequeued. Flush callbacks run unlocked.
	 */
	scheduler_flush_claim(sched_ctx, qidx, false, 0);
	scheduler_flush_claimed_queue(sched_ctx, qidx);
}

void scheduler_queues_flush(struct scheduler_ctx *sched_ctx)
{
	uint32_t generation[SCHEDULER_NUMBER_OF_MSG_QUEUE];
	int i;

	sched_debug("Flushing scheduler message queues");

	/*
	 * Snapshot every slot generation first, then claim each
	 * slot only if its generation is unchanged: a slot that
	 * was deregistered and re-registered (new module) since
	 * the snapshot must not have its messages retired by
	 * this stale flush. The claim's slot_active reference
	 * prevents reuse while the flush runs.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++)
		generation[i] = sched_ctx->queue_ctx.slot_generation[i];
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++) {
		if (scheduler_flush_claim(sched_ctx, i, true,
					  generation[i]))
			scheduler_flush_claimed_queue(sched_ctx, i);
		else
			sched_err("queues_flush slot %d stale, skip", i);
	}
}
