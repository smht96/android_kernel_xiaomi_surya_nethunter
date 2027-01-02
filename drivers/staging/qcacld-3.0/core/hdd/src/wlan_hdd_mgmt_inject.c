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
 * Lifecycle: HDD holds its own objmgr reference on the helper from
 * creation until destroy/invalidate/shutdown (pointer cleared under
 * the lifecycle mutex before the reference is released, exactly
 * once). Module stop (unload/mode-change/idle-stop/SSR-stop) goes
 * through hdd_mon_mgmt_inject_shutdown() at the top of
 * hdd_wlan_stop_modules(), before cds_post_disable()/cds_close():
 * admission closes, shutdown is set and the epoch bumped, work is
 * cancelled without the lifecycle mutex, and the helper is deleted
 * if the target is ready or invalidated if not, with no retry work
 * left scheduled. Ensure re-checks shutdown/epoch after create and
 * after start. The helper MAC is a locally-administered variant of
 * the monitor MAC verified unused by any vdev/peer, and the ready
 * key includes adapter, frequency and monitor MAC. Recreation is
 * blocked while a previous helper delete is unconfirmed or a
 * create failed after possible FW vdev/peer creation (SME
 * quarantine), until the delete response or SSR/module stop.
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
#include <wlan_reg_services_api.h>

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
/*
 * Consecutive submit failures after which the helper is treated as
 * wedged (e.g. self-peer lost or its MAC collided with another
 * peer, so every submission fails while the helper still reports
 * ready) and destroyed/recreated via the ensure work. The recreate
 * is delayed so a helper that wedges immediately after recreation
 * cannot churn in a hot destroy/create loop: each cycle needs
 * another 16 failed submissions plus this delay, on top of the
 * destroy/create waits themselves.
 */
#define HDD_MGMT_INJECT_SUBMIT_FAIL_MAX 16
#define HDD_MGMT_INJECT_SUBMIT_RECREATE_DELAY_MS 1000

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
 * - @shutdown is set under @queue_lock (with admission close and
 *   epoch bump) before cancelling work without the mutex, exactly
 *   like teardown/SSR; ensure work re-checks it (and the epoch)
 *   after helper create and after start, because those steps sleep
 *   while holding only the mutex.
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
	/*
	 * Module shutdown (unload/mode-change/idle-stop/SSR-stop via
	 * hdd_wlan_stop_modules): set under @queue_lock before work
	 * cancellation so a running ensure work that is sleeping in
	 * helper create/start observes it after each step and
	 * destroys what it created instead of publishing a helper
	 * into cds_close. Cleared only by monitor open
	 * (hdd_mon_mgmt_inject_admission_open), never by xmit.
	 */
	bool shutdown;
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
	mac_handle_t mac_handle;
	struct delayed_work ensure_work;
	/*
	 * Non-NULL exactly while HDD holds its own objmgr reference
	 * (WLAN_HDD_ID_OBJ_MGR, taken at creation) on the helper.
	 * The pointer is cleared under @lock before that reference
	 * is released, exactly once, on destroy/invalidate/shutdown,
	 * so generic vdev deletion can never free the object under
	 * a stored HDD pointer.
	 */
	struct wlan_objmgr_vdev *helper_vdev;
	uint32_t helper_freq;
	/* Ready key: helper is ready only for this adapter/freq/MACs. */
	uint8_t helper_mac[QDF_MAC_ADDR_SIZE];
	uint8_t monitor_mac[QDF_MAC_ADDR_SIZE];
	/* Consecutive submit failures; reset on success/helper drop. */
	unsigned int submit_fail_streak;
	/*
	 * Submit-failure wedge: ensure work must destroy the helper
	 * before recreating from the pending request. Guarded by
	 * @lock; cleared on helper drop/invalidate and by ensure work
	 * when it consumes it.
	 */
	bool submit_wedge_pending;
	/*
	 * SME quarantine clear owed by an invalidate. The clear
	 * sleeps in cancel_work_sync() on the SME deferred reaper,
	 * which can wait on the SME global lock; running it under
	 * @lock would invert against a thread holding that lock
	 * and waiting for @lock (ensure/destroy). Invalidate only
	 * records the debt under @lock; the caller settles it
	 * after dropping @lock via
	 * hdd_mgmt_inject_quarantine_clear_if_pending(). Until
	 * then recreation stays blocked (fail-closed).
	 */
	bool quarantine_clear_pending;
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
 * Is the target actually usable for helper creation/submission?
 * cds_is_target_ready() alone is not: it is set at hif_enable(),
 * before SSR reinit (or first probe) has finished recreating
 * host/FW state, so xmit reopening admission on it alone would let
 * the worker/ensure create or submit into a half-reinitialized
 * driver. Recovery is cleared only after hdd_wlan_re_init()
 * completes and only if FW is not down again; load is cleared only
 * after probe creates the psoc vdevs, so gating on all of them
 * keeps the normal first-open path (monitor opened after load)
 * unaffected while closing the reinit window. cds_is_fw_down() is
 * checked last (PLD query; the state-bit checks short-circuit it
 * out of the common not-ready cases). Callable in xmit atomic
 * context like the existing cds_is_target_ready() call there.
 */
static bool hdd_mgmt_inject_target_usable(void)
{
	return cds_is_target_ready() &&
	       !cds_is_driver_recovering() &&
	       !cds_is_load_or_unload_in_progress() &&
	       !cds_is_fw_down();
}

/*
 * Regulatory TX admission for the helper. Monitor RX may sit on a
 * passive or DFS channel, but the helper is a transmitting STA
 * vdev with no CAC, radar detection or passive-scan association
 * behind it, so initiating management TX there would transmit
 * where the regulatory state forbids initiation. Refuse helper
 * creation (and therefore TX, which drops not-ready) unless the
 * regulatory channel state for the monitor frequency is ENABLE.
 * This does not touch the monitor vdev or its RX path. Caller
 * holds the lifecycle mutex (process context); the regulatory
 * lookup is the same one the cfg80211 monitor channel-set uses.
 */
static bool hdd_mgmt_inject_freq_tx_allowed_locked(
					struct hdd_adapter *adapter,
					uint32_t freq)
{
	enum channel_state state;

	if (!adapter->hdd_ctx || !adapter->hdd_ctx->pdev)
		return false;
	state = wlan_reg_get_channel_state_for_freq(adapter->hdd_ctx->pdev,
						    freq);
	if (state != CHANNEL_STATE_ENABLE) {
		hdd_err_rl("mgmt tx helper refused freq %u reg state %d",
			   freq, state);
		return false;
	}
	return true;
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
				bool only_if_open, bool set_shutdown)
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
	if (set_shutdown)
		hdd_mgmt_inject.shutdown = true;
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
 * Purge only @adapter's queued frames, leaving admission, the
 * epoch and other adapters' frames untouched. Used when a
 * non-owner monitor adapter stops while another adapter owns
 * the global helper: its frames must not submit after it goes
 * down, but the owner's queue/admission must not be disturbed.
 * Detached under @queue_lock, freed outside it, exactly once.
 */
static void hdd_mgmt_inject_purge_adapter_frames(struct hdd_adapter *adapter)
{
	struct sk_buff *skb;
	struct sk_buff *purge_head = NULL;
	struct sk_buff *purge_tail = NULL;
	struct sk_buff **link;
	unsigned long flags;

	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	link = &hdd_mgmt_inject.queue_head;
	while (*link) {
		skb = *link;
		if (WLAN_HDD_GET_PRIV_PTR(HDD_MGMT_INJECT_CB(skb)->dev) !=
		    adapter) {
			link = &skb->next;
			continue;
		}
		*link = skb->next;
		hdd_mgmt_inject.queue_frames--;
		hdd_mgmt_inject.queue_bytes -= skb->len;
		skb->next = NULL;
		skb->prev = NULL;
		if (purge_tail)
			purge_tail->next = skb;
		else
			purge_head = skb;
		purge_tail = skb;
	}
	hdd_mgmt_inject.queue_tail = NULL;
	for (skb = hdd_mgmt_inject.queue_head; skb; skb = skb->next)
		hdd_mgmt_inject.queue_tail = skb;
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);

	while (purge_head) {
		skb = purge_head;
		purge_head = skb->next;
		skb->next = NULL;
		atomic64_inc(&hdd_mgmt_inject.dropped_stale);
		atomic64_inc(&hdd_mgmt_inject.rejected);
		hdd_mgmt_inject_release_queued(skb, true);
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
 * Snapshot shutdown/epoch under @queue_lock. Caller may hold the
 * lifecycle mutex (mutex -> queue_lock is the only nesting order).
 */
static bool hdd_mgmt_inject_shutdown_snapshot(uint32_t *epoch)
{
	unsigned long flags;
	bool shutdown;

	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	shutdown = hdd_mgmt_inject.shutdown;
	if (epoch)
		*epoch = hdd_mgmt_inject.epoch;
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
	return shutdown;
}

static bool hdd_mgmt_inject_epoch_changed(uint32_t epoch)
{
	uint32_t cur_epoch;

	hdd_mgmt_inject_shutdown_snapshot(&cur_epoch);
	return cur_epoch != epoch;
}

/*
 * Drop the stored helper, releasing HDD's own objmgr reference
 * exactly once. The pointer (and ready key) is cleared under the
 * lifecycle mutex before the reference is released, so no other
 * path can observe or release it again. With @close_admission,
 * helper TX admission is closed first; that dereferences only the
 * MLME component state, which HDD's reference keeps alive even
 * during SSR/module shutdown. Caller holds the lock and
 * helper_vdev is non-NULL.
 */
static void hdd_mgmt_inject_drop_helper_locked(bool close_admission)
{
	struct wlan_objmgr_vdev *helper = hdd_mgmt_inject.helper_vdev;

	if (close_admission)
		wlan_vdev_mgmt_tx_helper_close_admission(helper);
	hdd_mgmt_inject.helper_vdev = NULL;
	hdd_mgmt_inject.helper_freq = 0;
	qdf_mem_zero(hdd_mgmt_inject.helper_mac,
		     sizeof(hdd_mgmt_inject.helper_mac));
	qdf_mem_zero(hdd_mgmt_inject.monitor_mac,
		     sizeof(hdd_mgmt_inject.monitor_mac));
	hdd_mgmt_inject.mac_handle = NULL;
	hdd_mgmt_inject.teardown_pending = false;
	hdd_mgmt_inject.teardown_retries = 0;
	hdd_mgmt_inject.submit_fail_streak = 0;
	hdd_mgmt_inject.submit_wedge_pending = false;
	hdd_mgmt_inject_clear_adapter_locked();
	wlan_objmgr_vdev_release_ref(helper, WLAN_HDD_ID_OBJ_MGR);
}

/*
 * Invalidate helper state for SSR/target-not-ready/module shutdown,
 * where recovery/module shutdown deletes host vdevs and drains
 * descriptors through pdev close: close helper TX admission, drop
 * the pointer and HDD reference, and record that SME delete/create
 * quarantine must be cleared (firmware state is being destroyed
 * wholesale; the generation bump makes a late delete response
 * harmless). The clear itself sleeps (cancel_work_sync) and must
 * run after the caller drops the lifecycle mutex -- see
 * quarantine_clear_pending. Never attempt an SME delete here.
 * Caller holds the lock and must call
 * hdd_mgmt_inject_quarantine_clear_if_pending() after unlocking.
 */
static void hdd_mgmt_inject_invalidate_locked(void)
{
	if (hdd_mgmt_inject.helper_vdev)
		hdd_mgmt_inject_drop_helper_locked(true);
	else {
		hdd_mgmt_inject.teardown_pending = false;
		hdd_mgmt_inject.teardown_retries = 0;
		hdd_mgmt_inject.submit_fail_streak = 0;
		hdd_mgmt_inject.submit_wedge_pending = false;
		hdd_mgmt_inject_clear_adapter_locked();
	}
	hdd_mgmt_inject_clear_pending_locked();
	hdd_mgmt_inject.quarantine_clear_pending = true;
}

/*
 * Settle a quarantine-clear debt recorded by invalidate, outside
 * the lifecycle mutex. The flag is claimed under the mutex so
 * concurrent settlers clear exactly once; the sleeping clear
 * itself runs unlocked.
 */
static void hdd_mgmt_inject_quarantine_clear_if_pending(void)
{
	bool owed;

	mutex_lock(&hdd_mgmt_inject.lock);
	owed = hdd_mgmt_inject.quarantine_clear_pending;
	hdd_mgmt_inject.quarantine_clear_pending = false;
	mutex_unlock(&hdd_mgmt_inject.lock);
	if (owed)
		sme_mgmt_tx_helper_quarantine_clear();
}

/*
 * Destroy the helper. Caller holds hdd_mgmt_inject.lock.
 *
 * On a retryable failure the helper is kept, admission stays closed
 * (teardown_pending) and a bounded delayed retry is scheduled here
 * so no caller can strand it -- unless module shutdown is in
 * progress, where scheduling work that could fire during/after
 * cds_close is exactly what shutdown exists to prevent; the
 * shutdown path then invalidates instead. On
 * QDF_STATUS_E_PENDING the SME delete was attempted but
 * unconfirmed: the pointer and HDD reference are dropped and the
 * delete is never retried (the create reference is already
 * released); SME blocks recreation while that delete is pending.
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
		hdd_mgmt_inject_drop_helper_locked(false);
		return status;
	}
	if (QDF_IS_STATUS_ERROR(status)) {
		/*
		 * Completions outstanding or stop incomplete: keep the
		 * helper (and its admission closed) rather than freeing
		 * state firmware/callbacks may still reference.
		 */
		hdd_mgmt_inject.teardown_pending = true;
		if (hdd_mgmt_inject_shutdown_snapshot(NULL)) {
			hdd_err("helper delete deferred %d inflight %d shutdown",
				status,
				atomic_read(&hdd_mgmt_inject.inflight));
		} else if (hdd_mgmt_inject.teardown_retries <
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
	hdd_mgmt_inject_drop_helper_locked(false);
	return QDF_STATUS_SUCCESS;
}

/*
 * Pick a helper MAC unused by any host vdev or peer. Candidates are
 * locally-administered unicast variants of the monitor MAC: flip
 * the LA bit (distinct from the monitor MAC even when it already
 * has the bit set), then XOR the last octet with a variant counter
 * until no vdev MAC and no peer MAC matches. Checking only against
 * the monitor MAC could collide with a STA/P2P vdev or a peer,
 * breaking peer-by-MAC self-peer lookup for the helper.
 * Caller holds the lock; objmgr lookups take and release their own
 * references.
 */
static bool hdd_mgmt_inject_pick_helper_mac_locked(
					struct hdd_adapter *adapter,
					uint8_t *mac_out)
{
	struct wlan_objmgr_psoc *psoc = adapter->hdd_ctx->psoc;
	unsigned int variant;

	if (!psoc)
		return false;
	for (variant = 0; variant < 256; variant++) {
		uint8_t candidate[QDF_MAC_ADDR_SIZE];
		struct wlan_objmgr_peer *peer;
		bool in_use = false;
		uint8_t vdev_id;

		qdf_mem_copy(candidate, adapter->mac_addr.bytes,
			     QDF_MAC_ADDR_SIZE);
		candidate[0] = (candidate[0] ^ 0x02) & ~0x01;
		candidate[QDF_MAC_ADDR_SIZE - 1] ^= (uint8_t)variant;
		if (!qdf_mem_cmp(candidate, adapter->mac_addr.bytes,
				 QDF_MAC_ADDR_SIZE))
			continue;
		for (vdev_id = 0; vdev_id < WLAN_UMAC_PSOC_MAX_VDEVS;
		     vdev_id++) {
			struct wlan_objmgr_vdev *vdev;

			vdev = wlan_objmgr_get_vdev_by_id_from_psoc(
					psoc, vdev_id, WLAN_HDD_ID_OBJ_MGR);
			if (!vdev)
				continue;
			in_use = !qdf_mem_cmp(vdev->vdev_mlme.macaddr,
					      candidate, QDF_MAC_ADDR_SIZE);
			wlan_objmgr_vdev_release_ref(vdev,
						     WLAN_HDD_ID_OBJ_MGR);
			if (in_use)
				break;
		}
		if (in_use)
			continue;
		peer = wlan_objmgr_get_peer_by_mac(psoc, candidate,
						   WLAN_HDD_ID_OBJ_MGR);
		if (peer) {
			wlan_objmgr_peer_release_ref(peer,
						     WLAN_HDD_ID_OBJ_MGR);
			continue;
		}
		qdf_mem_copy(mac_out, candidate, QDF_MAC_ADDR_SIZE);
		return true;
	}
	return false;
}

static QDF_STATUS hdd_mgmt_inject_ensure_helper_locked(
					struct hdd_adapter *adapter,
					uint32_t freq)
{
	struct wlan_vdev_create_params params = {0};
	struct wlan_channel channel = {0};
	struct wlan_objmgr_vdev *helper;
	uint32_t epoch;
	QDF_STATUS status;

	if (hdd_mgmt_inject.teardown_pending)
		return QDF_STATUS_E_BUSY;
	if (hdd_mgmt_inject_shutdown_snapshot(&epoch)) {
		hdd_err("helper creation refused: module shutdown");
		return QDF_STATUS_E_CANCELED;
	}
	if (!hdd_mgmt_inject_freq_tx_allowed_locked(adapter, freq)) {
		/*
		 * Regulatory state no longer permits TX initiation on
		 * this frequency (e.g. country change to passive/DFS
		 * without a monitor channel change): do not keep a
		 * ready helper for it either.
		 */
		if (hdd_mgmt_inject.helper_vdev &&
		    hdd_mgmt_inject.adapter == adapter)
			hdd_mgmt_inject_destroy_helper_locked();
		return QDF_STATUS_E_BUSY;
	}

	/*
	 * Ready key includes the monitor MAC (and the derived helper
	 * MAC stored at creation): if the monitor MAC changed, the
	 * existing helper's MAC may no longer be the unused LA
	 * variant of it, so recreate instead of reusing.
	 */
	if (hdd_mgmt_inject.helper_vdev &&
	    hdd_mgmt_inject.adapter == adapter &&
	    hdd_mgmt_inject.helper_freq == freq &&
	    !qdf_mem_cmp(hdd_mgmt_inject.monitor_mac,
			 adapter->mac_addr.bytes, QDF_MAC_ADDR_SIZE) &&
	    wlan_vdev_mgmt_tx_helper_is_ready(hdd_mgmt_inject.helper_vdev))
		return QDF_STATUS_SUCCESS;

	if (hdd_mgmt_inject.helper_vdev) {
		hdd_mgmt_inject_destroy_helper_locked();
		if (hdd_mgmt_inject.helper_vdev)
			return QDF_STATUS_E_BUSY;
	}

	/*
	 * MAC quarantine: a previous helper delete is unconfirmed
	 * (its FW peer may still exist) or a create failed after
	 * possible FW vdev/peer creation. Recreating now could
	 * collide with that stale FW state; block until the delete
	 * response arrives or SSR/module stop clears quarantine.
	 */
	/*
	 * An unsettled quarantine-clear debt means SME quarantine
	 * state is still uncleared and the sleeping clear cannot
	 * run under this mutex. Fail closed with E_BUSY (the
	 * ensure work settles the debt on exit; the next frame
	 * retries) instead of racing the clear into a create.
	 */
	if (hdd_mgmt_inject.quarantine_clear_pending) {
		hdd_err("helper creation blocked: quarantine clear owed");
		return QDF_STATUS_E_BUSY;
	}
	if (sme_mgmt_tx_helper_recreate_blocked()) {
		hdd_err("helper recreation blocked by quarantine");
		return QDF_STATUS_E_BUSY;
	}

	params.opmode = QDF_STA_MODE;
	if (!hdd_mgmt_inject_pick_helper_mac_locked(adapter,
						    params.macaddr)) {
		hdd_err("no unused locally-administered helper MAC");
		return QDF_STATUS_E_FAILURE;
	}
	qdf_mem_copy(params.mataddr, params.macaddr, QDF_MAC_ADDR_SIZE);

	helper = sme_vdev_create_mgmt_tx_helper(
					adapter->hdd_ctx->mac_handle, &params);
	if (!helper) {
		hdd_err("failed to create mgmt tx helper vdev");
		return QDF_STATUS_E_FAILURE;
	}
	/*
	 * Take HDD's own reference before publishing the pointer:
	 * from here on helper_vdev non-NULL means this reference is
	 * held and released exactly once by drop_helper_locked().
	 */
	status = wlan_objmgr_vdev_try_get_ref(helper, WLAN_HDD_ID_OBJ_MGR);
	if (QDF_IS_STATUS_ERROR(status)) {
		QDF_STATUS del_status;

		hdd_err("failed to reference helper vdev: %d", status);
		del_status = sme_vdev_delete_mgmt_tx_helper(
				adapter->hdd_ctx->mac_handle, helper,
				HDD_MGMT_INJECT_TX_TIMEOUT_MS,
				HDD_MGMT_INJECT_STOP_TIMEOUT_MS,
				HDD_MGMT_INJECT_DELETE_TIMEOUT_MS);
		if (QDF_IS_STATUS_ERROR(del_status) &&
		    del_status != QDF_STATUS_E_PENDING) {
			/*
			 * Delete not confirmed and HDD holds no
			 * reference/pointer to retry with, while FW
			 * vdev/peer state may still exist. Success
			 * means confirmed gone and E_PENDING means
			 * SME pending/quarantine already blocks
			 * recreation; anything else must quarantine
			 * explicitly or recreation could collide.
			 */
			hdd_err("helper delete after ref failure "
				"unconfirmed: %d; quarantining",
				del_status);
			sme_mgmt_tx_helper_quarantine(params.macaddr);
		}
		return status;
	}
	hdd_mgmt_inject_set_adapter_locked(adapter);
	hdd_mgmt_inject.mac_handle = adapter->hdd_ctx->mac_handle;
	hdd_mgmt_inject.helper_vdev = helper;
	hdd_mgmt_inject.helper_freq = 0;
	qdf_mem_copy(hdd_mgmt_inject.helper_mac, params.macaddr,
		     QDF_MAC_ADDR_SIZE);
	qdf_mem_copy(hdd_mgmt_inject.monitor_mac, adapter->mac_addr.bytes,
		     QDF_MAC_ADDR_SIZE);

	/*
	 * Create slept: module shutdown/SSR/teardown may have closed
	 * admission and bumped the epoch meanwhile (their work
	 * cancellation is waiting on this ensure work). Never
	 * publish a helper into that teardown; destroy it here
	 * while the target is still up, or invalidate if it is not.
	 */
	if (hdd_mgmt_inject_shutdown_snapshot(NULL) ||
	    hdd_mgmt_inject_epoch_changed(epoch)) {
		hdd_err("helper creation superseded by teardown/shutdown");
		if (hdd_mgmt_inject_target_usable())
			hdd_mgmt_inject_destroy_helper_locked();
		else
			hdd_mgmt_inject_invalidate_locked();
		return QDF_STATUS_E_CANCELED;
	}

	channel.ch_freq = freq;
	channel.ch_width = CH_WIDTH_20MHZ;
	channel.ch_cfreq1 = freq;
	status = wlan_vdev_mgmt_tx_helper_start_and_wait(
					helper, &channel,
					HDD_MGMT_INJECT_START_TIMEOUT_MS);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_err("helper start failed status %d freq %u", status, freq);
		if (hdd_mgmt_inject_target_usable())
			hdd_mgmt_inject_destroy_helper_locked();
		else
			hdd_mgmt_inject_invalidate_locked();
		return status;
	}
	if (hdd_mgmt_inject_shutdown_snapshot(NULL) ||
	    hdd_mgmt_inject_epoch_changed(epoch)) {
		hdd_err("helper start superseded by teardown/shutdown");
		if (hdd_mgmt_inject_target_usable())
			hdd_mgmt_inject_destroy_helper_locked();
		else
			hdd_mgmt_inject_invalidate_locked();
		return QDF_STATUS_E_CANCELED;
	}

	hdd_mgmt_inject.helper_freq = freq;
	hdd_info("mgmt tx helper ready vdev %u freq %u mac "
		 QDF_MAC_ADDR_FMT, wlan_vdev_get_id(helper), freq,
		 QDF_MAC_ADDR_REF(hdd_mgmt_inject.helper_mac));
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
	/* Drop a pending ensure stranded on a stale channel. */
	if (hdd_mgmt_inject.pending_adapter &&
	    hdd_mgmt_inject.pending_freq !=
		    hdd_mgmt_inject.pending_adapter->mon_chan_freq)
		return false;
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

	/*
	 * Settle any quarantine-clear debt before taking the
	 * lifecycle mutex (the clear sleeps in cancel_work_sync
	 * and must run unlocked), so this run's create attempt is
	 * not spuriously E_BUSY-blocked by a debt an earlier
	 * invalidate recorded. Every exit below settles again for
	 * a debt recorded during this run (invalidate in ensure/
	 * destroy), instead of only the final exit.
	 */
	hdd_mgmt_inject_quarantine_clear_if_pending();
	mutex_lock(&hdd_mgmt_inject.lock);
	if (hdd_mgmt_inject_shutdown_snapshot(NULL)) {
		/*
		 * Module shutdown: never create, and do not run a
		 * teardown retry either -- shutdown cancels this work
		 * and then deletes/invalidates the helper itself
		 * before cds_post_disable()/cds_close().
		 */
		hdd_mgmt_inject_clear_pending_locked();
		goto out;
	}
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
		goto out;
	}
	if (hdd_mgmt_inject.submit_wedge_pending) {
		/*
		 * Submit-failure wedge: the helper reports ready but
		 * submissions keep failing (peer lost/collided).
		 * Destroy it here (the lifecycle sleeper, not the TX
		 * worker) and fall through to recreate from the
		 * pending request recorded when the wedge tripped.
		 * Destroy even if that pending request went stale;
		 * the pending check below then just drops it. If
		 * destroy defers (teardown retry scheduled), do not
		 * recreate in this run.
		 */
		hdd_mgmt_inject.submit_wedge_pending = false;
		if (!hdd_mgmt_inject_target_usable()) {
			hdd_mgmt_inject_clear_pending_locked();
			goto out;
		}
		if (hdd_mgmt_inject.helper_vdev) {
			hdd_err("destroying submit-wedged helper for "
				"recreation");
			hdd_mgmt_inject_destroy_helper_locked();
		}
		if (hdd_mgmt_inject.helper_vdev) {
			hdd_mgmt_inject_clear_pending_locked();
			goto out;
		}
	}
	if (!hdd_mgmt_inject_target_usable() ||
	    !hdd_mgmt_inject_pending_valid_locked()) {
		hdd_mgmt_inject_clear_pending_locked();
		goto out;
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
out:
	mutex_unlock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_quarantine_clear_if_pending();
}

static bool hdd_mgmt_inject_helper_ready_locked(struct hdd_adapter *adapter,
						uint32_t freq)
{
	return hdd_mgmt_inject.helper_vdev &&
	       !hdd_mgmt_inject.teardown_pending &&
	       hdd_mgmt_inject.adapter == adapter &&
	       hdd_mgmt_inject.helper_freq == freq &&
	       !qdf_mem_cmp(hdd_mgmt_inject.monitor_mac,
			    adapter->mac_addr.bytes, QDF_MAC_ADDR_SIZE) &&
	       wlan_vdev_mgmt_tx_helper_is_ready(hdd_mgmt_inject.helper_vdev);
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
	if (hdd_mgmt_inject.teardown_pending ||
	    hdd_mgmt_inject_shutdown_snapshot(NULL))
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
		if (!hdd_mgmt_inject_target_usable()) {
			/*
			 * SSR/reinit/load window: the firmware helper
			 * is gone (or not yet creatable) and recovery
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
					true, false);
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
		if (!hdd_mgmt_inject_freq_tx_allowed_locked(adapter,
							   cb->freq)) {
			atomic64_inc(&hdd_mgmt_inject.dropped_not_ready);
			/*
			 * Regulatory state now forbids TX initiation on
			 * this frequency (e.g. country change made it
			 * passive/DFS without a channel change): a
			 * helper still started on it must not linger
			 * as a transmitting vdev there. Schedule its
			 * destroy through ensure work (teardown wins
			 * there); frames keep dropping not-ready.
			 * The ensure-helper path already destroys on
			 * reg refusal, but tx_work never scheduled it.
			 */
			if (hdd_mgmt_inject.helper_vdev &&
			    hdd_mgmt_inject.adapter == adapter &&
			    hdd_mgmt_inject.helper_freq == cb->freq &&
			    !hdd_mgmt_inject.teardown_pending &&
			    !hdd_mgmt_inject_shutdown_snapshot(NULL)) {
				hdd_mgmt_inject.teardown_pending = true;
				hdd_mgmt_inject.teardown_retries = 0;
				schedule_delayed_work(
					&hdd_mgmt_inject.ensure_work, 0);
				hdd_err("helper reg-refused freq %u destroy",
					cb->freq);
			}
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
			if (++hdd_mgmt_inject.submit_fail_streak >=
			    HDD_MGMT_INJECT_SUBMIT_FAIL_MAX &&
			    !hdd_mgmt_inject.submit_wedge_pending &&
			    !hdd_mgmt_inject.teardown_pending &&
			    !hdd_mgmt_inject_shutdown_snapshot(NULL)) {
				/*
				 * Helper reports ready but every
				 * submission fails: trip the wedge
				 * and let ensure work destroy/recreate
				 * it after a delay (see the define).
				 * Record pending directly so the
				 * delayed schedule is not replaced by
				 * schedule_ensure's zero delay.
				 */
				hdd_mgmt_inject.submit_fail_streak = 0;
				hdd_mgmt_inject.submit_wedge_pending = true;
				hdd_mgmt_inject_set_pending_locked(adapter,
								  cb->freq);
				schedule_delayed_work(
					&hdd_mgmt_inject.ensure_work,
					msecs_to_jiffies(
					HDD_MGMT_INJECT_SUBMIT_RECREATE_DELAY_MS));
				hdd_err("mgmt tx submit wedge: scheduling "
					"helper destroy/recreate");
			}
			goto drop;
		}
		/* nbuf ownership transferred to completion lifecycle */
		hdd_mgmt_inject.submit_fail_streak = 0;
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
	hdd_mgmt_inject_quarantine_clear_if_pending();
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
	    !hdd_mgmt_inject.shutdown && hdd_mgmt_inject_target_usable())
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

void hdd_mon_mgmt_inject_admission_open(struct hdd_adapter *adapter)
{
	unsigned long flags;

	/*
	 * Reopen admission after a teardown/SSR/shutdown close:
	 * clear the shutdown flag and any SSR-closed state. The
	 * epoch is not bumped: frames queued before the close were
	 * purged then, and any batch detached by the worker still
	 * carries the old epoch and drops as stale.
	 *
	 * Do NOT clear the adapter's monitor channel here: teardown
	 * already cleared the stale confirmed channel, and a
	 * channel set while the interface was down (set-then-up,
	 * the normal iw sequence) presets mon_chan_freq for this
	 * open -- clearing it would drop every injection until
	 * the channel is set again.
	 */
	spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
	hdd_mgmt_inject.admission = HDD_MGMT_INJECT_ADMISSION_OPEN;
	hdd_mgmt_inject.shutdown = false;
	spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock, flags);
}

void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter)
{
	bool other_owner;

	/*
	 * Owner-aware stop: if another adapter owns the helper or
	 * a pending ensure, this stop must not close the global
	 * admission, purge the owner's frames, cancel its works
	 * or destroy its helper. Clear only the stopping
	 * adapter's confirmed channel, purge only its queued
	 * frames, and reschedule a stranded teardown retry (its
	 * retry work may have been cancelled by an earlier full
	 * teardown) so the closing helper is not left stranded.
	 */
	/*
	 * Hold the lifecycle mutex across the owner check AND the
	 * admission close below: helper publication and pending
	 * recording both happen under this mutex (ensure/TX work),
	 * so no other adapter can become owner in between. The
	 * previous check-unlock-close sequence let a racing adapter
	 * create/record ownership after the check, after which this
	 * stop closed admission, purged its frames and cancelled
	 * its works -- a cross-adapter injection kill. The close
	 * itself never sleeps and is already called under this
	 * mutex by the TX worker's target-down path; only the work
	 * cancellation must stay outside it.
	 */
	mutex_lock(&hdd_mgmt_inject.lock);
	other_owner = (hdd_mgmt_inject.helper_vdev &&
		       hdd_mgmt_inject.adapter != adapter) ||
		      (hdd_mgmt_inject.pending_adapter &&
		       hdd_mgmt_inject.pending_adapter != adapter);
	if (!other_owner) {
		adapter->mon_chan_freq = 0;
		adapter->mon_bandwidth = 0;
		hdd_mgmt_inject_close_and_purge(
				HDD_MGMT_INJECT_ADMISSION_CLOSED_TEARDOWN,
				false, false);
	}
	mutex_unlock(&hdd_mgmt_inject.lock);
	if (other_owner) {
		adapter->mon_chan_freq = 0;
		adapter->mon_bandwidth = 0;
		hdd_mgmt_inject_purge_adapter_frames(adapter);
		mutex_lock(&hdd_mgmt_inject.lock);
		if (hdd_mgmt_inject.teardown_pending &&
		    hdd_mgmt_inject.helper_vdev &&
		    hdd_mgmt_inject.adapter != adapter &&
		    !hdd_mgmt_inject_shutdown_snapshot(NULL)) {
			hdd_mgmt_inject.teardown_retries = 0;
			schedule_delayed_work(&hdd_mgmt_inject.ensure_work,
					      0);
		}
		mutex_unlock(&hdd_mgmt_inject.lock);
		hdd_mgmt_inject_quarantine_clear_if_pending();
		return;
	}

	/*
	 * Admission was closed and the queue purged under the
	 * lifecycle mutex above (single global helper and queue;
	 * monitor open reopens admission). Cancel both works
	 * WITHOUT holding the mutex: the TX worker and ensure work
	 * take it, so cancelling under it would deadlock.
	 * cancel_work_sync() also waits out a worker that
	 * rescheduled itself, and the close above prevents any new
	 * schedule after the cancel (stale-epoch batch frames drop
	 * without scheduling). The stopping adapter's channel was
	 * cleared before the close, so no new frame can snapshot a
	 * stale channel and queue (xmit drops on zero frequency
	 * regardless).
	 */
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	cancel_work_sync(&hdd_mgmt_inject.tx_work);
	mutex_lock(&hdd_mgmt_inject.lock);
	/*
	 * A different adapter may have reopened admission and
	 * become owner while the works were being cancelled
	 * (monitor open is not serialised with this stop). Its
	 * pending ensure is legitimate, not stranded: keep it and
	 * reschedule the works the cancels may have dropped,
	 * instead of killing the new owner's injection. A pending
	 * ensure for the stopping adapter (or none) is stranded
	 * against the closed admission: drop it; a later frame
	 * after reopen re-records it.
	 */
	{
		unsigned long flags;
		bool admission_open;

		spin_lock_irqsave(&hdd_mgmt_inject.queue_lock, flags);
		admission_open = hdd_mgmt_inject.admission ==
				 HDD_MGMT_INJECT_ADMISSION_OPEN;
		spin_unlock_irqrestore(&hdd_mgmt_inject.queue_lock,
				       flags);
		/*
		 * Frames queued by a reopening owner may have had
		 * their TX schedule cancelled above; an empty or
		 * stale-epoch run drops harmlessly.
		 */
		if (admission_open)
			schedule_work(&hdd_mgmt_inject.tx_work);
		if (admission_open &&
		    hdd_mgmt_inject.pending_adapter &&
		    hdd_mgmt_inject.pending_adapter != adapter)
			schedule_delayed_work(
					&hdd_mgmt_inject.ensure_work, 0);
		else
			hdd_mgmt_inject_clear_pending_locked();
	}
	if (!cds_is_target_ready() &&
	    !(hdd_mgmt_inject.helper_vdev &&
	      hdd_mgmt_inject.adapter != adapter)) {
		/*
		 * Firmware is down (SSR/unload): STOP/DELETE responses may
		 * never arrive and recovery shutdown deletes host vdevs.
		 * Invalidate instead of attempting an SME delete.
		 */
		hdd_mgmt_inject_invalidate_locked();
		mutex_unlock(&hdd_mgmt_inject.lock);
		hdd_mgmt_inject_quarantine_clear_if_pending();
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
		if (!hdd_mgmt_inject_shutdown_snapshot(NULL))
			schedule_delayed_work(&hdd_mgmt_inject.ensure_work,
					      0);
	}
	mutex_unlock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_quarantine_clear_if_pending();
}

void hdd_mon_mgmt_inject_mac_changed(struct hdd_adapter *adapter)
{
	bool owner;

	/*
	 * Only the adapter that owns the helper (or has a pending
	 * ensure) may tear it down on a MAC change. The helper is
	 * a single global; an unrelated monitor adapter changing
	 * its MAC must not close admission, purge the queue and
	 * destroy another adapter's helper.
	 */
	mutex_lock(&hdd_mgmt_inject.lock);
	owner = hdd_mgmt_inject.adapter == adapter ||
		hdd_mgmt_inject.pending_adapter == adapter;
	mutex_unlock(&hdd_mgmt_inject.lock);
	if (owner)
		hdd_mon_mgmt_inject_teardown(adapter);
}

void hdd_mon_mgmt_inject_channel_changed(struct hdd_adapter *adapter)
{
	mutex_lock(&hdd_mgmt_inject.lock);
	/*
	 * Invalidate a pending ensure for the old channel even when
	 * no helper exists yet: otherwise the ensure work would
	 * create/start the helper on the stale frequency after the
	 * monitor moved, stranding an MCC vdev until next TX.
	 */
	if (hdd_mgmt_inject.pending_adapter == adapter &&
	    hdd_mgmt_inject.pending_freq != adapter->mon_chan_freq)
		hdd_mgmt_inject_clear_pending_locked();
	if (hdd_mgmt_inject.helper_vdev &&
	    hdd_mgmt_inject.adapter == adapter &&
	    hdd_mgmt_inject.helper_freq != adapter->mon_chan_freq) {
		hdd_mgmt_inject.teardown_retries = 0;
		hdd_mgmt_inject_destroy_helper_locked();
	}
	mutex_unlock(&hdd_mgmt_inject.lock);
}

void hdd_mon_mgmt_inject_shutdown(void)
{
	/*
	 * Module-stop hook (unload, mode change, idle stop, SSR
	 * stop): hdd_stop_all_adapters() does not run __hdd_stop(),
	 * and adapter cleanup after cds_close() can only invalidate,
	 * so without this the helper and any deferred ensure retry
	 * would survive into cds_post_disable()/cds_close() with a
	 * stale mac_handle/helper pointer. Close admission, set
	 * shutdown and bump the epoch first (a running ensure work
	 * sleeping in create/start observes it and destroys what it
	 * created), cancel both works without holding the lifecycle
	 * mutex (Group B deadlock rule), then delete the helper
	 * while the target is still ready, or invalidate when it is
	 * not. No retry work is scheduled from here: a failed delete
	 * is invalidated (admission closed, HDD reference dropped,
	 * quarantine cleared) because generic module shutdown is
	 * about to destroy host/FW vdev state wholesale anyway.
	 * Idempotent; monitor open clears shutdown.
	 */
	hdd_mgmt_inject_close_and_purge(
				HDD_MGMT_INJECT_ADMISSION_CLOSED_TEARDOWN,
				false, true);
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	cancel_work_sync(&hdd_mgmt_inject.tx_work);
	mutex_lock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_clear_pending_locked();
	if (hdd_mgmt_inject.helper_vdev && cds_is_target_ready()) {
		hdd_mgmt_inject.teardown_pending = true;
		hdd_mgmt_inject.teardown_retries = 0;
		hdd_mgmt_inject_destroy_helper_locked();
		if (hdd_mgmt_inject.helper_vdev)
			hdd_err("helper delete failed at module shutdown; "
				"invalidating for generic shutdown");
	}
	hdd_mgmt_inject_invalidate_locked();
	mutex_unlock(&hdd_mgmt_inject.lock);
	/* Before cds_post_disable()/cds_close(), but unlocked. */
	hdd_mgmt_inject_quarantine_clear_if_pending();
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
				HDD_MGMT_INJECT_ADMISSION_CLOSED_SSR,
				false, false);
	cancel_delayed_work_sync(&hdd_mgmt_inject.ensure_work);
	cancel_work_sync(&hdd_mgmt_inject.tx_work);
	mutex_lock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_invalidate_locked();
	mutex_unlock(&hdd_mgmt_inject.lock);
	hdd_mgmt_inject_quarantine_clear_if_pending();
}

#endif /* FEATURE_MONITOR_MODE_SUPPORT */
