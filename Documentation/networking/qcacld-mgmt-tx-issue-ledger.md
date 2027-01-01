# QCACLD management-TX issue ledger

Branches `qcacld-hidden-sta-implementation`, then
`qcacld-hidden-sta-hardening-2` (Group A entries H7-H9, M14-M15;
Group B entries H10, M16-M17, L6; Group C entries H11-H13, M18-M22).
Status meanings: **fixed-source** =
fix committed and source-reviewed, not build/runtime validated; **blocked** =
needs platform guarantee or invasive contract change; **suspected** = mechanism
shown, reachability not proven. No issue is "validated" until a build and
authorised device test pass. DMA quiescence is unproven: SNOC registers
`hif_reset_soc = hif_dummy_reset_soc` (empty body); HTC/CE cleanup, ICNSS
shutdown and firmware-down are not DMA fences. Orphaned buffers stay mapped
and retained, descriptor IDs quarantined; no timeout reaper anywhere.

| ID | Pri | Issue (file:function) | Mechanism | Status | Fix commit (local→remote) |
|----|-----|------------------------|-----------|--------|---------------------------|
| C1 | Critical | HTT mgmt path unmaps before claim; DP teardown frees without fence (wma_mgmt.c:wma_mgmt_unified_cmd_send, ol_tx_desc.c) | Synthetic orphan retirement defeated if FW lacks mgmt-over-WMI | fixed-source | 626cc378a→32ed504aa (fail closed E_NOSUPPORT; surya FW advertises mgmt_tx_wmi=1) |
| C2 | Critical | DMA quiescence unprovable (multibus_snoc.c dummy reset) | Outstanding buffers may be DMA-owned at teardown | blocked (by design: orphan+quarantine) | — |
| H1 | High | Concurrent closers deadlock (wlan_mgmt_txrx_main.c:pool_close_and_drain, qdf_event_set=complete) | One complete() wakes one waiter | fixed-source | 7cbe50b8e→6062fa30f (qdf_event_set_all + closers count) |
| H2 | High | ctx_fetch bare pointer, no lifetime ref (mgmt_txrx_ctx_fetch) | Close/reopen vs detach+deinit UAF | fixed-source | 7cbe50b8e→6062fa30f (fetch_refs + fetch_drained) |
| H3 | High | vdev_drain claims still-submitting descriptor (desc_get/frame_tx) | Synthetic retire then submitter sends on orphan | fixed-source | 7cbe50b8e→6062fa30f (submitting flag + submit_seq) |
| H4 | High | Helper vdev never objmgr-deleted; leak per cycle (sme_api.c:sme_vdev_delete_mgmt_tx_helper) | Async CSR post only, no obj_delete, wrong callback | fixed-source | 44fba780b→6f0aa28f9 (own completion cb, wait, obj_delete, E_PENDING contract) |
| H5 | High | SME delete retry double-releases create ref | Unconditional release + HDD retry | fixed-source | 44fba780b→6f0aa28f9 (delete_attempted, non-retryable status) |
| H6 | High | Teardown only on ndo_stop; delete/unload bypass (wlan_hdd_main.c) | Dangling pending_adapter, live delayed work | fixed-source | 44fba780b→6f0aa28f9 (cleanup-path teardown, netdev holds, validation) |
| H7 | High | Teardown flag cleared by first concurrent closer (wlan_mgmt_txrx_main.c:pool_close_complete) | Second closer still synthetically retiring while reopen re-admits users; detach pin also cleared by close_complete | fixed-source | 2f23268b9→7a0fbdf6d (teardown_refs count, separate never-cleared detached flag, reopen/admission refuse on either) |
| H8 | High | Submit-failure retirement unguarded (wlan_mgmt_txrx_utils_api.c:mgmt_frame_tx, desc_put) | FW completion claims during send; submitter desc_put frees COMPLETING/reallocated slot, double peer-release, error return makes helper/P2P/WMA free nbuf/context the claim winner also frees | fixed-source | 2f23268b9→7a0fbdf6d (desc_put_submitting state+submit_seq arbitration; claimed case returns success-equivalent, ownership with claim winner) |
| H9 | High | Duplicate/late FW completion exactly-once contract (desc-ID-only completion, no generation) | Second completion for a retired+reallocated ID claims an unrelated frame; send-failure with no claim during send likewise assumes no later completion for that ID | blocked (assumption: FW completes each accepted descriptor exactly once and never completes a synchronously failed send; no host-side generation exists to distinguish, quarantine-every-retire would exhaust the pool) | — |
| H10 | High | xmit execution context (wlan_hdd_mgmt_inject.c:hdd_mon_mgmt_inject_xmit) | ndo_start_xmit is always atomic (rcu_read_lock_bh + HARD_TX_LOCK, no LLTX/NO_QUEUE), yet xmit took mutex_trylock (illegal in interrupt context) and held it across nbuf alloc and WMI/HTC/CE submit | fixed-source | 7bd472ccc→8bfbffe61 (deferred TX: xmit validates/snapshots freq/enqueues original skb on 32-frame/64KiB FIFO under spin_trylock_irqsave, drop-tail counted; single FIFO work item, batch ≤16, lifecycle mutex in worker only, revalidates epoch/adapter/freq/target/helper-ready, inflight cap 16 preserved; teardown/SSR close admission + epoch++ + purge outside spinlock, cancel TX/ensure work without lifecycle mutex, monitor open reopens admission, SSR reopens on next TX) |
| H11 | High | Module stop bypasses helper teardown; HDD holds no objmgr ref (wlan_hdd_main.c:hdd_wlan_stop_modules/hdd_stop_all_adapters, wlan_hdd_mgmt_inject.c) | Unload/mode-change/idle-stop/SSR-stop never run __hdd_stop; cleanup after cds_close could only invalidate (target not ready); deferred ensure retry not cancelled before cds_post_disable could fire during/after cds_close with stale mac_handle/helper_vdev; stored helper pointer had no HDD reference so generic vdev deletion could free it under HDD | fixed-source | b8e4eba16→f62cbc3d7 (hdd_mon_mgmt_inject_shutdown hook in hdd_wlan_stop_modules after idle-stop -EAGAIN abort, before cds_post_disable/close: admission close + shutdown flag + epoch bump, cancel TX/ensure work without lifecycle mutex, delete if target ready else invalidate, no retry work scheduled, monitor open clears shutdown; HDD own WLAN_HDD_ID_OBJ_MGR ref from creation, pointer cleared under lock before exactly-once release on destroy/E_PENDING/invalidate/shutdown; ensure re-checks shutdown/epoch after create and after start) |
| H12 | High | Helper delete correlation ID-only, head-of-line (sme_api.c:sme_vdev_delete_mgmt_tx_helper, csr_api_roam.c) | Helper B delete stopped B, then hit E_ALREADY for A pending delete and stranded B stopped; B could reuse A MAC while A FW peer might still exist; stale A response could complete B delete by vdev ID alone | fixed-source | 0e5e5dac0→aba9a4b78, b8e4eba16→f62cbc3d7 (per-delete generation carried through CSR del_vdev_params sme_ctx + ctx callback; callback requires pending+ID+generation; pending delete checked before stopping B, bounded wait then E_ALREADY with B untouched; HDD recreation blocked while delete pending = MAC quarantine; dead delete_attempted state removed, SME pending state is the record) |
| H13 | High | Helper create rollback leaks FW vdev/peer (sme_api.c:sme_vdev_create) | Failures after WMI VDEV_CREATE (MLME ext-handler create inside objmgr create) or FW self-peer create roll back host state only (csr_cleanup_vdev_session/wma_cleanup_vdev/obj_delete), no FW VDEV_DELETE/peer delete; ID/MAC reuse can wedge against stale FW state | blocked (mitigated: helper-scoped create quarantine in SME set on objmgr-create failure, try-get-ref failure and rollback label, loud log, recreation blocked until SSR/module-stop quarantine clear; true FW rollback not implemented because CSR session/WMA interface state is half torn down at the rollback label and delete-response correlation is not established there — posting FW delete from that state is invasive and risks generic vdev create, which is unchanged) | 0e5e5dac0→aba9a4b78, b8e4eba16→f62cbc3d7 (mitigation only) |
| M1 | Medium | Quarantine bitmap 64-bit vs overridable MGMT_DESC_POOL_MAX (Kbuild ?=64) | IDs ≥64 silently unquarantined if config raised | fixed-source | 7cbe50b8e→6062fa30f (DECLARE_BITMAP sized, fail-safe OOR) |
| M2 | Medium | Pool deinit leaks ACTIVE/COMPLETING without quarantining IDs | Recreated pool reissues ID, stale completion claims new frame | fixed-source | 7cbe50b8e→6062fa30f |
| M3 | Medium | Snapshot lacks desc_id; retire trusts caller ID | Mismatched retire frees another frame's descriptor | fixed-source | 7cbe50b8e→6062fa30f |
| M4 | Medium | Reopen during teardown silently lost; pdev_open reports success | Pool permanently closed | fixed-source | 7cbe50b8e→6062fa30f (status propagation) |
| M5 | Medium | close_and_drain ignores wait failure | Proceeds while users active (IRQ context) | fixed-source | 7cbe50b8e→6062fa30f (assert) |
| M6 | Medium | Wakelock accounting non-idempotent; desc_get leaks non-FREE node | Double release / never release | fixed-source | 7cbe50b8e→6062fa30f |
| M7 | Medium | WMA START-resp helper early returns strand MLME SM | No SM event delivered | fixed-source | 44fba780b→6f0aa28f9 (START_REQ_FAIL + DISCONN branch) |
| M8 | Medium | Teardown undone by racing xmit recreating helper | pending_adapter recorded during teardown | fixed-source | 44fba780b→6f0aa28f9 |
| M9 | Medium | Retry work stranded; ensure failure no autonomous retry | Helper pinned | fixed-source | 44fba780b→6f0aa28f9 (bounded 20×500ms) |
| M10 | Medium | Helper MAC == monitor MAC when LA bit already set | Peer-by-MAC mismatch, all TX fails | fixed-source | 44fba780b→6f0aa28f9 (XOR) |
| M11 | Medium | HTC async flush/cancel: no FW completion, descriptor wedges (htc_send.c, wmi_htc_tx_complete ignores Status) | Inflight never retires until pdev close synthetic retire | blocked (needs HTC/WMI contract change; sync case unreachable, WMI EpSendFull=NULL) | — |
| M12 | Medium | xmit holds mutex across submit; softirq context unproven | Sleep-in-atomic risk | superseded by H10 (context proven atomic; deferred-TX redesign) | 7bd472ccc→8bfbffe61 |
| M13 | Medium | SSR invalidate clears pointers, admission not closed on helper | TX/work races generic shutdown | fixed-source (Group B admission close/epoch/purge/cancel; Group C: invalidate closes helper TX admission under HDD objmgr ref, drops pointer+ref exactly once, clears SME delete/create quarantine with generation bump so recreation after recovery is unblocked and a late delete response cannot complete a future delete) | 7bd472ccc→8bfbffe61, 0e5e5dac0→aba9a4b78, b8e4eba16→f62cbc3d7 |
| M14 | Medium | desc_get corruption quarantine skips wakelock release (wlan_mgmt_txrx_main.c:desc_get) | Last outstanding descriptor quarantined there leaks runtime-PM prevent-suspend/wakelock transition | fixed-source | 2f23268b9→7a0fbdf6d (shared transition-release helper used by desc_put, desc_put_submitting, desc_get corruption) |
| M15 | Medium | Retire-callback contract undocumented (tgt/lmac retire APIs, snapshot) | Callback calling pdev_close/deinit waits on its own active_users/teardown reference (deadlock) or frees pool under retire | fixed-source | 2f23268b9→7a0fbdf6d (contract documented at snapshot struct, tgt_api.h, lmac_if_api.h; no callback audited doing this) |
| M16 | Medium | Injection rate/queue unbounded above inflight cap (wlan_hdd_mgmt_inject.c) | Flood could pin mutex/submit path and skb memory; no queue bound, batch bound or drop-tail accounting | fixed-source | 7bd472ccc→8bfbffe61 (32 frames AND 64KiB queue, drop-tail dropped_full; worker batch ≤16 with reschedule under queue lock; inflight cap 16 preserved) |
| M17 | Medium | Injection input under-validated (wlan_hdd_mgmt_inject.c:hdd_mgmt_inject_validate, xmit) | 4096-byte frames, radiotap FCS silently submitted as frame bytes, reserved subtypes and ToDS/FromDS accepted, default 2412 MHz when no monitor channel set | fixed-source | 7bd472ccc→8bfbffe61 (frame cap 2350 = 24 hdr + 2304 body + PMF allowance, radiotap cap 256; FCS flag rejected not stripped, other radiotap fields documented ignored; reserved subtypes 6/7/14/15 and ToDS/FromDS rejected, Protected/Order/etc passed; no default freq, freq snapshot in xmit revalidated against current channel + helper freq in worker) |
| M18 | Medium | WMA START/STOP response early returns strand MLME SM; FW-success + bad host params (wma_dev_if.c:wma_vdev_start_resp_handler/wma_vdev_stop_resp_handler) | Target-if response timer bit already cleared before WMA handler, so an early return delivers no SM event and no timer expiry synthesises one; FW-success with unusable params delivered START_REQ_FAIL to INIT while FW had started, then delete without STOP | fixed-source (helper-scoped) | 0e5e5dac0→aba9a4b78 (helper branch resolved before generic psoc/res_cfg/ratemask failures, every helper exit delivers an SM event; FW-started-but-unusable drives DOWN + CONNECTION_FAIL so SM sends FW STOP before INIT, no START_RESP/TX admission window; defensive helper STOP_RESP branch in stop handler; generic early returns below helper branch unchanged and documented pre-existing for legacy LIM/CSR waiters) |
| M19 | Medium | Helper waits shorter than FW response timers (wlan_hdd_mgmt_inject.c timeouts) | 3s waits vs START 6s, STOP/DELETE/peer 4s, each +PMO_RESUME_TIMEOUT 4s with FEATURE_RUNTIME_PM unconditional in Kbuild (effective 10/8/8/8s); delete wait expired before peer-hold + vdev-delete chain, manufacturing E_PENDING wedge; response-timer expiry triggers FW self-recovery the host wait must outlast | fixed-source | 0e5e5dac0→aba9a4b78 (START 11s, STOP 19s covering START-timer-then-STOP-timer in one stop_and_wait, DELETE 17s covering peer-hold + delete response, all bounded and documented; TX 3s unchanged, no FW timer; teardown retries 20→5 since each attempt waits out the timers) |
| M20 | Medium | Helper MAC uniqueness only vs monitor; ready key ignores MAC (wlan_hdd_mgmt_inject.c:ensure/ready) | Derived LA MAC could collide with STA/P2P vdev or peer MAC, breaking peer-by-MAC self-peer lookup; monitor MAC change left helper with stale derived MAC still treated ready | fixed-source | b8e4eba16→f62cbc3d7 (scan all vdev MACs and peer-by-MAC for LA unicast XOR variants of monitor MAC, first unused wins, fail creation if none; ready key includes adapter, freq and monitor MAC, helper MAC stored at creation) |
| M21 | Medium | SSR invalidate not admission closure / generation (wlan_hdd_mgmt_inject.c:ssr_invalidate, sme_api.c quarantine) | Invalidate dropped pointers without closing helper TX admission, without generation/shutdown distinction, and left SME delete-pending state that could block or mis-correlate recreation after recovery | fixed-source | 0e5e5dac0→aba9a4b78, b8e4eba16→f62cbc3d7 (see M13; shutdown flag distinct from SSR close so xmit cannot reopen during module stop, ensure checks shutdown/epoch after create/start, quarantine clear bumps delete generation) |
| M22 | Medium | Generic restart/down can strand helper (wlan_mlme_vdev_mgr_interface.c helper ops, wlan_vdev_mlme_main.c:stop_and_wait) | No helper restart/disconnect op: restart fell to generic handling, disconnect wrapper returned success with nobody completing it; stop_and_wait returned E_BUSY in RESTART/SUSPEND/UP/DFS substates | fixed-source (reachability of generic restart reaching the helper still suspected) | 0e5e5dac0→aba9a4b78 (explicit restart op refuses with RESTART_REQ_FAIL + admission close, disconnect op completes immediately, stop_and_wait drives DOWN through RESTART/SUSPEND/UP/DFS substates bounded, only unknown state E_BUSY; stop_send still sends FW STOP if admission close fails) |
| L1 | Low | lmac get_peer doc omits ref ownership; rx handler null checks; register_rx_cb frm_type OOB | Future-caller leak/crash | fixed-source | 7cbe50b8e→6062fa30f |
| L2 | Low | Ack handler null deref; mgmt_params.vdev_id pktlog-gated | Crash / vdev_id=0 retire | fixed-source | 626cc378a→32ed504aa |
| L3 | Low | Counters incomplete, per-frame error log | Log spam under flood | fixed-source | 44fba780b→6f0aa28f9 |
| L4 | Low | Channel-change freq unconfirmed, fixed 20MHz helper | Helper on wrong channel/width | suspected/open (Group B: queued frames snapshot freq and drop stale on channel change, helper recreated at new freq; width and FW channel confirmation still open) | 7bd472ccc→8bfbffe61 partial |
| L5 | Low | Helper tx_complete no underflow guard | Double-complete drives inflight negative | fixed-source | 7bd472ccc→8bfbffe61 (atomic_dec_if_positive guard in download_cb and submit-error path, inflight_underflow counter) |
| L6 | Low | Injection counters/stats incomplete (wlan_hdd_mgmt_inject.c) | Drops not attributable by reason; monitor netdev stats never moved | fixed-source | 7bd472ccc→8bfbffe61 (queued/dropped_full/dropped_stale/dropped_not_ready/dropped_closed plus per-reason rejected_* counters, aggregate rejected on every drop; tx_dropped on every drop, tx_packets/tx_bytes on submit; counters have no reader yet) |

## Reference comparison (summary)

PixelOS/Loukious/dr1408 surya: raw-WMI hidden STA, custom descriptor IDs
(0x2000+), timeout reaper freeing DMA buffers — proves firmware accepts
hidden-STA mgmt TX on SM7150/WCN3990, ownership model rejected here.
This design: objmgr helper vdev, normal MGMT_TXRX pool, single-winner
claim, real-completion-only retirement, orphan+quarantine on synthetic
retire. Appropriate for this tree because completion is descriptor-ID-only
and no DMA fence exists in the SNOC/ICNSS shutdown chain.

## Validation

2027-01-01 pass: three independent read-only audits (core, helper/HDD,
WMA/HIF), fixes source-reviewed, `git diff --check` clean. Kernel build
explicitly NOT run this pass (user instruction); previous build at
15f918e03 does not cover these changes. Runtime/DMA properties unverified.

Group A pass (hardening-2): H7/H8/M14/M15 fixed-source as above, H9
recorded blocked/assumption. Caller error contracts audited for the
H8 success-equivalent return: helper (tx_ctx/reservation/vdev ref),
P2P (nbuf free on error; ack/no-ack success handling), WMA data path
(nbuf free on error; no download-wait on WMI path) and HDD injection
(nbuf/inflight on helper error) all treat success as
completion-owns-buffer, which is the claimed case. `git diff --check`
clean, checkpatch 0 errors/0 warnings (10 CHECKs matching existing
file conventions). No build/flash/TX run; not validated.

Group B pass (hardening-2): H10/M16/M17/L5/L6 fixed-source as above, M12
superseded by H10, M13/L4 partially mitigated. Deferred-TX proof
obligations addressed in source: xmit takes no mutex and allocates
nothing beyond a possible skb_linearize; queue/admission/epoch are
spinlock-protected with trylock-only in atomic context and
mutex→queue-lock as the only nesting; work is scheduled under the
queue lock only while admission is open and teardown/SSR close
admission before cancelling work without the lifecycle mutex, so no
schedule-after-cancel and no cancel-vs-mutex deadlock; queued skbs
carry a netdev reference in cb and are freed exactly once by worker
or purge; worker batch, queue frames/bytes and inflight are all
bounded. `git diff --check` clean, checkpatch 0 errors/0 warnings
(20 CHECKs matching existing file conventions). No build/flash/TX
run; not validated.


Group C pass (hardening-2): H11/H12/M18-M22 fixed-source as above,
H13 blocked with quarantine mitigation, M13 upgraded to fixed-source.
Helper lifecycle/teardown audit findings F1-F8 dispositioned in
H11-H13/M18-M22. `git diff --check` clean; checkpatch on both code
diffs 0 errors/0 warnings after shortening split log strings (CHECKs
matching existing file conventions: uint*_t types, lines ending
with open parenthesis). Caller greps: sme_vdev_delete_mgmt_tx_helper,
recreate-blocked/quarantine-clear, shutdown hook, delete_attempted
(zero references). No build/flash/TX run; not validated. Long
teardown waits are bounded but can hold the HDD lifecycle mutex
through FW timer chains in firmware-dead cases; create quarantine
is conservative (objmgr-create failure quarantines even if FW
create was never sent) and blocks injection until SSR/module stop.