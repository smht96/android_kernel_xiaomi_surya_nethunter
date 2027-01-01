# QCACLD management-TX issue ledger

Branch `qcacld-hidden-sta-implementation`. Status meanings: **fixed-source** =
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
| M12 | Medium | xmit holds mutex across submit; softirq context unproven | Sleep-in-atomic risk | suspected | — (needs context proof or spinlock snapshot refactor) |
| M13 | Medium | SSR invalidate clears pointers, admission not closed on helper | TX/work races generic shutdown | suspected, partially mitigated (target-ready gate, cleanup teardown) | 44fba780b→6f0aa28f9 partial |
| L1 | Low | lmac get_peer doc omits ref ownership; rx handler null checks; register_rx_cb frm_type OOB | Future-caller leak/crash | fixed-source | 7cbe50b8e→6062fa30f |
| L2 | Low | Ack handler null deref; mgmt_params.vdev_id pktlog-gated | Crash / vdev_id=0 retire | fixed-source | 626cc378a→32ed504aa |
| L3 | Low | Counters incomplete, per-frame error log | Log spam under flood | fixed-source | 44fba780b→6f0aa28f9 |
| L4 | Low | Channel-change freq unconfirmed, fixed 20MHz helper | Helper on wrong channel/width | suspected/open | — |
| L5 | Low | Helper tx_complete no underflow guard | Double-complete drives inflight negative | suspected (no double-complete path found post-fixes) | — |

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
