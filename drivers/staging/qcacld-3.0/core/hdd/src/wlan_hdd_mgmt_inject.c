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
 * Execution context: ndo_start_xmit() runs in atomic context (the
 * netdev core holds the TX queue lock; this netdev sets neither
 * LLTX nor NO_QUEUE), so xmit must never take the lifecycle mutex or
 * submit to WMI/HTC/CE. Xmit only validates (bounded), snapshots the
 * monitor frequency, and enqueues the original skb on a bounded FIFO
 * (32 frames and 64 KiB, drop-tail) under a spinlock taken with
 * trylock. A single work item then dequeues in FIFO order in process
 * context -- one work_struct cannot run concurrently with itself, so
 * dequeue/submit order is the enqueue order without allocating an
 * ordered workqueue whose create/destroy lifetime would have to be
 * tied to module load/unload. The worker revalidates epoch, adapter,
 * frequency, target and helper readiness under the lifecycle mutex
 * before allocating the nbuf and submitting; any mismatch drops the
 * frame (counted) and, where useful, schedules helper creation
 * instead of waiting. At most 16 frames are processed per worker run
 * and at most 16 submissions are inflight awaiting completion.
 *
 * Input contract: radiotap + one 802.11 management frame of at most
 * 2350 bytes (24-byte header + 2304-byte maximum frame body + PMF
 * encapsulation allowance; below the generic 2352-byte
 * IEEE80211_MAX_FRAME_LEN). Only the radiotap length and the FLAGS
 * field are consumed: rate, channel, TX flags/retries, MCS/VHT,
 * antenna and power fields are ignored and firmware defaults are
 * used, with the channel taken from the monitor interface, never
 * from radiotap. A radiotap FCS flag is rejected rather than
 * stripped, because whether the trailing 4 bytes are really an FCS
 * cannot be validated here. Reserved management subtypes (6, 7, 14,
 * 15) and ToDS/FromDS are rejected as malformed management frames;
 * Protected, Order, Retry, MoreFrag, PwrMgmt and MoreData are passed
 * through exactly as supplied. There is no default frequency: a
 * frame arriving before a monitor channel is set is dropped.
 *
 * Ownership: a queued skb carries a netdev reference in its cb and
 * is freed exactly once, by the worker or by the teardown/SSR purge.
 * On successful wlan_mgmt_txrx_helper_mgmt_frame_tx() the nbuf and
 * its DMA mapping belong to the completion lifecycle and are retired
 * only by the real WMI completion event. No timer ever frees a
 * submitted buffer; if completion never arrives the descriptor stays
 * outstanding and the bounded pool rejects further submissions.
 */

#define HDD_DISALLOW_LEGACY_HDDLOG 1
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/skbuff.h>
#include <linux/ieee80211.h>
#include <asm/unaligned.h>
#include <net/ieee80211_radiotap.h>
#include "wlan_hdd_main.h"
#include "wlan_hdd_mgmt_inject.h"
#include "sme_api.h"
#include "wma.h"
#include "wlan_mgmt_txrx_utils_api.h"
#include "wlan_vdev_mlme_api.h"
#include "cds_api.h"

/*
 * Helper waits must exceed the firmware response timers they wait
 * on, or the wait expires first and manufactures a wedge while the
 * response (or its timer-expiry synthesis, which triggers
 * self-recovery) is still coming. With FEATURE_RUNTIME_PM (defined
 * unconditionally in qcacld Kbuild) those timers include
 * PMO_RESUME_TIMEOUT (4000): START_RESPONSE_TIMER 6000+4000,
 * STOP/DELETE_RESPONSE_TIMER 4000+4000, and the WMA self-peer
 * delete hold WMA_DELETE_STA_TIMEOUT 4000+4000. Hence, bounded:
 * START 11s; STOP 19s (DOWN delivered while START is outstanding
 * can wait out the START timer and then the STOP timer in one
 * stop_and_wait); DELETE 17s (peer-delete hold, then FW
 * vdev-delete response). TX completions have no FW timer; 3s with
 * bounded teardown retry is unchanged.
 */
#define HDD_MGMT_INJECT_START_TIMEOUT_MS 11000
#define HDD_MGMT_INJECT_TX_TIMEOUT_MS 3000
#define HDD_MGMT_INJECT_STOP_TIMEOUT_MS 19000
#define HDD_MGMT_INJECT_DELETE_TIMEOUT_MS 17000
#define HDD_MGMT_INJECT_MAX_INFLIGHT 16
#define HDD_MGMT_INJECT_TEARDOWN_RETRY_MS 500
/*
 * Bounded teardown retries. Each attempt already waits out the TX
 * and STOP/DELETE timers above, so a handful of retries is ample;
 * more would only extend a firmware-dead teardown.
 */
#define HDD_MGMT_INJECT_TEARDOWN_MAX_RETRIES 5
#define IEEE80211_MGMT_HDR_LEN 24
/* See DOC above: 24-byte header + 2304-byte body + PMF allowance. */
#define HDD_MGMT_INJECT_MAX_FRAME_LEN 2350
/* Generous bound on TX radiotap; also bounds xmit validation work. */
#define HDD_MGMT_INJECT_MAX_RADIOTAP_LEN 256
#define HDD_MGMT_INJECT_QUEUE_MAX_FRAMES 32
#define HDD_MGMT_INJECT_QUEUE_MAX_BYTES (64 * 1024)
#define HDD_MGMT_INJECT_TX_BATCH_MAX 16

#ifdef FEATURE_MONITOR_MODE_SUPPORT

/*
 * Helper creation/start sleeps (SME/MLME waits), so it must not run in
 * ndo_start_xmit context. Frames arriving before the helper is ready
 * are dropped and creation is scheduled here; injection tools retry.
 */
static void hdd_mgmt_inject_ensure_work(struct work_struct *work);
static void hdd_mgmt_inject_tx_work(struct work_struct *work);

enum hdd_mgmt_inject_admission {
	/* Xmit may enqueue. Initial state; reopened by monitor open. */
	HDD_MGMT_INJECT_ADMISSION_OPEN = 0,
	/* Teardown: xmit drops until the monitor interface reopens. */
	HDD_MGMT_INJECT_ADMISSION_CLOSED_TEARDOWN,
	/*
	 * SSR/target down: xmit drops while the target is not ready and
	 * reopens admission itself once recovery completes, preserving
	 * the "next TX after reinit recreates the helper" semantics for
	 * an interface that stayed open across SSR.
	 */
	HDD_MGMT_INJECT_ADMISSION_CLOSED_SSR,
};

/*
 * Per-queued-frame metadata in skb->cb, so enqueueing needs no
 * allocation in atomic xmit context. The netdev reference pins the
 * adapter (netdev private data) until the worker or purge releases
 * the frame. @epoch is the admission epoch at enqueue; teardown/SSR
 * bump the epoch and purge the queue, so a frame detached into a
 * worker batch before the bump is recognised as stale and dropped.
 */
struct hdd_mgmt_inject_cb {
	struct net_device *dev;
	uint32_t freq;
	uint32_t epoch;
	uint16_t offset;
	uint16_t frame_len;
};

#define HDD_MGMT_INJECT_CB(skb) \
	((struct hdd_mgmt_inject_cb *)(skb)->cb)

/*
 * Locking:
 * - @lock (mutex) is the lifecycle lock for the helper, pending
 *   request and teardown state. Process context only; never taken in
 *   xmit or in the download callback.
 * - @queue_lock (spinlock) protects the TX queue, admission state
 *   and epoch. Xmit takes it with spin_trylock_irqsave() only and
 *   drops the frame on contention; process-context holders use
 *   spin_lock_irqsave() and hold it only for bounded queue/admission
 *   manipulation. The mutex is never acquired under @queue_lock;
 *   taking @queue_lock briefly under the mutex (worker dequeue and
 *   epoch check, purge) is the only nesting order.
 * - Work is scheduled under @queue_lock only while admission is
 *   open, and teardown/SSR close admission under @queue_lock before
 *   cancelling the TX work without holding the mutex. A scheduled TX
 *   work therefore cannot appear after the cancel, and the cancel
 *   cannot deadlock against a worker waiting for the mutex.
 * - Queued skbs are freed outside @queue_lock, exactly once.
 */
struct hdd_mgmt_inject_state {
	struct mutex lock;
	spinlock_t queue_lock;
	struct sk_buff *queue_head;
	struct sk_buff *queue_tail;
	unsigned int queue_frames;
	unsigned int queue_bytes;
	uint32_t epoch;
	enum hdd_mgmt_inject_admission admission;
	struct work_struct tx_work;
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
	atomic64_t queued;
	atomic64_t dropped_full;
	atomic64_t dropped_stale;
	atomic64_t dropped_not_ready;
	atomic64_t dropped_closed;
	atomic64_t rejected;
	atomic64_t rejected_validate;
	atomic64_t rejected_len;
	atomic64_t rejected_radiotap;
	atomic64_t rejected_fcs;
	atomic64_t rejected_fc;
	atomic64_t rejected_linearize;
	atomic64_t rejected_no_freq;
	atomic64_t rejected_trylock;
	atomic64_t rejected_inflight;
	atomic64_t rejected_alloc;
	atomic64_t rejected_submit;
	atomic64_t inflight_underflow;
};

static struct hdd_mgmt_inject_state hdd_mgmt_inject = {
	.lock = __MUTEX_INITIALIZER(hdd_mgmt_inject.lock),
	.queue_lock = __SPIN_LOCK_UNLOCKED(hdd_mgmt_inject.queue_lock),
	.admission = HDD_MGMT_INJECT_ADMISSION_OPEN,
	.tx_work = __WORK_INITIALIZER(hdd_mgmt_inject.tx_work,
				      hdd_mgmt_inject_tx_work),
	.inflight = ATOMIC_INIT(0),
	.ensure_work = __DELAYED_WORK_INITIALIZER(hdd_mgmt_inject.ensure_work,
					hdd_mgmt_inject_ensure_work, 0),
};

/*
 * Decrement the inflight count without ever driving it negative: a
 * duplicate completion must not make the cap admit extra frames.
 */
static void hdd_mgmt_inject_inflight_dec(void)
{
	if (atomic_dec_if_positive(&hdd_mgmt_inject.inflight) < 0) {
		atomic64_inc(&hdd_mgmt_inject.inflight_underflow);
		hdd_err_rl("mgmt tx inflight underflow");
	}
}

/*
 * Release a queued frame exactly once. @dropped accounts the frame
 * in the netdev stats; submitted frames account tx_packets/tx_bytes
 * in the worker before releasing with @dropped false. The cb netdev
 * reference pins the adapter, so the stats update is safe in worker
 * and purge context. Plain increments match the existing data-path
 * stats accounting; concurrent updates may lose a count, never
 * corrupt state.
 */
static void hdd_mgmt_inject_release_queued(struct sk_buff *skb, bool dropped)
{
	struct hdd_mgmt_inject_cb *cb = HDD_MGMT_INJECT_CB(skb);
	struct net_device *dev = cb->dev;
	struct hdd_adapter *adapter = WLAN_HDD_GET_PRIV_PTR(dev);

	if (dropped)
		adapter->stats.tx_dropped++;
	dev_put(dev);
	dev_kfree_skb_any(skb);
}

/*
 * Close TX admission, bump the epoch and purge every queued frame.
 * The queue is detached under @queue_lock and the skbs are freed
 * outside it. With @only_if_open, an admission already closed by
 * teardown is left untouched (the worker's target-down path must not
 * turn a teardown close into an SSR close that xmit could reopen).
 * Callable with or without the lifecycle mutex; never sleeps.
 */
static void hdd_mgmt_inject_close_and_purge(
				enum hdd_mgmt_inject_admission admission,
				bool only_if_open)
{
	struct sk_buff *skb;
	unsigned long flags;

	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	if (only_if_open &&
	    hdd_mgmt_inject.admission != HDD_MGMT_INJECT_ADMISSION_OPEN) {
		spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
		return;
	}
	hdd_mgmt_inject.admission = admission;
	hdd_mgmt_inject.epoch++;
	skb = hdd_mgmt_inject.queue_head;
	hdd_mgmt_inject.queue_head = NULL;
	hdd_mgmt_inject.queue_tail = NULL;
	hdd_mgmt_inject.queue_frames = 0;
	hdd_mgmt_inject.queue_bytes = 0;
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);

	while (skb) {
		struct sk_buff *next = skb->next;

		skb->next = NULL;
		skb->prev = NULL;
		atomic64_inc(&hdd_mgmt_inject.dropped_stale);
		atomic64_inc(&hdd_mgmt_inject.rejected);
		hdd_mgmt_inject_release_queued(skb, true);
		skb = next;
	}
}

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
	hdd_mgmt_inject_inflight_dec();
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
		HDD_MGMT_INJECT_STOP_TIMEOUT_MS,
		HDD_MGMT_INJECT_DELETE_TIMEOUT_MS);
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
 * The queued/pending netdev reference pins the adapter allocation;
 * this checks the adapter is still a live, opened monitor interface
 * before dereferencing hdd_ctx/mac_addr for it. Caller holds
 * hdd_mgmt_inject.lock.
 */
static bool hdd_mgmt_inject_adapter_valid_locked(struct hdd_adapter *adapter,
						 struct net_device *dev)
{
	return adapter &&
	       adapter->magic == WLAN_HDD_ADAPTER_MAGIC &&
	       adapter->device_mode == QDF_MONITOR_MODE &&
	       adapter->dev == dev &&
	       adapter->hdd_ctx &&
	       test_bit(NET_DEVICE_REGISTERED, &adapter->event_flags) &&
	       test_bit(DEVICE_IFACE_OPENED, &adapter->event_flags);
}

static bool hdd_mgmt_inject_pending_valid_locked(void)
{
	return hdd_mgmt_inject_adapter_valid_locked(
					hdd_mgmt_inject.pending_adapter,
					hdd_mgmt_inject.pending_dev);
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

enum hdd_mgmt_inject_reject {
	HDD_MGMT_INJECT_REJECT_LEN = 1,
	HDD_MGMT_INJECT_REJECT_RADIOTAP,
	HDD_MGMT_INJECT_REJECT_FCS,
	HDD_MGMT_INJECT_REJECT_FC,
	HDD_MGMT_INJECT_REJECT_LINEARIZE,
};

/*
 * Validate radiotap + 802.11 management header in atomic xmit
 * context; all work is bounded by the length caps. On success
 * returns the offset of the 802.11 frame within the skb, otherwise
 * a negative enum hdd_mgmt_inject_reject. Only the radiotap length
 * and FLAGS field are consumed (see DOC); a present FCS flag is
 * rejected, never stripped.
 */
static int hdd_mgmt_inject_validate(struct sk_buff *skb)
{
	struct ieee80211_radiotap_header *rtap;
	uint32_t present;
	uint32_t first_present;
	unsigned int field_off;
	unsigned int ext_words = 0;
	uint16_t rtap_len;
	uint16_t frame_len;
	uint16_t fc;
	uint8_t *frame;
	uint8_t subtype;

	if (skb->len < sizeof(*rtap) + IEEE80211_MGMT_HDR_LEN ||
	    skb->len > HDD_MGMT_INJECT_MAX_FRAME_LEN +
		       HDD_MGMT_INJECT_MAX_RADIOTAP_LEN)
		return -HDD_MGMT_INJECT_REJECT_LEN;
	if (skb_is_nonlinear(skb) && skb_linearize(skb))
		return -HDD_MGMT_INJECT_REJECT_LINEARIZE;

	rtap = (struct ieee80211_radiotap_header *)skb->data;
	if (rtap->it_version != 0)
		return -HDD_MGMT_INJECT_REJECT_RADIOTAP;
	rtap_len = le16_to_cpu(rtap->it_len);
	if (rtap_len < sizeof(*rtap) ||
	    rtap_len > HDD_MGMT_INJECT_MAX_RADIOTAP_LEN ||
	    rtap_len > skb->len - IEEE80211_MGMT_HDR_LEN)
		return -HDD_MGMT_INJECT_REJECT_RADIOTAP;
	frame_len = skb->len - rtap_len;
	if (frame_len > HDD_MGMT_INJECT_MAX_FRAME_LEN)
		return -HDD_MGMT_INJECT_REJECT_LEN;

	/*
	 * Locate the FLAGS field, the only radiotap field inspected.
	 * It is preceded only by TSFT (8 bytes, 8-byte aligned) in the
	 * first present word; extended present words shift the field
	 * area and are walked with a hard bound. Namespace bits affect
	 * later present words only, never the first word's FLAGS bit.
	 */
	first_present = le32_to_cpu(rtap->it_present);
	present = first_present;
	field_off = sizeof(*rtap);
	while (present & BIT(IEEE80211_RADIOTAP_EXT)) {
		if (++ext_words > 8 || field_off + sizeof(present) > rtap_len)
			return -HDD_MGMT_INJECT_REJECT_RADIOTAP;
		present = get_unaligned_le32(skb->data + field_off);
		field_off += sizeof(present);
	}
	if (first_present & BIT(IEEE80211_RADIOTAP_FLAGS)) {
		if (first_present & BIT(IEEE80211_RADIOTAP_TSFT))
			field_off = ALIGN(field_off, 8) + 8;
		if (field_off >= rtap_len)
			return -HDD_MGMT_INJECT_REJECT_RADIOTAP;
		if (skb->data[field_off] & IEEE80211_RADIOTAP_F_FCS)
			return -HDD_MGMT_INJECT_REJECT_FCS;
	}

	frame = skb->data + rtap_len;
	fc = get_unaligned_le16(frame);
	subtype = (fc & IEEE80211_FCTL_STYPE) >> 4;
	/*
	 * Protocol version 0, type management, non-reserved subtype,
	 * and no ToDS/FromDS (meaningless for management frames).
	 * Protected/Order/Retry/MoreFrag/PwrMgmt/MoreData pass through.
	 */
	if ((fc & 0x0003) != 0 || (fc & IEEE80211_FCTL_FTYPE) != 0 ||
	    subtype == 6 || subtype == 7 || subtype == 14 ||
	    subtype == 15 ||
	    (fc & (IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS)) != 0)
		return -HDD_MGMT_INJECT_REJECT_FC;

	return rtap_len;
}

/*
 * Record a helper-creation request and schedule the ensure work.
 * Caller holds hdd_mgmt_inject.lock. Never record a request while
 * teardown is pending: the work would recreate the helper for an
 * interface that is going away.
 */
static void hdd_mgmt_inject_schedule_ensure_locked(
					struct hdd_adapter *adapter,
					uint32_t freq)
{
	if (hdd_mgmt_inject.teardown_pending)
		return;
	hdd_mgmt_inject_set_pending_locked(adapter, freq);
	schedule_delayed_work(&hdd_mgmt_inject.ensure_work, 0);
}

/*
 * Deferred TX worker, process context. Dequeues a bounded batch
 * under the lifecycle mutex, revalidates every frame (epoch and
 * admission, adapter still an opened monitor interface, frequency
 * snapshot still the monitor channel, target ready, helper ready
 * for that adapter/frequency, inflight below cap) and only then
 * allocates the nbuf and submits. A mismatch drops the frame,
 * counted by reason, and schedules helper creation where that can
 * help; the worker never waits for the helper. Every dequeued skb
 * is released exactly once. If frames remain queued, the work
 * reschedules itself under @queue_lock while admission is open, so
 * teardown's close-then-cancel ordering cannot miss it.
 */
static void hdd_mgmt_inject_tx_work(struct work_struct *work)
{
	struct sk_buff *batch_head = NULL;
	struct sk_buff *batch_tail = NULL;
	struct sk_buff *skb;
	unsigned int batch = 0;
	bool target_invalidated = false;
	unsigned long flags;

	mutex_lock(&hdd_mgmt_inject.lock);

	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	while (batch < HDD_MGMT_INJECT_TX_BATCH_MAX &&
	       hdd_mgmt_inject.queue_head) {
		skb = hdd_mgmt_inject.queue_head;
		hdd_mgmt_inject.queue_head = skb->next;
		if (!hdd_mgmt_inject.queue_head)
			hdd_mgmt_inject.queue_tail = NULL;
		hdd_mgmt_inject.queue_frames--;
		hdd_mgmt_inject.queue_bytes -= skb->len;
		skb->next = NULL;
		skb->prev = NULL;
		if (batch_tail)
			batch_tail->next = skb;
		else
			batch_head = skb;
		batch_tail = skb;
		batch++;
	}
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);

	while ((skb = batch_head) != NULL) {
		struct hdd_mgmt_inject_cb *cb = HDD_MGMT_INJECT_CB(skb);
		struct hdd_adapter *adapter =
					WLAN_HDD_GET_PRIV_PTR(cb->dev);
		struct wmi_mgmt_params mgmt_param = {0};
		qdf_nbuf_t nbuf;
		uint32_t current_freq;
		QDF_STATUS status;
		bool stale;

		batch_head = skb->next;
		skb->next = NULL;
		skb->prev = NULL;

		/*
		 * Teardown/SSR may have closed admission and bumped the
		 * epoch after this batch was detached; such frames are
		 * stale and must not submit or schedule creation.
		 */
		spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
		stale = cb->epoch != hdd_mgmt_inject.epoch ||
			hdd_mgmt_inject.admission !=
				HDD_MGMT_INJECT_ADMISSION_OPEN;
		spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
		if (stale) {
			atomic64_inc(&hdd_mgmt_inject.dropped_stale);
			goto drop;
		}
		if (!hdd_mgmt_inject_adapter_valid_locked(adapter, cb->dev)) {
			atomic64_inc(&hdd_mgmt_inject.dropped_stale);
			goto drop;
		}
		if (!cds_is_target_ready()) {
			/*
			 * SSR: the firmware helper is gone and recovery
			 * shutdown deletes host vdevs / drains
			 * descriptors through pdev close. Drop stale
			 * pointers without dereferencing them, close
			 * admission as SSR (xmit reopens it after
			 * recovery) and purge what is still queued.
			 * Remaining batch frames then fail the epoch
			 * check above.
			 */
			if (!target_invalidated) {
				target_invalidated = true;
				hdd_mgmt_inject_invalidate_locked();
				hdd_mgmt_inject_close_and_purge(
					HDD_MGMT_INJECT_ADMISSION_CLOSED_SSR,
					true);
			}
			atomic64_inc(&hdd_mgmt_inject.dropped_not_ready);
			goto drop;
		}
		/*
		 * The frequency snapshot must still be the monitor
		 * channel; a channel change since enqueue makes the
		 * frame stale rather than transmitting it on the new
		 * channel through a helper started for the old one.
		 */
		current_freq = adapter->mon_chan_freq;
		if (!current_freq || current_freq != cb->freq) {
			atomic64_inc(&hdd_mgmt_inject.dropped_stale);
			if (current_freq)
				hdd_mgmt_inject_schedule_ensure_locked(
							adapter, current_freq);
			goto drop;
		}
		if (!hdd_mgmt_inject_helper_ready_locked(adapter, cb->freq)) {
			atomic64_inc(&hdd_mgmt_inject.dropped_not_ready);
			hdd_mgmt_inject_schedule_ensure_locked(adapter,
							       cb->freq);
			goto drop;
		}
		if (atomic_read(&hdd_mgmt_inject.inflight) >=
		    HDD_MGMT_INJECT_MAX_INFLIGHT) {
			atomic64_inc(&hdd_mgmt_inject.rejected_inflight);
			goto drop;
		}

		/*
		 * Helper self-peer owns the MGMT_TXRX descriptor. The
		 * helper API verifies the marker, takes a vdev
		 * reference and a TX reservation, looks the self-peer
		 * up by helper MAC and releases all of it only after
		 * the download callback returns, so teardown/SSR
		 * cannot free state an outstanding completion still
		 * references.
		 */
		nbuf = qdf_nbuf_alloc(NULL, cb->frame_len, 0, 4, false);
		if (!nbuf) {
			atomic64_inc(&hdd_mgmt_inject.rejected_alloc);
			goto drop;
		}
		qdf_mem_copy(qdf_nbuf_put_tail(nbuf, cb->frame_len),
			     skb->data + cb->offset, cb->frame_len);

		mgmt_param.tx_frame = nbuf;
		mgmt_param.frm_len = cb->frame_len;
		mgmt_param.vdev_id =
			wlan_vdev_get_id(hdd_mgmt_inject.helper_vdev);
		mgmt_param.pdata = qdf_nbuf_data(nbuf);
		mgmt_param.chanfreq = cb->freq;
		mgmt_param.qdf_ctx =
			cds_get_context(QDF_MODULE_ID_QDF_DEVICE);
		mgmt_param.use_6mbps = cb->freq > 4000 ? 1 : 0;
		mgmt_param.tx_type = GENERIC_NODOWLOAD_ACK_COMP_INDEX;

		atomic_inc(&hdd_mgmt_inject.inflight);
		status = wlan_mgmt_txrx_helper_mgmt_frame_tx(
					hdd_mgmt_inject.helper_vdev, NULL,
					nbuf, hdd_mgmt_inject_download_cb,
					WLAN_UMAC_COMP_MLME, &mgmt_param);
		if (QDF_IS_STATUS_ERROR(status)) {
			hdd_mgmt_inject_inflight_dec();
			qdf_nbuf_free(nbuf);
			atomic64_inc(&hdd_mgmt_inject.rejected_submit);
			hdd_err_rl("mgmt tx submit failed status %d", status);
			goto drop;
		}
		/* nbuf ownership transferred to completion lifecycle */
		atomic64_inc(&hdd_mgmt_inject.submitted);
		adapter->stats.tx_packets++;
		adapter->stats.tx_bytes += cb->frame_len;
		hdd_mgmt_inject_release_queued(skb, false);
		continue;

drop:
		atomic64_inc(&hdd_mgmt_inject.rejected);
		hdd_mgmt_inject_release_queued(skb, true);
	}

	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	if (hdd_mgmt_inject.queue_frames &&
	    hdd_mgmt_inject.admission == HDD_MGMT_INJECT_ADMISSION_OPEN)
		schedule_work(&hdd_mgmt_inject.tx_work);
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);

	mutex_unlock(&hdd_mgmt_inject.lock);
}

/*
 * Atomic-context xmit: validate, snapshot the monitor frequency and
 * enqueue the original skb on the bounded FIFO, or drop it counted
 * by reason. No mutex, no submission, and no allocation beyond a
 * possible skb_linearize() of a nonlinear skb. Always returns
 * NETDEV_TX_OK (drop-tail; NETDEV_TX_BUSY would make the qdisc
 * retry and reorder injection traffic).
 */
netdev_tx_t hdd_mon_mgmt_inject_xmit(struct sk_buff *skb,
				     struct net_device *dev)
{
	struct hdd_adapter *adapter = WLAN_HDD_GET_PRIV_PTR(dev);
	struct hdd_mgmt_inject_cb *cb;
	unsigned long flags;
	uint32_t freq;
	int offset;

	BUILD_BUG_ON(sizeof(struct hdd_mgmt_inject_cb) > sizeof(skb->cb));

	offset = hdd_mgmt_inject_validate(skb);
	if (offset < 0) {
		atomic64_inc(&hdd_mgmt_inject.rejected_validate);
		switch (offset) {
		case -HDD_MGMT_INJECT_REJECT_LEN:
			atomic64_inc(&hdd_mgmt_inject.rejected_len);
			break;
		case -HDD_MGMT_INJECT_REJECT_RADIOTAP:
			atomic64_inc(&hdd_mgmt_inject.rejected_radiotap);
			break;
		case -HDD_MGMT_INJECT_REJECT_FCS:
			atomic64_inc(&hdd_mgmt_inject.rejected_fcs);
			break;
		case -HDD_MGMT_INJECT_REJECT_FC:
			atomic64_inc(&hdd_mgmt_inject.rejected_fc);
			break;
		case -HDD_MGMT_INJECT_REJECT_LINEARIZE:
			atomic64_inc(&hdd_mgmt_inject.rejected_linearize);
			break;
		default:
			break;
		}
		goto drop;
	}

	/*
	 * Snapshot the monitor channel; there is no default frequency.
	 * mon_chan_freq is written in process context without a lock:
	 * the plain read can at worst snapshot a channel that is being
	 * changed, and the worker compares the snapshot against the
	 * then-current channel and the helper frequency before
	 * submitting, so a stale snapshot drops instead of
	 * transmitting on the wrong channel.
	 */
	freq = adapter->mon_chan_freq;
	if (!freq) {
		atomic64_inc(&hdd_mgmt_inject.rejected_no_freq);
		goto drop;
	}

	if (!spin_trylock_irqsave(&hdd_mgmt_inject.queue_lock, flags)) {
		atomic64_inc(&hdd_mgmt_inject.rejected_trylock);
		goto drop;
	}
	if (hdd_mgmt_inject.admission ==
	    HDD_MGMT_INJECT_ADMISSION_CLOSED_SSR &&
	    cds_is_target_ready())
		hdd_mgmt_inject.admission = HDD_MGMT_INJECT_ADMISSION_OPEN;
	if (hdd_mgmt_inject.admission != HDD_MGMT_INJECT_ADMISSION_OPEN) {
		spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
		atomic64_inc(&hdd_mgmt_inject.dropped_closed);
		goto drop;
	}
	if (hdd_mgmt_inject.queue_frames >=
	    HDD_MGMT_INJECT_QUEUE_MAX_FRAMES ||
	    hdd_mgmt_inject.queue_bytes + skb->len >
	    HDD_MGMT_INJECT_QUEUE_MAX_BYTES) {
		spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
		atomic64_inc(&hdd_mgmt_inject.dropped_full);
		goto drop;
	}

	cb = HDD_MGMT_INJECT_CB(skb);
	dev_hold(dev);
	cb->dev = dev;
	cb->freq = freq;
	cb->epoch = hdd_mgmt_inject.epoch;
	cb->offset = (uint16_t)offset;
	cb->frame_len = (uint16_t)(skb->len - offset);
	skb->next = NULL;
	skb->prev = NULL;
	if (hdd_mgmt_inject.queue_tail)
		hdd_mgmt_inject.queue_tail->next = skb;
	else
		hdd_mgmt_inject.queue_head = skb;
	hdd_mgmt_inject.queue_tail = skb;
	hdd_mgmt_inject.queue_frames++;
	hdd_mgmt_inject.queue_bytes += skb->len;
	atomic64_inc(&hdd_mgmt_inject.queued);
	/*
	 * Schedule under @queue_lock while admission is open: teardown
	 * closes admission under the same lock before cancelling the
	 * work, so this schedule is always either before the close
	 * (and cancelled) or never happens.
	 */
	schedule_work(&hdd_mgmt_inject.tx_work);
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
	return NETDEV_TX_OK;

drop:
	atomic64_inc(&hdd_mgmt_inject.rejected);
	adapter->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

void hdd_mon_mgmt_inject_admission_open(void)
{
	unsigned long flags;

	/*
	 * Reopen admission after a teardown close. The epoch is not
	 * bumped: frames queued before the close were purged then, and
	 * any batch detached by the worker still carries the old epoch
	 * and drops as stale.
	 */
	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	hdd_mgmt_inject.admission = HDD_MGMT_INJECT_ADMISSION_OPEN;
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
}

void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter)
{
	/*
	 * Close admission and purge the queue first (single global
	 * helper and queue; monitor open reopens admission), then
	 * cancel both works WITHOUT holding the lifecycle mutex: the
	 * TX worker and ensure work take that mutex, so cancelling
	 * under it would deadlock. cancel_work_sync() also waits out
	 * a worker that rescheduled itself, and the close above
	 * prevents any new schedule after the cancel.
	 */
	hdd_mgmt_inject_close_and_purge(
				HDD_MGMT_INJECT_ADMISSION_CLOSED_TEARDOWN,
				false);
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	cancel_work_sync(&hdd_mgmt_inject.tx_work);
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
	 * after this point. Close admission as SSR, purge the queue
	 * and cancel both works without holding the lifecycle mutex
	 * (deadlock rule in teardown), then drop the stale pointers.
	 * The next TX after reinit reopens admission and recreates
	 * the helper.
	 */
	hdd_mgmt_inject_close_and_purge(
				HDD_MGMT_INJECT_ADMISSION_CLOSED_SSR, false);
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	cancel_work_sync(&hdd_mgmt_inject.tx_work);
	mutex_lock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_invalidate_locked();
	mutex_unlock(&hdd_mgmt_inject.lock);
}

#endif /* FEATURE_MONITOR_MODE_SUPPORT */
