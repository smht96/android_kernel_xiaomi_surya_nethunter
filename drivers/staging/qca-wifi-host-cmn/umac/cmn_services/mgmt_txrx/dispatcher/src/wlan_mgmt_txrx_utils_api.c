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
 *  DOC:    wlan_mgmt_txrx_utils_api.c
 *  This file contains mgmt txrx public API definitions for umac
 *  converged components.
 */

#include "wlan_mgmt_txrx_utils_api.h"
#include "../../core/src/wlan_mgmt_txrx_main_i.h"
#include "wlan_objmgr_psoc_obj.h"
#include "wlan_objmgr_global_obj.h"
#include "wlan_objmgr_pdev_obj.h"
#include "wlan_objmgr_vdev_obj.h"
#include "wlan_vdev_mlme_api.h"
#include "wlan_objmgr_peer_obj.h"
#include "qdf_nbuf.h"
#include "wlan_lmac_if_api.h"
#include "wlan_mgmt_txrx_tgt_api.h"

/**
 * wlan_mgmt_txrx_psoc_obj_create_notification() - called from objmgr when psoc
 *                                                 is created
 * @psoc: psoc context
 * @arg: argument
 *
 * This function gets called from object manager when psoc is being created and
 * creates mgmt_txrx context, mgmt desc pool.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
static QDF_STATUS wlan_mgmt_txrx_psoc_obj_create_notification(
			struct wlan_objmgr_psoc *psoc,
			void *arg)
{
	struct mgmt_txrx_priv_psoc_context *mgmt_txrx_psoc_ctx;
	QDF_STATUS status;

	if (!psoc) {
		mgmt_txrx_err("psoc context passed is NULL");
		status = QDF_STATUS_E_INVAL;
		goto err_return;
	}

	mgmt_txrx_psoc_ctx = qdf_mem_malloc(sizeof(*mgmt_txrx_psoc_ctx));
	if (!mgmt_txrx_psoc_ctx) {
		status = QDF_STATUS_E_NOMEM;
		goto err_return;
	}

	mgmt_txrx_psoc_ctx->psoc = psoc;

	qdf_spinlock_create(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);

	if (wlan_objmgr_psoc_component_obj_attach(psoc,
				WLAN_UMAC_COMP_MGMT_TXRX,
				mgmt_txrx_psoc_ctx, QDF_STATUS_SUCCESS)
			!= QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to attach mgmt txrx ctx in psoc ctx");
		status = QDF_STATUS_E_FAILURE;
		goto err_psoc_attach;
	}

	mgmt_txrx_debug("Mgmt txrx creation successful, mgmt txrx ctx: %pK, psoc: %pK",
			mgmt_txrx_psoc_ctx, psoc);

	return QDF_STATUS_SUCCESS;

err_psoc_attach:
	qdf_spinlock_destroy(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);
	qdf_mem_free(mgmt_txrx_psoc_ctx);
err_return:
	return status;
}

/**
 * wlan_mgmt_txrx_psoc_obj_destroy_notification() - called from objmgr when
 *                                                  psoc is destroyed
 * @psoc: psoc context
 * @arg: argument
 *
 * This function gets called from object manager when psoc is being destroyed
 * psoc deletes mgmt_txrx context, mgmt desc pool.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
static QDF_STATUS wlan_mgmt_txrx_psoc_obj_destroy_notification(
			struct wlan_objmgr_psoc *psoc,
			void *arg)
{
	struct mgmt_txrx_priv_psoc_context *mgmt_txrx_psoc_ctx;

	if (!psoc) {
		mgmt_txrx_err("psoc context passed is NULL");
		return QDF_STATUS_E_INVAL;
	}

	mgmt_txrx_psoc_ctx = wlan_objmgr_psoc_get_comp_private_obj(
			psoc, WLAN_UMAC_COMP_MGMT_TXRX);
	if (!mgmt_txrx_psoc_ctx) {
		mgmt_txrx_err("mgmt txrx context is already NULL");
		return QDF_STATUS_E_FAILURE;
	}

	mgmt_txrx_debug("deleting mgmt txrx psoc obj, mgmt txrx ctx: %pK, psoc: %pK",
			mgmt_txrx_psoc_ctx, psoc);
	if (wlan_objmgr_psoc_component_obj_detach(psoc,
				WLAN_UMAC_COMP_MGMT_TXRX, mgmt_txrx_psoc_ctx)
			!= QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to detach mgmt txrx ctx in psoc ctx");
		return QDF_STATUS_E_FAILURE;
	}

	qdf_spinlock_destroy(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);
	qdf_mem_free(mgmt_txrx_psoc_ctx);

	mgmt_txrx_debug("mgmt txrx deletion successful");

	return QDF_STATUS_SUCCESS;
}

/**
 * wlan_mgmt_txrx_pdev_obj_create_notification() - called from objmgr when pdev
 *                                                 is created
 * @pdev: pdev context
 * @arg: argument
 *
 * This function gets called from object manager when pdev is being created and
 * creates mgmt_txrx context, mgmt desc pool.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
static QDF_STATUS wlan_mgmt_txrx_pdev_obj_create_notification(
			struct wlan_objmgr_pdev *pdev,
			void *arg)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;
	struct mgmt_txrx_stats_t *mgmt_txrx_stats;
	QDF_STATUS status;

	if (!pdev) {
		mgmt_txrx_err("pdev context passed is NULL");
		status = QDF_STATUS_E_INVAL;
		goto err_return;

	}

	mgmt_txrx_pdev_ctx = qdf_mem_malloc(sizeof(*mgmt_txrx_pdev_ctx));
	if (!mgmt_txrx_pdev_ctx) {
		status = QDF_STATUS_E_NOMEM;
		goto err_return;
	}

	mgmt_txrx_pdev_ctx->pdev = pdev;

	status = wlan_mgmt_txrx_desc_pool_init(mgmt_txrx_pdev_ctx);
	if (status != QDF_STATUS_SUCCESS) {
		mgmt_txrx_err(
			"Failed to initialize mgmt desc. pool with status: %u",
			status);
		goto err_desc_pool_init;
	}

	mgmt_txrx_stats = qdf_mem_malloc(sizeof(*mgmt_txrx_stats));
	if (!mgmt_txrx_stats) {
		status = QDF_STATUS_E_NOMEM;
		goto err_mgmt_txrx_stats;
	}
	mgmt_txrx_pdev_ctx->mgmt_txrx_stats = mgmt_txrx_stats;

	qdf_wake_lock_create(&mgmt_txrx_pdev_ctx->wakelock_tx_cmp,
			     "mgmt_txrx tx_cmp");
	qdf_runtime_lock_init(&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);

	if (wlan_objmgr_pdev_component_obj_attach(pdev,
			WLAN_UMAC_COMP_MGMT_TXRX,
			mgmt_txrx_pdev_ctx, QDF_STATUS_SUCCESS)
			!= QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to attach mgmt txrx ctx in pdev ctx");
		status = QDF_STATUS_E_FAILURE;
		goto err_pdev_attach;
	}

	mgmt_txrx_debug(
		"Mgmt txrx creation successful, mgmt txrx ctx: %pK, pdev: %pK",
		mgmt_txrx_pdev_ctx, pdev);

	return QDF_STATUS_SUCCESS;

err_pdev_attach:
	qdf_runtime_lock_deinit(&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);
	qdf_wake_lock_destroy(&mgmt_txrx_pdev_ctx->wakelock_tx_cmp);
	qdf_mem_free(mgmt_txrx_stats);
err_mgmt_txrx_stats:
	wlan_mgmt_txrx_desc_pool_deinit(mgmt_txrx_pdev_ctx);
err_desc_pool_init:
	qdf_mem_free(mgmt_txrx_pdev_ctx);
err_return:
	return status;
}

/**
 * wlan_mgmt_txrx_pdev_obj_destroy_notification() - called from objmgr when
 *                                                  pdev is destroyed
 * @pdev: pdev context
 * @arg: argument
 *
 * This function gets called from object manager when pdev is being destroyed
 * pdev deletes mgmt_txrx context, mgmt desc pool.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
static QDF_STATUS wlan_mgmt_txrx_pdev_obj_destroy_notification(
			struct wlan_objmgr_pdev *pdev,
			void *arg)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;

	if (!pdev) {
		mgmt_txrx_err("pdev context passed is NULL");
		return QDF_STATUS_E_INVAL;
	}

	/*
	 * Detach + close admission atomically w.r.t. new pool
	 * users; deinit then waits for admitted in-flight users
	 * (e.g. a firmware completion mid-callback) before the
	 * pool, its lock or this context are freed.
	 */
	mgmt_txrx_pdev_ctx = wlan_mgmt_txrx_ctx_detach(pdev);
	if (!mgmt_txrx_pdev_ctx) {
		mgmt_txrx_err("mgmt txrx context is already NULL");
		return QDF_STATUS_E_FAILURE;
	}

	mgmt_txrx_debug("deleting mgmt txrx pdev obj, mgmt txrx ctx: %pK, pdev: %pK",
			mgmt_txrx_pdev_ctx, pdev);

	wlan_mgmt_txrx_desc_pool_deinit(mgmt_txrx_pdev_ctx);
	qdf_mem_free(mgmt_txrx_pdev_ctx->mgmt_txrx_stats);
	qdf_runtime_lock_deinit(&mgmt_txrx_pdev_ctx->wakelock_tx_runtime_cmp);
	qdf_wake_lock_destroy(&mgmt_txrx_pdev_ctx->wakelock_tx_cmp);
	qdf_mem_free(mgmt_txrx_pdev_ctx);

	mgmt_txrx_debug("mgmt txrx deletion successful, pdev: %pK", pdev);

	return QDF_STATUS_SUCCESS;
}


static void mgmt_txrx_orphan_lock_init(void);

QDF_STATUS wlan_mgmt_txrx_init(void)
{
	QDF_STATUS status = QDF_STATUS_SUCCESS;

	/*
	 * One-time module-static lock initialization, before any
	 * objmgr handler registration below can create a pdev or
	 * pool. Dispatcher init calls this once, serialized;
	 * see wlan_mgmt_txrx_static_locks_init().
	 */
	wlan_mgmt_txrx_static_locks_init();
	mgmt_txrx_orphan_lock_init();

	status = wlan_objmgr_register_psoc_create_handler(
				WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_psoc_obj_create_notification,
				NULL);
	if (status != QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to register mgmt txrx psoc create handler");
		goto err_psoc_create;
	}

	status = wlan_objmgr_register_psoc_destroy_handler(
				WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_psoc_obj_destroy_notification,
				NULL);
	if (status != QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to register mgmt txrx psoc destroy handler");
		goto err_psoc_delete;
	}

	status = wlan_objmgr_register_pdev_create_handler(
				WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_pdev_obj_create_notification,
				NULL);
	if (status != QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to register mgmt txrx pdev obj create handler");
		goto err_pdev_create;
	}

	status = wlan_objmgr_register_pdev_destroy_handler(
				WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_pdev_obj_destroy_notification,
				NULL);
	if (status != QDF_STATUS_SUCCESS) {
		mgmt_txrx_err("Failed to register mgmt txrx obj destroy handler");
		goto err_pdev_delete;
	}

	mgmt_txrx_debug("Successfully registered create and destroy handlers with objmgr");
	return QDF_STATUS_SUCCESS;

err_pdev_delete:
	wlan_objmgr_unregister_pdev_create_handler(WLAN_UMAC_COMP_MGMT_TXRX,
			wlan_mgmt_txrx_pdev_obj_create_notification, NULL);
err_pdev_create:
	wlan_objmgr_unregister_psoc_destroy_handler(WLAN_UMAC_COMP_MGMT_TXRX,
			wlan_mgmt_txrx_psoc_obj_destroy_notification, NULL);
err_psoc_delete:
	wlan_objmgr_unregister_psoc_create_handler(WLAN_UMAC_COMP_MGMT_TXRX,
			wlan_mgmt_txrx_psoc_obj_create_notification, NULL);
err_psoc_create:
	return status;
}

QDF_STATUS wlan_mgmt_txrx_deinit(void)
{
	if (wlan_objmgr_unregister_psoc_create_handler(WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_psoc_obj_create_notification,
				NULL)
			!= QDF_STATUS_SUCCESS) {
		return QDF_STATUS_E_FAILURE;
	}

	if (wlan_objmgr_unregister_psoc_destroy_handler(
				WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_psoc_obj_destroy_notification,
				NULL)
			!= QDF_STATUS_SUCCESS) {
		return QDF_STATUS_E_FAILURE;
	}

	if (wlan_objmgr_unregister_pdev_create_handler(WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_pdev_obj_create_notification,
				NULL)
			!= QDF_STATUS_SUCCESS) {
		return QDF_STATUS_E_FAILURE;
	}

	if (wlan_objmgr_unregister_pdev_destroy_handler(
				WLAN_UMAC_COMP_MGMT_TXRX,
				wlan_mgmt_txrx_pdev_obj_destroy_notification,
				NULL)
			!= QDF_STATUS_SUCCESS) {
		return QDF_STATUS_E_FAILURE;
	}


	mgmt_txrx_debug("Successfully unregistered create and destroy handlers with objmgr");
	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_mgmt_frame_tx(struct wlan_objmgr_peer *peer,
					void *context,
					qdf_nbuf_t buf,
					mgmt_tx_download_comp_cb tx_comp_cb,
					mgmt_ota_comp_cb tx_ota_comp_cb,
					enum wlan_umac_comp_id comp_id,
					void *mgmt_tx_params)
{
	struct mgmt_txrx_desc_elem_t *desc;
	struct wlan_objmgr_psoc *psoc;
	struct wlan_objmgr_pdev *pdev;
	struct mgmt_txrx_priv_pdev_context *txrx_ctx;
	struct wlan_objmgr_vdev *vdev;
	uint32_t desc_id, submit_seq;
	QDF_STATUS status;

	if (!peer) {
		mgmt_txrx_err("peer passed is NULL");
		return QDF_STATUS_E_NULL_VALUE;
	}

	status = wlan_objmgr_peer_try_get_ref(peer, WLAN_MGMT_NB_ID);
	if (QDF_IS_STATUS_ERROR(status)) {
		mgmt_txrx_err("failed to get ref count for peer %pK", peer);
		return QDF_STATUS_E_NULL_VALUE;
	}

	vdev = wlan_peer_get_vdev(peer);
	if (!vdev) {
		mgmt_txrx_err("vdev unavailable for peer %pK", peer);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		return QDF_STATUS_E_NULL_VALUE;
	}

	psoc = wlan_vdev_get_psoc(vdev);
	if (!psoc) {
		mgmt_txrx_err("psoc unavailable for peer %pK vdev %pK",
				peer, vdev);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		return QDF_STATUS_E_NULL_VALUE;
	}

	pdev = wlan_vdev_get_pdev(vdev);
	if (!pdev) {
		mgmt_txrx_err("pdev unavailable for peer %pK vdev %pK",
				peer, vdev);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		return QDF_STATUS_E_NULL_VALUE;
	}

	/*
	 * Admission + lifetime reference: submission is rejected
	 * once teardown closes the pool, and the reference keeps
	 * pool/context alive until the descriptor is published
	 * ACTIVE (success) or returned (failure). After a
	 * successful send the ACTIVE descriptor itself, plus the
	 * claim-time reference of whichever path retires it,
	 * provides the lifetime guarantee.
	 */
	txrx_ctx = wlan_mgmt_txrx_ctx_get(pdev);
	if (!txrx_ctx) {
		mgmt_txrx_err("No txrx context for peer %pK pdev %pK",
				peer, pdev);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		return QDF_STATUS_E_NULL_VALUE;
	}

	/*
	 * Fields populated under the pool lock before ACTIVE,
	 * with submitting set until the send below returns.
	 * desc_id is immutable per slot and the incarnation
	 * sequence is captured under the pool lock: after the
	 * send, a firmware completion may already have retired
	 * and reallocated the slot, so desc fields must not be
	 * re-read then.
	 */
	desc = wlan_mgmt_txrx_desc_get(txrx_ctx, peer, vdev, buf,
				       tx_comp_cb, tx_ota_comp_cb, context,
				       &submit_seq);
	if (!desc) {
		wlan_mgmt_txrx_ctx_put(txrx_ctx);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		return QDF_STATUS_E_RESOURCES;
	}
	desc_id = desc->desc_id;

	if (!psoc->soc_cb.tx_ops.mgmt_txrx_tx_ops.mgmt_tx_send) {
		mgmt_txrx_err(
				"mgmt txrx txop to send mgmt frame is NULL for psoc: %pK",
				psoc);
		goto submit_failed;
	}

	/*
	 * Open the firmware-claim gate immediately before the
	 * send, verifying this incarnation is still ACTIVE and
	 * submitting. Until here a firmware claim is rejected as
	 * a duplicate/stale completion for a previous incarnation
	 * (the desc_id cannot have reached firmware yet: the sole
	 * send op is WMI-only, HTT fail-closed), so it cannot free
	 * buf/context out from under this submission. If the
	 * incarnation was nevertheless already claimed, the claim
	 * winner owns buf, context and the descriptor's peer
	 * reference: do not enter the send with freed state, do
	 * not release the peer reference, and report
	 * success-equivalent so callers (helper reservation,
	 * P2P, WMA) do not free what the winner's callback frees
	 * -- the same H8 contract as a claim during a failed send
	 * below.
	 */
	if (!wlan_mgmt_txrx_desc_mark_send_started(txrx_ctx, desc_id,
						   submit_seq)) {
		mgmt_txrx_err("desc %u claimed before send started, completion owns it",
			      desc_id);
		wlan_mgmt_txrx_ctx_put(txrx_ctx);
		return QDF_STATUS_SUCCESS;
	}

	if (psoc->soc_cb.tx_ops.mgmt_txrx_tx_ops.mgmt_tx_send(
			vdev, buf, desc_id, mgmt_tx_params)) {
		mgmt_txrx_err("Mgmt send fail for peer %pK psoc %pK pdev: %pK",
				peer, psoc, pdev);
		goto submit_failed;
	}
	/*
	 * Send returned: synthetic retirement may now claim the
	 * descriptor. Clear submitting (sequence-guarded against
	 * an already-completed/reallocated slot) while still
	 * holding the pool lifetime reference, so close-and-drain
	 * cannot pass this submission before the flag is clear.
	 * The helper path reaches this through this function.
	 */
	wlan_mgmt_txrx_desc_submitted(txrx_ctx, desc_id, submit_seq);
	wlan_mgmt_txrx_ctx_put(txrx_ctx);
	return QDF_STATUS_SUCCESS;

submit_failed:
	/*
	 * Synchronous failure, but a firmware completion may
	 * already have claimed this descriptor while the send was
	 * in flight (completion can race the send return, and a
	 * send error does not prove no completion was generated).
	 * desc_put_submitting() arbitrates atomically by state +
	 * submit_seq, with submitting still set so no synthetic
	 * claim can intervene:
	 *
	 * - true: still our ACTIVE incarnation, now retired.
	 *   Release the descriptor's peer reference and report
	 *   the error; the caller retains nbuf/context and frees
	 *   them (helper: tx_ctx + reservation; P2P/WMA: nbuf).
	 * - false: the claim winner owns nbuf, context and the
	 *   peer reference and releases them exactly once in
	 *   retire. Report success-equivalent instead: an error
	 *   would make every caller free state the winner's
	 *   callback also frees (double-free), while success is
	 *   exactly the contract those callers already handle
	 *   for a completion that raced the send return.
	 */
	if (wlan_mgmt_txrx_desc_put_submitting(txrx_ctx, desc_id,
					       submit_seq)) {
		wlan_mgmt_txrx_ctx_put(txrx_ctx);
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		return QDF_STATUS_E_FAILURE;
	}
	mgmt_txrx_err("desc %u claimed during failed submit, completion owns it",
		      desc_id);
	wlan_mgmt_txrx_ctx_put(txrx_ctx);
	return QDF_STATUS_SUCCESS;
}

struct mgmt_tx_helper_completion_ctx {
	struct wlan_objmgr_vdev *vdev;
	void *caller_context;
	mgmt_tx_download_comp_cb caller_cb;
	bool orphan_buf;
};

/*
 * Buffers retired synthetically (pdev close / vdev drain) are
 * retained here, mapped and never freed or reused. No proven
 * DMA fence exists at those points on surya: the SNOC bus ops
 * register hif_reset_soc = hif_dummy_reset_soc (a no-op;
 * hif_ahb_device_reset is not the surya path), and HTC/CE queue
 * cleanup, graceful suspend, ICNSS crash/shutdown and
 * firmware-down are likewise not proven fences. Retaining the
 * nbuf and its DMA mapping is the leak-safe option; the list
 * accumulates for the life of the module, bounded by the
 * descriptor pool size per wedged teardown cycle, and every
 * entry is logged. Orphans must not be freed or unmapped until
 * a real DMA-quiescence guarantee is established in source.
 */
static qdf_nbuf_t mgmt_txrx_orphan_nbufs;
static uint32_t mgmt_txrx_orphan_count;
static qdf_spinlock_t mgmt_txrx_orphan_lock;
static bool mgmt_txrx_orphan_lock_ready;

/* Called once from wlan_mgmt_txrx_init(); see there. */
static void mgmt_txrx_orphan_lock_init(void)
{
	if (!mgmt_txrx_orphan_lock_ready) {
		qdf_spinlock_create(&mgmt_txrx_orphan_lock);
		mgmt_txrx_orphan_lock_ready = true;
	}
}

static void mgmt_txrx_orphan_nbuf(qdf_nbuf_t buf)
{
	uint32_t count;

	if (!buf)
		return;
	/*
	 * Synthetic retirement paths are serialized by pool
	 * close-and-drain / claim arbitration per pool, but the
	 * orphan list is module-global; guard it explicitly.
	 * The lock was created at module init, before any pool
	 * existed; no lazy first-use initialization here.
	 */
	qdf_assert_always(mgmt_txrx_orphan_lock_ready);
	qdf_spin_lock_bh(&mgmt_txrx_orphan_lock);
	qdf_nbuf_set_next(buf, mgmt_txrx_orphan_nbufs);
	mgmt_txrx_orphan_nbufs = buf;
	count = ++mgmt_txrx_orphan_count;
	qdf_spin_unlock_bh(&mgmt_txrx_orphan_lock);
	mgmt_txrx_err("retaining outstanding mgmt nbuf %pK, orphans %u",
		      buf, count);
}

static QDF_STATUS mgmt_tx_helper_download_complete(void *context,
						   qdf_nbuf_t buf,
						   bool free_buf)
{
	struct mgmt_tx_helper_completion_ctx *tx_ctx = context;
	QDF_STATUS status = QDF_STATUS_SUCCESS;

	if (tx_ctx->orphan_buf) {
		/*
		 * Synthetic pdev-close retirement without a proven DMA
		 * fence: retain the buffer and mapping, notify the caller
		 * with a NULL buffer purely for accounting.
		 */
		mgmt_txrx_orphan_nbuf(buf);
		if (tx_ctx->caller_cb)
			status = tx_ctx->caller_cb(tx_ctx->caller_context,
						   NULL, true);
	} else if (tx_ctx->caller_cb) {
		status = tx_ctx->caller_cb(tx_ctx->caller_context, buf, free_buf);
	} else {
		qdf_nbuf_free(buf);
	}

	wlan_vdev_mgmt_tx_helper_tx_complete(tx_ctx->vdev);
	wlan_objmgr_vdev_release_ref(tx_ctx->vdev, WLAN_MGMT_NB_ID);
	qdf_mem_free(tx_ctx);

	return status;
}

QDF_STATUS wlan_mgmt_txrx_helper_mgmt_frame_tx(
		struct wlan_objmgr_vdev *vdev, void *context, qdf_nbuf_t buf,
		mgmt_tx_download_comp_cb tx_comp_cb,
		enum wlan_umac_comp_id comp_id, void *mgmt_tx_params)
{
	struct mgmt_tx_helper_completion_ctx *tx_ctx;
	struct wlan_objmgr_psoc *psoc;
	struct wlan_objmgr_peer *peer;
	struct wlan_objmgr_pdev *pdev;
	QDF_STATUS status;

	if (!vdev || !buf || !wlan_vdev_is_mgmt_tx_helper(vdev))
		return QDF_STATUS_E_INVAL;

	status = wlan_objmgr_vdev_try_get_ref(vdev, WLAN_MGMT_NB_ID);
	if (QDF_IS_STATUS_ERROR(status))
		return status;

	status = wlan_vdev_mgmt_tx_helper_tx_begin(vdev);
	if (QDF_IS_STATUS_ERROR(status)) {
		wlan_objmgr_vdev_release_ref(vdev, WLAN_MGMT_NB_ID);
		return status;
	}

	psoc = wlan_vdev_get_psoc(vdev);
	pdev = wlan_vdev_get_pdev(vdev);
	if (!psoc || !pdev) {
		status = QDF_STATUS_E_INVAL;
		goto fail_tx_reservation;
	}

	peer = wlan_objmgr_get_peer_by_mac(psoc,
					   wlan_vdev_mlme_get_macaddr(vdev),
					   WLAN_MGMT_NB_ID);
	if (!peer || wlan_peer_get_vdev(peer) != vdev) {
		if (peer)
			wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		status = QDF_STATUS_E_FAILURE;
		goto fail_tx_reservation;
	}

	tx_ctx = qdf_mem_malloc(sizeof(*tx_ctx));
	if (!tx_ctx) {
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
		status = QDF_STATUS_E_NOMEM;
		goto fail_tx_reservation;
	}

	tx_ctx->vdev = vdev;
	tx_ctx->caller_context = context;
	tx_ctx->caller_cb = tx_comp_cb;
	tx_ctx->orphan_buf = false;

	status = wlan_mgmt_txrx_mgmt_frame_tx(peer, tx_ctx, buf,
					      mgmt_tx_helper_download_complete,
					      NULL, comp_id, mgmt_tx_params);
	wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
	if (QDF_IS_STATUS_ERROR(status)) {
		qdf_mem_free(tx_ctx);
		goto fail_tx_reservation;
	}

	return QDF_STATUS_SUCCESS;

fail_tx_reservation:
	wlan_vdev_mgmt_tx_helper_tx_complete(vdev);
	wlan_objmgr_vdev_release_ref(vdev, WLAN_MGMT_NB_ID);
	return status;
}

QDF_STATUS wlan_mgmt_txrx_beacon_frame_tx(struct wlan_objmgr_peer *peer,
					  qdf_nbuf_t buf,
					  enum wlan_umac_comp_id comp_id)
{
	struct wlan_objmgr_vdev *vdev;
	struct wlan_objmgr_psoc *psoc;

	vdev = wlan_peer_get_vdev(peer);
	if (!vdev) {
		mgmt_txrx_err("vdev unavailable for peer %pK", peer);
		return QDF_STATUS_E_NULL_VALUE;
	}

	psoc = wlan_vdev_get_psoc(vdev);
	if (!psoc) {
		mgmt_txrx_err("psoc unavailable for peer %pK", peer);
		return QDF_STATUS_E_NULL_VALUE;
	}

	if (!psoc->soc_cb.tx_ops.mgmt_txrx_tx_ops.beacon_send) {
		mgmt_txrx_err("mgmt txrx tx op to send beacon frame is NULL for psoc: %pK",
				psoc);
		return QDF_STATUS_E_FAILURE;
	}

	if (psoc->soc_cb.tx_ops.mgmt_txrx_tx_ops.beacon_send(vdev, buf)) {
		mgmt_txrx_err("Beacon send fail for peer %pK psoc %pK",
				peer, psoc);
		return QDF_STATUS_E_FAILURE;
	}
	return QDF_STATUS_SUCCESS;
}

#ifdef WLAN_SUPPORT_FILS
QDF_STATUS
wlan_mgmt_txrx_fd_action_frame_tx(struct wlan_objmgr_vdev *vdev,
				  qdf_nbuf_t buf,
				  enum wlan_umac_comp_id comp_id)
{
	struct wlan_objmgr_psoc *psoc;
	uint32_t vdev_id;

	if (!vdev) {
		mgmt_txrx_err("Invalid vdev");
		return QDF_STATUS_E_NULL_VALUE;
	}
	vdev_id = wlan_vdev_get_id(vdev);
	psoc = wlan_vdev_get_psoc(vdev);
	if (!psoc) {
		mgmt_txrx_err("psoc unavailable for vdev %d", vdev_id);
		return QDF_STATUS_E_NULL_VALUE;
	}

	if (!psoc->soc_cb.tx_ops.mgmt_txrx_tx_ops.fd_action_frame_send) {
		mgmt_txrx_err("mgmt txrx txop to send fd action frame is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	if (psoc->soc_cb.tx_ops.mgmt_txrx_tx_ops.fd_action_frame_send(
			vdev, buf)) {
		mgmt_txrx_err("FD send fail for vdev %d", vdev_id);
		return QDF_STATUS_E_FAILURE;
	}

	return QDF_STATUS_SUCCESS;
}
#endif /* WLAN_SUPPORT_FILS */

/**
 * wlan_mgmt_txrx_create_rx_handler() - creates rx handler node for umac comp.
 * @mgmt_txrx_psoc_ctx: mgmt txrx context
 * @mgmt_rx_cb: mgmt rx callback to be registered
 * @comp_id: umac component id
 * @frm_type: mgmt. frame for which cb to be registered.
 *
 * This function creates rx handler node for frame type and
 * umac component passed in the func.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
static QDF_STATUS wlan_mgmt_txrx_create_rx_handler(
				struct mgmt_txrx_priv_psoc_context *mgmt_txrx_psoc_ctx,
				mgmt_frame_rx_callback mgmt_rx_cb,
				enum wlan_umac_comp_id comp_id,
				enum mgmt_frame_type frm_type)
{
	struct mgmt_rx_handler *rx_handler;

	if (frm_type < 0 || frm_type >= MGMT_MAX_FRAME_TYPE)
		return QDF_STATUS_E_INVAL;

	rx_handler = qdf_mem_malloc(sizeof(*rx_handler));
	if (!rx_handler)
		return QDF_STATUS_E_NOMEM;

	rx_handler->comp_id = comp_id;
	rx_handler->rx_cb = mgmt_rx_cb;

	qdf_spin_lock_bh(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);
	rx_handler->next = mgmt_txrx_psoc_ctx->mgmt_rx_comp_cb[frm_type];
	mgmt_txrx_psoc_ctx->mgmt_rx_comp_cb[frm_type] = rx_handler;
	qdf_spin_unlock_bh(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);

	mgmt_txrx_debug("Callback registered for comp_id: %d, frm_type: %d",
			comp_id, frm_type);
	return QDF_STATUS_SUCCESS;
}

/**
 * wlan_mgmt_txrx_delete_rx_handler() - deletes rx handler node for umac comp.
 * @mgmt_txrx_psoc_ctx: mgmt txrx context
 * @mgmt_rx_cb: mgmt rx callback to be deregistered
 * @comp_id: umac component id
 * @frm_type: mgmt. frame for which cb to be registered.
 *
 * This function deletes rx handler node for frame type and
 * umac component passed in the func.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
static QDF_STATUS wlan_mgmt_txrx_delete_rx_handler(
		struct mgmt_txrx_priv_psoc_context *mgmt_txrx_psoc_ctx,
		mgmt_frame_rx_callback mgmt_rx_cb,
		enum wlan_umac_comp_id comp_id,
		enum mgmt_frame_type frm_type)
{
	struct mgmt_rx_handler *rx_handler = NULL, *rx_handler_prev = NULL;
	bool delete = false;

	if (frm_type < 0 || frm_type >= MGMT_MAX_FRAME_TYPE)
		return QDF_STATUS_E_INVAL;

	qdf_spin_lock_bh(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);
	rx_handler = mgmt_txrx_psoc_ctx->mgmt_rx_comp_cb[frm_type];
	while (rx_handler) {
		if (rx_handler->comp_id == comp_id &&
				rx_handler->rx_cb == mgmt_rx_cb) {
			if (rx_handler_prev)
				rx_handler_prev->next =
					rx_handler->next;
			else
				mgmt_txrx_psoc_ctx->mgmt_rx_comp_cb[frm_type] =
					rx_handler->next;

			qdf_mem_free(rx_handler);
			delete = true;
			break;
		}

		rx_handler_prev = rx_handler;
		rx_handler = rx_handler->next;
	}
	qdf_spin_unlock_bh(&mgmt_txrx_psoc_ctx->mgmt_txrx_psoc_ctx_lock);

	if (!delete) {
		mgmt_txrx_err("No callback registered for comp_id: %d, frm_type: %d",
				comp_id, frm_type);
		return QDF_STATUS_E_FAILURE;
	}

	mgmt_txrx_debug("Callback deregistered for comp_id: %d, frm_type: %d",
			comp_id, frm_type);
	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_register_rx_cb(
			struct wlan_objmgr_psoc *psoc,
			enum wlan_umac_comp_id comp_id,
			struct mgmt_txrx_mgmt_frame_cb_info *frm_cb_info,
			uint8_t num_entries)
{
	struct mgmt_txrx_priv_psoc_context *mgmt_txrx_psoc_ctx;
	QDF_STATUS status;
	uint8_t i, j;

	if (!psoc) {
		mgmt_txrx_err("psoc context is NULL");
		return QDF_STATUS_E_INVAL;
	}

	if (comp_id >= WLAN_UMAC_MAX_COMPONENTS) {
		mgmt_txrx_err("Invalid component id %d passed", comp_id);
		return QDF_STATUS_E_INVAL;
	}

	if (!num_entries || num_entries >= MGMT_MAX_FRAME_TYPE) {
		mgmt_txrx_err("Invalid value for num_entries: %d passed",
				num_entries);
		return QDF_STATUS_E_INVAL;
	}

	if (!frm_cb_info) {
		mgmt_txrx_err("frame cb info pointer is NULL");
		return QDF_STATUS_E_INVAL;
	}

	mgmt_txrx_psoc_ctx = (struct mgmt_txrx_priv_psoc_context *)
			wlan_objmgr_psoc_get_comp_private_obj(psoc,
				WLAN_UMAC_COMP_MGMT_TXRX);
	if (!mgmt_txrx_psoc_ctx) {
		mgmt_txrx_err("mgmt txrx context is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	/* Validate all frame types before registering any. */
	for (i = 0; i < num_entries; i++) {
		if (frm_cb_info[i].frm_type < 0 ||
		    frm_cb_info[i].frm_type >= MGMT_MAX_FRAME_TYPE) {
			mgmt_txrx_err("Invalid frm_type: %d passed",
				      frm_cb_info[i].frm_type);
			return QDF_STATUS_E_INVAL;
		}
	}

	for (i = 0; i < num_entries; i++) {
		status = wlan_mgmt_txrx_create_rx_handler(mgmt_txrx_psoc_ctx,
				frm_cb_info[i].mgmt_rx_cb, comp_id,
				frm_cb_info[i].frm_type);
		if (status != QDF_STATUS_SUCCESS) {
			for (j = 0; j < i; j++) {
				wlan_mgmt_txrx_delete_rx_handler(
					mgmt_txrx_psoc_ctx,
					frm_cb_info[j].mgmt_rx_cb,
					comp_id, frm_cb_info[j].frm_type);
			}
			return status;
		}
	}

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_deregister_rx_cb(
			struct wlan_objmgr_psoc *psoc,
			enum wlan_umac_comp_id comp_id,
			struct mgmt_txrx_mgmt_frame_cb_info *frm_cb_info,
			uint8_t num_entries)
{
	struct mgmt_txrx_priv_psoc_context *mgmt_txrx_psoc_ctx;
	uint8_t i;

	if (!psoc) {
		mgmt_txrx_err("psoc context is NULL");
		return QDF_STATUS_E_INVAL;
	}

	if (comp_id >= WLAN_UMAC_MAX_COMPONENTS) {
		mgmt_txrx_err("Invalid component id %d passed", comp_id);
		return QDF_STATUS_E_INVAL;
	}

	if (!num_entries || num_entries >= MGMT_MAX_FRAME_TYPE) {
		mgmt_txrx_err("Invalid value for num_entries: %d passed",
				num_entries);
		return QDF_STATUS_E_INVAL;
	}

	if (!frm_cb_info) {
		mgmt_txrx_err("frame cb info pointer is NULL");
		return QDF_STATUS_E_INVAL;
	}

	mgmt_txrx_psoc_ctx = (struct mgmt_txrx_priv_psoc_context *)
			wlan_objmgr_psoc_get_comp_private_obj(psoc,
				WLAN_UMAC_COMP_MGMT_TXRX);
	if (!mgmt_txrx_psoc_ctx) {
		mgmt_txrx_err("mgmt txrx context is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	for (i = 0; i < num_entries; i++) {
		if (frm_cb_info[i].frm_type < 0 ||
		    frm_cb_info[i].frm_type >= MGMT_MAX_FRAME_TYPE) {
			mgmt_txrx_err("Invalid frm_type: %d passed",
				      frm_cb_info[i].frm_type);
			return QDF_STATUS_E_INVAL;
		}
	}

	for (i = 0; i < num_entries; i++) {
		wlan_mgmt_txrx_delete_rx_handler(mgmt_txrx_psoc_ctx,
				frm_cb_info[i].mgmt_rx_cb, comp_id,
				frm_cb_info[i].frm_type);
	}

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_psoc_open(struct wlan_objmgr_psoc *psoc)
{
	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_psoc_close(struct wlan_objmgr_psoc *psoc)
{
	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_pdev_open(struct wlan_objmgr_pdev *pdev)
{
	/*
	 * Re-admit pool users after a pdev close. Pdev close
	 * drained all in-flight users before returning, so no
	 * stale completion can still be running against the
	 * reopened pool; synthetically retired descriptor IDs
	 * stay quarantined. Propagate a refused reopen (teardown
	 * still in progress / no context): the dispatcher caller
	 * unwinds the other components on failure and does not
	 * call pdev_close for this component, leaving the pool
	 * closed for a later retry instead of silently wedged.
	 */
	return wlan_mgmt_txrx_pool_reopen_pdev(pdev);
}

QDF_STATUS wlan_mgmt_txrx_pdev_close(struct wlan_objmgr_pdev *pdev)
{
	struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;
	uint32_t index;

	if (!pdev) {
		mgmt_txrx_err("pdev context is NULL");
		return QDF_STATUS_E_INVAL;
	}

	/*
	 * Close admission and wait for every in-flight user
	 * (firmware completion mid-callback, submission,
	 * accessor) to finish. Afterwards no other path can claim
	 * or touch a descriptor, and late firmware completions
	 * are rejected at admission before they can unmap.
	 */
	mgmt_txrx_pdev_ctx = wlan_mgmt_txrx_pool_close_and_drain_pdev(pdev);
	if (!mgmt_txrx_pdev_ctx) {
		mgmt_txrx_err("mgmt txrx context is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	for (index = 0; index < MGMT_DESC_POOL_MAX; index++) {
		struct mgmt_txrx_completion_snapshot snapshot;
		bool is_helper;

		if (QDF_IS_STATUS_ERROR(wlan_mgmt_txrx_desc_claim_closed(
					mgmt_txrx_pdev_ctx, index, &snapshot)))
			continue;

		mgmt_txrx_err("synthetic retirement desc %d at pdev close",
			      index);
		wlan_mgmt_txrx_desc_quarantine(mgmt_txrx_pdev_ctx, index);
		/*
		 * Helper descriptors are identified by their exact
		 * download callback, avoiding any dereference of
		 * the snapshot peer's vdev during teardown.
		 */
		is_helper = snapshot.tx_dwnld_cmpl_cb ==
				mgmt_tx_helper_download_complete;
		snapshot.orphan_buf = true;

		/*
		 * No proven DMA fence exists at this point (see
		 * mgmt_txrx_orphan_nbuf): do not unmap and do not
		 * free. Helper descriptors retire through the
		 * canonical callback so reservation/vdev
		 * ref/accounting release exactly once, with the
		 * caller notified (NULL, true) for accounting
		 * only; the orphan flag is set only by the claim
		 * winner, so context access is exclusive.
		 * Non-helper callbacks are not invoked with an
		 * orphaned buffer they might free; their buffer
		 * is retained and peer reference released here.
		 */
		if (is_helper) {
			struct mgmt_tx_helper_completion_ctx *tx_ctx =
				snapshot.context;

			if (tx_ctx)
				tx_ctx->orphan_buf = true;
			tgt_mgmt_txrx_retire_claimed_completion(pdev, index,
					QDF_STATUS_E_FAILURE, NULL, &snapshot);
		} else {
			mgmt_txrx_orphan_nbuf(snapshot.nbuf);
			if (snapshot.peer)
				wlan_objmgr_peer_release_ref(snapshot.peer,
					WLAN_MGMT_NB_ID);
			wlan_mgmt_txrx_desc_put(mgmt_txrx_pdev_ctx, index);
		}
	}

	/*
	 * Drain + synthetic retirement finished: a later pdev
	 * open may now reopen admission. Until this point reopen
	 * is refused, so no new user can race the loop above.
	 * Drop the fetch reference last: it kept the context
	 * alive against a concurrent detach+deinit throughout.
	 */
	wlan_mgmt_txrx_pool_close_complete(mgmt_txrx_pdev_ctx);
	wlan_mgmt_txrx_ctx_fetch_put(mgmt_txrx_pdev_ctx);
	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mgmt_txrx_vdev_drain(struct wlan_objmgr_vdev *vdev,
				mgmt_frame_fill_peer_cb mgmt_fill_peer_cb,
				void *status)
{
	struct wlan_objmgr_pdev *pdev;
	int i;

	if (!vdev) {
		mgmt_txrx_err("vdev context is NULL");
		return QDF_STATUS_E_INVAL;
	}

	pdev = wlan_vdev_get_pdev(vdev);
	if (!pdev) {
		mgmt_txrx_err("pdev context is NULL");
		return QDF_STATUS_E_INVAL;
	}

	/*
	 * No in-tree caller exists today. This is synthetic
	 * retirement for target-down without completions, not an
	 * ordinary-shutdown path: drained buffers are orphaned
	 * and descriptor IDs permanently quarantined because
	 * vdev stop is not a proven DMA fence.
	 *
	 * Vdev identity is matched atomically inside the claim
	 * against the descriptor's stored vdev pointer/id under
	 * the pool lock; the stored peer is never dereferenced
	 * before the claim, so a concurrent firmware completion
	 * releasing the peer reference cannot race the match.
	 * Each iteration takes its own admission/lifetime
	 * reference, transferred to the snapshot and released by
	 * retire (or released here on claim failure).
	 */
	for (i = 0; i < MGMT_DESC_POOL_MAX; i++) {
		struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx;
		struct mgmt_txrx_completion_snapshot snapshot;

		mgmt_txrx_pdev_ctx = wlan_mgmt_txrx_ctx_get(pdev);
		if (!mgmt_txrx_pdev_ctx)
			return QDF_STATUS_E_FAILURE;
		if (QDF_IS_STATUS_ERROR(wlan_mgmt_txrx_desc_claim_vdev(
					mgmt_txrx_pdev_ctx, i, vdev,
					&snapshot))) {
			wlan_mgmt_txrx_ctx_put(mgmt_txrx_pdev_ctx);
			continue;
		}
		mgmt_txrx_err("synthetic retirement desc %d at vdev drain",
			      i);
		wlan_mgmt_txrx_desc_quarantine(mgmt_txrx_pdev_ctx, i);
		snapshot.orphan_buf = true;
		if (snapshot.tx_dwnld_cmpl_cb ==
				mgmt_tx_helper_download_complete &&
		    snapshot.context)
			((struct mgmt_tx_helper_completion_ctx *)
			 snapshot.context)->orphan_buf = true;
		if (mgmt_fill_peer_cb)
			mgmt_fill_peer_cb(snapshot.peer, snapshot.nbuf);
		if (snapshot.tx_dwnld_cmpl_cb ==
				mgmt_tx_helper_download_complete) {
			tgt_mgmt_txrx_retire_claimed_completion(pdev, i, 0,
							status, &snapshot);
		} else {
			/*
			 * Generic callbacks must not receive an
			 * orphaned buffer they might free/unmap
			 * without a DMA fence; retain it and
			 * release accounting here instead.
			 */
			mgmt_txrx_orphan_nbuf(snapshot.nbuf);
			if (snapshot.peer)
				wlan_objmgr_peer_release_ref(snapshot.peer,
					WLAN_MGMT_NB_ID);
			wlan_mgmt_txrx_desc_put(mgmt_txrx_pdev_ctx, i);
			wlan_mgmt_txrx_ctx_put(mgmt_txrx_pdev_ctx);
		}
	}

	return QDF_STATUS_SUCCESS;
}
