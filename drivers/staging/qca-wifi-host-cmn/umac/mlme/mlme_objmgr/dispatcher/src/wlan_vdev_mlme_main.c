/*
 * Copyright (c) 2018-2020 The Linux Foundation. All rights reserved.
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * DOC: Implements MLME component object creation/initialization/destroy
 */

#include <wlan_objmgr_cmn.h>
#include <wlan_objmgr_global_obj.h>
#include <wlan_objmgr_vdev_obj.h>
#include <wlan_mlme_dbg.h>
#include <include/wlan_mlme_cmn.h>
#include <include/wlan_vdev_mlme.h>
#include <include/wlan_pdev_mlme.h>
#include <vdev_mgr/core/src/vdev_mlme_sm.h>
#include <wlan_pdev_mlme_api.h>
#include <wlan_vdev_mlme_api.h>
#include <wlan_serialization_api.h>
#include <wlan_utility.h>
#include <cdp_txrx_cmn.h>
#include <wlan_lmac_if_def.h>
#include <target_if_vdev_mgr_tx_ops.h>

static QDF_STATUS mlme_mgmt_tx_helper_state_init(
				struct vdev_mlme_obj *vdev_mlme)
{
	QDF_STATUS status;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev_mlme->vdev))
		return QDF_STATUS_SUCCESS;

	qdf_spinlock_create(&vdev_mlme->mgmt_tx_helper_lock);

	status = qdf_event_create(&vdev_mlme->mgmt_tx_helper_idle);
	if (QDF_IS_STATUS_ERROR(status))
		goto destroy_lock;

	status = qdf_event_create(&vdev_mlme->mgmt_tx_helper_ready);
	if (QDF_IS_STATUS_ERROR(status))
		goto destroy_idle;

	status = qdf_event_create(&vdev_mlme->mgmt_tx_helper_stopped);
	if (QDF_IS_STATUS_ERROR(status))
		goto destroy_ready;

	qdf_atomic_init(&vdev_mlme->mgmt_tx_helper_inflight);
	qdf_atomic_set(&vdev_mlme->mgmt_tx_helper_inflight, 0);
	vdev_mlme->mgmt_tx_helper_closing = false;
	vdev_mlme->mgmt_tx_helper_ready_flag = false;
	vdev_mlme->mgmt_tx_helper_initialized = true;
	qdf_event_set(&vdev_mlme->mgmt_tx_helper_idle);
	qdf_event_set(&vdev_mlme->mgmt_tx_helper_stopped);

	return QDF_STATUS_SUCCESS;

destroy_ready:
	qdf_event_destroy(&vdev_mlme->mgmt_tx_helper_ready);
destroy_idle:
	qdf_event_destroy(&vdev_mlme->mgmt_tx_helper_idle);
destroy_lock:
	qdf_spinlock_destroy(&vdev_mlme->mgmt_tx_helper_lock);
	return status;
}

static void mlme_mgmt_tx_helper_state_deinit(
				struct vdev_mlme_obj *vdev_mlme)
{
	if (!vdev_mlme->mgmt_tx_helper_initialized)
		return;

	qdf_event_destroy(&vdev_mlme->mgmt_tx_helper_stopped);
	qdf_event_destroy(&vdev_mlme->mgmt_tx_helper_ready);
	qdf_event_destroy(&vdev_mlme->mgmt_tx_helper_idle);
	qdf_spinlock_destroy(&vdev_mlme->mgmt_tx_helper_lock);
	vdev_mlme->mgmt_tx_helper_initialized = false;
}

QDF_STATUS wlan_vdev_mgmt_tx_helper_tx_begin(struct wlan_objmgr_vdev *vdev)
{
	struct vdev_mlme_obj *vdev_mlme;
	QDF_STATUS status = QDF_STATUS_SUCCESS;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return QDF_STATUS_E_INVAL;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return QDF_STATUS_E_FAILURE;

	/*
	 * Admission predicate under the helper lock: ready is set
	 * only by mark_ready() and cleared by close_admission()/
	 * mark_stopped()/start_and_wait(), all under the same lock.
	 * Checking mlme_state outside the lock raced a generic
	 * DOWN: state could pass, DOWN+close could run, and the
	 * increment below would still admit TX to a stopping
	 * helper. The state check is kept as a belt-and-braces
	 * predicate inside the lock.
	 */
	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	if (!vdev_mlme->mgmt_tx_helper_ready_flag ||
	    vdev->vdev_mlme.mlme_state != WLAN_VDEV_S_START ||
	    vdev->vdev_mlme.mlme_substate !=
					WLAN_VDEV_SS_START_CONN_PROGRESS) {
		qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);
		return QDF_STATUS_E_BUSY;
	}
	if (vdev_mlme->mgmt_tx_helper_closing) {
		status = QDF_STATUS_E_CANCELED;
	} else {
		if (!qdf_atomic_read(&vdev_mlme->mgmt_tx_helper_inflight))
			qdf_event_reset(&vdev_mlme->mgmt_tx_helper_idle);
		qdf_atomic_inc(&vdev_mlme->mgmt_tx_helper_inflight);
	}
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);

	return status;
}

bool wlan_vdev_mgmt_tx_helper_is_ready(struct wlan_objmgr_vdev *vdev)
{
	struct vdev_mlme_obj *vdev_mlme;
	bool ready;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return false;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return false;

	/*
	 * Same admission predicate as tx_begin(): parked in
	 * START/CONN_PROGRESS and not closing. A helper driven out
	 * of that state by a generic restart/disconnect/DOWN must
	 * not be reported ready, or HDD would keep submitting to a
	 * dead helper and never recreate it.
	 */
	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	ready = vdev_mlme->mgmt_tx_helper_ready_flag &&
		!vdev_mlme->mgmt_tx_helper_closing &&
		vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_START &&
		vdev->vdev_mlme.mlme_substate ==
				WLAN_VDEV_SS_START_CONN_PROGRESS;
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);

	return ready;
}

void wlan_vdev_mgmt_tx_helper_tx_complete(struct wlan_objmgr_vdev *vdev)
{
	struct vdev_mlme_obj *vdev_mlme;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return;

	/*
	 * Serialize the zero transition with TX admission. Otherwise a new TX
	 * could reset the idle event between dec-to-zero and event_set().
	 * Decrement only if positive (tx_begin() increments under the same
	 * lock, so the read/dec pair is serialized): a duplicate
	 * completion must not drive the count negative, or a later
	 * close_and_wait() would see a non-positive count and signal
	 * idle while a real submission is still outstanding.
	 */
	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	if (qdf_atomic_read(&vdev_mlme->mgmt_tx_helper_inflight) > 0) {
		if (qdf_atomic_dec_and_test(
				&vdev_mlme->mgmt_tx_helper_inflight))
			qdf_event_set(&vdev_mlme->mgmt_tx_helper_idle);
	} else {
		mlme_err("mgmt tx helper duplicate completion vdev %u",
			 wlan_vdev_get_id(vdev));
	}
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);
}

void wlan_vdev_mgmt_tx_helper_mark_ready(struct wlan_objmgr_vdev *vdev)
{
	struct vdev_mlme_obj *vdev_mlme;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return;
	/*
	 * Set ready and signal under the lock so start_and_wait()'s
	 * reset-under-lock cannot lose this wakeup or resurrect a
	 * stale ready after close_admission().
	 */
	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	if (!vdev_mlme->mgmt_tx_helper_closing)
		vdev_mlme->mgmt_tx_helper_ready_flag = true;
	qdf_event_set(&vdev_mlme->mgmt_tx_helper_ready);
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);
}

void wlan_vdev_mgmt_tx_helper_mark_stopped(struct wlan_objmgr_vdev *vdev)
{
	struct vdev_mlme_obj *vdev_mlme;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return;

	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	vdev_mlme->mgmt_tx_helper_ready_flag = false;
	qdf_event_set(&vdev_mlme->mgmt_tx_helper_ready);
	qdf_event_set(&vdev_mlme->mgmt_tx_helper_stopped);
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);
}

QDF_STATUS wlan_vdev_mgmt_tx_helper_start_and_wait(
		struct wlan_objmgr_vdev *vdev, const struct wlan_channel *channel,
		uint32_t timeout_ms)
{
	struct vdev_mlme_obj *vdev_mlme;
	QDF_STATUS status;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return QDF_STATUS_E_INVAL;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return QDF_STATUS_E_FAILURE;

	if (vdev->vdev_mlme.mlme_state != WLAN_VDEV_S_INIT)
		return QDF_STATUS_E_BUSY;

	if (!channel || !channel->ch_freq || !vdev->vdev_mlme.des_chan ||
	    !vdev->vdev_mlme.bss_chan)
		return QDF_STATUS_E_INVAL;

	wlan_vdev_obj_lock(vdev);
	qdf_mem_copy(vdev->vdev_mlme.des_chan, channel,
		     sizeof(struct wlan_channel));
	wlan_vdev_obj_unlock(vdev);

	/*
	 * The helper bypasses LIM pre-vdev-start, so nothing sets
	 * mgmt.generic.phy_mode and VDEV_START would encode
	 * phy_mode 0 (WMI_HOST_MODE_11A) on every band -- a
	 * wrong-band mode on 2.4 GHz. The helper always starts
	 * 20 MHz (see HDD ensure), so encode HT20 for the band:
	 * WMI_HOST_MODE_11NG_HT20 (5) below 3 GHz,
	 * WMI_HOST_MODE_11NA_HT20 (4) otherwise. Values are the
	 * FW phymode encoding stored by lim_set_ch_phy_mode()
	 * via wma_host_to_fw_phymode().
	 */
	vdev_mlme->mgmt.generic.phy_mode =
		channel->ch_freq < 3000 ? 5 : 4;
	vdev->vdev_mlme.des_chan->ch_phymode =
		channel->ch_freq < 3000 ? WLAN_PHYMODE_11NG_HT20 :
					  WLAN_PHYMODE_11NA_HT20;

	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	if (vdev_mlme->mgmt_tx_helper_closing) {
		qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);
		return QDF_STATUS_E_CANCELED;
	}
	vdev_mlme->mgmt_tx_helper_ready_flag = false;
	qdf_event_reset(&vdev_mlme->mgmt_tx_helper_ready);
	qdf_event_reset(&vdev_mlme->mgmt_tx_helper_stopped);
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);

	status = wlan_vdev_mlme_sm_deliver_evt(vdev, WLAN_VDEV_SM_EV_START,
					       0, NULL);
	if (QDF_IS_STATUS_ERROR(status))
		return status;

	status = qdf_wait_for_event_completion(&vdev_mlme->mgmt_tx_helper_ready,
					       timeout_ms);
	if (QDF_IS_STATUS_ERROR(status))
		return status;

	if (vdev->vdev_mlme.mlme_state != WLAN_VDEV_S_START ||
	    vdev->vdev_mlme.mlme_substate !=
					WLAN_VDEV_SS_START_CONN_PROGRESS)
		return QDF_STATUS_E_FAILURE;

	return QDF_STATUS_SUCCESS;
}

/*
 * Reset the stopped event under the helper lock, serializing
 * against mark_stopped()'s set-under-lock: a stop completing
 * concurrently either signals after this reset (wait returns) or
 * already transitioned to INIT (callers re-check INIT after the
 * reset), so no wakeup is lost and no stale signal is consumed.
 */
static void mlme_mgmt_tx_helper_reset_stopped(
					struct vdev_mlme_obj *vdev_mlme)
{
	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	qdf_event_reset(&vdev_mlme->mgmt_tx_helper_stopped);
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);
}

QDF_STATUS wlan_vdev_mgmt_tx_helper_stop_and_wait(
		struct wlan_objmgr_vdev *vdev, uint32_t tx_timeout_ms,
		uint32_t stop_timeout_ms)
{
	struct vdev_mlme_obj *vdev_mlme;
	QDF_STATUS status;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return QDF_STATUS_E_INVAL;

	status = wlan_vdev_mgmt_tx_helper_close_and_wait(vdev, tx_timeout_ms);
	if (QDF_IS_STATUS_ERROR(status))
		return status;

	if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT)
		return QDF_STATUS_SUCCESS;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return QDF_STATUS_E_FAILURE;

	if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_START &&
	    vdev->vdev_mlme.mlme_substate ==
					WLAN_VDEV_SS_START_START_PROGRESS) {
		/*
		 * START may still be outstanding after start_and_wait() times out.
		 * Defer STOP until its response arrives; the START disconnection
		 * substate handles both START_RESP and START_REQ_FAIL.
		 */
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		status = wlan_vdev_mlme_sm_deliver_evt(
				vdev, WLAN_VDEV_SM_EV_DOWN, 0, NULL);
		if (QDF_IS_STATUS_ERROR(status))
			return status;
	} else if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_START &&
		   vdev->vdev_mlme.mlme_substate ==
					WLAN_VDEV_SS_START_CONN_PROGRESS) {
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		status = wlan_vdev_mlme_sm_deliver_evt(
				vdev, WLAN_VDEV_SM_EV_CONNECTION_FAIL, 0, NULL);
		if (QDF_IS_STATUS_ERROR(status))
			return status;
	} else if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_START &&
		   vdev->vdev_mlme.mlme_substate ==
				WLAN_VDEV_SS_START_DISCONN_PROGRESS) {
		/*
		 * Teardown is already in progress (a previous stop wait
		 * timed out, or DOWN was delivered while START was
		 * outstanding). START_RESP/START_REQ_FAIL in this
		 * substate drives STOP/DOWN to INIT and signals stopped;
		 * just wait for it instead of failing with E_BUSY, which
		 * would strand every teardown retry. Reset first to drop
		 * a stale stopped signal, then re-check INIT in case the
		 * transition raced the reset.
		 */
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT)
			return QDF_STATUS_SUCCESS;
	} else if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_STOP) {
		/* Ignore the initially-signaled/stale stopped event. */
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT)
			return QDF_STATUS_SUCCESS;
	} else if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_START &&
		   vdev->vdev_mlme.mlme_substate ==
				WLAN_VDEV_SS_START_RESTART_PROGRESS) {
		/*
		 * A generic restart reached the helper (its restart op
		 * refuses and delivers RESTART_REQ_FAIL, but a restart
		 * response may also be outstanding). DOWN moves
		 * RESTART_PROGRESS to DISCONN_PROGRESS; the pending
		 * RESTART_RESP/RESTART_REQ_FAIL then drives SUSPEND.
		 * If that already happened synchronously, drive the
		 * SUSPEND exit now (as in the SUSPEND branch below)
		 * instead of waiting out the stop timeout first;
		 * otherwise wait for INIT and let the caller's
		 * bounded retry take the SUSPEND branch. Never
		 * strand with E_BUSY.
		 */
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		status = wlan_vdev_mlme_sm_deliver_evt(
				vdev, WLAN_VDEV_SM_EV_DOWN, 0, NULL);
		if (QDF_IS_STATUS_ERROR(status))
			return status;
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_SUSPEND) {
			status = wlan_vdev_mlme_sm_deliver_evt(
					vdev, WLAN_VDEV_SM_EV_DOWN, 0, NULL);
			if (QDF_IS_STATUS_ERROR(status))
				return status;
			if (vdev->vdev_mlme.mlme_state ==
			    WLAN_VDEV_S_SUSPEND) {
				status = wlan_vdev_mlme_sm_deliver_evt(
						vdev, WLAN_VDEV_SM_EV_DOWN,
						0, NULL);
				if (QDF_IS_STATUS_ERROR(status))
					return status;
			}
		}
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT)
			return QDF_STATUS_SUCCESS;
	} else if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_SUSPEND) {
		/*
		 * SUSPEND (restart refused/failed, or DOWN from UP):
		 * DOWN transitions to SUSPEND_DOWN and the helper
		 * disconnect op completes immediately, driving
		 * STOP -> FW STOP -> INIT. From the SUSPEND_RESTART /
		 * HOST_RESTART / CSA substates DOWN only transitions
		 * to SUSPEND_DOWN without delivering the event, so
		 * deliver DOWN again if still suspended; the second
		 * delivery runs the disconnect. Bounded: at most two
		 * deliveries, then wait.
		 */
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		status = wlan_vdev_mlme_sm_deliver_evt(
				vdev, WLAN_VDEV_SM_EV_DOWN, 0, NULL);
		if (QDF_IS_STATUS_ERROR(status))
			return status;
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_SUSPEND) {
			status = wlan_vdev_mlme_sm_deliver_evt(
					vdev, WLAN_VDEV_SM_EV_DOWN, 0, NULL);
			if (QDF_IS_STATUS_ERROR(status))
				return status;
		}
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT)
			return QDF_STATUS_SUCCESS;
	} else if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_UP ||
		   vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_DFS_CAC_WAIT) {
		/*
		 * The helper should never reach UP/DFS (START_SUCCESS
		 * and DFS_CAC_WAIT are refused for it in the SM), but
		 * if a generic path forced it there, DOWN is the
		 * defined exit (UP -> SUSPEND, DFS -> STOP); a retry
		 * then takes the SUSPEND/STOP branch. Do not E_BUSY.
		 */
		mlme_mgmt_tx_helper_reset_stopped(vdev_mlme);
		status = wlan_vdev_mlme_sm_deliver_evt(
				vdev, WLAN_VDEV_SM_EV_DOWN, 0, NULL);
		if (QDF_IS_STATUS_ERROR(status))
			return status;
		if (vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT)
			return QDF_STATUS_SUCCESS;
	} else {
		return QDF_STATUS_E_BUSY;
	}

	status = qdf_wait_for_event_completion(&vdev_mlme->mgmt_tx_helper_stopped,
					       stop_timeout_ms);
	if (QDF_IS_STATUS_ERROR(status))
		return status;

	return vdev->vdev_mlme.mlme_state == WLAN_VDEV_S_INIT ?
		QDF_STATUS_SUCCESS : QDF_STATUS_E_FAILURE;
}

QDF_STATUS wlan_vdev_mgmt_tx_helper_close_admission(
		struct wlan_objmgr_vdev *vdev)
{
	struct vdev_mlme_obj *vdev_mlme;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return QDF_STATUS_E_INVAL;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return QDF_STATUS_E_FAILURE;

	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	vdev_mlme->mgmt_tx_helper_closing = true;
	vdev_mlme->mgmt_tx_helper_ready_flag = false;
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_vdev_mgmt_tx_helper_close_and_wait(
		struct wlan_objmgr_vdev *vdev, uint32_t timeout_ms)
{
	struct vdev_mlme_obj *vdev_mlme;
	QDF_STATUS status;

	if (!wlan_vdev_is_mgmt_tx_helper(vdev))
		return QDF_STATUS_E_INVAL;

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme || !vdev_mlme->mgmt_tx_helper_initialized)
		return QDF_STATUS_E_FAILURE;

	status = wlan_vdev_mgmt_tx_helper_close_admission(vdev);
	if (QDF_IS_STATUS_ERROR(status))
		return status;

	/*
	 * Reset before (re)setting: an FW-down qdf_complete_wait_events()
	 * force-sets every waited-on event and leaves force_set latched,
	 * so a bare event_set() here would make every later wait return
	 * E_FAULT immediately even at idle, poisoning teardown retries.
	 * Reset-then-set under the helper lock cannot lose a wakeup:
	 * closing is already set, so tx_begin() cannot add a submission,
	 * and tx_complete() sets idle under the same lock on the
	 * dec-to-zero transition -- if it already ran, inflight is 0
	 * and the set below re-signals; if it runs later, its set lands
	 * after this reset.
	 */
	qdf_spin_lock_bh(&vdev_mlme->mgmt_tx_helper_lock);
	qdf_event_reset(&vdev_mlme->mgmt_tx_helper_idle);
	if (!qdf_atomic_read(&vdev_mlme->mgmt_tx_helper_inflight))
		qdf_event_set(&vdev_mlme->mgmt_tx_helper_idle);
	qdf_spin_unlock_bh(&vdev_mlme->mgmt_tx_helper_lock);

	return qdf_wait_for_event_completion(&vdev_mlme->mgmt_tx_helper_idle,
					     timeout_ms);
}

static QDF_STATUS mlme_vdev_obj_create_handler(struct wlan_objmgr_vdev *vdev,
					       void *arg)
{
	struct vdev_mlme_obj *vdev_mlme;
	struct wlan_objmgr_pdev *pdev;
	struct wlan_objmgr_psoc *psoc;
	struct pdev_mlme_obj *pdev_mlme;
	struct wlan_lmac_if_mlme_tx_ops *txops;
	QDF_STATUS status;

	if (!vdev) {
		mlme_err(" VDEV is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	pdev = wlan_vdev_get_pdev(vdev);
	if (!pdev) {
		mlme_err(" PDEV is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	/**
	 * 1st check whether for this vdev any vdev commands are pending for
	 * response.
	 */
	psoc = wlan_pdev_get_psoc(pdev);
	if (!psoc) {
		mlme_err("PSOC is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	txops = wlan_mlme_get_lmac_tx_ops(psoc);
	if (!txops || !txops->psoc_vdev_rsp_timer_inuse) {
		mlme_err("Failed to get mlme txrx_ops PSOC_%d",
			 wlan_psoc_get_id(psoc));
		return QDF_STATUS_E_FAILURE;
	}

	status = txops->psoc_vdev_rsp_timer_inuse(psoc, wlan_vdev_get_id(vdev));
	if (QDF_IS_STATUS_ERROR(status)) {
		mlme_err("The vdev response is pending for VDEV_%d status:%d",
			 wlan_vdev_get_id(vdev), status);
		return QDF_STATUS_E_FAILURE;
	}

	pdev_mlme = wlan_pdev_mlme_get_cmpt_obj(pdev);
	if (!pdev_mlme) {
		mlme_err("PDEV MLME is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	vdev_mlme = qdf_mem_malloc(sizeof(*vdev_mlme));
	if (!vdev_mlme)
		return QDF_STATUS_E_NOMEM;

	vdev_mlme->vdev = vdev;

	status = mlme_mgmt_tx_helper_state_init(vdev_mlme);
	if (QDF_IS_STATUS_ERROR(status)) {
		mlme_err("Failed to initialize management TX helper state");
		goto init_failed;
	}

	if (pdev_mlme->mlme_register_ops(vdev_mlme) != QDF_STATUS_SUCCESS) {
		mlme_err("Callbacks registration is failed");
		goto init_failed;
	}

	if (mlme_vdev_sm_create(vdev_mlme) != QDF_STATUS_SUCCESS) {
		mlme_err("SME creation failed");
		goto init_failed;
	}

	if (mlme_vdev_ops_ext_hdl_create(vdev_mlme) !=
						QDF_STATUS_SUCCESS) {
		mlme_err("Legacy vdev object creation failed");
		goto ext_hdl_create_failed;
	}

	wlan_objmgr_vdev_component_obj_attach((struct wlan_objmgr_vdev *)vdev,
					      WLAN_UMAC_COMP_MLME,
					      (void *)vdev_mlme,
					      QDF_STATUS_SUCCESS);

	if (mlme_vdev_ops_ext_hdl_post_create(vdev_mlme) !=
						QDF_STATUS_SUCCESS) {
		mlme_err("Legacy vdev object post creation failed");
		goto ext_hdl_post_create_failed;
	}

	return QDF_STATUS_SUCCESS;

ext_hdl_post_create_failed:
	mlme_vdev_ops_ext_hdl_destroy(vdev_mlme);
	wlan_objmgr_vdev_component_obj_detach(vdev, WLAN_UMAC_COMP_MLME,
					      vdev_mlme);
ext_hdl_create_failed:
	mlme_vdev_sm_destroy(vdev_mlme);
init_failed:
	mlme_mgmt_tx_helper_state_deinit(vdev_mlme);
	qdf_mem_free(vdev_mlme);

	return QDF_STATUS_E_FAILURE;
}

static QDF_STATUS mlme_vdev_obj_destroy_handler(struct wlan_objmgr_vdev *vdev,
						void *arg)
{
	struct vdev_mlme_obj *vdev_mlme;

	if (!vdev) {
		mlme_err(" VDEV is NULL");
		return QDF_STATUS_E_FAILURE;
	}

	vdev_mlme = wlan_vdev_mlme_get_cmpt_obj(vdev);
	if (!vdev_mlme) {
		mlme_info(" VDEV MLME component object is NULL");
		return QDF_STATUS_SUCCESS;
	}

	if (vdev_mlme->mgmt_tx_helper_initialized &&
	    qdf_atomic_read(&vdev_mlme->mgmt_tx_helper_inflight)) {
		mlme_err("Refusing to destroy helper VDEV with TX still in flight");
		return QDF_STATUS_E_BUSY;
	}

	mlme_mgmt_tx_helper_state_deinit(vdev_mlme);
	mlme_vdev_sm_destroy(vdev_mlme);

	mlme_vdev_ops_ext_hdl_destroy(vdev_mlme);

	wlan_objmgr_vdev_component_obj_detach(vdev, WLAN_UMAC_COMP_MLME,
					      vdev_mlme);
	qdf_mem_free(vdev_mlme);

	return QDF_STATUS_SUCCESS;
}

static void mlme_scan_serialization_comp_info_cb(
		struct wlan_objmgr_vdev *vdev,
		union wlan_serialization_rules_info *comp_info)
{
	struct wlan_objmgr_pdev *pdev;
	QDF_STATUS status;

	if (!comp_info || !vdev) {
		mlme_err("comp_info or vdev is NULL");
		return;
	}

	pdev = wlan_vdev_get_pdev(vdev);
	if (!pdev) {
		mlme_err("pdev is NULL");
		return;
	}

	comp_info->scan_info.is_mlme_op_in_progress = false;

	status = wlan_util_is_pdev_scan_allowed(pdev, WLAN_MLME_SER_IF_ID);
	if (status != QDF_STATUS_SUCCESS)
		comp_info->scan_info.is_mlme_op_in_progress = true;
}

QDF_STATUS wlan_mlme_psoc_enable(struct wlan_objmgr_psoc *psoc)
{
	QDF_STATUS status;
	struct wlan_lmac_if_mlme_tx_ops *tx_ops;

	status = wlan_serialization_register_comp_info_cb
			(psoc,
			 WLAN_UMAC_COMP_MLME,
			 WLAN_SER_CMD_SCAN,
			 mlme_scan_serialization_comp_info_cb);
	if (status != QDF_STATUS_SUCCESS) {
		mlme_err("Serialize scan cmd register failed");
		return status;
	}

	/* Register for WMI events into target_if rx  */
	tx_ops = wlan_mlme_get_lmac_tx_ops(psoc);
	if (tx_ops && tx_ops->vdev_mlme_attach)
		tx_ops->vdev_mlme_attach(psoc);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_mlme_psoc_disable(struct wlan_objmgr_psoc *psoc)
{
	QDF_STATUS status;
	struct wlan_lmac_if_mlme_tx_ops *tx_ops;

	status = wlan_serialization_deregister_comp_info_cb
						(psoc,
						 WLAN_UMAC_COMP_MLME,
						 WLAN_SER_CMD_SCAN);
	if (status != QDF_STATUS_SUCCESS) {
		mlme_err("Serialize scan cmd deregister failed");
		return status;
	}

	/* Unregister WMI events  */
	tx_ops = wlan_mlme_get_lmac_tx_ops(psoc);
	if (tx_ops && tx_ops->vdev_mlme_detach)
		tx_ops->vdev_mlme_detach(psoc);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_vdev_mlme_init(void)
{
	if (wlan_objmgr_register_vdev_create_handler
				(WLAN_UMAC_COMP_MLME,
				 mlme_vdev_obj_create_handler, NULL)
						!= QDF_STATUS_SUCCESS)
		return QDF_STATUS_E_FAILURE;

	if (wlan_objmgr_register_vdev_destroy_handler
				(WLAN_UMAC_COMP_MLME,
				 mlme_vdev_obj_destroy_handler, NULL)
						!= QDF_STATUS_SUCCESS) {
		if (wlan_objmgr_unregister_vdev_create_handler
					(WLAN_UMAC_COMP_MLME,
					 mlme_vdev_obj_create_handler, NULL)
						!= QDF_STATUS_SUCCESS)
			return QDF_STATUS_E_FAILURE;

		return QDF_STATUS_E_FAILURE;
	}

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wlan_vdev_mlme_deinit(void)
{
	if (wlan_objmgr_unregister_vdev_create_handler
				(WLAN_UMAC_COMP_MLME,
				 mlme_vdev_obj_create_handler, NULL)
					!= QDF_STATUS_SUCCESS)
		return QDF_STATUS_E_FAILURE;

	if (wlan_objmgr_unregister_vdev_destroy_handler
				(WLAN_UMAC_COMP_MLME,
				 mlme_vdev_obj_destroy_handler, NULL)
						!= QDF_STATUS_SUCCESS)
		return QDF_STATUS_E_FAILURE;

	return QDF_STATUS_SUCCESS;
}
