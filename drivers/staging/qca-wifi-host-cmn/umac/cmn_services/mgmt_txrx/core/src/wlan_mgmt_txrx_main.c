/*
 * Copyright (c) 2016-2020 The Linux Foundation. All rights reserved.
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

/**
 *  DOC:    wlan_mgmt_txrx_main.c
 *  This file contains mgmt txrx private API definitions for
 *  mgmt txrx component.
 */

#include "wlan_mgmt_txrx_main_i.h"
#include "qdf_nbuf.h"

/*
 * Descriptor IDs retired synthetically (pdev close / vdev drain)
 * are never reused, including after pool recreation: a stale
 * firmware completion carries only the numeric ID, so reuse
 * could retire an unrelated frame. The set persists for the
 * life of the module and is bounded by the pool size per pdev;
 * only wedged teardown cycles consume IDs.
 *
 * Scope is per pdev ID, not module-global: objmgr supports up
 * to WLAN_UMAC_MAX_PDEVS pdevs per psoc (surya builds with
 * WLAN_MAX_PDEVS=1, but nothing here may rely on that), and an
 * ID quarantined on one pdev must not consume the same ID on an
 * unrelated concurrent pdev. Sequential pools reusing the same
 * pdev ID intentionally inherit the quarantine: that is exactly
 * the stale-completion case being defended against.
 *
 * Locking: mgmt_txrx_quarantine_lock protects the bitmaps only.
 * It is taken standalone (pool init, desc_quarantine after the
 * pool lock is dropped) and never nested inside the pool lock,
 * so no lock ordering with desc_pool_lock exists.
 */
static uint64_t
mgmt_txrx_desc_quarantine_bitmap[WLAN_UMAC_MAX_PDEVS];
static qdf_spinlock_t mgmt_txrx_quarantine_lock;
static bool mgmt_txrx_quarantine_lock_ready;

static bool mgmt_txrx_desc_id_quarantined(uint8_t pdev_id, uint32_t desc_id)
{
	bool quarantined;

	if (pdev_id >= WLAN_UMAC_MAX_PDEVS) {
		/*
		 * Fail safe: an out-of-range pdev ID means the
		 * invariant above is broken; treat every ID as
		 * quarantined rather than risk reuse.
		 */
		mgmt_txrx_err("pdev_id %u out of range, quarantining all",
			      pdev_id);
		qdf_assert_always(0);
		return true;
	}
	if (desc_id >= 64)
		return false;
	qdf_spin_lock_bh(&mgmt_txrx_quarantine_lock);
	quarantined = !!(mgmt_txrx_desc_quarantine_bitmap[pdev_id] &
			 (1ULL << desc_id));
	qdf_spin_unlock_bh(&mgmt_txrx_quarantine_lock);
	return quarantined;
}

/*
 * Serializes context fetch + lifetime-ref acquisition against
 * context detach + admission close, so an entrant either holds
 * a reference teardown must wait for, or observes the detached
 * context / closing pool and is rejected. Lock order:
 * mgmt_txrx_ctx_lock -> desc_pool_lock; never the reverse.
 */
static qdf_spinlock_t mgmt_txrx_ctx_lock;
static bool mgmt_txrx_ctx_lock_ready;

/*
 * One-time initialization of the module-static locks, called
 * from wlan_mgmt_txrx_init() before any objmgr create/destroy
 * handler is registered. That call runs once from dispatcher
 * init, serialized, before any pdev, pool, completion or
 * synthetic retirement can exist, so no concurrent first-use
 * race is possible and the *_ready flags are plain assertions
 * of that ordering, not synchronization. Lazy first-use init
 * from pool creation was removed: a boolean flag checked
 * without a lock does not make qdf_spinlock_create() race-free
 * (two creators, or a reader observing ready=true before the
 * lock initialization is visible on weakly ordered CPUs).
 * Re-entry (module re-init after deinit) is a no-op: the locks
 * and quarantine bitmaps intentionally persist.
 */
void wlan_mgmt_txrx_static_locks_init(void)
{
	if (!mgmt_txrx_quarantine_lock_ready) {
		qdf_spinlock_create(&mgmt_txrx_quarantine_lock);
		mgmt_txrx_quarantine_lock_ready = true;
	}
	if (!mgmt_txrx_ctx_lock_ready) {
		qdf_spinlock_create(&mgmt_txrx_ctx_lock);
		mgmt_txrx_ctx_lock_ready = true;
	}
}

/* Caller holds desc_pool_lock. */
static bool mgmt_txrx_pool_try_get_locked(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing ||
	    !mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool)
		return false;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users++;
	return true;
}

struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_ctx_get(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;
	bool admitted = false;

	if (!pdev || !mgmt_txrx_ctx_lock_ready)
		return NULL;

	qdf_spin_lock_bh(&mgmt_txrx_ctx_lock);
	mgmt_txrx_pdev_ctx = (struct mgmt_txrx_priv_pdev_context *)
		wlan_objmgr_pdev_get_comp_private_obj(pdev,
				WLAN_UMAC_COMP_MGMT_TXRX);
	if (mgmt_txrx_pdev_ctx) {
		qdf_spin_lock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		admitted = mgmt_txrx_pool_try_get_locked(mgmt_txrx_pdev_ctx);
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	}
	qdf_spin_unlock_bh(&mgmt_txrx_ctx_lock);

	return admitted ? mgmt_txrx_pdev_ctx : NULL;
}

void wlan_mgmt_txrx_ctx_put(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	if (!mgmt_txrx_pdev_ctx)
		return;

	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users == 0) {
		mgmt_txrx_err("pool user count underflow ctx %pK",
			      mgmt_txrx_pdev_ctx);
	} else if (--mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users == 0 &&
		   mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing) {
		/*
		 * Signal inside the pool lock, atomically with the
		 * 1->0 transition. Signalling after unlocking was a
		 * lifetime race: teardown could observe zero users
		 * (or a whole close/reopen/close cycle could run)
		 * before this delayed signal executed, so the signal
		 * could touch a destroyed event or wake a later
		 * teardown while a new user was still active.
		 * qdf_event_set() is safe here: it stores done=true
		 * and calls complete(), which is an irqsave spinlock
		 * plus __wake_up_locked() -- non-sleeping, no
		 * allocation, IRQ-safe (qdf_complete_wait_events()
		 * already calls it under a spinlock). Lock order is
		 * pool -> completion wait lock; waiters never hold
		 * the pool lock, so no reverse ordering exists. The
		 * woken teardown still has to take the pool lock
		 * (close_complete/reopen/deinit) before touching
		 * pool state, so it cannot pass this critical
		 * section either.
		 */
		qdf_event_set(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	}
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_ctx_detach(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;

	if (!pdev || !mgmt_txrx_ctx_lock_ready)
		return NULL;

	qdf_spin_lock_bh(&mgmt_txrx_ctx_lock);
	mgmt_txrx_pdev_ctx = (struct mgmt_txrx_priv_pdev_context *)
		wlan_objmgr_pdev_get_comp_private_obj(pdev,
				WLAN_UMAC_COMP_MGMT_TXRX);
	if (mgmt_txrx_pdev_ctx) {
		if (wlan_objmgr_pdev_component_obj_detach(pdev,
				WLAN_UMAC_COMP_MGMT_TXRX,
				mgmt_txrx_pdev_ctx) != QDF_STATUS_SUCCESS) {
			mgmt_txrx_err("Failed to detach mgmt txrx ctx");
			mgmt_txrx_pdev_ctx = NULL;
		} else {
			/*
			 * Close admission under the same lock that
			 * admits new users: after this point every
			 * entrant is rejected and only already
			 * admitted users remain, whom deinit waits
			 * for before freeing anything.
			 */
			qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.
					 desc_pool_lock);
			/*
			 * Same reset discipline as close_and_drain:
			 * the open->closing transition resets the
			 * drained event under the pool lock, so deinit
			 * cannot wait on a stale signal from an
			 * earlier close cycle while users admitted
			 * after reopen are still active.
			 */
			if (!mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing) {
				mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing =
					true;
				qdf_event_reset(&mgmt_txrx_pdev_ctx->
						mgmt_desc_pool.users_drained);
			}
			/* Detached pools never reopen; deinit frees. */
			mgmt_txrx_pdev_ctx->mgmt_desc_pool.
				teardown_in_progress = true;
			qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.
					   desc_pool_lock);
		}
	}
	qdf_spin_unlock_bh(&mgmt_txrx_ctx_lock);

	return mgmt_txrx_pdev_ctx;
}

void wlan_mgmt_txrx_pool_close_and_drain(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	bool wait_needed;

	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	/*
	 * Only the closer that transitions admission open->closing
	 * resets users_drained, and it does so under the pool lock
	 * atomically with setting closing. ctx_put() decrements
	 * active_users under the same lock and signals inside that
	 * same critical section on a 1->0 transition observed while
	 * closing, so for this close cycle the reset strictly
	 * happens-before any signal that belongs to it, and the
	 * signal itself is totally ordered against close, reopen,
	 * reset and detach (all pool-lock operations): no delayed
	 * signal can survive into a later cycle. The lost-wakeup
	 * interleaving (last user signals, a later reset clears it,
	 * closer waits forever) cannot occur. A second concurrent
	 * closer sees closing already set, does not reset, and
	 * waits on the same signal. qdf_event_reset() is
	 * INIT_COMPLETION plus flag stores: non-sleeping, safe
	 * under the spinlock.
	 */
	if (!mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing) {
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing = true;
		qdf_event_reset(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	}
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_in_progress = true;
	wait_needed = mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users != 0;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	/*
	 * Sleep with no locks held until the last admitted user
	 * (firmware completion, submission, accessor) finishes.
	 * This is an event wait on actual user exit, not a delay:
	 * correctness does not depend on any timeout. A user that
	 * never exits blocks teardown rather than racing it.
	 */
	if (wait_needed)
		qdf_wait_single_event(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained, 0);
}

/*
 * Mark teardown (drain + synthetic retirement) finished. Until
 * this is called, wlan_mgmt_txrx_pool_reopen() refuses to
 * re-admit users, so a reopen racing pdev close can never admit
 * a submission/completion against a pool whose descriptors are
 * still being synthetically retired. Pool deinit does not call
 * this: the context is freed and must never reopen.
 */
void wlan_mgmt_txrx_pool_close_complete(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_in_progress = false;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

void wlan_mgmt_txrx_pool_reopen(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_in_progress) {
		/*
		 * Reopen racing teardown: leave admission closed.
		 * The lifecycle caller must reopen again after
		 * close completes; admitting users now could race
		 * synthetic retirement. The drained event is not
		 * touched here at all (see close_and_drain), so
		 * reopen can never clear a pending signal.
		 */
		mgmt_txrx_err("pool reopen during teardown, staying closed");
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		return;
	}
	/*
	 * If admission was closed and teardown completed, every
	 * admitted user has drained; a nonzero count then means
	 * the protocol was violated. (A freshly created pool
	 * starts open and may legitimately have users at its
	 * first pdev open.)
	 */
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing)
		qdf_assert_always(
			mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users == 0);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing = false;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

static struct mgmt_txrx_priv_pdev_context *
mgmt_txrx_ctx_fetch(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;

	if (!pdev || !mgmt_txrx_ctx_lock_ready)
		return NULL;
	qdf_spin_lock_bh(&mgmt_txrx_ctx_lock);
	mgmt_txrx_pdev_ctx = (struct mgmt_txrx_priv_pdev_context *)
		wlan_objmgr_pdev_get_comp_private_obj(pdev,
				WLAN_UMAC_COMP_MGMT_TXRX);
	qdf_spin_unlock_bh(&mgmt_txrx_ctx_lock);
	return mgmt_txrx_pdev_ctx;
}

struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_pool_close_and_drain_pdev(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx =
		mgmt_txrx_ctx_fetch(pdev);

	/*
	 * The fetched pointer stays valid across the drain: the
	 * context is freed only by pool deinit at pdev-object
	 * destroy, which lifecycle ordering places after pdev
	 * close, and deinit itself drains admitted users.
	 */
	if (mgmt_txrx_pdev_ctx)
		wlan_mgmt_txrx_pool_close_and_drain(mgmt_txrx_pdev_ctx);
	return mgmt_txrx_pdev_ctx;
}

void wlan_mgmt_txrx_pool_reopen_pdev(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx =
		mgmt_txrx_ctx_fetch(pdev);

	if (mgmt_txrx_pdev_ctx)
		wlan_mgmt_txrx_pool_reopen(mgmt_txrx_pdev_ctx);
}

QDF_STATUS wlan_mgmt_txrx_desc_pool_init(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	uint32_t i;

	/* Static locks are created in wlan_mgmt_txrx_init(). */
	qdf_assert_always(mgmt_txrx_quarantine_lock_ready &&
			  mgmt_txrx_ctx_lock_ready);

	mgmt_txrx_debug(
			"mgmt_txrx ctx: %pK pdev: %pK mgmt desc pool size %d",
			mgmt_txrx_pdev_ctx, mgmt_txrx_pdev_ctx->pdev,
			MGMT_DESC_POOL_MAX);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool = qdf_mem_malloc(
			MGMT_DESC_POOL_MAX *
			sizeof(struct mgmt_txrx_desc_elem_t));

	if (!mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool)
		return QDF_STATUS_E_NOMEM;

	qdf_list_create(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
					MGMT_DESC_POOL_MAX);
	qdf_spinlock_create(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	qdf_event_create(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined = 0;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing = false;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_in_progress = false;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users = 0;

	for (i = 0; i < MGMT_DESC_POOL_MAX; i++) {
		struct mgmt_txrx_desc_elem_t *desc =
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[i];

		desc->desc_id = i;
		desc->tx_dwnld_cmpl_cb = NULL;
		desc->tx_ota_cmpl_cb = NULL;
		desc->nbuf = NULL;
		desc->peer = NULL;
		desc->vdev = NULL;
		desc->context = NULL;
		desc->vdev_id = WLAN_UMAC_VDEV_ID_MAX;
		if (mgmt_txrx_desc_id_quarantined(
			wlan_objmgr_pdev_get_pdev_id(mgmt_txrx_pdev_ctx->pdev),
			i)) {
			/*
			 * Restore terminal state: not on the free
			 * list, not claimable by a stale completion.
			 */
			desc->state = MGMT_TXRX_DESC_QUARANTINED;
			mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined++;
			continue;
		}
		desc->state = MGMT_TXRX_DESC_FREE;
		qdf_list_insert_front(
				&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
				&desc->entry);
	}

	return QDF_STATUS_SUCCESS;
}

void wlan_mgmt_txrx_desc_pool_deinit(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	uint32_t i;
	QDF_STATUS status;

	if (!mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool) {
		mgmt_txrx_err("Empty mgmt descriptor pool");
		qdf_assert_always(0);
		return;
	}

	/*
	 * Admission was closed at detach; wait for every admitted
	 * user to finish before freeing pool, lock or context.
	 * No completion can be mid-callback past this point.
	 */
	wlan_mgmt_txrx_pool_close_and_drain(mgmt_txrx_pdev_ctx);

	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	for (i = 0; i < MGMT_DESC_POOL_MAX; i++) {
		struct mgmt_txrx_desc_elem_t *desc =
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[i];

		switch (desc->state) {
		case MGMT_TXRX_DESC_FREE:
			status = qdf_list_remove_node(
				&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
				&desc->entry);
			if (status != QDF_STATUS_SUCCESS)
				mgmt_txrx_err(
					"free desc %u not on free list: %d",
					i, status);
			break;
		case MGMT_TXRX_DESC_QUARANTINED:
			/* Never on the free list; nothing to remove. */
			break;
		case MGMT_TXRX_DESC_ACTIVE:
		case MGMT_TXRX_DESC_COMPLETING:
			/*
			 * Pdev close should have retired ACTIVE
			 * descriptors and drain excluded COMPLETING
			 * users. Do not unmap/free the nbuf or drop
			 * the peer reference here: DMA quiescence is
			 * unproven, so leak them deliberately and
			 * loudly rather than risk use-after-DMA.
			 */
			mgmt_txrx_err(
				"desc %u state %d at pool deinit, leaking nbuf %pK peer %pK",
				i, desc->state, desc->nbuf, desc->peer);
			break;
		}
	}
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	qdf_list_destroy(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list);
	qdf_mem_free(mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool = NULL;

	qdf_event_destroy(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	qdf_spinlock_destroy(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

struct mgmt_txrx_desc_elem_t *wlan_mgmt_txrx_desc_get(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			struct wlan_objmgr_peer *peer,
			struct wlan_objmgr_vdev *vdev,
			qdf_nbuf_t buf,
			mgmt_tx_download_comp_cb tx_comp_cb,
			mgmt_ota_comp_cb tx_ota_comp_cb,
			void *context)
{
	QDF_STATUS status;
	qdf_list_node_t *desc_node;
	struct mgmt_txrx_desc_elem_t *mgmt_txrx_desc;

	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (qdf_list_peek_front(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
			    &desc_node)
			!= QDF_STATUS_SUCCESS) {
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		mgmt_txrx_err("Descriptor freelist empty for mgmt_txrx_ctx %pK",
				mgmt_txrx_pdev_ctx);
		return NULL;
	}

	status = qdf_list_remove_node(
				&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
				desc_node);
	if (status != QDF_STATUS_SUCCESS) {
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		mgmt_txrx_err("Failed to get descriptor from list: status %d",
					status);
		qdf_assert_always(0);
		return NULL;
	}

	mgmt_txrx_desc = qdf_container_of(desc_node,
					  struct mgmt_txrx_desc_elem_t,
					  entry);
	if (mgmt_txrx_desc->state != MGMT_TXRX_DESC_FREE) {
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		mgmt_txrx_err("desc %u on free list in state %d",
			      mgmt_txrx_desc->desc_id, mgmt_txrx_desc->state);
		qdf_assert_always(0);
		return NULL;
	}

	/*
	 * Populate every field before publishing ACTIVE, all under
	 * the pool lock: a claim can only snapshot a complete
	 * descriptor.
	 */
	mgmt_txrx_desc->nbuf = buf;
	mgmt_txrx_desc->tx_dwnld_cmpl_cb = tx_comp_cb;
	mgmt_txrx_desc->tx_ota_cmpl_cb = tx_ota_comp_cb;
	mgmt_txrx_desc->peer = peer;
	mgmt_txrx_desc->vdev = vdev;
	mgmt_txrx_desc->vdev_id = wlan_vdev_get_id(vdev);
	mgmt_txrx_desc->context = context;
	mgmt_txrx_desc->state = MGMT_TXRX_DESC_ACTIVE;

	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	/* acquire the wakelock when there are pending mgmt tx frames */
	qdf_wake_lock_timeout_acquire(&mgmt_txrx_pdev_ctx->wakelock_tx_cmp,
				      MGMT_TXRX_WAKELOCK_TIMEOUT_TX_CMP);
	qdf_runtime_pm_prevent_suspend(
		&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);

	return mgmt_txrx_desc;
}

void wlan_mgmt_txrx_desc_put(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id)
{
	struct mgmt_txrx_desc_elem_t *desc;
	bool release_wakelock = false;

	if (!mgmt_txrx_pdev_ctx || desc_id >= MGMT_DESC_POOL_MAX) {
		mgmt_txrx_err("desc_put invalid ctx %pK desc %u",
			      mgmt_txrx_pdev_ctx, desc_id);
		return;
	}

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	switch (desc->state) {
	case MGMT_TXRX_DESC_COMPLETING:
	case MGMT_TXRX_DESC_ACTIVE:
		/* Firmware completion retire / submission failure. */
		desc->state = MGMT_TXRX_DESC_FREE;
		desc->context = NULL;
		desc->peer = NULL;
		desc->vdev = NULL;
		desc->nbuf = NULL;
		desc->tx_dwnld_cmpl_cb = NULL;
		desc->tx_ota_cmpl_cb = NULL;
		desc->vdev_id = WLAN_UMAC_VDEV_ID_MAX;
		qdf_list_insert_front(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
			&desc->entry);
		break;
	case MGMT_TXRX_DESC_QUARANTINED:
		/*
		 * Synthetic retire: clear contents but preserve the
		 * terminal state and accounting; never reinsert
		 * into the free list.
		 */
		desc->context = NULL;
		desc->peer = NULL;
		desc->vdev = NULL;
		desc->nbuf = NULL;
		desc->tx_dwnld_cmpl_cb = NULL;
		desc->tx_ota_cmpl_cb = NULL;
		desc->vdev_id = WLAN_UMAC_VDEV_ID_MAX;
		break;
	case MGMT_TXRX_DESC_FREE:
	default:
		mgmt_txrx_err("desc %u put in state %d", desc_id, desc->state);
		qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.
				   desc_pool_lock);
		return;
	}

	/* release the wakelock if there are no pending mgmt tx frames */
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list.count +
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined >=
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list.max_size)
		release_wakelock = true;

	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	if (release_wakelock) {
		qdf_runtime_pm_allow_suspend(
			&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);
		qdf_wake_lock_release(&mgmt_txrx_pdev_ctx->wakelock_tx_cmp,
				      MGMT_TXRX_WAKELOCK_REASON_TX_CMP);
	}
}

/* Caller holds desc_pool_lock and has validated state/match. */
static void mgmt_txrx_desc_snapshot_locked(
			struct mgmt_txrx_desc_elem_t *desc,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	desc->state = MGMT_TXRX_DESC_COMPLETING;
	snapshot->tx_dwnld_cmpl_cb = desc->tx_dwnld_cmpl_cb;
	snapshot->tx_ota_cmpl_cb = desc->tx_ota_cmpl_cb;
	snapshot->nbuf = desc->nbuf;
	snapshot->peer = desc->peer;
	snapshot->context = desc->context;
	snapshot->vdev_id = desc->vdev_id;
	snapshot->orphan_buf = false;
}

static QDF_STATUS mgmt_txrx_desc_claim_internal(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct wlan_objmgr_vdev *match_vdev,
			bool lifetime_ref_held,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	struct mgmt_txrx_desc_elem_t *desc;

	if (!mgmt_txrx_pdev_ctx || !snapshot ||
	    desc_id >= MGMT_DESC_POOL_MAX)
		return QDF_STATUS_E_INVAL;

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (desc->state != MGMT_TXRX_DESC_ACTIVE ||
	    (match_vdev && (desc->vdev != match_vdev ||
			    desc->vdev_id != wlan_vdev_get_id(match_vdev)))) {
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		return QDF_STATUS_E_FAILURE;
	}
	mgmt_txrx_desc_snapshot_locked(desc, snapshot);
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	snapshot->pool_ctx = mgmt_txrx_pdev_ctx;
	snapshot->lifetime_ref_held = lifetime_ref_held;
	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_desc_claim(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	return mgmt_txrx_desc_claim_internal(mgmt_txrx_pdev_ctx, desc_id,
					     NULL, true, snapshot);
}

QDF_STATUS wlan_mgmt_txrx_desc_claim_vdev(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct wlan_objmgr_vdev *vdev,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	if (!vdev)
		return QDF_STATUS_E_INVAL;
	return mgmt_txrx_desc_claim_internal(mgmt_txrx_pdev_ctx, desc_id,
					     vdev, true, snapshot);
}

QDF_STATUS wlan_mgmt_txrx_desc_claim_closed(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	return mgmt_txrx_desc_claim_internal(mgmt_txrx_pdev_ctx, desc_id,
					     NULL, false, snapshot);
}

void wlan_mgmt_txrx_desc_quarantine(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id)
{
	struct mgmt_txrx_desc_elem_t *desc;

	if (!mgmt_txrx_pdev_ctx || desc_id >= MGMT_DESC_POOL_MAX) {
		mgmt_txrx_err("quarantine invalid ctx %pK desc %u",
			      mgmt_txrx_pdev_ctx, desc_id);
		return;
	}

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (desc->state != MGMT_TXRX_DESC_COMPLETING) {
		mgmt_txrx_err("desc %u quarantine in state %d",
			      desc_id, desc->state);
		qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.
				   desc_pool_lock);
		return;
	}
	desc->state = MGMT_TXRX_DESC_QUARANTINED;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined++;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	/* Persistent per-pdev set, under its own lock, never nested. */
	if (desc_id < 64) {
		uint8_t pdev_id = wlan_objmgr_pdev_get_pdev_id(
						mgmt_txrx_pdev_ctx->pdev);

		if (pdev_id < WLAN_UMAC_MAX_PDEVS) {
			qdf_spin_lock_bh(&mgmt_txrx_quarantine_lock);
			mgmt_txrx_desc_quarantine_bitmap[pdev_id] |=
				(1ULL << desc_id);
			qdf_spin_unlock_bh(&mgmt_txrx_quarantine_lock);
		} else {
			mgmt_txrx_err("pdev_id %u out of range, desc %u quarantine not persisted",
				      pdev_id, desc_id);
			qdf_assert_always(0);
		}
	}
	mgmt_txrx_err("desc %u quarantined, pool quarantined %u",
		      desc_id,
		      mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined);
}

/* Caller holds a pool lifetime reference. */
static struct mgmt_txrx_desc_elem_t *mgmt_txrx_desc_active_locked(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id)
{
	struct mgmt_txrx_desc_elem_t *desc;

	if (!mgmt_txrx_pdev_ctx || desc_id >= MGMT_DESC_POOL_MAX)
		return NULL;
	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	return desc->state == MGMT_TXRX_DESC_ACTIVE ? desc : NULL;
}

struct wlan_objmgr_peer *wlan_mgmt_txrx_desc_get_peer(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id)
{
	struct mgmt_txrx_desc_elem_t *desc;
	struct wlan_objmgr_peer *peer = NULL;

	if (!mgmt_txrx_pdev_ctx)
		return NULL;
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	desc = mgmt_txrx_desc_active_locked(mgmt_txrx_pdev_ctx, desc_id);
	/*
	 * Take the peer reference while the descriptor state is
	 * pinned ACTIVE by the pool lock, so the peer cannot be
	 * released by a concurrent completion first. Lock order:
	 * pool -> peer object; no path takes the peer lock and
	 * then the pool lock (submission releases the peer lock
	 * before desc_get, retire releases the peer reference
	 * outside the pool lock).
	 */
	if (desc && desc->peer &&
	    QDF_IS_STATUS_SUCCESS(wlan_objmgr_peer_try_get_ref(
					desc->peer, WLAN_MGMT_NB_ID)))
		peer = desc->peer;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	return peer;
}

uint8_t wlan_mgmt_txrx_desc_get_vdev_id(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id)
{
	struct mgmt_txrx_desc_elem_t *desc;
	uint8_t vdev_id = WLAN_UMAC_VDEV_ID_MAX;

	if (!mgmt_txrx_pdev_ctx)
		return vdev_id;
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	desc = mgmt_txrx_desc_active_locked(mgmt_txrx_pdev_ctx, desc_id);
	if (desc)
		vdev_id = desc->vdev_id;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	return vdev_id;
}

uint32_t wlan_mgmt_txrx_desc_free_count(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	uint32_t count;

	if (!mgmt_txrx_pdev_ctx)
		return WLAN_INVALID_MGMT_DESC_COUNT;
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	count = mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list.count;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	return count;
}
