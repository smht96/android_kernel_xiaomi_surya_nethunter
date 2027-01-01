/*
 * Copyright (c) 2027 The Linux Foundation. All rights reserved.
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
 * DOC: wlan_hdd_mgmt_inject.c
 *
 * Monitor-mode management-frame injection through a hidden STA helper
 * vdev. Firmware discards WMI management TX submitted on a monitor
 * vdev, so frames are submitted through the normal MGMT_TXRX
 * descriptor pool owned by the helper self-peer while
 * wmi_mgmt_params.vdev_id carries the helper vdev id.
 * wma_mgmt_unified_cmd_send() overwrites only desc_id, and completion
 * dispatch is by descriptor id alone, so the normal unmap/callback/
 * descriptor-retirement lifecycle applies unchanged.
 *
 * Ownership: on successful wlan_mgmt_txrx_mgmt_frame_tx() the nbuf and
 * its DMA mapping belong to the completion lifecycle and are retired
 * only by the real WMI completion event. No timer ever frees a
 * submitted buffer; if completion never arrives the descriptor stays
 * outstanding and the bounded pool rejects further submissions.
 */

#define HDD_DISALLOW_LEGACY_HDDLOG 1
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/skbuff.h>
#include <net/ieee80211_radiotap.h>
#include "wlan_hdd_main.h"
#include "wlan_hdd_mgmt_inject.h"
#include "sme_api.h"
#include "wma.h"
#include "wlan_mgmt_txrx_utils_api.h"
#include "wlan_vdev_mlme_api.h"
#include "cds_api.h"

#define HDD_MGMT_INJECT_START_TIMEOUT_MS 3000
#define HDD_MGMT_INJECT_TX_TIMEOUT_MS 3000
#define HDD_MGMT_INJECT_STOP_TIMEOUT_MS 3000
#define HDD_MGMT_INJECT_MAX_INFLIGHT 16
#define HDD_MGMT_INJECT_TEARDOWN_RETRY_MS 500
/* Bounded teardown retries: ~20 attempts, each already waits for TX/STOP. */
#define HDD_MGMT_INJECT_TEARDOWN_MAX_RETRIES 20
#define HDD_MGMT_INJECT_DEFAULT_FREQ 2412
#define IEEE80211_MGMT_HDR_LEN 24
#define HDD_MGMT_INJECT_MAX_FRAME_LEN 4096

#ifdef FEATURE_MONITOR_MODE_SUPPORT

/*
 * Helper creation/start sleeps (SME/MLME waits), so it must not run in
 * ndo_start_xmit context. Frames arriving before the helper is ready
 * are dropped and creation is scheduled here; injection tools retry.
 */
static void hdd_mgmt_inject_ensure_work(struct work_struct *work);

struct hdd_mgmt_inject_state {
	struct mutex lock;
	/*
	 * The adapter is the monitor netdev's private data, so holding a
	 * netdev reference pins the adapter allocation. The dev pointers
	 * are stored separately because hdd_uninit() NULLs adapter->dev
	 * while a reference may still be held here.
	 */
	struct hdd_adapter *adapter;
	struct net_device *adapter_dev;
	struct hdd_adapter *pending_adapter;
	struct net_device *pending_dev;
	uint32_t pending_freq;
	bool teardown_pending;
	unsigned int teardown_retries;
	/*
	 * Set when SME reported the helper delete was attempted but not
	 * confirmed (QDF_STATUS_E_PENDING): the helper pointer has been
	 * dropped and the delete must never be retried, or the create
	 * reference would be released twice. Cleared on next creation.
	 */
	bool delete_attempted;
	mac_handle_t mac_handle;
	struct delayed_work ensure_work;
	struct wlan_objmgr_vdev *helper_vdev;
	uint32_t helper_freq;
	atomic_t inflight;
	atomic64_t submitted;
	atomic64_t completed_ok;
	atomic64_t completed_other;
	atomic64_t rejected;
	atomic64_t rejected_validate;
	atomic64_t rejected_trylock;
};

static struct hdd_mgmt_inject_state hdd_mgmt_inject = {
	.lock = __MUTEX_INITIALIZER(hdd_mgmt_inject.lock),
	.inflight = ATOMIC_INIT(0),
	.ensure_work = __DELAYED_WORK_INITIALIZER(hdd_mgmt_inject.ensure_work,
					hdd_mgmt_inject_ensure_work, 0),
};

/*
 * Download completion callback for
 * wlan_mgmt_txrx_helper_mgmt_frame_tx(). The MGMT_TXRX layer holds
 * the helper vdev reference and TX reservation until this returns;
 * no helper pointer is stored here, so nothing can dereference a
 * deleted helper. @free_buf carries the completion status as a
 * boolean through tgt_mgmt_txrx_tx_completion_handler():
 * COMPLETE_OK (0) arrives as false, any other status as true, so
 * OK vs non-OK is the finest distinction available on this path.
 */
static QDF_STATUS hdd_mgmt_inject_download_cb(void *context,
					      qdf_nbuf_t buf, bool free_buf)
{
	if (!free_buf)
		atomic64_inc(&hdd_mgmt_inject.completed_ok);
	else
		atomic64_inc(&hdd_mgmt_inject.completed_other);

	qdf_nbuf_free(buf);
	atomic_dec(&hdd_mgmt_inject.inflight);
	return QDF_STATUS_SUCCESS;
}

/* Caller holds hdd_mgmt_inject.lock. */
static void hdd_mgmt_inject_clear_pending_locked(void)
{
	if (hdd_mgmt_inject.pending_dev)
		dev_put(hdd_mgmt_inject.pending_dev);
	hdd_mgmt_inject.pending_adapter = NULL;
	hdd_mgmt_inject.pending_dev = NULL;
	hdd_mgmt_inject.pending_freq = 0;
}

/* Caller holds hdd_mgmt_inject.lock. */
static void hdd_mgmt_inject_set_pending_locked(struct hdd_adapter *adapter,
					       uint32_t freq)
{
	if (hdd_mgmt_inject.pending_adapter == adapter) {
		hdd_mgmt_inject.pending_freq = freq;
		return;
	}
	hdd_mgmt_inject_clear_pending_locked();
	dev_hold(adapter->dev);
	hdd_mgmt_inject.pending_adapter = adapter;
	hdd_mgmt_inject.pending_dev = adapter->dev;
	hdd_mgmt_inject.pending_freq = freq;
}

/* Caller holds hdd_mgmt_inject.lock. */
static void hdd_mgmt_inject_clear_adapter_locked(void)
{
	if (hdd_mgmt_inject.adapter_dev)
		dev_put(hdd_mgmt_inject.adapter_dev);
	hdd_mgmt_inject.adapter = NULL;
	hdd_mgmt_inject.adapter_dev = NULL;
}

/* Caller holds hdd_mgmt_inject.lock. */
static void hdd_mgmt_inject_set_adapter_locked(struct hdd_adapter *adapter)
{
	if (hdd_mgmt_inject.adapter == adapter)
		return;
	hdd_mgmt_inject_clear_adapter_locked();
	dev_hold(adapter->dev);
	hdd_mgmt_inject.adapter = adapter;
	hdd_mgmt_inject.adapter_dev = adapter->dev;
}

/*
 * Drop every helper pointer without dereferencing the helper. Only for
 * SSR/target-not-ready, where recovery shutdown deletes host vdevs and
 * drains descriptors through pdev close. Caller holds the lock.
 */
static void hdd_mgmt_inject_invalidate_locked(void)
{
	hdd_mgmt_inject.helper_vdev = NULL;
	hdd_mgmt_inject.helper_freq = 0;
	hdd_mgmt_inject.mac_handle = NULL;
	hdd_mgmt_inject.teardown_pending = false;
	hdd_mgmt_inject.teardown_retries = 0;
	hdd_mgmt_inject.delete_attempted = false;
	hdd_mgmt_inject_clear_adapter_locked();
	hdd_mgmt_inject_clear_pending_locked();
}

/*
 * Destroy the helper. Caller holds hdd_mgmt_inject.lock.
 *
 * On a retryable failure the helper is kept, admission stays closed
 * (teardown_pending) and a bounded delayed retry is scheduled here so
 * no caller can strand it. On QDF_STATUS_E_PENDING the SME delete was
 * attempted but unconfirmed: the pointer is dropped and never retried.
 */
static QDF_STATUS hdd_mgmt_inject_destroy_helper_locked(void)
{
	QDF_STATUS status;

	if (!hdd_mgmt_inject.helper_vdev)
		return QDF_STATUS_SUCCESS;

	status = sme_vdev_delete_mgmt_tx_helper(
		hdd_mgmt_inject.mac_handle,
		hdd_mgmt_inject.helper_vdev,
		HDD_MGMT_INJECT_TX_TIMEOUT_MS,
		HDD_MGMT_INJECT_STOP_TIMEOUT_MS);
	if (status == QDF_STATUS_E_PENDING) {
		hdd_err("helper delete attempted but unconfirmed; "
			"dropping helper without retry");
		hdd_mgmt_inject.delete_attempted = true;
		hdd_mgmt_inject.helper_vdev = NULL;
		hdd_mgmt_inject.helper_freq = 0;
		hdd_mgmt_inject.mac_handle = NULL;
		hdd_mgmt_inject.teardown_pending = false;
		hdd_mgmt_inject.teardown_retries = 0;
		hdd_mgmt_inject_clear_adapter_locked();
		return status;
	}
	if (QDF_IS_STATUS_ERROR(status)) {
		/*
		 * Completions outstanding or stop incomplete: keep the
		 * helper (and its admission closed) rather than freeing
		 * state firmware/callbacks may still reference.
		 */
		hdd_mgmt_inject.teardown_pending = true;
		if (hdd_mgmt_inject.teardown_retries <
		    HDD_MGMT_INJECT_TEARDOWN_MAX_RETRIES) {
			hdd_mgmt_inject.teardown_retries++;
			schedule_delayed_work(
				&hdd_mgmt_inject.ensure_work,
				msecs_to_jiffies(
					HDD_MGMT_INJECT_TEARDOWN_RETRY_MS));
			hdd_err("helper delete deferred status %d "
				"inflight %d retry %u", status,
				atomic_read(&hdd_mgmt_inject.inflight),
				hdd_mgmt_inject.teardown_retries);
		} else {
			/*
			 * Give up retrying rather than loop forever (e.g.
			 * firmware never completes). Admission stays
			 * closed and the helper stays allocated; an
			 * explicit teardown or SSR invalidate resets this.
			 */
			hdd_err("helper delete deferred status %d "
				"inflight %d; teardown retries exhausted",
				status,
				atomic_read(&hdd_mgmt_inject.inflight));
		}
		return status;
	}
	hdd_mgmt_inject.helper_vdev = NULL;
	hdd_mgmt_inject.helper_freq = 0;
	hdd_mgmt_inject.mac_handle = NULL;
	hdd_mgmt_inject.teardown_pending = false;
	hdd_mgmt_inject.teardown_retries = 0;
	hdd_mgmt_inject.delete_attempted = false;
	hdd_mgmt_inject_clear_adapter_locked();
	return QDF_STATUS_SUCCESS;
}

static QDF_STATUS hdd_mgmt_inject_ensure_helper_locked(
					struct hdd_adapter *adapter,
					uint32_t freq)
{
	struct wlan_vdev_create_params params = {0};
	struct wlan_channel channel = {0};
	struct wlan_objmgr_vdev *helper;
	QDF_STATUS status;

	if (hdd_mgmt_inject.teardown_pending)
		return QDF_STATUS_E_BUSY;

	if (hdd_mgmt_inject.helper_vdev &&
	    hdd_mgmt_inject.adapter == adapter &&
	    hdd_mgmt_inject.helper_freq == freq)
		return QDF_STATUS_SUCCESS;

	if (hdd_mgmt_inject.helper_vdev) {
		hdd_mgmt_inject_destroy_helper_locked();
		if (hdd_mgmt_inject.helper_vdev)
			return QDF_STATUS_E_BUSY;
	}

	params.opmode = QDF_STA_MODE;
	qdf_mem_copy(params.macaddr, adapter->mac_addr.bytes,
		     QDF_MAC_ADDR_SIZE);
	/*
	 * Flip the locally-administered bit so the helper MAC is always
	 * distinct from the monitor MAC, even when the monitor MAC
	 * already has the bit set; force unicast.
	 */
	params.macaddr[0] = (params.macaddr[0] ^ 0x02) & ~0x01;
	qdf_mem_copy(params.mataddr, params.macaddr, QDF_MAC_ADDR_SIZE);

	helper = sme_vdev_create_mgmt_tx_helper(
					adapter->hdd_ctx->mac_handle, &params);
	if (!helper) {
		hdd_err("failed to create mgmt tx helper vdev");
		return QDF_STATUS_E_FAILURE;
	}

	channel.ch_freq = freq;
	channel.ch_width = CH_WIDTH_20MHZ;
	channel.ch_cfreq1 = freq;
	status = wlan_vdev_mgmt_tx_helper_start_and_wait(
					helper, &channel,
					HDD_MGMT_INJECT_START_TIMEOUT_MS);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("helper start failed status %d freq %u", status, freq);
		hdd_mgmt_inject_set_adapter_locked(adapter);
		hdd_mgmt_inject.mac_handle = adapter->hdd_ctx->mac_handle;
		hdd_mgmt_inject.helper_vdev = helper;
		hdd_mgmt_inject.delete_attempted = false;
		hdd_mgmt_inject_destroy_helper_locked();
		return status;
	}

	hdd_mgmt_inject_set_adapter_locked(adapter);
	hdd_mgmt_inject.mac_handle = adapter->hdd_ctx->mac_handle;
	hdd_mgmt_inject.helper_vdev = helper;
	hdd_mgmt_inject.helper_freq = freq;
	hdd_mgmt_inject.delete_attempted = false;
	hdd_info("mgmt tx helper ready vdev %u freq %u",
		 wlan_vdev_get_id(helper), freq);
	return QDF_STATUS_SUCCESS;
}

/*
 * The pending netdev reference pins the adapter allocation; this checks
 * the adapter is still a live, opened monitor interface before the
 * work dereferences hdd_ctx/mac_addr to create a helper for it.
 * Caller holds hdd_mgmt_inject.lock.
 */
static bool hdd_mgmt_inject_pending_valid_locked(void)
{
	struct hdd_adapter *adapter = hdd_mgmt_inject.pending_adapter;

	return adapter &&
	       adapter->magic == WLAN_HDD_ADAPTER_MAGIC &&
	       adapter->device_mode == QDF_MONITOR_MODE &&
	       adapter->dev == hdd_mgmt_inject.pending_dev &&
	       adapter->hdd_ctx &&
	       test_bit(NET_DEVICE_REGISTERED, &adapter->event_flags) &&
	       test_bit(DEVICE_IFACE_OPENED, &adapter->event_flags);
}

/*
 * Helper creation/start sleeps (SME/MLME waits), so it must not run in
 * ndo_start_xmit context. Frames arriving before the helper is ready
 * are dropped and creation is scheduled here; injection tools retry.
 */
static void hdd_mgmt_inject_ensure_work(struct work_struct *work)
{
	struct hdd_adapter *adapter;
	uint32_t freq;

	mutex_lock(&hdd_mgmt_inject.lock);
	if (hdd_mgmt_inject.teardown_pending) {
		/*
		 * Teardown wins over creation: destroy (the destroy path
		 * schedules its own bounded retry on failure), drop any
		 * pending creation request, and never recreate in the
		 * same run. A later frame re-records pending if the
		 * interface is still injecting.
		 */
		if (hdd_mgmt_inject.helper_vdev)
			hdd_mgmt_inject_destroy_helper_locked();
		else
			hdd_mgmt_inject.teardown_pending = false;
		if (!hdd_mgmt_inject.helper_vdev)
			hdd_mgmt_inject_clear_pending_locked();
		mutex_unlock(&hdd_mgmt_inject.lock);
		return;
	}
	if (!cds_is_target_ready() ||
	    !hdd_mgmt_inject_pending_valid_locked()) {
		hdd_mgmt_inject_clear_pending_locked();
		mutex_unlock(&hdd_mgmt_inject.lock);
		return;
	}
	/*
	 * Keep the pending reference held across ensure so the adapter
	 * stays pinned while it is dereferenced; clear it afterwards.
	 */
	adapter = hdd_mgmt_inject.pending_adapter;
	freq = hdd_mgmt_inject.pending_freq;
	hdd_mgmt_inject_ensure_helper_locked(adapter, freq);
	if (hdd_mgmt_inject.pending_adapter == adapter)
		hdd_mgmt_inject_clear_pending_locked();
	mutex_unlock(&hdd_mgmt_inject.lock);
}

static bool hdd_mgmt_inject_helper_ready_locked(struct hdd_adapter *adapter,
						uint32_t freq)
{
	return hdd_mgmt_inject.helper_vdev &&
	       !hdd_mgmt_inject.teardown_pending &&
	       hdd_mgmt_inject.adapter == adapter &&
	       hdd_mgmt_inject.helper_freq == freq;
}

/*
 * Validate radiotap + 802.11 management header. On success returns the
 * offset of the 802.11 frame within the skb, or -EINVAL. Only the
 * radiotap length is consumed; TX parameters from radiotap are not
 * honoured and frames requesting unsupported behaviour are still sent
 * with default parameters, matching the reference implementation's
 * management-only scope.
 */
static int hdd_mgmt_inject_validate(struct sk_buff *skb)
{
	struct ieee80211_radiotap_header *rtap;
	uint16_t rtap_len;
	uint8_t *frame;
	uint16_t fc;

	if (skb->len < sizeof(*rtap) + IEEE80211_MGMT_HDR_LEN ||
	    skb->len > HDD_MGMT_INJECT_MAX_FRAME_LEN + sizeof(*rtap))
		return -EINVAL;
	if (skb_is_nonlinear(skb) && skb_linearize(skb))
		return -ENOMEM;

	rtap = (struct ieee80211_radiotap_header *)skb->data;
	if (rtap->it_version != 0)
		return -EINVAL;
	rtap_len = le16_to_cpu(rtap->it_len);
	if (rtap_len < sizeof(*rtap) ||
	    rtap_len > skb->len - IEEE80211_MGMT_HDR_LEN)
		return -EINVAL;

	frame = skb->data + rtap_len;
	fc = frame[0] | (frame[1] << 8);
	/* protocol version 0, type management (0) */
	if ((fc & 0x0003) != 0 || ((fc >> 2) & 0x3) != 0)
		return -EINVAL;

	return rtap_len;
}

netdev_tx_t hdd_mon_mgmt_inject_xmit(struct sk_buff *skb,
				     struct net_device *dev)
{
	struct hdd_adapter *adapter = WLAN_HDD_GET_PRIV_PTR(dev);
	struct wmi_mgmt_params mgmt_param = {0};
	qdf_nbuf_t nbuf = NULL;
	uint32_t freq;
	uint16_t frame_len;
	int offset;
	QDF_STATUS status;

	offset = hdd_mgmt_inject_validate(skb);
	if (offset < 0) {
		atomic64_inc(&hdd_mgmt_inject.rejected_validate);
		goto drop;
	}
	frame_len = skb->len - offset;
	freq = adapter->mon_chan_freq ? adapter->mon_chan_freq :
					HDD_MGMT_INJECT_DEFAULT_FREQ;

	if (!mutex_trylock(&hdd_mgmt_inject.lock)) {
		atomic64_inc(&hdd_mgmt_inject.rejected_trylock);
		goto drop;
	}
	if (!cds_is_target_ready()) {
		/*
		 * SSR: firmware helper vdev is gone and recovery shutdown
		 * deletes host vdevs / drains descriptors through pdev
		 * close. Drop stale pointers without dereferencing them;
		 * never submit to a stale helper vdev id. The next TX
		 * after reinit recreates the helper.
		 */
		hdd_mgmt_inject_invalidate_locked();
		goto drop_locked;
	}
	if (atomic_read(&hdd_mgmt_inject.inflight) >=
	    HDD_MGMT_INJECT_MAX_INFLIGHT)
		goto drop_locked;
	if (!hdd_mgmt_inject_helper_ready_locked(adapter, freq)) {
		/*
		 * Never record a creation request while teardown is
		 * pending: the work would recreate the helper for an
		 * interface that is going away. The frame is dropped;
		 * injection tools retry.
		 */
		if (!hdd_mgmt_inject.teardown_pending) {
			hdd_mgmt_inject_set_pending_locked(adapter, freq);
			schedule_delayed_work(&hdd_mgmt_inject.ensure_work,
					      0);
		}
		goto drop_locked;
	}

	/*
	 * Helper self-peer owns the MGMT_TXRX descriptor. The helper
	 * API verifies the marker, takes a vdev reference and a TX
	 * reservation, looks the self-peer up by helper MAC and
	 * releases all of it only after the download callback
	 * returns, so teardown/SSR cannot free state an outstanding
	 * completion still references.
	 */
	nbuf = qdf_nbuf_alloc(NULL, frame_len, 0, 4, false);
	if (!nbuf)
		goto drop_locked;
	qdf_mem_copy(qdf_nbuf_put_tail(nbuf, frame_len),
		     skb->data + offset, frame_len);

	mgmt_param.tx_frame = nbuf;
	mgmt_param.frm_len = frame_len;
	mgmt_param.vdev_id = wlan_vdev_get_id(hdd_mgmt_inject.helper_vdev);
	mgmt_param.pdata = qdf_nbuf_data(nbuf);
	mgmt_param.chanfreq = freq;
	mgmt_param.qdf_ctx = cds_get_context(QDF_MODULE_ID_QDF_DEVICE);
	mgmt_param.use_6mbps = freq > 4000 ? 1 : 0;
	mgmt_param.tx_type = GENERIC_NODOWLOAD_ACK_COMP_INDEX;

	atomic_inc(&hdd_mgmt_inject.inflight);
	status = wlan_mgmt_txrx_helper_mgmt_frame_tx(
					hdd_mgmt_inject.helper_vdev, NULL,
					nbuf, hdd_mgmt_inject_download_cb,
					WLAN_UMAC_COMP_MLME, &mgmt_param);
	if (QDF_IS_STATUS_ERROR(status)) {
		atomic_dec(&hdd_mgmt_inject.inflight);
		hdd_err_rl("mgmt tx submit failed status %d", status);
		goto drop_locked;
	}
	/* nbuf ownership transferred to completion lifecycle */
	atomic64_inc(&hdd_mgmt_inject.submitted);
	nbuf = NULL;
	mutex_unlock(&hdd_mgmt_inject.lock);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;

drop_locked:
	atomic64_inc(&hdd_mgmt_inject.rejected);
	if (nbuf)
		qdf_nbuf_free(nbuf);
	mutex_unlock(&hdd_mgmt_inject.lock);
drop:
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter)
{
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	mutex_lock(&hdd_mgmt_inject.lock);
	if (hdd_mgmt_inject.pending_adapter == adapter)
		hdd_mgmt_inject_clear_pending_locked();
	if (!cds_is_target_ready()) {
		/*
		 * Firmware is down (SSR/unload): STOP/DELETE responses may
		 * never arrive and recovery shutdown deletes host vdevs.
		 * Invalidate instead of attempting an SME delete.
		 */
		hdd_mgmt_inject_invalidate_locked();
		mutex_unlock(&hdd_mgmt_inject.lock);
		return;
	}
	if (hdd_mgmt_inject.helper_vdev &&
	    hdd_mgmt_inject.adapter == adapter) {
		/*
		 * Close admission before destroying so a racing frame
		 * cannot treat the closing helper as ready or record a
		 * recreation request. An explicit teardown also resets
		 * the bounded retry budget. Idempotent: a second call
		 * (e.g. __hdd_stop then adapter cleanup) finds no helper
		 * or retries a deferred destroy.
		 */
		hdd_mgmt_inject.teardown_pending = true;
		hdd_mgmt_inject.teardown_retries = 0;
		hdd_mgmt_inject_destroy_helper_locked();
	} else if (hdd_mgmt_inject.teardown_pending &&
		   hdd_mgmt_inject.helper_vdev) {
		/*
		 * A previous teardown is still stranded (its retry work
		 * was cancelled above, or retries were exhausted) and
		 * this adapter does not own the helper. Reschedule the
		 * retry regardless of which adapter asked, with a fresh
		 * retry budget, so the helper is not left closing
		 * forever.
		 */
		hdd_mgmt_inject.teardown_retries = 0;
		schedule_delayed_work(&hdd_mgmt_inject.ensure_work, 0);
	}
	mutex_unlock(&hdd_mgmt_inject.lock);
}

void hdd_mon_mgmt_inject_ssr_invalidate(void)
{
	/*
	 * Called from hdd_soc_recovery_cleanup(), which the PLD
	 * FW-down lifecycle always follows with recovery shutdown:
	 * generic vdev deletion destroys the helper object and
	 * MGMT_TXRX pdev close retires outstanding descriptors
	 * through the canonical completion callback. STOP/DELETE
	 * responses from reset firmware may never arrive, so do not
	 * attempt SME delete here and do not dereference the helper
	 * after this point. Admission stays closed via
	 * cds_is_target_ready() until reinit; next TX recreates.
	 */
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	mutex_lock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_invalidate_locked();
	mutex_unlock(&hdd_mgmt_inject.lock);
}

#endif /* FEATURE_MONITOR_MODE_SUPPORT */
