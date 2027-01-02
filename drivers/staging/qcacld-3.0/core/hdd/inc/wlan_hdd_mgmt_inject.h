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

#ifndef WLAN_HDD_MGMT_INJECT_H
#define WLAN_HDD_MGMT_INJECT_H

#include <linux/netdevice.h>

struct hdd_adapter;

#ifdef FEATURE_MONITOR_MODE_SUPPORT
/**
 * hdd_mon_mgmt_inject_xmit() - monitor netdev management-frame injection
 * @skb: radiotap + 802.11 management frame from userspace
 * @dev: monitor net device
 *
 * Atomic context (ndo_start_xmit): validates and strips radiotap,
 * snapshots the monitor frequency and enqueues the skb on a bounded
 * FIFO (32 frames / 64 KiB, drop-tail, counted by reason) for a
 * process-context worker. The worker revalidates admission epoch,
 * adapter, frequency, target and helper readiness, then submits the
 * management frame (at most 2350 bytes) through the normal
 * MGMT_TXRX descriptor pool with the hidden STA helper self-peer
 * owning the descriptor while the WMI command carries the helper
 * vdev id (firmware rejects management TX submitted on a monitor
 * vdev). Radiotap TX parameters other than length/FLAGS are ignored;
 * a radiotap FCS flag, reserved management subtypes and ToDS/FromDS
 * are rejected. Frames arriving before the helper is ready, after a
 * channel change, or with no monitor channel set are dropped and
 * helper creation is scheduled; injection tools retry. Takes
 * ownership of @skb in all cases.
 *
 * Return: NETDEV_TX_OK
 */
netdev_tx_t hdd_mon_mgmt_inject_xmit(struct sk_buff *skb,
				     struct net_device *dev);

/**
 * hdd_mon_mgmt_inject_admission_open() - reopen injection admission
 * @adapter: monitor adapter that just opened
 *
 * Called after a successful monitor interface open to undo the
 * admission close performed by hdd_mon_mgmt_inject_teardown()
 * (also clears shutdown/SSR-closed state). The monitor channel
 * is preserved: teardown cleared the stale confirmed channel,
 * and a channel preset while down (set-then-up) must survive.
 * Frames queued before that close were purged and stay dropped.
 */
void hdd_mon_mgmt_inject_admission_open(struct hdd_adapter *adapter);

/**
 * hdd_mon_mgmt_inject_teardown() - destroy helper for a monitor adapter
 * @adapter: monitor adapter being stopped
 *
 * Owner-aware stop path (__hdd_stop, adapter cleanup): always
 * clears the stopping adapter's confirmed monitor channel. If
 * another adapter owns the helper or a pending ensure, only the
 * stopping adapter's queued frames are purged, a stranded
 * teardown retry is rescheduled, and the other owner's helper,
 * admission and works are left alone. Otherwise closes TX
 * admission, purges queued frames, cancels the TX and ensure
 * works without holding the lifecycle mutex, waits for real
 * MGMT_TXRX completions, then stops and deletes the hidden STA
 * helper through the normal SME path. Safe to call when no helper
 * was created; admission reopens on the next monitor open.
 */
void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter);

/**
 * hdd_mon_mgmt_inject_mac_changed() - monitor MAC is changing
 * @adapter: monitor adapter whose MAC is about to change
 *
 * Tears the helper down only if @adapter owns it (or has a
 * pending ensure): its MAC is derived from the owner monitor
 * MAC. A MAC change on any other adapter is a no-op and must
 * not disturb the global helper/admission.
 */
void hdd_mon_mgmt_inject_mac_changed(struct hdd_adapter *adapter);

/**
 * hdd_mon_mgmt_inject_channel_changed() - monitor channel changed
 * @adapter: monitor adapter whose confirmed channel just changed
 *
 * Destroy a helper started on the previous frequency so it does not
 * strand a second started vdev on a different channel (unintended
 * firmware MCC time-slicing) until the next injection. Admission
 * stays open; the next TX recreates the helper on the new channel.
 * No-op when no helper exists or it already matches.
 */
void hdd_mon_mgmt_inject_channel_changed(struct hdd_adapter *adapter);

/**
 * hdd_mon_mgmt_inject_ssr_invalidate() - invalidate helper on SSR
 *
 * Firmware restart destroys the firmware helper vdev while host state
 * survives. Close TX admission as SSR, purge queued frames, cancel
 * the TX and ensure works, and drop the stale helper pointers
 * without dereferencing them; recovery shutdown deletes the host
 * vdevs. The next TX after recovery reopens admission and recreates
 * the helper. Never submit to a stale helper vdev id.
 */
void hdd_mon_mgmt_inject_ssr_invalidate(void);

/**
 * hdd_mon_mgmt_inject_shutdown() - module-stop helper shutdown
 *
 * Called from hdd_wlan_stop_modules() before cds_post_disable()/
 * cds_close() on every module-stop path (unload, mode change, idle
 * stop, SSR stop), which bypass __hdd_stop(). Closes admission,
 * sets the shutdown flag and bumps the epoch, cancels TX/ensure
 * work without holding the lifecycle mutex, then deletes the
 * helper if the target is ready or invalidates it if not. No
 * retry work is left scheduled. Idempotent; the next monitor open
 * clears shutdown and reopens admission.
 */
void hdd_mon_mgmt_inject_shutdown(void);
#else
static inline netdev_tx_t hdd_mon_mgmt_inject_xmit(struct sk_buff *skb,
						   struct net_device *dev)
{
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static inline void
hdd_mon_mgmt_inject_admission_open(struct hdd_adapter *adapter)
{
}

static inline void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter)
{
}

static inline void
hdd_mon_mgmt_inject_mac_changed(struct hdd_adapter *adapter)
{
}

static inline void
hdd_mon_mgmt_inject_channel_changed(struct hdd_adapter *adapter)
{
}

static inline void hdd_mon_mgmt_inject_ssr_invalidate(void)
{
}

static inline void hdd_mon_mgmt_inject_shutdown(void)
{
}
#endif /* FEATURE_MONITOR_MODE_SUPPORT */

#endif /* WLAN_HDD_MGMT_INJECT_H */
