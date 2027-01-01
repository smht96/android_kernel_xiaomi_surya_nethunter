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
 * descriptor pool owned by the monitor self-peer while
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
#define HDD_MGMT_INJECT_DEFAULT_FREQ 2412
#define IEEE80211_MGMT_HDR_LEN 24
#define HDD_MGMT_INJECT_MAX_FRAME_LEN 4096

#ifdef FEATURE_MONITOR_MODE_SUPPORT

static void hdd_mgmt_inject_ensure_work(struct work_struct *work);

struct hdd_mgmt_inject_state {
	struct mutex lock;
	struct hdd_adapter *adapter;
	struct hdd_adapter *pending_adapter;
	uint32_t pending_freq;
	bool teardown_pending;
	mac_handle_t mac_handle;
	struct delayed_work ensure_work;
	struct wlan_objmgr_vdev *helper_vdev;
	uint32_t helper_freq;
	atomic_t inflight;
	atomic64_t submitted;
	atomic64_t completed_ok;
	atomic64_t completed_no_ack;
	atomic64_t completed_other;
	atomic64_t rejected;
};

static struct hdd_mgmt_inject_state hdd_mgmt_inject = {
	.lock = __MUTEX_INITIALIZER(hdd_mgmt_inject.lock),
	.inflight = ATOMIC_INIT(0),
	.ensure_work = __DELAYED_WORK_INITIALIZER(hdd_mgmt_inject.ensure_work,
					hdd_mgmt_inject_ensure_work, 0),
};

struct hdd_mgmt_inject_ctx {
	struct wlan_objmgr_vdev *helper_vdev;
};

static QDF_STATUS hdd_mgmt_inject_ota_cb(void *context, qdf_nbuf_t buf,
					 uint32_t status,
					 void *tx_compl_params)
{
	struct hdd_mgmt_inject_ctx *ctx = context;

	/* WMI_MGMT_TX_COMP_TYPE_COMPLETE_OK == 0, NO_ACK == 3 */
	if (status == 0)
		atomic64_inc(&hdd_mgmt_inject.completed_ok);
	else if (status == 3)
		atomic64_inc(&hdd_mgmt_inject.completed_no_ack);
	else
		atomic64_inc(&hdd_mgmt_inject.completed_other);

	qdf_nbuf_free(buf);
	atomic_dec(&hdd_mgmt_inject.inflight);
	if (ctx) {
		wlan_vdev_mgmt_tx_helper_tx_complete(ctx->helper_vdev);
		kfree(ctx);
	}
	return QDF_STATUS_SUCCESS;
}

static void hdd_mgmt_inject_destroy_helper_locked(void)
{
	QDF_STATUS status;

	if (!hdd_mgmt_inject.helper_vdev)
		return;

	status = sme_vdev_delete_mgmt_tx_helper(
		hdd_mgmt_inject.mac_handle,
		hdd_mgmt_inject.helper_vdev,
		HDD_MGMT_INJECT_TX_TIMEOUT_MS,
		HDD_MGMT_INJECT_STOP_TIMEOUT_MS);
	if (QDF_IS_STATUS_ERROR(status)) {
		/*
		 * Completions outstanding or stop incomplete: keep the
		 * helper (and its admission closed) rather than freeing
		 * state firmware/callbacks may still reference. A later
		 * teardown retries.
		 */
		hdd_err("helper delete deferred status %d inflight %d",
			status, atomic_read(&hdd_mgmt_inject.inflight));
		return;
	}
	hdd_mgmt_inject.helper_vdev = NULL;
	hdd_mgmt_inject.helper_freq = 0;
	hdd_mgmt_inject.adapter = NULL;
	hdd_mgmt_inject.mac_handle = NULL;
	hdd_mgmt_inject.teardown_pending = false;
}

static QDF_STATUS hdd_mgmt_inject_ensure_helper_locked(
					struct hdd_adapter *adapter,
					uint32_t freq)
{
	struct wlan_vdev_create_params params = {0};
	struct wlan_channel channel = {0};
	struct wlan_objmgr_vdev *helper;
	QDF_STATUS status;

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
	/* locally administered, unicast, distinct from monitor MAC */
	params.macaddr[0] = (params.macaddr[0] | 0x02) & ~0x01;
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
		hdd_mgmt_inject.adapter = adapter;
		hdd_mgmt_inject.mac_handle = adapter->hdd_ctx->mac_handle;
		hdd_mgmt_inject.helper_vdev = helper;
		hdd_mgmt_inject_destroy_helper_locked();
		return status;
	}

	hdd_mgmt_inject.adapter = adapter;
	hdd_mgmt_inject.mac_handle = adapter->hdd_ctx->mac_handle;
	hdd_mgmt_inject.helper_vdev = helper;
	hdd_mgmt_inject.helper_freq = freq;
	hdd_info("mgmt tx helper ready vdev %u freq %u",
		 wlan_vdev_get_id(helper), freq);
	return QDF_STATUS_SUCCESS;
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
	if (hdd_mgmt_inject.teardown_pending &&
	    hdd_mgmt_inject.helper_vdev) {
		hdd_mgmt_inject_destroy_helper_locked();
		if (hdd_mgmt_inject.helper_vdev) {
			/* completions still outstanding; retry shortly */
			schedule_delayed_work(&hdd_mgmt_inject.ensure_work,
					      msecs_to_jiffies(500));
			mutex_unlock(&hdd_mgmt_inject.lock);
			return;
		}
	}
	adapter = hdd_mgmt_inject.pending_adapter;
	freq = hdd_mgmt_inject.pending_freq;
	hdd_mgmt_inject.pending_adapter = NULL;
	if (adapter)
		hdd_mgmt_inject_ensure_helper_locked(adapter, freq);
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
	struct hdd_context *hdd_ctx = WLAN_HDD_GET_CTX(adapter);
	struct wlan_objmgr_peer *peer = NULL;
	struct hdd_mgmt_inject_ctx *ctx = NULL;
	struct wmi_mgmt_params mgmt_param = {0};
	qdf_nbuf_t nbuf = NULL;
	uint32_t freq;
	uint16_t frame_len;
	int offset;
	QDF_STATUS status;

	offset = hdd_mgmt_inject_validate(skb);
	if (offset < 0)
		goto drop;
	frame_len = skb->len - offset;
	freq = adapter->mon_chan_freq ? adapter->mon_chan_freq :
					HDD_MGMT_INJECT_DEFAULT_FREQ;

	if (!mutex_trylock(&hdd_mgmt_inject.lock))
		goto drop;
	if (!cds_is_target_ready()) {
		/*
		 * SSR: firmware helper vdev is gone and recovery shutdown
		 * deletes host vdevs / drains descriptors through pdev
		 * close. Drop stale pointers without dereferencing them;
		 * never submit to a stale helper vdev id. The next TX
		 * after reinit recreates the helper.
		 */
		hdd_mgmt_inject.helper_vdev = NULL;
		hdd_mgmt_inject.adapter = NULL;
		hdd_mgmt_inject.mac_handle = NULL;
		hdd_mgmt_inject.helper_freq = 0;
		hdd_mgmt_inject.teardown_pending = false;
		hdd_mgmt_inject.pending_adapter = NULL;
		goto drop_locked;
	}
	if (atomic_read(&hdd_mgmt_inject.inflight) >=
	    HDD_MGMT_INJECT_MAX_INFLIGHT)
		goto drop_locked;
	if (!hdd_mgmt_inject_helper_ready_locked(adapter, freq)) {
		hdd_mgmt_inject.pending_adapter = adapter;
		hdd_mgmt_inject.pending_freq = freq;
		schedule_delayed_work(&hdd_mgmt_inject.ensure_work, 0);
		goto drop_locked;
	}

	/* monitor self-peer owns the MGMT_TXRX descriptor */
	peer = wlan_objmgr_get_peer(hdd_ctx->psoc,
			wlan_objmgr_pdev_get_pdev_id(hdd_ctx->pdev),
			adapter->mac_addr.bytes, WLAN_MGMT_NB_ID);
	if (!peer || wlan_peer_get_vdev(peer) != adapter->vdev) {
		hdd_err("monitor self-peer not found");
		goto drop_locked;
	}

	ctx = kzalloc(sizeof(*ctx), GFP_ATOMIC);
	if (!ctx)
		goto drop_locked;
	ctx->helper_vdev = hdd_mgmt_inject.helper_vdev;

	nbuf = qdf_nbuf_alloc(NULL, frame_len, 0, 4, false);
	if (!nbuf)
		goto drop_locked;
	qdf_mem_copy(qdf_nbuf_put_tail(nbuf, frame_len),
		     skb->data + offset, frame_len);

	status = wlan_vdev_mgmt_tx_helper_tx_begin(
					hdd_mgmt_inject.helper_vdev);
	if (QDF_IS_STATUS_ERROR(status))
		goto drop_locked;

	mgmt_param.tx_frame = nbuf;
	mgmt_param.frm_len = frame_len;
	mgmt_param.vdev_id = wlan_vdev_get_id(hdd_mgmt_inject.helper_vdev);
	mgmt_param.pdata = qdf_nbuf_data(nbuf);
	mgmt_param.chanfreq = freq;
	mgmt_param.qdf_ctx = cds_get_context(QDF_MODULE_ID_QDF_DEVICE);
	mgmt_param.use_6mbps = freq > 4000 ? 1 : 0;
	mgmt_param.tx_type = GENERIC_NODOWLOAD_ACK_COMP_INDEX;

	atomic_inc(&hdd_mgmt_inject.inflight);
	status = wlan_mgmt_txrx_mgmt_frame_tx(peer, ctx, nbuf, NULL,
					     hdd_mgmt_inject_ota_cb,
					     WLAN_UMAC_COMP_MLME,
					     &mgmt_param);
	wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
	peer = NULL;
	if (QDF_IS_STATUS_ERROR(status)) {
		atomic_dec(&hdd_mgmt_inject.inflight);
		wlan_vdev_mgmt_tx_helper_tx_complete(
					hdd_mgmt_inject.helper_vdev);
		hdd_err("mgmt tx submit failed status %d", status);
		goto drop_locked;
	}
	/* nbuf/ctx ownership transferred to completion lifecycle */
	atomic64_inc(&hdd_mgmt_inject.submitted);
	nbuf = NULL;
	ctx = NULL;
	mutex_unlock(&hdd_mgmt_inject.lock);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;

drop_locked:
	atomic64_inc(&hdd_mgmt_inject.rejected);
	if (peer)
		wlan_objmgr_peer_release_ref(peer, WLAN_MGMT_NB_ID);
	if (nbuf)
		qdf_nbuf_free(nbuf);
	if (ctx)
		kfree(ctx);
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
		hdd_mgmt_inject.pending_adapter = NULL;
	if (hdd_mgmt_inject.helper_vdev &&
	    hdd_mgmt_inject.adapter == adapter) {
		hdd_mgmt_inject_destroy_helper_locked();
		if (hdd_mgmt_inject.helper_vdev) {
			/*
			 * Delete deferred (completions outstanding): keep
			 * admission closed and retry from work context
			 * instead of leaving a closing helper that TX
			 * would treat as ready.
			 */
			hdd_mgmt_inject.teardown_pending = true;
			schedule_delayed_work(&hdd_mgmt_inject.ensure_work, 0);
		}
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
	hdd_mgmt_inject.helper_vdev = NULL;
	hdd_mgmt_inject.adapter = NULL;
	hdd_mgmt_inject.mac_handle = NULL;
	hdd_mgmt_inject.helper_freq = 0;
	hdd_mgmt_inject.teardown_pending = false;
	hdd_mgmt_inject.pending_adapter = NULL;
	mutex_unlock(&hdd_mgmt_inject.lock);
}

#endif /* FEATURE_MONITOR_MODE_SUPPORT */
