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

## DMA quiescence verdict: no reset fence on surya at all

Correction of an earlier draft claim: surya selects SNOC, not
AHB. `CONFIG_HIF_SNOC=y` in `configs/default_defconfig` compiles
`multibus_snoc.o` (qcacld Kbuild), and
`hif_initialize_snoc_ops()` (`hif/src/dispatcher/multibus_snoc.c:38`)
registers `hif_reset_soc = hif_dummy_reset_soc`, an empty function
(`hif/src/dispatcher/dummy.c:47`). The AHB reset implementation
(`hif_ahb_device_reset()`) is registered only for
`QDF_BUS_TYPE_AHB` and is not the surya path. Therefore
`cds_post_disable()` on surya suspends the target (unless
recovering), disables interrupts, and stops WMI/HTC, but asserts
no radio reset. There is no source-proven DMA fence before
pdev-close synthetic retirement. ICNSS power-off
(`pld_power_off`) happens after `dispatcher_pdev_close()` in
`wlan_hdd_close()` and only on idle stop, so it cannot fence
this retirement either.

## Completion arbitration (single winner)

Descriptor claim (`wlan_mgmt_txrx_desc_claim()`) runs under
`desc_pool_lock`: only an in-use, unclaimed descriptor can be
claimed; the winner snapshots callbacks/context/peer/nbuf and
executes callbacks outside the lock. WMA claims before unmapping.

- Firmware-first: WMA claim succeeds, unmaps, retires; pdev-close
  claim then fails and touches nothing.
- Pdev-close-first: synthetic claim succeeds, ID quarantined,
  buffer orphan-retained; late firmware completion claim fails
  in WMA before any unmap or context access.
- Descriptor IDs retired synthetically are quarantined in a
  persistent bitmap and excluded from every later pool
  initialisation, because a stale completion carries only the
  numeric ID. Wedged cycles consume IDs permanently (pool 64);
  this is deliberate, logged, and preferable to misattributed
  completion. No generation value exists in the firmware event
  to check instead.

Helper completion context fields are all explicitly initialised
including `orphan_buf=false`; the flag is set only by the claim
winner, so no unsynchronised access remains. Synthetic caller
notification is `(NULL, true)`: the sole caller callback
(`hdd_mgmt_inject_download_cb`) frees NULL safely, decrements
in-flight accounting, and counts it as non-OK. Verified.

## Correction implemented

Outstanding nbufs at pdev close are orphan-retained: buffer and
DMA mapping kept, never unmapped, freed, or reused
(`mgmt_txrx_orphan_nbuf()`). Descriptor, peer reference, helper
vdev reference, in-flight reservation and caller accounting
retire exactly once through the canonical callback. No timeout,
sleep, or unmap is used as a DMA fence.

Orphan policy: permanent retention. Orphans are never freed or
unmapped until a real DMA-quiescence guarantee exists; none is
currently proven, so in practice they accumulate for the life of
the boot, bounded by pool size per wedged close cycle and logged
at error level with a running count. Normal teardown waits for
real completions and defers helper deletion, so orphans should
only occur when firmware is wedged or reset.

## Remaining risks

- Quarantine/orphan accumulation across repeated wedged cycles;
  eventually descriptor pool exhaustion is possible. Accepted
  over use-after-free; visible in logs.
- Firmware completion emission for helper submissions, monitor
  RX non-interference, channel-change and SSR behaviour remain
  runtime gates requiring device authorisation.
