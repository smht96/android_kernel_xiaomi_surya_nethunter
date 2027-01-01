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
 * Validates and strips radiotap, then submits the management frame
 * through the normal MGMT_TXRX descriptor pool with the monitor
 * self-peer owning the descriptor while the WMI command carries the
 * hidden STA helper vdev id (firmware rejects management TX submitted
 * on a monitor vdev). Takes ownership of @skb in all cases.
 *
 * Return: NETDEV_TX_OK
 */
netdev_tx_t hdd_mon_mgmt_inject_xmit(struct sk_buff *skb,
				     struct net_device *dev);

/**
 * hdd_mon_mgmt_inject_teardown() - destroy helper for a monitor adapter
 * @adapter: monitor adapter being stopped
 *
 * Closes TX admission, waits for real MGMT_TXRX completions, then
 * stops and deletes the hidden STA helper through the normal SME
 * path. Safe to call when no helper was created.
 */
void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter);

/**
 * hdd_mon_mgmt_inject_ssr_invalidate() - invalidate helper on SSR
 *
 * Firmware restart destroys the firmware helper vdev while host state
 * survives. Close TX admission and destroy the stale helper from work
 * context; the next TX after recovery recreates it. Never submit to
 * a stale helper vdev id.
 */
void hdd_mon_mgmt_inject_ssr_invalidate(void);
#else
static inline netdev_tx_t hdd_mon_mgmt_inject_xmit(struct sk_buff *skb,
						   struct net_device *dev)
{
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static inline void hdd_mon_mgmt_inject_teardown(struct hdd_adapter *adapter)
{
}

static inline void hdd_mon_mgmt_inject_ssr_invalidate(void)
{
}
#endif /* FEATURE_MONITOR_MODE_SUPPORT */

#endif /* WLAN_HDD_MGMT_INJECT_H */
