/*
 * Copyright (c) 2016-2019 The Linux Foundation. All rights reserved.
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

#ifndef _WLAN_MGMT_TXRX_MAIN_I_H_
#define _WLAN_MGMT_TXRX_MAIN_I_H_

/**
 * DOC:  wlan_mgmt_txrx_main_i.h
 *
 * management tx/rx layer private API and structures
 *
 */

#include "wlan_mgmt_txrx_utils_api.h"
#include "wlan_objmgr_cmn.h"
#include "qdf_list.h"
#include "qdf_event.h"
#include "wlan_objmgr_pdev_obj.h"
#include "wlan_objmgr_vdev_obj.h"
#include "wlan_objmgr_peer_obj.h"


#define IEEE80211_FC0_TYPE_MASK             0x0c
#define IEEE80211_FC0_SUBTYPE_MASK          0xf0
#define IEEE80211_FC0_TYPE_MGT              0x00

/**
 * mgmt_wakelock_reason - reasons mgmt_txrx might hold a wakelock
 * @MGMT_TXRX_WAKELOCK_REASON_TX_CMP - wait for mgmt_tx_complete event
 */
enum mgmt_txrx_wakelock_reason {
	MGMT_TXRX_WAKELOCK_REASON_TX_CMP
};

/* timeout to wait for management_tx_complete event from firmware */
#define MGMT_TXRX_WAKELOCK_TIMEOUT_TX_CMP 300

/*
 * generic definitions for IEEE 802.11 frames
 */
struct ieee80211_frame {
	uint8_t i_fc[2];
	uint8_t i_dur[2];
	union {
		struct {
			uint8_t i_addr1[QDF_MAC_ADDR_SIZE];
			uint8_t i_addr2[QDF_MAC_ADDR_SIZE];
			uint8_t i_addr3[QDF_MAC_ADDR_SIZE];
		};
		uint8_t i_addr_all[3 * QDF_MAC_ADDR_SIZE];
	};
	uint8_t i_seq[2];
	/* possibly followed by addr4[QDF_MAC_ADDR_SIZE]; */
	/* see below */
} __packed;


/**
 * enum mgmt_txrx_desc_state - descriptor lifecycle state
 *
 * All transitions happen under mgmt_desc_pool_t.desc_pool_lock.
 *
 * FREE:        on the free list, no owner, fields cleared.
 * ACTIVE:      allocated by submission; fields fully populated
 *              before the state is published, descriptor owns the
 *              peer reference and (until completion) the nbuf.
 * COMPLETING:  claimed by exactly one retirement path (firmware
 *              completion, pdev-close or vdev-drain synthetic
 *              retirement). The claim winner exclusively owns the
 *              snapshot contents; no other path may read or modify
 *              context/nbuf/peer through the descriptor.
 * QUARANTINED: terminal. Synthetically retired without a proven
 *              DMA fence; never on the free list, never claimable,
 *              so a stale firmware completion carrying only the
 *              numeric ID can never retire an unrelated frame.
 *              Persists across pool recreation.
 *
 * Transitions: FREE->ACTIVE (desc_get), ACTIVE->COMPLETING
 * (desc_claim), COMPLETING->FREE (desc_put after firmware
 * completion), COMPLETING->QUARANTINED (desc_quarantine, then
 * desc_put only clears fields), ACTIVE->FREE
 * (desc_put_submitting on synchronous submission failure,
 * sequence-guarded so it can never retire a descriptor a
 * completion claim already owns or a reallocated incarnation).
 */
enum mgmt_txrx_desc_state {
	MGMT_TXRX_DESC_FREE = 0,
	MGMT_TXRX_DESC_ACTIVE,
	MGMT_TXRX_DESC_COMPLETING,
	MGMT_TXRX_DESC_QUARANTINED,
};

/**
 * struct mgmt_txrx_desc_elem_t - element in mgmt desc pool linked list
 * @entry:             list entry, valid only in FREE state
 * @tx_dwnld_cmpl_cb:  dma completion callback function pointer
 * @tx_ota_cmpl_cb:    ota completion callback function pointer
 * @nbuf:              frame  buffer
 * @desc_id:           descriptor id
 * @peer:              peer who wants to send this frame; descriptor
 *                     holds a WLAN_MGMT_NB_ID reference while ACTIVE
 * @vdev:              submitting vdev, pointer-identity match only;
 *                     never dereferenced through the descriptor
 * @context:           caller component specific context
 * @vdev_id:           vdev id
 * @state:             enum mgmt_txrx_desc_state, pool-lock protected
 * @submitting:        ACTIVE but mgmt_tx_send() has not returned
 *                     yet; synthetic (vdev-drain / closed-pool)
 *                     claims must reject it. Pool-lock protected.
 * @send_started:      submitter has verified this incarnation
 *                     and is about to enter mgmt_tx_send(), the
 *                     first point at which the desc_id can reach
 *                     firmware (sole send op is WMI-only, HTT
 *                     fail-closed). A firmware claim while
 *                     @submitting && !@send_started is therefore
 *                     provably a duplicate/stale completion for
 *                     a previous incarnation and must be
 *                     rejected, or it would free the new
 *                     incarnation's nbuf/context before the
 *                     submitter sends them. Pool-lock protected;
 *                     reset on get/put/claim/init.
 * @submit_seq:        incarnation counter, bumped by desc_get;
 *                     lets the submitter clear @submitting and
 *                     retire on synchronous submission failure
 *                     only for its own incarnation, even if a
 *                     firmware completion already claimed,
 *                     retired or reallocated the slot.
 *                     Pool-lock protected.
 */
struct mgmt_txrx_desc_elem_t {
	qdf_list_node_t entry;
	mgmt_tx_download_comp_cb tx_dwnld_cmpl_cb;
	mgmt_ota_comp_cb  tx_ota_cmpl_cb;
	qdf_nbuf_t nbuf;
	uint32_t desc_id;
	struct wlan_objmgr_peer *peer;
	struct wlan_objmgr_vdev *vdev;
	void *context;
	uint8_t vdev_id;
	enum mgmt_txrx_desc_state state;
	bool submitting;
	bool send_started;
	uint32_t submit_seq;
};

/**
 * struct mgmt_desc_pool_t - linked list mgmt desc pool
 * @free_list:            linked list of FREE descriptors only
 * @pool:                 descriptor array, MGMT_DESC_POOL_MAX entries
 * @desc_pool_lock:       serializes state transitions, free list,
 *                        closing gate and user count; never held
 *                        across callbacks or sleeps
 * @quarantined:          count of QUARANTINED descriptors
 * @closing:              admission gate; once set, no new pool
 *                        users (submission, completion claim,
 *                        accessors) are admitted
 * @teardown_refs:       teardown holders between
 *                        pool_close_and_drain() (increment) and
 *                        pool_close_complete() (decrement, after
 *                        that holder's synthetic retirement);
 *                        reopen refuses while nonzero. A count,
 *                        not a flag: with concurrent closers one
 *                        holder finishing must not re-admit users
 *                        while another is still retiring.
 *                        Pool deinit deliberately never drops
 *                        its reference (context is freed).
 * @detached:            set by ctx_detach(), never cleared;
 *                        a detached pool must never reopen or
 *                        admit users again, regardless of
 *                        teardown_refs reaching zero.
 * @active_users:         lifetime references held by in-flight
 *                        users; teardown waits for zero before
 *                        freeing pool, lock or containing context
 * @users_drained:        signalled (wake-all) when active_users
 *                        reaches zero while closing; reset only
 *                        on the open->closing transition, which
 *                        reopen gating (see @closers) orders after
 *                        every waiter of the previous cycle exited
 * @closers:              threads inside pool_close_and_drain();
 *                        reopen refuses while nonzero so the
 *                        drained event is never reset under a
 *                        woken-but-not-yet-exited waiter
 * @fetch_refs:           lifetime references held by fetch-based
 *                        close/reopen wrappers (not admission:
 *                        they must work on a closing pool); pool
 *                        deinit waits for zero before freeing.
 *                        Separate from @active_users so a closer
 *                        never waits for itself
 * @fetch_drained:        signalled (wake-all) when fetch_refs
 *                        reaches zero; reset by deinit under the
 *                        pool lock before waiting (only waiter)
 * @wakelock_held:        desired runtime-PM/wakelock state:
 *                        true while any descriptor is
 *                        outstanding. Pool-lock protected.
 * @wakelock_pm_applied:  state actually applied to the
 *                        runtime-PM lock/wakelock by
 *                        mgmt_txrx_pool_wakelock_sync();
 *                        claimed under both locks before the
 *                        PM calls, which run under
 *                        @wakelock_pm_lock only.
 * @wakelock_pm_lock:     serializes PM/wakelock transition
 *                        application (prevent/allow, timeout
 *                        acquire/relax) against rechecking
 *                        @wakelock_held, so a delayed allow
 *                        can never overtake a newer prevent.
 *                        Lock order: wakelock_pm_lock ->
 *                        desc_pool_lock (brief recheck only);
 *                        never the reverse, and desc_pool_lock
 *                        is never held across a PM call.
 */
struct mgmt_desc_pool_t {
	qdf_list_t free_list;
	struct mgmt_txrx_desc_elem_t *pool;
	qdf_spinlock_t desc_pool_lock;
	uint32_t quarantined;
	bool closing;
	uint32_t teardown_refs;
	bool detached;
	uint32_t active_users;
	qdf_event_t users_drained;
	uint32_t closers;
	uint32_t fetch_refs;
	qdf_event_t fetch_drained;
	bool wakelock_held;
	bool wakelock_pm_applied;
	qdf_spinlock_t wakelock_pm_lock;
};

/**
 * struct mgmt_rx_handler - structure for storing rx cb
 * @comp_id:      component id
 * @rx_cb:        rx callback for the mgmt. frame
 * @next:         pointer to next rx cb structure
 */
struct mgmt_rx_handler {
	enum wlan_umac_comp_id comp_id;
	mgmt_frame_rx_callback rx_cb;
	struct mgmt_rx_handler *next;
};

/**
 * struct txrx_stats - txrx stats for mgmt frames
 * @pkts_success:       no. of packets successfully txed/rcvd
 * @pkts_fail:          no. of packets unsuccessfully txed/rcvd
 * @bytes_success:      no. of bytes successfully txed/rcvd
 * @bytes_fail:         no. of bytes successfully txed/rcvd
 * @assoc_req_rcvd:     no. of assoc requests rcvd
 * @assoc_rsp_rcvd:     no. of assoc responses rcvd
 * @reassoc_req_rcvd:   no. of reassoc requests rcvd
 * @reassoc_rsp_rcvd:   no. of reassoc responses rcvd
 * @probe_req_rcvd:     no. of probe requests rcvd
 * @prob_resp_rcvd:     no. of probe responses rcvd
 * @beacon_rcvd:        no. of beacons rcvd
 * @atim_rcvd:          no. of ATIMs rcvd
 * @disassoc_rcvd:      no. of disassocs rcvd
 * @auth_rcvd:          no. of auths rcvd
 * @deauth_rcvd:        no. of deauths rcvd
 * @action_rcvd:        no. of action frames rcvd
 * @action_no_ack_rcvd: no. of action frames with no ack rcvd
 */
struct txrx_stats {
	uint64_t pkts_success;
	uint64_t pkts_fail;
	uint64_t bytes_success;
	uint64_t bytes_fail;
	uint64_t assoc_req_rcvd;
	uint64_t assoc_rsp_rcvd;
	uint64_t reassoc_req_rcvd;
	uint64_t reassoc_rsp_rcvd;
	uint64_t probe_req_rcvd;
	uint64_t prob_resp_rcvd;
	uint64_t beacon_rcvd;
	uint64_t atim_rcvd;
	uint64_t disassoc_rcvd;
	uint64_t auth_rcvd;
	uint64_t deauth_rcvd;
	uint64_t action_rcvd;
	uint64_t action_no_ack_rcvd;
};

/**
 * struct mgmt_txrx_stats_t - mgmt txrx stats
 * @mgmt_tx_stats:      mgmt tx stats
 * @mgmt_rx_stats:      mgmt rx stats
 * @ota_comp:           no. of ota completions rcvd
 * @dma_comp:           no. of dma completions rcvd
 */
struct mgmt_txrx_stats_t {
	struct txrx_stats mgmt_tx_stats;
	struct txrx_stats mgmt_rx_stats;
	uint64_t ota_comp;
	uint64_t dma_comp;
};

/**
 * struct mgmt_txrx_priv_psoc_context - mgmt txrx private psoc context
 * @psoc:                psoc context
 * @mgmt_rx_comp_cb:     array of pointers of mgmt rx cbs
 * @mgmt_txrx_psoc_ctx_lock:  mgmt txrx psoc ctx lock
 */
struct mgmt_txrx_priv_psoc_context {
	struct wlan_objmgr_psoc *psoc;
	struct mgmt_rx_handler *mgmt_rx_comp_cb[MGMT_MAX_FRAME_TYPE];
	qdf_spinlock_t mgmt_txrx_psoc_ctx_lock;
};

/**
 * struct mgmt_txrx_priv_context_dev - mgmt txrx private context
 * @pdev:     pdev context
 * @mgmt_desc_pool:   pointer to mgmt desc. pool
 * @mgmt_txrx_stats:  pointer to mgmt txrx stats
 * @wakelock_tx_cmp:  mgmt tx complete wake lock
 * @wakelock_tx_runtime_cmp: mgmt tx runtime complete wake lock
 */
struct mgmt_txrx_priv_pdev_context {
	struct wlan_objmgr_pdev *pdev;
	struct mgmt_desc_pool_t mgmt_desc_pool;
	struct mgmt_txrx_stats_t *mgmt_txrx_stats;
	qdf_wake_lock_t wakelock_tx_cmp;
	qdf_runtime_lock_t wakelock_tx_runtime_cmp;
};


/**
 * wlan_mgmt_txrx_desc_pool_init() - initializes mgmt. desc. pool
 * @mgmt_txrx_pdev_ctx: mgmt txrx pdev context
 *
 * This function initializes the mgmt descriptor pool.
 *
 * Return: QDF_STATUS_SUCCESS - in case of success
 */
/* One-time module-static lock init; see main.c. */
void wlan_mgmt_txrx_static_locks_init(void);

QDF_STATUS wlan_mgmt_txrx_desc_pool_init(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);

/**
 * wlan_mgmt_txrx_desc_pool_deinit() - deinitializes mgmt. desc. pool
 * @mgmt_txrx_pdev_ctx: mgmt txrx pdev context
 *
 * This function deinitializes the mgmt descriptor pool.
 *
 * Return: void
 */
void wlan_mgmt_txrx_desc_pool_deinit(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);

/**
 * wlan_mgmt_txrx_ctx_get() - fetch pdev context with lifetime ref
 * @pdev: pdev context
 *
 * Atomically (w.r.t. context detach) fetches the mgmt_txrx pdev
 * context and takes a pool lifetime reference. Returns NULL if
 * the context is detached or the pool is closing. Every
 * successful get must be paired with wlan_mgmt_txrx_ctx_put()
 * after the caller stops touching pool/descriptor/context.
 * A successful claim transfers its reference to the snapshot;
 * retire releases it.
 */
struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_ctx_get(struct wlan_objmgr_pdev *pdev);
void wlan_mgmt_txrx_ctx_put(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);

/*
 * Detach the context from the pdev and close pool admission,
 * atomically w.r.t. wlan_mgmt_txrx_ctx_get(). Sets the pool's
 * detached flag, which is never cleared: the pool can never
 * reopen or admit users again. Returns the context (or NULL);
 * caller then deinitializes the pool, which waits for in-flight
 * users before freeing anything.
 */
struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_ctx_detach(struct wlan_objmgr_pdev *pdev);

/*
 * Close admission and wait (sleeping, no locks held) until all
 * in-flight pool users finish. After return, no completion,
 * submission or accessor can be running or start; ACTIVE
 * descriptors may then be synthetically retired by the caller
 * through the internal claim path. Pool stays closing until
 * wlan_mgmt_txrx_pool_reopen(). Takes a teardown reference
 * (teardown_refs++) that the caller must drop with exactly one
 * wlan_mgmt_txrx_pool_close_complete() after its synthetic
 * retirement; pool deinit is the sole exception (it frees the
 * context, which must never reopen).
 */
void wlan_mgmt_txrx_pool_close_and_drain(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);
/*
 * Drop one teardown reference taken by pool_close_and_drain().
 * Reopen may re-admit only once every concurrent teardown
 * holder has dropped its reference. See main.c.
 */
void wlan_mgmt_txrx_pool_close_complete(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);
/*
 * Re-admit pool users. Fails with QDF_STATUS_E_BUSY, leaving
 * admission closed, while the pool is detached, any teardown
 * reference is held, or a closer from the previous cycle has
 * not exited yet; the caller must surface that instead of
 * assuming the pool reopened.
 */
QDF_STATUS wlan_mgmt_txrx_pool_reopen(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);

/*
 * Pdev-level wrappers for close/reopen: fetch the context under
 * the ctx lock (without admission, since close must work on an
 * already-closing pool) taking a fetch reference, then
 * close-and-drain / reopen. The fetch reference keeps the
 * context/pool alive against a concurrent detach+deinit, which
 * waits for fetch_refs to reach zero before freeing; it is not
 * an active_users admission reference, so close_and_drain never
 * waits for its own holder. Close returns the context for
 * synthetic retirement with the fetch reference still held, or
 * NULL; the caller must drop it with
 * wlan_mgmt_txrx_ctx_fetch_put() after its last use of the
 * context. Reopen drops its reference internally and returns
 * the reopen status (QDF_STATUS_E_FAILURE if no context).
 */
struct mgmt_txrx_priv_pdev_context *
wlan_mgmt_txrx_pool_close_and_drain_pdev(struct wlan_objmgr_pdev *pdev);
void wlan_mgmt_txrx_ctx_fetch_put(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);
QDF_STATUS wlan_mgmt_txrx_pool_reopen_pdev(struct wlan_objmgr_pdev *pdev);

/**
 * wlan_mgmt_txrx_desc_get() - allocate and populate a descriptor
 *
 * FREE->ACTIVE with all fields populated under the pool lock, so
 * a concurrent claim can never snapshot a half-filled descriptor.
 * Caller must hold a pool lifetime reference. The descriptor
 * takes ownership of the caller's peer reference on success.
 * @submit_seq, if non-NULL, receives the incarnation sequence
 * under the pool lock for wlan_mgmt_txrx_desc_submitted() and
 * wlan_mgmt_txrx_desc_put_submitting().
 */
struct mgmt_txrx_desc_elem_t *wlan_mgmt_txrx_desc_get(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			struct wlan_objmgr_peer *peer,
			struct wlan_objmgr_vdev *vdev,
			qdf_nbuf_t buf,
			mgmt_tx_download_comp_cb tx_comp_cb,
			mgmt_ota_comp_cb tx_ota_comp_cb,
			void *context, uint32_t *submit_seq);

/*
 * Mark send_started immediately before entering mgmt_tx_send(),
 * atomically verifying under the pool lock that the descriptor
 * is still the caller's ACTIVE submitting incarnation
 * (submit_seq match). Until this returns true, firmware claims
 * reject the descriptor: no legitimate completion can exist
 * before the desc_id enters the WMI command inside the send
 * path, so an earlier claim can only be a duplicate/stale
 * completion for a previous incarnation. Returns false if the
 * incarnation was already claimed/retired/reallocated; the
 * submitter must then not call mgmt_tx_send() at all (the claim
 * winner owns nbuf/context/peer reference) and must report
 * success-equivalent, exactly as for a claim that won during a
 * failed send. Caller must hold a pool lifetime reference.
 */
bool wlan_mgmt_txrx_desc_mark_send_started(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id, uint32_t submit_seq);

/*
 * desc_get publishes the descriptor ACTIVE with submitting set,
 * before mgmt_tx_send() runs. On send success the submitter
 * must call this once the send call returns (the helper path
 * reaches it through wlan_mgmt_txrx_mgmt_frame_tx()), passing
 * the submit_seq captured from the descriptor, before dropping
 * its pool lifetime reference. No-op if a firmware completion
 * already claimed/retired the descriptor or the slot was
 * reallocated (state/sequence mismatch). On synchronous send
 * failure the submitter must instead call
 * wlan_mgmt_txrx_desc_put_submitting() below, which performs
 * the sequence check and the retirement atomically; clearing
 * submitting first would open a window in which a synthetic
 * claim could retire the descriptor out from under the failure
 * path.
 */
void wlan_mgmt_txrx_desc_submitted(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id, uint32_t submit_seq);

/*
 * Sequence-guarded retirement on synchronous submission
 * failure. Atomically under the pool lock: if the descriptor
 * is still ACTIVE with the caller's submit_seq, retire it
 * ACTIVE->FREE (fields cleared, wakelock accounting updated)
 * and return true; the submitter then owns the failure cleanup
 * (peer reference, error return, caller retains nbuf/context).
 * Otherwise a completion claim already owns this incarnation
 * (COMPLETING/QUARANTINED), already retired it (FREE), or the
 * slot was reallocated (sequence mismatch): touch nothing and
 * return false. Ownership of nbuf, context and the descriptor's
 * peer reference has transferred to the claim winner, whose
 * retire path releases them exactly once, so the submitter
 * must neither release the peer reference nor report an error
 * that would make its caller free the nbuf/context.
 */
bool wlan_mgmt_txrx_desc_put_submitting(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id, uint32_t submit_seq);

/**
 * wlan_mgmt_txrx_desc_put() - retire a claimed descriptor
 *
 * COMPLETING->FREE (reusable) or, if the descriptor was
 * quarantined by the claim winner, fields are cleared and the
 * descriptor stays QUARANTINED off the free list. Claim winner
 * only: synchronous submission failure must use
 * wlan_mgmt_txrx_desc_put_submitting(), because an unguarded
 * put here could retire a descriptor a racing firmware
 * completion already claimed (or its reallocated successor).
 * Bounds and state are validated under the pool lock.
 */
void wlan_mgmt_txrx_desc_put(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id);

/*
 * Single-winner firmware completion claim: under desc_pool_lock,
 * succeeds only for an ACTIVE descriptor whose send has started
 * (or already returned); a still-submitting descriptor with
 * send_started clear is rejected, because no legitimate
 * completion can precede the desc_id entering the WMI command
 * in the send path -- such a claim is a duplicate/stale
 * completion for a previous incarnation and must not free this
 * incarnation's nbuf/context before it is sent. Transitions to
 * COMPLETING and snapshots contents for lock-free callback
 * execution by the winner. Caller must hold a pool lifetime
 * reference, which the snapshot then owns until retire.
 */
QDF_STATUS wlan_mgmt_txrx_desc_claim(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct mgmt_txrx_completion_snapshot *snapshot);

/*
 * As desc_claim(), but additionally requires the descriptor's
 * stored vdev pointer and vdev_id to match, validated atomically
 * under the pool lock. The stored peer/vdev are never
 * dereferenced, so a concurrent completion releasing the peer
 * reference cannot race the match. Synthetic retirement, so a
 * still-submitting descriptor (mgmt_tx_send() not yet returned,
 * firmware ownership unproven) is rejected; the submitter
 * remains responsible for it.
 */
QDF_STATUS wlan_mgmt_txrx_desc_claim_vdev(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct wlan_objmgr_vdev *vdev,
			struct mgmt_txrx_completion_snapshot *snapshot);

/*
 * Claim without an admission reference, for synthetic retirement
 * after wlan_mgmt_txrx_pool_close_and_drain() has excluded all
 * other users. Snapshot carries no lifetime reference. Also
 * rejects still-submitting descriptors as a fail-safe; drain
 * should already exclude them because the submitter holds an
 * active_users reference until after the send returns.
 */
QDF_STATUS wlan_mgmt_txrx_desc_claim_closed(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id,
			struct mgmt_txrx_completion_snapshot *snapshot);

/*
 * COMPLETING->QUARANTINED by the claim winner, before retire:
 * records the ID in the persistent quarantine set (own lock) so
 * pool recreation restores it unclaimable, and updates pool
 * accounting under the pool lock.
 */
void wlan_mgmt_txrx_desc_quarantine(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id);

/*
 * Locked ACTIVE-only descriptor field accessors. Bounds and
 * state are validated under the pool lock; FREE, COMPLETING and
 * QUARANTINED descriptors are rejected. Caller must hold a pool
 * lifetime reference.
 *
 * get_peer returns the peer with a new WLAN_MGMT_NB_ID reference
 * taken under the pool lock (lock order: pool -> peer object);
 * caller must release it. get_vdev_id returns a value copy.
 *
 * There is deliberately no get_nbuf accessor: a borrowed nbuf
 * pointer cannot be made lifetime-safe, because a concurrent
 * completion may claim the descriptor and free the buffer the
 * instant the accessor drops the pool lock, and the buffer has
 * no refcount the accessor could take without racing that
 * free. Callers needing the buffer must claim the descriptor
 * (single-winner snapshot) instead. The former accessor had no
 * dereferencing in-tree caller and was removed.
 */
struct wlan_objmgr_peer *wlan_mgmt_txrx_desc_get_peer(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id);
uint8_t wlan_mgmt_txrx_desc_get_vdev_id(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx,
			uint32_t desc_id);
uint32_t wlan_mgmt_txrx_desc_free_count(
			struct mgmt_txrx_priv_pdev_context *mgmt_txrx_pdev_ctx);

#endif
