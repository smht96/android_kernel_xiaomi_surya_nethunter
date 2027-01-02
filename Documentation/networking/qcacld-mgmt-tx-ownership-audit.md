# QCACLD management-TX buffer ownership and teardown audit

> **SUPERSEDED / HISTORICAL (2027-01-02):** this document describes an
> earlier state. Current state, issue status and blockers live in
> `qcacld-mgmt-tx-issue-ledger.md` (branch
> `qcacld-hidden-sta-hardening-2`); C2/H9/H13/M11 are unresolved and
> injection is NOT READY. Do not follow instructions below without
> checking them against the ledger.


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

## State machine, pool lifetime, drain and accessor hardening

A later review found the first quarantine implementation
defective: quarantined descriptors were restored `in_use=true,
completing=false` (still claimable), `desc_put()` returned them
to the free list, the bitmap was unsynchronised, accounting was
inconsistent, and deinit removed quarantined descriptors from a
free list they were never on. It also identified a pool/context
lifetime race (completion claimed, pdev close skipped it,
teardown freed context/pool, completion resumed into freed
memory), a vdev-drain peer race, and unlocked accessors. The
corrections below replace that implementation.

### Descriptor state machine

Explicit states, all transitions under `desc_pool_lock`:
`FREE -> ACTIVE -> COMPLETING -> FREE`, plus terminal
`QUARANTINED`. Submission populates every field under the lock
before publishing ACTIVE. Claim succeeds only from ACTIVE and
moves to COMPLETING with a snapshot; callbacks run outside the
lock by the single winner. Synthetic retirement moves
COMPLETING -> QUARANTINED (persistent ID set under its own
lock, pool accounting under the pool lock); `desc_put()` then
only clears fields, never reinserting into the free list.
Pool init restores quarantined IDs as QUARANTINED, off the free
list and unclaimable by stale completions. Deinit handles each
state separately; ACTIVE/COMPLETING at deinit leak their
nbuf/peer reference deliberately and loudly rather than
unmap/free without a DMA fence. Descriptor-ID bounds are
checked at every public accessor and completion entry.

Race interleavings: firmware-first — WMA claim wins
(ACTIVE->COMPLETING), unmaps, retires to FREE; synthetic claim
fails and touches nothing. Pdev-close-first — admission closes,
in-flight users drain, synthetic claim wins, ID quarantines,
buffer orphans; a late firmware completion is rejected at
admission before unmap, and after reopen its claim fails
against QUARANTINED.

### Pool/context lifetime

Admission gate plus in-flight user count: every submission,
completion claim and accessor first takes a lifetime reference
atomically with context fetch (ctx lock -> pool lock ordering);
claim transfers the reference to the snapshot and retire
releases it after `desc_put()`. Pdev close and pool deinit
close admission and sleep on an event (no locks held, no
timeout-based correctness) until admitted users finish, before
synthetic retirement or freeing pool/lock/context. Context
detach closes admission under the same lock that admits users,
so entrants either hold a reference teardown waits for or are
rejected. Pdev open reopens admission; quarantined IDs stay
quarantined.

### Vdev drain

`wlan_mgmt_txrx_vdev_drain()` has no in-tree callers. It is
synthetic retirement for target-down without completions, not
an ordinary-shutdown path: drained buffers orphan and IDs
quarantine permanently, because vdev stop is not a proven DMA
fence. Vdev identity is matched atomically inside the claim
against the descriptor's stored vdev pointer/id under the pool
lock; the stored peer is never dereferenced before the claim,
eliminating the lookup-vs-completion peer race. Generic
callbacks do not receive orphaned buffers; only the helper
callback retires through the canonical `(NULL, true)`
accounting notification.

### Accessors

`get_nbuf`/`get_peer`/`get_vdev_id` (and lmac_if wrappers) are
locked, bounds-checked and ACTIVE-only, rejecting FREE,
COMPLETING and QUARANTINED. `get_peer` returns a new
`WLAN_MGMT_NB_ID` reference taken under the pool lock (lock
order pool -> peer object); caller releases it. `get_nbuf`
returns a borrowed pointer with no ownership — caller must not
free or retain it; the lmac_if fallback no longer frees through
it. `get_vdev_id` returns a value copy.

### DMA quiescence verdict (unchanged, restated)

SNOC bus ops register `hif_reset_soc = hif_dummy_reset_soc`, a
no-op; `hif_ahb_device_reset()` is not the surya path and must
not be cited as a fence. Also not proven fences: HTC/CE queue
cleanup, graceful suspend alone, ICNSS crash/shutdown alone,
firmware-down alone, vdev stop. Buffers therefore stay
orphaned/quarantined until a real guarantee is established in
source. No timeout reaper or custom cache transplant is used.
This remains unprovable from host source alone and is a
blocker, with firmware-completion emission for helper
submissions, before any device TX testing.

### Review follow-up: reopen race, get_nbuf, quarantine scope, lock init

Pool reopen / drained event: the lost-wakeup race was real at
code level. Reopen cleared `closing`, dropped the pool lock, then
reset `users_drained`; a concurrent close plus last-user signal
in between could be cleared by that reset, hanging the closer.
Whether HDD/dispatcher lifecycle actually runs pdev open/close
concurrently was not proven, so the protocol was fixed rather
than relying on lifecycle serialization. Now only the
open->closing transition (in close-and-drain or detach) resets
the event, under the pool lock atomically with setting
`closing`; `ctx_put` signals only on a 1->0 decrement observed
while closing under the same lock, so reset strictly precedes
any signal of that cycle. A second concurrent closer does not
reset. Reopen never touches the event and refuses admission
while `teardown_in_progress` (set by close/detach, cleared by
`pool_close_complete()` after pdev-close synthetic retirement),
so reopen cannot race retirement. Detach applies the same
reset discipline, preventing deinit waiting on a stale signal
from an earlier cycle. No sleeping under spinlock:
`qdf_event_reset` is INIT_COMPLETION plus flag stores.

`get_nbuf`: the borrowed-pointer accessor was not lifetime-safe
(concurrent completion could claim and free the buffer after
the accessor dropped the pool lock; calling it "borrowed" does
not keep it alive, and there is no refcount to take without
racing that free). Caller audit found no dereferencing in-tree
caller: the only use was the lmac_if no-handler fallback
discarding the result. The whole chain was therefore removed
(core accessor, tgt_api wrapper, lmac_if ops field/wrapper/
registration); buffer ownership is via single-winner claim.

Quarantine scope: objmgr supports up to `WLAN_UMAC_MAX_PDEVS`
pdevs (surya Kbuild defaults `WLAN_MAX_PDEVS=1`, not relied
upon). The persistent bitmap is now per pdev ID, so concurrent
pdevs cannot consume each other's descriptor IDs; sequential
pools reusing a pdev ID intentionally inherit quarantine (the
stale-completion case). Out-of-range pdev ID fails safe
(all IDs treated quarantined, assertion).

Static lock initialization: quarantine, ctx and orphan locks
were lazily created behind unsynchronized boolean flags — two
concurrent first users could both create, and a reader could
observe ready before lock init was visible. They now initialize
once in `wlan_mgmt_txrx_init()` (dispatcher init, serialized)
before any objmgr handler registration; ready flags are
assertions of that ordering, not synchronization. Re-init is a
no-op; locks/bitmaps/orphans persist intentionally.

Duplicate `wlan_mgmt_txrx_main_i.h` include removed.

No build was performed for this follow-up (explicit instruction:
kernel not ready yet); validation is source reasoning plus
`git diff --check`. Compilation, firmware completion emission,
monitor RX non-interference, SSR and DMA quiescence remain
unverified; SNOC `hif_reset_soc` dummy verdict unchanged.

### Review follow-up: ctx_put drain-event lifetime race

`wlan_mgmt_txrx_ctx_put()` decremented `active_users` under
`desc_pool_lock`, unlocked, and only then called
`qdf_event_set(users_drained)`. That split was a lifetime race:
teardown could observe zero users and proceed (up to event/pool
destruction in deinit) while the old `ctx_put()` had not yet
touched the event, and a delayed signal could cross a
close/reopen/close sequence and wake the second teardown while
a new user was still active.

Fix: the zero-transition `qdf_event_set()` now executes inside
the same `desc_pool_lock` critical section, immediately after
the decrement. Safety of signalling under the spinlock is
proven from source: `qdf_event_set()` (`qdf/linux/src/
qdf_event.c`) stores `done=true` and calls `complete()`;
`complete()` (`kernel/sched/completion.c`) is
`spin_lock_irqsave` on the completion wait lock, a counter
increment and `__wake_up_locked()` — non-sleeping, no
allocation, IRQ-safe. QDF itself already calls
`qdf_event_set()` under a spinlock in
`qdf_complete_wait_events()`. Lock order is pool lock ->
completion wait lock; event waiters never hold the pool lock,
so no reverse ordering exists. `ctx_put()` callers (WMA
completion, submission, drain, accessors) may run in softirq
context; `complete()` is safe there and the pool lock is
already taken with `_bh` variants.

Interleaving analysis (why the reported sequence is now
impossible): old final user exits -> first close completes ->
pool reopens -> new user enters -> second close begins -> old
signal arrives. The signal is no longer a separate step that
can be delayed: it executes before `ctx_put()` releases the
pool lock, and close, reopen, reset and detach all require
that same lock. Hence the signal is totally ordered before
reopen can even begin; by the time a new user is admitted the
old signal has already been delivered, and the second close's
open->closing reset (under the lock) clears it before any
signal belonging to the second cycle can occur. There is no
pending old signal left to arrive late. Symmetrically,
teardown observing zero users under the lock implies the final
`ctx_put()` critical section — signal included — has already
completed, so deinit cannot destroy the event under a
still-signalling user; and the woken teardown must still take
the pool lock (close_complete/reopen/deinit) before touching
pool state.

`pool_close_and_drain()` audit: reset only on the
open->closing transition under the lock; `wait_needed` sampled
under the lock; if users were already zero while closing, the
final signal was delivered inside that user's critical section
before the lock was released, so skipping the wait is correct;
if users remain, the cycle's signal cannot precede the reset
(it requires `closing` observed under the lock) and cannot be
lost. `ctx_detach()` audit: same reset discipline under ctx ->
pool lock order, `teardown_in_progress` set so the pool never
reopens; deinit re-enters `pool_close_and_drain()` (closing
already set, no second reset), waits, then takes the pool lock
before freeing pool/event/lock — serialized after the final
`ctx_put()`.

No runnable concurrency test exists in-tree for this protocol
and no build was authorised for this follow-up; validation is
the interleaving analysis above plus `git diff --check`.
Compilation and runtime behaviour remain unverified. DMA
policy unchanged: orphans/quarantine retained, no timeout
freeing, SNOC dummy-reset verdict unchanged.
