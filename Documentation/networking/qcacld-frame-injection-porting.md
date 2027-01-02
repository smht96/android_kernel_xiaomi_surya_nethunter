# QCACLD Internal Management-Frame Injection — Implementation Handoff

> **SUPERSEDED / HISTORICAL (2027-01-02):** this document describes an
> earlier state. Current state, issue status and blockers live in
> `qcacld-mgmt-tx-issue-ledger.md` (branch
> `qcacld-hidden-sta-hardening-2`); C2/H9/H13/M11 are unresolved and
> injection is NOT READY. Do not follow instructions below without
> checking them against the ledger.


**Read this document before changing code.** It is the project brief and execution instruction for an AI/code agent taking over the implementation. It consolidates the goal, repository state, known findings, reference implementations, exact source paths, safety constraints and completion criteria.

Last handoff refresh: 2027-01-01.

## 1. Mission

Complete a working, maintainable internal Wi-Fi management-frame injection implementation for **Poco X3 NFC (surya, Qualcomm SM7150 / Snapdragon 732G)** using its Qualcomm qcacld-3.0 driver and the firmware shipped for the target ROM.

This is not a greenfield feasibility exercise. Internal QCACLD injection is publicly listed as working on a PixelOS Android 16 QPR2 NetHunter kernel for surya:

- PixelOS/NetHunter surya kernel: https://github.com/dr1408/kernel_xiaomi_surya_16
- Official NetHunter MR identifying the kernel and listing "qcacld injection working": https://gitlab.com/kalilinux/nethunter/build-scripts/kali-nethunter-kernels/-/merge_requests/451
- Official NetHunter kernel catalog: https://nethunter.kali.org/kernels
- Published hidden-STA technical explanation: https://medium.com/h7w/they-said-packet-injection-on-qcacld-3-0-was-impossible-i-proved-them-wrong-588fa55ee702
- SM8150 implementation commit: https://github.com/Loukious/android_kernel_xiaomi_sm8150/commit/65c6a05ecd9b25ebf0742d39987c6a8a042227f1

Treat this as strong evidence of feasibility and a source-porting task. Do not waste the session re-proving that injection is possible. However, do not assume the reference implementation is automatically safe or directly compatible with this branch: inspect the actual code and establish what was built and tested.

**Primary objective:** identify the smallest safe implementation that reproduces the working surya behavior in this repository, then implement and validate it.

## 2. Target repository and branch — strict rules

Target repository:
https://github.com/smht96/android_kernel_xiaomi_surya_nethunter

Work branch:
`qcacld-hidden-sta-implementation`

Baseline:
`0332e6ec716c942665567c2caab4aab9642a3e98`

Known latest implementation commit at handoff:
`abd87cc9f356c94b53b04f4a6f8d618b8d278bec`
(`qcacld: handle timed-out helper VDEV start during teardown`)

These are historical handoff anchors; **verify the live branch head and working tree before doing anything**.

Rules:
- Work only on `qcacld-hidden-sta-implementation`.
- Preserve all valid existing work and history.
- Do not reset, force-push, overwrite, or discard unrelated changes.
- The candidate patch is on a separate `Test` branch and was uploaded for review only. Do not merge it or use it as the implementation base.
- Do not change the baseline branch.
- Make coherent commits on the implementation branch.
- Do not build, flash, or perform device/over-the-air TX testing unless separately authorized.
- No claim of success without an actual source diff, commit, or executed test.

## 3. Reference repositories to inspect

### A. Exact surya / PixelOS Android 16 QPR2 reference — highest priority

Repository:
https://github.com/dr1408/kernel_xiaomi_surya_16

The NetHunter catalog/MR identifies this as the Poco X3 NFC PixelOS Android 16 QPR2 kernel and explicitly lists QCACLD injection. The repository currently reports `lineage-23.2` as its default branch, while the NetHunter MR/catalog may reference `main`; inspect branch refs and history rather than assuming branch names are stable.

Inspect these exact paths first:

**HDD / monitor TX path**
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_frame_inject.c`
- `drivers/staging/qcacld-3.0/core/hdd/inc/wlan_hdd_frame_inject.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_frame_inject_integration.c`
- `drivers/staging/qcacld-3.0/core/hdd/inc/wlan_hdd_frame_inject_integration.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_frame_validate.c`
- `drivers/staging/qcacld-3.0/core/hdd/inc/wlan_hdd_frame_validate.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_rx_monitor.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_tx_rx.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_main.c`
- `drivers/staging/qcacld-3.0/core/hdd/inc/wlan_hdd_main.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_cfg80211.c`

**WMA / management TX / firmware integration**
- `drivers/staging/qcacld-3.0/core/wma/src/wma_frame_inject.c`
- `drivers/staging/qcacld-3.0/core/wma/inc/wma_frame_inject.h`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_mgmt.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_data.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_dev_if.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_main.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_utils.c`

**Build/configuration**
- `drivers/staging/qcacld-3.0/Kbuild`
- `drivers/staging/qcacld-3.0/Kconfig`
- `drivers/staging/qcacld-3.0/configs/default_defconfig`
- Root `Kconfig`, `Makefile`, and any surya defconfig/config fragments changed by the reference implementation.

Also inspect the reference repository's full commit history and blame for these files. Identify the exact commits that introduced injection, subsequent fixes, and the exact build configuration used by the NetHunter PixelOS kernel. Do not assume every file named "frame_inject" is required; determine the minimal runtime path.

### B. SM8150 published implementation

Repository:
https://github.com/Loukious/android_kernel_xiaomi_sm8150

Anchor commit:
https://github.com/Loukious/android_kernel_xiaomi_sm8150/commit/65c6a05ecd9b25ebf0742d39987c6a8a042227f1

This commit is described as adding monitor-mode injection, a validation framework, WMA injection queue/completion handling, monitor netdev TX, sequence/QoS preservation, session management, vendor controls and descriptor robustness. It changes many files and is a large patch; **do not cherry-pick the entire commit**.

Inspect at least:
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_frame_inject.c`
- `drivers/staging/qcacld-3.0/core/hdd/inc/wlan_hdd_frame_inject.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_frame_inject_integration.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_frame_validate.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_tx_rx.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_rx_monitor.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_main.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_frame_inject.c`
- `drivers/staging/qcacld-3.0/core/wma/inc/wma_frame_inject.h`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_mgmt.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_dev_if.c`
- `drivers/staging/qcacld-3.0/core/dp/txrx/ol_tx.c`
- `drivers/staging/qcacld-3.0/core/dp/txrx/ol_tx_desc.c`
- `drivers/staging/qcacld-3.0/core/dp/txrx/ol_txrx.c`
- `drivers/staging/qcacld-3.0/core/dp/txrx/ol_txrx_flow_control.c`
- `drivers/staging/qcacld-3.0/Kbuild`
- `drivers/staging/qcacld-3.0/configs/default_defconfig`

Compare the exact functions and data structures against the surya reference and target branch. Separate necessary injection changes from unrelated antenna-diversity, config, API or SoC changes.

### C. Qualcomm QCACLD source reference

Repository:
https://github.com/resident-nokia/qcacld-3.0

Inspect relevant history/tags and source for the common Qualcomm management-TX path, WMI and MGMT_TXRX behavior. This is a code reference, not proof that its version matches our target. Establish the qcacld lineage/version in each repository before comparing structures or applying code.

### D. Other surya implementation reference

SpiderBlood kernel:
https://github.com/cr4sh-me/android_kernel_xiaomi_surya

This repository advertises internal QCACLD monitor mode and packet injection for surya. Inspect its actual branch, commits and relevant qcacld diff as an additional device-specific reference. Treat it as corroborating evidence, not as an automatic source of truth.

### E. NetHunter integration references

- NetHunter kernel catalog: https://nethunter.kali.org/kernels
- NetHunter build-script MR for surya-16: https://gitlab.com/kalilinux/nethunter/build-scripts/kali-nethunter-kernels/-/merge_requests/451
- NetHunter build scripts repository: https://gitlab.com/kalilinux/nethunter/build-scripts/kali-nethunter-kernels

Read the MR's changed files, source branch, pipeline/config and build integration. Establish whether the advertised PixelOS build actually uses the referenced kernel branch and which configuration enables QCACLD injection.

## 4. Target branch source files to read

Read the full functions and their callers/callees, not only grep snippets.

### HDD monitor and TX integration
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_main.c`
- `drivers/staging/qcacld-3.0/core/hdd/inc/wlan_hdd_main.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_tx_rx.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_rx_monitor.c`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_rx_monitor.h`
- `drivers/staging/qcacld-3.0/core/hdd/src/wlan_hdd_cfg80211.c`
- Relevant monitor netdev creation, registration, open, stop, close, destroy and `net_device_ops` definitions.

### WMA and management TX
- `drivers/staging/qcacld-3.0/core/wma/src/wma_mgmt.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_dev_if.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_data.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_main.c`
- `drivers/staging/qcacld-3.0/core/wma/src/wma_utils.c`
- `drivers/staging/qca-wifi-host-cmn/umac/cmn_services/mgmt_txrx/dispatcher/src/wlan_mgmt_txrx_utils_api.c`
- `drivers/staging/qca-wifi-host-cmn/umac/cmn_services/mgmt_txrx/dispatcher/inc/wlan_mgmt_txrx_utils_api.h`
- `drivers/staging/qca-wifi-host-cmn/target_if/mlme/vdev_mgr/src/target_if_vdev_mgr_tx_ops.c`

Locate the real `wmi_mgmt_params` definition and the exact mgmt-TX callback signatures in the headers used by this branch. Never invent types or API names.

### Existing helper VDEV work — inspect before changing
- `drivers/staging/qca-wifi-host-cmn/umac/cmn_services/obj_mgr/inc/wlan_objmgr_vdev_obj.h`
- `drivers/staging/qca-wifi-host-cmn/umac/mlme/include/wlan_vdev_mlme.h`
- `drivers/staging/qca-wifi-host-cmn/umac/mlme/mlme_objmgr/dispatcher/src/wlan_vdev_mlme_main.c`
- `drivers/staging/qca-wifi-host-cmn/umac/mlme/vdev_mgr/core/src/vdev_mlme_sm.c`
- `drivers/staging/qca-wifi-host-cmn/umac/mlme/vdev_mgr/dispatcher/inc/wlan_vdev_mlme_api.h`
- `drivers/staging/qca-wifi-host-cmn/umac/mlme/vdev_mgr/dispatcher/src/wlan_vdev_mlme_api.c`
- `drivers/staging/qcacld-3.0/components/mlme/core/src/wlan_mlme_vdev_mgr_interface.c`
- `drivers/staging/qcacld-3.0/components/pmo/core/src/wlan_pmo_suspend_resume.c`
- `drivers/staging/qcacld-3.0/core/sme/inc/sme_api.h`
- `drivers/staging/qcacld-3.0/core/sme/src/common/sme_api.c`
- `drivers/staging/qcacld-3.0/core/sme/src/csr/csr_api_roam.c`

Inspect the current branch's full diff against baseline before assuming any described helper function or behavior is present.

### Radiotap and 802.11 definitions
- `include/net/ieee80211_radiotap.h`
- `include/linux/ieee80211.h`
- `Documentation/networking/radiotap-headers.txt`
- `Documentation/networking/mac80211-injection.txt`

The kernel is based on Linux 4.14. Do not assume modern radiotap iterator APIs exist. Compare the reference parser and validate every length, alignment and field access against the headers actually in this tree.

### Build integration
- `drivers/staging/qcacld-3.0/Kbuild`
- `drivers/staging/qcacld-3.0/Kconfig`
- `drivers/staging/qcacld-3.0/configs/default_defconfig`
- surya device defconfig and kernel configuration fragments.
- `drivers/staging/qca-wifi-host-cmn/Makefile` and related build files if changed by the selected design.

## 5. Architecture: compare, do not assume

The Medium article describes a **hidden STA VDEV** technique:
1. Create a hidden STA VDEV in firmware.
2. Create/map a firmware self-peer.
3. Intercept management-TX metadata for frames originating from the monitor interface.
4. Rewrite the TX VDEV ID to the hidden STA VDEV ID, allowing firmware validation to accept the frame.

The article describes direct WMI VDEV create/start during initialization and a firmware-mapped self-peer. It is not necessarily identical to the current host-managed helper implementation.

Our branch has pursued an object-manager-managed helper VDEV with explicit MLME/SME lifecycle. Determine whether this is necessary for the qcacld version in this tree, or whether it adds complexity not present in the proven surya implementation.

**Do not decide from the article alone.** Inspect the exact PixelOS/surya source and the SM8150 commit. Compare:
- Who creates the hidden VDEV: HDD, SME, MLME, WMA, or an initialization interception hook?
- Is it represented by a host object-manager VDEV or firmware-only?
- How is the STA self-peer created and mapped?
- What firmware event establishes readiness?
- How is the helper VDEV ID stored and protected against stale use?
- Where is monitor TX intercepted?
- Is the management frame sent through MGMT_TXRX, a WMA injection queue, or another existing path?
- Who owns the skb/nbuf and DMA mapping at every step?
- How are completion, timeout and teardown handled?
- Does the target firmware/SoC require a different VDEV type or metadata?
- What parts of the reference commit are unrelated to injection?

Produce a comparison table before selecting the implementation:

| Concern | PixelOS/surya reference | SM8150 reference | Current target branch | Decision |
|---|---|---|---|---|

Choose the smallest implementation that matches the working surya reference and is compatible with this branch. Preserve valid work, but remove or simplify unnecessary helper lifecycle work only when the reference source proves it is redundant and the alternative is demonstrably safe.

## 6. Known findings and safety constraints

These findings came from earlier source investigation; verify them against the live branch and references.

### MGMT_TXRX ownership
- `wlan_mgmt_txrx_mgmt_frame_tx()` obtains a peer reference, resolves the VDEV, allocates a normal management-TX descriptor and stores the nbuf, callback/context, peer and VDEV ID.
- If submission fails, the descriptor is returned and the caller retains the nbuf.
- On successful submission, descriptor and nbuf remain owned by the completion lifecycle.
- WMA/WMI completion resolves by descriptor ID, unmaps DMA and calls the MGMT_TXRX completion handler.
- Completion correlation is by descriptor ID; no generation counter was found.
- A synthetic descriptor drain is not proof that firmware can no longer deliver a late completion.
- Do not recycle descriptors while firmware could still send late completions.

### STA self-peer
- DP STA VDEV attach automatically creates a self-peer.
- DP STA VDEV detach automatically deletes that self-peer. Avoid double creation/deletion.
- Determine from the reference and target source whether firmware PEER_MAP is required before management TX and exactly how readiness is established.
- Do not add an invented wait for PEER_MAP.

### Helper lifecycle
The previous design work found:
- The helper needs a real object-manager VDEV if using the host-managed approach.
- Its marker must exist in VDEV create parameters before MLME ops registration.
- It must not become an ordinary associated STA or user-visible netdevice.
- Helper-specific callbacks must bypass legacy WMA/STA stop paths that assume a BSS peer.
- Use the normal VDEV teardown path if using host object-manager lifecycle.
- A timeout is not proof of firmware teardown or DMA quiescence.

### Firmware and descriptor safety
- No source-verified guarantee has yet been established that VDEV_STOP or VDEV_DELETE fences outstanding management-TX DMA.
- Never synthesize completion and reuse a descriptor merely because a timeout elapsed.
- Stop admitting TX before teardown.
- Track admitted/in-flight frames and keep callback context alive until every terminal completion is accounted for.
- If the firmware/transport cannot prove quiescence, fail or defer teardown safely; do not free memory that firmware or callbacks might still reference.
- Make SSR and driver unload paths safe.

## 7. Required implementation stages

Do not stop after analysis. Work through these stages in the same active execution session, making source changes and commits.

### Stage 1 — Establish the working reference
- Inspect PixelOS/surya kernel branch and exact commits.
- Inspect NetHunter MR and build config.
- Inspect SM8150 implementation commit and relevant history.
- Inspect SpiderBlood as corroboration.
- Establish qcacld versions and firmware assumptions.
- Produce the comparison table and choose the correct porting route.

### Stage 2 — Reconcile current branch
- Inspect branch head, status and complete diff against baseline.
- Map each existing helper VDEV change to the selected reference design.
- Keep valid work; identify redundant, incomplete or unsafe work.
- Audit the latest START-progress timeout/event handling against the actual state machine.

### Stage 3 — Implement core hidden-STA mechanism
Implement the exact proven hidden-STA creation and self-peer readiness mechanism, adapted to the target branch. Do not introduce direct raw WMI if the reference uses a safer existing layer, and do not force the object-manager route if the proven surya implementation does not need it. Keep all VDEV and peer references valid.

### Stage 4 — Implement monitor TX path
- Identify the actual monitor netdev and its `net_device_ops`.
- Connect `ndo_start_xmit` or the reference's actual interception point.
- Parse/validate radiotap and 802.11 header safely.
- Route only supported management frames through the hidden STA mechanism.
- Preserve sequence/QoS/header fields as the reference requires.
- Follow skb/nbuf ownership contract on success, busy and error.
- Never send via the monitor VDEV if firmware rejects that VDEV ID.

### Stage 5 — Completion and teardown
- Reuse the reference's proven completion lifecycle where compatible.
- Establish exact descriptor/DMA ownership.
- Prevent new TX during teardown.
- Account for every admitted TX exactly once.
- Keep callback state alive through completion.
- Prove or explicitly handle the absence of firmware quiescence guarantees.
- Cover repeated open/close, unload, SSR and failure paths.

### Stage 6 — Build integration
- Add the minimum required Kconfig/Kbuild/defconfig changes.
- Verify the feature is actually compiled in the target surya config.
- Avoid unrelated configuration changes.

### Stage 7 — Validation
- Run whitespace/diff checks and available static checks.
- Build only if toolchain, config and environment are available.
- Do not flash or perform OTA TX without explicit authorization.
- Separate source correctness, successful compilation and real device injection validation in the report.

## 8. Operating rules for the AI agent

- Behave as an implementation engineer, not a consultant.
- Do not ask the user to repeat information contained here.
- Do not repeatedly ask whether to continue.
- Do not send routine progress chatter; work and commit.
- Do not stop at a plan, comparison table or architecture report.
- When a symbol or behavior is unclear, inspect the actual definition, implementation, callers and history.
- Use repository-native tools to read and edit the repositories.
- Do not assume that code found on a different SoC or qcacld version is compatible.
- Do not copy large reference commits wholesale.
- Do not fabricate source paths, API names, firmware behavior, test results or commits.
- If a real blocker remains, state the exact missing guarantee/evidence, paths inspected and why alternatives are unsafe; continue with independent tasks.
- If execution time ends, commit completed work and leave a precise continuation note in this document or a linked progress file.
- Do not claim autonomous background work after the tool/session stops.

## 9. Completion criteria

Source implementation is complete only when:
1. The working surya reference has been understood and compared.
2. The selected hidden-STA implementation is integrated in this target branch.
3. The helper/self-peer readiness path is correct.
4. Monitor TX reaches the hidden STA through the correct path.
5. Radiotap and 802.11 validation is bounded and correct.
6. skb/nbuf, descriptor and DMA ownership is proven.
7. Completion and teardown are race-safe.
8. Open/close, unload, error and SSR paths are handled.
9. Kconfig/Kbuild/defconfig enable the intended code.
10. The final diff has been reviewed and checks actually run are recorded.

Final report must include:
- Branch and exact latest commit.
- Reference repository branches/commits inspected.
- Comparison table and selected architecture.
- Implemented stages and changed paths.
- Any remaining blockers and why they cannot safely be resolved.
- Checks/builds actually executed and their results.
- Explicit statement that no device/OTA test was performed unless one was explicitly authorized and actually run.

## 10. First action

Start by reading this document, then inspect the live target branch and the PixelOS/surya reference. The first concrete task is to locate and compare the complete injection implementation in:

`dr1408/kernel_xiaomi_surya_16`:
- `core/hdd/src/wlan_hdd_frame_inject.c`
- `core/hdd/src/wlan_hdd_frame_inject_integration.c`
- `core/wma/src/wma_frame_inject.c`
- `core/wma/src/wma_mgmt.c`
- `core/hdd/src/wlan_hdd_tx_rx.c`
- `core/hdd/src/wlan_hdd_rx_monitor.c`
- `core/hdd/src/wlan_hdd_main.c`
- `drivers/staging/qcacld-3.0/Kbuild`
- `drivers/staging/qcacld-3.0/configs/default_defconfig`

Then compare those exact paths with this branch and implement the next missing piece. Do not end the session after writing the comparison.

## 11. Progress note (2027-01-01, implementation session)

Reference inspection: `dr1408/kernel_xiaomi_surya_16` (default branch
head `8a12576` at inspection) contains the candidate lineage
(`wlan_hdd_frame_inject*.c`, `wma_frame_inject.c`, test/integration
files) — raw-WMI hidden STA helper with custom descriptor IDs and a
timeout reaper. That ownership model remains rejected (Section 6);
the reference proves firmware acceptance of the hidden-STA concept
on surya, not safety of its lifecycle.

Decision: keep this branch's object-manager helper (54 commits over
baseline: create-params marker, dedicated MLME ops, START parking,
CONNECTION_FAIL shutdown, TX admission accounting) and add the
missing HDD monitor TX path on top of the normal MGMT_TXRX pool:

- `core/hdd/src/wlan_hdd_mgmt_inject.c` / `inc/wlan_hdd_mgmt_inject.h`:
  radiotap+management validation, lazy helper create/start on first
  TX (recreated on monitor channel change), monitor self-peer owns
  the MGMT_TXRX descriptor, `wmi_mgmt_params.vdev_id` = helper,
  OTA completion frees nbuf and retires helper TX accounting,
  in-flight cap 16, no timer-based freeing.
- `wlan_mon_drv_ops.ndo_start_xmit` wired; helper teardown hooked
  into `__hdd_stop()` for monitor adapters.
- Kbuild: `wlan_hdd_mgmt_inject.o` in HDD_OBJS (monitor support is
  already `CONFIG_FEATURE_MONITOR_MODE_SUPPORT := y` in
  default_defconfig).

Remaining unverified (requires authorized build/device test):
compilation, firmware completion emission for helper-vdev
submissions with normal-pool descriptor IDs, RX non-interference,
channel-change recreation, SSR/unload ordering.

### Audit pass 2027-01-01 (compile-risk + lifecycle integration)

Fixed:
- HDD inject module compiled unconditionally but SME helper symbols
  are `FEATURE_MONITOR_MODE_SUPPORT`-guarded: module body now guarded.
- `ndo_start_xmit` slept (mutex + helper create/start waits, GFP_KERNEL
  ctx): now trylock + ready-fast-path only, helper creation scheduled
  to workqueue (early frames dropped), ctx allocated `GFP_ATOMIC`,
  counters atomic64, frame length capped, monitor self-peer verified
  to belong to the adapter vdev, destroy path uses stored mac_handle
  instead of dereferencing a possibly-freed adapter.
- Firmware self-peer was missing: STA helper only got an objmgr peer
  (`wma_vdev_self_peer_create` STA branch) and never associates, so no
  firmware PEER_CREATE ever ran. Helper now creates/removes the
  firmware self-peer exactly like monitor/OCB, including sync-delete
  detach deferral in `wma_vdev_detach`.
- Deferred teardown (completions outstanding) left a closing helper
  that TX treated as ready and never retried delete: admission now
  closed via `teardown_pending`, delete retried from delayed work.

Verified already correct / not applicable, with evidence:
- Marker `WLAN_VDEV_C_MGMT_TX_HELPER` in create params, checked before
  MLME ops registration; dedicated helper ops; PMO suspend/resume and
  CSR roam/session iteration already exclude the helper.
- Policy-manager tracks registered connections only; helper never
  registers one. Scan/serialization commands are per-adapter/per-vdev
  requests; helper has no adapter and receives only its own MLME
  start/stop. No exclusion needed there.
- Channel change: helper freq mismatch triggers destroy+recreate on
  next TX (frames dropped while recreating); deferred destroy returns
  busy rather than submitting on the wrong channel.

Remaining blockers: authorized build (compilation unverified),
firmware completion emission for helper submissions with normal-pool
descriptor IDs, SSR firmware-restart invalidation of helper state
(host helper survives, firmware vdev does not; teardown defers safely
but TX will not recover until monitor stop/reopen), RX
non-interference. No build/flash/TX test performed.

### Independent-review audit pass (2027-01-01, no build/flash/TX)

Four review areas resolved at source level:

1. Monitor self-peer: HDD no longer depends on it. Submission uses
   `wlan_mgmt_txrx_helper_mgmt_frame_tx()` — the helper self-peer
   (objmgr + firmware PEER_CREATE via `wma_vdev_self_peer_create`
   helper branch in wma_dev_if.c) owns the MGMT_TXRX descriptor.
2. Ownership: MGMT_TXRX layer takes helper vdev ref + TX
   reservation, releases both only after the download callback
   returns. HDD stores no helper pointer in completion context.
   Descriptor/nbuf/DMA retired only by real WMI completion
   (pdev-close canonical retirement only at firmware teardown).
   Download callback status distinction is OK vs non-OK
   (tgt handler passes status as bool).
3. Teardown: admission closed before stop; stop_and_wait accounts
   in-flight reservations; deferred delete retries from delayed
   work; nothing freed while completions outstanding.
4. SSR: FW-down cleanup is always followed by recovery shutdown
   (generic vdev deletion + MGMT_TXRX pdev close). Helper state
   pointers are dropped without dereference in
   `hdd_mon_mgmt_inject_ssr_invalidate()`; xmit refuses submission
   while `!cds_is_target_ready()`; next TX after reinit recreates.
   No synthetic completions, no force-free, no STOP-response wait
   on reset firmware.

Section 9 criteria: 1 reference compared (candidate lineage,
ownership rejected); 2 integrated; 3 helper/self-peer readiness
via START_RESP + explicit firmware self-peer; 4 monitor TX via
helper MGMT_TXRX API; 5 radiotap/mgmt validation bounded
(rate/retry radiotap fields not honoured, documented, matching
reference management-only scope); 6 ownership as above;
7 completion/teardown race-safe at source level; 8 open/close/
unload/SSR handled as above; 9 defconfig verified:
CONFIG_QCA_CLD_WLAN=y profile default,
CONFIG_FEATURE_MONITOR_MODE_SUPPORT=y in default_defconfig,
inject object in HDD_OBJS; 10 diff reviewed, git diff --check
clean per commit.

Needs build/runtime validation (not authorised in this pass):
compilation, firmware completion emission for helper submissions
with normal-pool descriptor IDs, monitor RX non-interference,
channel-change recreation, SSR recovery on device.

Build validation (2027-01-01, authorised): nethunter_surya_defconfig,
Clang/LLD 23.1.8, LLVM=1 LLVM_IAS=1. Config invariants verified:
KSU/SUSFS/RTL8188EU/CAN_SLCAN/CAN_EMS_USB/ANDROID_SIMPLE_LMK/
QCA_CLD_WLAN =y, zero =m, LOCALVERSION=-Nethunter. Two compile
errors in helper code found and fixed at root cause:
qdf_spinlock_create() returns void (wlan_vdev_mlme_main.c), and
struct vdev_stop_response has no status field
(wlan_mlme_vdev_mgr_interface.c). Full build then succeeded:
Image.gz 21M, dtb.img 338K, dtbo.img 252K, kernel string
4.14.357-Nethunter, helper/inject symbols present in System.map
(hdd_mon_mgmt_inject_xmit, sme_vdev_create_mgmt_tx_helper,
wlan_vdev_mgmt_tx_helper_*). Warnings: 4, all pre-existing and
unrelated (peak_usb varargs, ath6kl parentheses, rtl8188eus
constant-conversion x2); none in changed files. AnyKernel3 zip
surya_nethunter_20270101-hidden-sta.zip sha256
0dd086fd3828e3ab8ac95334e9dc1829c129ad5ea6a9b9474251cc8cac6fe13f.
No flash or device TX test performed. Remaining runtime gates:
firmware completion emission for helper submissions, monitor RX
non-interference, channel-change recreation, SSR on device.
