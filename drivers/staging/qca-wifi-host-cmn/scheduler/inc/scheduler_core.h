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

#if !defined(__SCHEDULER_CORE_H)
#define __SCHEDULER_CORE_H

#include <qdf_threads.h>
#include <qdf_timer.h>
#include <scheduler_api.h>
#include <qdf_list.h>

#ifndef SCHEDULER_CORE_MAX_MESSAGES
#define SCHEDULER_CORE_MAX_MESSAGES 4000
#endif
#ifndef WLAN_SCHED_REDUCTION_LIMIT
#define WLAN_SCHED_REDUCTION_LIMIT 32
#endif
#define SCHEDULER_NUMBER_OF_MSG_QUEUE 6
/*
 * Distinct tasks that may flush one slot concurrently and be
 * recorded as flush owners (see struct scheduler_mq_ctx). The
 * known concurrent flushers are deregistration, disable,
 * deinit and cds_post_disable; a further flusher waits for an
 * owner slot instead of flushing unrecorded.
 */
#define SCHEDULER_FLUSH_OWNERS_MAX 8
#define SCHEDULER_WRAPPER_MAX_FAIL_COUNT (SCHEDULER_CORE_MAX_MESSAGES * 3)
#define SCHEDULER_WATCHDOG_TIMEOUT (10 * 1000) /* 10s */

#define sched_fatal(params...) \
	QDF_TRACE_FATAL(QDF_MODULE_ID_SCHEDULER, params)
#define sched_err(params...) \
	QDF_TRACE_ERROR(QDF_MODULE_ID_SCHEDULER, params)
#define sched_warn(params...) \
	QDF_TRACE_WARN(QDF_MODULE_ID_SCHEDULER, params)
#define sched_info(params...) \
	QDF_TRACE_INFO(QDF_MODULE_ID_SCHEDULER, params)
#define sched_debug(params...) \
	QDF_TRACE_DEBUG(QDF_MODULE_ID_SCHEDULER, params)

#define sched_nofl_fatal(params...) \
	QDF_TRACE_FATAL_NO_FL(QDF_MODULE_ID_SCHEDULER, params)
#define sched_nofl_err(params...) \
	QDF_TRACE_ERROR_NO_FL(QDF_MODULE_ID_SCHEDULER, params)
#define sched_nofl_warn(params...) \
	QDF_TRACE_WARN_NO_FL(QDF_MODULE_ID_SCHEDULER, params)
#define sched_nofl_info(params...) \
	QDF_TRACE_INFO_NO_FL(QDF_MODULE_ID_SCHEDULER, params)
#define sched_nofl_debug(params...) \
	QDF_TRACE_DEBUG_NO_FL(QDF_MODULE_ID_SCHEDULER, params)

#define sched_enter() sched_debug("Enter")
#define sched_exit() sched_debug("Exit")

/**
 * struct scheduler_mq_type -  scheduler message queue
 * @mq_lock: message queue lock
 * @mq_list: message queue list
 * @qid: queue id
 */
struct scheduler_mq_type {
	qdf_spinlock_t mq_lock;
	qdf_list_t mq_list;
	QDF_MODULE_ID qid;
};

/**
 * enum scheduler_slot_state - registration state of a queue slot
 * @SCHEDULER_SLOT_FREE: no module registered; slot may be reused
 * @SCHEDULER_SLOT_REGISTERED: worker may dispatch to the handler
 * @SCHEDULER_SLOT_DRAINING: deregistration in progress; worker
 *	skips the queue (messages stay for the deregister flush)
 *	and the slot must not be reused until active reaches zero
 *
 * State, mapping, handler and qid are mutated only under
 * post_lock. slot_active counts worker dispatches and queue
 * flushes in progress for the slot; deregistration clears the
 * mapping/handler, marks DRAINING, flushes the queue, then
 * waits for slot_active == 0 before marking FREE, so a handler
 * (or a flush callback retiring its messages) can never run
 * after deregistration returns, and old messages can never be
 * dispatched to a re-registered module's handler.
 */
enum scheduler_slot_state {
	SCHEDULER_SLOT_FREE = 0,
	SCHEDULER_SLOT_REGISTERED,
	SCHEDULER_SLOT_DRAINING,
};

/**
 * struct scheduler_mq_ctx - scheduler message queue context
 * @sch_msg_q: scheduler message queue
 * @scheduler_msg_qid_to_qidx: message qid to qidx mapping
 * @scheduler_msg_process_fn: array of message queue handler function pointers
 * @slot_state: per-slot registration state (see enum above)
 * @slot_active: per-slot in-progress dispatch/flush count
 * @slot_drained_wq: per-slot waitqueue for slot_active == 0;
 *	initialised once with post_lock, never destroyed
 * @slot_generation: bumped on every register/deregister under
 *	post_lock (monotonic across init cycles); a queues_flush
 *	snapshots it and claims a slot only if it still matches,
 *	so a stale flush can never retire a re-registered
 *	module's messages
 * @flush_owners: set of tasks currently flushing the slot,
 *	each with a depth for nested flushes by the same task;
 *	deregistration by any recorded flush claimant is
 *	rejected instead of deadlocking on its own slot_active
 *	reference. Recording only the first flusher left a
 *	concurrent second flusher's callback free to deregister
 *	(and wait on itself) unrecorded.
 */
struct scheduler_mq_ctx {
	struct scheduler_mq_type sch_msg_q[SCHEDULER_NUMBER_OF_MSG_QUEUE];
	uint8_t scheduler_msg_qid_to_qidx[QDF_MODULE_ID_MAX];
	QDF_STATUS (*scheduler_msg_process_fn[SCHEDULER_NUMBER_OF_MSG_QUEUE])
					(struct scheduler_msg *msg);
	enum scheduler_slot_state slot_state[SCHEDULER_NUMBER_OF_MSG_QUEUE];
	qdf_atomic_t slot_active[SCHEDULER_NUMBER_OF_MSG_QUEUE];
	qdf_wait_queue_head_t slot_drained_wq[SCHEDULER_NUMBER_OF_MSG_QUEUE];
	uint32_t slot_generation[SCHEDULER_NUMBER_OF_MSG_QUEUE];
	struct {
		void *owner;
		uint32_t depth;
	} flush_owners[SCHEDULER_NUMBER_OF_MSG_QUEUE]
			[SCHEDULER_FLUSH_OWNERS_MAX];
};

/**
 * struct scheduler_ctx - scheduler context
 * @queue_ctx: message queue context
 * @sch_start_event: scheduler thread start wait event
 * @sch_thread: scheduler thread
 * @sch_shutdown: scheduler thread shutdown wait event
 * @sch_wait_queue: scheduler wait queue
 * @sch_event_flag: scheduler events flag
 * @resume_sch_event: scheduler resume wait event
 * @sch_thread_lock: scheduler thread lock
 * @sch_last_qidx: scheduler last qidx allocation
 * @watchdog_msg_type: 'type' of the current msg being processed
 * @hdd_callback: os if suspend callback
 * @legacy_wma_handler: legacy wma message handler
 * @legacy_sys_handler: legacy sys message handler
 * @watchdog_timer: timer for triggering a scheduler watchdog bite
 * @watchdog_callback: the callback of the current msg being processed
 */
struct scheduler_ctx {
	struct scheduler_mq_ctx queue_ctx;
	qdf_event_t sch_start_event;
	qdf_thread_t *sch_thread;
	qdf_event_t sch_shutdown;
	qdf_wait_queue_head_t sch_wait_queue;
	unsigned long sch_event_flag;
	qdf_event_t resume_sch_event;
	qdf_spinlock_t sch_thread_lock;
	uint8_t sch_last_qidx;
	uint16_t watchdog_msg_type;
	hdd_suspend_callback hdd_callback;
	scheduler_msg_process_fn_t legacy_wma_handler;
	scheduler_msg_process_fn_t legacy_sys_handler;
	qdf_timer_t watchdog_timer;
	void *watchdog_callback;
	/*
	 * post_lock serializes the accepting/generation gate against
	 * enqueue in scheduler_post_msg_by_priority(). Lock order is
	 * post_lock -> mq_lock; callbacks and queue flush never run
	 * under post_lock.
	 */
	qdf_spinlock_t post_lock;
	/*
	 * True only between final init publication and deinit
	 * gate closure, under post_lock. Public operations that
	 * touch queues/events/callbacks check it so a caller that
	 * captured the static context cannot act on partially
	 * initialised or destroying state.
	 */
	bool initialized;
	bool accepting;
	uint32_t post_generation;
	/*
	 * Producers between gate entry and post return. Deinit
	 * closes the gate then waits for this to reach zero
	 * before destroying queues/pool/waitqueue, so a producer
	 * stalled in validation/dup/enqueue-wake never touches
	 * destroyed state. post_drained_wq is initialised once
	 * with post_lock and never destroyed (static context).
	 */
	qdf_atomic_t post_inflight;
	qdf_wait_queue_head_t post_drained_wq;
};

/**
 * scheduler_core_msg_dup() duplicate the given scheduler message
 * @msg: the message to duplicated
 *
 * Note: Duplicated messages must be freed using scheduler_core_msg_free().
 *
 * Return: pointer to the duplicated message
 */
struct scheduler_msg *scheduler_core_msg_dup(struct scheduler_msg *msg);

/**
 * scheduler_core_pool_occupancy() - dup-pool slots in use
 *
 * Counts every duplicated message not yet freed: queued,
 * being dispatched/flushed, and in-flight dups a producer has
 * allocated but not yet enqueued. This is the exact occupancy
 * the SCHEDULER_CORE_MAX_MESSAGES cap binds, so reserve checks
 * based on it cannot be raced by concurrent producers.
 *
 * Return: current pool occupancy
 */
int scheduler_core_pool_occupancy(void);

/**
 * scheduler_core_msg_free() - free the given scheduler message
 * @msg: the duplicated message to free
 *
 * Return: None
 */
void scheduler_core_msg_free(struct scheduler_msg *msg);

/**
 * scheduler_get_context() - to get scheduler context
 *
 * This routine is used retrieve scheduler context
 *
 * Return: Pointer to scheduler context
 */
struct scheduler_ctx *scheduler_get_context(void);

/**
 * scheduler_thread() - spawned thread will execute this routine
 * @arg: pointer to scheduler context
 *
 * Newly created thread will use this routine to perform its duty
 *
 * Return: none
 */
int scheduler_thread(void *arg);

/**
 * scheduler_create_ctx() - to create scheduler context
 *
 * This routine is used to create scheduler context
 *
 * Return: QDF_STATUS based on success or failure
 */
QDF_STATUS scheduler_create_ctx(struct scheduler_ctx **sched_ctx);

/**
 * scheduler_publish_ctx() - publish fully initialised context
 *
 * Called as the final scheduler_init() step; before this,
 * scheduler_get_context() returns NULL to concurrent callers.
 *
 * Return: none
 */
void scheduler_publish_ctx(void);

/**
 * scheduler_unpublish_ctx() - stop exposing the context
 *
 * Called during deinit before events/queues are destroyed.
 * Callers that already captured the static context are gated
 * by the initialized/accepting flags under post_lock.
 *
 * Return: none
 */
void scheduler_unpublish_ctx(void);
/**
 * scheduler_destroy_ctx() - to destroy scheduler context
 *
 * This routine is used to destroy scheduler context
 *
 * Return: QDF_STATUS based on success or failure
 */
QDF_STATUS scheduler_destroy_ctx(void);

/**
 * scheduler_mq_put() - put message in the back of queue
 * @msg_q: Pointer to the message queue
 * @msg: the message to enqueue
 *
 * This function is used to put message in back of provided message
 * queue
 *
 *  Return: none
 */
void scheduler_mq_put(struct scheduler_mq_type *msg_q,
		      struct scheduler_msg *msg);
/**
 * scheduler_mq_put_front() - put message in the front of queue
 * @msg_q: Pointer to the message queue
 * @msg: the message to enqueue
 *
 * This function is used to put message in front of provided message
 * queue
 *
 *  Return: none
 */
void scheduler_mq_put_front(struct scheduler_mq_type *msg_q,
			    struct scheduler_msg *msg);
/**
 * scheduler_mq_get() - to get message from message queue
 * @msg_q: Pointer to the message queue
 *
 * This function is used to get message from given message queue
 *
 *  Return: none
 */
struct scheduler_msg *scheduler_mq_get(struct scheduler_mq_type *msg_q);

/**
 * scheduler_queues_init() - to initialize all the modules' queues
 * @sched_ctx: pointer to scheduler context
 *
 * This function is used to initialize the queues for all the modules
 *
 * Return: QDF_STATUS based on success of failure
 */
QDF_STATUS scheduler_queues_init(struct scheduler_ctx *sched_ctx);

/**
 * scheduler_queues_deinit() - to de-initialize all the modules' queues
 * @sched_ctx: pointer to scheduler context
 *
 * This function is used to de-initialize the queues for all the modules
 *
 * Return: QDF_STATUS based on success of failure
 */
QDF_STATUS scheduler_queues_deinit(struct scheduler_ctx *gp_sch_ctx);

/**
 * scheduler_queues_flush() - flush all of the scheduler queues
 * @sch_ctx: pointer to scheduler context
 *
 * This routine  is used to clean the module's queues
 *
 * Return: none
 */
void scheduler_queues_flush(struct scheduler_ctx *sched_ctx);

/**
 * scheduler_flush_single_queue() - flush one slot's queue
 * @sched_ctx: scheduler context
 * @qidx: slot index
 *
 * Counts in slot_active for the whole flush so deregistration
 * of the slot cannot complete (and the slot cannot be reused)
 * while flush callbacks are still retiring its messages.
 * Flush callbacks run unlocked; deregistering the slot being
 * flushed from its own flush callback is detected via the
 * per-slot flush-owner set (every concurrent claimant is
 * recorded) and rejected (it would otherwise wait on its own
 * slot_active reference forever).
 *
 * Return: none
 */
void scheduler_flush_single_queue(struct scheduler_ctx *sched_ctx, int qidx);

/**
 * scheduler_slot_active_dec() - drop a slot_active reference
 * @sched_ctx: scheduler context
 * @qidx: slot index
 *
 * Wakes deregistration waiters on the transition to zero.
 *
 * Return: none
 */
void scheduler_slot_active_dec(struct scheduler_ctx *sched_ctx, int qidx);
#endif
