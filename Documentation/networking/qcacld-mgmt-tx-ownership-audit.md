# QCACLD management-TX buffer ownership and teardown audit

Branch `qcacld-hidden-sta-implementation`. Source evidence only;
no runtime safety claim. Proven vs assumed is marked per claim.

## Submission paths

Both paths start at `wlan_mgmt_txrx_mgmt_frame_tx()`
(`umac/cmn_services/mgmt_txrx/dispatcher/src/wlan_mgmt_txrx_utils_api.c`):
peer reference taken, descriptor allocated from the 64-entry pool,
nbuf/callbacks/peer/context stored, registered `mgmt_tx_send`
(`wma_mgmt_unified_cmd_send`, `core/wma/src/wma_mgmt.c:3848`)
invoked. Submission failure returns the descriptor and leaves the
nbuf with the caller; success transfers ownership to the
descriptor/completion lifecycle. Proven.

### WMI path (active on surya, `mgmt_tx_wmi=1` device-proven)

`wma_mgmt_unified_cmd_send()` stamps `desc_id`, passes
`mgmt_params` (including helper `vdev_id`) unchanged to
`wmi_mgmt_unified_cmd_send()` → `send_mgmt_cmd_tlv()`
(`wmi/src/wmi_unified_tlv.c`, non-HL branch): DMA-maps the nbuf
`QDF_DMA_TO_DEVICE`, serializes physical address plus an inline
copy of the first bytes, retains the mapping on success, unmaps
only on synchronous send failure. Command-send success means HTC
accepted the packet, not firmware TX completion. Completion:
`WMI_MGMT_TX_COMPLETION_EVENTID` → `wma_mgmt_tx_completion_handler()`
→ `wma_process_mgmt_tx_completion()` unmaps, then
`tgt_mgmt_txrx_tx_completion_handler()` runs callbacks (download
callback frees the nbuf), releases the peer reference, returns
the descriptor. Dispatch is by descriptor ID alone. Proven.

### HTT path (inactive when `mgmt_tx_wmi=1`)

`cdp_mgmt_send_ext()` → `ol_txrx_mgmt_send_ext()`
(`core/dp/txrx/ol_tx.c:173`): allocates an OL TX descriptor,
submits via HTT, returns 0 after allocation regardless of the
lower-layer result. Completion `HTT_T2H_MSG_TYPE_MGMT_TX_COMPL_IND`
(`core/dp/htt/htt_t2h.c:455`) is dispatched to
`ol_tx_single_completion_handler()` only when management-over-WMI
is disabled; otherwise it is ignored. The global management
descriptor pool is likewise registered only in that mode
(`ol_txrx_flow_control.c`). On surya this path must never be used
for MGMT_TXRX submissions: completions would be ignored and
descriptors would leak. Proven.

## `wlan_mgmt_txrx_pdev_close()` synthetic retirement

Call sites of `dispatcher_pdev_close()` (the only caller chain):
`dispatcher_pdev_open()` error rollback (no TX possible yet),
HDD open-abort labels (before adapters/TX, or after
`cds_post_disable()`), and `wlan_hdd_close()`. In
`wlan_hdd_close()` the order is `cds_post_disable()` →
`cds_dp_close()` → `cds_close()` → `dispatcher_pdev_close()`.
`cds_post_disable()` (`core/cds/src/cds_api.c:1246`) suspends the
target (unless recovering/bad state), disables HIF interrupts,
calls `hif_reset_soc()`, `wma_wmi_stop()`, `htc_stop()`.
`cds_close()` destroys HTC, detaches DP, closes WMA. Only then
does pdev close synthetically retire outstanding descriptors.
Proven ordering.

## DMA quiescence verdict: intended, not proven

`hif_reset_soc()` on SNOC is `hif_ahb_device_reset()`
(`hif/src/snoc/if_ahb_reset.c:292`): requests WCSS halt, waits
for halt-ack, asserts wifi-core/radio/CPU resets. That is the
intended fence. It is not a proven guarantee:

- Halt-ack wait can time out silently; reset proceeds anyway.
- Ioremap or reset-control failures return early with no reset
  asserted; the function returns void, so callers cannot tell.
- Wifi-core cold reset is de-asserted before return; radio/CPU
  resets remain asserted. Whether copy-engine DMA is fully
  fenced in that state is not documented in source.
- In SSR, suspend is skipped and firmware state is by definition
  abnormal; reset is still attempted.

Assumed, not proven: target cannot DMA after this sequence.

## Correction implemented

Outstanding nbufs at pdev close are now orphan-retained: buffer
and DMA mapping are kept, never unmapped, freed, or reused
(`mgmt_txrx_orphan_nbuf()` in `wlan_mgmt_txrx_utils_api.c`).
Descriptor, peer reference, helper vdev reference, in-flight
reservation and caller accounting still retire exactly once via
the canonical completion callback, which receives an orphan flag
and notifies the caller with a NULL buffer for accounting only.
No timeout, sleep, or unmap is used as a DMA fence. Cost: a
bounded leak (pool size per close cycle) only when descriptors
are still outstanding at pdev close, which is already abnormal
because helper teardown waits for real completions first and
defers deletion otherwise.

## Remaining risks

- Orphan count grows across repeated wedged close cycles; logged
  at error level per buffer.
- Late real completion after synthetic retirement is rejected by
  the descriptor `in_use` guard, but descriptor IDs are reused
  after reinit; a pre-reset completion delivered post-reinit
  could retire an unrelated descriptor. No source evidence this
  can happen (ISR off, HTC stopped/destroyed, target reset);
  firmware behaviour unverified.
- Firmware completion emission for helper submissions, monitor
  RX non-interference, channel-change and SSR behaviour remain
  runtime gates requiring device authorisation.
