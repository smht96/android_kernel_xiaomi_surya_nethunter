# qcacld Frame Injection Rework Plan

## Status

The candidate patch is **not approved for integration**. It applies to the source tree, but source review found correctness and lifecycle defects that make it unsafe to build on or merge as a unit.

This branch is intentionally based on the unmodified kernel baseline:

- Base commit: `0332e6ec716c942665567c2caab4aab9642a3e98`
- Branch: `qcacld-injection-rework`

The candidate patch is reference material only. None of its 43 files are imported here.

## Rework rules

1. Keep the existing monitor-mode implementation working independently of injection.
2. Keep the first implementation narrowly scoped to management-frame injection. Do not bundle antenna, FILS, IBSS, firmware-version, or unrelated monitor/channel changes.
3. Preserve normal management TX descriptor handling. Descriptor ID zero is valid in the existing allocator; injection must use an unambiguous reserved descriptor range or a separate completion mechanism.
4. Define one explicit owner for every submitted nbuf and its DMA mapping. A timeout is not proof that firmware has stopped accessing a buffer. Never free or reuse a buffer until completion or a documented firmware-quiescence/cancellation guarantee.
5. Stop producers before disabling work, drain workers and queues, quiesce firmware, then destroy helper resources and free buffers. Every initialization step must have a reverse-order failure path.
6. Do not report a frame as transmitted merely because it was accepted into a host queue. Keep submitted, queued, firmware-accepted, completed, failed, and timed-out counters distinct.
7. Reject unsupported rate, retry, and TX-flag requests instead of silently interpreting or ignoring them.
8. Use consistent microsecond units for timing and convert millisecond configuration values explicitly.
9. Validate frame version, length, radiotap layout, skb linearity, adapter/session ownership, and monitor-mode policy before enqueueing.
10. Keep all runtime policy changes coherent across already-initialized adapters.

## Ordered work

### Stage 0 — Establish a clean baseline

- Confirm this branch contains no candidate-patch files.
- Identify the exact baseline definitions and call paths for management TX descriptors, WMA event completion, QDF work items, nbuf DMA mapping, and monitor teardown.
- Record the relevant kernel/QDF API contracts before writing code.

### Stage 1 — Design the completion and buffer-ownership model

- Resolve the descriptor-ID collision without changing normal management TX behavior.
- Trace the complete nbuf/DMA ownership contract from allocation through WMI submission, firmware completion, timeout, cancellation, and teardown.
- Determine whether the firmware/helper-vdev path can provide a reliable completion or cancellation guarantee.
- If reliable completion/quiescence cannot be established, stop here and redesign the transport rather than adding a timer-based free.

### Stage 2 — Implement the smallest safe injection path

- Add only the required data structures and injection submission/completion path.
- Use explicit synchronization and state transitions for each in-flight buffer.
- Add bounded queue backpressure and safe work scheduling.
- Keep monitor-mode and security policy enforcement at the actual entry points.

### Stage 3 — Integrate lifecycle and error handling

- Make setup transactional with reverse-order rollback.
- Disable producers and work before draining queues or destroying helper vdevs.
- Propagate actual firmware command status and handle failed cleanup without forgetting live firmware state.
- Make runtime enable/disable semantics effective for every injection entry point.

### Stage 4 — Validation

- Add tests for descriptor ID zero, invalid frame versions, truncated and non-linear skbs, stale/duplicate completions, timeout races, queue saturation, adapter teardown, monitor stop/reopen, and concurrent enable/disable.
- Build the affected configuration and inspect compiler warnings.
- Only after build success, test on hardware with normal management TX regression checks and controlled injection tests.

## Known blockers from the candidate audit

- Descriptor ID zero is valid but is treated as an injection completion.
- In-flight DMA buffers can be freed by completion, reaper, and cache-slot reuse without a single synchronized ownership protocol.
- Helper-vdev completion is not reliable in the candidate's described firmware path; timeout-based freeing is not a safe substitute for firmware quiescence.
- Queue work and adapter/WMA teardown are not ordered safely; work is cancelled without being disabled against future scheduling.
- Monitor-only policy defaults inconsistently and disable does not close every injection path.
- Frame-version validation compares against a zero-valued mask and therefore cannot reject invalid versions.
- Timing code mixes raw QDF log ticks with milliseconds and microseconds.
- Several advertised TX controls are not implemented correctly in the active path.

## Acceptance criteria

No stage is considered complete based on patch application alone. Each stage must have source-level review, focused tests, and a recorded result. The branch must remain buildable at each committed milestone. No change is to be merged into the default branch until the complete validation sequence passes.


## Stage 0 findings — baseline completion architecture

The baseline uses a shared management descriptor pool owned by the pdev's MGMT_TXRX component:

- `wlan_mgmt_txrx_desc_pool_init()` initializes each descriptor with `desc_id = i`, beginning at zero.
- `wlan_mgmt_txrx_mgmt_frame_tx()` obtains a descriptor from that pool, stores the nbuf, callbacks, peer reference, vdev ID and caller context, then passes the descriptor ID to the registered `mgmt_tx_send` operation.
- `wma_mgmt_unified_cmd_send()` writes that descriptor ID into the WMI management TX parameters and submits the command.
- The WMI completion handler calls `mgmt_txrx_get_nbuf()` and then `mgmt_txrx_tx_completion_handler()`.
- The target completion handler validates the ID against `MGMT_DESC_POOL_MAX`, retrieves the descriptor, invokes the registered completion callbacks (or frees the nbuf if none are registered), releases the peer reference, and returns the descriptor to the pool.

This establishes two important constraints:

1. Descriptor ID zero is a normal, valid MGMT_TXRX descriptor. A special-case test for zero diverts a legitimate completion and is unequivocally incorrect.
2. A descriptor ID outside the MGMT_TXRX pool cannot be passed through the ordinary completion handler. A custom injection completion path must be isolated before the ordinary handler, with a strictly disjoint identifier space and independent ownership bookkeeping.

## Stage 1 findings — completion is the blocking design issue

The candidate's own WMA comments state that the hidden STA helper-vdev path does not receive firmware TX-completion events because its per-vdev completion callback is null in firmware context. The candidate therefore introduces a periodic cache reaper that frees buffers based on age.

That is not a safe completion model. The baseline WMI completion path demonstrates how the driver normally couples a firmware descriptor ID to a live host descriptor, nbuf, callback, and peer reference. The hidden helper-vdev path bypasses that host-managed descriptor lifecycle, and the candidate does not establish a firmware guarantee that a timed-out buffer is no longer being accessed.

**Decision:** do not implement a timer-based cleanup workaround and do not simply reserve a different descriptor range. The descriptor collision can be fixed mechanically, but doing so does not solve the absence of a reliable completion/quiescence signal.

Before any injection code is written, the transport must be redesigned around one of these demonstrable options:

- Use a host-managed vdev/peer and the existing MGMT_TXRX descriptor and completion lifecycle, if the target's monitor-mode architecture can safely provide the required object-manager peer and firmware TX behavior.
- Identify and verify a firmware-supported completion/cancellation mechanism for the chosen injection transport, including the exact event registration and firmware behavior on the target device.
- If neither is available, do not enable this injection path on this target.

No source change to the existing management TX completion path is justified at this stage. It is working baseline infrastructure and should remain untouched until the transport design is proven.


## Stage 1 findings — monitor-mode peer prerequisite

The baseline monitor-open path was traced in `core/hdd/src/wlan_hdd_main.c` and `core/hdd/src/wlan_hdd_tx_rx.c`:

- `__hdd_mon_open()` starts the monitor adapter, calls `hdd_set_mon_rx_cb()`, then enables monitor mode.
- `hdd_set_mon_rx_cb()` registers the monitor vdev with the CDP datapath using `cdp_vdev_register()`.
- It constructs an `ol_txrx_desc_type` using the monitor adapter MAC and calls `cdp_peer_register()`. The source comment says the datapath peer is created in `wma_vdev_attach -> wma_create_peer`.
- It then calls `sme_create_mon_session()`.

This proves that monitor mode has a CDP datapath peer registration. It does **not**, by itself, prove that a corresponding host object-manager `struct wlan_objmgr_peer` exists and is suitable for MGMT_TXRX. These are separate interfaces and must not be treated as interchangeable.

The existing `wlan_mgmt_txrx_mgmt_frame_tx()` API explicitly requires a non-NULL `struct wlan_objmgr_peer *`, obtains its vdev via `wlan_peer_get_vdev()`, takes a peer reference, and stores that peer in the management descriptor. Therefore the next required check is to trace whether monitor-session setup creates or exposes an object-manager peer, and whether that peer is valid for arbitrary raw management frames. Until that is demonstrated, the host-managed MGMT_TXRX route remains **unproven**, not available.

No kernel source files have been changed. This remains an architecture investigation only.


### Follow-up — SME monitor session is a separate PE session request

The implementation of `sme_create_mon_session()` in `core/sme/src/common/sme_api.c` allocates a `sir_create_session`, sets its message type to `eWNI_SME_MON_INIT_SESSION`, copies the BSSID and vdev ID, and posts it to the MAC message queue. This is a PE/SME session request; it is not itself an object-manager peer creation call.

The monitor setup chain is therefore now clear through these layers:

1. HDD registers a CDP datapath vdev and CDP peer.
2. HDD posts a separate PE monitor-session initialization message.
3. The MGMT_TXRX send API still requires an object-manager peer.

The PE message handler and any object-manager peer lifecycle coupled to it still need to be traced. No conclusion is made yet that a monitor object-manager peer does or does not exist. The important result is that the CDP peer registration and SME session request cannot be used as proof of that requirement.

**Next investigation:** trace `eWNI_SME_MON_INIT_SESSION` from MAC message dispatch through session initialization, and independently trace object-manager peer create notifications for the monitor vdev. Only if those paths establish a valid `wlan_objmgr_peer` should we prototype MGMT_TXRX submission.


### Follow-up — PE monitor session handler traced

The message dispatcher in `core/mac/src/pe/lim/lim_process_message_queue.c` routes `eWNI_SME_MON_INIT_SESSION` to `lim_mon_init_session()`. That function in `core/mac/src/pe/lim/lim_api.c` calls `pe_create_session()` with `eSIR_MONITOR_MODE` and `QDF_MONITOR_MODE`, then sets the PE session's VHT capability. It creates a PE session record; this handler contains no object-manager peer creation or MGMT_TXRX registration.

This narrows the open question: the PE monitor session is not itself the host object-manager peer required by MGMT_TXRX. A separate object-manager peer may still be created elsewhere in WMA/MLME vdev lifecycle, so the path is not declared impossible yet. The next trace must follow monitor vdev attach and object-manager peer creation independently, rather than infer it from the PE or CDP session.


### New lead — WMA has an object-manager self-peer path for monitor vdevs

A further source trace found an important possible bridge:

- `wma_vdev_uses_self_peer()` explicitly returns true for `WMI_VDEV_TYPE_MONITOR`.
- `wma_vdev_self_peer_create()` calls `wma_create_peer()` with the vdev's own MAC when that predicate is true.
- `wma_create_peer()` calls `wma_create_objmgr_peer()` before creating the CDP datapath peer and sending the firmware peer-create command.
- `wma_create_objmgr_peer()` obtains the host object-manager vdev and calls `wlan_objmgr_peer_obj_create()`. For the self MAC, `wma_get_obj_mgr_peer_type()` classifies the peer as `WLAN_PEER_SELF`.
- `mlme_vdev_self_peer_create()` in `components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c` forwards to `wma_vdev_self_peer_create()`.

This is a concrete implementation capable of creating the object-manager peer MGMT_TXRX needs. However, the call site that invokes `mlme_vdev_self_peer_create()` for a monitor vdev still needs to be confirmed, as do peer readiness and teardown ordering relative to monitor-open/close. Therefore the host-managed route is now a credible candidate, but is not yet approved for use. The next check is the vdev MLME create/start state-machine hook that invokes this callback, followed by confirmation that the self peer remains valid while management frames are submitted.


### Stage 1 follow-up — monitor self-peer is an object-manager peer

The WMA source now confirms that the monitor self-peer is not merely a CDP registration:

- `wma_vdev_uses_self_peer()` returns true for `WMI_VDEV_TYPE_MONITOR`.
- `wma_vdev_self_peer_create()` handles that case by calling `wma_create_peer()` with the monitor vdev's own MAC address.
- `wma_create_peer()` calls `wma_create_objmgr_peer()` before `cdp_peer_create()` and before sending the firmware peer-create command.
- `wma_create_objmgr_peer()` obtains the host object-manager vdev and calls `wlan_objmgr_peer_obj_create()`. For the self MAC, `wma_get_obj_mgr_peer_type()` selects `WLAN_PEER_SELF`.
- The monitor peer therefore has a real host object-manager representation in this WMA path, not just a datapath peer.

The ordinary MGMT_TXRX path is compatible with that object shape at the API level: `wlan_mgmt_txrx_mgmt_frame_tx()` takes a reference on the supplied object-manager peer, obtains its vdev, stores the peer and descriptor ID in the descriptor pool, and calls the registered `mgmt_tx_send` operation. WMA registers `wma_mgmt_unified_cmd_send()` for that operation. It places the descriptor ID in the WMI parameters and submits the management command; the ordinary completion path can then reclaim the same descriptor and nbuf.

**Updated assessment:** the host-managed MGMT_TXRX route is now technically plausible and is preferable to the candidate's hidden helper-vdev/cache-reaper transport. It would avoid the candidate's out-of-range descriptor scheme and its timeout-based buffer reclamation, provided the actual monitor self-peer is created, remains valid for the full submission/completion interval, and the target firmware accepts management TX on a monitor vdev.

**Still unproven — do not implement yet:**

1. The precise monitor-vdev state-machine call site and ordering for `mlme_vdev_self_peer_create()` must be verified against the monitor open/start path. A function existing in WMA is not proof that every monitor start reaches it successfully.
2. The selected monitor self-peer must be looked up safely and held by reference at the injection entry point. The candidate must not cache a raw peer pointer across monitor stop/restart.
3. Target firmware behavior for WMI management TX on `WMI_VDEV_TYPE_MONITOR` remains unverified. Source-level acceptance of a vdev pointer is not proof of over-the-air transmission.
4. The management TX parameter mapping, channel selection, frame ownership on synchronous submission failure, and completion callback behavior must be checked for this route.

**Next step:** finish tracing the MLME self-peer-create invocation and monitor teardown ordering. If those are sound, design a minimal prototype that uses the monitor vdev's existing self-peer and MGMT_TXRX descriptors, without adding a hidden vdev or custom descriptor IDs. Firmware/hardware validation remains a separate mandatory gate.


### Stage 1 follow-up — monitor MLME callback wiring remains unresolved

Inspection of `wlan_mlme_vdev_mgr_interface.c` confirms that `mlme_vdev_self_peer_create()` is a wrapper around `wma_vdev_self_peer_create()`, but the monitor-specific `mon_mlme_ops` table does not register a self-peer-create callback. The STA and AP operation tables likewise do not expose that function as a member of their visible callback table.

This means the existence of the WMA self-peer creation routine is not enough to prove it runs during monitor startup. It may be invoked by a separate generic vdev lifecycle hook, but that call site has not yet been identified. Do not treat the monitor self-peer as guaranteed at injection time until that generic invocation is found and its ordering is verified.

The route remains **promising but gated**:
- The WMA routine can create a real object-manager self-peer for a monitor vdev.
- The ordinary MGMT_TXRX path can carry that peer and own the descriptor/nbuf lifecycle.
- The monitor MLME callback table does not itself demonstrate when the peer is created.
- Firmware acceptance of WMI management TX on a monitor vdev is still unverified.

No kernel source code has been changed. The next source task is to locate the generic vdev lifecycle caller of `mlme_vdev_self_peer_create()` (or establish that none exists on this baseline), then verify peer deletion relative to monitor stop. Only after that should a minimal host-managed transport prototype be considered.


### Stage 1 follow-up — self-peer creation is not wired into the monitor start path

The previous finding established that WMA contains code capable of creating a monitor self-peer. The next call-site audit does **not** establish that normal monitor startup invokes it:

- `mlme_vdev_self_peer_create()` is a wrapper around `wma_vdev_self_peer_create()`, but the wrapper is not registered in the monitor `mon_mlme_ops` table.
- The monitor MLME start callback calls `lim_mon_mlme_vdev_start_send()`; its start-continue callback calls `wma_mon_mlme_vdev_start_continue()`. Neither callback table entry provides a self-peer-create hook.
- No direct reference to `mlme_vdev_self_peer_create()` or `wma_vdev_self_peer_create()` was found in the inspected vdev-manager, WMA, HDD monitor-open, HDD object-manager, or HDD TX/RX call paths.
- The separate `wma_pre_vdev_start_setup()` routine does call `wma_create_peer()`, but it is a different pre-BSS-start path. Its existence is not proof that monitor startup reaches it; the monitor start callback follows the dedicated LIM monitor path above.

**Correction to the prior assessment:** the monitor self-peer is a possible object that WMA knows how to create, but it is not currently proven to exist during ordinary monitor operation. The host-managed MGMT_TXRX route therefore remains unproven and cannot be used as the implementation basis yet.

Next, trace the dedicated `lim_mon_mlme_vdev_start_send()` and `wma_mon_mlme_vdev_start_continue()` paths through their firmware commands and peer lifecycle. If no monitor self-peer is created or guaranteed there, the minimal safe route would require a deliberate, lifecycle-integrated self-peer creation design—not simply looking up a presumed peer. That design must also account for firmware peer-create acknowledgement and teardown before monitor vdev deletion.

No kernel source code has been changed.


### Stage 1 follow-up — HDD monitor comment does not close the peer-creation gap

The HDD monitor setup contains the comment:

`/* peer is created wma_vdev_attach->wma_create_peer */`
However, the current baseline source inspection has not located a corresponding `wma_vdev_attach()` definition or a direct call from the monitor MLME start path. The WMA function `wma_pre_vdev_start_setup()` does call `wma_create_peer()`, but it is a separate pre-BSS-start routine and its monitor invocation has not been established either.

This comment is useful evidence of intended datapath peer setup, but it does not prove that a host object-manager peer is created on the active monitor vdev. The source-level facts remain:
- `wma_create_peer()` creates both an object-manager peer and a CDP peer when it is actually called.
- `wma_vdev_self_peer_create()` can call it for monitor vdevs, but no direct monitor-start caller has been found in the inspected paths.
- HDD's `cdp_peer_register()` registers the datapath peer; it does not itself create the MGMT_TXRX object-manager peer.

The transport decision is therefore still blocked on proving the actual call chain, not on the existence of a peer-creation helper. Next investigation should trace the WMA vdev attach/start callback registration and any indirect callback table that may invoke `wma_pre_vdev_start_setup()`. Do not add a peer-create call until it is clear whether firmware already creates the peer and how duplicate creation is prevented.


### Stage 1 follow-up — peer helper documentation is not monitor-TX evidence

The public WMA declaration for `wma_vdev_self_peer_create()` describes its purpose as creating the self-peer for **beaconing vdevs**. The implementation's predicate also includes monitor and OCB vdev types, but that only defines what the helper would do if invoked; it does not prove the helper is invoked for monitor vdevs.

The monitor-specific MLME start path remains separate, and no firmware-side source is available in this repository to establish that a WMI management-TX command on a monitor vdev is accepted and completed in the required way.

**Current transport decision:** no injection implementation yet. The host-managed route remains a research candidate, not an established design. The hidden helper-vdev/cache-reaper route remains rejected. The next acceptable evidence would be either:
- a concrete baseline call chain that creates and maintains the monitor object-manager self-peer and a verified firmware TX/completion contract; or
- a different transport with an explicit firmware completion/cancellation guarantee.

A source-only guess is not enough to justify buffer ownership or DMA cleanup code. No kernel source code has been changed.



### Stage 1 follow-up — generic WMA setup does not yet establish monitor peer creation

The next pass inspected the WMA implementations that can create peers:

- `wma_vdev_self_peer_create()` creates a peer for vdev types accepted by `wma_vdev_uses_self_peer()`; for monitor vdevs it uses the vdev's own MAC and calls `wma_create_peer()`.
- `wma_pre_vdev_start_setup()` also calls `wma_create_peer()`, but it obtains the peer address from the BSS setup parameters / vdev MAC as part of the pre-BSS-start sequence. Its presence does not prove that the dedicated monitor start path invokes it.
- The generic vdev MLME state machine dispatches start and start-continue through the registered operation callbacks. The monitor callback table previously inspected points to the dedicated LIM monitor start and WMA monitor start-continue handlers; neither visible callback is a self-peer-create operation.
- The pdev MLME registration layer delegates vdev operation registration to a pdev-specific callback. The inspected dispatcher/API files do not themselves add a monitor self-peer-create call.

The repository source available in this pass still does not expose a verified call chain from ordinary monitor open/start to either peer-creation helper. In particular, do not infer that `wma_pre_vdev_start_setup()` is used for monitor mode merely because it creates peers for other vdev start flows. Nor should the stale-looking HDD comment about `wma_vdev_attach -> wma_create_peer` be treated as proof until that attach implementation and its monitor invocation are located.

**Result:** the host-managed route remains blocked at the monitor self-peer lifecycle prerequisite. The next investigation should locate the implementation registered as the monitor vdev's `mlme_register_ops` callback and trace the dedicated monitor start/stop command sequence, including any WMI peer-create acknowledgement and peer-delete path. If that call chain cannot be established from this source tree, no injection transport should be implemented on the assumption that the peer exists.

No kernel source files have been changed. This update records source findings only.



### Stage 1 follow-up — generic vdev state machine does not create the missing peer

The generic MLME state machine was inspected to distinguish its start dispatch from peer lifecycle:

- In the START-PROGRESS state, `WLAN_VDEV_SM_EV_START_REQ` dispatches through `mlme_vdev_start_send()`.
- On the firmware start response, the state machine transitions to connection progress and dispatches `mlme_vdev_start_continue()`.
- Those wrappers call the function pointers in `vdev_mlme->ops`; they do not create a peer themselves.
- The target-interface start dispatcher then calls the registered LMAC `vdev_start_send` operation. This is a vdev-start command path, not evidence that `wma_vdev_self_peer_create()` or `wma_pre_vdev_start_setup()` is called.

This confirms the important distinction: following the generic state machine proves how the monitor start callbacks are dispatched, but does not close the self-peer creation gap. The callback implementation and its registration must still be traced far enough to prove whether a peer is created before management TX can be submitted. The inspected baseline code does not yet provide that proof.

**Decision unchanged:** no prototype and no kernel-source edits. The next investigation remains the monitor-specific LMAC callback registration/implementation and its peer create/delete acknowledgements. If the call chain cannot be established, the host-managed route must be considered unavailable rather than inferred from helper functions that merely exist.



### Stage 1 follow-up — monitor MLME operation table confirmed

The exact registration code in `components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c` closes one remaining ambiguity:

- `mlme_register_vdev_mgr_ops()` assigns `mon_mlme_ops` whenever the vdev opmode is `QDF_MONITOR_MODE`.
- The complete monitor table registers start/restart, start-continue, up, disconnect-peers, stop, down, and extended-start-response callbacks.
- It does **not** register a self-peer-create callback.
- The monitor start/restart callback is `mon_mlme_vdev_start_restart_send()`; start-continue is `mon_mlme_start_continue()`. Those wrappers dispatch to the dedicated monitor LIM/WMA handlers recorded above.
- `mlme_vdev_self_peer_create()` exists separately in the same file and forwards to WMA, but it is not a member of the monitor operation table.

This confirms that the monitor vdev's normal MLME operation registration does not create the self-peer through a dedicated registered callback. It does not rule out an independent WMA attach or legacy call path, but that path must be shown explicitly before we can rely on the peer.

**Transport gate remains closed:** no implementation should assume a monitor object-manager self-peer exists. The next pass should inspect the concrete WMA vdev attach/create call chain and all peer-create triggers associated with monitor vdev creation. If no such path is present, the host-managed MGMT_TXRX design would need a deliberate peer lifecycle addition, and that addition must be validated against firmware behavior before code is written.

No kernel source files were changed.



### Stage 1 follow-up — monitor callback implementations traced

The monitor MLME operation table and its callback implementations were inspected directly:

- `mon_mlme_ops.mlme_vdev_start_send` and `mlme_vdev_restart_send` both dispatch to `lim_mon_mlme_vdev_start_send()`.
- `mon_mlme_ops.mlme_vdev_start_continue` dispatches to `wma_mon_mlme_vdev_start_continue()`.
- The monitor table also registers monitor-specific up, stop, down, peer-disconnect, and start-response callbacks.
- The separate exported `mlme_vdev_self_peer_create()` wrapper calls `wma_vdev_self_peer_create()`, but it is not a member of `mon_mlme_ops`. The monitor start and start-continue wrappers shown above do not call it.

This closes one specific question: **the monitor MLME start callback table does not create the self-peer.** It does not yet prove that no other generic vdev lifecycle caller invokes the exported wrapper, so that broader call-site question remains open. It does, however, rule out treating the normal monitor START/START-CONTINUE callbacks as the missing peer-creation hook.

The next check is whether another registered vdev lifecycle callback invokes `mlme_vdev_self_peer_create()`, and whether monitor peer creation is instead performed by a lower WMA attach hook. The monitor-specific WMA start continuation and stop/down implementations must also be inspected for peer create/delete and firmware acknowledgement ordering.

**Decision unchanged:** the MGMT_TXRX transport is not ready to implement. No kernel source files have been changed.



### Stage 1 follow-up — WMA monitor continuation and stop/down do not create the peer

The WMA monitor lifecycle callbacks were inspected in `core/wma/src/wma_utils.c`:

- `wma_mon_mlme_vdev_start_continue()` clears the channel-switch-in-progress flag when needed and passes the start response to `lim_process_switch_channel_rsp()`. It does not call either peer-creation helper.
- `wma_mon_mlme_vdev_up_send()` sends the vdev-up command and sets the association ID to zero. It does not create a peer.
- `wma_mon_mlme_vdev_stop_send()` sends vdev-stop and delivers the MLME down-request event. It does not explicitly delete a self-peer.
- `wma_mon_mlme_vdev_down_send()` sends vdev-down and delivers DOWN-COMPLETE. It does not explicitly delete a self-peer.

The monitor-specific WMA start-continue path therefore does not fill the missing peer-creation step, and the visible monitor stop/down callbacks do not establish a self-peer deletion/acknowledgement sequence either. This is additional evidence that the candidate host-managed route cannot assume a monitor self-peer exists or that its lifetime is coupled to monitor start/stop.

This is not yet proof that no lower-level vdev attach/detach hook creates or removes a peer. That remains the last source-level avenue to inspect. Until such a hook is identified and its completion contract is clear, the MGMT_TXRX route stays blocked.

No kernel source files have been changed.



### Stage 1 follow-up — monitor start bypasses the BSS peer-creation sequence

The dedicated LIM start functions were located and compared:

- The monitor MLME start callback, `lim_mon_mlme_vdev_start_send()`, validates its PE session and calls `lim_send_switch_chnl_params()`. It does not call `wma_pre_vdev_start_setup()` or `wma_create_peer()`.
- The separate `lim_mlm_add_bss()` path does call `wma_pre_vdev_start_setup()`, which creates a peer before issuing the ordinary BSS vdev-start command. This is a different BSS-start sequence and must not be generalized to monitor mode.
- The monitor WMA start-continue callback only processes the channel-switch response. It does not add a peer.

This closes the main suspected indirect path: the inspected monitor-specific START flow is a channel-switch setup, not the BSS-add path that creates a peer. It still leaves the HDD comment about `wma_vdev_attach -> wma_create_peer` to reconcile against the WMA vdev-create/attach implementation. The vdev-delete path does contain monitor self-peer deletion logic, but deletion code alone does not prove where or when a matching peer is created.

**Assessment:** there is now strong source evidence that the normal monitor START/START-CONTINUE sequence does not create the self-peer required by MGMT_TXRX. The remaining possibility is a separate WMA vdev attach/create hook. That hook must be found and traced before concluding the peer is absent or designing an explicit create operation.

No kernel source files have been changed.



### Stage 1 follow-up — WMA peer create/delete lifecycle narrowed

The WMA peer lifecycle implementation adds two more constraints:

- `wma_create_peer()` creates the object-manager peer first, registers the CDP peer, then sends `WMI_PEER_CREATE`. It returns after command submission; the shown routine does not wait for a peer-create acknowledgement before returning.
- The monitor self-peer helper `wma_vdev_self_peer_create()` is the direct WMA path that would create the monitor self-peer. The other identified caller of `wma_create_peer()`, `wma_pre_vdev_start_setup()`, is reached from `lim_mlm_add_bss()`. The inspected monitor start callback instead calls `lim_send_switch_chnl_params()`, not `lim_mlm_add_bss()`.
- During vdev deletion, `wma_vdev_detach()` classifies monitor vdevs as self-peer vdevs and invokes `wma_self_peer_remove()`. When synchronous-delete service is supported, the path waits for the peer-delete response before completing vdev detach. This is teardown behavior; it does not establish that the peer was created during monitor start.

The WMA vdev-create/post-create path inspected so far records the vdev and applies parameters but does not itself create the monitor self-peer. The HDD comment referring to `wma_vdev_attach -> wma_create_peer` therefore remains unreconciled with the current source symbols. It may describe an older path or an indirect integration hook not yet located; it cannot be used as implementation evidence.

**Current result:** all identified monitor START/START-CONTINUE callbacks are channel/start-state operations, while the explicit self-peer creation helper is not wired into the monitor MLME table. The host-managed MGMT_TXRX route remains blocked until an actual call site is found or a deliberate peer-creation design is justified with firmware acknowledgement and rollback semantics.

No kernel source files have been changed.



### Stage 1 follow-up — vdev create/attach path does not establish the self-peer

The WMA/MLME vdev create path was inspected to reconcile the old HDD comment:

- `vdev_mgr_create_send()` builds vdev parameters and dispatches `tgt_vdev_mgr_create_send()`.
- `tgt_vdev_mgr_create_send()` invokes the registered LMAC `vdev_create_send` operation, then attaches the vdev to CDP. This is vdev/datapath attachment, not peer creation.
- `wma_post_vdev_create_setup()` records the vdev in the WMA interface table and configures aggregation and vdev parameters. The inspected body does not call `wma_vdev_self_peer_create()` or `wma_create_peer()`.
- `mlme_vdev_self_peer_create()` is a thin exported wrapper to `wma_vdev_self_peer_create()`. In the source files inspected, it has a definition but no identified caller. GitHub's code-search endpoint returned no indexed matches, so this is not proof that no indirect or out-of-tree caller exists.
- `wma_cleanup_vdev()` detaches CDP and clears the WMA interface entry; it does not perform a peer-create operation.

This makes the HDD comment `peer is created wma_vdev_attach->wma_create_peer` inconsistent with the current visible create/attach implementation. It may refer to another version or a separate legacy path. We should not rely on it without locating the actual call site.

**Stage 1 conclusion:** the inspected monitor create, start, start-continue, and CDP attach paths do not demonstrate creation of the host object-manager self-peer required by the ordinary MGMT_TXRX descriptor path. The explicit self-peer helper exists, but its invocation for monitor vdevs remains unproven. The transport is therefore still blocked; no source change is justified yet.

The next step is to inspect the LMAC vdev-create callback registration and the complete vdev lifecycle operation table for a hidden peer-create hook. If that does not resolve the call site, the source-level route is exhausted and the remaining question must be answered with target firmware/runtime evidence rather than more speculative host changes.

No kernel source files have been changed.



### Stage 1 follow-up — LMAC vdev-create registration traced

The LMAC registration chain was followed through the target-interface layer:

- `wma_target_if_open()` registers `target_if_register_tx_ops()` as the offload TX-ops registration callback.
- `target_if_register_umac_tx_ops()` calls `target_if_vdev_mgr_register_tx_ops()`, which delegates to `target_if_vdev_mgr_register_tx_ops()` in the vdev-manager component.
- That registration assigns the vdev lifecycle callbacks: create, start, up, delete, stop, down, and configuration operations.
- The registered create callback, `target_if_vdev_mgr_create_send()`, sends the WMI vdev-create command and initializes the vdev response timer. The surrounding vdev-manager registration contains no self-peer-create callback.
- WMA separately registers `wma_mgmt_unified_cmd_send()` as the MGMT_TXRX management-TX operation. This confirms the ordinary management-TX transport is available through a distinct callback, but it does not create the peer required by `wlan_mgmt_txrx_mgmt_frame_tx()`.

**Result:** the complete visible target-interface vdev-create registration does not close the monitor self-peer gap. Combined with the dedicated monitor start path and monitor MLME operation table already traced, there is no identified source-level call chain that creates the required object-manager self-peer during ordinary monitor startup.

This is now the limit of what the inspected host source can establish. It would be unsafe to invent a peer-create call or assume WMI accepts management TX on a monitor vdev. The next step is no longer another speculative host-code change: it requires runtime/firmware evidence on the target (peer presence and lifecycle, WMI management-TX acceptance, and a real completion/quiescence contract). Until that evidence exists, keep the injection implementation blocked. The candidate hidden helper-vdev/cache-reaper path remains rejected.

No kernel source files have been changed.



### Stage 1 follow-up — WMI management-TX completion contract narrowed

The baseline WMA management-TX implementation and firmware service-ready registration were inspected:

- `wma_mgmt_unified_cmd_send()` accepts a host vdev pointer, writes the MGMT_TXRX descriptor ID into `wmi_mgmt_params`, and submits the WMI management-TX command when the firmware advertises `wmi_service_mgmt_tx_wmi`. Otherwise it uses the HTT/CDP management-send path.
- During service-ready processing, WMA registers the normal and bundled management-TX completion event handlers only when the firmware advertises that global management-TX-over-WMI service.
- The normal completion handler receives the firmware descriptor ID and status, retrieves the nbuf from the ordinary MGMT_TXRX descriptor pool, unmaps it, and dispatches completion through `mgmt_txrx_tx_completion_handler()`.
- The inspected service bit is a global firmware capability. The host registration code does not establish that management TX is supported for every vdev type, nor does it prove that the firmware emits completion for a monitor vdev or for the candidate's hidden helper-vdev arrangement.
- The WMA send wrapper itself checks that the vdev pointer is non-NULL, but this host-side check is not evidence that firmware accepts the vdev type or that its completion behavior matches the normal descriptor lifecycle.

**Important distinction:** this baseline does have a real WMI management-TX completion event path. The unresolved question is not whether the driver knows how to register such an event; it does. The unresolved question is whether a submitted frame on the proposed monitor/self-peer transport is guaranteed to produce that event with the same descriptor semantics, and whether the object-manager peer exists and is ready. A global service-ready bit and a successful WMI command submission do not answer either question.

**Gate remains closed:** do not use the candidate helper-vdev path, and do not add a monitor self-peer creation call based only on these host sources. The remaining proof requires target firmware/runtime evidence (or authoritative firmware documentation) for monitor-vdev management-TX acceptance and completion, plus confirmation of the actual peer lifecycle. No kernel source files have been changed.


### Stage 1 follow-up — firmware evidence is not present in this kernel repository

The repository's tracked top-level `firmware/` directory contains only its `.gitignore` and `Makefile`; no WLAN firmware image, firmware source tree, or target-specific completion documentation is tracked there. The surya build configuration identifies the kernel build target, but it does not pin or provide the exact WLAN firmware image installed by the Android vendor/ROM.

This means the repository can establish the host-side WMI command and event-handler wiring, but it cannot establish the firmware-side behavior needed to approve injection on a monitor vdev. In particular, there is no in-repository evidence for:

- whether the target firmware accepts the management-TX command for `WMI_VDEV_TYPE_MONITOR`;
- whether it emits the ordinary management-TX completion event for such submissions, including error and teardown cases;
- whether the monitor self-peer is actually created and ready on the running device; or
- what firmware reset/stop sequence guarantees that DMA access to an outstanding TX buffer has ceased.

A firmware binary by itself would not settle these questions without a trustworthy matching specification, symbols, or controlled runtime traces. The exact firmware build must first be identified from the running surya system, then its behavior must be validated through authoritative documentation or carefully instrumented hardware tests. Any such test must prove completion/quiescence before buffer reclamation; a successful command submission or a timeout is insufficient.

**Stage 1 outcome:** the host-source investigation has reached its evidence boundary. No further speculative host-side peer or completion code should be written. The rework branch remains documentation-only and based on the clean baseline. The next meaningful step requires target-device evidence: exact WLAN firmware build/version, runtime object-manager peer state during monitor operation, and correlated WMI submit/completion results. If those cannot be obtained, the safe decision is to stop this injection implementation for this target rather than ship a path with unproven DMA lifetime.

No kernel source files have been changed.

### Stage 1 follow-up — target device firmware build identified

Read-only inspection of the running surya device established the following:

- `ro.board.platform=sm6150`, `ro.soc.model=SM7150`, and `ro.boot.product.hardware.sku=surya`.
- `vendor.wlan.driver.version=5.2.022.12B`.
- `vendor.wlan.firmware.version=FW:3.2.2.0.947.1 HW:HW_VERSION=40090000.`.
- `/vendor/firmware_mnt/verinfo/ver_info.txt` identifies the WLAN image build as `WLAN.HL.3.2.2-00947-QCAHLSWMTPLZ-1`, with metabuild `SM7150.LA.3.1-00022-STD.PROD-1` and timestamp `2023-06-19 15:05:18`.
- The firmware partition is mounted read-only at `/vendor/firmware_mnt` from `/dev/block/sde4`. It contains `wlanmdsp.mbn`, multiple `bdwlan.*` board-data variants, `bdf_j20g.bin`, `bdf_j20i.bin`, and `regdb.bin`.
- `/vendor/firmware/wlan/qca_cld/` contains only symlinks to `WCNSS_qcom_cfg.ini` and the persistent WLAN MAC file. The inspected configuration grep found no explicit board-data selection.
- The available kernel/system log excerpts show ordinary WLAN suspend/resume and scan activity, but no firmware-load or board-data selection messages. They contain no monitor-vdev management-TX or completion evidence.

**Evidence boundary:** the exact WLAN firmware build is now identified, but the selected `bdwlan.*` variant is not. More importantly, identifying the binary and board-data files does not prove monitor-vdev management-TX acceptance, completion-event behavior, or DMA quiescence. No firmware was modified and no runtime injection test was performed.

**Decision unchanged:** the candidate patch remains rejected, and the injection transport remains blocked pending authoritative firmware documentation or controlled runtime evidence of peer readiness, management-TX acceptance, completion, and safe teardown. The rework branch remains documentation-only; no kernel source files have been changed.


### Stage 1 follow-up — running driver diagnostics checked

Further read-only inspection was performed on the target device:

- `iw dev` shows `wlan0` and `wlan1` in managed mode, plus P2P-device and NAN interfaces. No monitor interface was active during this inspection.
- `iw phy` advertises monitor as a supported interface mode. This proves cfg80211 capability advertisement only; it does not prove monitor-vdev management-TX acceptance or completion behavior.
- `/sys/kernel/debug` was not mounted as debugfs, and the searched debugfs paths exposed no WLAN, peer, vdev, HTT, or WMI diagnostics.
- `/sys/module/wlan` is present. Its exposed parameters include connection mode, firmware path, regulatory and QDF logging settings, but no peer-table, monitor self-peer, management-TX completion, or injection diagnostic interface. `con_mode=0`; `fwpath` is empty.
- Both `wlan0` and `wlan1` resolve through the `icnss` platform driver. Their sysfs uevent files identify them as WLAN netdevices.

**Evidence boundary:** these diagnostics confirm that the loaded Qualcomm WLAN driver advertises monitor support and is bound through ICNSS, but they do not expose the runtime object-manager peer state or correlate management-TX submissions with firmware completions. No monitor interface was created and no live Wi-Fi configuration was changed.

**Decision unchanged:** runtime sysfs/debugfs inspection has not supplied the missing completion or DMA-quiescence guarantee. Do not infer a safe injection transport from monitor capability advertisement. The candidate patch remains rejected, and the rework branch remains documentation-only pending authoritative firmware evidence or a controlled, instrumented test that can prove peer readiness, completion, and safe teardown.


### Stage 1 follow-up — debugfs unavailable in the running kernel

A root-shell diagnostic attempted to mount debugfs at the ordinary writable path `/data/local/tmp/debugfs`, avoiding the sysfs-managed `/sys/kernel/debug` path. The mountpoint was created successfully, but the mount returned:

```
mount: 'debugfs'->'/data/local/tmp/debugfs': No such device
```

No debugfs mount appeared in `/proc/mounts`, and the mountpoint remained empty. This is different from the earlier `/sys/kernel/debug` failures, which were caused by the absent mountpoint under sysfs. The latest attempt demonstrates that the running kernel does not currently expose a mountable debugfs filesystem in this environment. The earlier `/proc/config.gz` check produced no configuration line, so it does not establish whether CONFIG_DEBUG_FS was disabled at build time or whether debugfs is unavailable for another kernel/runtime reason.

No security policy was weakened, no kernel settings were changed, and no WLAN interface or firmware state was modified. This diagnostic route is exhausted for the current running kernel.

**Stage 1 outcome remains blocked:** available device inspection cannot expose the runtime peer table or correlate monitor-vdev management-TX submissions with firmware completions. The next meaningful evidence would require either authoritative documentation for this exact WLAN firmware build or a separately built, instrumented test kernel with a controlled validation plan. Do not proceed by guessing at a self-peer creation call, using the candidate helper-vdev/cache-reaper design, or freeing DMA buffers on timeout.

No kernel source files have been changed.

### Stage 1 follow-up — public WCN3990 evidence reveals a possible completion route

A public device log from a separate SM7150/WCN3990 system reports the same WLAN build identifier found on the surya device: `WLAN.HL.3.2.2-00947-QCAHLSWMTPLZ-1`. That log also reports the firmware feature string `mgmt-tx-by-reference` and WMI API 5. This is useful corroborating evidence that this firmware family exposes the WCN3990 management-TX-by-reference capability; it is not proof that the surya device uses the same board data, exact binary image, driver configuration, or vdev behavior.

The upstream ath10k history provides a concrete protocol lead:

- The WCN3990 HL1.0 management-TX-by-reference support uses a dedicated WMI management-TX-send command and passes a DMA address, frame length, buffer length, and vdev ID. The host maps the frame for DMA-to-device before submission.
- A separate upstream WCN3990 change adds handling for the firmware management-TX completion event. The event supplies a descriptor ID/status; the host looks up the outstanding packet, unmaps the DMA mapping with `DMA_TO_DEVICE`, and releases the packet only after the firmware status arrives.
- A later upstream fix corrected the DMA unmap direction during cleanup/restart, demonstrating that teardown/restart ownership must be handled explicitly.
- A 2026 upstream ath10k fix addresses a bundled management-completion status parsing bug observed on WCN3990, further corroborating that this firmware family can emit bundled management-TX completion reports in at least some operating conditions.

Sources: ath10k WMI management-TX-by-reference patch (2017-11-29); WCN3990 management-TX completion change (2018-07-30); DMA-direction cleanup fix (2020-02-21); bundled completion status fix (2026-09-27).

**Interpretation:** this is the first credible alternative to the candidate's hidden helper-vdev/cache-reaper workaround. It suggests that the firmware protocol may have a real completion event for a management-TX-by-reference command. It does not establish that QCACLD's existing `wma_mgmt_unified_cmd_send()` uses that command format, that its registered completion handler handles the same event for monitor vdevs, or that the candidate's hidden helper-vdev route triggers it. The public ath10k path also has its own descriptor table and DMA ownership logic; it cannot be transplanted by copying only the command send.

**Next source task:** compare the ath10k WCN3990 command/event definitions and lifecycle with this repository's WMI TLV command map, management-TX send function, service-ready event registration, normal/bundled completion handlers, and restart cleanup. Specifically determine whether this QCACLD branch supports the dedicated by-reference send command or only the ordinary MGMT_TX command, and whether the completion event carries the same descriptor/status contract. Only after that comparison should we decide whether an existing QCACLD transport can be adapted safely.

**Gate remains closed:** do not modify kernel source yet. Do not assume that the matching firmware build string proves identical firmware behavior across devices, and do not enable injection or reclaim buffers by timeout. The branch remains documentation-only.

### Stage 1 follow-up — QCACLD already contains a by-reference management-TX path

Direct inspection of this branch's WMA and WMI TLV implementation found an important existing mechanism; the ath10k comparison is no longer merely a protocol lead.

1. `wma_mgmt_unified_cmd_send()` in `core/wma/src/wma_mgmt.c` assigns the MGMT_TXRX descriptor ID into `wmi_mgmt_params`, then calls `wmi_mgmt_unified_cmd_send()` whenever `wmi_service_mgmt_tx_wmi` is advertised by firmware.
2. In `qca-wifi-host-cmn/wmi/src/wmi_unified_tlv.c`, the non-`CONFIG_HL_SUPPORT` implementation of `send_mgmt_cmd_tlv()` maps `param->tx_frame` with `QDF_DMA_TO_DEVICE`, obtains its physical address, fills `paddr_lo`/`paddr_hi` and frame lengths, and submits `WMI_MGMT_TX_SEND_CMDID`. On command-send failure it unmaps the frame before returning.
3. `fw-api/fw/wmi_unified.h` explicitly documents `WMI_MGMT_TX_SEND_CMDID` as supporting both pass-by-value and pass-by-reference; for the latter, `paddr_lo`/`paddr_hi` carry the buffer address. The same structure's `desc_id` is echoed in the completion event.
4. `wma_main.c` registers both the single and bundled WMI management-TX completion handlers when `wmi_service_mgmt_tx_wmi` is enabled. `wma_mgmt.c` resolves the completion descriptor through `mgmt_txrx_get_nbuf()`, unmaps the nbuf, and delegates completion to `mgmt_txrx_tx_completion_handler()`.
5. `wma_mgmt_nbuf_unmap_cb()` also unmaps with `QDF_DMA_TO_DEVICE` when the psoc extension capability `WLAN_SOC_CEXT_WMI_MGMT_REF` is set. This makes restart/drain cleanup part of the existing ownership model, rather than requiring a timeout reaper.

**Important boundary:** this confirms that this QCACLD source tree has a firmware management-TX-by-reference transport and completion path. It does not yet prove that the surya runtime advertises `wmi_service_mgmt_tx_wmi` and `WLAN_SOC_CEXT_WMI_MGMT_REF`, that the exact active build uses this non-HL branch, or that a monitor vdev can use MGMT_TXRX. The existing MGMT_TXRX submission API still requires a host object-manager peer; the earlier source audit did not establish that monitor vdevs have one.

**Consequence for the candidate patch:** do not implement a second DMA cache, descriptor namespace, helper-vdev, or timer-based reaper. The next task is to trace the capability bit setup and exact `wmi_mgmt_params` preparation for this existing path, then determine whether a valid host-managed peer exists for monitor-mode TX. If the peer prerequisite is absent, the transport is present but not yet safely reachable for monitor injection.

Source files inspected on `qcacld-injection-rework`: `core/wma/src/wma_mgmt.c` (completion, send, drain unmap); `core/wma/src/wma_main.c` (tx-op registration and service-ready completion registration); `qca-wifi-host-cmn/wmi/src/wmi_unified_api.c`; `qca-wifi-host-cmn/wmi/src/wmi_unified_tlv.c`; `fw-api/fw/wmi_unified.h` (command IDs, by-reference contract, completion structures).

**Gate remains closed:** no kernel source modifications, no runtime injection tests, and no changes to device WLAN state. The rework branch remains documentation-only.

### Stage 1 follow-up — MGMT_TXRX peer requirement confirmed

Inspection of `wlan_mgmt_txrx_mgmt_frame_tx()` in `qca-wifi-host-cmn/umac/cmn_services/mgmt_txrx/dispatcher/src/wlan_mgmt_txrx_utils_api.c` closes an important question from the earlier monitor-peer audit:

- The function rejects a NULL `struct wlan_objmgr_peer` immediately.
- It takes a peer reference, obtains the vdev from that peer, then obtains psoc/pdev and the pdev MGMT_TXRX context.
- It allocates the descriptor, stores the peer/vdev/buffer/callback state, and calls the registered WMA `mgmt_tx_send` op.
- If the send op fails, it releases the peer reference, clears the nbuf and returns the descriptor to the pool.
- The completion path later releases the descriptor's retained peer reference.

Therefore, the existing safe by-reference transport is not a standalone raw-frame API. It is a peer-owned management-frame lifecycle. A monitor-vdev path can use it only if it can supply a valid object-manager peer associated with that monitor vdev and preserve the expected peer lifetime. The source audit has not found such a peer being created on the monitor start path; `mlme_vdev_self_peer_create()` exists but is not wired into the inspected monitor lifecycle callbacks.

**Current technical position:** the firmware command format, DMA mapping/unmapping, and completion handling already exist in this QCACLD tree. The unresolved blocker is the monitor-vdev/object-manager peer lifecycle and whether firmware accepts the existing command on that vdev type. This is much narrower than the candidate patch's proposed second transport and hidden helper-vdev design.

**Next gate:** verify how `WLAN_SOC_CEXT_WMI_MGMT_REF` is populated for this target and how `wmi_mgmt_params` is prepared (including `tx_frame`, `pdata`, lengths, channel and flags); then inspect the actual monitor vdev start/stop path for any safe way to establish a self-peer. Do not add a peer creation call speculatively: WMA peer creation sends firmware commands and needs matched teardown and error handling.

Source inspected: `qca-wifi-host-cmn/umac/cmn_services/mgmt_txrx/dispatcher/src/wlan_mgmt_txrx_utils_api.c`, `core/wma/src/wma_mgmt.c`, `core/wma/src/wma_main.c`, `qca-wifi-host-cmn/wmi/src/wmi_unified_tlv.c`, and `fw-api/fw/wmi_unified.h`.

**Gate remains closed:** no kernel source modifications or device runtime tests.

### Stage 1 follow-up — completion unmap versus teardown-drain unmap

A closer trace of the existing DMA path clarified the role of `WLAN_SOC_CEXT_WMI_MGMT_REF` and corrected an ambiguity in the prior note:

- For the normal non-`CONFIG_HL_SUPPORT` WMI management-TX path, `send_mgmt_cmd_tlv()` maps `param->tx_frame` with `QDF_DMA_TO_DEVICE` before submitting `WMI_MGMT_TX_SEND_CMDID`.
- The ordinary WMI completion path calls `wma_mgmt_unmap_buf()`, which unmaps with `QDF_DMA_TO_DEVICE` unconditionally in the non-HL build before handing the descriptor to MGMT_TXRX completion.
- Separately, WMA registers `wma_mgmt_nbuf_unmap_cb()` as MGMT_TXRX's `tx_drain_nbuf_op`.
- `wlan_mgmt_txrx_pdev_close()` invokes that drain callback for every descriptor still marked in-use, then frees the nbuf, releases the retained peer reference, and returns the descriptor to the pool.
- The drain callback only performs the DMA unmap if `wlan_psoc_nif_fw_ext_cap_get(psoc, WLAN_SOC_CEXT_WMI_MGMT_REF)` is true.

Thus, the extension-capability bit is specifically gating the DMA unmap during pdev-close draining; it is not the gate for the normal per-frame completion unmap, nor is it what enables `wmi_service_mgmt_tx_wmi`.

**Capability-setting status:** the bit is defined in `wlan_objmgr_psoc_obj.h`, and the getter/setter are simple bit operations on `psoc->soc_nif.soc_fw_ext_caps`. In the WMA service-ready and extended-service-ready paths inspected so far, we found registration/processing of `wmi_service_mgmt_tx_wmi`, but no assignment of `WLAN_SOC_CEXT_WMI_MGMT_REF`. We have not yet established whether another platform/target capability path sets it, or whether this branch leaves it unset. Do not infer its runtime value from the firmware build string.

**Safety implication:** pdev-close cleanup of outstanding by-reference frames depends on this capability bit being accurate. Before any new injection path can rely on the existing transport, we must verify the bit's actual producer and the exact drain ordering. If it is unset when outstanding DMA mappings exist, the current drain callback would skip the unmap; if it is set incorrectly for a non-mapped buffer, it could unmap something that was never mapped. This is another reason not to bypass MGMT_TXRX ownership with a parallel buffer cache.

Source paths inspected: `core/wma/src/wma_mgmt.c` (normal completion and drain callback); `core/wma/src/wma_main.c` (tx-op registration and service-ready handling); `umac/cmn_services/mgmt_txrx/dispatcher/src/wlan_mgmt_txrx_utils_api.c` (pdev-close drain); `wmi/src/wmi_unified_tlv.c` (DMA mapping and WMI command); `umac/cmn_services/obj_mgr/inc/wlan_objmgr_psoc_obj.h` (capability bit and accessors).

**Next gate:** identify the capability-bit producer across the target-interface/firmware-capability code and verify the device's runtime value if an existing diagnostic exposes it. In parallel, retain the monitor self-peer lifecycle as the separate prerequisite. No kernel source modifications.

### Stage 1 follow-up — management-reference capability producer located

A broader target-interface audit located the producer for `WLAN_SOC_CEXT_WMI_MGMT_REF` in `qca-wifi-host-cmn/target_if/init_deinit/src/init_event_handler.c`, in the firmware service-ready processing path:

- When `wmi_service_mgmt_tx_wmi` is enabled, the handler sets `WLAN_SOC_CEXT_WMI_MGMT_REF` and logs that the WMI management service is enabled.
- When the service bit is absent, it explicitly clears `WLAN_SOC_CEXT_WMI_MGMT_REF` and logs that the service is disabled.
- This occurs in the same service-ready flow that processes the firmware event; it is not a board-specific constant or an unexplained default bit.

This corrects the earlier open question about the capability-bit producer. The bit mirrors the firmware's `wmi_service_mgmt_tx_wmi` advertisement. It does not independently prove that the running surya firmware advertises the bit; nor does it prove that management TX is accepted on a monitor vdev. It also does not change the distinction already recorded above: the normal completion handler unmaps each completed frame, while the capability bit gates the separate MGMT_TXRX pdev-close drain callback's unmap operation.

The monitor self-peer search was also extended across the vdev-manager core state machine, vdev-manager dispatcher, MLME vdev dispatcher, MLME object-manager vdev lifecycle, and the WMA source directory. Those inspected files contain no additional call to `mlme_vdev_self_peer_create()` or `wma_vdev_self_peer_create()`; the only confirmed implementation reference remains the wrapper and the WMA implementation. This is evidence that the callback is not wired through those generic vdev-manager files, but it is not a mathematical proof that no indirect or platform-specific caller exists elsewhere in the full tree.

**Updated status:** the capability producer is resolved at source level. The monitor object-manager self-peer creation call site and target firmware behavior remain unproven. No kernel source files have been changed; the rework branch remains documentation-only.

### Stage 1 follow-up — existing MGMT_TXRX send parameters and build-time transport split

The existing submission API and WMA adapter were inspected more closely:

- `wlan_mgmt_txrx_mgmt_frame_tx()` requires a non-NULL object-manager peer, obtains the vdev from that peer, retains the peer reference in the descriptor, and forwards the caller-supplied `mgmt_tx_params` pointer unchanged to the WMA send operation.
- `wma_mgmt_unified_cmd_send()` only writes the allocated descriptor ID into the supplied `struct wmi_mgmt_params`; it does not construct the remaining parameters. It then selects the WMI management-TX command when `wmi_service_mgmt_tx_wmi` is enabled, otherwise it falls back to `cdp_mgmt_send_ext()`.
- `struct wmi_mgmt_params` includes the frame pointer and length, vdev ID, TX type, channel frequency, descriptor ID, frame-data pointer, MAC address, QDF DMA context, and optional TX parameters. A future caller must populate a coherent set of these fields; the MGMT_TXRX API does not make arbitrary raw-frame parameters valid automatically.
- The TLV implementation has a compile-time split: `CONFIG_HL_SUPPORT` uses the inline-frame command format, while the non-HL branch maps the nbuf with `QDF_DMA_TO_DEVICE`, passes its DMA address, and retains the mapping for completion. The pdev-close drain unmap callback is compiled only for the non-HL branch.

**New verification requirement:** before designing a caller around the by-reference mapping path, determine the actual `CONFIG_HL_SUPPORT` value used by the exact surya kernel build. Source presence alone does not prove which branch is compiled. The firmware service-ready capability bit is set from `wmi_service_mgmt_tx_wmi`, but that alone does not identify the host compile-time transport branch.

The existing transport remains preferable to a parallel custom cache if the target and monitor peer prerequisites are proven. However, the source audit has not yet established (a) the exact build-time branch used by the installed kernel, (b) a guaranteed monitor object-manager self-peer at runtime, or (c) firmware acceptance and completion behavior for monitor-vdev TX.

No kernel source files have been changed.

### Stage 1 follow-up — checked-in surya build configuration and HL branch

The repository build files were checked to narrow the `CONFIG_HL_SUPPORT` question:

- The kernel's `drivers/staging/qcacld-3.0/Kbuild` selects `WLAN_PROFILE := default` for an in-tree kernel build, then includes `configs/default_defconfig`.
- The checked-in `arch/arm64/configs/surya_defconfig` enables `CONFIG_QCA_CLD_WLAN=y`; the NetHunter variant selects the same QCACLD default profile.
- The QCACLD `configs/default_defconfig` sets `CONFIG_LITHIUM := y` in its platform sections, but does not define `CONFIG_HL_SUPPORT`. The checked-in surya and NetHunter defconfigs likewise contain no `CONFIG_HL_SUPPORT` assignment.

**Source-build inference:** with the checked-in in-tree build configuration and no external override, the non-`CONFIG_HL_SUPPORT` branch in `wmi_unified_tlv.c` is the expected compile path. That is the branch which maps the management nbuf for DMA-to-device and uses the by-reference command. This is a source/configuration inference, not a measurement of the exact kernel currently installed on the phone; a generated build `.config` or matching build log would be definitive.

The firmware service-ready handler still determines whether the WMI management-TX service is advertised at runtime. Thus the existing transport's two relevant gates are distinct: host compile-time selection of the non-HL implementation, and firmware runtime advertisement of `wmi_service_mgmt_tx_wmi`. Neither resolves the monitor-vdev peer lifecycle or proves monitor-vdev firmware acceptance/completion.

No kernel source files have been changed.

### Stage 1 follow-up — monitor self-peer helper exists, but lifecycle is asymmetric

A more complete review refined the monitor-peer finding:

- `wma_vdev_uses_self_peer()` explicitly returns true for `WMI_VDEV_TYPE_MONITOR` (and OCB).
- `wma_vdev_self_peer_create()` is implemented. For these types it calls `wma_create_peer()` using the vdev's own MAC and vdev ID. `wma_create_peer()` creates the object-manager peer, attaches the CDP peer, and submits the firmware peer-create command.
- `mlme_vdev_self_peer_create()` is a wrapper around that WMA helper.
- The monitor MLME operation table registers only monitor start/restart, start-continue, up, disconnect-peers, stop, down, and start-response callbacks. It does not register or invoke self-peer creation in the monitor start/up sequence inspected.
- The monitor start path still routes through `lim_mon_mlme_vdev_start_send()` and `wma_mon_mlme_vdev_start_continue()`; no peer-create call was found in those callbacks.
- Conversely, monitor vdev deletion routes through `wma_vdev_self_peer_delete()`, because the same `wma_vdev_uses_self_peer()` predicate is true for monitor. That path calls `wma_self_peer_remove()`, which calls `wma_remove_peer()` using the monitor vdev's self MAC before completing vdev detach.

This is an important lifecycle asymmetry: the WMA teardown path treats a monitor vdev as having a self-peer, while the visible monitor MLME start/up callbacks do not create one. It may be created by a caller outside the paths inspected or by a target-specific mechanism, so do not conclude that runtime monitor mode definitely lacks the peer. However, the helper's existence alone is not evidence that it is called. An explicit call inserted at an arbitrary point would be unsafe: it must be sequenced after host/WMA vdev attachment, before any management TX that needs the peer, and coordinated with peer deletion, error rollback, and restart behavior.

**Current blocker:** find the actual call site (if any) for `mlme_vdev_self_peer_create()` or `wma_vdev_self_peer_create()` in the complete source/build path, and establish the runtime monitor peer lifecycle. Until then, do not route injection through MGMT_TXRX and do not add an ad hoc self-peer creation call.

No kernel source files have been changed.

### Stage 1 follow-up — monitor self-peer creation/removal asymmetry

The monitor lifecycle was traced through the actual operation table and WMA detach path:

- `mlme_register_vdev_mgr_ops()` assigns `mon_mlme_ops` for `QDF_MONITOR_MODE`. The monitor operation table registers start/restart, start-continue, up, disconnect-peers, stop, down, and extended-start-response handlers. It does not register a self-peer-create operation.
- `mlme_vdev_self_peer_create()` is a wrapper around `wma_vdev_self_peer_create()`. In the inspected qcacld C source set (30 files covering MLME, WMA, monitor, vdev, peer and HDD paths), the only references found are the wrapper definition and the WMA implementation; no call site was found. This scoped search is not a claim that every C file in the repository was exhaustively searched.
- `wma_vdev_self_peer_create()` would create a self peer for monitor type: it calls `wma_create_peer()` with the vdev MAC. `wma_create_peer()` increments WMA's peer count, creates an object-manager peer, attaches the CDP peer, then submits the firmware peer-create command.
- The inverse path is explicit: `wma_vdev_uses_self_peer()` returns true for `WMI_VDEV_TYPE_MONITOR`; `wma_vdev_detach()` therefore enters `wma_vdev_self_peer_delete()` for a monitor vdev. That calls `wma_self_peer_remove()`, which calls `wma_remove_peer()`.
- `wma_remove_peer()` rejects a zero peer count by triggering driver recovery, and rejects a peer address not found in WMA's object-manager peer lookup. Thus the monitor detach path expects a self peer to exist; it is not merely optional bookkeeping.

**Finding:** the source has an explicit monitor self-peer creation helper and an explicit monitor self-peer deletion expectation, but the monitor MLME operation table and the inspected start/create paths do not show where creation is invoked. This is a lifecycle asymmetry and a concrete blocker for routing injection through MGMT_TXRX until the actual monitor peer creation path is found or corrected with a reviewed lifecycle design.

Do not paper over this with a fabricated peer, a helper-vdev shortcut, or an untracked object-manager object. Any correction must ensure host object-manager, CDP and firmware peer state are created and removed as one lifecycle, with error unwind and teardown ordering.

No kernel source files have been changed.

### Stage 1 follow-up — HDD monitor interface path checked

The HDD entry path was checked as a possible indirect self-peer creation route:

- The global-monitor startup helper obtains a monitor MAC and calls `hdd_open_adapter_no_trans(..., QDF_MONITOR_MODE, ...)`; it does not explicitly create a peer.
- The packet-capture `add_virtual_intf` monitor path checks concurrency, opens a `QDF_MONITOR_MODE` adapter, and returns it. No peer creation is performed in that path.
- The monitor channel-setting path validates the channel, updates hardware mode if required, then sends `sme_roam_channel_change_req()` and waits for the monitor-vdev-up event. It does not explicitly create a self peer.
- The monitor MLME start callback remains `lim_mon_mlme_vdev_start_send()`; the monitor MLME ops table has no peer-create callback.

This closes the most obvious HDD-level alternatives for the missing creation call. It still does not rule out a less direct legacy/firmware path outside the inspected call chain. The source evidence now shows a consistent gap across HDD open/channel setup, monitor MLME start operations, and the WMA self-peer helper's call sites examined.

The detach-side expectation remains important: WMA classifies monitor vdevs as self-peer users and calls `wma_remove_peer()` on detach. That removal expects a corresponding peer count and object-manager peer; otherwise it returns an error and may trigger recovery.

No kernel source files have been changed.


### Stage 1 follow-up — WMA post-vdev-create path does not close the peer gap

The WMA create/setup helpers were checked directly:

- `wma_post_vdev_create_setup()` records the WMA vdev reference, marks the interface active, copies the vdev type/subtype, and applies per-vdev configuration. Its complete body contains no call to `wma_vdev_self_peer_create()` and no direct `wma_create_peer()` call.
- `wma_vdev_self_peer_create()` remains a separate helper. The MLME wrapper `mlme_vdev_self_peer_create()` simply forwards to it; the monitor operation table inspected earlier does not wire that wrapper into monitor start/up.
- The generic WMA pre-vdev-start helper `wma_pre_vdev_start_setup()` does create a peer, but it is driven by the BSS-start path and derives the peer MAC from the BSS parameters. The monitor start path inspected earlier is a different channel-switch flow and does not call this helper.
- The normal vdev create setup and monitor start paths therefore do not provide evidence of monitor self-peer creation. The teardown path still classifies monitor vdevs as self-peer users and attempts to remove that peer.

**Updated conclusion:** we have now ruled out the obvious WMA post-create setup and normal BSS pre-start helpers as the missing monitor peer-creation step. The call site remains unidentified in the inspected source paths. This is enough to keep MGMT_TXRX integration blocked; it is not enough to assert that every possible indirect or target-specific creation path in the entire repository has been excluded.

Next source milestone is to inspect the remaining generic vdev lifecycle registration/callback chain and verify whether any external target-interface callback invokes the self-peer helper. If no such path exists, the rework must design and test a complete monitor peer lifecycle before any management-frame injection work proceeds.

No kernel source files have been changed.


### Stage 1 follow-up — generic target-interface vdev create chain checked

The generic MLME-to-target create path was traced to determine whether peer creation is hidden inside the vdev-create callback:

- The legacy MLME create handler maps the opmode to WMI vdev type/subtype, then calls `vdev_mgr_create_send()`.
- `vdev_mgr_create_send()` builds vdev-create parameters and dispatches through `tgt_vdev_mgr_create_send()`.
- The target-interface dispatcher calls the registered `vdev_create_send` operation.
- The registered target implementation `target_if_vdev_mgr_create_send()` sends the WMI vdev-create command and initializes the vdev response timer. It does not call either self-peer helper or `wma_create_peer()`.
- After the target callback returns, the generic dispatcher attaches the CDP vdev. That is a datapath vdev attach, not a peer creation.
- The inspected target-interface RX handlers dispatch start, stop, delete and peer-delete-all responses. No vdev-create response callback in this chain invokes self-peer creation.
- The monitor MLME operation table still has no self-peer-create callback, and the WMA post-create setup helper still contains no peer creation.

**Milestone conclusion:** the generic create chain we inspected creates the firmware vdev and attaches the datapath vdev, but does not establish the monitor self-peer. No indirect self-peer creation is visible in this create/response chain. Together with the HDD, monitor MLME and WMA setup findings, this makes the peer lifecycle gap a strong source-level blocker, although a complete repository-wide cross-reference scan has not yet been proven.

The safe next step is not to insert a peer-create call blindly. We need to identify the intended lifecycle owner and verify how the current firmware/driver handles monitor self-peers at runtime. Any proposed fix must pair object-manager, CDP and firmware peer state, handle create failure and restart, and preserve the existing delete semantics.

No kernel source files have been changed.



### Stage 1 follow-up — full WMA source-directory cross-reference completed

The WMA source directory was enumerated from the checked-in repository tree and its C implementation files were checked for the monitor self-peer creation symbols and the lower-level peer creation calls. The cross-reference confirms:

- The only implementation of `wma_vdev_self_peer_create()` remains in `core/wma/src/wma_dev_if.c`.
- The only wrapper implementation of `mlme_vdev_self_peer_create()` remains in `components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c`.
- No additional call to either self-peer helper was found in the other WMA C implementation files.
- Other `wma_create_peer()` hits in WMA are associated with BSS setup or NAN datapath peer setup, not the monitor-vdev start path.
- Other `wma_remove_peer()` hits are associated with TDLS, NAN, and BSS teardown. They do not supply a monitor self-peer creation path.
- The `WLAN_PEER_SELF` use found in WMA management processing is a guard that rejects a self peer for VHT peer-opmode updates; it is not a creation path.

This closes the WMA-directory portion of the source cross-reference. It does not prove that no caller exists elsewhere in the full kernel tree: GitHub's code-search endpoint returned no indexed matches and therefore cannot be treated as a complete repository-wide negative search. The inspected HDD monitor-open, MLME monitor operation, generic vdev-create, WMA post-create, and complete WMA source-directory paths still show no monitor self-peer creation call.

**Milestone decision:** the monitor self-peer lifecycle remains unresolved and MGMT_TXRX-based injection remains blocked. We should not insert a call to `wma_vdev_self_peer_create()` without identifying the intended lifecycle owner and proving matching teardown/error rollback. The next evidence needed is either (a) an authoritative upstream Qualcomm source revision showing the intended monitor self-peer lifecycle, or (b) a runtime observation from this exact kernel that confirms the monitor self-peer is created and remains present until monitor teardown. A runtime test must be designed as read-only first; no peer-create/delete WMI commands or injection should be sent as a diagnostic.

No kernel source files have been changed.

## Stage 1 follow-up — legacy monitor self-peer path found; modern callback still unresolved

An upstream Qualcomm QCACLD-3.0 legacy implementation was located in the Android kernel/msm tree (Qualcomm-era wahoo branch). Its wma_vdev_attach() explicitly calls wma_create_peer() when the vdev type is WMI_VDEV_TYPE_MONITOR; the HDD monitor RX setup comment independently states that the peer is created by wma_vdev_attach() -> wma_create_peer(). This explains the historical monitor self-peer lifecycle and corrects the earlier assumption that monitor peers were never created in QCACLD.

This legacy path is not directly portable to the current surya source. The current rework-base source has moved to the object-manager/MLME vdev-manager architecture:
- wma_vdev_self_peer_create() exists in core/wma/src/wma_dev_if.c and calls wma_create_peer() when wma_vdev_uses_self_peer() matches (monitor included).
- mlme_vdev_self_peer_create() exists as a wrapper in components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c.
- The monitor MLME operation table inspected in that file does not register a self-peer-create callback, and the wrapper is not called from the inspected vdev-create, post-create, monitor-start, or HDD monitor-open paths.
- The current HDD monitor RX code still contains the legacy comment referring to wma_vdev_attach(), although that legacy attach function is not present in the current WMA implementation. The comment therefore cannot establish that the current peer lifecycle is wired.

Conclusion: the upstream historical design confirms that a monitor self peer is intentional and required, but does not yet identify the modern callback invocation path in this exact source tree. The MGMT_TXRX route remains blocked until that modern call path is located or verified by safe read-only runtime evidence. Do not manually invoke peer creation, issue WMI peer commands, or add a speculative callback.

Evidence:
- Legacy Qualcomm monitor peer creation in wma_vdev_attach(): Android kernel/msm QCACLD-3.0 wma_dev_if.c, around the monitor-type conditional and wma_create_peer() call.
- Legacy HDD monitor comment: Android kernel/msm QCACLD-3.0 wlan_hdd_tx_rx.c, hdd_set_mon_rx_cb().
- Current source references: core/wma/src/wma_dev_if.c (wma_vdev_self_peer_create()); components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c (mlme_vdev_self_peer_create() and mon_mlme_ops); core/hdd/src/wlan_hdd_tx_rx.c (hdd_set_mon_rx_cb()).

## Stage 1 follow-up — exhaustive QCACLD subtree cross-reference

The entire QCACLD-3.0 components subtree was enumerated from its Git tree (453 entries; recursive tree response reported truncated=false). The only QCACLD source definition of mlme_vdev_self_peer_create() is in components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c; its header contains only the declaration. The implementation forwards to wma_vdev_self_peer_create(). Within that implementation file, the monitor operation table (mon_mlme_ops) has start/restart/up/disconnect/stop/down and response callbacks, but no self-peer-create callback. The ext-ops table registers create, destroy, post-create and delete-response hooks; the post-create hook is a no-op returning success.

The full QCACLD components subtree contains no separate vdev-manager implementation source that calls the wrapper. Additional WMA and HDD source-directory scans found no call site; the current HDD monitor setup retains only the stale legacy comment that says the peer is created by wma_vdev_attach(). The old wma_vdev_attach() implementation is absent from the current WMA source directory.

This is stronger than the earlier scoped search: no invocation of the self-peer wrapper was identified anywhere in the QCACLD-3.0 components subtree or in the inspected WMA/HDD C sources. It is still not proof about code outside this subtree or indirect/generated dispatch outside the inspected source, but it means we cannot safely assume the modern monitor self-peer is created by the visible QCACLD lifecycle. The declared wrapper appears orphaned in this source set unless an external caller exists.

Decision remains unchanged: do not wire the wrapper speculatively, do not call WMA peer creation manually, and do not route injection through MGMT_TXRX until the intended caller or an authoritative lifecycle contract is established. Next evidence target is the exact vendor integration layer outside QCACLD (if any) or a read-only runtime observation of the monitor vdev's object-manager/CDP peer lifecycle. Device debugfs is unavailable on the current running kernel, so no further debugfs attempts are planned.

## Stage 1 follow-up — host-common vdev-manager integration traced

The investigation moved outside QCACLD into qca-wifi-host-cmn, which owns the object-manager vdev lifecycle. Its recursive Git tree was enumerated (356 entries, truncated=false). The relevant creation sequence in umac/mlme/mlme_objmgr/dispatcher/src/wlan_vdev_mlme_main.c is:
1. Allocate the vdev MLME component object.
2. Call pdev_mlme->mlme_register_ops(vdev_mlme) to select/register the per-mode MLME operation callbacks.
3. Create the MLME state machine.
4. Call mlme_vdev_ops_ext_hdl_create(vdev_mlme) for the QCACLD legacy extension create hook.
5. Attach the MLME component object to the object-manager vdev.
6. Call mlme_vdev_ops_ext_hdl_post_create(vdev_mlme).

The corresponding QCACLD extension registration is in components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c. Its ext_ops table binds the post-create hook to vdevmgr_mlme_ext_post_hdl_create(), whose complete implementation simply returns QDF_STATUS_SUCCESS. It does not call mlme_vdev_self_peer_create(). The monitor mode callback table likewise contains no self-peer creation callback. The host-common vdev_mgr_create_send() path only builds vdev_create_params and forwards to tgt_vdev_mgr_create_send(); no self-peer creation appears in that function.

This establishes that the generic object-manager vdev create/post-create sequence inspected does not implicitly create the monitor self peer through the QCACLD extension hooks. The registered per-mode operation table is also not supplying it for monitor mode. The exported/declared-looking mlme_vdev_self_peer_create() wrapper remains without an identified caller in the QCACLD source set.

Scope caveat: this investigation traced the host-common MLME/object-manager vdev creation path and its QCACLD extension hooks. It did not prove the absence of a call in every unrelated kernel subsystem or out-of-tree integration object. Repository-wide GitHub code search is not reliable enough here to establish a negative result. No speculative change is justified.

Decision: monitor self-peer creation remains unresolved in the exact surya source integration. Keep MGMT_TXRX injection blocked; do not add a call in post-create or monitor start without an authoritative matching-version reference and teardown proof. The next useful step is to inspect the precise legacy monitor adapter setup and the WMA detach/peer-delete expectations together, then compare a same-generation Qualcomm/QCA host-common + QCACLD source tree for the intended integration point.


## Stage 1 follow-up — SM7150 comparison tree checked; no independent lifecycle fix found

A related Xiaomi SM7150 kernel tree was checked as a comparison source: `hiratazx/android_kernel_xiaomi_sm7150`, branch `hos-ksu-rev2`. The corresponding crDroid Motorola SM7150 tree (`crdroidandroid/android_kernel_motorola_sm7150`, branch `14.0`) returned the same two relevant Git blob IDs as that Xiaomi tree:

- `components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c`: `a40ca88ffcc91a6fac329e1ee978a399acabb3c5`
- `core/wma/src/wma_dev_if.c`: `0e9a8cfd8c9332cd96952f3e63f90255dcb5a316`

The first file contains the same `mlme_vdev_self_peer_create()` wrapper and the same `vdevmgr_mlme_ext_post_hdl_create()` no-op. Its complete contents show no other self-peer reference beyond the wrapper and its call to WMA. The second file contains the same WMA self-peer creation implementation and monitor self-peer deletion path. The related tree's inspected generic MLME and HDD files did not reveal a separate creation call.

**Interpretation:** this comparison does not provide an independent confirmation that monitor self-peer creation works. The identical blob IDs show that the relevant QCACLD files are literally shared/copied between these trees; repeating the same missing call in a derivative tree is not independent evidence and cannot establish the intended Qualcomm lifecycle. The firmware build string on the user's device identifies a 2023 WLAN.HL.3.2.2 image, but the comparison tree has not been proven to be the matching vendor source release. It must not be treated as authoritative for the device.

**Decision unchanged:** the modern monitor self-peer creation caller remains unidentified. Do not add a speculative call, do not assume the peer exists, and keep MGMT_TXRX-based injection blocked until the exact integration point or a safe read-only runtime proof is found. No kernel source files or device settings have been changed.


## Stage 1 follow-up — cfg80211 management-TX callback cross-check

The standard cfg80211 operations table in `core/hdd/src/wlan_hdd_cfg80211.c` registers `.mgmt_tx = wlan_hdd_mgmt_tx` and `.mgmt_tx_cancel_wait = wlan_hdd_cfg80211_mgmt_tx_cancel_wait`. However, the implementation of `wlan_hdd_mgmt_tx()` was not located in the complete contents of that file, `wlan_hdd_main.c`, `wlan_hdd_softap_tx_rx.c`, `wlan_hdd_tx_rx.c`, or the inspected HDD public headers (`wlan_hdd_cfg80211.h` in src, `wlan_hdd_main.h`, and `wlan_hdd_includes.h`). Repository code search also returned no indexed match, so this is an unresolved symbol-location question, not proof that the function is absent from the whole build (generated, conditionally included, or out-of-tree sources have not been excluded).

The registered cfg80211 callback is not itself an alternate injection API. Even if its implementation is found, its normal management-frame path must be followed through the MGMT_TXRX descriptor allocator and peer reference requirements. The MGMT_TXRX send operation obtains a host object-manager peer and retains a peer reference for completion; the WMA send callback merely places the descriptor ID into the firmware command and submits it. It does not synthesize a peer or provide a different completion ownership model. Therefore the callback registration does not resolve the monitor self-peer lifecycle blocker or justify reusing the candidate's helper-vdev design.

**Next source task:** locate the exact definition of `wlan_hdd_mgmt_tx()` through the source build's object list / all translation-unit references, then audit its monitor-mode eligibility, peer lookup, descriptor ownership, cancellation, and completion behavior. No source or device changes were made.


## Stage 1 follow-up — cfg80211 management-TX route resolved to MGMT_TXRX

The missing callback path is now located in the current source tree:

1. `core/hdd/src/wlan_hdd_p2p.c:wlan_hdd_mgmt_tx()` validates the vdev/context and calls `wlan_cfg80211_mgmt_tx(adapter->vdev, ...)` for the normal path. Authentication frames in STA/SAP mode use a separate SME call.
2. `os_if/p2p/src/wlan_cfg80211_p2p.c:wlan_cfg80211_mgmt_tx()` packages the request as `struct p2p_mgmt_tx` and calls `ucfg_p2p_mgmt_tx()`.
3. `components/p2p/dispatcher/src/wlan_p2p_ucfg_api.c:ucfg_p2p_mgmt_tx()` allocates/copies the TX context and dispatches the request into P2P core.
4. `components/p2p/core/src/wlan_p2p_off_chan_tx.c:p2p_process_mgmt_tx()` validates the vdev/frame and calls `p2p_execute_tx_action_frame()`.
5. `p2p_execute_tx_action_frame()` builds the nbuf and calls `p2p_mgmt_tx()`.
6. `p2p_mgmt_tx()` looks up an object-manager peer using frame address 1, then address 2 (with a special local-vdev-MAC fallback only for random-MAC TX). If no peer is found, it returns `QDF_STATUS_E_INVAL`. If found, it calls `wlan_mgmt_txrx_mgmt_frame_tx(peer, ...)` and uses the normal MGMT_TXRX completion callbacks.

The standard cfg80211 path therefore **does not bypass MGMT_TXRX or the host-peer requirement**. Its generic vdev-mode check does not explicitly reject monitor mode, but the actual TX submission still requires an existing peer matching address 1 or address 2. A typical monitor injection frame with a broadcast/unknown receiver and the monitor interface's own source address will not satisfy that lookup if the monitor self peer is absent. The random-MAC fallback does not solve this generally: it is conditional on `rand_mac_tx` and still looks up the vdev MAC as a peer.

An additional observation: `p2p_execute_tx_action_frame()` calls `p2p_populate_mac_header()` without checking its returned status, although the subsequent `p2p_mgmt_tx()` performs its own peer lookup and fails if no peer exists. This is not a fix or an acceptable way to handle the missing peer.

**Decision:** the standard cfg80211 route confirms the same underlying MGMT_TXRX peer dependency. It is useful as a reference for the supported management-TX ownership/completion model, but it is not a generic monitor-mode raw-injection route. Do not add a fabricated broadcast peer or synthesize an object-manager peer without firmware/target lifecycle evidence. Keep the monitor self-peer and completion issue as a hard blocker for this injection design.

Sources inspected in the surya tree: `core/hdd/src/wlan_hdd_p2p.c`, `os_if/p2p/src/wlan_cfg80211_p2p.c`, `components/p2p/dispatcher/src/wlan_p2p_ucfg_api.c`, and `components/p2p/core/src/wlan_p2p_off_chan_tx.c`. No kernel source or device settings were changed.


## Stage 1 follow-up — direct WMI management TX is not an independent completion path

Traced the registered WMA send operation into the actual WMI implementation:

- `core/wma/src/wma_main.c:wma_register_tx_ops_handler()` registers `wma_mgmt_unified_cmd_send` as MGMT_TXRX's `mgmt_tx_send` operation and `wma_mgmt_nbuf_unmap_cb` as its drain/unmap operation.
- `core/wma/src/wma_mgmt.c:wma_mgmt_unified_cmd_send()` copies the MGMT_TXRX-provided `desc_id` into `wmi_mgmt_params`, then calls `wmi_mgmt_unified_cmd_send()` when the firmware service `wmi_service_mgmt_tx_wmi` is enabled. Otherwise it sends through `cdp_mgmt_send_ext()`, placing the same descriptor ID in the nbuf control block.
- `qca-wifi-host-cmn/wmi/src/wmi_unified_tlv.c:send_mgmt_cmd_tlv()` encodes that descriptor ID into `WMI_MGMT_TX_SEND_CMDID`. In the non-HL path it DMA-maps the original nbuf and passes its physical address; this is not a copy-only command path.
- Firmware completion arrives as `WMI_MGMT_TX_COMPLETION_EVENTID` (or the bundled completion event). `core/wma/src/wma_mgmt.c:wma_process_mgmt_tx_completion()` retrieves the buffer through `mgmt_txrx_get_nbuf(pdev, desc_id)`, unmaps it, and invokes `mgmt_txrx_tx_completion_handler()`. The bundled handler repeats this per descriptor ID.

This closes the direct-WMI question: **calling the WMI send command directly does not provide a separate descriptor namespace, ownership model, or completion callback.** It still requires the MGMT_TXRX descriptor lifecycle (and, on the normal path, its peer reference/callback ownership). Bypassing MGMT_TXRX while reusing its descriptor IDs would make the completion handler consume state it does not own; inventing separate IDs would leave the existing WMA completion handler unable to route them safely without a deliberately designed second completion dispatcher and proven firmware semantics.

The alternative CDP/HTT branch also retains the descriptor ID in the nbuf control block, so it is not an independent escape hatch.

**Decision:** no direct-WMI injection shortcut. The only defensible routes remain (a) establish a legitimate monitor peer and use the existing MGMT_TXRX lifecycle if the target firmware supports it, or (b) design a separate end-to-end transport/completion path backed by target-specific firmware documentation and verified hardware behavior. The candidate patch's hidden helper-vdev plus timeout reaper does neither. No source or device settings changed.


## Stage 1 follow-up — monitor peer lifecycle and creation invariants

A focused re-check of the monitor MLME operations and WMA peer primitives confirms the following:

- The monitor MLME callbacks for start/restart, start-continue, up, stop, down, and disconnect only forward to the existing monitor handlers or advance the state machine. None invokes `mlme_vdev_self_peer_create()`.
- The monitor operation table contains no self-peer-create callback. The QCACLD vdev extension post-create callback (`vdevmgr_mlme_ext_post_hdl_create()`) currently returns success without doing anything.
- `mlme_vdev_self_peer_create()` is only a wrapper around `wma_vdev_self_peer_create()`. A scan of the WMA source translation units found no call to either helper outside their definitions/wrapper. This is a scoped source scan, not proof that no indirect/out-of-tree caller exists anywhere in the complete build.
- `wma_vdev_detach()` calls `wma_vdev_self_peer_delete()` for monitor vdevs because `wma_vdev_uses_self_peer()` returns true for `WMI_VDEV_TYPE_MONITOR`. `wma_self_peer_remove()` calls `wma_remove_peer()`.
- `wma_remove_peer()` rejects a zero peer count and triggers driver recovery; it also requires an object-manager peer mapped to the same vdev. Therefore the monitor detach path has a hard expectation that the self peer exists.
- `wma_create_peer()` is not a lightweight host-only registration: it increments peer accounting, rejects zero and group/multicast MAC addresses, rejects duplicate peer MACs on other vdevs, creates the object-manager peer and CDP peer, and sends a WMI peer-create command. This means a fabricated broadcast peer is explicitly invalid and a real self peer needs a valid unique unicast MAC plus correct firmware lifecycle.

**Current conclusion:** source inspected still shows an asymmetry: monitor detach requires a self peer, while the visible monitor MLME create/start callbacks do not create it and the generic post-create hook is a no-op. The helper exists but is not wired in the scanned WMA/monitor paths. This may indicate a lifecycle defect or a creation call in a source/build layer not yet located. Do not add a speculative call until vdev-create ordering, firmware response handling, peer-unmap behavior, and error rollback are verified.

No kernel source or device settings changed.

## Stage 1 follow-up — expanded QCACLD tree and build-registration check

Expanded the source-layout check beyond the previously inspected monitor/WMA files:

- Enumerated the complete drivers/staging/qcacld-3.0/components subtree from the repository Git tree: 453 entries, 308 C/header files; the subtree response was not truncated.
- Confirmed the relevant MLME wrapper translation unit is included by Kbuild as components/mlme/core/src/wlan_mlme_vdev_mgr_interface.o.
- Confirmed the WMA implementation translation unit is included by Kbuild as core/wma/src/wma_dev_if.o.
- Re-fetched the exact source files from the repository's current default branch. wma_dev_if.c contains the monitor self-peer creation implementation at approximately line 2482, while wlan_mlme_vdev_mgr_interface.c contains the wrapper at approximately line 1311. The WMA source contains other wma_create_peer() call sites for non-monitor peer workflows, but the monitor self-peer helper still has no caller in the previously audited monitor lifecycle files.
- GitHub code search returned no indexed matches for either exact helper name. This is not treated as proof of absence: the search index may be incomplete, and its repository search scope is the default branch.

**Updated interpretation:** the helper and wrapper are part of the compiled driver source; this is not simply dead code excluded from Kbuild. However, the available evidence still does not identify a caller in the monitor vdev create/start path. The expanded components tree is now enumerated, but the entire QCACLD repository subtree has not been text-scanned file-by-file; therefore the finding remains a strong scoped anomaly, not a proven whole-repository absence.

**Next source task:** inspect the monitor-vdev attach/detach ordering and the actual peer-add/delete response/error paths around wma_vdev_self_peer_create() and wma_vdev_self_peer_delete(). Determine whether a safe creation hook can be wired before monitor start and whether failure can be rolled back without peer-count underflow, firmware desynchronization, or recovery. Do not add the hook until those ordering requirements are demonstrated.

No kernel source or device settings changed.

## Stage 1 follow-up — peer-create ordering, rollback, and detach sequencing

Inspected the actual WMA peer primitives and monitor-vdev detach sequence in the current source:

- wma_vdev_self_peer_create() passes the vdev's own MAC to wma_create_peer() for monitor vdevs. It returns the result of that send path; it does not wait for an explicit peer-create response before returning.
- wma_create_peer() increments the per-vdev peer_count first, validates the address and resource limits, creates the object-manager peer, attaches the CDP peer, sends WMI_PEER_CREATE, then calls cdp_peer_setup(). Most early failure paths decrement peer_count; WMI send failure attempts CDP/objmgr rollback before decrementing.
- The peer object is deliberately created before the firmware command to avoid an HTT peer-map event arriving before the host data-path peer exists. This ordering is important: a speculative self-peer hook must not reorder object-manager, CDP, and firmware creation.
- wma_create_peer() has a post-send error path if cdp_get_vdev_mac_addr() returns NULL that exits without the common err label; that path does not decrement peer_count or unwind the just-created peer. It appears unlikely for a valid vdev, but it is a real failure-path weakness to account for before reusing this helper in a new lifecycle hook.
- The WMA event registration inspected includes peer-delete response handling. No synchronous peer-create acknowledgement is part of wma_vdev_self_peer_create()'s return contract. Therefore a caller cannot equate its success return with confirmed firmware peer-map readiness.
- On detach, WMA's self-peer deletion path calls wma_remove_peer() before it proceeds to vdev deletion. With synchronous-delete firmware service enabled, it waits through the existing delete-response request machinery before completing vdev detach; otherwise it follows the asynchronous peer-delete/unmap path.
- If self-peer removal fails, WMA attempts its vdev-detach fallback; failure of that fallback triggers driver recovery. A missing peer is therefore not a benign cleanup condition.

**Decision:** do not wire the existing helper into monitor post-create or monitor start yet. Although the helper gives a plausible object-manager/CDP/WMI creation sequence, it lacks a peer-ready completion contract, and its failure cleanup is not uniformly complete. A safe repair needs a defined peer-map/readiness signal, a rollback-safe create transaction, and a matching delete/quiesce path that cannot race monitor start or teardown. Until those are demonstrated for the actual SM7150 firmware, monitor self-peer lifecycle remains a blocker.

No kernel source or device settings changed.
## Stage 1 follow-up — firmware peer readiness and unmap confirmation

Checked WMA event registration and peer lifecycle response handling:

- wma_main.c registers wmi_peer_delete_response_event_id to wma_peer_delete_handler(). The handler processes the delete response against an outstanding WMA request; this is an explicit delete-side response path.
- The same WMA event-registration section contains no peer-create response registration. The inspected WMA peer-create path sends WMI_PEER_CREATE and returns after command submission; no matching WMA peer-create response handler was found in the WMA source files inspected.
- The source does expose peer-unmap confirmation support: wma_peer_unmap_conf_cb() sends WMI peer-unmap confirmation and can defer the command to the MC thread when WMI is busy. This is a data-path unmap handshake used during peer deletion; it is not evidence that a newly created peer is ready for management TX.
- WMA's peer-delete path can use peer-unmap confirmation and synchronous delete support, but that only helps teardown after the peer exists. It does not supply the missing create-ready acknowledgement.
- Repository-wide GitHub code search for likely peer-map/create handler symbols returned no indexed hits and reported incomplete results. The top-level recursive Git tree is truncated; therefore I cannot claim an exhaustive source scan of the whole repository or identify the exact datapath peer-map handler from this search.

**Updated conclusion:** there is no demonstrated WMA create-ready response contract for the monitor self-peer helper. A datapath peer-map event may establish host-side peer mapping, but it has not yet been traced to a monitor-vdev readiness signal in this source revision. Peer-unmap confirmation is a delete-side mechanism and cannot be repurposed as create readiness.

**Next step:** trace the target datapath's peer-map event registration/dispatch and verify whether the peer ID/MAC/vdev tuple is exposed to a synchronization primitive usable by WMA/MLME. If the event is only internal datapath state with no safe waiter or callback ordering, the proposed self-peer lifecycle repair remains unproven and injection stays blocked.

No kernel source or device settings changed.
## Stage 1 follow-up — HTT peer-map readiness signal traced

Traced the firmware-to-datapath peer-map path in qca-wifi-host-cmn:

- `dp_htt.c` dispatches `HTT_T2H_MSG_TYPE_PEER_MAP` and `PEER_MAP_V2` to `dp_rx_peer_map_handler()`; corresponding unmap messages dispatch to `dp_rx_peer_unmap_handler()`.
- `dp_rx_peer_map_handler()` associates the firmware peer ID and hardware AST index with the existing datapath peer. For directly associated peers, the source explicitly says control-plane and firmware are responsible for successful peer creation; an invalid hardware peer ID is treated as an assertion-level inconsistency.
- `dp_peer_map_ast()` updates the AST entry's hardware index and marks it active/mapped. It can then invoke the optional `ol_ops->peer_map_event` callback, but only when an AST entry exists (or the vdev is proxy-STA). The callback is invoked while `ast_lock` is held.
- The `ol_if_ops` interface declares both `peer_map_event` and `peer_unmap_event`. The WMA source files inspected do not register a peer-create completion handler, and no route from this datapath callback to `wma_vdev_self_peer_create()` or monitor-vdev start was identified.
- The inverse peer-unmap path clears the peer-ID mapping and invokes optional `ol_ops->peer_unmap_event`, then drops the datapath peer reference. This is a datapath lifecycle notification, not by itself proof that all firmware DMA/management-TX activity has drained.
- `wma_create_peer()` creates the object-manager and CDP peer before sending WMI_PEER_CREATE specifically to avoid the HTT map event arriving before the host datapath peer exists. This confirms that HTT peer-map is the later mapping notification, but does not make the WMA helper's immediate return a peer-ready signal.

**Updated conclusion:** an HTT peer-map event is a plausible firmware-to-host peer-mapping milestone, but the current evidence does not establish a safe, monitor-specific completion callback available to the monitor lifecycle. The callback is optional, may be conditional on AST state, and is called under the datapath AST spinlock; it must not be repurposed to sleep, wait, or directly run monitor lifecycle operations. A future design would need a minimal atomic notification into a separately synchronized state machine, plus explicit timeout and rollback behavior. It must also prove that this firmware actually emits the expected peer-map event for a monitor self-peer.

**Decision remains unchanged:** no monitor self-peer hook or injection transport should be added yet. Continue by locating the concrete `ol_if_ops` callback registration/implementation and checking whether a monitor self-peer gets the required AST entry and map notification in this firmware/driver combination.

No kernel source or device settings changed.
## Stage 1 follow-up — firmware peer-map readiness signal

Traced the data-path peer-map and peer-unmap handling:

- WMA creates the object-manager peer, attaches the CDP peer, then sends WMI_PEER_CREATE. The source comment explicitly explains this order: it prevents an HTT peer-map event arriving before the data-path peer exists.
- Firmware peer-map notifications arrive through HTT (`HTT_T2H_MSG_TYPE_PEER_MAP`) and are dispatched to `ol_rx_peer_map_handler()` in `htt_t2h.c`.
- The non-HL `ol_rx_peer_map_handler()` calls `ol_txrx_peer_find_add_id()`. That function finds the peer by MAC, inserts the firmware peer ID into the peer-ID map, increments map references, and clears `peer->fw_create_pending` when it is set.
- The HL path performs the same peer-map insertion and clears `fw_create_pending`; its `tx_ready` handling is separate. This is evidence that peer-map arrival is a real host data-path readiness transition, not merely the WMI command-send return.
- Peer-unmap is separately dispatched to `ol_rx_peer_unmap_handler()`, which removes firmware peer-ID mappings and releases the map reference. Optional peer-unmap confirmation support sends a confirmation only after the configured unmap count is reached.
- The WMA `wmi_peer_assoc_conf_event_id` handler is an association-confirmation event, not a general peer-create/map acknowledgement. It must not be substituted as the monitor self-peer readiness signal.

**What this establishes:** there is a concrete firmware-originated signal that the peer has been mapped into the host data path: HTT peer-map. However, the current inspected path only updates internal CDP peer state and clears `fw_create_pending`; it does not expose a dedicated monitor self-peer-ready callback to MLME/HDD. Nor does map arrival by itself prove every firmware TX condition is satisfied.

**Design constraint:** a safe monitor lifecycle repair would need a bounded wait/notification tied to the exact vdev ID and self MAC, cancellation on peer-unmap/vdev teardown, and error handling for timeout or map rejection. It must not poll or infer readiness from a successful WMI send. No such monitor-specific waiter is currently established in the inspected source, so do not add a speculative hook yet.

No kernel source or device settings changed.
## Stage 1 follow-up — firmware peer-map/unmap event semantics

Traced the datapath peer-map handlers and WMA peer response handlers:

- WMA registers WMI_PEER_ASSOC_CONF_EVENTID to wma_peer_assoc_conf_handler() and WMI_PEER_DELETE_RESP_EVENTID to wma_peer_delete_handler(). The association-confirm handler only completes outstanding WMA_ADD_STA_REQ or WMA_ADD_BSS_REQ transactions; it is not a generic notification for every WMI_PEER_CREATE.
- wma_vdev_self_peer_create() uses the generic wma_create_peer() path, which submits WMI_PEER_CREATE but does not create a WMA target request waiting for PEER_ASSOC_CONF. Thus the existing association-confirm handler is not a readiness completion for this self-peer helper.
- The firmware peer-map event enters dp_rx_peer_map_handler(). For a directly associated peer, DP looks up/creates the DP peer-ID association using the already-created peer object, associates firmware peer ID and AST state, and then continues AST mapping. The source comment explicitly places responsibility for successful directly-associated peer creation on control plane and firmware; DP expects the peer to exist.
- The peer-unmap event removes the peer-ID mapping, resets flow-queue mapping, calls the registered datapath unmap callback, and drops the DP peer reference. It is a teardown/data-path synchronization event, not a WMA peer-create acknowledgement.
- The peer-map handler has no generic WMA callback or success result returned to the caller of wma_vdev_self_peer_create(). A possible readiness design would need an explicit correlation mechanism for the target vdev ID and self MAC, and must signal only after DP has successfully associated the peer map. That mechanism does not currently exist in the inspected helper path.

**Conclusion:** firmware peer-map is the relevant indication that the datapath has learned the firmware peer ID, but the current WMA self-peer create path does not wait for or expose it. Peer-association confirmation cannot be repurposed as a generic substitute. A monitor self-peer readiness hook would require deliberate cross-layer event correlation and timeout/rollback handling; this is still a non-trivial lifecycle change, not a safe one-line callback registration.

No kernel source or device settings changed.
## Stage 1 follow-up — firmware peer-map/unmap readiness semantics

Traced the target peer-map event into the host data path:

- In the legacy OL_TXRX path, `ol_rx_peer_map_handler()` calls `ol_txrx_peer_find_add_id()`. That routine finds the already-created host peer by MAC, inserts the firmware peer ID into the peer-ID map, and clears `peer->fw_create_pending` under the peer-map lock.
- In the newer DP path, `dp_rx_peer_map_handler()` resolves the firmware peer ID to the host peer, updates the peer-ID/AST mappings, and records the map. The source comment says successful peer creation is the responsibility of control plane and firmware; DP expects a valid map event for directly associated peers.
- The corresponding unmap handlers remove peer-ID mappings and release the peer references. The legacy path can also send peer-unmap confirmation when the firmware service is enabled; this is a separate delete/quiescence handshake, not a create-ready notification.
- The inspected map handler does not invoke a dedicated monitor-self-peer-ready callback. The visible legacy signal is internal state (`fw_create_pending` cleared and a valid peer ID installed); newer DP records the map in its peer-ID map. These are data-path internals, not a stable WMA lifecycle callback.
- `wma_create_peer()` already creates the host object/CDP peer before sending WMI peer-create, specifically because the HTT peer-map event can arrive before host peer creation if ordering is reversed. The map event is therefore the point where firmware's peer ID becomes associated with the pre-existing host peer, not a substitute for the initial create request.

**Assessment:** this provides a plausible *internal* indication that firmware has assigned a peer ID, but the source inspected does not expose a supported completion callback to `wma_vdev_self_peer_create()` or MLME. Polling private peer fields or adding a cross-layer callback would introduce new synchronization and teardown obligations. Also, an unmap event is not necessarily a safe-to-free signal for arbitrary in-flight management TX DMA; it only updates peer mapping/refcount state and may participate in the configured unmap-confirm protocol.

**Decision:** do not implement a monitor peer-ready poll or callback yet. First establish the exact active datapath implementation and peer-map event route for this target build (legacy OL_TXRX vs newer DP), then define how MGMT_TXRX submissions are blocked until mapping exists and drained before peer deletion. This remains a source-level finding; runtime firmware behavior has not been tested.

No kernel source or device settings changed.
## Stage 1 follow-up — firmware peer-map readiness path

Traced the low-latency datapath peer-map/unmap path and distinguished it from WMI peer-create submission and WMA peer-delete response:

- WMA's wma_create_peer() sends WMI_PEER_CREATE after object-manager and CDP peer setup. Its successful return means the command was submitted; it is not the firmware peer-map completion.
- Firmware peer mapping arrives separately as HTT_T2H_MSG_TYPE_PEER_MAP in core/dp/htt/htt_t2h.c. The handler extracts peer_id, vdev_id, and MAC, then calls ol_rx_peer_map_handler(..., 1 /*can tx*/).
- ol_rx_peer_map_handler() calls ol_txrx_peer_find_add_id(), which finds the host datapath peer by MAC, inserts peer_id into peer->peer_ids and peer_id_to_obj_map, increments mapping references, and clears peer->fw_create_pending when it was set.
- This peer-map event is therefore the actual datapath identity/mapping signal. The WMA self-peer create helper does not wait for it and does not expose a monitor-specific ready completion to its caller.
- The separate HTT_T2H_MSG_TYPE_PEER_UNMAP path calls ol_rx_peer_unmap_handler(), which removes the peer-ID mapping/reference. With peer-unmap confirmation support enabled, the datapath can send a peer-unmap confirmation back to firmware before completing the mapping teardown path.
- WMA's WMI_PEER_DELETE response handler is a different control-plane event. It resolves a WMA_DELETE_STA_REQ or self-STA delete request; it is not the HTT peer-map signal and must not be confused with datapath peer mapping.
- The peer-map handler resolves the peer by MAC in the datapath hash. If the peer object was not registered before firmware emits PEER_MAP, the handler logs peer-not-found and cannot establish the peer-ID mapping. This confirms why host object-manager/CDP setup must precede firmware creation.

**Conclusion:** a genuine firmware peer-map event exists and is a plausible readiness boundary, but the present WMA self-peer creation API does not provide a waiter/callback for it. No safe monitor creation hook is established yet. Any repair must correlate the PEER_MAP event to the exact vdev/MAC, handle timeout and duplicate/late map events, and serialize peer delete/unmap against monitor teardown. Do not poll a global peer count or treat WMI send success as readiness.

No kernel source or device settings changed.
## Stage 1 follow-up — peer-map correlation and readiness API assessment

Inspected the concrete datapath peer-map handler and peer attach implementation:

- The HTT peer-map event carries peer_id, vdev_id, and peer MAC. However, ol_rx_peer_map_handler() forwards only peer_id and MAC into ol_txrx_peer_find_add_id(); the vdev_id is not used by this peer-registration function.
- ol_txrx_peer_find_add_id() resolves the peer through the pdev-wide MAC hash, then records peer_id in peer_id_to_obj_map and the peer's peer_ids[] array. The map lock protects this bookkeeping.
- The handler clears peer->fw_create_pending when the map event arrives. This is an atomic state flag, not a completion object, callback, or externally exposed wait primitive. A source search in the inspected datapath files found no event completion/wakeup associated with clearing it.
- The map handler does not itself establish a separate TX-ready notification for the non-HL path. In CONFIG_HL_SUPPORT, the event's tx_ready argument controls queue unpause/reinitialization; the low-latency path's implementation only registers the mapping.
- ol_txrx_peer_attach() creates the datapath peer object, initializes fw_create_pending=1, marks it valid, and inserts it into the MAC hash before firmware mapping. It returns success after local setup; the actual map event is asynchronous.
- The datapath self_peer assignment is conditional on QDF_GLOBAL_MONITOR_MODE, and the source explicitly comments that TX in monitor mode can assert the target. This reinforces that a monitor self-peer is not automatically permission to use ordinary data TX.

**Conclusion:** the firmware map event is observable internally by the datapath, but this code does not provide a safe monitor-peer readiness wait to WMA/HDD. The event is matched by MAC in a pdev-wide hash rather than explicitly correlated by the passed vdev_id. A new waiter would require a lifecycle-safe per-peer completion API and careful handling of duplicate/late map events, peer deletion, and monitor TX restrictions. Do not use polling of fw_create_pending or peer_ids[] as a substitute for a designed API, and do not infer raw monitor injection support from peer mapping.

No kernel source or device settings changed.

## Stage 1 follow-up — monitor datapath TX restriction versus WMI management TX

Compared the monitor-specific datapath guard with the existing WMA/WMI management-frame path:

- In core/dp/txrx/ol_txrx.c, ol_rx_peer_map_handler() ultimately registers the peer in the datapath. When QDF_GLOBAL_MONITOR_MODE is active, the first mapped peer is assigned to pdev->self_peer. The adjacent source comment is explicit: "No Tx in monitor mode, otherwise results in target assert." This warns against ordinary datapath TX through the monitor self-peer; it is not proof that the separate WMI management-frame command is also blocked.
- The datapath separately records the monitor vdev in pdev->monitor_vdev when a vdev is created under QDF_GLOBAL_MONITOR_MODE.
- WMA's wma_mgmt_unified_cmd_send() selects the WMI management TX route when wmi_service_mgmt_tx_wmi is enabled. Otherwise it submits through cdp_mgmt_send_ext(). Both routes receive the MGMT_TXRX descriptor ID; the CDP route stores that ID in the nbuf control block.
- The WMI TLV implementation in drivers/staging/qca-wifi-host-cmn/wmi/src/wmi_unified_tlv.c sends WMI_MGMT_TX_SEND_CMDID with vdev_id, desc_id, channel frequency, frame length, and frame contents. In the non-HL implementation it DMA-maps the original nbuf and places its physical address in the command; the HL implementation copies the frame into the WMI command buffer.
- This WMI command implementation does not call the ordinary ol_txrx data-send function and does not directly consult pdev->self_peer. Therefore, the monitor-mode "no Tx" comment cannot be generalized to say that all management-frame TX is blocked. However, the existence of this command does not establish that target firmware accepts it for a monitor vdev.
- The host MGMT_TXRX API still requires a valid object-manager peer before WMA is reached, and it allocates/owns the standard MGMT_TXRX descriptor. The WMI command is not an independent injection API or independent descriptor/completion namespace. The firmware service bit must also be enabled on the actual target; that has not been established from the running device.

**Conclusion:** a narrow research lead remains: the WMI management-TX route may avoid the ordinary datapath TX path that carries the monitor self-peer assert warning. But it still depends on a legitimate host peer and the normal MGMT_TXRX lifecycle, and monitor-vdev firmware support is unproven. Do not bypass the peer requirement, fabricate descriptor IDs, or treat the WMI service's presence in source as proof it is enabled by surya firmware. Next evidence needed is the actual target service-ready capability and a source-backed, lifecycle-correct monitor peer creation path; only then could a controlled build/test be justified.

No kernel source or device settings changed.


## Stage 1 follow-up — how actual firmware WMI management-TX support is determined

Traced the target service-ready handling in core/wma/src/wma_main.c:

- wma_rx_service_ready_event() copies the service bitmap received through the target-interface capability state into wma_handle->wmi_service_bitmap.
- It then checks wmi_service_mgmt_tx_wmi and configures CDP's management-over-WMI selection from that runtime firmware capability.
- If the bit is enabled, WMA logs "Firmware supports management TX over WMI" and registers wma_mgmt_tx_completion_handler for the WMI management-TX completion event. Registration failure aborts the service-ready processing path.
- If the bit is not enabled, wma_mgmt_unified_cmd_send() uses cdp_mgmt_send_ext() instead of the WMI command route.

**Conclusion:** this is not a compile-time assumption: the active firmware service-ready bitmap chooses the management TX transport at runtime, and the completion event handler is registered only for the WMI-supported case. The source confirms exactly what runtime evidence is needed, but the phone's previously collected logs did not establish whether this service bit is set. The next safe device-side evidence, if needed, is a read-only capture of the WMA service-ready log around WLAN initialization; no firmware or kernel changes are warranted. Even a positive service bit would not resolve the missing monitor peer creation/lifecycle issue or prove monitor-vdev injection support.


## Stage 1 follow-up — WMI management-TX route boundary and remaining blocker

Rechecked the concrete send path and the monitor self-peer assignment/deletion sites:

- wma_mgmt_unified_cmd_send() sets mgmt_params->desc_id from the MGMT_TXRX descriptor and selects either wmi_mgmt_unified_cmd_send() or cdp_mgmt_send_ext() based on the firmware service bit. The WMI path itself does not perform object-manager peer lookup; that peer requirement is imposed earlier by wlan_mgmt_txrx_mgmt_frame_tx().
- The WMI TLV command carries vdev_id and desc_id, and the WMI completion event returns through WMA's registered management completion handler. The existing descriptor pool and completion ownership therefore remain mandatory.
- ol_rx_peer_map_handler() assigns the first mapped peer as pdev->self_peer in global monitor mode and immediately documents that ordinary TX through this monitor self-peer can assert the target. Peer deletion clears that self_peer pointer.
- wma_vdev_self_peer_create() is implemented and calls wma_create_peer() for vdev types that use a self-peer. But the source-level caller search in this repository has not identified a call site. The MLME wrapper exists, yet the inspected monitor MLME operation table and create/start paths do not invoke it. This leaves the monitor self-peer lifecycle unresolved; do not add a guessed call in vdev create/start.
- A positive wmi_service_mgmt_tx_wmi runtime capability would establish only that firmware supports the WMI transport for management TX generally. It would not establish that monitor vdevs are accepted, nor solve peer creation, map readiness, and teardown ordering.

**Decision gate:** stop short of implementing injection. The next evidence should be the actual firmware service-ready log from this device and an authoritative monitor self-peer creation path for this exact source/firmware combination. If either is absent, the safe outcome is to keep the monitor/injection feature disabled rather than introduce a speculative peer or DMA lifecycle.

No kernel source or device settings changed.


## Stage 1 follow-up — complete WMA and MLME self-peer call-site audit

The remaining WMA C files were scanned for `wma_vdev_self_peer_create()`, `mlme_vdev_self_peer_create()`, and `wma_create_peer()`. The only monitor self-peer implementation remains in `wma_dev_if.c`; other `wma_create_peer()` calls belong to separate peer workflows, including NAN datapath. No additional WMA caller was found.

The MLME component's C files were also checked. `wlan_mlme_vdev_mgr_interface.c` contains the wrapper `mlme_vdev_self_peer_create()`, which forwards to WMA. The wrapper is not invoked by the other MLME C files inspected.

The decisive lifecycle detail is in that same vdev-manager interface:

- `vdevmgr_mlme_ext_post_hdl_create()`, registered as `.mlme_vdev_ext_hdl_post_create`, is a no-op returning success.
- The monitor operation table `mon_mlme_ops` registers monitor start/restart, start-continue, up, peer-disconnect, stop, down, and response callbacks. It does not register or call a self-peer-create operation.
- The monitor start callback path is therefore not shown creating the self-peer through the MLME operations registered here.

This strengthens the previous finding: the code contains a monitor self-peer creation helper and a public MLME wrapper, but the examined WMA/MLME vdev lifecycle does not wire that wrapper into monitor-vdev post-create or monitor start. This is stronger than merely not finding a call in the monitor start function.

**Scope qualification:** this is a source audit of the complete WMA C-file inventory and the MLME C files, together with the previously inspected HDD, monitor, and target-interface lifecycle paths. It is not a formal proof that no indirect caller exists anywhere in every component or through generated/out-of-tree code. Before considering a fix, inspect the complete repository-wide reference set and verify the exact runtime lifecycle on the target. Do not add a speculative call to the no-op post-create hook: peer creation must be ordered against vdev creation, firmware peer-map readiness, monitor open, and peer teardown.

**Decision:** the host-managed MGMT_TXRX injection route remains blocked. The next work is to establish whether any repository-wide indirect caller exists and, if not, document the lifecycle gap as a baseline limitation. No kernel source or device settings changed.


## Stage 1 follow-up — monitor peer comment conflicts with current WMA lifecycle

A further comparison found a useful source inconsistency:

- `core/hdd/src/wlan_hdd_tx_rx.c:hdd_set_mon_rx_cb()` registers the monitor vdev with CDP, then calls `cdp_peer_register()` for the monitor MAC.
- Immediately above that call, a source comment says: `peer is created wma_vdev_attach->wma_create_peer`.
- In the current WMA C-file inventory, no `wma_vdev_attach()` implementation or call was found. The only monitor-specific WMA helper is `wma_vdev_self_peer_create()`; the ordinary WMA source files do not show it being invoked by the monitor setup path.
- The target-interface vdev create send operation only submits the WMI vdev-create command and attaches the CDP vdev. The target-interface RX handlers inspected dispatch vdev start/stop/delete responses; they do not create the object-manager self-peer.
- The monitor MLME post-create hook remains a no-op, and `mon_mlme_ops` has no self-peer-create callback.

The HDD comment may be inherited from an older WMA architecture where monitor peer creation was performed in `wma_vdev_attach()`. In this source revision, that historical path is not present in the inspected WMA source. It is therefore unsafe to rely on the comment as proof that the required object-manager peer is created.

**Current interpretation:** HDD's `cdp_peer_register()` is a datapath registration call, and it does not by itself create the object-manager peer required by MGMT_TXRX. The mismatch is evidence of a possible stale comment or an implementation gap; it is not sufficient to conclude that monitor RX is broken, because monitor RX may rely on a datapath-specific peer registration path. It does mean the MGMT_TXRX injection prerequisite is still unmet.

**Next check:** inspect the exact `cdp_peer_register()` implementation and its interaction with the pre-existing CDP peer created by WMA, then verify whether any object-manager peer is created as a side effect. Do not alter this code based on the comment alone.

No kernel source or device settings changed.


## CDP monitor-peer registration audit (2027-01-01)

The monitor setup call in `core/hdd/src/wlan_hdd_tx_rx.c:hdd_set_mon_rx_cb()` is not a peer-creation operation. It calls `cdp_peer_register()` after a comment claiming the peer was created by the historical `wma_vdev_attach() -> wma_create_peer()` path.

Verified implementation chain:

- `drivers/staging/qca-wifi-host-cmn/dp/inc/cdp_txrx_peer_ops.h:cdp_peer_register()` is a thin dispatcher to `soc->ops->peer_ops->register_peer`; it does not create a peer.
- `dp/wifi3.0/dp_main.c` registers that callback as `dp_register_peer` in `dp_ops_peer`.
- `dp/wifi3.0/dp_peer.c:dp_register_peer()` obtains the pdev, calls `dp_find_peer_by_addr()` for the supplied MAC, and returns `QDF_STATUS_E_FAULT` if no existing datapath peer is found. If found, it only changes that peer's state to `OL_TXRX_PEER_STATE_CONN` and flushes cached RX packets.
- No object-manager peer is created by this call; no firmware peer-create command is sent by this call. It is strictly an operation on an already-existing datapath peer.

This resolves the stale-comment question: `cdp_peer_register()` cannot fill the missing creation step. It assumes the datapath peer already exists. The comment is consistent with the older WMA attach architecture but is not evidence that the current monitor lifecycle invokes an equivalent creation helper. The current-source monitor self-peer creation callsite remains unidentified.

**Impact:** monitor RX setup can only register the peer if a prior WMA/CDP path has already created the matching datapath peer. This strengthens the lifecycle asymmetry finding but does not by itself prove monitor RX fails at runtime. For injection, MGMT_TXRX still requires a valid object-manager peer and the corresponding datapath/firmware peer lifecycle; do not add a speculative self-peer creation call until the correct lifecycle point and rollback ordering are established.


## Datapath peer creation versus monitor-vdev attach (2027-01-01)

Further tracing establishes where the expected monitor datapath peer could be created, and what the ordinary vdev attach path does not do:

- `wma_create_peer()` creates the object-manager peer first, calls `cdp_peer_create()` to create the datapath peer, then sends `WMI_PEER_CREATE` to firmware and calls `cdp_peer_setup()`. This is the coordinated host/firmware creation path and is the correct lifecycle family to investigate for a monitor self-peer.
- The CDP peer-create operation is wired to `dp_peer_create_wifi3()` in `dp_main.c`. That function allocates/inserts the datapath peer into the vdev peer list and MAC hash, marks it valid, and allocates a local peer ID.
- However, `dp_vdev_attach_wifi3()` has a special monitor branch: after placing the monitor vdev in `soc->vdev_id_map` and assigning `pdev->monitor_vdev`, it returns immediately. It does not execute the ordinary vdev-list/DP setup tail, and crucially it does not invoke the later STA-only automatic `dp_peer_create_wifi3()` call. The automatic self-peer creation at attach therefore applies to STA, not monitor.
- The explicit `wma_vdev_self_peer_create()` helper would call `wma_create_peer()` for vdev types selected by `wma_vdev_uses_self_peer()`, including monitor. But the prior scoped WMA/MLME callsite audit found only its definition and no caller in the inspected current source.

**Conclusion:** the normal datapath vdev-attach path does not create the monitor self-peer. A monitor self-peer can be established through the coordinated WMA `wma_create_peer() -> cdp_peer_create() -> dp_peer_create_wifi3()` path, but no current monitor lifecycle callsite for that path has been identified. The outstanding issue is now specifically the missing invocation/lifecycle wiring, not an inability of the datapath peer constructor to allocate a peer for a monitor vdev. Do not insert the helper call speculatively: the correct point must ensure vdev registration, firmware state, peer-map ordering, and teardown symmetry.


## Stage 1 follow-up — monitor MLME lifecycle table and post-create hook audited (2027-01-01)

The monitor-specific vdev operation table and generic MLME extension registration were inspected directly:

- `mlme_register_vdev_mgr_ops()` assigns `mon_mlme_ops` to monitor vdevs.
- `mon_mlme_ops` registers monitor start/restart, start-continue, up, disconnect, stop, down, and start-response callbacks. It has no self-peer-create operation.
- The generic MLME extension table registers `vdevmgr_mlme_ext_post_hdl_create()` as `.mlme_vdev_ext_hdl_post_create`. That function is an unconditional no-op returning success; it does not call `mlme_vdev_self_peer_create()`.
- `mlme_vdev_self_peer_create()` is a standalone wrapper that obtains the vdev MLME object and calls `wma_vdev_self_peer_create()`. The wrapper is not wired into the monitor operation table or the registered post-create hook.
- The monitor start-continue callback delegates to `wma_mon_mlme_vdev_start_continue()`; the monitor start request delegates to `lim_mon_mlme_vdev_start_send()`. Neither callback table entry performs self-peer creation.
- `wma_pre_vdev_start_setup()` does call `wma_create_peer()`, but it is a separate BSS-start setup routine. The monitor MLME start path uses the dedicated LIM monitor callback, so this routine cannot be assumed to run for monitor vdevs.

**Milestone conclusion:** in the inspected current-source MLME lifecycle, there is no registered monitor post-create or start callback that creates the self-peer. The public wrapper and WMA implementation exist, but the generic post-create hook is empty and the monitor operation table does not use them. Together with the earlier WMA/MLME call-site audit and the monitor-specific DP attach early return, this leaves the expected self-peer creation path unwired in the source paths examined.

This is a source-level lifecycle gap, not proof that the running phone's monitor RX is broken: a different component or build-specific integration could still create the peer, and runtime monitor-open behavior has not been instrumented to establish peer existence. It is, however, enough to reject the assumption that ordinary monitor startup guarantees an object-manager self-peer for MGMT_TXRX.

**Implementation decision:** do not add a call to the no-op post-create hook or guess at a start callback. A correct change would need to establish the exact point after vdev registration and before any peer-dependent monitor operation, then coordinate object-manager, CDP/DP, firmware peer-create/map readiness, failure rollback, and peer deletion before vdev teardown. Until those lifecycle semantics are proven, the host-managed injection route remains blocked and the candidate helper-vdev/reaper design remains rejected.

No kernel source files or device settings were changed.


## Stage 1 follow-up — monitor self-peer teardown path traced (2027-01-01)

The WMA monitor-vdev deletion path was inspected from the vdev-delete request through firmware peer deletion and the final vdev-delete response:

- `wma_vdev_detach()` calls `wma_vdev_self_peer_delete()` for vdev types selected by `wma_vdev_uses_self_peer()`. That predicate explicitly includes `WMI_VDEV_TYPE_MONITOR`.
- The monitor self-peer delete helper calls `wma_self_peer_remove()`, which calls `wma_remove_peer()` using the vdev's own MAC and vdev ID.
- `wma_remove_peer()` requires a nonzero WMA peer count and a matching object-manager peer associated with that vdev. If the peer count is zero, it triggers driver recovery and returns an error. If the peer cannot be found or belongs to a different vdev, deletion fails. Thus monitor detach is written on the assumption that the self-peer exists; this is not optional cleanup.
- On a valid peer, `wma_remove_peer()` tears down the CDP peer, sends WMI peer-delete (unless explicitly told not to), removes the object-manager peer, and decrements the WMA peer count. The peer-delete path deliberately excludes the management TID from the pre-delete flush bitmap.
- If firmware advertises synchronous delete commands, `wma_self_peer_remove()` creates a held WMA delete request. The WMI peer-delete response handler then calls `wma_handle_vdev_detach()`; only after that response does WMA proceed with monitor vdev deletion. Without synchronous delete support, it proceeds directly after peer-delete submission.
- `wma_handle_vdev_detach()` has a monitor-specific action that delivers a vdev DOWN event and marks the interface inactive, then detaches the CDP vdev and sends the vdev-delete command. The vdev-delete response handler deinitializes the WMA interface and reports completion upward.
- The global monitor-mode stop-response path is special: `__wma_handle_vdev_stop_rsp()` returns early when the driver is in `QDF_GLOBAL_MONITOR_MODE`. The monitor detach path therefore explicitly drives DOWN rather than relying on the ordinary stop-response flow.

**Important lifecycle implication:** the earlier source audit did not find the corresponding monitor self-peer creation call in the inspected MLME/WMA paths, but teardown unconditionally expects that peer and will trigger recovery if WMA peer_count is zero. This strengthens the inconsistency: either a creation path exists outside the inspected call graph/build configuration, or this source revision has a monitor lifecycle defect. It is not safe to patch injection around an assumed peer, and it is also not safe to add an independent peer creation call without first resolving this create/delete symmetry.

**Next evidence required:** inspect the exact vdev-delete request producer and monitor adapter close path, then establish whether another component invokes peer creation indirectly before deletion. If repository-wide call-site evidence remains inconclusive, a narrowly scoped read-only runtime trace of monitor open/close and WMA peer-count/peer-create logs is needed before any source change. Do not trigger monitor teardown merely to test this on the user's daily device.

No kernel source files or device settings were changed.


## Stage 1 follow-up — HDD monitor deletion and WMA vdev-delete request traced (2027-01-01)

The monitor adapter close path and the exact WMA vdev-delete request route were traced:

- `wlan_hdd_is_session_type_monitor()` returns true only when packet capture is enabled, the conparam is **not** `QDF_GLOBAL_MONITOR_MODE`, and the adapter session type is `QDF_MONITOR_MODE`. The two monitor modes must not be conflated.
- For that packet-capture monitor case, `wlan_hdd_del_virtual_intf()` calls `wlan_hdd_del_monitor()`. That helper releases the interface address, calls `hdd_stop_adapter()`, then `hdd_close_adapter()`, and reopens the P2P interface. It does not call `hdd_deinit_adapter()` directly.
- The `QDF_MONITOR_MODE` case in `hdd_stop_adapter()` aborts scans, deregisters TX flow control, checks monitor vdev status, calls `sme_delete_mon_session()`, and calls `hdd_vdev_destroy()`.
- `hdd_vdev_destroy()` calls `sme_vdev_delete()`, waits for the vdev-destroy completion, and then destroys the object-manager vdev. `sme_vdev_delete()` calls `csr_roam_vdev_delete()`; the PE/LIM message handler `lim_process_vdev_delete()` then calls `wma_vdev_detach()`. This is the exact ordinary HDD-to-WMA delete chain.
- In global monitor mode, `wlan_hdd_is_session_type_monitor()` deliberately returns false, so the special packet-capture `wlan_hdd_del_monitor()` branch is not selected. The generic virtual-interface deletion branch calls stop, deinit, and close. WMA's explicit monitor DOWN transition in `wma_handle_vdev_detach()` is conditioned separately on `cds_get_conparam() == QDF_GLOBAL_MONITOR_MODE`.

**What this resolves:** the previous teardown finding is not based on an assumed generic close path. Both the packet-capture monitor deletion and global-monitor deletion routes have distinct HDD handling, while the actual vdev delete converges through SME/CSR/LIM to WMA. The WMA detach routine then applies the self-peer deletion predicate to monitor vdevs in either case; the global-monitor conparam only changes the explicit DOWN transition.

**What remains unresolved:** the source still contains a callable `wma_vdev_self_peer_create()` / `mlme_vdev_self_peer_create()` implementation, but the inspected monitor post-create/start hooks do not invoke it. The deletion request is now traced end-to-end, but this does not reveal a corresponding creation call. A repository-wide reference check and exact monitor creation path remain necessary before any proposed lifecycle change. Do not trigger monitor open/close on the user's daily device just to test this.

No kernel source files or device settings were changed.


## Stage 1 follow-up — packet-capture monitor creation route checked against teardown (2027-01-01)

The matching HDD packet-capture monitor creation path was checked:

- `wlan_hdd_add_monitor_check()` only creates a monitor adapter when packet capture is enabled, the request is `NL80211_IFTYPE_MONITOR`, there is exactly one STA session, no existing monitor session, and no SAP conflict.
- It calls `hdd_open_adapter(..., QDF_MONITOR_MODE, ...)` to create the adapter. The monitor's normal start path later uses the dedicated monitor session/start callbacks already audited; this helper itself does not create a WMA peer.
- The monitor adapter is deleted by the separate `wlan_hdd_del_monitor()` path, which calls `hdd_stop_adapter()` and `hdd_close_adapter()`. The stop path deletes the SME monitor session and destroys the vdev.
- In WMA, the only explicit self-peer constructor found for monitor vdevs remains `wma_vdev_self_peer_create()`, which calls `wma_create_peer()`. The registered generic MLME post-create hook is still a no-op, and the monitor MLME operation table does not register a peer-create callback.

**Updated assessment:** the packet-capture monitor adapter's HDD create/delete wrappers do not supply the missing peer creation step. Its WMA delete route is now traced through `sme_vdev_delete() -> csr_roam_vdev_delete() -> lim_process_vdev_delete() -> wma_vdev_detach()`; the WMA detach code expects the monitor self-peer to exist. This remains a source-level asymmetry in the inspected lifecycle.

**Boundary:** do not repair this by inserting `wma_vdev_self_peer_create()` into HDD open or a generic post-create hook without proving vdev registration, firmware peer-map readiness, error rollback, and duplicate-MAC behavior. A correct fix belongs at a verified lifecycle boundary shared by monitor create and delete, not in the injection feature as a side effect.

No kernel source files or device settings were changed.


## Stage 1 follow-up — monitor MLME operation table and peer-create hook (2027-01-01)

A focused re-check of the actual callback wiring confirms:

- `mlme_vdev_self_peer_create()` is a wrapper that obtains the vdev MLME object and calls `wma_vdev_self_peer_create()`.
- The generic MLME extension post-create hook, `vdevmgr_mlme_ext_post_hdl_create()`, returns success without invoking the wrapper.
- The monitor operation table, `mon_mlme_ops`, registers monitor start/restart, start continuation, up, disconnect, stop, down, and start-response handling. It has no self-peer-create callback.
- `wma_post_vdev_create_setup()` records the WMA vdev and its type/subtype and configures aggregation, rates and data-TX callbacks. Its inspected body does not call the self-peer constructor.
- The wrapper and constructor are therefore present as callable functions but are not wired into the inspected generic post-create or monitor MLME operation path. GitHub's code-search endpoint did not provide a complete repository-wide result (it returned zero matches with `incomplete_results=true`), so this is a scoped call-graph finding, not a claim that no call exists anywhere in every build-specific source file.

**Stage 1 result:** the source path now has a specific missing-link candidate: monitor vdev creation reaches WMA setup, but the visible post-create and monitor operation hooks do not invoke the available self-peer creation wrapper. Teardown still explicitly calls self-peer deletion for monitor type. This strengthens the lifecycle-asymmetry finding, but it does not authorize adding a call until the complete build-configured call graph and runtime behavior are reconciled.

**Runtime evidence limitation:** the previously attempted debugfs mount was unavailable on the running phone, and the earlier runtime inspection did not expose peer-map state. Do not repeat debugfs mount attempts. A useful runtime check needs an already-available, read-only driver/firmware diagnostic exposing vdev peer state; otherwise request a small read-only diagnostic from the user only after identifying a supported interface. Do not create/delete monitor interfaces solely as a probe on the daily device.

No kernel source files or device settings were changed.


## Stage 1 follow-up — build manifest confirms the inspected WMA/MLME objects are linked (2027-01-01)

The branch's actual `drivers/staging/qcacld-3.0/Kbuild` manifest was checked to make sure the lifecycle findings were not based on source files that are omitted from the normal module build:

- `WMA_OBJS` explicitly includes `core/wma/src/wma_dev_if.o`, `wma_main.o`, and the other core WMA objects.
- `MLME_OBJS` explicitly includes `components/mlme/core/src/wlan_mlme_vdev_mgr_interface.o` and `wlan_mlme_main.o`.
- The common vdev-manager state-machine and target-interface objects are also part of the aggregate object lists.

This confirms that the WMA self-peer constructor and MLME wrapper examined above are part of the normal qcacld module build, rather than dead files excluded by Kbuild. It does **not** establish that a caller exists, nor does it prove which optional feature branches are enabled in the exact installed device build. The earlier GitHub code-search response remains incomplete, so a repository-wide negative call-site claim is still not justified.

**Superseded by the later SME call-site discovery:** this assessment was incomplete because `core/sme/src/common/sme_api.c:sme_vdev_create()` was not included in the earlier call-site search. That function explicitly invokes `mlme_vdev_self_peer_create(vdev)` after WMA post-create setup and CSR session setup. See the correction section at the end of this document.

No kernel source or device settings changed.


## Stage 1 follow-up — common vdev-manager state machine and target callbacks audited (2027-01-01)

The common host vdev-manager sources were checked at their actual repository paths under `drivers/staging/qca-wifi-host-cmn/umac/mlme/vdev_mgr/`:

- `core/src/vdev_mgr_ops.c`: `vdev_mgr_create_send()` builds generic vdev parameters and delegates to `tgt_vdev_mgr_create_send()`. No self-peer or peer-create operation is present in this create path.
- `dispatcher/src/wlan_vdev_mgr_tgt_if_tx_api.c`: `tgt_vdev_mgr_create_send()` invokes the registered target `vdev_create_send` operation and then attaches the CDP vdev. It does not create a peer. `tgt_vdev_mgr_create_complete()` sends vdev parameters; it is not a peer-creation hook.
- `dispatcher/src/wlan_vdev_mgr_tgt_if_rx_api.c`: registered target response handlers cover vdev start, stop, delete and peer-delete-all. There is no vdev-create response callback in this dispatcher that creates a self-peer. The create send is treated as a synchronous command submission followed by CDP vdev attach.
- `core/src/vdev_mlme_sm.c`: searched for self-peer and peer-create calls; none found.

This closes only the common vdev-manager state-machine/target-response route. It does not close the SME orchestration layer: `sme_vdev_create()` explicitly calls `mlme_vdev_self_peer_create()` after the generic vdev object/WMA/CSR setup. The later audit found that call and supersedes the negative lifecycle conclusion below.

**Important scope limit:** this is still a source-path audit, not proof that the running firmware never creates an implicit peer or that no out-of-tree/vendor integration exists. The next decisive evidence would be a safe runtime observation of monitor-vdev peer state, or a complete call-site index from a local source checkout. Do not activate monitor mode on the user's daily device solely for this test without explicit approval. Do not add a speculative call to `wma_vdev_self_peer_create()`.

No kernel source or device settings changed.


## Stage 1 follow-up — target vdev-create and WMI command encoder audited (2027-01-01)

The target-interface implementation was traced beyond the common vdev-manager wrapper:

- `target_if_vdev_mgr_create_send()` validates the vdev/parameters, obtains the WMI handle, calls `wmi_unified_vdev_create_send()`, and initializes the vdev response timer after successful command submission.
- `wmi_unified_vdev_create_send()` dispatches to the WMI operation `send_vdev_create_cmd`.
- The TLV implementation `send_vdev_create_cmd_tlv()` encodes vdev ID, type, subtype, flags, stream parameters and MAC address, then sends `WMI_VDEV_CREATE_CMDID`. It contains no peer-create operation.
- Peer creation is a separate WMI operation (`send_peer_create_cmd`), not part of this vdev-create encoder.

This rules out implicit peer creation by the inspected normal host target-interface/WMI vdev-create path. It does not prove that no firmware-internal behavior or other source callsite exists anywhere in the repository. The target vdev-create WMI command itself does not create a peer. However, the higher-level SME create orchestration separately creates the required self-peer after the vdev and CSR setup. The complete lifecycle therefore has a distinct host-side peer-create step.

Next: complete a scoped repository-wide callsite inventory for the self-peer and peer-create entry points, including target-interface and legacy WMA/MLME paths. Do not add a speculative call to `wma_vdev_self_peer_create()`; any lifecycle repair still requires a verified creation boundary, peer-map readiness/error handling, and symmetric rollback/teardown. No kernel source files or device settings were changed.


## Stage 1 follow-up — scoped peer-create callsite inventory (2027-01-01)

A source inventory was performed over the WMA implementation files and MLME core/API files identified from the repository tree:

- In the inspected WMA files, the only additional direct `wma_create_peer()` call found outside its implementation was in `wma_nan_datapath.c:wma_add_sta_ndi_mode()`. It creates a `WMI_PEER_TYPE_NAN_DATA` peer for a NAN data interface, verifies the datapath peer exists, and rolls it back on failure. This is not a monitor-vdev lifecycle path.
- `wlan_mlme_vdev_mgr_interface.c` contains the `mlme_vdev_self_peer_create()` wrapper and its delegation to `wma_vdev_self_peer_create()`. The callsite is in `core/sme/src/common/sme_api.c:sme_vdev_create()`, which was not part of that earlier inventory.
- Other inspected WMA source files (legacy, features, utils, data, scan/roam) contained no direct references to the self-peer helper or peer-create entry points.
- The target vdev-manager TX/RX implementation was separately inspected; its create operation sends only the vdev-create WMI command and has no peer-create call.

Scope limitation: this is a scoped callsite inventory, not a proof that no callsite exists anywhere in every C file in the full kernel tree. GitHub's connected code-search returned no indexed matches, so the next reliable step is to broaden the inventory to the remaining relevant MAC/PE, HDD, datapath and target-interface C sources using the repository tree and blob contents. Do not promote this scoped negative result into a repository-wide claim. No kernel source files or device settings were changed.


## Stage 1 follow-up — MAC/PE, HDD, datapath and target callsite sweep (2027-01-01)

A broader source sweep was completed over the enumerated C sources in these relevant areas: MAC/PE (46 files), HDD (77 files), datapath Wi-Fi 3.0 (17 files), and target-interface DP/MLME (5 files). The sweep searched for the self-peer wrappers, `wma_create_peer()`, CDP peer creation, and WMI peer-create entry points.

Findings:
- No direct call to the self-peer wrappers was found in the enumerated MAC/PE, HDD, datapath or target-interface source files. That scoped result omitted the SME orchestration file, where the actual call resides.
- The only HDD hit was a comment in `wlan_hdd_tx_rx.c:hdd_set_mon_rx_cb()` saying the monitor peer “is created wma_vdev_attach->wma_create_peer”. The function then calls `cdp_peer_register()`; earlier DP tracing established that this registers an already-existing datapath peer and does not create one. The comment therefore documents the expected legacy lifecycle, not a creation operation in this function.
- No peer-create call was found in the enumerated target-interface DP/MLME files.
- Datapath's explicit peer-construction functions remain available, but the previously audited monitor vdev attach path skips the ordinary STA-only automatic peer creation. Explicit WMA peer creation remains the coordinated route that creates object-manager, datapath and firmware peer state.

Scope limitation: this sweep covered the enumerated relevant C-source groups, not every C/C++/generated file in the full kernel repository; the recursive Git tree response was marked truncated. This was not evidence of a missing creation call in the complete host lifecycle: the SME orchestration path was omitted from the sweep and contains the explicit call. The scoped negative result remains valid only for the listed source groups. The HDD comment may be stale after the architecture transition. Do not insert a speculative peer-create call yet: exact ordering relative to vdev registration, firmware peer-map readiness, duplicate MAC handling, monitor RX registration, rollback and detach still needs to be established.

No kernel source files or device settings were changed.


## Stage 1 follow-up — classify all direct WMA peer-create sites (2027-01-01)

The complete `wma_dev_if.c` direct-call inventory was rechecked to avoid overlooking indirect-looking creation paths. The direct `wma_create_peer()` sites are:

- `wma_vdev_self_peer_create()`: creates the vdev's own MAC only when `wma_vdev_uses_self_peer()` selects that vdev type/subtype. It is called through `mlme_vdev_self_peer_create()` from `sme_vdev_create()`; this callsite was missed in the earlier sweep.
- `wma_pre_vdev_start_setup()`: creates the BSS/self peer for ordinary BSS startup (uses the vdev MAC, except NDI/IBSS where it uses the configured BSSID). The already-traced monitor MLME start path uses `lim_mon_mlme_vdev_start_send()` and does not call this setup helper; it sends the monitor channel-switch request instead.
- `wma_add_sta()`: creates a peer for an incoming UMAC add-STA request whose type is `STA_ENTRY_PEER`; the `STA_ENTRY_SELF` request is explicitly ignored.
- `wma_add_tdls_sta()`: creates a TDLS peer.
- `wma_add_bss_peer_sta()`: creates the BSSID peer for a station vdev.
- The NAN data peer call in `wma_nan_datapath.c` was previously identified separately.

The current `wma_dev_if.c` has no `wma_vdev_attach()` function, despite the stale HDD comment referring to the legacy `wma_vdev_attach()->wma_create_peer()` route. This is consistent with the architecture-transition finding: the helper survived, but the old attach-time call site did not survive in the current implementation. No identified direct WMA peer-create caller is a replacement monitor self-peer creation route.

This still does not justify adding the helper at an arbitrary point. The correct lifecycle hook and firmware-map readiness/error semantics must be established before any source repair. No kernel source files or device settings were changed.


## Stage 1 correction — SME orchestration does create the monitor self-peer (2027-01-01)

**This section supersedes the earlier conclusion that the current source lacks a monitor self-peer creation call.** The previous searches covered WMA, MLME wrapper definitions, HDD, MAC/PE, datapath and target-interface code, but missed the higher-level SME orchestration file.

The actual call is in `drivers/staging/qcacld-3.0/core/sme/src/common/sme_api.c:sme_vdev_create()`:

1. `wlan_objmgr_vdev_obj_create()` creates the object-manager vdev.
2. `wma_post_vdev_create_setup(vdev)` attaches/records the WMA vdev and configures its post-create state.
3. `csr_setup_vdev_session(vdev_mlme)` initializes the CSR session.
4. `mlme_vdev_self_peer_create(vdev)` obtains the vdev MLME component object and delegates to `wma_vdev_self_peer_create(vdev_mlme)`.
5. `wma_vdev_self_peer_create()` checks `wma_vdev_uses_self_peer(type, subtype)`; that helper explicitly returns true for `WMI_VDEV_TYPE_MONITOR` and OCB. It then calls `wma_create_peer()` using the vdev's own MAC and vdev ID.

This is the intended monitor self-peer creation path. The generic target vdev-create WMI command does not create the peer; SME performs a separate host-coordinated peer creation after WMA/CSR setup. The previous claim that the helper was orphaned or that the lifecycle creation call was lost is withdrawn.

### Creation readiness and rollback findings

- `wma_create_peer()` increments the WMA per-vdev peer count, creates the object-manager peer, creates the datapath peer with `cdp_peer_create()`, then sends `WMI_PEER_CREATE`. After successful command submission it calls `cdp_peer_setup()` and returns success.
- The function does **not** wait for the asynchronous HTT peer-map event. Its success means host peer objects were created and the WMI peer-create command was accepted for submission; it is not proof that firmware peer-ID mapping has completed. The previously audited `fw_create_pending` flag is cleared by the peer-map path but no waiter/completion is exposed there.
- If `wma_create_peer()` returns an error, `sme_vdev_create()` rolls back CSR setup via `csr_cleanup_vdev_session()`, then calls `wma_cleanup_vdev()`, deletes the vdev object and releases the SME reference.
- Most early `wma_create_peer()` failures clean up the peer objects and decrement `peer_count` internally. One exceptional path deserves separate review: after WMI peer-create succeeds and `cdp_peer_setup()` runs, a NULL result from `cdp_get_vdev_mac_addr()` returns `QDF_STATUS_E_FAULT` directly without the common rollback label. The SME rollback then calls `wma_cleanup_vdev()`, which detaches the CDP vdev and releases its WMA reference but does not itself remove the just-created peer. This is a potential peer/peer_count leak if that supposedly unavailable vdev-MAC condition occurs.
- On normal deletion, WMA detach calls `wma_vdev_self_peer_delete()` for monitor vdevs, which calls `wma_remove_peer()` on the same self MAC. Creation and deletion are therefore paired at the expected high level.

### Revised investigation target

Do not add a second self-peer creation call. The relevant remaining questions for injection are now:

1. Does the monitor self-peer's asynchronous firmware peer-map complete before any path that attempts TX?
2. Is the existing `MGMT_TXRX` management-frame submission path valid for this monitor peer and target firmware, or is monitor-mode TX explicitly unsupported by this datapath/firmware combination?
3. Can a safe readiness signal be exposed without polling or changing unrelated monitor lifecycle behavior?
4. Can the exceptional post-WMI error path in `wma_create_peer()` be fixed independently with a proper rollback, if its failure condition is genuinely reachable?

The next source check should trace monitor self-peer creation through datapath peer-map and the first monitor RX/TX consumers, with no speculative lifecycle changes. No kernel source files or device settings were changed.


## Stage 1 follow-up — monitor startup ordering and peer readiness boundary (2027-01-01)

The HDD monitor startup path was connected to the newly discovered SME creation call:

- `hdd_start_station_adapter()` calls `hdd_vdev_create()`.
- `hdd_vdev_create()` calls `sme_vdev_create()`.
- `sme_vdev_create()` creates the monitor self-peer through `mlme_vdev_self_peer_create()` before returning the vdev to HDD.
- The global-monitor open path then calls `hdd_set_mon_rx_cb()`; the SSR restore path for monitor similarly calls `hdd_start_station_adapter()` before `hdd_set_mon_rx_cb()`.
- `hdd_set_mon_rx_cb()` calls `cdp_vdev_register()`, then `cdp_peer_register()` for the monitor adapter's own MAC, and then `sme_create_mon_session()`. The source comment says the peer was created by the old WMA attach path; the current SME call above is the actual creation route.
- The previously traced `cdp_peer_register()` resolves an existing DP peer and changes its state; it does not create the peer. Its success therefore confirms that the host DP peer is present, not that firmware peer-ID mapping has completed.

The timing distinction is important: `wma_create_peer()` creates the object-manager and DP peer before sending `WMI_PEER_CREATE`, then calls `cdp_peer_setup()` and returns after command submission. The firmware HTT peer-map event is asynchronous. The existing `fw_create_pending` flag is cleared by that event, but no completion/wait primitive was found in the inspected path. Thus the host monitor RX callback registration can see the DP peer before the firmware peer map arrives. The safe point for management TX remains unproven.

A rollback defect is also visible in the exceptional `wma_create_peer()` branch: if `cdp_get_vdev_mac_addr()` returns NULL after WMI peer-create submission and `cdp_peer_setup()`, the function returns `QDF_STATUS_E_FAULT` without deleting the peer or decrementing `peer_count`. `sme_vdev_create()` then rolls back CSR and calls `wma_cleanup_vdev()`; that cleanup detaches the CDP vdev and releases its WMA reference, but does not remove this newly created peer. This is a concrete error-path leak if that NULL condition is reachable. It is separate from the normal monitor peer creation sequence and should be fixed with a narrowly scoped rollback after confirming the expected CDP vdev-MAC contract.

Next: inspect the peer-map-to-TX relationship for monitor mode and the target's explicit monitor TX restrictions. Do not add polling, a timer, or a second peer creation call. No kernel source files or device settings were changed.


## Stage 1 follow-up — monitor datapath peer representation audited (2027-01-01)

The current DP Wi-Fi 3.0 implementation clarifies why the explicit WMA self-peer creation is necessary:

- `dp_vdev_attach_wifi3()` has a special monitor branch: it installs the monitor vdev in `soc->vdev_id_map`, assigns `pdev->monitor_vdev`, and returns early. It skips the ordinary vdev-list/TX setup tail and the automatic self-peer creation call, which is STA-only.
- The explicit `wma_create_peer()` path calls `cdp_peer_create()`, which dispatches to `dp_peer_create_wifi3()`. That function allocates/inserts a DP peer in the vdev peer list and MAC hash, initializes its peer-ID slots to `HTT_INVALID_PEER`, and marks it as `vap_bss_peer` when its MAC equals the vdev MAC on a non-STA vdev (including monitor). The STA-only `vap_self_peer` assignment does not apply to monitor.
- The HTT peer-map handler later fills a peer-ID slot. Until then, the host peer exists and can be found by MAC, but it has no firmware peer ID. The peer-map event path clears `fw_create_pending`; it does not provide a completion primitive in the inspected code.
- This confirms the host-side monitor peer is intentionally represented as a BSS peer in DP, not as the STA-specific `vap_self_peer`. It does not prove that firmware peer mapping has completed before a given monitor operation.
- The DP data TX path uses peer-ID state for peer-based transmission. The management WMI TX path is separate and sends its management descriptor/frame using the vdev and descriptor context; whether the target firmware accepts the intended monitor-mode management TX remains a target-specific question, not established by host peer creation alone.

Updated direction: keep the existing SME/WMA self-peer lifecycle. Investigate whether monitor management TX is supported by this firmware and whether its completion/ownership semantics are reliable. Do not add another peer, force a peer ID, or use a guessed delay. No kernel source files or device settings were changed.


## Stage 1 follow-up — existing HTT management TX ownership and monitor-vdev compatibility (2027-01-01)

The no-WMI-service branch is not a custom injection mechanism: WMA calls `cdp_mgmt_send_ext()`. In the non-Lithium legacy OL datapath, this resolves to `ol_txrx_mgmt_send_ext()`:

- It looks up the requested datapath vdev by vdev ID and rejects only a missing vdev/parent pdev; it does not look up a peer.
- It sets `HTT_TX_EXT_TID_MGMT`, records the vdev ID, sets `tx_msdu_info.peer = NULL`, allocates a dedicated OL TX descriptor, sets the HTT frame type to management, and submits it through `htt_tx_send_nonstd()`.
- The legacy `ol_txrx_vdev_attach()` path accepts the vdev opmode, creates the HTT vdev, inserts it into the datapath vdev list, and records `pdev->monitor_vdev` in global-monitor conparam. No monitor-mode rejection was found in this attach/send function.
- For HTT management TX completion, `htt_t2h.c` dispatches `HTT_T2H_MSG_TYPE_MGMT_TX_COMPL_IND` to `ol_tx_single_completion_handler()` when management-over-WMI is disabled. The OL TX send path separately tracks host-download and firmware-completion references; the completion handler and download-done path converge on `ol_tx_desc_frame_free_nonstd()`, which unmaps and frees the original nbuf and returns the OL descriptor. This is a separate descriptor/ownership lifecycle from MGMT_TXRX's WMI descriptor pool.
- This means the existing legacy HTT route is a plausible monitor-vdev management TX transport that avoids the cfg80211 peer lookup and has its own descriptor lifetime. It is not proof that this particular firmware accepts arbitrary monitor-vdev management TX or that it provides OTA acknowledgement semantics for every frame.

### Important conditional build/fallback caveat

- WMA chooses WMI management TX only when the firmware advertises `wmi_service_mgmt_tx_wmi`; otherwise it calls `cdp_mgmt_send_ext()`.
- `cdp_mgmt_send_ext()` returns integer zero if the operation table or `txrx_mgmt_send_ext` callback is absent. WMA converts that zero into `QDF_STATUS_SUCCESS`. Thus a build with no registered HTT management-send implementation can falsely report acceptance without submitting a frame.
- The legacy OL implementation registers `ol_txrx_mgmt_send_ext` in its common ops table. The Lithium DP 3.0 implementation has no `txrx_mgmt_send_ext` assignment in the inspected `dp_main.c`; Kbuild excludes the legacy OL TXRX objects when `CONFIG_LITHIUM=y`. On such a build, the WMA fallback can therefore become a silent no-op if the firmware also lacks WMI management TX support.
- The repository's default profile sets `CONFIG_LITHIUM` for selected newer CNSS QCA6290/6390/6490/6750 targets; `CONFIG_ICNSS` separately enables HeliumPlus. This does not by itself prove the exact compile-time datapath selected in the user's installed kernel. The phone's SM7150/WLAN firmware identity is not enough to infer the build flag; the actual build config or a build artifact is needed.
- The existing HTT send API returns success after calling its non-standard send helper even though an immediate HTT submission failure is handled internally by freeing the descriptor. Therefore a successful return is only local acceptance, not proof of over-the-air transmission.

### Revised candidate direction

For the legacy OL datapath build, a narrowly scoped injection path could potentially submit the frame through the existing `cdp_mgmt_send_ext()` using the real monitor vdev ID, with ownership delegated to the existing OL/HTT descriptor lifecycle. This is preferable to the candidate's hidden helper-vdev, custom descriptor cache and timeout reaper. It still requires proof of the actual build mode, vdev registration, firmware acceptance, and shutdown/queue-drain behavior before implementation.

For a Lithium DP 3.0 build, do not assume that the HTT fallback exists. Confirm the WMI management-TX service bit at runtime; if absent and no DP 3.0 management-send operation exists, stop rather than treat the no-op fallback as transport.

Next checks: trace how the active kernel build selects Lithium versus legacy OL, then audit monitor-vdev stop/deinit against outstanding OL HTT management descriptors and queue cancellation. No kernel source files or device settings were changed.


## Stage 1 follow-up — repository's surya build configuration and vdev teardown (2027-01-01)

The actual checked-in NetHunter surya defconfig narrows the datapath question:

- `arch/arm64/configs/nethunter_surya_defconfig` selects `CONFIG_QCA_CLD_WLAN=y`, profile `default`, `CONFIG_ICNSS=y`, and `CONFIG_ICNSS_QMI=y`.
- It explicitly leaves `CONFIG_CNSS_QCA6290` and `CONFIG_CNSS_QCA6390` unset and has no enabled QCA6490/QCA6750 selection. The profile's `default_defconfig` sets `CONFIG_LITHIUM=y` only under those newer target selections; its `CONFIG_ICNSS` path enables `CONFIG_HELIUMPLUS`, not Lithium.
- Kbuild compiles the legacy `core/dp/txrx/ol_txrx.c`, `ol_tx.c`, `ol_tx_desc.c`, and `ol_tx_send.c` when `CONFIG_LITHIUM
e y`; it instead excludes those OL objects and builds DP 3.0 when Lithium is enabled.
- Therefore, **the repository's checked-in NetHunter surya build configuration selects the legacy OL/HTT management-send implementation**, making the peerless `ol_txrx_mgmt_send_ext()` route a real source-level candidate for this target build. This is not absolute proof of the currently installed crDroid kernel's build flags; a different build profile or external config override could change it.

### Outstanding TX during monitor-vdev teardown

The legacy OL vdev teardown is relatively clear:

- `ol_txrx_vdev_detach()` stops and frees the vdev's pause/bundle timers and queued data frames, removes the vdev from the pdev list, and calls `htt_vdev_detach()`.
- Before freeing the vdev object, it scans the pdev TX descriptor pool and sets `tx_desc->vdev = NULL` for descriptors that still point to the detaching vdev. This explicitly prevents asynchronous TX completion/free paths from dereferencing a freed vdev.
- The code explicitly permits outstanding TX frames to remain in flight; they are freed when the target sends their TX-completion message. It does not force-free them on ordinary vdev detach.
- The pdev-wide `ol_tx_free_descs_inuse()` emergency cleanup is only called during pdev pre-detach, with an explicit precondition that interrupts are off and lower-layer RX has stopped. It is not a per-vdev timeout/reaper.
- Consequently, an injection design using this existing OL descriptor pool must stop new submissions before monitor-vdev teardown and let outstanding descriptors complete naturally. It must not add a timer that frees a frame while firmware might still reference it. A missing firmware completion can retain a descriptor until pdev teardown; that is a leak/stall to detect and report, not permission to free DMA memory early.

This is a substantial improvement over the candidate patch's custom 256-slot cache and 2-second reaper: the legacy datapath already has a descriptor allocator, a two-reference download/target ownership model, HTT completion dispatch, and a vdev-detach guard for in-flight descriptors.

### Current assessment

The strongest next candidate is now a narrow monitor-vdev `cdp_mgmt_send_ext()`/OL-HTT submission path on the repository's legacy surya build, with its own OL descriptor lifecycle and no peer lookup. Remaining gates before implementation:

1. Confirm the installed kernel was built from this same non-Lithium configuration.
2. Confirm the target firmware accepts HTT management TX with the monitor vdev ID on this firmware release.
3. Define the injection queue's stop/drain boundary so no new submissions race vdev detach; rely on OL completion for in-flight buffer lifetime.
4. Verify immediate HTT send failure reporting, since `ol_txrx_mgmt_send_ext()` currently returns zero after its send helper even when the helper handles an immediate failure internally.

No kernel source files or device settings were changed.


## Stage 1 follow-up — legacy OL send acceptance and completion semantics (2027-01-01)

A closer pass through `ol_txrx_mgmt_send_ext()`, `ol_txrx_mgmt_send_frame()`, `ol_tx_send_nonstd()`, `htt_tx_send_nonstd()`, and the single-frame HTT completion handler adds several important qualifications:

- `ol_txrx_mgmt_send_ext()` rejects a missing vdev/pdev and rejects descriptor-allocation failure. It creates a management descriptor with `peer = NULL`, marks the packet as management, and calls `ol_txrx_mgmt_send_frame()`.
- `ol_txrx_mgmt_send_frame()` sets the channel frequency and calls `ol_tx_send_nonstd()`. The latter initializes two independent references: host download completion and target firmware TX completion. The original nbuf is unmapped/freed only after both references have been released, or on a reported send/download error.
- HTT's management TX completion indication is dispatched to `ol_tx_single_completion_handler()`; the descriptor's status is recorded and its target reference is released. The download-done callback releases the other reference. This confirms a real, pre-existing two-stage ownership model for legacy management TX.
- **The send API's return value is weaker than its name/comment suggests.** `ol_txrx_mgmt_send_ext()` stores the return from `ol_txrx_mgmt_send_frame()` in a local `result` variable but never uses it; it returns zero after calling the send path. `ol_txrx_mgmt_send_frame()` itself also returns zero after calling `ol_tx_send_nonstd()`. The latter can detect a synchronous `htt_tx_send_nonstd()` failure and free the descriptor/frame, but that failure is not propagated to the caller. Therefore WMA can report `QDF_STATUS_SUCCESS` even when the lower layer rejected the actual HTT submission.
- In this LL implementation, `htt_tx_send_nonstd()` delegates to `htt_tx_send_std()`; HTC packet allocation can fail, but after the packet is handed to `htc_send_data_pkt()`, the call returns success without an immediate HIF completion result. The asynchronous download callback remains part of the ownership lifecycle.
- The management TX completion request field is explicitly initialized to zero in `ol_txrx_mgmt_tx_desc_alloc()` for LL; the `HTT_TX_DESC_TX_COMP_SET` write is conditional on high-latency mode in `htt_tx_desc_init()`. The legacy LL code still expects the target's management TX completion indication to release its second descriptor reference. This needs to be verified against the target firmware's actual behavior; the host source alone cannot prove that this particular firmware will emit it for a monitor-vdev submission.
- The `do_tx_complete` member is set according to whether an OTA-ack callback is registered, but the inspected LL descriptor initializer does not encode that member into the LL HTT descriptor. Do not use that field as evidence that completion will or will not occur on this target without tracing the actual compiled LL code and firmware protocol.

### Design implication

The peerless OL/HTT route remains the best host-side candidate, but it is not yet safe to wire directly to the candidate injection queue. A safe integration must:
1. Use the actual monitor vdev ID and preserve the existing OL descriptor allocator.
2. Define an explicit management packet type value and register a completion callback only if the callback's global-per-pdev semantics are safe; the existing `tx_mgmt_cb` storage is one shared callback/context on the pdev, not per-descriptor.
3. Correct or wrap the misleading send return path so a descriptor-allocation failure is distinguishable from an accepted submission; synchronous HTT/HTC failures must be reported without double-freeing a buffer already consumed by the OL error path.
4. Track outstanding injection submissions separately for shutdown accounting, but never free their DMA buffers on a timer. Let the OL completion/download paths own freeing.
5. Verify monitor-vdev firmware completion on this firmware build before enabling the feature. A missing target completion would strand the OL descriptor's second reference until pdev teardown.

No kernel source files or device settings were changed.


## Stage 1 follow-up — MGMT_TXRX/legacy HTT completion ownership mismatch (2027-01-01)

The prior assessment that the existing HTT fallback could simply be reused through the ordinary WMA/MGMT_TXRX path is incorrect. The complete call and completion paths expose a descriptor leak and stale-buffer hazard:

1. `wlan_mgmt_txrx_mgmt_frame_tx()` in `umac/cmn_services/mgmt_txrx/dispatcher/src/wlan_mgmt_txrx_utils_api.c` takes a peer reference, allocates a MGMT_TXRX descriptor, stores the nbuf and callbacks, and calls the registered `mgmt_tx_send` op. On a successful return it deliberately leaves the descriptor and peer reference outstanding for the completion handler.
2. WMA's `wma_mgmt_unified_cmd_send()` uses WMI when `wmi_service_mgmt_tx_wmi` is advertised. Otherwise it calls `cdp_mgmt_send_ext()` and returns its status.
3. In the legacy OL/HTT fallback, `ol_txrx_mgmt_send_ext()` allocates a *different* OL TX descriptor, submits the same nbuf, and the HTT management completion indication is handled by `ol_tx_single_completion_handler()`. That handler releases the OL descriptor/buffer lifetime; it does not call `tgt_mgmt_txrx_tx_completion_handler()` or otherwise retire the MGMT_TXRX descriptor.
4. The WMA completion callback `wma_process_mgmt_tx_completion()` is registered for WMI management-TX completion events, not the legacy HTT event. No call site registering `ol_txrx_mgmt_tx_cb_set()` was found in the inspected WMA/HDD files.
5. Consequently, if this legacy fallback is exercised through the normal MGMT_TXRX send op and the HTT send returns success, the MGMT_TXRX descriptor remains `in_use`, retains its peer reference, and retains its nbuf pointer after OL/HTT has freed that nbuf. A later MGMT_TXRX vdev drain can then attempt to free the stale nbuf again. This is not merely a lost completion notification; it is a lifetime mismatch with a potential use-after-free/double-free during drain and eventual descriptor-pool exhaustion.

### Revised transport decision

- Do not use the normal `wlan_mgmt_txrx_mgmt_frame_tx()` -> WMA -> legacy HTT fallback for injection unless a completion bridge is designed and verified to retire both descriptor pools exactly once.
- A purpose-built injection entry point calling `cdp_mgmt_send_ext()` directly with the real monitor vdev ID could avoid allocating a MGMT_TXRX descriptor at all. In that design the OL/HTT descriptor remains the sole owner of the nbuf, but a dedicated completion/accounting contract is still needed if the caller requires per-frame status or queue-drain accounting.
- An alternative is an explicit bridge from the HTT completion path to the MGMT_TXRX completion handler using the stored MGMT_TXRX descriptor ID. This requires a well-defined error path for descriptor allocation/submission failures, correct callback/status semantics, and protection against double completion. It must not be improvised by reusing the existing global pdev callback without checking its registration and concurrency contract.
- The candidate patch's custom descriptor cache/reaper remains rejected.

This closes an important host-side gap, but firmware support for monitor-vdev management TX and the exact HTT completion behavior on the installed firmware are still unverified. No kernel source files or device settings were changed.


## Stage 1 follow-up — direct legacy datapath entry point (2027-01-01)

The direct-call option is now better defined, and the legacy host code contains a suitable existing primitive:

- The legacy OL datapath registers `ol_txrx_mgmt_send_ext` as the CDP `txrx_mgmt_send_ext` operation.
- Its signature takes the CDP SOC handle, **vdev ID**, nbuf, management type, rate selection, and channel frequency. It looks up the existing OL vdev by ID, allocates one OL management descriptor with `peer = NULL`, sets `HTT_TX_EXT_TID_MGMT`, and submits through `ol_txrx_mgmt_send_frame()`.
- That path does not allocate a MGMT_TXRX descriptor and does not require a peer object. This is a materially cleaner host-side candidate for raw monitor-frame transmission than the normal WMA/MGMT_TXRX route.
- The HTT management completion indication is dispatched to `ol_tx_single_completion_handler()` when management-over-WMI is disabled; the handler releases the OL descriptor through its normal two-reference lifetime. This completion path is independent of the optional pdev-level `tx_mgmt_cb` callbacks.
- `tx_mgmt_cb` is indeed a shared pdev-level callback/context pair. `ol_txrx_mgmt_send_ext()` sets `do_tx_complete` based on whether the OTA callback is registered, but the low-latency HTT descriptor initializer only writes the TX-completion-request bit for high-latency mode. The low-latency HTT completion handler nevertheless processes the management completion indication unconditionally when management-over-WMI is disabled. This makes the shared callback unsuitable as an assumed per-frame injection completion mechanism; do not register an injection-specific callback there without a separate concurrency/lifetime design.

### Direct-path caveats still open

1. `ol_txrx_mgmt_send_ext()` assigns the result of `ol_txrx_mgmt_send_frame()` but discards it and returns zero after descriptor allocation. The lower send helper is void and can clean up a failed HTT submission internally. The caller therefore cannot distinguish an accepted frame from a synchronous lower-layer failure using this return value. A wrapper must not treat zero as proof that firmware accepted or transmitted the frame.
2. The HTT event handler and OL completion code prove what the host expects and how it frees descriptors; they do **not** prove that this exact SM7150 firmware build emits the event for monitor-vdev management frames.
3. The monitor vdev must be present in the legacy OL vdev lookup table and have a valid channel/frequency at send time. The source's monitor-vdev attach registration and teardown ordering must be checked together with the target build's actual config.
4. Per-frame TX status/accounting would need a dedicated safe mechanism. The existing optional callback is pdev-global, not per descriptor; avoid callback replacement or shared-context races.
5. No runtime management-TX test has been performed or authorized.

### Current direction

Keep the direct `cdp_mgmt_send_ext()` / OL management-send route as the leading host-side design candidate, with no custom descriptor cache and no MGMT_TXRX descriptor allocation. Before any implementation, prove the monitor vdev is represented in the exact legacy datapath instance used by the running build, settle synchronous-send error semantics without double-free, and obtain firmware completion evidence. If firmware completion cannot be established safely, stop rather than add a timeout-based free.


## Stage 1 follow-up — direct CDP path has silent-success and callback constraints (2027-01-01)

Further inspection narrows the dedicated direct-datapath option, but it is not yet ready to implement:

- `cdp_mgmt_send_ext()` in `qca-wifi-host-cmn/dp/inc/cdp_txrx_cmn.h` returns integer zero when the CDP ops table or `txrx_mgmt_send_ext` callback is missing. Zero is success to WMA's `qdf_status_from_os_return()`. A direct caller must verify that the expected legacy OL ops are present; it cannot treat a zero return as proof that a packet was queued.
- The surya legacy OL implementation is present in the inspected source and registers `ol_txrx_mgmt_send_ext` in `ol_ops_misс` (source symbol `ol_ops_misc`). However, `ol_txrx_mgmt_send_ext()` itself allocates the OL descriptor and returns zero after calling `ol_txrx_mgmt_send_frame()`, without propagating that function's result. Its zero therefore means only that the code reached the post-allocation path, not that lower HTT submission succeeded.
- `cdp_mgmt_tx_cb_set()` configures a single pdev-wide `download_cb`, `ota_ack_cb`, and context in `pdev->tx_mgmt_cb`; the setter's `type` argument is range-checked but does not select a per-type callback slot. This is a shared mutable callback, not a per-injection registration.
- The OL download completion path calls that shared download callback for management descriptors. The HTT completion/refcount path remains responsible for eventual OL nbuf release. No callback registration call site was found in the inspected WMA/HDD entry files; a repository-wide call-site confirmation remains open.
- `do_tx_complete` is derived from whether the shared pdev OTA-ack callback is non-NULL. Thus enabling it for injection would affect the pdev-wide management-TX behavior and must not be done by casually installing a new callback. Firmware/HTT completion semantics for the installed firmware still need proof.

### Design consequence

A dedicated injection path may avoid the MGMT_TXRX descriptor leak, but must not rely on CDP's integer return as a reliable submit result and must not overwrite the global pdev callback. Before source changes, determine whether the legacy datapath can expose an injection-specific completion/status path without altering existing management TX users, and establish a safe way to report synchronous submission failure while preserving the OL descriptor's single-owner cleanup. If not, the direct path is also a no-go.


## Stage 1 follow-up — direct OL entry point constraints (2027-01-01)

Inspection of `core/dp/txrx/ol_tx.c` and `core/dp/txrx/ol_tx_send.c` narrows the direct-datapath option but does not yet validate it as a safe design.

- `ol_txrx_mgmt_send_ext()` accepts a real datapath vdev ID, allocates one OL management descriptor with `peer = NULL`, and calls the OL management-frame send routine. Calling this directly would avoid the extra MGMT_TXRX descriptor allocated by `wlan_mgmt_txrx_mgmt_frame_tx()`.
- The API currently ignores the return value from `ol_txrx_mgmt_send_frame()` and unconditionally returns 0 after descriptor allocation. A dedicated wrapper cannot treat that return as proof that HTT accepted the packet. This must be corrected with an explicit ownership/result contract, preserving the rule that the caller must not free a packet once OL has taken ownership.
- `ol_txrx_mgmt_tx_cb_set()` is not actually per-type in its implementation: although it accepts and bounds-checks `type`, it writes one pdev-wide `download_cb`, `ota_ack_cb`, and `ctxt` tuple. The download callback is read for every management descriptor on that pdev. Registering an injection-specific callback would therefore replace/affect the callback for unrelated management traffic and could introduce context lifetime races.
- The legacy descriptor path uses `pdev->tx_mgmt_cb.ota_ack_cb` to set `do_tx_complete`, while the observed low-latency download path invokes only the pdev-wide download callback. No safe per-injection completion/accounting hook has been established.
- Therefore the direct OL route is a plausible way to avoid the MGMT_TXRX double-ownership defect, but it is **not approved for implementation yet**. It still needs a safe per-descriptor completion/context design (or a justified no-callback design), synchronous submission failure reporting, and proven monitor-vdev/firmware completion semantics. Do not repurpose the shared pdev callback as an injection-only callback.

No source code or device configuration was changed.



## Runtime kernel provenance checkpoint (2027-01-01)

The installed device kernel was checked for the candidate injection functions and compared with the available recorded CI artifact. The candidate patch's presence on the `Test` branch is only a file-sharing/retrieval location; that branch was not intended to be the user's kernel build source, and no inference about the user's build process should be drawn from that branch's history.

### Device evidence

- Running release: `4.14.357-Nethunter`.
- Build banner reported: `root@htch-runtime`, Ubuntu clang 23.1.8 build `20261201074025+07d1eed783f3`, and `#2 SMP PREEMPT Fri Jan 1 02:55:48 EST 2027`.
- Running `/proc/config.gz` reports `CONFIG_QCA_CLD_WLAN=y`, `CONFIG_MODULES=y`, `CONFIG_KALLSYMS=y`, and `CONFIG_KALLSYMS_ALL=y`; `CONFIG_DEBUG_FS` is not set.
- `/proc/kallsyms` contains ordinary HDD symbols `hdd_open_adapter` and `hdd_hard_start_xmit`, but no `hdd_init_frame_injection`, `hdd_deinit_frame_injection`, or `hdd_monitor_mode_tx_inject`.
- Because all-symbol kallsyms is enabled and ordinary HDD symbols are visible, the missing candidate-specific functions are strong evidence that the candidate implementation is not linked into the running image. This is not absolute proof against unusual symbol elimination or renaming.

### Available CI artifact (comparison only)

- Recorded successful kernel build run `52984531481` used branch `rebase-2-electric-boogaloo`, head `0332e6ec716c942665567c2caab4aab9642a3e98`, and produced `surya_nethunter_20261231-ksunext-builtin.zip`.
- The artifact's embedded kernel banner identifies `runner@ip-10-0-129-208`, clang build `20261215074230+8bd1f7f0e771`, and `#1 SMP PREEMPT Thu Dec 31 15:05:10 UTC 2026`. This differs from the installed device kernel's host, clang build ID, timestamp, and build number, so the installed image is not byte-identical to that artifact.
- This artifact is only a comparison point. It does not establish which checkout or build process produced the installed device image.

### Current conclusion and next evidence needed

The exact source revision used for the installed kernel remains unidentified. The runtime symbol check suggests the candidate injection implementation is absent, but we must establish the actual build provenance before attributing that to a particular branch or checkout. The next useful evidence is the precise source commit and working-tree state used for the installed image, or the build log/artifact corresponding to its distinct build banner.

No kernel source or device settings were changed during this checkpoint.


## Legacy management callback ownership audit

The legacy OL datapath exposes `txrx_mgmt_tx_cb_set` through the CDP operations table. Its implementation, `ol_txrx_mgmt_tx_cb_set()` in `core/dp/txrx/ol_tx.c`, writes a single pdev-wide tuple: `download_cb`, `ota_ack_cb`, and `ctxt`. It does not provide per-vdev, per-frame, or injection-specific callback registration, and the assignments are not protected by a lock in this implementation.

The legacy management-send path consults the shared `ota_ack_cb` to decide whether to request target TX completion. On descriptor cleanup, a non-null OTA callback receives the management nbuf; otherwise the ordinary completion cleanup frees it. Thus callback registration changes both completion behavior and buffer ownership. An injection implementation must not overwrite this pdev-wide tuple or assume it owns the callback's nbuf without an explicit integration contract.

The callback setter is exposed in the OL ops table and wrapped by `cdp_mgmt_tx_cb_set()`. Repository code search did not return any call sites for `cdp_mgmt_tx_cb_set`, `ol_txrx_mgmt_tx_cb_set`, `txrx_mgmt_tx_cb_set`, `ota_ack_cb`, or `tx_mgmt_cb`. This is not sufficient proof that no call site exists: the available code-search index may be incomplete. Registration and teardown ownership therefore remain unresolved. Do not conclude that the callback is unused or safe to claim until a repository-wide source search or direct call-site trace confirms it.

**Audit consequence:** the legacy callback route is not currently an approved injection design. Continue tracing registration and teardown, and separately verify whether ordinary management TX requests target completion and who owns the nbuf on each completion/error path. No kernel source changes are authorized by this finding.


## Stage 1 follow-up — WMI management-TX DMA ownership contract (2027-01-01)

The baseline WMI implementation confirms the ownership boundary for the candidate's direct WMI submission:

- `wmi_mgmt_unified_cmd_send()` is a thin dispatch to the registered `send_mgmt_cmd` operation. In the non-`CONFIG_HL_SUPPORT` TLV implementation, `send_mgmt_cmd_tlv()` maps `param->tx_frame` with `qdf_nbuf_map_single(..., QDF_DMA_TO_DEVICE)`, writes that DMA address into the WMI command, and calls `wmi_unified_cmd_send()`.
- On a synchronous failure after mapping, the TLV function unmaps `param->tx_frame` and frees the separate WMI command buffer. On success, it returns without unmapping the frame. The frame therefore remains mapped for asynchronous target access; success is command-transport acceptance, not firmware TX completion.
- `wmi_unified_cmd_send_fl()` submits the separate WMI command buffer through `htc_send_pkt()`. It returns success after HTC accepts the command packet, not after the firmware has completed the management-frame transmission.
- The normal WMA completion path, `wma_process_mgmt_tx_completion()`, retrieves the original nbuf from the MGMT_TXRX descriptor, unmaps it in the non-HL build, and then calls `mgmt_txrx_tx_completion_handler()` to invoke callbacks and retire the descriptor. That is the established lifetime chain the candidate bypasses.
- The candidate's direct WMI injection path does not allocate a MGMT_TXRX descriptor and instead retains the mapped nbuf in its custom debug cache. Its cache/reaper/slot-reuse code therefore assumes responsibility for the exact asynchronous DMA lifetime normally owned by MGMT_TXRX. The already-identified fast-completion race, unsynchronized cache access, and timeout-based free are consequently critical ownership defects, not merely logging/cache bugs.
- The `CONFIG_HL_SUPPORT` branch differs: it copies frame bytes into the WMI command and does not map `tx_frame` in this function. The exact target build's HL selection must be checked before applying the non-HL DMA details to a compiled image; the source-level candidate must nevertheless provide a correct ownership model for the active configuration.

**Decision:** do not use the return from `wmi_mgmt_unified_cmd_send()` as a completion signal and do not free/unmap the candidate nbuf on send return. The custom injection route remains rejected until it has a real completion/cancellation/quiescence contract and a synchronized single-owner state machine. No kernel source files or device settings were changed.
