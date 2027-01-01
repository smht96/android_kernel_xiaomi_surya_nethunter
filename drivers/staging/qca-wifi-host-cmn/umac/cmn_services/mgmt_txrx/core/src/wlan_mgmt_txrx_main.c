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
#include <linux/bitmap.h>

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
 * Lock order is desc_pool_lock -> quarantine_lock wherever both
 * are taken (desc_quarantine, pool deinit, desc_get corruption
 * path), so the persistent bit is set before pool protection is
 * dropped and a recreated pool can never read it early. The
 * pool-init query takes the quarantine lock standalone. No path
 * takes the quarantine lock and then the pool lock.
 *
 * MGMT_DESC_POOL_MAX is a build-time override
 * (CONFIG_MGMT_DESC_POOL_MAX in qcacld-3.0/Kbuild, default 64),
 * so the bitmap is sized by it rather than a fixed 64 bits:
 * IDs at or above 64 must quarantine exactly like the rest.
 */
static DECLARE_BITMAP(mgmt_txrx_desc_quarantine_bitmap[WLAN_UMAC_MAX_PDEVS],
		      MGMT_DESC_POOL_MAX);
static qdf_spinlock_t mgmt_txrx_quarantine_lock;
static bool mgmt_txrx_quarantine_lock_ready;

static bool mgmt_txrx_desc_id_quarantined(uint8_t pdev_id, uint32_t desc_id)
{
	bool quarantined;

	if (pdev_id >= WLAN_UMAC_MAX_PDEVS ||
	    desc_id >= MGMT_DESC_POOL_MAX) {
		/*
		 * Fail safe: an out-of-range ID means the
		 * invariants above are broken; treat it as
		 * quarantined rather than risk reuse.
		 */
		mgmt_txrx_err("pdev_id %u desc %u out of range, quarantining",
			      pdev_id, desc_id);
		qdf_assert_always(0);
		return true;
	}
	qdf_spin_lock_bh(&mgmt_txrx_quarantine_lock);
	quarantined = test_bit(desc_id,
			       mgmt_txrx_desc_quarantine_bitmap[pdev_id]);
	qdf_spin_unlock_bh(&mgmt_txrx_quarantine_lock);
	return quarantined;
}

/* Caller holds mgmt_txrx_quarantine_lock. */
static void mgmt_txrx_desc_quarantine_set_locked(uint8_t pdev_id,
						 uint32_t desc_id)
{
	if (pdev_id >= WLAN_UMAC_MAX_PDEVS ||
	    desc_id >= MGMT_DESC_POOL_MAX) {
		mgmt_txrx_err("pdev_id %u desc %u out of range, quarantine not persisted",
			      pdev_id, desc_id);
		qdf_assert_always(0);
		return;
	}
	set_bit(desc_id, mgmt_txrx_desc_quarantine_bitmap[pdev_id]);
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
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.detached ||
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
		 * qdf_event_set_all() is safe here: it stores
		 * done=true and calls complete_all(), an irqsave spinlock
		 * plus __wake_up_locked() -- non-sleeping, no
		 * allocation, IRQ-safe (qdf_complete_wait_events()
		 * already calls it under a spinlock). Lock order is
		 * pool -> completion wait lock; waiters never hold
		 * the pool lock, so no reverse ordering exists. The
		 * woken teardown still has to take the pool lock
		 * (close_complete/reopen/deinit) before touching
		 * pool state, so it cannot pass this critical
		 * section either.
		 *
		 * Wake-all, not qdf_event_set(): concurrent closers
		 * (e.g. pdev close racing pool deinit) all wait on
		 * this event, and complete() would wake only one,
		 * deadlocking the rest. complete_all() leaves the
		 * event signalled until the next open->closing
		 * reset; reopen refuses while any closer of this
		 * cycle is still inside close_and_drain(), so that
		 * reset is ordered after every waiter here has
		 * finished waiting (see pool_reopen()).
		 */
		qdf_event_set_all(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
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
			/*
			 * Detached pools never reopen; deinit frees.
			 * Separate from teardown_refs and never
			 * cleared, so a concurrent pdev close
			 * dropping the last teardown reference
			 * cannot make this pool admissible again.
			 */
			mgmt_txrx_pdev_ctx->mgmt_desc_pool.detached =
				true;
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
	QDF_STATUS status;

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
	 * waits on the same wake-all signal.
	 *
	 * Reset safety with complete_all(): reinit must not run
	 * while a waiter of the previous cycle is still inside
	 * wait_for_completion(). Reset happens only on the
	 * open->closing transition; the pool becomes open only
	 * via pool_reopen(), which refuses while closers != 0,
	 * and every closer decrements closers under this lock
	 * only after its wait has returned. Detach likewise only
	 * resets when it observes the pool open, i.e. no closer
	 * of a previous cycle can still be waiting. So no reset
	 * can race a live waiter. qdf_event_reset() is
	 * INIT_COMPLETION plus flag stores: non-sleeping, safe
	 * under the spinlock.
	 */
	if (!mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing) {
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing = true;
		qdf_event_reset(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	}
	/*
	 * Take a teardown reference for the whole drain +
	 * synthetic-retirement window. It is a count, not a flag:
	 * concurrent closers each hold one, and the first to call
	 * pool_close_complete() must not let reopen re-admit users
	 * while another closer is still synthetically retiring.
	 */
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_refs++;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.closers++;
	wait_needed = mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users != 0;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	/*
	 * Sleep with no locks held until the last admitted user
	 * (firmware completion, submission, accessor) finishes.
	 * This is an event wait on actual user exit, not a delay:
	 * correctness does not depend on any timeout. A user that
	 * never exits blocks teardown rather than racing it. An
	 * infinite wait can only fail on a broken event or
	 * interrupt context; either means teardown cannot safely
	 * proceed, so assert instead of silently continuing.
	 */
	if (wait_needed) {
		status = qdf_wait_single_event(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained, 0);
		if (QDF_IS_STATUS_ERROR(status)) {
			mgmt_txrx_err("users_drained wait failed: %d", status);
			qdf_assert_always(0);
		}
	}

	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.closers--;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

/*
 * Drop one teardown reference taken by pool_close_and_drain(),
 * after this holder's drain + synthetic retirement finished.
 * Until every holder has done so, wlan_mgmt_txrx_pool_reopen()
 * refuses to re-admit users, so a reopen racing pdev close can
 * never admit a submission/completion against a pool whose
 * descriptors are still being synthetically retired by another
 * concurrent closer. Pool deinit does not call this: the
 * context is freed and must never reopen (and detach has pinned
 * it closed regardless).
 */
void wlan_mgmt_txrx_pool_close_complete(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_refs == 0) {
		mgmt_txrx_err("pool close_complete without teardown ref ctx %pK",
			      mgmt_txrx_pdev_ctx);
		qdf_assert_always(0);
	} else {
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_refs--;
	}
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

QDF_STATUS wlan_mgmt_txrx_pool_reopen(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.detached ||
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_refs ||
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.closers) {
		/*
		 * Reopen racing teardown, or a closer of the
		 * previous cycle has been woken but not yet exited
		 * close_and_drain(): leave admission closed and
		 * report it, so the caller does not proceed as if
		 * the pool reopened. The lifecycle caller must
		 * reopen again after close completes; admitting
		 * users now could race synthetic retirement, and
		 * a following close could reset users_drained
		 * under that still-waiting closer. The drained
		 * event is not touched here at all (see
		 * close_and_drain), so reopen can never clear a
		 * pending signal.
		 */
		mgmt_txrx_err("pool reopen during teardown (detached %d teardown_refs %u closers %u), staying closed",
			      mgmt_txrx_pdev_ctx->mgmt_desc_pool.detached,
			      mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_refs,
			      mgmt_txrx_pdev_ctx->mgmt_desc_pool.closers);
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		return QDF_STATUS_E_BUSY;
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
	return QDF_STATUS_SUCCESS;
}

/*
 * Fetch the context taking a fetch reference (see the pool
 * struct documentation). Acquisition is atomic w.r.t. detach:
 * both run under mgmt_txrx_ctx_lock, and the reference is taken
 * under the pool lock nested inside it (ctx -> pool order), so
 * either the fetch wins and deinit must wait for the reference,
 * or detach wins and the fetch observes no context. This is
 * deliberately not an active_users admission reference: close
 * must work on an already-closing pool, and a closer holding
 * one must not make close_and_drain() wait for itself.
 */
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
	if (mgmt_txrx_pdev_ctx) {
		qdf_spin_lock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_refs++;
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	}
	qdf_spin_unlock_bh(&mgmt_txrx_ctx_lock);
	return mgmt_txrx_pdev_ctx;
}

void wlan_mgmt_txrx_ctx_fetch_put(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	if (!mgmt_txrx_pdev_ctx)
		return;

	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_refs == 0) {
		mgmt_txrx_err("pool fetch count underflow ctx %pK",
			      mgmt_txrx_pdev_ctx);
	} else if (--mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_refs == 0) {
		/* Signal inside the lock, as in ctx_put(). */
		qdf_event_set_all(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_drained);
	}
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_pool_close_and_drain_pdev(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx =
		mgmt_txrx_ctx_fetch(pdev);

	/*
	 * The fetch reference keeps the context/pool alive across
	 * the drain and the caller's synthetic retirement, even
	 * against a concurrent detach+deinit (which waits for
	 * fetch_refs after its own drain). The caller drops it
	 * with wlan_mgmt_txrx_ctx_fetch_put() after last use.
	 * close_and_drain() waits only for active_users, so this
	 * holder never waits for itself.
	 */
	if (mgmt_txrx_pdev_ctx)
		wlan_mgmt_txrx_pool_close_and_drain(mgmt_txrx_pdev_ctx);
	return mgmt_txrx_pdev_ctx;
}

QDF_STATUS wlan_mgmt_txrx_pool_reopen_pdev(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx =
		mgmt_txrx_ctx_fetch(pdev);
	QDF_STATUS status;

	if (!mgmt_txrx_pdev_ctx)
		return QDF_STATUS_E_FAILURE;
	status = wlan_mgmt_txrx_pool_reopen(mgmt_txrx_pdev_ctx);
	wlan_mgmt_txrx_ctx_fetch_put(mgmt_txrx_pdev_ctx);
	return status;
}

QDF_STATUS wlan_mgmt_txrx_desc_pool_init(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	uint32_t i;

	/* A zero-sized pool would break every invariant below. */
	BUILD_BUG_ON(MGMT_DESC_POOL_MAX < 1);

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
	qdf_spinlock_create(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_lock);
	qdf_event_create(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	qdf_event_create(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_drained);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined = 0;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.closing = false;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.teardown_refs = 0;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.detached = false;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.active_users = 0;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.closers = 0;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_refs = 0;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_held = false;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_applied = false;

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
		desc->submitting = false;
		desc->send_started = false;
		desc->submit_seq = 0;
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
	uint8_t pdev_id;
	bool wait_fetch;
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

	/*
	 * Then wait for fetch-based close/reopen holders: a
	 * concurrent pdev close may still be synthetically
	 * retiring descriptors through the fetched context, and
	 * freeing the pool/event/lock under it (or under its
	 * users_drained wait) would be a use-after-free. Deinit
	 * itself holds no fetch reference (detach/create-failure
	 * paths), so this cannot self-wait; fetch holders wait
	 * only for active_users, already drained above, so no
	 * lock-order cycle exists. New fetches are impossible:
	 * detach removed the context from the pdev (or it was
	 * never attached on the create-failure path), hence
	 * deinit is the only fetch_drained waiter and may reset
	 * the event under the pool lock before waiting; a
	 * fetch_put() racing the wait signals inside the same
	 * lock, so no wakeup can be lost.
	 */
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	wait_fetch = mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_refs != 0;
	if (wait_fetch)
		qdf_event_reset(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_drained);
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (wait_fetch) {
		status = qdf_wait_single_event(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_drained, 0);
		if (QDF_IS_STATUS_ERROR(status)) {
			mgmt_txrx_err("fetch_drained wait failed: %d", status);
			qdf_assert_always(0);
		}
	}

	pdev_id = wlan_objmgr_pdev_get_pdev_id(mgmt_txrx_pdev_ctx->pdev);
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
			 * Persist the ID in the quarantine bitmap
			 * before the pool is freed (pool ->
			 * quarantine lock order), so a recreated
			 * pool restores it unclaimable and a stale
			 * firmware completion can never retire an
			 * unrelated frame reusing this ID.
			 */
			mgmt_txrx_err(
				"desc %u state %d at pool deinit, leaking nbuf %pK peer %pK",
				i, desc->state, desc->nbuf, desc->peer);
			qdf_spin_lock_bh(&mgmt_txrx_quarantine_lock);
			mgmt_txrx_desc_quarantine_set_locked(pdev_id, i);
			qdf_spin_unlock_bh(&mgmt_txrx_quarantine_lock);
			desc->state = MGMT_TXRX_DESC_QUARANTINED;
			mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined++;
			break;
		}
	}
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	qdf_list_destroy(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list);
	qdf_mem_free(mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool);
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool = NULL;

	qdf_event_destroy(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.users_drained);
	qdf_event_destroy(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.fetch_drained);
	/*
	 * No wakelock sync can be in flight here: every sync caller
	 * (desc_get, desc_put, desc_put_submitting) holds a pool
	 * lifetime or fetch reference, and both drains above waited
	 * for those to reach zero.
	 */
	qdf_spinlock_destroy(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_lock);
	qdf_spinlock_destroy(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
}

/* Caller holds desc_pool_lock. */
static void mgmt_txrx_desc_clear_locked(struct mgmt_txrx_desc_elem_t *desc)
{
	desc->context = NULL;
	desc->peer = NULL;
	desc->vdev = NULL;
	desc->nbuf = NULL;
	desc->tx_dwnld_cmpl_cb = NULL;
	desc->tx_ota_cmpl_cb = NULL;
	desc->vdev_id = WLAN_UMAC_VDEV_ID_MAX;
	desc->submitting = false;
	desc->send_started = false;
}

/*
 * Caller holds desc_pool_lock. Returns true exactly once, on
 * the wakelock_held (desired state) true->false transition
 * when no descriptor remains outstanding (all FREE or
 * QUARANTINED); the caller must then run
 * mgmt_txrx_pool_wakelock_sync() after dropping the lock.
 * Repeated retirement at zero pending (e.g. every descriptor
 * quarantined) must not repeatedly allow suspend / relax, and
 * every path that can make the last descriptor
 * non-outstanding -- desc_put, desc_put_submitting and the
 * desc_get corruption quarantine -- must check here, or the
 * runtime-PM prevent leaks.
 */
static bool mgmt_txrx_pool_wakelock_release_locked(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	if (mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_held &&
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list.count +
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined >=
	    mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list.max_size) {
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_held = false;
		return true;
	}
	return false;
}

/*
 * Apply the desired wakelock_held state to the runtime-PM lock
 * and wakelock, serialized by wakelock_pm_lock. Caller must
 * not hold desc_pool_lock (lock order is wakelock_pm_lock ->
 * desc_pool_lock for the brief recheck below, never reverse)
 * and must hold a pool lifetime/fetch reference.
 *
 * Why this exists: applying transitions after dropping the
 * pool lock, as the edge detector alone did, lets a delayed
 * allow/relax overtake a newer submission -- the new
 * prevent_suspend no-ops because the HIF runtime lock is still
 * active, then the delayed allow clears it, leaving
 * wakelock_held=true with protection off. Here the applier
 * rechecks desired vs applied under both locks and claims the
 * transition before making the PM calls, still holding
 * wakelock_pm_lock, so appliers are totally ordered: a stale
 * release applier either runs before the new submission sets
 * wakelock_held (its allow completes, the later prevent really
 * activates) or after (it observes desired=true and does not
 * allow/relax). The timeout acquire is likewise inside the
 * serialization, or a delayed relax could clear a newer
 * submission's timeout; it is refreshed on every sync that
 * observes desired=true, and skipped if the frame already
 * retired before this sync ran.
 *
 * A mutex cannot be used: sleepability is not proven for every
 * retire path (desc_put is reachable from the HTT ack
 * completion handler, a DP callback that may run in softirq,
 * as well as WMI completion and synthetic retirement). The PM
 * calls are atomic-safe: on SNOC (surya) prevent/allow are
 * no-op stubs (FEATURE_RUNTIME_PM is PCI-only in Kbuild); the
 * PCI implementation itself calls them under spin_lock_bh,
 * including from its timer callback, over async
 * pm_runtime_get()/pm_runtime_put_autosuspend(). The timeout
 * acquire is pm_wakeup_ws_event() and the relax is
 * __pm_relax() plus host-diag logging whose allocation is
 * atomic-aware (qdf_mem_malloc_flags, dev_alloc_skb,
 * MSG_DONTWAIT netlink) and which desc_put already invoked
 * from the same potentially atomic contexts. desc_pool_lock
 * is never held across these calls.
 */
static void mgmt_txrx_pool_wakelock_sync(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx)
{
	bool desired;
	bool applied;

	qdf_spin_lock_bh(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_lock);
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	desired = mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_held;
	applied = mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_applied;
	if (desired != applied)
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_applied =
			desired;
	qdf_spin_unlock_bh(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	if (desired) {
		qdf_wake_lock_timeout_acquire(
			&mgmt_txrx_pdev_ctx->wakelock_tx_cmp,
			MGMT_TXRX_WAKELOCK_TIMEOUT_TX_CMP);
		if (!applied)
			qdf_runtime_pm_prevent_suspend(
				&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);
	} else if (applied) {
		qdf_runtime_pm_allow_suspend(
			&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);
		qdf_wake_lock_release(&mgmt_txrx_pdev_ctx->wakelock_tx_cmp,
				      MGMT_TXRX_WAKELOCK_REASON_TX_CMP);
	}
	qdf_spin_unlock_bh(
		&mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_pm_lock);
}

struct mgmt_txrx_desc_elem_t *wlan_mgmt_txrx_desc_get(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			struct wlan_objmgr_peer *peer,
			struct wlan_objmgr_vdev *vdev,
			qdf_nbuf_t buf,
			mgmt_tx_download_comp_cb tx_comp_cb,
			mgmt_ota_comp_cb tx_ota_comp_cb,
			void *context, uint32_t *submit_seq)
{
	QDF_STATUS status;
	qdf_list_node_t *desc_node;
	struct mgmt_txrx_desc_elem_t *mgmt_txrx_desc;
	bool release_wakelock = false;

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
		/*
		 * Corruption: a non-FREE node on the free list.
		 * It has already been unlinked; quarantine it
		 * (persistently, pool -> quarantine lock order)
		 * instead of leaking it unaccounted, which would
		 * also wedge the wakelock release accounting.
		 * Contents are left untouched: ownership is
		 * unknown, so leak-safe retention wins. The
		 * quarantine can make this the last outstanding
		 * descriptor, so run the same wakelock/runtime-PM
		 * transition release as desc_put; otherwise the
		 * prevent-suspend taken at submission leaks.
		 */
		mgmt_txrx_err("desc %u on free list in state %d, quarantining",
			      mgmt_txrx_desc->desc_id, mgmt_txrx_desc->state);
		qdf_assert_always(0);
		qdf_spin_lock_bh(&mgmt_txrx_quarantine_lock);
		mgmt_txrx_desc_quarantine_set_locked(
			wlan_objmgr_pdev_get_pdev_id(
				mgmt_txrx_pdev_ctx->pdev),
			mgmt_txrx_desc->desc_id);
		qdf_spin_unlock_bh(&mgmt_txrx_quarantine_lock);
		mgmt_txrx_desc->state = MGMT_TXRX_DESC_QUARANTINED;
		mgmt_txrx_desc->submitting = false;
		mgmt_txrx_desc->send_started = false;
		mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined++;
		release_wakelock =
			mgmt_txrx_pool_wakelock_release_locked(
				mgmt_txrx_pdev_ctx);
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		if (release_wakelock)
			mgmt_txrx_pool_wakelock_sync(mgmt_txrx_pdev_ctx);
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
	/*
	 * Published ACTIVE before mgmt_tx_send() runs, so mark it
	 * submitting with send_started clear: synthetic claims
	 * must not retire it while firmware ownership is still
	 * unproven, and firmware claims must reject it until the
	 * submitter marks send_started immediately before the
	 * send (no legitimate completion can precede that). The
	 * submitter clears submitting via
	 * wlan_mgmt_txrx_desc_submitted() once the send returns;
	 * submit_seq identifies this incarnation for both.
	 */
	mgmt_txrx_desc->submitting = true;
	mgmt_txrx_desc->send_started = false;
	mgmt_txrx_desc->submit_seq++;
	if (submit_seq)
		*submit_seq = mgmt_txrx_desc->submit_seq;
	mgmt_txrx_desc->state = MGMT_TXRX_DESC_ACTIVE;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.wakelock_held = true;

	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	/*
	 * Apply/refresh wakelock + runtime-PM protection under
	 * the PM transition serialization, after dropping the
	 * pool lock: timeout acquire on every submission,
	 * prevent only on the applied-state transition, and
	 * neither if this frame already retired (desired state
	 * back to false) before the sync ran.
	 */
	mgmt_txrx_pool_wakelock_sync(mgmt_txrx_pdev_ctx);

	return mgmt_txrx_desc;
}

bool wlan_mgmt_txrx_desc_mark_send_started(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id, uint32_t submit_seq)
{
	struct mgmt_txrx_desc_elem_t *desc;
	bool started = false;

	if (!mgmt_txrx_pdev_ctx || desc_id >= MGMT_DESC_POOL_MAX)
		return false;

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	/*
	 * Only the submitting incarnation may open the firmware
	 * claim gate, and only once: a state/sequence mismatch
	 * means a claim already owns (or owned) this incarnation,
	 * so the caller must not enter mgmt_tx_send() with an
	 * nbuf/context the claim winner may already have freed.
	 */
	if (desc->state == MGMT_TXRX_DESC_ACTIVE && desc->submitting &&
	    !desc->send_started && desc->submit_seq == submit_seq) {
		desc->send_started = true;
		started = true;
	}
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	return started;
}

void wlan_mgmt_txrx_desc_submitted(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id, uint32_t submit_seq)
{
	struct mgmt_txrx_desc_elem_t *desc;

	if (!mgmt_txrx_pdev_ctx || desc_id >= MGMT_DESC_POOL_MAX)
		return;

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	/*
	 * Only the submitting incarnation may clear the flag: if
	 * a firmware completion already claimed/retired this
	 * descriptor (state changed) or the slot was reallocated
	 * to a new submission (sequence changed), this is a stale
	 * clear and must not expose the new frame to synthetic
	 * retirement.
	 */
	if (desc->state == MGMT_TXRX_DESC_ACTIVE &&
	    desc->submit_seq == submit_seq)
		desc->submitting = false;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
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
		/*
		 * Claim-winner retire. ACTIVE is retained only as
		 * a defensive fallback: submission failure must
		 * go through desc_put_submitting(), whose
		 * sequence guard proves no claim owns the slot.
		 */
		desc->state = MGMT_TXRX_DESC_FREE;
		mgmt_txrx_desc_clear_locked(desc);
		/*
		 * FIFO reuse (insert back, allocate front): a
		 * duplicate/late FW completion for this ID then
		 * almost certainly lands while it is still FREE
		 * and is rejected, instead of claiming the very
		 * next submission under LIFO reuse. Mitigation
		 * only -- completion carries no generation, so
		 * exactly-once remains a FW contract (H9).
		 */
		qdf_list_insert_back(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
			&desc->entry);
		break;
	case MGMT_TXRX_DESC_QUARANTINED:
		/*
		 * Synthetic retire: clear contents but preserve the
		 * terminal state and accounting; never reinsert
		 * into the free list.
		 */
		mgmt_txrx_desc_clear_locked(desc);
		break;
	case MGMT_TXRX_DESC_FREE:
	default:
		mgmt_txrx_err("desc %u put in state %d", desc_id, desc->state);
		qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.
				   desc_pool_lock);
		return;
	}

	release_wakelock =
		mgmt_txrx_pool_wakelock_release_locked(mgmt_txrx_pdev_ctx);

	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	if (release_wakelock)
		mgmt_txrx_pool_wakelock_sync(mgmt_txrx_pdev_ctx);
}

bool wlan_mgmt_txrx_desc_put_submitting(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id, uint32_t submit_seq)
{
	struct mgmt_txrx_desc_elem_t *desc;
	bool release_wakelock;

	if (!mgmt_txrx_pdev_ctx || desc_id >= MGMT_DESC_POOL_MAX) {
		/*
		 * Cannot prove this incarnation is still ours;
		 * fail safe as "ownership transferred" so the
		 * caller leaks rather than double-frees.
		 */
		mgmt_txrx_err("desc_put_submitting invalid ctx %pK desc %u",
			      mgmt_txrx_pdev_ctx, desc_id);
		qdf_assert_always(0);
		return false;
	}

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	if (desc->state != MGMT_TXRX_DESC_ACTIVE ||
	    desc->submit_seq != submit_seq) {
		/*
		 * A completion claim won while mgmt_tx_send() was
		 * in flight (COMPLETING/QUARANTINED), already
		 * retired the descriptor (FREE), or the slot was
		 * reallocated to a new submission (sequence
		 * mismatch). The claim winner exclusively owns
		 * nbuf/context/peer reference; touching the
		 * descriptor here could return a live slot to
		 * the free list under its new owner.
		 */
		qdf_spin_unlock_bh(
			&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
		return false;
	}
	/* Still our incarnation: retire it exactly once. */
	desc->state = MGMT_TXRX_DESC_FREE;
	mgmt_txrx_desc_clear_locked(desc);
	/* FIFO reuse: see desc_put() (H9 mitigation). */
	qdf_list_insert_back(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.free_list,
			     &desc->entry);
	release_wakelock =
		mgmt_txrx_pool_wakelock_release_locked(mgmt_txrx_pdev_ctx);
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

	if (release_wakelock)
		mgmt_txrx_pool_wakelock_sync(mgmt_txrx_pdev_ctx);
	return true;
}

/* Caller holds desc_pool_lock and has validated state/match. */
static void mgmt_txrx_desc_snapshot_locked(
			struct mgmt_txrx_desc_elem_t *desc,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	desc->state = MGMT_TXRX_DESC_COMPLETING;
	desc->submitting = false;
	desc->send_started = false;
	snapshot->desc_id = desc->desc_id;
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
			bool reject_submitting,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	struct mgmt_txrx_desc_elem_t *desc;

	if (!mgmt_txrx_pdev_ctx || !snapshot ||
	    desc_id >= MGMT_DESC_POOL_MAX)
		return QDF_STATUS_E_INVAL;

	desc = &mgmt_txrx_pdev_ctx->mgmt_desc_pool.pool[desc_id];
	qdf_spin_lock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);
	/*
	 * Synthetic claims (reject_submitting) must not retire a
	 * descriptor whose mgmt_tx_send() has not returned: the
	 * submitter may still hand it to firmware. A firmware
	 * claim accepts a submitting descriptor only once
	 * send_started is set (completion can race the send
	 * return): before that the desc_id cannot have entered
	 * the WMI command in the sole, WMI-only send path (HTT
	 * is fail-closed), so no legitimate completion exists
	 * yet and the claim can only be a duplicate/stale
	 * completion for a previous incarnation. Rejecting it
	 * keeps it from freeing this incarnation's nbuf/context
	 * before the submitter sends them.
	 */
	if (desc->state != MGMT_TXRX_DESC_ACTIVE ||
	    (desc->submitting &&
	     (reject_submitting || !desc->send_started)) ||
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
					     NULL, true, false, snapshot);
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
					     vdev, true, true, snapshot);
}

QDF_STATUS wlan_mgmt_txrx_desc_claim_closed(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct mgmt_txrx_completion_snapshot *snapshot)
{
	return mgmt_txrx_desc_claim_internal(mgmt_txrx_pdev_ctx, desc_id,
					     NULL, false, true, snapshot);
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
	/*
	 * Set the persistent bit before dropping pool protection,
	 * nested pool -> quarantine (the only nesting order; the
	 * pool-init query takes quarantine standalone and no path
	 * reverses it), so a recreated pool can never observe the
	 * ID as unquarantined in between.
	 */
	qdf_spin_lock_bh(&mgmt_txrx_quarantine_lock);
	mgmt_txrx_desc_quarantine_set_locked(
		wlan_objmgr_pdev_get_pdev_id(mgmt_txrx_pdev_ctx->pdev),
		desc_id);
	qdf_spin_unlock_bh(&mgmt_txrx_quarantine_lock);
	desc->state = MGMT_TXRX_DESC_QUARANTINED;
	mgmt_txrx_pdev_ctx->mgmt_desc_pool.quarantined++;
	qdf_spin_unlock_bh(&mgmt_txrx_pdev_ctx->mgmt_desc_pool.desc_pool_lock);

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
