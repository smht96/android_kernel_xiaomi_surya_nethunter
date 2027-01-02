/*
 * Copyright (c) 2014-2020 The Linux Foundation. All rights reserved.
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

#include <scheduler_api.h>
#include <scheduler_core.h>
#include <qdf_atomic.h>
#include <qdf_module.h>
#include <qdf_platform.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/wait.h>

/*
 * Serialises scheduler lifecycle transitions (init, enable,
 * disable, deinit) against each other. Without it, concurrent
 * lifecycle calls can double-create the worker, flush a new
 * epoch's messages, wait twice on the single-consumer shutdown
 * completion, or destroy queues under a starting worker.
 * Producers and callbacks never take this mutex; posting is
 * gated by post_lock/accepting/generation instead. Lifecycle
 * callbacks must not call enable/disable/deinit re-entrantly.
 */
static DEFINE_MUTEX(scheduler_lifecycle_lock);
static bool scheduler_lifecycle_inited;

/*
 * Enter a public operation that touches events/waitqueue/
 * event flag: succeeds only while initialized, and counts
 * in post_inflight so deinit (which clears initialized
 * under post_lock, then drains post_inflight) cannot
 * destroy that state under the operation. Every successful
 * enter must pair with scheduler_ctx_exit().
 */
static bool scheduler_ctx_enter(struct scheduler_ctx *sched_ctx)
{
	bool entered = false;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (sched_ctx->initialized) {
		qdf_atomic_inc(&sched_ctx->post_inflight);
		entered = true;
	}
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	return entered;
}

static void scheduler_ctx_exit(struct scheduler_ctx *sched_ctx)
{
	if (qdf_atomic_dec_and_test(&sched_ctx->post_inflight))
		qdf_wake_up_interruptible(&sched_ctx->post_drained_wq);
}

static QDF_STATUS scheduler_disable_locked(void)
{
	struct scheduler_ctx *sched_ctx;

	sched_debug("Disabling Scheduler");

	sched_ctx = scheduler_get_context();
	if (!sched_ctx)
		return QDF_STATUS_E_INVAL;

	/*
	 * Idempotent: a second disable (or disable before enable)
	 * must not wait forever on a shutdown completion that was
	 * already consumed. Still flush so any residue stranded by
	 * older paths is retired exactly once.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (!sched_ctx->sch_thread && !sched_ctx->accepting) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		scheduler_queues_flush(sched_ctx);
		return QDF_STATUS_SUCCESS;
	}
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	/*
	 * Send shutdown signal to scheduler thread. Shutdown
	 * must be visible before releasing a scheduler-suspended
	 * worker from its resume wait, otherwise disable waits
	 * forever for a shutdown completion the suspended worker
	 * can never produce.
	 */
	qdf_atomic_set_bit(MC_SHUTDOWN_EVENT_MASK, &sched_ctx->sch_event_flag);
	qdf_atomic_set_bit(MC_POST_EVENT_MASK, &sched_ctx->sch_event_flag);
	qdf_atomic_clear_bit(MC_SUSPEND_EVENT_MASK,
			     &sched_ctx->sch_event_flag);
	qdf_event_set(&sched_ctx->resume_sch_event);
	qdf_wake_up_interruptible(&sched_ctx->sch_wait_queue);

	/* wait for scheduler thread to shutdown */
	qdf_wait_single_event(&sched_ctx->sch_shutdown, 0);

	/*
	 * Close the posting gate after the worker has exited and
	 * before flushing. Enqueue and gate-close are mutually
	 * exclusive under post_lock, so every accepted message is
	 * already queued here and the flush below retires it; every
	 * later post is rejected with producer-owned cleanup. The
	 * generation bump also rejects producers that entered in
	 * this epoch but only reach enqueue after a later re-enable.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	sched_ctx->sch_thread = NULL;
	sched_ctx->accepting = false;
	sched_ctx->post_generation++;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	/* flush any unprocessed scheduler messages */
	scheduler_queues_flush(sched_ctx);

	return QDF_STATUS_SUCCESS;
}

static inline void scheduler_watchdog_notify(struct scheduler_ctx *sched)
{
	char symbol[QDF_SYMBOL_LEN];

	if (sched->watchdog_callback)
		qdf_sprint_symbol(symbol, sched->watchdog_callback);

	sched_fatal("Callback %s (type 0x%x) exceeded its allotted time of %ds",
		    sched->watchdog_callback ? symbol : "<null>",
		    sched->watchdog_msg_type,
		    SCHEDULER_WATCHDOG_TIMEOUT / 1000);
}

static void scheduler_watchdog_timeout(void *arg)
{
	struct scheduler_ctx *sched = arg;

	if (qdf_is_recovering()) {
		sched_debug("Recovery is in progress ignore timeout");
		return;
	}

	scheduler_watchdog_notify(sched);
	if (sched->sch_thread)
		qdf_print_thread_trace(sched->sch_thread);

	/* avoid crashing during shutdown */
	if (qdf_atomic_test_bit(MC_SHUTDOWN_EVENT_MASK, &sched->sch_event_flag))
		return;

	QDF_DEBUG_PANIC("Going down for Scheduler Watchdog Bite!");
}

static QDF_STATUS scheduler_enable_locked(void)
{
	struct scheduler_ctx *sched_ctx;

	sched_debug("Enabling Scheduler");

	sched_ctx = scheduler_get_context();
	if (!sched_ctx)
		return QDF_STATUS_E_INVAL;

	/* Double-enable would leak a worker racing the queues. */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (sched_ctx->accepting) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		return QDF_STATUS_E_ALREADY;
	}
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	qdf_atomic_clear_bit(MC_SHUTDOWN_EVENT_MASK,
			     &sched_ctx->sch_event_flag);
	qdf_atomic_clear_bit(MC_POST_EVENT_MASK,
			     &sched_ctx->sch_event_flag);
	/* A stale suspend bit must not suspend the new epoch. */
	qdf_atomic_clear_bit(MC_SUSPEND_EVENT_MASK,
			     &sched_ctx->sch_event_flag);

	/* create the scheduler thread */
	sched_ctx->sch_thread = qdf_create_thread(scheduler_thread, sched_ctx,
						  "scheduler_thread");
	if (!sched_ctx->sch_thread) {
		sched_fatal("Failed to create scheduler thread");
		return QDF_STATUS_E_RESOURCES;
	}

	/*
	 * Open the posting gate only after the thread exists, in
	 * the same acceptance window the old sch_thread check
	 * provided. Generation is unchanged: this is the new epoch
	 * producers entering from now on will capture.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	sched_ctx->accepting = true;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	sched_debug("Scheduler thread created");

	/* wait for the scheduler thread to startup */
	qdf_wake_up_process(sched_ctx->sch_thread);
	qdf_wait_single_event(&sched_ctx->sch_start_event, 0);

	sched_debug("Scheduler thread started");

	return QDF_STATUS_SUCCESS;
}

static QDF_STATUS scheduler_init_locked(void)
{
	QDF_STATUS status;
	struct scheduler_ctx *sched_ctx;

	sched_debug("Initializing Scheduler");

	status = scheduler_create_ctx(&sched_ctx);
	if (QDF_IS_STATUS_ERROR(status)) {
		sched_fatal("Failed to create context; status:%d", status);
		return status;
	}

	status = scheduler_queues_init(sched_ctx);
	if (QDF_IS_STATUS_ERROR(status)) {
		sched_fatal("Failed to init queues; status:%d", status);
		goto ctx_destroy;
	}

	status = qdf_event_create(&sched_ctx->sch_start_event);
	if (QDF_IS_STATUS_ERROR(status)) {
		sched_fatal("Failed to create start event; status:%d", status);
		goto queues_deinit;
	}

	status = qdf_event_create(&sched_ctx->sch_shutdown);
	if (QDF_IS_STATUS_ERROR(status)) {
		sched_fatal("Failed to create shutdown event; status:%d",
			    status);
		goto start_event_destroy;
	}

	status = qdf_event_create(&sched_ctx->resume_sch_event);
	if (QDF_IS_STATUS_ERROR(status)) {
		sched_fatal("Failed to create resume event; status:%d", status);
		goto shutdown_event_destroy;
	}

	qdf_spinlock_create(&sched_ctx->sch_thread_lock);
	qdf_init_waitqueue_head(&sched_ctx->sch_wait_queue);
	sched_ctx->sch_event_flag = 0;
	qdf_timer_init(NULL,
		       &sched_ctx->watchdog_timer,
		       &scheduler_watchdog_timeout,
		       sched_ctx,
		       QDF_TIMER_TYPE_SW);

	/*
	 * Publish only now that queues, mappings, events,
	 * waitqueue and timer are fully initialised.
	 */
	scheduler_publish_ctx();
	qdf_register_mc_timer_callback(scheduler_mc_timer_callback);

	return QDF_STATUS_SUCCESS;

shutdown_event_destroy:
	qdf_event_destroy(&sched_ctx->sch_shutdown);

start_event_destroy:
	qdf_event_destroy(&sched_ctx->sch_start_event);

queues_deinit:
	scheduler_queues_deinit(sched_ctx);

ctx_destroy:
	scheduler_destroy_ctx();

	return status;
}

static QDF_STATUS scheduler_deinit_locked(void)
{
	QDF_STATUS status;
	struct scheduler_ctx *sched_ctx;

	sched_debug("Deinitializing Scheduler");

	sched_ctx = scheduler_get_context();
	if (!sched_ctx)
		return QDF_STATUS_E_INVAL;

	/*
	 * Enforce the documented disable-before-deinit contract:
	 * queues, events and the message pool must not be destroyed
	 * while the worker or a producer can still access them.
	 * scheduler_disable() closes the posting gate, stops the
	 * worker and flushes; the explicit gate close below also
	 * covers deinit without a preceding enable.
	 */
	if (sched_ctx->sch_thread)
		scheduler_disable_locked();

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	sched_ctx->initialized = false;
	sched_ctx->accepting = false;
	sched_ctx->post_generation++;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	scheduler_unpublish_ctx();

	/*
	 * Wait for producers that passed the gate before it
	 * closed: they may still be validating, duplicating
	 * from the message pool, or waking the waitqueue, and
	 * none of that state may be destroyed under them.
	 * They reject at the enqueue recheck (gate closed /
	 * generation bumped) and drop the in-flight count on
	 * every exit path.
	 */
	/*
	 * Uninterruptible wait on the waitqueue head itself:
	 * destroying queues/pool under an entered producer is a
	 * UAF, so the wait must not be abandoned on a signal,
	 * and an interruptible wait retried in a loop would
	 * busy-spin while a signal is pending. Every entered
	 * producer/operation decrements post_inflight on every
	 * exit path and wakes this queue on the transition to
	 * zero, so the wait always terminates once they finish.
	 */
	wait_event(sched_ctx->post_drained_wq,
		   qdf_atomic_read(&sched_ctx->post_inflight) == 0);

	/* Retire any residue before destroying the queues. */
	scheduler_queues_flush(sched_ctx);

	qdf_timer_free(&sched_ctx->watchdog_timer);
	qdf_spinlock_destroy(&sched_ctx->sch_thread_lock);
	qdf_event_destroy(&sched_ctx->resume_sch_event);
	qdf_event_destroy(&sched_ctx->sch_shutdown);
	qdf_event_destroy(&sched_ctx->sch_start_event);

	status = scheduler_queues_deinit(sched_ctx);
	if (QDF_IS_STATUS_ERROR(status))
		sched_err("Failed to deinit queues; status:%d", status);

	status = scheduler_destroy_ctx();
	if (QDF_IS_STATUS_ERROR(status))
		sched_err("Failed to destroy context; status:%d", status);

	return QDF_STATUS_SUCCESS;
}


QDF_STATUS scheduler_init(void)
{
	QDF_STATUS status;

	mutex_lock(&scheduler_lifecycle_lock);
	if (scheduler_lifecycle_inited) {
		mutex_unlock(&scheduler_lifecycle_lock);
		return QDF_STATUS_E_ALREADY;
	}
	status = scheduler_init_locked();
	if (QDF_IS_STATUS_SUCCESS(status))
		scheduler_lifecycle_inited = true;
	mutex_unlock(&scheduler_lifecycle_lock);
	return status;
}

QDF_STATUS scheduler_deinit(void)
{
	QDF_STATUS status;

	mutex_lock(&scheduler_lifecycle_lock);
	if (!scheduler_lifecycle_inited) {
		mutex_unlock(&scheduler_lifecycle_lock);
		return QDF_STATUS_E_INVAL;
	}
	status = scheduler_deinit_locked();
	scheduler_lifecycle_inited = false;
	mutex_unlock(&scheduler_lifecycle_lock);
	return status;
}

QDF_STATUS scheduler_enable(void)
{
	QDF_STATUS status;

	mutex_lock(&scheduler_lifecycle_lock);
	if (!scheduler_lifecycle_inited) {
		mutex_unlock(&scheduler_lifecycle_lock);
		return QDF_STATUS_E_INVAL;
	}
	status = scheduler_enable_locked();
	mutex_unlock(&scheduler_lifecycle_lock);
	return status;
}

QDF_STATUS scheduler_disable(void)
{
	QDF_STATUS status;

	mutex_lock(&scheduler_lifecycle_lock);
	if (!scheduler_lifecycle_inited) {
		mutex_unlock(&scheduler_lifecycle_lock);
		return QDF_STATUS_E_INVAL;
	}
	status = scheduler_disable_locked();
	mutex_unlock(&scheduler_lifecycle_lock);
	return status;
}

/*
 * Per-queue depth caps (SC-D reserve headroom). The global
 * pool is SCHEDULER_CORE_MAX_MESSAGES (4000) shared by all six
 * queues, so one flooding queue could previously consume the
 * whole pool and starve SYS timer expiries (heartbeat probe
 * timer) and PE control messages of even a dup slot. Caps by
 * queue role, sized so the non-critical queues together can
 * never take the reserve:
 *   SYS (timer expiries, highest priority): uncapped -- it is
 *     what the reserve protects; only the global pool binds.
 *   PE (legacy control/HB, third): 3500 -- even a PE flood
 *     leaves 500 pool slots for SYS timers.
 *   TARGET_IF (FW events) and SME (control): 1000 each --
 *     deep enough for event bursts, bounded against flood.
 *   OS_IF and SCAN (lowest, deferrable): 500 each.
 * Non-critical sum (TARGET_IF+SME+OS_IF+SCAN) = 3000, so at
 * least 1000 pool slots always remain for SYS+PE no matter how
 * hard the non-critical queues flood. Per-queue caps alone do
 * not reserve anything for SYS, though: PE (3500) plus any
 * other queue can still fill the whole 4000 pool. The global
 * reserve below closes that: a non-SYS post is rejected once
 * total pool occupancy reaches MAX - RESERVE, so the last
 * RESERVE slots are SYS-only. RESERVE = 256 (6.4% of the
 * pool): the SYS queue carries timer expiries (LIM probe/
 * HB and friends, dozens of distinct timers at most, each
 * re-arming only after dispatch), so 256 concurrent SYS
 * messages is far beyond any legitimate burst, while taking
 * only 256 slots from the non-SYS flood budget. Occupancy is
 * the dup-pool counter, which counts queued messages and
 * in-flight dups alike, so concurrent producers cannot race
 * past the reserve between the check and the dup. Rejection
 * leaves bodyptr ownership with the producer, like every
 * post error.
 */
#define SCHEDULER_SYS_RESERVE_MESSAGES 256
#define SCHEDULER_NON_SYS_OCCUPANCY_MAX \
	(SCHEDULER_CORE_MAX_MESSAGES - SCHEDULER_SYS_RESERVE_MESSAGES)
static uint32_t scheduler_queue_depth_cap(QDF_MODULE_ID qid)
{
	switch (qid) {
	case QDF_MODULE_ID_SYS:
		return SCHEDULER_CORE_MAX_MESSAGES;
	case QDF_MODULE_ID_PE:
		return 3500;
	case QDF_MODULE_ID_TARGET_IF:
	case QDF_MODULE_ID_SME:
		return 1000;
	default: /* OS_IF, SCAN, anything else */
		return 500;
	}
}

/* Depth of @qidx's list; caller holds post_lock. */
static uint32_t scheduler_queue_depth_locked(struct scheduler_ctx *sched_ctx,
					     uint8_t qidx)
{
	struct scheduler_mq_type *mq =
		&sched_ctx->queue_ctx.sch_msg_q[qidx];
	uint32_t depth;

	qdf_spin_lock_irqsave(&mq->mq_lock);
	depth = qdf_list_size(&mq->mq_list);
	qdf_spin_unlock_irqrestore(&mq->mq_lock);
	return depth;
}

/*
 * Global SYS reserve: true if a non-SYS post must be rejected
 * to keep the last SCHEDULER_SYS_RESERVE_MESSAGES pool slots
 * for SYS. @self_counted: the caller's own dup is already in
 * the occupancy (authoritative enqueue recheck), so it may
 * occupy up to the limit inclusive; before the dup, occupancy
 * at the limit already means this post would enter the
 * reserve.
 */
static bool scheduler_sys_reserve_exceeded(QDF_MODULE_ID qid,
					   bool self_counted)
{
	int occupancy;

	if (qid == QDF_MODULE_ID_SYS)
		return false;
	occupancy = scheduler_core_pool_occupancy();
	if (self_counted)
		return occupancy > SCHEDULER_NON_SYS_OCCUPANCY_MAX;
	return occupancy >= SCHEDULER_NON_SYS_OCCUPANCY_MAX;
}

QDF_STATUS scheduler_post_msg_by_priority(uint32_t qid,
					  struct scheduler_msg *msg,
					  bool is_high_priority)
{
	uint8_t qidx;
	struct scheduler_mq_type *target_mq;
	struct scheduler_msg *queue_msg;
	struct scheduler_ctx *sched_ctx;
	uint16_t src_id;
	uint16_t dest_id;
	uint16_t que_id;
	uint32_t generation;
	QDF_STATUS status = QDF_STATUS_E_FAILURE;

	QDF_BUG(msg);
	if (!msg)
		return QDF_STATUS_E_INVAL;

	sched_ctx = scheduler_get_context();
	if (!sched_ctx)
		return QDF_STATUS_E_INVAL;

	if (msg->reserved != 0 && msg->reserved != SYS_MSG_COOKIE) {
		QDF_DEBUG_PANIC("Scheduler messages must be initialized");
		return QDF_STATUS_E_FAILURE;
	}

	dest_id = scheduler_get_dest_id(qid);
	src_id = scheduler_get_src_id(qid);
	que_id = scheduler_get_que_id(qid);

	if (que_id >= QDF_MODULE_ID_MAX || src_id >= QDF_MODULE_ID_MAX ||
	    dest_id >= QDF_MODULE_ID_MAX) {
		sched_err("Src_id/Dest_id invalid, cannot post message");
		return QDF_STATUS_E_FAILURE;
	}
	/* Target_If is a special message queue in phase 3 convergence beacause
	 * its used by both legacy WMA and as well as new UMAC components which
	 * directly populate callback handlers in message body.
	 * 1) WMA legacy messages should not have callback
	 * 2) New target_if message needs to have valid callback
	 * Clear callback handler for legacy WMA messages such that in case
	 * if someone is sending legacy WMA message from stack which has
	 * uninitialized callback then its handled properly. Also change
	 * legacy WMA message queue id to target_if queue such that its  always
	 * handled in right order.
	 */
	if (QDF_MODULE_ID_WMA == que_id) {
		msg->callback = NULL;
		/* change legacy WMA message id to new target_if mq id */
		que_id = QDF_MODULE_ID_TARGET_IF;
	}
	qdf_mtrace(src_id, dest_id, msg->type, 0xFF, 0);

	/*
	 * Posting gate, entry check: reject before allocating or
	 * touching queues when shutdown has begun, and capture the
	 * epoch generation. The queue mapping/handler snapshot is
	 * taken under the same lock register/deregister use, so it
	 * cannot observe a half-registered queue (mapping written,
	 * handler not yet) or a half-deregistered one. A transient
	 * unregistered queue is a plain failure, not a panic:
	 * producers legitimately race CDS module registration.
	 * The authoritative recheck happens under the same lock at
	 * enqueue time below; a message is only accepted if it is
	 * queued while the gate is open in the same generation,
	 * which is what guarantees disable's flush (after gate
	 * close) retires every accepted message. Rejection leaves
	 * bodyptr ownership with the producer, matching every
	 * existing error return in this function.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (!sched_ctx->accepting) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		sched_err("Cannot post message; scheduler thread is stopped");
		return QDF_STATUS_E_FAILURE;
	}
	generation = sched_ctx->post_generation;
	qdf_atomic_inc(&sched_ctx->post_inflight);
	qidx = sched_ctx->queue_ctx.scheduler_msg_qid_to_qidx[que_id];
	if (qidx >= SCHEDULER_NUMBER_OF_MSG_QUEUE ||
	    sched_ctx->queue_ctx.slot_state[qidx] !=
		    SCHEDULER_SLOT_REGISTERED ||
	    sched_ctx->queue_ctx.sch_msg_q[qidx].qid != que_id ||
	    !sched_ctx->queue_ctx.scheduler_msg_process_fn[qidx]) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		sched_err("Scheduler queue not registered for qid[%d]",
			  que_id);
		status = QDF_STATUS_E_FAILURE;
		goto post_done;
	}
	/*
	 * SC-D pre-dup depth check: reject before allocating a
	 * pool slot when this queue is already at its cap. The
	 * authoritative recheck is at enqueue below (producers
	 * race between here and there); this one just avoids
	 * dup/free churn under flood.
	 */
	if (scheduler_queue_depth_locked(sched_ctx, qidx) >=
	    scheduler_queue_depth_cap(que_id) ||
	    scheduler_sys_reserve_exceeded(que_id, false)) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		sched_err("Scheduler queue qid[%d] at depth cap %u",
			  que_id, scheduler_queue_depth_cap(que_id));
		status = QDF_STATUS_E_RESOURCES;
		goto post_done;
	}
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	queue_msg = scheduler_core_msg_dup(msg);
	if (!queue_msg) {
		status = QDF_STATUS_E_NOMEM;
		goto post_done;
	}

	/*
	 * Authoritative gate recheck, atomic with enqueue. Lock
	 * order post_lock -> mq_lock (taken inside mq_put); no
	 * callback, flush or allocation runs under post_lock.
	 * The queue mapping is re-read here so a module
	 * deregistered during validation cannot receive the
	 * message. On rejection the scheduler frees only its own
	 * dup; bodyptr remains producer-owned.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	qidx = sched_ctx->queue_ctx.scheduler_msg_qid_to_qidx[que_id];
	if (!sched_ctx->accepting ||
	    generation != sched_ctx->post_generation ||
	    qidx >= SCHEDULER_NUMBER_OF_MSG_QUEUE ||
	    sched_ctx->queue_ctx.slot_state[qidx] !=
		    SCHEDULER_SLOT_REGISTERED ||
	    sched_ctx->queue_ctx.sch_msg_q[qidx].qid != que_id ||
	    !sched_ctx->queue_ctx.scheduler_msg_process_fn[qidx]) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		scheduler_core_msg_free(queue_msg);
		sched_err("Cannot post message; scheduler is stopping");
		status = QDF_STATUS_E_FAILURE;
		goto post_done;
	}
	/*
	 * SC-D authoritative depth recheck, atomic with enqueue
	 * under post_lock (which serialises inserts): the cap is
	 * exact, not racy, here.
	 */
	if (scheduler_queue_depth_locked(sched_ctx, qidx) >=
	    scheduler_queue_depth_cap(que_id) ||
	    scheduler_sys_reserve_exceeded(que_id, true)) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		scheduler_core_msg_free(queue_msg);
		sched_err("Scheduler queue qid[%d] at depth cap %u",
			  que_id, scheduler_queue_depth_cap(que_id));
		status = QDF_STATUS_E_RESOURCES;
		goto post_done;
	}
	target_mq = &(sched_ctx->queue_ctx.sch_msg_q[qidx]);
	if (is_high_priority)
		scheduler_mq_put_front(target_mq, queue_msg);
	else
		scheduler_mq_put(target_mq, queue_msg);
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	qdf_atomic_set_bit(MC_POST_EVENT_MASK, &sched_ctx->sch_event_flag);
	qdf_wake_up_interruptible(&sched_ctx->sch_wait_queue);

	status = QDF_STATUS_SUCCESS;
post_done:
	scheduler_ctx_exit(sched_ctx);
	return status;
}

QDF_STATUS scheduler_register_module(QDF_MODULE_ID qid,
				     scheduler_msg_process_fn_t callback)
{
	struct scheduler_mq_ctx *ctx;
	struct scheduler_ctx *sched_ctx = scheduler_get_context();
	int i;

	sched_enter();

	if (!sched_ctx || !callback || (int)qid < 0 ||
	    qid >= QDF_MODULE_ID_MAX)
		return QDF_STATUS_E_FAILURE;

	/*
	 * Count in post_inflight (not the lifecycle mutex, which
	 * callbacks/producers must never need) so deinit cannot
	 * destroy queues while registration is in progress.
	 * scheduler_ctx_enter() succeeds only while initialized.
	 */
	if (!scheduler_ctx_enter(sched_ctx))
		return QDF_STATUS_E_FAILURE;

	ctx = &sched_ctx->queue_ctx;
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (ctx->scheduler_msg_qid_to_qidx[qid] <
		    SCHEDULER_NUMBER_OF_MSG_QUEUE) {
		/* Duplicate registration. */
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		sched_err("qid[%d] already registered", qid);
		scheduler_ctx_exit(sched_ctx);
		return QDF_STATUS_E_FAILURE;
	}
	/*
	 * Allocate the first FREE slot with no dispatch/flush
	 * still active, not sch_last_qidx: deregistration can
	 * free any slot, and appending would overwrite a
	 * still-registered module's queue/handler. A DRAINING
	 * slot (or a FREE slot a teardown flush still holds)
	 * must not be reused: its old messages/flush callbacks
	 * are still being retired. sch_last_qidx is only the
	 * registered-module count. State is published last,
	 * all under post_lock, so a snapshot never sees a
	 * REGISTERED slot without mapping/handler/qid.
	 */
	for (i = 0; i < SCHEDULER_NUMBER_OF_MSG_QUEUE; i++) {
		if (ctx->slot_state[i] == SCHEDULER_SLOT_FREE &&
		    !qdf_atomic_read(&ctx->slot_active[i]))
			break;
	}
	if (i >= SCHEDULER_NUMBER_OF_MSG_QUEUE) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		sched_err("Already registered max %d no of message queues",
			  SCHEDULER_NUMBER_OF_MSG_QUEUE);
		scheduler_ctx_exit(sched_ctx);
		return QDF_STATUS_E_FAILURE;
	}
	ctx->sch_msg_q[i].qid = qid;
	ctx->scheduler_msg_process_fn[i] = callback;
	ctx->scheduler_msg_qid_to_qidx[qid] = i;
	ctx->slot_generation[i]++;
	ctx->slot_state[i] = SCHEDULER_SLOT_REGISTERED;
	sched_ctx->sch_last_qidx++;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	scheduler_ctx_exit(sched_ctx);

	sched_exit();

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_deregister_module(QDF_MODULE_ID qid)
{
	struct scheduler_mq_ctx *ctx;
	struct scheduler_ctx *sched_ctx = scheduler_get_context();
	uint8_t qidx;

	sched_enter();

	if (!sched_ctx || (int)qid < 0 || qid >= QDF_MODULE_ID_MAX)
		return QDF_STATUS_E_FAILURE;

	/*
	 * A handler deregistering its own queue from the worker
	 * thread would wait for its own slot_active reference:
	 * detectable (current == sch_thread) and rejected.
	 * Flush callbacks deregistering the slot being flushed
	 * are detected via the per-slot flush owner and rejected
	 * below; a re-entrant deregister of a DRAINING slot is
	 * rejected because its mapping is already cleared.
	 */
	if (sched_ctx->sch_thread == current) {
		sched_err("qid[%d] self-deregistration from callback", qid);
		return QDF_STATUS_E_FAILURE;
	}

	/*
	 * post_inflight accounting, not the lifecycle mutex:
	 * deinit (which clears initialized, then drains
	 * post_inflight) cannot destroy queues/pool/waitqueues
	 * while deregistration flushes and waits below.
	 */
	if (!scheduler_ctx_enter(sched_ctx))
		return QDF_STATUS_E_FAILURE;

	ctx = &sched_ctx->queue_ctx;
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	qidx = ctx->scheduler_msg_qid_to_qidx[qid];
	if (qidx >= SCHEDULER_NUMBER_OF_MSG_QUEUE ||
	    ctx->slot_state[qidx] != SCHEDULER_SLOT_REGISTERED ||
	    ctx->sch_msg_q[qidx].qid != qid) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		scheduler_ctx_exit(sched_ctx);
		sched_exit();
		return QDF_STATUS_E_FAILURE;
	}
	/*
	 * A flush callback deregistering the slot being flushed
	 * would mark it DRAINING, flush nested, then wait for
	 * slot_active == 0 -- which includes its own outer flush
	 * reference: self-deadlock. Reject it for every recorded
	 * flush claimant, not just the first flusher; the module
	 * must deregister from a non-flush context.
	 * (Deregistering a different slot from a flush callback
	 * remains allowed.)
	 */
	{
		int i;
		bool flush_claimant = false;

		for (i = 0; i < SCHEDULER_FLUSH_OWNERS_MAX; i++) {
			if (ctx->flush_owners[qidx][i].owner ==
						(void *)current)
				flush_claimant = true;
		}
		if (flush_claimant) {
			qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
			sched_err("qid[%d] self-deregistration from flush cb",
				  qid);
			scheduler_ctx_exit(sched_ctx);
			sched_exit();
			return QDF_STATUS_E_FAILURE;
		}
	}
	/*
	 * Clear mapping/handler/qid and mark DRAINING atomically
	 * under post_lock: producers reject from here on, and
	 * the worker skips the queue leaving queued messages
	 * for the flush below instead of dispatching them to
	 * the departing (or a future re-registered) handler.
	 */
	ctx->scheduler_msg_qid_to_qidx[qid] =
		SCHEDULER_NUMBER_OF_MSG_QUEUE;
	ctx->scheduler_msg_process_fn[qidx] = NULL;
	ctx->sch_msg_q[qidx].qid = QDF_MODULE_ID_MAX;
	ctx->slot_generation[qidx]++;
	ctx->slot_state[qidx] = SCHEDULER_SLOT_DRAINING;
	if (sched_ctx->sch_last_qidx)
		sched_ctx->sch_last_qidx--;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	/*
	 * Flush queued messages (flush callbacks unlocked, the
	 * flush itself counted in slot_active), then wait for
	 * any worker dispatch / concurrent teardown flush of
	 * this slot to finish. Only then may the slot be
	 * reused, so no old message or handler invocation can
	 * outlive deregistration. Uninterruptible: abandoning
	 * the wait would let the caller tear down handler
	 * context under a running dispatch; every active
	 * reference is dropped on all paths and wakes this
	 * queue on the transition to zero.
	 */
	scheduler_flush_single_queue(sched_ctx, qidx);
	wait_event(ctx->slot_drained_wq[qidx],
		   qdf_atomic_read(&ctx->slot_active[qidx]) == 0);

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	ctx->slot_state[qidx] = SCHEDULER_SLOT_FREE;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	scheduler_ctx_exit(sched_ctx);

	sched_exit();

	return QDF_STATUS_SUCCESS;
}

void scheduler_resume(void)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (!sched_ctx || !scheduler_ctx_enter(sched_ctx))
		return;
	/*
	 * Clear the suspend request and set the resume event
	 * under sch_thread_lock, the same lock the worker holds
	 * while test-and-clearing the suspend bit and resetting
	 * the resume event. That closes the lost-wakeup race:
	 * either resume runs first (bit cleared, worker never
	 * suspends) or the worker runs first (event already
	 * reset, this set is latched for its wait). Setting the
	 * event without the lock could be erased by the
	 * worker's reset, parking it in the resume wait with
	 * nobody left to wake it (suspend-timeout path).
	 */
	qdf_spin_lock(&sched_ctx->sch_thread_lock);
	qdf_atomic_clear_bit(MC_SUSPEND_EVENT_MASK,
			     &sched_ctx->sch_event_flag);
	qdf_event_set(&sched_ctx->resume_sch_event);
	qdf_spin_unlock(&sched_ctx->sch_thread_lock);
	scheduler_ctx_exit(sched_ctx);
}

void scheduler_register_hdd_suspend_callback(hdd_suspend_callback callback)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (!sched_ctx)
		return;
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (sched_ctx->initialized)
		sched_ctx->hdd_callback = callback;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
}
void scheduler_wake_up_controller_thread(void)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (sched_ctx && scheduler_ctx_enter(sched_ctx)) {
		qdf_wake_up_interruptible(&sched_ctx->sch_wait_queue);
		scheduler_ctx_exit(sched_ctx);
	}
}
void scheduler_set_event_mask(uint32_t event_mask)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (sched_ctx && scheduler_ctx_enter(sched_ctx)) {
		qdf_atomic_set_bit(event_mask, &sched_ctx->sch_event_flag);
		scheduler_ctx_exit(sched_ctx);
	}
}

void scheduler_clear_event_mask(uint32_t event_mask)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (sched_ctx && scheduler_ctx_enter(sched_ctx)) {
		qdf_atomic_clear_bit(event_mask,
				     &sched_ctx->sch_event_flag);
		scheduler_ctx_exit(sched_ctx);
	}
}

/*
 * Retire a message body that provably was not consumed (no
 * sub-handler exists to run). Mirrors the queue-flush path:
 * flush_callback if set, else free bodyptr. Both fields are
 * cleared so no later path can retire the body twice. See
 * the ownership contract at scheduler_msg_process_fn_t: a
 * handler that did run owns the body even on error, so this
 * is only for NULL-handler exits. Callers must not QDF_BUG
 * on the NULL handler first: in PANIC_ON_BUG builds that
 * panics before this clean retire can run.
 */
static void scheduler_msg_flush_body(struct scheduler_msg *msg)
{
	if (msg->flush_callback)
		((QDF_STATUS (*)(struct scheduler_msg *))
		 msg->flush_callback)(msg);
	else if (msg->bodyptr)
		qdf_mem_free(msg->bodyptr);
	msg->flush_callback = NULL;
	msg->bodyptr = NULL;
}

QDF_STATUS scheduler_target_if_mq_handler(struct scheduler_msg *msg)
{
	QDF_STATUS status;
	struct scheduler_ctx *sched_ctx = scheduler_get_context();
	QDF_STATUS (*target_if_msg_handler)(struct scheduler_msg *);
	scheduler_msg_process_fn_t legacy_handler;

	QDF_BUG(msg);
	if (!msg)
		return QDF_STATUS_E_FAILURE;

	if (!sched_ctx) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	target_if_msg_handler = msg->callback;
	/* Snapshot once under post_lock; never re-read. */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	legacy_handler = sched_ctx->legacy_wma_handler;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
	if (!target_if_msg_handler && !legacy_handler) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	/* Target_If is a special message queue in phase 3 convergence beacause
	 * its used by both legacy WMA and as well as new UMAC components. New
	 * UMAC components directly pass their message handlers as callback in
	 * message body.
	 * 1) All Legacy WMA messages do not contain message callback so invoke
	 *    registered legacy WMA handler. Scheduler message posting APIs
	 *    makes sure legacy WMA messages do not have callbacks.
	 * 2) For new messages which have valid callbacks invoke their callbacks
	 *    directly.
	 */
	if (!target_if_msg_handler)
		status = legacy_handler(msg);
	else
		status = target_if_msg_handler(msg);

	return status;
}

QDF_STATUS scheduler_os_if_mq_handler(struct scheduler_msg *msg)
{
	QDF_STATUS (*os_if_msg_handler)(struct scheduler_msg *);

	QDF_BUG(msg);
	if (!msg)
		return QDF_STATUS_E_FAILURE;

	os_if_msg_handler = msg->callback;

	if (!os_if_msg_handler) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	os_if_msg_handler(msg);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_timer_q_mq_handler(struct scheduler_msg *msg)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();
	qdf_mc_timer_callback_t timer_callback;
	scheduler_msg_process_fn_t legacy_handler;

	QDF_BUG(msg);
	if (!msg)
		return QDF_STATUS_E_FAILURE;

	if (!sched_ctx) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	/* legacy sys message handler? */
	if (msg->reserved != SYS_MSG_COOKIE || msg->type != SYS_MSG_ID_MC_TIMER) {
		qdf_spin_lock_irqsave(&sched_ctx->post_lock);
		legacy_handler = sched_ctx->legacy_sys_handler;
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		if (!legacy_handler) {
			scheduler_msg_flush_body(msg);
			return QDF_STATUS_E_FAILURE;
		}
		return legacy_handler(msg);
	}

	timer_callback = msg->callback;
	if (!timer_callback) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	timer_callback(msg->bodyptr);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_mlme_mq_handler(struct scheduler_msg *msg)
{
	scheduler_msg_process_fn_t mlme_msg_handler;

	QDF_BUG(msg);
	if (!msg)
		return QDF_STATUS_E_FAILURE;

	mlme_msg_handler = msg->callback;

	if (!mlme_msg_handler) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	mlme_msg_handler(msg);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_scan_mq_handler(struct scheduler_msg *msg)
{
	QDF_STATUS (*scan_q_msg_handler)(struct scheduler_msg *);

	QDF_BUG(msg);
	if (!msg)
		return QDF_STATUS_E_FAILURE;

	scan_q_msg_handler = msg->callback;

	if (!scan_q_msg_handler) {
		scheduler_msg_flush_body(msg);
		return QDF_STATUS_E_FAILURE;
	}

	scan_q_msg_handler(msg);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_register_wma_legacy_handler(scheduler_msg_process_fn_t
						wma_callback)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (!sched_ctx->initialized) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		return QDF_STATUS_E_FAILURE;
	}
	sched_ctx->legacy_wma_handler = wma_callback;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_register_sys_legacy_handler(scheduler_msg_process_fn_t
						sys_callback)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	if (!sched_ctx->initialized) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		return QDF_STATUS_E_FAILURE;
	}
	sched_ctx->legacy_sys_handler = sys_callback;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_deregister_wma_legacy_handler(void)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	sched_ctx->legacy_wma_handler = NULL;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_deregister_sys_legacy_handler(void)
{
	struct scheduler_ctx *sched_ctx = scheduler_get_context();

	if (!sched_ctx)
		return QDF_STATUS_E_FAILURE;

	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	sched_ctx->legacy_sys_handler = NULL;
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	return QDF_STATUS_SUCCESS;
}

static QDF_STATUS scheduler_msg_flush_noop(struct scheduler_msg *msg)
{
	return QDF_STATUS_SUCCESS;
}

void scheduler_mc_timer_callback(qdf_mc_timer_t *timer)
{
	struct scheduler_msg msg = {0};
	QDF_STATUS status;

	qdf_mc_timer_callback_t callback = NULL;
	void *user_data = NULL;
	QDF_TIMER_TYPE type = QDF_TIMER_TYPE_SW;

	QDF_BUG(timer);
	if (!timer)
		return;

	qdf_spin_lock_irqsave(&timer->platform_info.spinlock);

	switch (timer->state) {
	case QDF_TIMER_STATE_STARTING:
		/* we are in this state because someone just started the timer,
		 * MC timer got started and expired, but the time content have
		 * not been updated this is a rare race condition!
		 */
		timer->state = QDF_TIMER_STATE_STOPPED;
		status = QDF_STATUS_E_ALREADY;
		break;

	case QDF_TIMER_STATE_STOPPED:
		status = QDF_STATUS_E_ALREADY;
		break;

	case QDF_TIMER_STATE_UNUSED:
		status = QDF_STATUS_E_EXISTS;
		break;

	case QDF_TIMER_STATE_RUNNING:
		/* need to go to stop state here because the call-back function
		 * may restart timer (to emulate periodic timer)
		 */
		timer->state = QDF_TIMER_STATE_STOPPED;
		/* copy the relevant timer information to local variables;
		 * once we exits from this critical section, the timer content
		 * may be modified by other tasks
		 */
		callback = timer->callback;
		user_data = timer->user_data;
		type = timer->type;
		status = QDF_STATUS_SUCCESS;
		break;

	default:
		QDF_ASSERT(0);
		status = QDF_STATUS_E_FAULT;
		break;
	}

	qdf_spin_unlock_irqrestore(&timer->platform_info.spinlock);

	if (QDF_IS_STATUS_ERROR(status)) {
		sched_debug("MC timer fired but is not running; skip callback");
		return;
	}

	qdf_try_allowing_sleep(type);

	QDF_BUG(callback);
	if (!callback)
		return;

	/* serialize to scheduler controller thread */
	msg.type = SYS_MSG_ID_MC_TIMER;
	msg.reserved = SYS_MSG_COOKIE;
	msg.callback = callback;
	msg.bodyptr = user_data;
	msg.bodyval = 0;

	/* bodyptr points to user data, do not free it during msg flush */
	msg.flush_callback = scheduler_msg_flush_noop;

	status = scheduler_post_message(QDF_MODULE_ID_SCHEDULER,
					QDF_MODULE_ID_SCHEDULER,
					QDF_MODULE_ID_SYS, &msg);
	if (QDF_IS_STATUS_ERROR(status))
		sched_err("Could not enqueue timer to timer queue");
}

QDF_STATUS scheduler_get_queue_size(QDF_MODULE_ID qid, uint32_t *size)
{
	uint8_t qidx;
	struct scheduler_mq_type *target_mq;
	struct scheduler_ctx *sched_ctx;

	if (!size || (int)qid < 0 || qid >= QDF_MODULE_ID_MAX)
		return QDF_STATUS_E_INVAL;

	sched_ctx = scheduler_get_context();
	if (!sched_ctx)
		return QDF_STATUS_E_INVAL;

	/* WMA also uses the target_if queue, so replace the QID */
	if (QDF_MODULE_ID_WMA == qid)
		qid = QDF_MODULE_ID_TARGET_IF;

	/*
	 * Mapping under post_lock (register/deregister/deinit
	 * serialisation), list count under mq_lock (insert/
	 * remove serialisation); lock order post_lock -> mq_lock
	 * matches enqueue.
	 */
	qdf_spin_lock_irqsave(&sched_ctx->post_lock);
	qidx = sched_ctx->queue_ctx.scheduler_msg_qid_to_qidx[qid];
	if (!sched_ctx->initialized ||
	    qidx >= SCHEDULER_NUMBER_OF_MSG_QUEUE ||
	    sched_ctx->queue_ctx.sch_msg_q[qidx].qid != qid) {
		qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);
		sched_err("Scheduler is deinitialized");
		return QDF_STATUS_E_FAILURE;
	}
	target_mq = &(sched_ctx->queue_ctx.sch_msg_q[qidx]);
	qdf_spin_lock_irqsave(&target_mq->mq_lock);
	*size = qdf_list_size(&target_mq->mq_list);
	qdf_spin_unlock_irqrestore(&target_mq->mq_lock);
	qdf_spin_unlock_irqrestore(&sched_ctx->post_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS scheduler_post_message_debug(QDF_MODULE_ID src_id,
					QDF_MODULE_ID dest_id,
					QDF_MODULE_ID que_id,
					struct scheduler_msg *msg,
					int line,
					const char *func)
{
	QDF_STATUS status;

	status = scheduler_post_msg(scheduler_get_qid(src_id, dest_id, que_id),
				    msg);

	if (QDF_IS_STATUS_ERROR(status))
		sched_err("couldn't post from %d to %d - called from %d, %s",
			  src_id, dest_id, line, func);

	return status;
}

qdf_export_symbol(scheduler_post_message_debug);
