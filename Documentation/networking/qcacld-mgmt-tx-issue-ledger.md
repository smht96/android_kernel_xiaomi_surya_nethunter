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
| H9 | High | Duplicate/late FW completion exactly-once contract (desc-ID-only completion, no generation) | Second completion for a retired+reallocated ID claims an unrelated frame; send-failure with no claim during send likewise assumes no later completion for that ID | blocked (assumption: FW completes each accepted descriptor exactly once; send-failure half disproven in host source 2027-01-01 closure audit -- every synchronous failure is pre-queue, before htc_send_pkt; duplicate while COMPLETING/FREE/QUARANTINED rejected before unmap; residual is duplicate after retire+realloc. FIFO descriptor reuse mitigates window, does not close) | 29d749af1→298d6a7b (FIFO reuse mitigation only) |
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
| L4 | Low | Channel-change freq unconfirmed, fixed 20MHz helper | Helper on wrong channel/width | fixed-source for freq/phy_mode (closure audit confirmed worse: cfg80211 set_monitor_channel never wrote mon_chan_freq/mon_bandwidth so nl80211 channel set dropped every frame or used stale wext freq; wext published before vdev-up wait; helper phy_mode was 0=11A on every band). Width matching monitor (helper fixed 20MHz, possible pdev downgrade under monitor RX) remains suspected FW behaviour, documented limitation | fa06f7d3d→ebf557573, 80f055596→bc53255ca |
| L5 | Low | Helper tx_complete no underflow guard | Double-complete drives inflight negative | fixed-source | 7bd472ccc→8bfbffe61 (atomic_dec_if_positive guard in download_cb and submit-error path, inflight_underflow counter) |
| L6 | Low | Injection counters/stats incomplete (wlan_hdd_mgmt_inject.c) | Drops not attributable by reason; monitor netdev stats never moved | fixed-source | 7bd472ccc→8bfbffe61 (queued/dropped_full/dropped_stale/dropped_not_ready/dropped_closed plus per-reason rejected_* counters, aggregate rejected on every drop; tx_dropped on every drop, tx_packets/tx_bytes on submit; counters have no reader yet) |
| L7 | Low | csr_setup_vdev_session timer-init failure wedges session (csr_api_roam.c) | sessionActive/FT set, timer error returned with no rollback; SME caller cannot distinguish from MAC/session-conflict failures, session active forever | fixed-source | 29d749af1→298d6a7b (internal rollback; conflict returns untouched) |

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

## Stages 11+12 final independent audit (2027-01-01)

Scope: full diff `c5052ae77..54f9a2d99` (Groups A/B/C, 19 files,
+1949/-388 including this ledger), audited as if not the author:
ledger claims vs source, prototypes/signatures, header visibility,
conditional compilation, Kconfig/Kbuild inclusion, symbol linkage,
API compatibility of changed files, checkpatch and
`git diff --check`, unrelated changes. No build, flash or TX test
was run (not authorised). One small confirmed defect was fixed:
`%p` -> `%pK` for the helper START diagnostic pointers in
`wma_dev_if.c` (4802bb56f->b488fc4f9), matching the surrounding
convention. Totals vs `c5052ae77` including that fix: 19 files
before this docs commit, 19 with it (ledger already counted).

### Confirmed (source-verified in this audit)

- H7/H8/M14/M15: `teardown_refs` count + never-cleared `detached`
  gate reopen/admission; `desc_put_submitting` state+`submit_seq`
  arbitration with success-equivalent return on claim-won;
  `delete_attempted`/`teardown_in_progress` have zero references;
  shared wakelock transition-release used by `desc_put`,
  `desc_put_submitting` and the `desc_get` corruption quarantine.
  The only `pool_close_complete` caller pairs with
  `pool_close_and_drain`; deinit deliberately never drops its
  reference (context freed, detach pins admission closed).
- H10/M16/M17/L5/L6: xmit takes no mutex, allocates nothing beyond
  a possible `skb_linearize`, enqueues the original skb on a
  32-frame/64KiB FIFO under `spin_trylock_irqsave`, drop-tail
  counted; worker batch <=16, inflight cap 16 with
  `atomic_dec_if_positive` guard; frame cap 2350, radiotap cap 256,
  FCS/reserved-subtype/ToDS/FromDS rejected, no default frequency,
  frequency snapshot revalidated in the worker; per-reason counters
  and netdev `tx_dropped`/`tx_packets`/`tx_bytes` accounting.
  Work is scheduled under the queue lock only while admission is
  open; teardown/SSR/shutdown close admission and bump the epoch
  before cancelling work without the lifecycle mutex.
- H11/H12/M13/M20/M21: shutdown hook in `hdd_wlan_stop_modules`
  after the idle-stop `-EAGAIN` abort and before
  `cds_post_disable`/`cds_close`; HDD own `WLAN_HDD_ID_OBJ_MGR`
  reference with pointer cleared under the lock before exactly-once
  release; per-delete generation carried through
  `del_vdev_params.sme_ctx` with pending+ID+generation callback
  match, pending checked before stopping a second helper;
  recreation blocked while a delete is pending or create
  quarantine is set; helper MAC scanned unused across vdev and
  peer MACs; ready key includes adapter, frequency and monitor
  MAC; ensure re-checks shutdown/epoch after create and after
  start; both `sme_vdev_delete_mgmt_tx_helper` callers pass the new
  `delete_timeout_ms` argument.
- M18/M19/M22 (with the suspected caveats below): helper START
  branch resolves before generic psoc/res_cfg/ratemask failures
  and FW-started-but-unusable drives DOWN + CONNECTION_FAIL so FW
  STOP precedes INIT; defensive helper STOP_RESP branch in the
  stop handler; waits START 11s / STOP 19s / DELETE 17s exceed the
  FW timers (START 6000+4000, STOP/DELETE/peer-hold 4000+4000 with
  `FEATURE_RUNTIME_PM` unconditional in Kbuild); explicit helper
  restart/disconnect ops; `stop_and_wait` drives DOWN through
  RESTART/SUSPEND/UP/DFS substates, only unknown state `E_BUSY`.
- Linkage/conditional compilation: every new symbol has a matching
  declaration and definition (`hdd_mon_mgmt_inject_admission_open`,
  `hdd_mon_mgmt_inject_shutdown` incl. `FEATURE_MONITOR_MODE_SUPPORT`
  stubs, `sme_mgmt_tx_helper_recreate_blocked`,
  `sme_mgmt_tx_helper_quarantine_clear`,
  `csr_roam_vdev_delete_with_cb_ctx`,
  `wlan_mgmt_txrx_desc_put_submitting`); all changed objects are
  already in `drivers/staging/qcacld-3.0/Kbuild` (inject object
  unconditional, body gated; SME symbols unconditional);
  `del_vdev_params.sme_callback_ctx` is set on the sole allocation
  path (`csr_issue_vdev_del_req`). No unrelated files changed; the
  only generic-path behaviour changes are the WMA ratemask/DFS
  ordering and CSR delete-common refactor, both documented in
  source. `git diff --check` clean; checkpatch on the full diff:
  0 errors, 0 warnings, 66 CHECKs (uint*_t types, lines ending
  with an open parenthesis), matching existing file conventions.

### Suspected (mechanism shown, reachability/impact not proven)

- M18 wording: "every helper exit delivers an SM event" excludes
  the pre-identification exits (no WMA context, `vdev_id` out of
  range, `iface->vdev` NULL in the START handler; NULL
  `vdev_mlme` in the STOP handler), where no event can be
  delivered. Those rely on wholesale teardown, as the source
  comments state.
- M22: disconnect completion in the SUSPEND_RESTART/HOST_RESTART
  substates drives the generic SM toward restart/UP rather than
  STOP; helper TX admission is closed by the op, but the FW vdev
  can remain started until a later `stop_and_wait`. Reachability
  of generic restart/down reaching the helper remains suspected.
- Shutdown/invalidate clears SME delete/create quarantine before
  generic module shutdown completes; if a stop path after the hook
  were aborted without FW/host vdev destruction, recreation could
  be unblocked while a FW delete is still unconfirmed. No such
  abort path was found after the hook in `hdd_wlan_stop_modules`
  (UNINITIALIZED/CLOSED goto done implies state already gone).
- Long teardown waits can hold the HDD lifecycle mutex through FW
  timer chains in firmware-dead cases (bounded: TX 3s, STOP 19s,
  DELETE 17s, 5 retries); create quarantine is conservative and
  blocks injection until SSR/module stop.

### Disproven (checked, not defects)

- Mixed declarations after statements: none in the added code
  (all new declarations are at block start), so
  `-Wdeclaration-after-statement` should not fire on this diff.
- Unused statics/counters: every new static function has a caller;
  counters have no reader yet but are struct fields, not unused
  variables. `sme_helper_quarantine_mac` is read by the clear log.
- Restart refusal stranding: RESTART_REQ_FAIL in
  RESTART_PROGRESS transitions to SUSPEND and re-delivers, driving
  SUSPEND_DOWN -> disconnect -> STOP -> FW STOP, i.e. stronger
  than the M22 table text implies. SM event re-delivery from ops
  callbacks is the established pattern in this SM.
- Format specifiers: added logs use `%d`/`%u`/`%pK` consistently
  after the `%pK` fix above; no width/type mismatch found.

### Blocked (unchanged, by design or assumption)

- C2 DMA quiescence unprovable (orphan + quarantine retained).
- H9 duplicate/late FW completion: assumes FW completes each
  accepted descriptor exactly once and never completes a
  synchronously failed send; no host generation exists.
- H13 helper create rollback FW leak: quarantine mitigation only;
  true FW rollback not implemented (invasive, half-torn-down CSR/
  WMA state at the rollback label).
- M11 HTC async flush/cancel wedge: needs HTC/WMI contract change.
- L4 channel width / FW channel confirmation still open
  (suspected/open; stale-frequency frames now drop).

### Validation not performed

- No kernel build, no flash, no monitor-mode TX test, no SSR or
  channel-change device test in Groups A/B/C or this audit. The
  previous successful build at `15f918e03` does not cover any of
  `c5052ae77..HEAD`. Nothing in this ledger is "validated".
- Firmware completion emission for helper submissions, monitor RX
  non-interference, and all runtime/lifetime properties above are
  source-level arguments only.

### Ledger status counts

44 entries: 2 Critical, 13 High, 22 Medium, 7 Low.
39 fixed-source (incl. L4 freq/phy_mode, L7), 4 blocked
(C2, H9, H13, M11), 1 superseded (M12 by H10),
0 suspected/open. Zero validated.

## Build-readiness report (Stages 11+12)

Compile-risk list, ranked (no hard error found by inspection):

1. Medium-low: first compilation of ~1950 added lines; any missed
   implicit declaration or signature drift would surface here.
   All new prototypes were cross-checked against definitions and
   call sites, and header visibility verified, so residual risk
   is mainly in files with heavy conditional compilation
   (`wma_dev_if.c` FEATURE_AP_MCC_CH_AVOIDANCE block,
   `wlan_hdd_mgmt_inject.c` FEATURE_MONITOR_MODE_SUPPORT body).
2. Low: `-Wdeclaration-after-statement` / format warnings
   (none found by inspection; checkpatch 0 errors/0 warnings).
3. Low: unused-symbol warnings if a config variant compiles a
   caller out (SME quarantine symbols are unconditional; HDD
   inject callers use header stubs when monitor support is off).

Proposed build commands (exact, NOT run; authorisation required):

```sh
cd ~/workspace/surya-kernel/impl
make O=out ARCH=arm64 nethunter_surya_defconfig
make -j$(nproc --all) O=out ARCH=arm64 CC=clang LD=ld.lld \
  AS=llvm-as AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy \
  OBJDUMP=llvm-objdump STRIP=llvm-strip \
  CROSS_COMPILE=aarch64-linux-gnu- \
  CROSS_COMPILE_COMPAT=arm-linux-gnueabi- \
  LLVM=1 LLVM_IAS=1 Image.gz dtb.img dtbo.img
```

This matches the previously authorised build (Clang/LLD 23.1.8,
`nethunter_surya_defconfig`, LLVM=1 LLVM_IAS=1). After a build,
verify config invariants (KSU/SUSFS/RTL8188EU/CAN_SLCAN/
CAN_EMS_USB/ANDROID_SIMPLE_LMK/QCA_CLD_WLAN =y, zero =m,
LOCALVERSION=-Nethunter, CONFIG_FEATURE_MONITOR_MODE_SUPPORT=y
via qcacld default_defconfig) and helper/inject symbols in
System.map. Build authorisation is explicitly requested from the
user before running any of this; flash and TX tests need separate
authorisation after a clean build.

Stage status: Stages 11+12 audit complete at source level.
Remaining blockers are the blocked entries above plus build and
device validation. Exact next authorised action: user authorises
(or declines) the build commands above on branch
`qcacld-hidden-sta-hardening-2`.

## Closure pass (2027-01-01, hardening-2, from 8fd577d73)

Open/suspected items re-audited against source; confirmed defects
fixed, no architecture change, no build/flash/TX:

- L4 confirmed worse than ledgered and fixed (see table): cfg80211
  monitor channel-set never recorded mon_chan_freq/mon_bandwidth;
  wext recorded before FW confirmation; phyMode read before
  hdd_select_cbmode refreshed it; helper VDEV_START encoded
  phy_mode 0 (11A) on every band. Helper remains fixed 20 MHz;
  width-matching/monitor-RX downgrade is a documented limitation
  (FW behaviour unproven), not a blocker for build validation.
- M22 ready-key wedge confirmed and fixed: HDD ready checks now
  include wlan_vdev_mgmt_tx_helper_is_ready() (tx_begin
  predicate), so a helper driven out of START/CONN_PROGRESS by
  restart/disconnect/DOWN is recreated instead of wedging TX.
  SUSPEND_RESTART self-drives to STOP (disproven concern);
  HOST_RESTART reachability remains suspected, now self-healing.
- M18 pre-identification exits fixed: helper START response is
  delivered from the dispatcher-identified vdev when the WMA
  table is unusable, mirroring the STOP handler; RESTART
  resp_type maps to RESTART_RESP/REQ_FAIL.
- H9: send-failure sub-case disproven (all synchronous failures
  pre-queue); FIFO descriptor reuse shrinks the duplicate-after-
  realloc window. Still blocked on FW exactly-once contract.
- H13: per-rollback-point audit confirms quarantine is the only
  safe option except self-peer-create failure, where the existing
  correlated helper delete could be reused; that is optional
  availability hardening (quarantine already prevents collision),
  not taken in closure to avoid create-path sleep/lifecycle risk
  without build validation. Blocked-with-mitigation stands.
- M11: HTC-failure synthetic retirement (orphan+quarantine, no
  DMA free) is feasible but needs WMI->WMA callback layering and
  deferred work; normal-operation flush reachability suspected,
  CE-cancel-masquerades-as-success remains a contract blocker.
  Not taken in closure; descriptor wedges until pdev-close
  synthetic retirement, as before. Genuine limitation.
- C2 unchanged blocked. New L7 CSR session wedge fixed.
- Commits: fa06f7d3d→ebf557573 (channel recording),
  80f055596→bc53255ca (ready predicate + phy_mode),
  0ef55b036→1629703cb (START pre-ID delivery),
  29d749af1→298d6a7b (FIFO reuse + CSR rollback), plus this
  ledger commit. git diff --check clean; checkpatch on the
  closure diff: no errors/warnings in new code except
  Signed-off-by convention (not used by this branch) and
  CamelCase CHECKs on pre-existing CSR field names.
  No build/flash/TX run; nothing validated. Source
  implementation is complete for build validation; remaining
  genuine blockers are C2/H9/H13/M11 as above plus build and
  authorised device validation.

## Final residual-risk + build validation pass (2027-01-01, hardening-2)

Remote verified: hardening-2 83938963f, primary
qcacld-hidden-sta-implementation 2258af071 untouched. Three
independent audits (mgmt_txrx/HTC/DMA, helper/HDD/SME/WMA,
integration/ledger) found new confirmed defects, fixed:

- H9 sharpened: duplicate completion in pre-send window claimed
  the new incarnation and submitter then sent freed nbuf.
  Fixed with send_started gate (6957bed96->2ac46eb80): FW claim
  rejects ACTIVE+submitting+!send_started; mark failure returns
  success-equivalent without sending. Residual: duplicate after
  send-started indistinguishable from fast legitimate completion;
  FW exactly-once assumption remains, token (32-bit echoed
  desc_id in FW API) structurally feasible but unproven on surya
  FW and host desc_id is uint16_t -- not shipped.
- Wakelock/runtime-PM transition race: delayed allow could clear
  protection after new submission's prevent no-opped. Fixed with
  desired/applied split + wakelock_pm_lock serialization
  (6957bed96->2ac46eb80). On surya prevent/allow are SNOC no-ops;
  wake lock itself was the exposed part.
- WMA mgmt caller NULL-peer assert + dead download block fixed
  (6957bed96->2ac46eb80).
- SSR reinit window: admission reopened on target_ready alone
  (set at hif_enable, before reinit completes). Now gated on
  target usable = ready && !recovering && !load/unload &&
  !fw_down (0e580363f->b184d194f).
- Delete-response status was dropped: error rsp cleared pending
  and unblocked recreation with FW state possibly extant; CSR
  post-failure leaked session/WMA/FW unquarantined; HDD
  try-get-ref discarded delete status. All now quarantine
  (0e580363f->b184d194f).
- MLME inflight underflow unguarded; idle event force_set
  poisoning; submit-failure wedge never self-healed (peer
  loss/collision). Fixed: dec-if-positive, reset-then-set,
  bounded 16-failure streak destroy/recreate
  (0e580363f->b184d194f).
- Build fix: local named `current` collided with arm64 macro
  (b54539ad2->56d2a7514).

Blocked dispositions unchanged, re-verified: C2 no DMA fence
(SNOC dummy reset; hif_ce_stop comment asserts, does not prove;
ICNSS power-off/SMMU not sequenced as fence) -- orphan+
quarantine retained. H13 true rollback blocked except self-peer
point (optional, not taken); quarantine also does not stop
generic vdev ID/MAC reuse -- documented residual. M11 HTC:
EpTxComplete not guaranteed (SSR suppression, lookup-flush
false branch leaks pending_cmds/WMI buf), CE cancel masquerades
as success, flush Tag ignored, callbacks under LOCK_HTC_TX;
synthetic retire feasible for TxQueue-flush case but needs
WMI->WMA layering + deferred work -- not taken; wedge until
pdev-close retire stands. Residuals: M18 pre-ID exits above WMA
rely on timer synthesis; M22 HOST_RESTART ends UP, self-heals
on next TX; shutdown quarantine-clear race suspected only;
teardown worst case ~56s per delete under HDD mutex, SME waits
not force-woken by FW-down; helper fixed 20MHz, radiotap
rate/retry ignored -- documented limitations. Suspected
sub-aspects remain in M11/M18/M22/L4/H13 (mechanisms shown,
reachability unproven); "0 suspected/open" in earlier counts
means no entry whose sole status is suspected -- corrected here.

Build validation (authorised this pass): nethunter_surya_defconfig,
Clang/LLD 23.1.8, LLVM=1 LLVM_IAS=1, Image.gz dtb.img dtbo.img
all produced, exit 0, zero warnings in final log. One compiler
error found and fixed (`current` macro collision, above); no
linker errors. Generated config verified: KSU/SUSFS/RTL8188EU/
CAN_SLCAN/CAN_EMS_USB/ANDROID_SIMPLE_LMK/QCA_CLD_WLAN=y, zero
=m, LOCALVERSION=-Nethunter. Note FEATURE_MONITOR_MODE_SUPPORT
is a qcacld make variable (default_defconfig), not in .config.
Symbols in System.map incl. hdd_mon_mgmt_inject_xmit,
sme_vdev_create_mgmt_tx_helper, wlan_vdev_mgmt_tx_helper_is_ready,
wlan_mgmt_txrx_desc_mark_send_started. Kernel string
4.14.357-Nethunter. Package surya_nethunter_20270101-hidden-sta-
hardening2.zip sha256
30f8b34903c7c1f8a73d48155b4620e338791081c9353713f0e882aa13a64acd
(not a flashing clearance). Entries fixed in this pass are
fixed+build-verified; runtime still unvalidated. No flash/TX.

## HB-4/HB-5 + residual audit pass (2027-01-02, no build authorised)

- HB-4 WMI critical-event counter leaks: fixed-source
  (d42c01c85->d4ceecf82). Criticality stored in event params at
  increment; exactly one decrement in handler, discard/flush, or
  scheduler-post-failure terminal path. Scheduler dequeue under
  mq_lock makes handler/flush mutually exclusive; post failure never
  queues. Scheduler dequeue-without-handler (deregistered queue) now
  runs flush_callback instead of dropping the message. Validation:
  source trace + git diff --check + checkpatch 0 errors; build and
  runtime unvalidated this pass.
- HB-5 CE num_sends_allowed: fixed-source (a67f7a61b->881efdb00).
  Compiled surya variant is legacy (no LITHIUM for ICNSS/SNOC);
  legacy and SRNG sendlist are both all-or-nothing by ring-space
  pre-check, so restoring nfrags on synchronous failure cannot
  double-restore. Completion restore capped at pipe capacity
  (max_sends_allowed = src_nentries-1) so unmatched/post-reset/CE4
  completions cannot inflate the budget. Validation: source trace,
  diff --check, checkpatch; build/runtime unvalidated.
- Monitor channel change stranded helper on old freq (unintended
  MCC) and self-peer delete failure masked as delete success:
  fixed-source (9668f0f40->a2225bd86). Channel-change paths destroy
  mismatched helper (admission stays open, recreate on next TX);
  peer-remove error recorded in del params and preserved by delete
  response callback so SME quarantines.
- C2 blocked: no DMA-stop ack in SNOC/ICNSS/CE/HTC chain; ordering
  frees generic buffers before FW-off; cancel is bookkeeping only
  (ce_api.h precondition unestablished). Dependency: PLD/ICNSS
  reset+CE-drain ack sequenced before cleanup, documented CE stop
  sequence, or FW flush ack. Orphan+quarantine retained.
- H9 blocked: completion carries desc_id+status only, no host nonce;
  generation token in desc_id structurally feasible but FW echo/
  range acceptance unproven on surya; needs authorised device TX
  test or FW exactly-once guarantee. FIFO mitigation stands.
- H13 blocked/mitigated: delete-rollback feasible post-obj_create
  only after guard fixes; obj_create-internal failures have no
  SME-visible ID, generic ID/MAC reuse unprotected, delete ack
  ID-only and timeout-synthesised. Quarantine retained.
- M11 blocked: TxQueue flush case is host bookkeeping gap fixable
  with WMI->WMA layering + lock deferral (not implemented);
  CE-issued cancel masquerades as success, needs status plumbing.
  Pdev-close synthetic retire remains exactly-one backstop.
- Heartbeat: 70ms window starts after probe-send return, single
  global timer, probe TX/response unproven by logging, weak RF
  alone insufficient; no timeout/config change without timestamp
  evidence (HB entry, probe submit/completion, timer, response
  processing, MCC/PS/scan overlap, drop counters).
- No build, flash, or TX test this pass (not authorised).
  Injection not ready while C2/H9/H13/M11 remain blocked.

## Independent-review follow-up (2027-01-02, no build authorised)

- HB-5 cap claim corrected: capacity cap alone did NOT make
  unmatched/duplicate/unreserved completions harmless while TX was
  outstanding (max=31,num=30,R=1: duplicate restores to 31, phantom
  credit; CE4 fastpath completions steal reserved credit; sync
  restore could exceed max given pre-existing phantom). Scalar
  outstanding count is mathematically equivalent to the cap.
  Fixed-source (c09ad0a4c->67be3dee1): per-descriptor reserved_slot
  flag set by reserved sendlist under ce_index_lock, captured and
  cleared at completion/cancel consumption, restore only flagged
  slots (legacy + SRNG); unreserved submitters clear the flag;
  ce_batch_send/ce_send_single now hold ce_index_lock and batch
  decrements deltacount. Cap retained as containment only.
  Residual: HW read-index replay landing on a different legitimate
  reserved descriptor is indistinguishable at this layer; budget
  stays consistent with ring occupancy.
- HB-4 re-audit defects fixed-source (ac02c0763->033253d2): worker
  flush called void* flush_callback uncast (compile error);
  process_fn double-read across unsynchronised deregistration;
  legacy WMA/SYS handlers unchecked; deregister wrote map[qidx]
  instead of map[qid]; cds_open error path freed wmi_handle before
  scheduler flush (discard decrement in freed memory) — now
  dispatcher_disable before err_wma_close. Unresolved: producer
  race vs scheduler_disable can strand a message (zero-times
  cleanup, leak not UAF after ordering fix); scheduler_deinit
  destroys without flushing; flush callbacks in worker context
  census showed no direct sleep/post, indirect objmgr/scan
  listener effects unproven.
- Peer-delete/channel-change defects fixed-source
  (ca5dd2d5e->a708a3ffa, 304469fa3->363d960e4): peer-delete status
  was written after detach published the param (inline/concurrent
  delete-response callback could read SUCCESS, SME free param,
  write into freed memory, lose quarantine) — now recorded before
  detach. Channel change now invalidates stale pending ensure and
  ensure work revalidates frequency, preventing helper recreation
  on the old channel. Lock ordering sound; synchronous destroy
  under rtnl is a latency tradeoff, not a correctness defect.
- Validation: git diff --check clean, checkpatch 0 errors on each
  diff (5 style checks on HB-5). No build/flash/TX authorised or
  performed; nothing build- or runtime-validated this pass.
  C2/H9/H13/M11 unchanged, injection not ready.

## Scheduler gate + HB-5 consumption pass (2027-01-02, no build authorised)

- Scheduler producer/shutdown race fixed-source
  (3c74ecabc->32c30b21f): every producer funnels into
  scheduler_post_msg_by_priority; the old unlocked sch_thread
  check allowed a producer to pass, stall in validation/dup,
  and enqueue after scheduler_disable flushed, returning SUCCESS
  for a message that would never be processed or flushed (leaked
  body/accounting, stale delivery into next SSR epoch, list
  destroy assert at deinit). Now an accepting+generation gate
  under post_lock: entry capture, authoritative recheck atomic
  with enqueue (lock order post_lock -> mq_lock, no callback,
  flush or allocation under post_lock), disable closes the gate
  after worker exit and before flush, so accepted implies
  flushed-or-processed and later posts reject with producer-owned
  cleanup (existing caller contract). Generation bump rejects
  stale-epoch producers after re-enable. Double-disable returns
  success after residue flush instead of hanging; double-enable
  rejected; deinit enforces disable, closes gate, flushes residue
  before destroying queues/events/pool; register/deregister
  table updates under post_lock with qid/qidx guards.
  Residual: lifecycle calls (enable/disable/deinit) still assumed
  serialised by HDD state machine; a producer stalled across a
  full deinit+reinit+enable that enters only after re-enable is
  indistinguishable from a new producer (body lifetime is then
  the caller's); ignored-return callers with heap bodyptr leak on
  rejection as they already did on stopped-thread rejection;
  watchdog sch_thread read and suspend-resume disable wait are
  pre-existing and unchanged.
- HB-5 sw_index fast-forward fixed-source
  (07599a1eb->8062348f2): inline DATA_CE_UPDATE_SWINDEX assigned
  sw_index directly at fast/batch/single/sendlist sites, skipping
  HW-completed unreaped descriptors without consumption --
  stranded reserved_slot flags (credit never restored, later slot
  reuse overwrote the flag) and stale hw_index causing
  completed-next to consume uncompleted slots. Surya-reachable
  (inline update enabled, CE4 mixes unreserved fastpath with
  reserved HTT H2T). Replaced with ce_advance_sw_index_locked:
  validates new index within [sw,write], consumes each skipped
  descriptor exactly once (context cleared, slot restored iff
  flagged, matching CE4 reap callback-suppressed semantics),
  hw_index=sw_index. ce_update_tx_ring now locked and consuming.
  Legacy cancel lock_bh; cleanup-on-pipe return->continue;
  completion lock created and budget reset before send-callback
  registration; NULL pipe_info credit loss now logged.
- HB-5 SRNG fixed-source (46e0c6876->0cdc5eb49; SRNG not compiled
  on surya, code correctness): sendlist partial submission was
  reachable (num_avail measures HW space, posting consumes
  reaped slots) and left a live gather chain DMA-reading an
  nbuf HTC unmaps/requeues on failure. Now single-access-session
  preflight (num_avail + new hal_srng_src_num_reaped under
  SRNG_LOCK) decides failure before first descriptor; posting
  loop cannot fail. ce_send_nolock_srng NULL path no longer
  leaks SRNG_LOCK. Cancel/revoke take ce_index_lock (lock order
  ce_index_lock -> SRNG_LOCK). SRNG ring setup and ce_init
  re-entry zero reserved flags/contexts/indices paired with
  budget reset. Legacy SNOC all-or-nothing re-proven (delta
  pre-check, dummy target access, delta arithmetic; partial
  branch unreachable); legacy PCI partial submission remains a
  documented boundary, credit exactly-once via unmark+sync
  restore but buffer ownership invalid there.
  Residual: IPA uC owns CE5 externally with no host exclusion
  enforcement; batch/single are legacy-format writers hard-wired
  to CE4 (would corrupt an SRNG ring if called there);
  plain-vs-bh ce_index_lock holders remain in service_reg/recv
  paths (pre-existing); HAL reaped-count helper needs HAL-owner
  confirmation; descriptor->doorbell barrier relies on
  iowrite32 semantics, not independently verified.
- Validation: git diff --check clean each commit; checkpatch
  0 errors/0 warnings (style checks only). No build, flash,
  install or TX authorised or performed; nothing in this pass is
  build- or runtime-validated. C2/H9/H13/M11 unchanged,
  quarantine preserved, injection not ready. Stop before kernel
  build/device testing pending separate authorisation.

## Final narrow review (from 3236a1b1e, source-reviewed only)

- CE advance guard fixed-source (4f7c4c075): ce_advance_sw_index_locked
  (ce_service_legacy.c) dereferenced src_ring before its NULL check
  (dead check; callers dereference first, live CE4 handle always has
  a ring, teardown hazard is UAF not NULL). Now CE_state/src_ring
  checked first, helper refuses non-htt_tx_data pipes (callback
  suppression is only reap semantics for HTT H2T under TXCOMPACT
  non-EPPING; EPPING/no-TXCOMPACT configs would leak HTC lookup
  entries if advance ran there), and rejects HW indices with bits
  above nentries_mask before masking (dead-target 0xffffffff / DDR
  all-ones previously masked into the outstanding window and could
  consume DMA-live descriptors). ce_update_tx_ring validates count
  <= outstanding before CE_RING_IDX_ADD (wrap consumed uncompleted;
  dead API in-tree, genoa-PCI config only). Partial sendlist failure
  asserts queued==0 (unreachable SNOC; queued gather would DMA-read
  a buffer HTC unmaps on failure). Legacy cancel sets
  hw_index=sw_index forcing DDR refresh before reap.
  Ownership table (CE4): reserved HTT data/misc, ce_send_fast,
  batch/single (no in-tree caller) all retire nbuf via HTT
  completion/misclist, not CE callback; context drop + flag-gated
  restore exactly-once under ce_index_lock (advance/reap/cancel
  capture-and-clear). Direct ce_send (BMI CE0, diag ultimate CE)
  and IPA CE5 never reach advance; WMI pipes gated out by
  htt_tx_data. Residual: in-range stale/corrupt SRRI indistinguishable
  from HW completion (inherent HW trust); reset-with-outstanding
  context leak; plain-vs-bh lock holders pre-existing.
- Scheduler lifecycle fixed-source (9a541512e): context is static,
  producers fetch global per post (no cached ctx), gate proves
  accepted=>processed-or-flushed and entry-captured stale posts
  rejected across epochs. Defects fixed: post_lock/waitqueue
  initialised once (re-init under a late producer broke mutual
  exclusion), fields reset under lock (stale sch_last_qidx/handlers
  survived deinit), lifecycle mutex + inited flag serialise
  init/enable/disable/deinit (double-init/enable, flush stealing
  new-epoch messages, double shutdown-completion wait), in-flight
  producer count waited in deinit before flush/destroy (producer
  stalled in validation/dup/wake touched destroyed queues/pool).
  Residual assumptions: producer delayed before gate entry across
  disable+enable captures new generation (indistinguishable without
  caller epoch token or proven producer quiescence); lifecycle
  callbacks must not re-enter enable/disable/deinit; ignored-return
  callers leak bodyptr on rejection as before.
- Validation: git diff --check clean; checkpatch 0 code
  errors/warnings (Signed-off-by/description convention only);
  call-site/lock/ownership tracing. No build/flash/install/TX;
  nothing build- or runtime-validated. C2/H9/H13/M11 unresolved,
  quarantine preserved, injection not ready.

## Scheduler regression + final source audit (2027-01-02)

- Missing-braces regression fixed-source (e8e250615):
  scheduler_post_msg_by_priority() had an unconditional
  goto post_done after the scheduler_core_msg_dup() NULL check:
  every successfully duplicated message leaked from the pool, was
  never enqueued, and status was returned uninitialised (breaking
  e.g. WMI critical-event exactly-once accounting). Braced the
  failure block; status initialised defensively. Posting audit:
  sole implementation, all public APIs funnel into it;
  post_inflight inc only under post_lock when accepting, every
  later path reaches post_done exactly once; bodyptr remains
  producer-owned on every failure return, handler/flush-owned on
  success (flush_callback or qdf_mem_free fallback).
- Deinit drain fixed-source (1588cce29): interruptible wait
  result was ignored; a signal let deinit destroy queues/pool
  under entered producers. Now loops until post_inflight == 0.
- CE reap HW-index validation fixed-source (c39be19b2):
  ce_completed_send_next_nolock_legacy refreshed hw_index from
  DDR unvalidated; beyond-write values consumed never-submitted
  descriptors, mask-bit values spun reap loops under
  ce_index_lock. Same rejection as ce_advance_sw_index_locked.
- Remaining scheduler risks (documented, not fixed): pre-gate
  delayed producer enters new epoch (no caller epoch token);
  register/deregister qidx aliasing on partial/out-of-order use
  (CDS flow safe, API unenforced); handler snapshot vs
  deregistration lifetime, legacy/HDD double-read NULL-call;
  disable-during-suspend deadlock; gate open during worker
  shutdown (success-then-flush); disable does not drain
  post_inflight; context publication before queues/events exist;
  unlocked preliminary reads can debug-panic on transient
  deregistration; get_queue_size bounds/locking latent.
- Remaining CE risks: SRNG config does not link
  (ce_advance_sw_index_locked legacy-only, batch/single legacy
  format on SRNG rings); SRNG sendlist partial failure returns
  success; SRNG recv-enqueue target-access leak; teardown
  cleanliness assert tautology; legacy ring setup trusts HW
  indices; hif_send_head sync restore uncapped vs budget reset;
  reset pairing incomplete (dest/status rings, stale state).
  Surya compiles legacy CE; SRNG items are not surya-reachable.
- Validation: git diff --check clean; checkpatch on changed
  files; call-site/ownership/lock tracing. No build, flash,
  install or TX; nothing build- or runtime-validated.
  C2/H9/H13/M11 unresolved, quarantine preserved, injection
  NOT READY.

## Final scheduler lifecycle hardening (from 32377b224, source-reviewed only)

- Scheduler publication fixed-source (d15152cc7):
  scheduler_create_ctx() published gp_sched_ctx before queues,
  mappings, events, waitqueue and timer existed; public ops
  (register/deregister/get_queue_size/resume/wake/masks) could
  act on partial or destroying state. Now create returns the
  unpublished static context, scheduler_publish_ctx() runs as
  the final init step (initialized flag under post_lock, then
  smp_store_release), deinit clears initialized/accepting and
  unpublishes before destroying events/queues/pool.
  scheduler_get_context() no longer QDF_BUGs on NULL (late
  callers reject cleanly, incl. PANIC_ON_BUG builds).
  Invariant: gp_sched_ctx non-NULL => fully initialised;
  initialized true only between publication and deinit gate
  closure. Resume/wake/event-mask ops enter via post_inflight
  accounting so deinit drain covers them; register/deregister/
  get_queue_size/legacy+HDD callback writes serialised by
  post_lock + initialized check; legacy/HDD callbacks
  snapshotted once under post_lock (no double-read NULL call).
- Deinit drain fixed-source (same commit): wait passed
  &post_drained_wq to wait_event_interruptible (bogus label
  address as waitqueue head) and busy-looped on pending
  signals. Now uninterruptible wait_event on the head itself;
  every entered producer/operation decrements post_inflight
  on every exit and wakes on zero transition.
- Posting reads fixed-source: preliminary qid->qidx/handler
  reads moved under post_lock (registration order previously
  exposed mapping-without-handler, spurious debug-panic/
  reject during CDS registration); final recheck also
  verifies queue identity (sch_msg_q[qidx].qid == que_id).
  Register allocates first free slot (append-at-count
  overwrote a live module after partial deregistration),
  rejects duplicate/NULL/negative qid; deregister clears
  mapping/handler/qid and decrements count only on success.
- Disable-while-suspended fixed-source: disable now clears
  suspend bit and sets resume event after shutdown bits
  (worker in resume wait could never produce shutdown
  completion); enable clears stale suspend bit.
- Producer epoch limitation retained: a producer paused
  before post_lock gate entry across disable+re-enable (or
  deinit+re-init+enable) captures the new generation and can
  enqueue a stale message; indistinguishable from a new
  producer without a caller epoch token or proven producer
  quiescence before teardown. Entered producers are fully
  protected (generation capture + enqueue recheck atomic
  under post_lock; accepted => processed-or-flushed).
  Handler lifetime after deregistration likewise requires
  disable-first ordering (CDS close) or in-flight tracking;
  snapshot fixes NULL call, not use-after-teardown.
- CE recheck fixed-source (01c1b1a77): legacy ring setup
  validates HW src/dest indices < nentries (sentinel reset
  to empty ring + programmed write index; first submit
  previously indexed contexts/flags/descriptors OOB);
  entries-done send/recv reject sentinel/beyond-write HW
  indices (EPPING recheck spin under ce_index_lock);
  plain ce_index_lock sites converted to _bh (legacy revoke,
  entries-avail, per-engine outer lock; inner plain
  unlock/relock keeps BH disabled around callbacks);
  sendlist advance DATA_CE guard added; batch/single/update
  refuse SRNG rings (legacy format/doorbell) and SRNG stub
  for ce_advance_sw_index_locked fixes SRNG link;
  hif_send_head sync restore capped at max_sends_allowed;
  restore-slot checks pipe_info before clearing flag
  (legacy+SRNG); ce_fini NULL check, poll timer freed before
  rings regardless of dest ring, h2t cleanup assert uses
  real write_index. Advance/reap NULL ordering, high-bit
  rejection, outstanding validation, HTT-only suppression,
  ce_index_lock and exactly-once flag restore re-verified.
  Retained limitation: in-range stale HW index (<= write,
  ahead of true completion) is indistinguishable from
  genuine completion and can consume/restore early over
  DMA-live descriptors. Remaining documented CE risks:
  SRNG bogus tail-pointer reap loop, SRNG setup/teardown
  ownership, reset/re-init pairing and unlocked budget
  reset, EPPING callback-suppression inconsistency,
  partial-submission failure semantics if invariants break,
  send_cb registration without ce_index_lock. Surya compiles
  legacy CE; SRNG items not surya-reachable.
- Validation: git diff --check clean; checkpatch 0 errors/
  0 warnings on CE diff (3 type-style checks); targeted
  call-site/ownership/lock tracing, two independent audits.
  No build/flash/install/device/TX; nothing build- or
  runtime-validated. C2 DMA quiescence, H9 duplicate/late
  completion, H13 helper-create rollback, M11 HTC flush/
  cancel unresolved; quarantine preserved; injection
  NOT READY.

## Fix round 1 (scheduler + heartbeat), 2027-01-02

Base local `c826cbaf9` / remote `36ae0b770a93a1528fb91a581c0e231435e42b44`
on `qcacld-hidden-sta-hardening-2`, verified clean before work.
Primary branch untouched, quarantine preserved. No build, flash,
install, device test or management TX in this round; every item
below is fixed-source at best, nothing build/runtime validated.

- Class B scheduler callback deregistration race fixed-source
  (270dcb295→9ae308f36): per-slot state {FREE, REGISTERED,
  DRAINING} + slot_active count + per-slot waitqueue (initialised
  once with post_lock, never destroyed). Worker snapshots
  process_fn/qid under post_lock only while REGISTERED and counts
  slot_active, executes unlocked, decrements+wakes; DRAINING/FREE
  queues are skipped with messages left queued. Queue flush
  (deregister, disable, deinit, cds flush) counts in slot_active
  for its whole duration. Deregister clears mapping/handler/qid
  and marks DRAINING under post_lock, flushes the single queue
  unlocked, waits uninterruptibly for slot_active==0, then marks
  FREE; register only takes FREE slots with slot_active==0, so
  old messages can never reach a re-registered handler and no
  handler/flush callback outlives deregistration. Register and
  deregister count in post_inflight (not the lifecycle mutex), so
  deinit cannot destroy queues under them. Self-deregistration
  from the worker thread (own callback) is detected
  (current == sch_thread) and rejected; flush callbacks must not
  deregister the slot being flushed (re-entrant deregister of a
  DRAINING slot is rejected, mapping already cleared). No
  callback runs under post_lock. cds_open error path: rollback/
  deregister runs while worker runs and PE/SME still open, flush+
  drain is safe there; cds_close: worker disabled and queues
  flushed before deregister_all_modules at the end, active==0,
  flush empty. Residuals: legacy WMA/SYS handlers and the HDD
  suspend callback are snapshotted under post_lock (no NULL call)
  but not drain-tracked; they rely on disable-before-teardown
  ordering. Register concurrent with a disable flush that has
  not yet reached the slot is lifecycle misuse and can flush new
  messages; CDS does not do this.
- C-1 fixed-source (1e4e1ebca→52b1fc7eb): all 13
  QDF_BUG(sched_ctx) sites removed (10 scheduler_api.c, 3
  scheduler_core.c); every site already had a NULL check
  immediately after, so NULL context (before init/after deinit)
  now rejects cleanly instead of panicking in PANIC_ON_BUG
  builds. QDF_BUG on msg/callback/timer arguments retained.
- SC-E fixed-source (same commit): NULL-handler exits in the
  scheduler queue handlers (target_if no handler/no context,
  timer no legacy handler/no timer callback/no context, os_if/
  mlme/scan no callback) now run flush_callback (or free
  bodyptr) and clear both fields, since the body provably was
  not consumed. Ownership contract documented at
  scheduler_msg_process_fn_t: a handler that ran owns the body
  even on error and the worker never flushes after it, so
  consumed-then-error cannot double-free. Residual: PE/SME
  handlers returning E_FAILURE on NULL mac_ctx still leak the
  body; not flushed there because flush callbacks may dereference
  the closed MAC context.
- SC-A suspend lost-wakeup fixed-source (2f7589c7a→695da3a52):
  HDD re-arms mc_sus_event_var with reinit_completion() before
  setting the suspend mask (it was init-once, so a stale/late
  complete() poisoned the next suspend); suspend timeout now
  clears the mask and calls scheduler_resume() unconditionally
  instead of goto resume_tx leaving a just-suspending worker
  parked forever with is_scheduler_suspended false.
  scheduler_resume() clears the suspend bit and sets the resume
  event under sch_thread_lock, serialised against the worker's
  test-and-clear + event reset under the same lock, closing the
  reset-erases-resume race. Worker also checks the suspend bit
  between messages (busy queue no longer starves the handshake
  to timeout), leaving messages queued and re-arming POST so
  they process after resume.
- SC-B fixed-source (0ac41c39c→39149a7c1):
  cds_register_all_modules() propagates the first error
  (legacy handlers included) and rolls back exactly the modules
  registered, in reverse order; cds_open now checks the result
  and goes through deregister_modules/sme_close instead of
  succeeding with a missing queue. cds_deregister_all_modules()
  attempts every module and returns the first error instead of
  overwriting status; cds_close logs it without aborting close
  (worker already disabled/flushed, so no dispatch into freed
  context; a leftover registration surfaces as a propagated
  duplicate-registration failure on next cds_open).
- HB-A fixed-source (db0f1452e→b1c6db927):
  lim_send_heart_beat_timeout_ind() no longer posts
  bodyptr=&gpSession[i] with NULL flush_callback (queue flush
  would qdf_mem_free an interior array pointer). Message now
  carries bodyptr=NULL, a noop flush_callback, and
  bodyval=vdev_id|generation<<8; generation is preserved across
  the pe_create_session() memset and bumped per slot reuse.
  Handler resolves via pe_find_session_by_vdev_id and validates
  valid+generation before any dereference, rejecting stale/
  recreated sessions.
- HB-D fixed-source (same commit): duplicate HB trigger while
  LimHBFailureStatus is already true is ignored both at post
  time and in the queued-message handler, so it no longer
  resets LimRxedBeaconCntDuringHB, resends the probe or re-arms
  the probe timer. Residual: IBSS/DFS paths do not set
  LimHBFailureStatus, so duplicates there are not suppressed.
- HB-C fixed-source (same commit): currentBssBeaconCnt is
  snapshotted at HB entry; at probe timeout, resumed beacons
  (count advanced) or a counted probe response/beacon mark the
  AP alive, clear LimHBFailureStatus and skip teardown (the old
  alive path left the flag set forever). Probe TX status is
  captured and logged; bounded retry (max 2, each with a fresh
  full probe window) happens only when the probe provably never
  left the host (TX error) -- retrying a successfully sent
  probe was rejected as it only delays teardown of a dead link.
- HB-B fixed-source (same commit): SIR_LIM_PROBE_HB_FAILURE_TIMEOUT
  is posted at normal priority instead of put-front, so beacon/
  probe-response messages already queued are processed and
  counted before the timeout handler runs; other LIM timers
  keep high priority. Chosen over timestamping responses as the
  smallest safe change; delay is bounded by queue drain.
- HB-E fixed-source (same commit): per-session probe deadline
  (monotonic ms) recorded at HB entry and on retry; the shared
  global timer expiring early for a session (another session
  re-armed it) skips that session and re-arms the timer.
  Re-arm uses the configured probe timeout, which is >= any
  remaining window, so evaluation can be up to one window late
  but never early.
- Validation: git diff --check clean overall and per commit;
  checkpatch per commit: slot commit 0 errors/0 warnings/2
  checks, C-1/SC-E 0/1/0 (pre-existing typedef spacing in touched
  context), SC-A 0/0/0, SC-B 0/0/2, heartbeat 0/5/29 (mostly
  pre-existing CamelCase/type style in touched LIM lines).
  Targeted lock/ownership/lifecycle tracing per item above.
  No build/flash/install/device/TX. C2 DMA quiescence, H9
  duplicate/late completion, H13 helper-create rollback, M11
  HTC flush/cancel remain unresolved; quarantine preserved;
  injection NOT READY.

## Fix round 2 (CE/HIF/HTC/WMI), 2027-01-02

Base local `cdde2a410` / remote
`604b340bbc1de5c1a4cd6d40ac471d08205f232e` on
`qcacld-hidden-sta-hardening-2`, verified clean and remote head
confirmed before work; each commit snapshot-pushed via the GitHub
connector with head verified before/after and sync record updated.
Primary branch untouched, quarantine preserved. No build, flash,
install, device test or management TX; fixed-source at best,
nothing build/runtime validated.

- WMI event table fixed-source (35a6360d→bf01e07a): unregister
  swap-with-last moved event_handler/event_id but not ctx, so the
  moved handler inherited the removed handler's rx context and a
  later register reused stale tail ctx. Both register variants and
  both unregister variants now mutate all three parallel arrays
  plus max_event_idx only under soc->ctx_lock (previously ctx-only);
  unregister clears the tail slot. RX lookup
  (wmi_process_control_rx, __wmi_control_rx) snapshots handler+ctx
  atomically under ctx_lock and invokes unlocked -- ctx_lock is a
  leaf (no alloc/callbacks held), so no lock-order break; this
  closes torn reads (wrong handler/ctx, NULL tail call) across a
  concurrent unregister. Residual: snapshot does not extend
  handler lifetime; a handler unregistered concurrently may run
  once from a pre-unregister snapshot, so handler-context teardown
  still requires caller quiescence (pre-existing contract, not
  proven per unregister call site). NULL handle/soc/handler guards
  added (unregister_event dereferenced wmi_handle->soc unchecked).
- WMI TX completion fixed-source (same commit): wmi_htc_tx_complete
  early return on unmapped endpoint leaked htc_pkt, WMI buffer and
  the pending_cmds increment. Now frees both buffers as the normal
  path does; pending_cmds decremented only when the owner is
  identifiable (exactly one pdev handle exists in the soc -- handles
  are created once and removed only together at detach, so it must
  be the sender). Residual: zero/multiple-handle orphan leaves
  pending_cmds drift until detach rather than decrementing a
  possibly-wrong handle.
- HTC accounting fixed-source (a7add4c6→e4c7a194):
  htc_lookup_tx_packet decrements ul_outstanding_cnt only when a
  packet is actually found/removed (miss/duplicate/late completion
  drove it negative). htc_flush_endpoint_txlookupQ: dead guard
  `!endpoint && endpoint->service_id` replaced with target/id
  bounds validation before forming the pointer; dequeue+count
  settlement under lookup->TX lock order, one decrement per flushed
  packet, drift reset to 0 on empty queue, completion/free unlocked
  (callbacks no longer run under LOCK_HTC_TX). reset_endpoint_states
  explicitly resets ul_outstanding_cnt, TxCredits, TxCreditSize,
  TxCreditsPerMaxMsg and SeqNo. TxCredits decision: flushed
  packets' credits are NOT restored -- FW credit reports and
  wholesale reassignment at service connect own the balance, so
  restoring would double-count; zeroing at reset only prevents
  spending stale credits before reconnect assignment. SeqNo is
  debug-only. htc_tx_completion_handler EpID bounds, flush_endpoint
  and get_tx_queue_depth bounds, htc_issue_packets NULL netbuf/frag
  requeue-at-head (mirrors map-failure; no callback under possible
  LOCK_HTC_TX with async_update) instead of leaking packet+credits.
  Residuals (M11): lookup flush with call_ep_callback=false still
  frees only the HTC packet (netbuf/pending_cmds leak on WMI SSR
  path); htc_stop/htc_flush_surprise_remove flush lookup queues
  only for WMI/HTC-CTRL endpoints and reset_endpoint_states
  re-initialises queues, orphaning any unflushed packets;
  htc_flush_endpoint_tx still completes under LOCK_HTC_TX.
- CE/HIF/SRNG guards fixed-source (1eb9fc1f→60c13488):
  ce_restore_reserved_slot_srng now capture-and-clears the reserved
  flag after the pipe_info check, mirroring legacy (duplicate
  consumption/reuse restored credit repeatedly). ce_cancel_send_next
  legacy+SRNG and ce_revoke_recv_next SRNG check CE_state before
  dereferencing src/dest ring; generic ce_completed_recv/send,
  ce_revoke, ce_cancel validate copyeng/scn/ring and ce_services
  ops before dereferencing scn. ce_init validates scn/CE_id and
  returns NULL for attr==NULL with no existing state instead of
  dereferencing attr->flags. hif_send_head validates
  hif_ctx/nbuf/pipe<CE_COUNT_MAX/nbytes (non-zero, <= nbuf len)
  before indexing pipe_info or walking fragments, returning failure
  so HTC requeues intact (old code asserted and continued).
  msi_data_count==0 modulo guarded at both MSI assignment sites.
  hal_srng_setup returns NULL on NULL hal/ring_params/table, bad
  ring_type, zero entries/entry_size or NULL ring base;
  hal_get_srng_ring_id rejects negative ring_num;
  hal_srng_max_entries/get_entrysize and hal_srng_src_num_reaped
  guard NULL/zero entry_size. Residuals: other HAL inline helpers
  still divide/modulo by entry_size/ring_size assuming a
  setup-validated ring (setup now rejects entry_size==0); per-engine
  CE reap paths assume ce_id_to_state[ce_id] non-NULL; SRNG paths
  not surya-reachable (legacy CE compiled).
- Mgmt RX short frame fixed-source (206b1808→7a441f60):
  tgt_mgmt_txrx_rx_frame_handler had no caller length guarantee and
  dereferenced the full 802.11 header plus action category/code.
  Frames shorter than sizeof(ieee80211_frame), and action frames
  without a full action_frm_hdr after the (possibly IV-shifted)
  mpdu pointer, are dropped; buflen widened from uint16_t.
- Skipped, needing reachability proof: CE double-init re-entry and
  dest-ring stale-index handling (no clearly-safe guard without
  proving the re-init/teardown ordering); documented here as
  residuals, unchanged.
- Validation: git diff --check clean overall and per commit;
  checkpatch per commit 0 errors/0 warnings (WMI 6, HTC 11, CE 3,
  mgmt 1 style checks, pre-existing type/CamelCase style in touched
  lines). Targeted lock/ownership/caller tracing per item above.
  No build/flash/install/device/TX. C2 DMA quiescence, H9
  duplicate/late completion, H13 helper-create rollback, M11 HTC
  flush/cancel remain unresolved; quarantine preserved; injection
  NOT READY.

## Fix round 3 (helper/HDD/PMO/WMA), 2027-01-02

Base local `5c1a37de1` / remote
`b3ce4cd1e86bfba3db24a8031ba67cffb92163e1` on
`qcacld-hidden-sta-hardening-2`, verified clean and remote head
re-verified via GitHub connector before work. Primary branch
untouched, quarantine preserved. No build, flash, install,
device test or management TX; fixed-source at best, nothing
build/runtime validated.

- C-1/C-3/S-2/S-5 HDD fixed-source (7045c21de→4f1fd732):
  channel_changed stranded pending_dev (adapter/freq nulled,
  dev reference leaked); now clear_pending helper. mon_chan_freq/
  mon_bandwidth cleared in teardown (after admission close) and
  in admission_open(adapter) before reopening, so reopen cannot
  admit TX on a stale channel; a new channel set must confirm.
  S-2: helper creation and TX-worker submission refused unless
  wlan_reg_get_channel_state_for_freq() == CHANNEL_STATE_ENABLE;
  passive/DFS/disabled/invalid monitor channels keep RX but the
  transmitting helper (no CAC/radar/passive association) is not
  created, and an existing helper is destroyed if regulatory
  state turns non-ENABLE. S-5: monitor netdev had no
  ndo_set_mac_address (generic eth_mac_addr fallback); now
  hdd_set_mac_address, which tears down a deferred/stranded
  helper before changing the monitor MAC it was derived from.
- S-3 PMO fixed-source (37d7c7d7a→1c8926dae): resume DTIM loop
  lacked the helper skip suspend already had; mirrored, including
  pmo_configure_vdev_resume_params.
- S-7/S-9/S-6(WMA) fixed-source (1df17f054→344c9ae75):
  wma_create_peer late NULL vdev MAC (and IBSS key alloc failure)
  returned error with FW/CDP/objmgr peer created and peer_count
  incremented; now wma_remove_peer unwinds all three plus the
  count, and the dead key_info allocation is freed.
  Global-monitor vdev detach sent DOWN to any vdev; helper (STA
  in global monitor mode) and NULL vdev now skipped.
  wma_send_vdev_del_resp post failure synthesized an error
  callback helper-scoped (sme_callback_ctx is set only by helper
  delete; generic deletes unchanged).
- C-2/C-4/S-6(SME/CSR/LIM) fixed-source (9741548cf→f1b8767ce,
  style 5eb4771c7→10b4bd64a): delete-post failure and
  synthesized-error completion now clean the CSR session under
  the SME global lock (idempotent; no-op when
  csr_process_vdev_del_rsp already ran) before obj_delete, so
  the session cannot wedge later creates. C-2 deferred reap:
  waiter timeout transfers its extra reference + obj_delete duty
  to a deferred owner under sme_helper_del_lock; the late
  matching-generation callback schedules a work that claims the
  pointer exactly once, cleans CSR session, obj-deletes and
  releases the reference in process context. Quarantine clear
  (SSR/module stop) claims the pointer, cancel_work_sync waits
  out a running reaper, and releases only the reference --
  generic shutdown owns logical deletion, so no double
  obj_delete. Timeout/response race settles as completed;
  superseded releases only. Pending/quarantine still block
  recreation until late response or clear. Residual: if the
  response never arrives and no SSR/module-stop clear runs, the
  object stays quarantined by design (not leaked past clear).
  S-6 synthesis also at LIM NULL WMA context (param freed),
  sme_process_msg global-lock acquire failure and SME-not-start
  (lock released first), and csr_process_vdev_del_rsp lock
  release failure (session already cleaned; helper callback
  takes no SME lock, only records/completes/schedules reaper).
- S-1/S-2/MLME races fixed-source (805dada47→2cb166f17):
  helper START bypassed LIM pre-vdev-start, leaving chan_id,
  maxregpower and preferred streams zero. vdev_mgr start param
  update now populates them helper-scoped from the same sources
  LIM uses (wlan_reg_freq_to_chan,
  wlan_reg_get_channel_reg_power_for_freq, create-time NSS
  mapped 2->2 chains else 1) and allow_ht for the HT20 phymode;
  regdomain already came from wlan_reg_get_dfs_region.
  maxpower/minpower/antennamax/reg_class_id have no setter
  anywhere in the tree (zero for every vdev) and were not
  fabricated. Same site refuses START on non-ENABLE regulatory
  state as the last gate before FW. Races: mgmt_tx_helper_ready
  bool under helper lock, set only by mark_ready, cleared by
  close_admission/mark_stopped/start_and_wait; tx_begin and
  is_ready check ready+closing+state under the lock (state was
  checked unlocked, racing generic DOWN). mark_ready/
  mark_stopped signal events under the lock and stop_and_wait
  resets stopped under the lock, closing lost-wakeup/stale-ready
  windows against start/stop resets.
- Multi-monitor global wedge disproven, no guard added: global
  monitor mode opens exactly one monitor adapter and
  add_virtual_intf rejects concurrency in that mode; pktcapture
  monitor add explicitly rejects an existing monitor
  ("only one is possible"). The single global helper/queue/
  admission therefore has exactly one possible owner adapter.
- Validation: git diff --check clean per commit; checkpatch
  per commit 0 errors (two warnings in SME/MLME commits fixed
  in 5eb4771c7; final diffs 0/0). Targeted lock/ownership/
  caller tracing per item. No build/flash/install/device/TX.
  C2 DMA quiescence, H9 duplicate/late completion, H13
  helper-create rollback, M11 HTC flush/cancel remain
  unresolved; quarantine preserved; injection NOT READY.

## Fix round 4 (config/CI/build/packaging/docs), 2027-01-02

No kernel source changes, no build/flash/install/device/TX. Local
commits on `qcacld-hidden-sta-hardening-2` from `0e7a10007`:
CI/packaging `80c81e17c`, safe `build.sh` `d00b6b703`, CAN select
prefix `9fd362d8d`, defconfig/README `98f2d4927`,
build.config/AndroidKernel.mk `4c41a9160`, plus this docs commit.
Snapshot-pushed except `.github/workflows/build.yml`: the GitHub
connector returns 403 for workflow files (integration lacks the
workflows permission), so that file needs a manual push; remote
therefore does not yet contain the CI changes.

- CI verify extended: KSU_SUSFS, KSU_MANUAL_HOOK (defaults y,
  KPROBES off), THREAD_INFO_IN_TASK, LTO_NONE, QCA_CLD_WLAN=y +
  profile "default" + FEATURE_MONITOR_MODE_SUPPORT in qcacld
  default_defconfig, CAN_KVASER_USB, LOCALVERSION/version
  4.14.357-Nethunter, MEMCG/DEBUG_FS unset, zero =m.
- Actions pinned to SHAs verified against official repos' tags;
  permissions split (build read-only, tag-only release job write);
  clang/LLD 23.1.8 asserted (llvm.sh unpinned, apt signature
  verification + version assertion instead); reproducible
  KBUILD_BUILD_TIMESTAMP from commit; only the three driver
  submodules fetched (checkout has no per-path submodule selection;
  kali builder not fetched). Kconfig submodule sources cannot be
  guarded: 4.14 Kconfig has no optional source.
- Packaging: stale-image assertions (exist, non-empty, newer than
  build start, cmp after copy), zip-content assertions, sanitized
  zip name with short SHA; banner/kernel.string corrected (POCO X3
  NFC surya / POCO X3 karna, crDroid 12.11/Android 16, smht96
  source). AnyKernel3 dtb/dtbo gitignored but still tracked;
  deletion needs manual `git rm --cached` (snapshot cannot delete).
- build.sh rewritten safe, mirroring CI; nethunter/Kconfig
  `select CONFIG_CAN_EMS_USB/KVASER` prefix fixed (was selecting
  nonexistent symbols).
- Defconfig: 11 Kconfig-proven dead lines hand-removed (8x DOCKER*,
  THIN_ARCHIVES, SECURITY_APPARMOR_BOOTPARAM_VALUE, DEFAULT_SECURITY
  string), header 4.14.356->357; not regenerated, no semantic change.
  CGROUP_NET_CLASSID is ON in final config (NET_CLS_CGROUP selects
  it) -- README corrected.
- Validation: `git diff --check` clean per commit, workflow YAML
  parsed with python yaml, `bash -n build.sh`. No build run.

### Ledger totals recount (2027-01-02)

Table entries: 44 (2 Critical, 13 High, 22 Medium, 7 Low) =
39 fixed-source, 4 blocked (C2, H9, H13, M11), 1 superseded
(M12 by H10). Post-table passes (HB-4/HB-5, scheduler/CE lifecycle,
fix rounds 1-3) fixed additional defects at fixed-source level;
they are recorded in their sections above and are NOT included in
the 44, so do not add the two counts together as a single total.
Terminology: "fixed-source" = committed + source-reviewed only.
"build-verified" applies only to the state covered by the
2027-01-01 final residual-risk build pass; every commit after that
pass (including fix rounds 1-4) is fixed-source at best. Current
HEAD is NOT build-validated and nothing is runtime-validated.
C2/H9/H13/M11 remain unresolved; injection NOT READY.

### Build-readiness checklist (next authorised build)

- [ ] Push `.github/workflows/build.yml` manually (connector 403),
      or run the build locally with `bash build.sh`.
- [ ] Confirm submodules at recorded SHAs (rtl8812au, rtl88x2bu,
      mt76); kali builder not required.
- [ ] clang/LLD exactly 23.1.8; `nethunter_surya_defconfig`.
- [ ] Config invariants pass (CI Verify config step list).
- [ ] Image.gz/dtb.img/dtbo.img produced fresh; zip contents and
      SHA-256 recorded; kernel string 4.14.357-Nethunter.
- [ ] Helper/inject symbols present in System.map.
- [ ] Only after a clean build: separate authorisation for flash,
      then device tests (FW completion emission, monitor RX
      non-interference, channel change, SSR). C2/H9/H13/M11
      dispositions re-read before any TX test.

## Fix round 5 (cycle-2 re-audit), 2027-01-02

Re-audit findings C1-C5, S1/S2/S4/S5/S6, F1-F6, SC-C/SC-D plus
build/CI/README items. No build/flash/install/device/TX; primary
branch untouched; quarantine preserved. Snapshot-pushed except
`.github/workflows/build.yml` (connector 403, local-only commit
`9a110d06b`; remote does not contain the CI changes until a manual
push). Current HEAD is NOT build-validated; injection NOT READY;
C2/H9/H13/M11 remain unresolved (see table).

- C1 duplicate member fixed-source (`85e37eb3d`->`4d4e7b6d`):
  `struct vdev_mlme_obj` had both `qdf_event_t
  mgmt_tx_helper_ready` and `bool mgmt_tx_helper_ready` (compile
  error). Bool renamed `mgmt_tx_helper_ready_flag` at all sites;
  event sites unchanged. Earlier round-3 wording "mgmt_tx_helper_
  ready bool" refers to this flag.
- C2/C3/C4 deferred reaper fixed-source (`3078c5124`->`a5f1f408`):
  supersedes the round-3 single-pointer description above. The
  delete callback now carries `csr_cleanup_owed` (true only for
  synthesized callbacks that bypassed `csr_process_vdev_del_rsp`,
  which cleans the session before invoking the callback; its
  lock-release-failure synthesis passes false). Waiter and reaper
  clean the CSR session only when owed, so a reused session slot
  is never cleaned by a stale owner. Deferred deletion is a
  bounded 4-slot table tagged by delete generation: the callback
  marks only its generation's slot reap-ready, the reaper claims
  only reap-ready slots (a stale schedule cannot claim a newer
  delete), and a second timeout queues instead of overwriting
  (leaking) the earlier object; table-full retains the object
  quarantined rather than overwriting.
- C5/S4/S5/S6 HDD fixed-source (`ed526dc1f`->`e43dba81`):
  admission_open no longer clears the monitor channel (round-3
  wording superseded: teardown clears the stale channel, and a
  channel preset while down -- set-then-up -- must survive open);
  it clears shutdown/SSR-closed state. MAC-change teardown is
  owner-only (`hdd_mon_mgmt_inject_mac_changed`): an unrelated
  monitor adapter's MAC change no longer destroys the global
  helper. Regulatory refusal in tx_work now schedules helper
  destroy via ensure work (previously frames dropped but a helper
  started on a now-passive/DFS frequency lingered).
  Quarantine clear (sleeping cancel_work_sync) no longer runs
  under the HDD lifecycle mutex: invalidate records a debt,
  callers settle it after unlocking (fail-closed meanwhile).
- S1/S2 HTC/WMI fixed-source (`337e1a836`->`091254e3`): malformed
  HTC packets (no netbuf / no fragment vaddr) are dropped with an
  error completion and exactly-once credit reclaim instead of
  head-requeue wedge + per-retry credit leak; map-failure requeue
  now reclaims the whole batch's credits like hif_send failure.
  WMI orphan TX completion no longer scans for a sole owner to
  decrement pending_cmds (unsynchronised against detach freeing
  the handles); counter drift until detach is accepted instead.
- F1/F2/F6/SC-C/SC-D scheduler fixed-source
  (`ef3f89b28`->`8b66a974`): per-slot flush owner/depth --
  deregistering the slot being flushed from its flush callback is
  rejected instead of self-deadlocking on slot_active. Per-slot
  generation (bumped on register/deregister, monotonic across
  init cycles): queues_flush snapshots generations and claims a
  slot only on match, so a stale flush cannot retire a
  re-registered module's messages. Four QDF_BUG(callback) sites
  before clean flush-retire removed (PANIC_ON_BUG builds panicked
  before retiring). SC-D reserve headroom: per-queue depth caps
  checked pre-dup and authoritatively at enqueue -- SYS uncapped
  (global 4000), PE 3500, TARGET_IF/SME 1000 each, OS_IF/SCAN 500
  each; non-critical sum 3000 leaves >=1000 pool slots for SYS
  timer/HB + PE under any non-critical flood. SC-C starvation:
  strict-priority restart retained deliberately; a per-pass
  quantum would change the timer/PE ordering contract and no
  depth/latency instrumentation exists to prove one safe --
  instrument first, documented at the worker loop, no drive-by.
- F3/F4/F5 HB/suspend fixed-source (`73a9c817b`->`19b5a5f6`):
  duplicate HB trigger re-triggers when the probe window is past
  deadline + one full timeout (shared timer lost); timer
  activation/rearm failure clears HB flags instead of wedging;
  per-session cleanup re-arms the shared probe timer for other
  sessions' open windows. Session generation is now a
  process-global monotonic atomic (per-slot counter reset on
  session-array realloc/MAC re-init). cfg80211 suspend is
  idempotent when already suspended (re-running it resumed the
  scheduler worker under a suspended wiphy).
- Build/README fixed-source (`ff49c425e`->`f10a912e`): mgmt_txrx
  sign-compare cast at the action-frame length check. build.sh:
  LLD version pinned like clang, no unversioned fallback, LLVM
  binutils pinned to clang's directory, cross-gcc/unzip checked
  up front, zip-exists check before the build, freshness by
  sha256 of outputs vs zip entries (not mtime), config invariants
  aligned with CI (LOCALVERSION_AUTO, 4.14.357). README: injection
  NOT READY status with C2/H9/H13/M11 named, manual build uses
  clang-23/ld.lld-23 + llvm-23 PATH, full host-tool list,
  toolchain point-release procedure.
- CI local-only (`9a110d06b`, not pushed, connector 403):
  persist-credentials false, unzip/python3 installed and asserted
  before the build, ccache key on defconfig+workflow hash (SHA
  key could never exact-hit), release job only on actual v* tag
  push (manual dispatch from a tag = artifact only), toolchain
  point-release procedure comment.
- Validation: `git diff --check` clean per commit; checkpatch
  0 errors/0 warnings per commit after fixes (CHECKs match file
  conventions); `bash -n build.sh`; workflow YAML parsed. No
  build/flash/install/device/TX run.

### Build-readiness checklist (expanded, next authorised build)

- [ ] Push `.github/workflows/build.yml` manually (connector 403,
      local commit `9a110d06b` plus round-4 CI), or build locally
      with `bash build.sh`.
- [ ] Confirm branch/HEAD and that primary
      `qcacld-hidden-sta-implementation` is untouched; confirm
      submodules at recorded SHAs (rtl8812au, rtl88x2bu, mt76);
      kali builder not required.
- [ ] clang/LLD exactly 23.1.8 (both asserted); LLVM binutils
      from the same llvm-23 directory; cross gcc present.
- [ ] `nethunter_surya_defconfig`; config invariants pass (CI
      Verify config list = build.sh list, incl. LOCALVERSION_AUTO
      unset, 4.14.357, zero =m, monitor-mode flag).
- [ ] First compile of round-3/5 source: watch specifically for
      the renamed ready flag, callback signature change
      (`csr_cleanup_owed`), scheduler slot fields, HB helpers --
      none of this has been compiled yet.
- [ ] Image.gz/dtb.img/dtbo.img sha256 recorded and matching zip
      entries; zip contents asserted; kernel string
      4.14.357-Nethunter; helper/inject symbols in System.map.
- [ ] Record build result in this ledger as build-validated for
      that exact HEAD only; do not carry the claim forward.
- [ ] Only after a clean build: separate authorisation for flash,
      then device tests (FW completion emission, monitor RX
      non-interference, channel change incl. set-then-up, SSR,
      helper delete timeout/reaper, scheduler flood behaviour).
      C2/H9/H13/M11 dispositions re-read before any TX test.
      Injection remains NOT READY until those pass.

## Fix round 6 (cycle-3 re-audit), 2027-01-02

Confirmed cycle-3 findings H-A/H-B, M-A..M-F, HDD debt, HIF
zero-len, build/CI items, plus a TL-WN722N v2/v3 (RTL8188EUS,
2357:010c) audit. No build/flash/install/device/TX; primary
branch untouched; quarantine preserved. Snapshot-pushed except
`.github/workflows/build.yml` (connector 403, local-only).
Current HEAD is NOT build-validated; injection NOT READY;
C2/H9/H13/M11 remain unresolved (see table).

- H-A scheduler flush owner fixed-source: per-slot flush-owner
  SET (8 claimants, per-task depth) replaces the single
  first-flusher owner; every concurrent claimant is recorded
  and deregistration by any of them is rejected. A ninth
  distinct flusher waits for an owner slot (generation
  re-checked after the wait) instead of flushing unrecorded.
- M-A SC-D SYS reserve fixed-source: per-queue caps alone let
  PE+others fill the 4000 pool. Non-SYS posts are now rejected
  once total dup-pool occupancy (queued + in-flight dups, the
  exact counter the 4000 cap binds) reaches 4000-256; the last
  256 slots (6.4%, far beyond concurrent SYS timer expiries)
  are SYS-only. Checked pre-dup and authoritatively at enqueue.
- H-B mac_changed wrong site fixed-source: `__hdd_stop` again
  calls teardown, now owner-aware (stopping adapter's channel
  always cleared, only its frames purged and a stranded retry
  rescheduled when another adapter owns the helper; the other
  owner's helper/admission/works untouched), and
  `__hdd_set_mac_address` calls the owner-only mac_changed
  instead of unconditional teardown.
- M-E tx_work regulatory destroy now requires helper owner ==
  frame adapter (same-frequency frame from another adapter no
  longer destroys the owner's helper). HDD quarantine debt:
  ensure work settles the debt before locking and on every
  exit; ensure-helper returns E_BUSY while a debt is unsettled
  instead of racing the sleeping clear; teardown settles too.
- M-B cfg80211 suspend/resume PM symmetry fixed-source:
  duplicate suspend returns before the runtime-PM get (the
  idempotent inner success previously leaked a second get);
  a held-reference flag pairs exactly one put in resume,
  driver-disabled resume, and shutdown; duplicate/unsolicited
  resume neither re-runs nor puts; suspend success without
  suspending (driver not enabled) puts immediately.
- M-C SME deferred table full fixed-source: overflow list with
  a node preallocated before the delete wait, settleable by
  the late callback (generation-marked reap) or quarantine
  clear (claimed + reference released), instead of an unowned
  retained object. Create-quarantine is set under
  sme_helper_del_lock atomically with pending clear on the
  delete-post-failure and overflow-alloc-failure paths.
- M-D HTC malformed drop fixed-source: runtime-PM put for
  every non-AUTO_PM packet (AUTO_PM never took a get), and
  put+completion run without LOCK_HTC_TX in the async_update
  case (lock dropped and retaken; packet detached, credits
  reclaimed, TxProcessCount still excludes a second drainer).
  hif_send_head (CE) skips zero-length fragments without a
  sendlist slot/sends debit and bounds the fragment walk.
- M-F HB activation failure fixed-source: the per-session
  activation-failure path now rearms the shared probe timer
  for other sessions (clearing their flags if that activation
  also fails) instead of stranding them.
- Build fixed-source: build.sh refuses a dirty tree
  (ALLOW_DIRTY=1 override), verifies the three submodules at
  recorded gitlink SHAs and clean, packages an exact zip
  allowlist (entries asserted equal), and pins every LLVM
  binutil to 23.1.8. CI local-only: build uses resolved
  clang-23/ld.lld-23/llvm-*-23 (asserted under
  /usr/lib/llvm-23/bin, binutils 23.1.8), submodule SHA/clean
  checks, exact zip allowlist, build log tee'd and uploaded
  as an artifact even on failure.
- RTL8188EUS / TL-WN722N v2/v3 audit (no defect found, no
  source change): CONFIG_RTL8188EU=y in defconfig and in the
  stale generated out/.config (2027-01-01, zero =m); ID
  2357:010c in rtw_usb_id_tbl under CONFIG_RTL8188E (Makefile
  -D, USB HCI); module_init -> usb_register built-in, driver
  name 8188eu, probe rtw_drv_init; renamed rtw8188eu_*
  symbols present in stale System.map with rtw_usb_probe /
  rtl8188eu_hal_init / rtw_drv_entry; firmware embedded
  (array_mp_8188e_*_nic), PHY-para files under /lib/firmware/
  optional with HWImg fallback; USB/OTG/DWC3 dual-role/
  CFG80211 all =y, staging R8188EU off, rtl8xxxu does not
  claim 010c; 2357:010c is the WLAN personality (no CD-ROM
  switch; BLK_DEV_SR off is irrelevant to it). "No driver in
  Android" is consistent with an app detecting modules
  (lsmod/.ko) on a zero-module built-in kernel. Exact device
  checks are documented in NETHUNTER_README.md (config.gz,
  /sys/bus/usb/drivers/8188eu, enumeration, dmesg, iw dev);
  distinguishing app false-negative vs probe failure vs OTG
  non-enumeration needs those outputs from the device.
- Validation: git diff --check clean per commit; checkpatch
  0 errors/0 warnings per commit (CHECKs match file
  conventions: uint32_t in qcacld/qca files); bash -n
  build.sh; workflow YAML parsed; submodule SHAs and LLVM
  binutil versions verified read-only on this host. No
  build/flash/install/device/TX run.

### Build-readiness checklist (cycle-4/round-7, next authorised build)

- [ ] Manual git step first (snapshot cannot delete):
      `git rm --cached AnyKernel3/dtb.img AnyKernel3/dtbo.img
      build.log` and commit, so packaged images and the build
      log stop dirtying the tree (all are gitignored); until
      then build.sh's dirty-tree check will refuse a rebuild
      after packaging unless they are restored or ALLOW_DIRTY=1,
      and the build log must be tee'd outside the tree.
- [ ] Push `.github/workflows/build.yml` manually (connector
      403; round-4/5/6 CI commits are local-only), or build
      locally with `bash build.sh` on a clean tree.
- [ ] Clean `out/` before configuring (`rm -rf out` or fresh
      O= dir): the current out/ is stale from 2027-01-01 and
      must not be mistaken for this HEAD's config/System.map.
- [ ] Confirm branch/HEAD, primary
      `qcacld-hidden-sta-implementation` untouched, submodules
      at recorded SHAs and clean (build.sh/CI now assert).
- [ ] Toolchain/dirty checks pass: clean tree, clang/LLD and
      all LLVM binutils exactly 23.1.8, resolved clang-23 /
      ld.lld-23 (no unversioned fallback).
- [ ] `nethunter_surya_defconfig`; config invariants pass
      (CI Verify config = build.sh list, zero =m).
- [ ] First compile of round-3/5/6 source: watch the renamed
      ready flag, `csr_cleanup_owed`, scheduler owner set,
      SME overflow list, HB helpers, suspend PM flag.
- [ ] Build log captured outside the tree (tee'ing into the
      tracked in-tree build.log dirties it and build.sh then
      refuses the next build): local
      `bash build.sh 2>&1 | tee ../build.log` (or CI build-log
      artifact, also tee'd outside the tree); keep with zip.
- [ ] Image.gz/dtb.img/dtbo.img sha256 recorded and matching
      zip entries; zip entries exactly the allowlist; kernel
      string 4.14.357-Nethunter.
- [ ] Named System.map symbols present: hdd_mon_mgmt_inject_xmit,
      hdd_mon_mgmt_inject_teardown,
      sme_vdev_create_mgmt_tx_helper,
      sme_vdev_delete_mgmt_tx_helper,
      wlan_mgmt_txrx_helper_mgmt_frame_tx, rtw_usb_probe,
      rtl8188eu_hal_init, rtw8188eu_sec_write_cam,
      rtw8188eu_regd_init.
- [ ] Record build result in this ledger as build-validated
      for that exact HEAD only; do not carry the claim forward.
- [ ] Only after a clean build: separate authorisation for
      flash, then device tests (FW completion, monitor RX,
      channel change incl. set-then-up, SSR, helper delete
      timeout/reaper/overflow, scheduler flood, TL-WN722N
      enumeration/probe per README checks). C2/H9/H13/M11
      dispositions re-read before any TX test. Injection
      remains NOT READY until those pass.

## Fix round 7 (cycle-4 re-audit), 2027-01-02

User confirmed proceeding in this worktree after the
execution-risk notice. Source-reviewed/fixed-source only; no
build/flash/install/device/TX. C2/H9/H13/M11 unchanged,
injection NOT READY, quarantine preserved.

- M1 (Medium, confirmed): `hdd_mon_mgmt_inject_teardown()`
  checked other-adapter ownership under the lifecycle mutex,
  dropped it, then closed admission/purged/cancelled works.
  A racing adapter could become owner (helper publication and
  pending recording both happen under that mutex in ensure/TX
  work) in the window, after which the stopping adapter killed
  its injection. Fix: hold the mutex across owner check and
  admission close (close never sleeps; already called under
  the mutex by the TX worker target-down path; work
  cancellation stays outside it). Re-audit found the symmetric
  reopen window: a different adapter reopening admission
  during work cancellation could lose its pending ensure/TX
  schedule or be invalidated on target-not-ready. Fix: after
  cancellation, keep and reschedule a reopened other owner's
  pending ensure, reschedule TX work when admission reopened,
  and skip invalidate when another adapter owns the helper
  (SSR/shutdown global paths remain the invalidate owners).
  Residual: mac_changed check-then-teardown can now only reach
  the non-owner teardown path (own frames/channel), not a
  cross-adapter close.
- M2 (Medium, confirmed): checklist/CI tee'd the build log
  into tracked in-tree `build.log`, dirtying the tree so
  build.sh's dirty-tree check refuses the next build. Fix:
  tee to `../build.log` in checklist and CI (CI change
  local-only, connector 403 on workflow files), gitignore
  `/build.log`, and add `build.log` to the manual
  `git rm --cached` checklist step (snapshot cannot delete).
- Validation: git diff --check clean; checkpatch on the C
  change; lock-order trace (mutex -> queue_lock only, no
  cancel under mutex, no new sleep under mutex). Nothing
  build- or runtime-validated.

## Build record (2027-01-02, hardening-2, authorised build)

Build-validated for this exact HEAD only; not runtime-validated.
No flash/install/device/TX/injection testing was done. Injection
remains NOT READY; C2/H9/H13/M11 remain unresolved; quarantine
preserved; primary `qcacld-hidden-sta-implementation` untouched
(remote `2258af07183209859eba43d7a43fb33e06bfab0f`).

- Starting point: local `f86d7052099c44472ad8e264f49278a2ae208264`
  (includes local-only `.github/workflows/build.yml` commits,
  connector 403), remote
  `5d8b0f6b57252ee7a46e8d9fe423ec04a886727b`. Clean tree, stale
  `out/` removed, submodules at recorded SHAs (rtl8812au
  `d78269e503192288c3e9d00a943d0c4c30fb24e5`, rtl88x2bu
  `4c76b835c2317e01a693516e58b334f312b234ae`, mt76
  `6d4d562a411b59c625874e23edcff8c598b4ce2f`).
- Method: `bash build.sh 2>&1 | tee ../build.log` per the
  cycle-4/round-7 checklist (resolved clang-23/ld.lld-23 and LLVM
  binutils, all exactly 23.1.8; `nethunter_surya_defconfig`;
  LLVM=1 LLVM_IAS=1; CROSS_COMPILE=aarch64-linux-gnu-,
  CROSS_COMPILE_COMPAT=arm-linux-gnueabi-; Image.gz dtb.img
  dtbo.img). A first attempt was interrupted by a VM restart
  mid-compile and discarded; cross tools that vanished in the
  restart were restored before rebuilding from a clean `out/`.
- Compile errors found and fixed in focused commits (snapshot-
  pushed; remote SHAs in parentheses):
  1. `953e1beead2410492749c72152e2f807d61f6784`
     (`96614314b4f146d12874327019c81809229ff06a`): scheduler_core.c
     included `<linux/barrier.h>`, which does not exist on 4.14;
     `smp_store_release`/`smp_load_acquire` come from
     `<asm/barrier.h>`.
  2. `c1e39caa4920c6352092be27dd91c83dd60def63`
     (`5783374bd36c849f28938d58998ee32872a4c344`): declaration-
     after-statement errors in ce_batch_send()/ce_send_single()
     after the SRNG/NULL guard; declarations hoisted, assignments
     unchanged.
- Final clean build of local HEAD
  `c1e39caa4920c6352092be27dd91c83dd60def63` (remote content
  equivalent at `5783374bd36c849f28938d58998ee32872a4c344` except
  the local-only workflow file): exit 0, 0 errors, 9 warnings, all
  pre-existing and outside the hardening changes (sortextable
  w8/w2, dtc-lexer dts_version, smack unused function, hid-qvr
  snprintf sizeof, pcan_usb va_start, ath6kl parentheses, 2x
  rtl8188eus rtw_cfgvendor gfp_t->u16 conversion). No new warnings
  from qcacld/qca-wifi-host-cmn hardening code.
- Config invariants verified: zero `=m`; CONFIG_KSU=y,
  CONFIG_KSU_SUSFS=y, CONFIG_KSU_MANUAL_HOOK=y,
  CONFIG_THREAD_INFO_IN_TASK=y, CONFIG_RTL8188EU=y,
  CONFIG_CAN_SLCAN=y, CONFIG_CAN_EMS_USB=y,
  CONFIG_CAN_KVASER_USB=y, CONFIG_ANDROID_SIMPLE_LMK=y,
  CONFIG_QCA_CLD_WLAN=y, CONFIG_LTO_NONE=y; MEMCG/DEBUG_FS/
  LOCALVERSION_AUTO unset; LOCALVERSION="-Nethunter";
  QCA_CLD_WLAN_PROFILE="default";
  CONFIG_FEATURE_MONITOR_MODE_SUPPORT := y. Kernel string:
  `Linux version 4.14.357-Nethunter ... clang 23.1.8, LLD 23.1.8`.
- System.map symbols present: hdd_mon_mgmt_inject_xmit,
  hdd_mon_mgmt_inject_teardown, sme_vdev_create_mgmt_tx_helper,
  sme_vdev_delete_mgmt_tx_helper,
  wlan_mgmt_txrx_helper_mgmt_frame_tx, wlan_vdev_mgmt_tx_helper_*
  (tx_begin/is_ready/tx_complete/mark_ready/mark_stopped/
  start_and_wait/stop_and_wait/close_and_wait/close_admission),
  scheduler_slot_active_dec, rtw_usb_probe, rtl8188eu_hal_init,
  rtw8188eu_sec_write_cam, rtw8188eu_regd_init.
- Images: Image.gz sha256
  eff2097364b2aea6c9b5390b01880fe121f70c080d1fa00a3cbfb6cff22d67f1,
  dtb.img f08547a06eb76a930c1d2bd4453e738329ebfd5418cd74c673a6a2a5139fcb31,
  dtbo.img 4e744bef277cfe34b4633e2987885a1386084071ce240aee4ce070065bee124a
  (zip entries hash-identical, verified by build.sh).
- Zip: `surya_nethunter_20270102-c1e39caa-ksunext-builtin.zip`,
  24675753 bytes, sha256
  eb5989bdf227431e812885c5257f31666a5323c9a96ad5c2d8355ca9951147b4,
  `unzip -t` clean, entries exactly the 15-file AnyKernel3
  allowlist (no build.log/out). Build log kept outside the tree
  (`../build.log`).
- This record validates compilation/packaging of the HEAD above
  only. It does not carry forward to later commits, and it is not
  evidence of runtime, injection, heartbeat, or device behaviour.
  Flash and device/TX tests still need separate authorisation;
  C2/H9/H13/M11 dispositions must be re-read before any TX test.

## Build-warning fixes 2027-01-02 (34383ddb2)

The 9 warnings from the c1e39caa build were audited individually;
all were fixed, none left:

- rtl8188eus rtw_cfgvendor.c: `u16 kflags` truncated GFP_KERNEL/
  GFP_ATOMIC in both async-event and hotlist-event paths (real
  defect: wrong allocation flags); now `gfp_t`.
- hid-qvr.c fd_show: snprintf size was sizeof(char*) (8),
  truncating large fd values in the PAGE_SIZE sysfs buffer;
  now PAGE_SIZE.
- peak_usb pcan_usb_pro.c: va_start on u8 id (default-promoted,
  UB); parameter is now int, callers pass constants/u8 data_type.
- smack_lsm.c: smack_sem_free_security existed but was never
  registered; sem_free_security hook now registered.
- ath6kl main.c: extraneous parentheses removed.
- sortextable.c: dead w8/w2 writer accessors and helpers removed
  (assigned, never read).
- dtc-lexer.l: dead dts_version removed (assigned, never read).

Full `bash build.sh` at 34383ddb2: exit 0, 0 warnings (all
changed objects recompiled; dtc lexer additionally verified
standalone with clang -Wall -Wextra). Zip
surya_nethunter_20270102-34383ddb-ksunext-builtin.zip,
24,675,618 bytes, SHA-256
9118f9bbfafbdd5a37f9e272410e72f7616ba1c5ea7be4ea750c2fca693a7351.
Compilation/packaging only; injection NOT READY,
C2/H9/H13/M11 unchanged, no flash/device/TX.
