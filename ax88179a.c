// SPDX-License-Identifier: GPL-2.0
/*******************************************************************************
 *     Copyright (c) 2022    ASIX Electronic Corporation    All rights reserved.
 *
 * This program is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 2 of the License, or (at your option) any later
 * version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 ******************************************************************************/
#include "ax_main.h"
#include <linux/bitops.h>
#include <linux/net.h>
#include <linux/unaligned.h>
#include "ax88179a.h"
#ifdef ENABLE_PTP_FUNC
#include "ax_ptp.h"
#endif

#define ax_netdev_warn_ratelimited(dev, fmt, ...) \
	do { \
		if (net_ratelimit()) \
			netdev_warn(dev, fmt, ##__VA_ARGS__); \
	} while (0)

static struct _ax_buikin_setting AX88179A_BULKIN_SIZE[] = {
	{5, 0x01, 0x00, 0x1F, 0x01},	//1G, SS
	{5, 0xC0, 0x02,	0x06, 0x0F},	//1G, HS
	{7, 0xF0, 0x00,	0x0C, 0x0F},	//100M, Full, SS
	{6, 0x00, 0x00,	0x06, 0x0F},	//100M, Half, SS
	{5, 0xC0, 0x04,	0x06, 0x0F},	//100M, Full, HS
	{7, 0xC0, 0x04,	0x06, 0x0F},	//100M, Half, HS
	{7, 0x00, 0x00,	0x03, 0x3F},	//FS
};

void ax_stats_record_latency(struct ax_device *axdev,
			     enum ax_stats_latency_id id, u64 elapsed_ns)
{
	struct ax_latency_histogram *hist;
	unsigned long flags;
	u64 usecs = DIV_ROUND_UP_ULL(elapsed_ns, NSEC_PER_USEC);
	u32 bucket = min_t(u32, fls64(usecs), AX_STATS_LATENCY_BUCKETS - 1);

	switch (id) {
	case AX_STATS_RX_URB_LATENCY:
		hist = &axdev->rx_urb_latency;
		break;
	case AX_STATS_TX_URB_LATENCY:
		hist = &axdev->tx_urb_latency;
		break;
	case AX_STATS_RX_FIXUP_LATENCY:
		hist = &axdev->rx_fixup_latency;
		break;
	case AX_STATS_TX_BATCH_LATENCY:
		hist = &axdev->tx_batch_latency;
		break;
	case AX_STATS_USB_CTRL_LATENCY:
		hist = &axdev->usb_ctrl_latency;
		break;
	default:
		return;
	}

	spin_lock_irqsave(&axdev->diag_lock, flags);
	hist->samples++;
	hist->total_ns += elapsed_ns;
	hist->max_ns = max(hist->max_ns, elapsed_ns);
	hist->buckets[bucket]++;
	spin_unlock_irqrestore(&axdev->diag_lock, flags);
}

void ax_stats_record_gro_result(struct ax_device *axdev, int result)
{
	axdev->rx_gro_calls++;
	switch (result) {
	case GRO_MERGED:
		axdev->rx_gro_merged++;
		break;
	case GRO_MERGED_FREE:
		axdev->rx_gro_merged_free++;
		break;
	case GRO_HELD:
		axdev->rx_gro_held++;
		break;
	case GRO_NORMAL:
		axdev->rx_gro_normal++;
		break;
	case GRO_CONSUMED:
		axdev->rx_gro_consumed++;
		break;
	}
}

static int ax88179a_set_phy_power(struct ax_device *axdev, bool on, int no_pm);

static int ax88179a_chk_eee(struct ax_device *axdev)
{
	int ret;

	if (axdev->link_info.eth_speed != ETHER_LINK_1000)
		goto inactive;

	{
		int eee_lp, eee_cap, eee_adv;
		u32 lp, cap, adv;

		eee_cap = ax_mmd_read(axdev->netdev,
				      MDIO_MMD_PCS, MDIO_PCS_EEE_ABLE);
		if (eee_cap < 0) {
			ret = eee_cap;
			goto error;
		}
		eee_cap &= ~MDIO_EEE_100TX;

		cap = mmd_eee_cap_to_ethtool_sup_t(eee_cap);
		if (!cap)
			goto inactive;

		eee_lp = ax_mmd_read(axdev->netdev,
				     MDIO_MMD_AN, MDIO_AN_EEE_LPABLE);
		if (eee_lp < 0) {
			ret = eee_lp;
			goto error;
		}

		eee_adv = ax_mmd_read(axdev->netdev,
				      MDIO_MMD_AN, MDIO_AN_EEE_ADV);
		if (eee_adv < 0) {
			ret = eee_adv;
			goto error;
		}

		adv = mmd_eee_adv_to_ethtool_adv_t(eee_adv);
		lp = mmd_eee_adv_to_ethtool_adv_t(eee_lp);
		if (!(lp & adv & SUPPORTED_1000baseT_Full))
			goto inactive;

		axdev->eee_active = 1;
		return true;
	}
inactive:
	axdev->eee_active = 0;
	return false;
error:
	axdev->eee_active = 0;
	return ret;
}

static int ax88179a_ethtool_get_eee(struct ax_device *axdev,
				    struct ethtool_keee *data)
{
	int val;

	val = ax_mmd_read(axdev->netdev, MDIO_MMD_PCS, MDIO_PCS_EEE_ABLE);
	if (val < 0)
		return val;
	val &= ~MDIO_EEE_100TX;
	mii_eee_cap1_mod_linkmode_t(data->supported, val);

	val = ax_mmd_read(axdev->netdev, MDIO_MMD_AN, MDIO_AN_EEE_ADV);
	if (val < 0)
		return val;
	mii_eee_cap1_mod_linkmode_t(data->advertised, val);

	val = ax_mmd_read(axdev->netdev, MDIO_MMD_AN, MDIO_AN_EEE_LPABLE);
	if (val < 0)
		return val;
	mii_eee_cap1_mod_linkmode_t(data->lp_advertised, val);

	return 0;
}

static int ax88179a_get_eee(struct net_device *net, struct ethtool_keee *edata)
{
	struct ax_device *axdev = netdev_priv(net);

	edata->eee_enabled = axdev->eee_enabled;
	edata->eee_active = axdev->eee_active;

	return ax88179a_ethtool_get_eee(axdev, edata);
}

static int ax88179a_eee_setting(struct ax_device *axdev, bool enable)
{
	return ax_write_cmd(axdev, AX88179_GPHY_CTRL, AX_GPHY_EEE_CTRL,
			    enable, 0, NULL);
}

static int ax88179a_set_eee(struct net_device *net, struct ethtool_keee *edata)
{
	struct ax_device *axdev = netdev_priv(net);
	__ETHTOOL_DECLARE_LINK_MODE_MASK(current_advertised);
	u16 eee_adv;
	int ret;

	ret = ax_read_cmd(axdev, AX88179A_PHY_CLAUSE45, MDIO_MMD_AN,
			  MDIO_AN_EEE_ADV, 2, &eee_adv, 0);
	if (ret < 0) {
		axdev->eee_apply_errors++;
		return ret;
	}
	eee_adv &= ~MDIO_EEE_100TX;
	linkmode_zero(current_advertised);
	mii_eee_cap1_mod_linkmode_t(current_advertised, eee_adv);
	if (!linkmode_equal(edata->advertised, current_advertised)) {
		netdev_warn(net,
			    "EEE advertisement changes are unsupported; only EEE enable/disable can be changed\n");
		return -EOPNOTSUPP;
	}

	ret = ax88179a_eee_setting(axdev, edata->eee_enabled);
	if (ret < 0) {
		axdev->eee_apply_errors++;
		return ret;
	}
	axdev->eee_enabled = edata->eee_enabled;
	if (!axdev->eee_enabled)
		axdev->eee_active = 0;

	ret = mii_nway_restart(&axdev->mii);
	if (ret < 0)
		axdev->eee_apply_errors++;
	return ret;
}

static int ax88179a_get_coalesce(struct net_device *netdev,
				 struct ethtool_coalesce *coalesce,
				 struct kernel_ethtool_coalesce *kernel_coal,
				 struct netlink_ext_ack *extack)
{
	struct ax_device *axdev = netdev_priv(netdev);

	coalesce->rx_coalesce_usecs = axdev->coalesce;
	coalesce->rx_max_coalesced_frames = axdev->rx_frames;
	coalesce->use_adaptive_rx_coalesce = axdev->adaptive_rx;
	kernel_coal->tx_aggr_max_bytes = axdev->tx_casecade_size;
	kernel_coal->tx_aggr_max_frames = axdev->tx_aggr_max_frames;

	return 0;
}

static u32 ax88179a_coalesce_speed_multiple(struct ax_device *axdev)
{
	switch (axdev->link_info.eth_speed) {
	case ETHER_LINK_10:
		return 100;
	case ETHER_LINK_100:
		return 10;
	case ETHER_LINK_1000:
	default:
		return 1;
        };
    // HMM..
}

static u64 ax88179a_usec_to_bin_timer(struct ax_device *axdev, u32 usecs)
{
	return div64_u64((u64)usecs * US_TO_NS *
			 ax88179a_coalesce_speed_multiple(axdev),
			 AX88179A_BIN_TIMER_UINT);
}

static int ax88179a_set_coalesce(struct net_device *netdev,
				 struct ethtool_coalesce *coalesce,
				 struct kernel_ethtool_coalesce *kernel_coal,
				 struct netlink_ext_ack *extack)
{
	struct ax_device *axdev = netdev_priv(netdev);
	u64 timer_ticks;
	u16 timer;
	u32 usecs = coalesce->rx_coalesce_usecs;
	u32 min_tx_bytes = max_t(u32, 2048,
		round_up(netdev->mtu + ETH_HLEN + VLAN_HLEN + AX88179A_TX_HEADER_SIZE,
			 axdev->tx_align_len));
	u32 max_tx_bytes = axdev->tx_buf - (1 * KB_SIZE);
	int ret;

	if (coalesce->rx_max_coalesced_frames &&
	    (coalesce->rx_max_coalesced_frames < 8 ||
	     coalesce->rx_max_coalesced_frames > 255)) {
		netdev_err(netdev, "rx-frames %u outside [8, 255]\n",
			   coalesce->rx_max_coalesced_frames);
		return -ERANGE;
	}

	if (kernel_coal->tx_aggr_max_bytes &&
	    (kernel_coal->tx_aggr_max_bytes < min_tx_bytes ||
	     kernel_coal->tx_aggr_max_bytes > max_tx_bytes)) {
		netdev_err(netdev, "tx-aggr-max-bytes %u outside [%u, %u]\n",
			   kernel_coal->tx_aggr_max_bytes, min_tx_bytes, max_tx_bytes);
		return -ERANGE;
	}

	if (kernel_coal->tx_aggr_max_frames > 256)
		return -ERANGE;

	ret = usb_autopm_get_interface(axdev->intf);
	if (ret < 0) {
		axdev->rx_coalesce_apply_errors++;
		netdev_warn(netdev, "RX coalescing PM acquire failed: %d\n",
			    ret);
		return ret;
	}

	if (coalesce->use_adaptive_rx_coalesce) {
		axdev->adaptive_rx = true;
		axdev->adaptive_down_cnt = 0;
		mod_delayed_work(system_wq, &axdev->adaptive_rx_work,
				 msecs_to_jiffies(50));
	} else {
		timer_ticks = ax88179a_usec_to_bin_timer(axdev, usecs);
		if (timer_ticks > 0x7FFF) {
			u32 max_usecs = div64_u64((u64)0x7FFF *
				AX88179A_BIN_TIMER_UINT,
				US_TO_NS * ax88179a_coalesce_speed_multiple(axdev));

			axdev->rx_coalesce_rejected++;
			netdev_err(netdev,
				"RX coalescing request %u us exceeds hardware limit %u us\n",
				usecs, max_usecs);
			usb_autopm_put_interface(axdev->intf);
			return -ERANGE;
		}
		axdev->adaptive_rx = false;
		cancel_delayed_work_sync(&axdev->adaptive_rx_work);
		timer = timer_ticks;
		ret = ax_write_cmd(axdev, AX_ACCESS_MAC, AX_RX_BULKIN_QTIMR_LOW,
				   2, 2, &timer);
		if (ret < 0) {
			axdev->rx_coalesce_apply_errors++;
			mod_delayed_work(system_wq, &axdev->adaptive_rx_work,
					 msecs_to_jiffies(1000));
			usb_autopm_put_interface(axdev->intf);
			return ret;
		}
		if (axdev->coalesce != usecs)
			axdev->rx_coalesce_changes++;
		axdev->coalesce = usecs;
		axdev->rx_coalesce_timer_ticks = timer;
		mod_delayed_work(system_wq, &axdev->adaptive_rx_work,
				 msecs_to_jiffies(1000));
	}

	if (coalesce->rx_max_coalesced_frames &&
	    coalesce->rx_max_coalesced_frames != axdev->rx_frames) {
		u8 reg8 = coalesce->rx_max_coalesced_frames;

		ret = ax_write_cmd(axdev, AX_ACCESS_MAC,
				   AX88179A_MAC_RX_DATA_CDC_CNT, 1, 1, &reg8);
		if (ret < 0) {
			usb_autopm_put_interface(axdev->intf);
			return ret;
		}
		axdev->rx_frames = reg8;
	}

	if (kernel_coal->tx_aggr_max_bytes &&
	    kernel_coal->tx_aggr_max_bytes != axdev->tx_casecade_size) {
		axdev->tx_casecade_size = kernel_coal->tx_aggr_max_bytes;
		axdev->gso_max_size = axdev->tx_casecade_size - AX88179A_TX_HEADER_SIZE;
		netif_set_tso_max_size(netdev, axdev->gso_max_size);
	}

	axdev->tx_aggr_max_frames = kernel_coal->tx_aggr_max_frames;

	usb_autopm_put_interface(axdev->intf);

	return 0;
}

static int ax88179a_get_tunable(struct net_device *netdev,
				const struct ethtool_tunable *tuna, void *data)
{
	struct ax_device *axdev = netdev_priv(netdev);

	switch (tuna->id) {
	case ETHTOOL_RX_COPYBREAK:
		*(u32 *)data = axdev->rx_copybreak;
		return 0;
	case ETHTOOL_TX_COPYBREAK:
		*(u32 *)data = axdev->tx_copybreak;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int ax88179a_set_tunable(struct net_device *netdev,
				const struct ethtool_tunable *tuna,
				const void *data)
{
	struct ax_device *axdev = netdev_priv(netdev);
	u32 val = *(const u32 *)data;

	switch (tuna->id) {
	case ETHTOOL_RX_COPYBREAK:
		if (val > 65535)
			return -ERANGE;
		axdev->rx_copybreak = val;
		return 0;
	case ETHTOOL_TX_COPYBREAK:
		if (val > axdev->tx_casecade_size)
			return -ERANGE;
		axdev->tx_copybreak = val;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static void ax88179a_get_ringparam(struct net_device *netdev,
				   struct ethtool_ringparam *ring,
				   struct kernel_ethtool_ringparam *kernel_ring,
				   struct netlink_ext_ack *extack)
{
	struct ax_device *axdev = netdev_priv(netdev);

	ring->rx_max_pending = 32;
	ring->tx_max_pending = 32;
	ring->rx_pending = axdev->rx_max;
	ring->tx_pending = axdev->tx_max;
	kernel_ring->rx_buf_len = axdev->rx_buf;
}

static int ax88179a_set_bulkin_setting(struct ax_device *axdev);

static int ax88179a_set_ringparam(struct net_device *netdev,
				  struct ethtool_ringparam *ring,
				  struct kernel_ethtool_ringparam *kernel_ring,
				  struct netlink_ext_ack *extack)
{
	struct ax_device *axdev = netdev_priv(netdev);
	u32 new_rx_buf = kernel_ring->rx_buf_len ? kernel_ring->rx_buf_len : axdev->rx_buf;
	bool was_running = netif_running(netdev);
	u16 old_rx = axdev->rx_max;
	u16 old_tx = axdev->tx_max;
	u64 old_rx_buf = axdev->rx_buf;
	int ret = 0;

	if (ring->rx_mini_pending || ring->rx_jumbo_pending)
		return -EINVAL;

	if (ring->rx_pending < 1 || ring->rx_pending > 32 ||
	    ring->tx_pending < 1 || ring->tx_pending > 32)
		return -EINVAL;

	u32 min_rx_buf = round_up(netdev->mtu + ETH_HLEN + VLAN_HLEN + AX88179A_RX_HEADER_SIZE + 16, 1024);
	u32 max_rx_buf = max_t(u32, 65536, axdev->rx_buf_max);
	if (new_rx_buf < max_t(u32, 2048, min_rx_buf) || new_rx_buf > max_rx_buf || (new_rx_buf % 1024))
		return -EINVAL;

	if (ring->rx_pending == old_rx &&
	    ring->tx_pending == old_tx &&
	    new_rx_buf == old_rx_buf)
		return 0;

	if (was_running)
		ax_close(netdev);

	ax_free_buffer(axdev);
	axdev->rx_max = ring->rx_pending;
	axdev->tx_max = ring->tx_pending;
	axdev->rx_buf = new_rx_buf;

	ret = ax_alloc_buffer(axdev);
	if (ret < 0) {
		axdev->rx_max = old_rx;
		axdev->tx_max = old_tx;
		axdev->rx_buf = old_rx_buf;
		ax_alloc_buffer(axdev);
		if (was_running)
			ax_open(netdev);
		return ret;
	}

	if (was_running) {
		ret = ax_open(netdev);
		if (!ret && new_rx_buf != old_rx_buf)
			ax88179a_set_bulkin_setting(axdev);
	}

	return ret;
}

static int ax88179a_get_phy_tunable(struct net_device *netdev,
				    const struct ethtool_tunable *tuna,
				    void *data)
{
	struct ax_device *axdev = netdev_priv(netdev);

	switch (tuna->id) {
	case ETHTOOL_PHY_EDPD:
		*(u16 *)data = axdev->ephy_edpd ?
			ETHTOOL_PHY_EDPD_DFLT_TX_MSECS :
			ETHTOOL_PHY_EDPD_DISABLE;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int ax88179a_set_phy_tunable(struct net_device *netdev,
				    const struct ethtool_tunable *tuna,
				    const void *data)
{
	struct ax_device *axdev = netdev_priv(netdev);
	u16 val;
	int ret;

	switch (tuna->id) {
	case ETHTOOL_PHY_EDPD:
		val = *(const u16 *)data;
		if (val == ETHTOOL_PHY_EDPD_DISABLE) {
			ret = ax_write_cmd(axdev, AX88179A_WAKEUP_SETTING,
					   0, 0, 0, NULL);
			if (ret < 0)
				return ret;
			axdev->ephy_edpd = false;
			return 0;
		}
		if (val == ETHTOOL_PHY_EDPD_DFLT_TX_MSECS) {
			ret = ax_write_cmd(axdev, AX88179A_WAKEUP_SETTING,
					   0, EPHY_LOW_POWER_EN, 0, NULL);
			if (ret < 0)
				return ret;
			axdev->ephy_edpd = true;
			return 0;
		}
		return -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
}

static void ax88179a_adaptive_rx_work(struct work_struct *work)
{
	struct ax_device *axdev = container_of(work, struct ax_device,
					       adaptive_rx_work.work);
	struct net_device *netdev = axdev->netdev;
	u64 cur_pkts, cur_bytes, cur_tx_pkts, cur_tx_bytes, now_ns;
	u64 dp, db, tx_dp, tx_db, elapsed_ns;
	u32 target_usecs;
	u16 timer;
	u32 applied_usecs;
	u64 timer_ticks;
	int ret;

	if (!netif_running(netdev) || test_bit(AX_UNPLUG, &axdev->flags))
		return;

	cur_pkts = netdev->stats.rx_packets;
	cur_bytes = netdev->stats.rx_bytes;
	cur_tx_pkts = netdev->stats.tx_packets;
	cur_tx_bytes = netdev->stats.tx_bytes;
	now_ns = ktime_get_ns();
	elapsed_ns = axdev->last_rate_sample_ns ?
		now_ns - axdev->last_rate_sample_ns : 0;
	dp = cur_pkts >= axdev->last_rx_packets ?
		cur_pkts - axdev->last_rx_packets : 0;
	db = cur_bytes >= axdev->last_rx_bytes ?
		cur_bytes - axdev->last_rx_bytes : 0;
	tx_dp = cur_tx_pkts >= axdev->last_tx_packets ?
		cur_tx_pkts - axdev->last_tx_packets : 0;
	tx_db = cur_tx_bytes >= axdev->last_tx_bytes ?
		cur_tx_bytes - axdev->last_tx_bytes : 0;
	axdev->last_rx_packets = cur_pkts;
	axdev->last_rx_bytes = cur_bytes;
	axdev->last_tx_packets = cur_tx_pkts;
	axdev->last_tx_bytes = cur_tx_bytes;
	axdev->last_rate_sample_ns = now_ns;

	if (elapsed_ns) {
		axdev->rx_rate_window_ms = div_u64(elapsed_ns, NSEC_PER_MSEC);
		axdev->rx_pps_current = div64_u64(dp * NSEC_PER_SEC, elapsed_ns);
		axdev->rx_mbps_current =
			div64_u64(db * 8 * 1000, elapsed_ns);
		axdev->tx_pps_current =
			div64_u64(tx_dp * NSEC_PER_SEC, elapsed_ns);
		axdev->tx_mbps_current =
			div64_u64(tx_db * 8 * 1000, elapsed_ns);
		axdev->rx_pps_max = max(axdev->rx_pps_max,
					 axdev->rx_pps_current);
		axdev->rx_mbps_max = max(axdev->rx_mbps_max,
					  axdev->rx_mbps_current);
		axdev->tx_pps_max = max(axdev->tx_pps_max,
					 axdev->tx_pps_current);
		axdev->tx_mbps_max = max(axdev->tx_mbps_max,
					  axdev->tx_mbps_current);
	}

	if (netif_carrier_ok(netdev) && axdev->rx_pps_current >= 2000) {
		u16 free_buf = 0;
		ret = usb_autopm_get_interface(axdev->intf);
		if (ret >= 0) {
			ret = ax_read_cmd(axdev, AX_ACCESS_MAC, AX_RX_FREE_BUF_LOW, 2, 2, &free_buf, 0);
			usb_autopm_put_interface(axdev->intf);
			if (ret >= 0) {
				axdev->rx_free_buf_low_current = free_buf;
				if (free_buf < axdev->rx_free_buf_low_min)
					axdev->rx_free_buf_low_min = free_buf;
				if (free_buf < 0x0200) {
					axdev->rx_sram_low_events++;
					ax_netdev_warn_ratelimited(netdev, "RX SRAM low: free_buf=0x%04x pps=%llu mbps=%llu coalesce=%u us\n", free_buf, axdev->rx_pps_current, axdev->rx_mbps_current, axdev->coalesce);
				}
			}
		}
	}

	if (!axdev->adaptive_rx || !netif_carrier_ok(netdev))
		goto reschedule;

	axdev->rx_adaptive_samples++;

	if (axdev->rx_pps_current >= 15000 && axdev->rx_mbps_current < 300)
		target_usecs = 2400;
	else if (axdev->rx_mbps_current >= 650)
		target_usecs = 800;
	else if (axdev->rx_mbps_current >= 50)
		target_usecs = 1600;
	else if (axdev->rx_pps_current >= 5000 ||
		 axdev->rx_mbps_current >= 5)
		target_usecs = 250;
	else
		target_usecs = 0;

	switch (target_usecs) {
	case 0:
		axdev->rx_adaptive_target_0_samples++;
		break;
	case 250:
		axdev->rx_adaptive_target_250_samples++;
		break;
	case 800:
		axdev->rx_adaptive_target_800_samples++;
		break;
	case 1600:
		axdev->rx_adaptive_target_1600_samples++;
		break;
	case 2400:
		axdev->rx_adaptive_target_2400_samples++;
		break;
	}

	applied_usecs = target_usecs;
	timer_ticks = ax88179a_usec_to_bin_timer(axdev, target_usecs);
	if (timer_ticks > 0x7FFF) {
		timer_ticks = 0x7FFF;
		applied_usecs = div64_u64((u64)timer_ticks *
			AX88179A_BIN_TIMER_UINT,
			US_TO_NS * ax88179a_coalesce_speed_multiple(axdev));
		axdev->rx_coalesce_timer_saturations++;
		ax_netdev_warn_ratelimited(netdev,
			"Adaptive RX coalescing target %u us capped to %u us by the hardware timer\n",
			target_usecs, applied_usecs);
	}

	if (applied_usecs < axdev->coalesce) {
		if (++axdev->adaptive_down_cnt < 3) {
			axdev->rx_adaptive_holds++;
			goto reschedule;
		}
	}
	axdev->adaptive_down_cnt = 0;

	if (applied_usecs != axdev->coalesce) {
		timer = timer_ticks;
		ret = usb_autopm_get_interface(axdev->intf);
		if (ret < 0) {
			axdev->rx_coalesce_apply_errors++;
			ax_netdev_warn_ratelimited(netdev,
				"Adaptive RX coalescing PM acquire failed: %d\n",
				ret);
			goto reschedule;
		}
		ret = ax_write_cmd(axdev, AX_ACCESS_MAC, AX_RX_BULKIN_QTIMR_LOW,
				   2, 2, &timer);
		if (ret < 0) {
			axdev->rx_coalesce_apply_errors++;
			ax_netdev_warn_ratelimited(netdev,
				"Adaptive RX coalescing write failed: %d\n", ret);
			usb_autopm_put_interface(axdev->intf);
			goto reschedule;
		}
		usb_autopm_put_interface(axdev->intf);
		axdev->rx_coalesce_changes++;
		axdev->rx_adaptive_changes++;
		if (applied_usecs > axdev->coalesce)
			axdev->rx_adaptive_increases++;
		else
			axdev->rx_adaptive_decreases++;
		axdev->coalesce = applied_usecs;
		axdev->rx_coalesce_timer_ticks = timer;
	} else {
		axdev->rx_adaptive_holds++;
	}

reschedule:
	if (axdev->adaptive_rx && netif_running(netdev) &&
	    !test_bit(AX_UNPLUG, &axdev->flags))
		schedule_delayed_work(&axdev->adaptive_rx_work, msecs_to_jiffies(50));
	else if (netif_running(netdev) && !test_bit(AX_UNPLUG, &axdev->flags))
		schedule_delayed_work(&axdev->adaptive_rx_work,
				      msecs_to_jiffies(1000));
}

#define AX_STATS_TABLE(X) \
	X("adaptive_rx_changes", axdev->rx_adaptive_changes) \
	X("adaptive_rx_decreases", axdev->rx_adaptive_decreases) \
	X("adaptive_rx_enabled", axdev->adaptive_rx) \
	X("adaptive_rx_holds", axdev->rx_adaptive_holds) \
	X("adaptive_rx_increases", axdev->rx_adaptive_increases) \
	X("adaptive_rx_samples", axdev->rx_adaptive_samples) \
	X("adaptive_rx_target_0_samples", axdev->rx_adaptive_target_0_samples) \
	X("adaptive_rx_target_1600_samples", axdev->rx_adaptive_target_1600_samples) \
	X("adaptive_rx_target_2400_samples", axdev->rx_adaptive_target_2400_samples) \
	X("adaptive_rx_target_250_samples", axdev->rx_adaptive_target_250_samples) \
	X("adaptive_rx_target_800_samples", axdev->rx_adaptive_target_800_samples) \
	X("bulkin_complete", axdev->bulkin_complete) \
	X("bulkin_error", axdev->bulkin_error) \
	X("bulkint_complete", axdev->bulkint_complete) \
	X("bulkint_error", axdev->bulkint_error) \
	X("bulkout_complete", axdev->bulkout_complete) \
	X("bulkout_error", axdev->bulkout_error) \
	X("eee_active", axdev->eee_active) \
	X("eee_apply_errors", axdev->eee_apply_errors) \
	X("eee_enabled", axdev->eee_enabled) \
	X("eee_status_errors", axdev->eee_status_errors) \
	X("flow_control_rx_enabled", netif_carrier_ok(netdev) && (axdev->medium_mode & AX_MEDIUM_RXFLOW_CTRLEN)) \
	X("flow_control_tx_enabled", netif_carrier_ok(netdev) && (axdev->medium_mode & AX_MEDIUM_TXFLOW_CTRLEN)) \
	X("int_aggressive_apply_count", axdev->int_aggressive_apply_count) \
	X("int_aggressive_apply_errors", axdev->int_aggressive_apply_errors) \
	X("intr_link_down_events", axdev->intr_link_down_events) \
	X("intr_link_up_events", axdev->intr_link_up_events) \
	X("intr_urb_error_canceled", axdev->intr_urb_error_canceled) \
	X("intr_urb_error_other", axdev->intr_urb_error_other) \
	X("intr_urb_error_overflow", axdev->intr_urb_error_overflow) \
	X("intr_urb_error_protocol", axdev->intr_urb_error_protocol) \
	X("intr_urb_error_shutdown", axdev->intr_urb_error_shutdown) \
	X("intr_urb_resubmit_errors", axdev->intr_urb_resubmit_errors) \
	X("link_down_events", axdev->link_down_events) \
	X("link_duplex_full", netif_carrier_ok(netdev) && axdev->link_info.full_duplex) \
	X("link_reset_errors", axdev->link_reset_errors) \
	X("link_speed_mbps", link_speed_mbps) \
	X("link_up_events", axdev->link_up_events) \
	X("link_up_since_ns", axdev->link_up_since_ns ? ktime_get_ns() - axdev->link_up_since_ns : 0) \
	X("link_up_total_ns", axdev->link_up_total_ns) \
	X("ptp_available", ax_stats_ptp_available(axdev)) \
	X("ptp_rx_timestamps", axdev->ptp_rx_timestamps) \
	X("ptp_tx_clone_failures", axdev->ptp_tx_clone_failures) \
	X("ptp_tx_matches", axdev->ptp_tx_matches) \
	X("ptp_tx_requests", axdev->ptp_tx_requests) \
	X("runtime_pm_control_errors", axdev->runtime_pm_control_errors) \
	X("runtime_pm_resume_count", axdev->runtime_pm_resume_count) \
	X("runtime_pm_rx_idle_timeouts", axdev->runtime_pm_rx_idle_timeouts) \
	X("runtime_pm_suspend_count", axdev->runtime_pm_suspend_count) \
	X("runtime_pm_tx_idle_timeouts", axdev->runtime_pm_tx_idle_timeouts) \
	X("rx_bad_footer_short", axdev->rx_bad_footer_short) \
	X("rx_bad_header_count_zero", axdev->rx_bad_header_count_zero) \
	X("rx_bad_header_offset_misaligned", axdev->rx_bad_header_offset_misaligned) \
	X("rx_bad_header_offset_oob", axdev->rx_bad_header_offset_oob) \
	X("rx_bad_header_table_overrun", axdev->rx_bad_header_table_overrun) \
	X("rx_bad_packet_header_oob", axdev->rx_bad_packet_header_oob) \
	X("rx_bad_packet_len_overrun", axdev->rx_bad_packet_len_overrun) \
	X("rx_bad_packet_len_short", axdev->rx_bad_packet_len_short) \
	X("rx_bad_ptp_timestamp_oob", axdev->rx_bad_ptp_timestamp_oob) \
	X("rx_bytes", net_stats->rx_bytes) \
	X("rx_checksum_errors", axdev->rx_checksum_errors) \
	X("rx_checksum_offload", !!(netdev->features & NETIF_F_RXCSUM)) \
	X("rx_checksum_offload_changes", axdev->rx_checksum_offload_changes) \
	X("rx_coalesce_apply_errors", axdev->rx_coalesce_apply_errors) \
	X("rx_coalesce_changes", axdev->rx_coalesce_changes) \
	X("rx_coalesce_rejected", axdev->rx_coalesce_rejected) \
	X("rx_coalesce_timer_saturations", axdev->rx_coalesce_timer_saturations) \
	X("rx_coalesce_timer_ticks", axdev->rx_coalesce_timer_ticks) \
	X("rx_coalesce_usecs", axdev->coalesce) \
	X("rx_copy_bytes", axdev->rx_copy_bytes) \
	X("rx_copy_pkts", axdev->rx_copy_pkts) \
	X("rx_crc_errors", net_stats->rx_crc_errors) \
	X("rx_csum_ce_flags", axdev->rx_csum_ce_flags) \
	X("rx_csum_hw_verified", axdev->rx_csum_hw_verified) \
	X("rx_csum_l3_errors", axdev->rx_csum_l3_errors) \
	X("rx_csum_l4_errors", axdev->rx_csum_l4_errors) \
	X("rx_csum_offload_disabled", axdev->rx_csum_offload_disabled) \
	X("rx_csum_sw_fallback", axdev->rx_csum_sw_fallback) \
	X("rx_csum_unsupported_l4", axdev->rx_csum_unsupported_l4) \
	X("rx_dropped", net_stats->rx_dropped) \
	X("rx_fixup_ns_avg", ax_stats_latency_avg(&rx_fixup_hist)) \
	X("rx_fixup_ns_max", rx_fixup_hist.max_ns) \
	X("rx_fixup_ns_p50", ax_stats_latency_percentile(&rx_fixup_hist, 50)) \
	X("rx_fixup_ns_p95", ax_stats_latency_percentile(&rx_fixup_hist, 95)) \
	X("rx_fixup_ns_p99", ax_stats_latency_percentile(&rx_fixup_hist, 99)) \
	X("rx_fixup_ns_samples", rx_fixup_hist.samples) \
	X("rx_gro_calls", axdev->rx_gro_calls) \
	X("rx_gro_consumed", axdev->rx_gro_consumed) \
	X("rx_gro_held", axdev->rx_gro_held) \
	X("rx_gro_merged", axdev->rx_gro_merged) \
	X("rx_gro_merged_free", axdev->rx_gro_merged_free) \
	X("rx_gro_normal", axdev->rx_gro_normal) \
	X("rx_hw_drop_drops", axdev->rx_hw_drop_drops) \
	X("rx_hw_drop_flags", axdev->rx_hw_drop_flags) \
	X("rx_free_buf_low_current", axdev->rx_free_buf_low_current) \
	X("rx_free_buf_low_min", axdev->rx_free_buf_low_min) \
	X("rx_hw_drop_passed", axdev->rx_hw_drop_passed) \
	X("rx_sram_low_events", axdev->rx_sram_low_events) \
	X("rx_urb_near_full", axdev->rx_urb_near_full) \
	X("rx_ipalign_bytes", axdev->rx_ipalign_bytes) \
	X("rx_length_errors", net_stats->rx_length_errors) \
	X("rx_max_batch_pkts", axdev->rx_max_batch_pkts) \
	X("rx_max_frame_bytes", axdev->rx_max_frame_bytes) \
	X("rx_mbps_current", axdev->rx_mbps_current) \
	X("rx_mbps_max", axdev->rx_mbps_max) \
	X("rx_napi_polls", axdev->rx_napi_polls) \
	X("rx_packets", net_stats->rx_packets) \
	X("rx_page_allocs", axdev->rx_page_allocs) \
	X("rx_page_fallbacks", axdev->rx_page_fallbacks) \
	X("rx_page_recycles", axdev->rx_page_recycles) \
	X("rx_pps_current", axdev->rx_pps_current) \
	X("rx_pps_max", axdev->rx_pps_max) \
	X("rx_queue_max_depth", axdev->rx_queue_max_depth) \
	X("rx_queue_overflow_bytes", axdev->rx_queue_overflow_bytes) \
	X("rx_queue_overflow_packets", axdev->rx_queue_overflow_packets) \
	X("rx_rate_window_ms", axdev->rx_rate_window_ms) \
	X("rx_runt_frames", axdev->rx_runt_frames) \
	X("rx_skb_alloc_failures", axdev->rx_skb_alloc_failures) \
	X("rx_stride_pad_bytes", axdev->rx_stride_pad_bytes) \
	X("rx_urb_bytes", axdev->rx_urb_bytes) \
	X("rx_urb_error_canceled", axdev->rx_urb_error_canceled) \
	X("rx_urb_error_other", axdev->rx_urb_error_other) \
	X("rx_urb_error_overflow", axdev->rx_urb_error_overflow) \
	X("rx_urb_error_protocol", axdev->rx_urb_error_protocol) \
	X("rx_urb_error_shutdown", axdev->rx_urb_error_shutdown) \
	X("rx_urb_error_timeout", axdev->rx_urb_error_timeout) \
	X("rx_urb_max_actual_bytes", axdev->rx_urb_max_actual_bytes) \
	X("rx_urb_ns_avg", ax_stats_latency_avg(&rx_urb_hist)) \
	X("rx_urb_ns_max", rx_urb_hist.max_ns) \
	X("rx_urb_ns_p50", ax_stats_latency_percentile(&rx_urb_hist, 50)) \
	X("rx_urb_ns_p95", ax_stats_latency_percentile(&rx_urb_hist, 95)) \
	X("rx_urb_ns_p99", ax_stats_latency_percentile(&rx_urb_hist, 99)) \
	X("rx_urb_ns_samples", rx_urb_hist.samples) \
	X("rx_urb_short_bytes", axdev->rx_urb_short_bytes) \
	X("rx_urb_short_completions", axdev->rx_urb_short_completions) \
	X("rx_urb_size", axdev->driver_info->buf_rx_size) \
	X("rx_urb_submit_errors", axdev->rx_urb_submit_errors) \
	X("rx_urb_submits", axdev->rx_urb_submits) \
	X("rx_urb_zero_length_completions", axdev->rx_urb_zero_length_completions) \
	X("rx_zc_bytes", axdev->rx_zc_bytes) \
	X("rx_zc_eligible_packets", axdev->rx_zc_eligible_packets) \
	X("rx_zc_fallback_blocked", axdev->rx_zc_fallback_blocked) \
	X("rx_zc_fallback_no_page", axdev->rx_zc_fallback_no_page) \
	X("rx_zc_fallback_small", axdev->rx_zc_fallback_small) \
	X("rx_zc_frags", axdev->rx_zc_frags) \
	X("rx_zc_used_packets", axdev->rx_zc_used_packets) \
	X("tx_batch_empty_dequeues", axdev->tx_batch_empty_dequeues) \
	X("tx_batch_no_room_requeues", axdev->tx_batch_no_room_requeues) \
	X("tx_batch_ns_avg", ax_stats_latency_avg(&tx_batch_hist)) \
	X("tx_batch_ns_max", tx_batch_hist.max_ns) \
	X("tx_batch_ns_p50", ax_stats_latency_percentile(&tx_batch_hist, 50)) \
	X("tx_batch_ns_p95", ax_stats_latency_percentile(&tx_batch_hist, 95)) \
	X("tx_batch_ns_p99", ax_stats_latency_percentile(&tx_batch_hist, 99)) \
	X("tx_batch_ns_samples", tx_batch_hist.samples) \
	X("tx_bytes", net_stats->tx_bytes) \
	X("tx_checksum_offload", !!(netdev->features & NETIF_F_HW_CSUM)) \
	X("tx_checksum_offload_changes", axdev->tx_checksum_offload_changes) \
	X("tx_checksum_partial_requests", axdev->tx_checksum_partial_requests) \
	X("tx_copy_bit_failures", axdev->tx_copy_bit_failures) \
	X("tx_dropped", net_stats->tx_dropped) \
	X("tx_empty_batches", axdev->tx_empty_batches) \
	X("tx_gso_enabled", !!(netdev->features & (NETIF_F_TSO | NETIF_F_TSO6))) \
	X("tx_gso_max_len", axdev->tx_gso_max_len) \
	X("tx_gso_pkts", axdev->tx_gso_pkts) \
	X("tx_gso_segments", axdev->tx_gso_segments) \
	X("tx_inflight", total_tx_inflight) \
	X("tx_linear_copy_bytes", axdev->tx_linear_copy_bytes) \
	X("tx_max_batch_bytes", axdev->tx_max_batch_bytes) \
	X("tx_max_batch_pkts", axdev->tx_max_batch_pkts) \
	X("tx_mbps_current", axdev->tx_mbps_current) \
	X("tx_mbps_max", axdev->tx_mbps_max) \
	X("tx_multi_skb_batches", axdev->tx_multi_skb_batches) \
	X("tx_napi_empty_polls", axdev->tx_napi_empty_polls) \
	X("tx_napi_polls", axdev->tx_napi_polls) \
	X("tx_no_free_desc_stalls", axdev->tx_no_free_desc_stalls) \
	X("tx_non_gso_pkts", axdev->tx_non_gso_pkts) \
	X("tx_pps_current", axdev->tx_pps_current) \
	X("tx_pps_max", axdev->tx_pps_max) \
	X("tx_queue_0_depth", tx_queue_depths[0]) \
	X("tx_queue_0_inflight", tx_inflight[0]) \
	X("tx_queue_1_depth", tx_queue_depths[1]) \
	X("tx_queue_1_inflight", tx_inflight[1]) \
	X("tx_queue_2_depth", tx_queue_depths[2]) \
	X("tx_queue_2_inflight", tx_inflight[2]) \
	X("tx_queue_3_depth", tx_queue_depths[3]) \
	X("tx_queue_3_inflight", tx_inflight[3]) \
	X("tx_queue_depth", total_tx_queue_depth) \
	X("tx_queue_max_depth", axdev->tx_queue_max_depth) \
	X("tx_queue_stops", axdev->tx_queue_stops) \
	X("tx_sg_accepted_packets", axdev->tx_sg_accepted_packets) \
	X("tx_sg_bus_supported", axdev->udev->bus && axdev->udev->bus->sg_tablesize > 0) \
	X("tx_sg_candidate_packets", axdev->tx_sg_candidate_packets) \
	X("tx_sg_entries_max", axdev->tx_sg_entries_max) \
	X("tx_sg_frags", axdev->tx_sg_frags) \
	X("tx_sg_limit_entries", axdev->udev->bus ? min_t(unsigned int, ARRAY_SIZE(axdev->tx_list[0][0].sg), axdev->udev->bus->sg_tablesize) : 0) \
	X("tx_sg_limit_fallbacks", axdev->tx_sg_limit_fallbacks) \
	X("tx_sg_linear_fallbacks", axdev->tx_sg_linear_fallbacks) \
	X("tx_sg_nested_fraglist_fallbacks", axdev->tx_sg_nested_fraglist_fallbacks) \
	X("tx_sg_no_bus_fallbacks", axdev->tx_sg_no_bus_fallbacks) \
	X("tx_sg_urbs", axdev->tx_sg_urbs) \
	X("tx_single_skb_batches", axdev->tx_single_skb_batches) \
	X("tx_skb_data_unaligned", axdev->tx_skb_data_unaligned) \
	X("tx_urb_bytes", axdev->tx_urb_bytes) \
	X("tx_urb_comp_count", axdev->tx_urb_comp_count) \
	X("tx_urb_comp_ns_avg", axdev->tx_urb_comp_count ? (axdev->tx_urb_comp_ns_sum / axdev->tx_urb_comp_count) : 0) \
	X("tx_urb_error_canceled", axdev->tx_urb_error_canceled) \
	X("tx_urb_error_other", axdev->tx_urb_error_other) \
	X("tx_urb_error_overflow", axdev->tx_urb_error_overflow) \
	X("tx_urb_error_protocol", axdev->tx_urb_error_protocol) \
	X("tx_urb_error_shutdown", axdev->tx_urb_error_shutdown) \
	X("tx_urb_error_timeout", axdev->tx_urb_error_timeout) \
	X("tx_urb_ns_max", tx_urb_hist.max_ns) \
	X("tx_urb_ns_p50", ax_stats_latency_percentile(&tx_urb_hist, 50)) \
	X("tx_urb_ns_p95", ax_stats_latency_percentile(&tx_urb_hist, 95)) \
	X("tx_urb_ns_p99", ax_stats_latency_percentile(&tx_urb_hist, 99)) \
	X("tx_urb_submit_errors", axdev->tx_urb_submit_errors) \
	X("tx_urb_submits", axdev->tx_urb_submits) \
	X("tx_xmit_busy_returns", axdev->tx_xmit_busy_returns) \
	X("tx_xmit_calls", axdev->tx_xmit_calls) \
	X("tx_xmit_more_hints", axdev->tx_xmit_more_hints) \
	X("usb_ctrl_async_alloc_errors", axdev->usb_ctrl_async_alloc_errors) \
	X("usb_ctrl_async_submit_errors", axdev->usb_ctrl_async_submit_errors) \
	X("usb_ctrl_errors", axdev->usb_ctrl_errors) \
	X("usb_ctrl_in_bytes", axdev->usb_ctrl_in_bytes) \
	X("usb_ctrl_in_requests", axdev->usb_ctrl_in_requests) \
	X("usb_ctrl_ns_avg", ax_stats_latency_avg(&usb_ctrl_hist)) \
	X("usb_ctrl_ns_max", usb_ctrl_hist.max_ns) \
	X("usb_ctrl_ns_p50", ax_stats_latency_percentile(&usb_ctrl_hist, 50)) \
	X("usb_ctrl_ns_p95", ax_stats_latency_percentile(&usb_ctrl_hist, 95)) \
	X("usb_ctrl_ns_p99", ax_stats_latency_percentile(&usb_ctrl_hist, 99)) \
	X("usb_ctrl_ns_samples", usb_ctrl_hist.samples) \
	X("usb_ctrl_out_bytes", axdev->usb_ctrl_out_bytes) \
	X("usb_ctrl_out_requests", axdev->usb_ctrl_out_requests) \
	X("vlan_rx_offload", !!(netdev->features & NETIF_F_HW_VLAN_CTAG_RX)) \
	X("vlan_tx_offload", !!(netdev->features & NETIF_F_HW_VLAN_CTAG_TX))

#define AX_STATS_NAME(name, value) name,
static const char ax88179a_gstrings[][ETH_GSTRING_LEN] = {
	AX_STATS_TABLE(AX_STATS_NAME)
};
#undef AX_STATS_NAME

static u64 ax_stats_latency_avg(const struct ax_latency_histogram *hist)
{
	return hist->samples ? div64_u64(hist->total_ns, hist->samples) : 0;
}

static u64 ax_stats_latency_percentile(const struct ax_latency_histogram *hist,
				       unsigned int percentile)
{
	u64 target, cumulative = 0;
	unsigned int i;

	if (!hist->samples)
		return 0;

	target = DIV_ROUND_UP_ULL(hist->samples * percentile, 100);
	for (i = 0; i < AX_STATS_LATENCY_BUCKETS; i++) {
		cumulative += hist->buckets[i];
		if (cumulative >= target)
			return (1ULL << i) * NSEC_PER_USEC;
	}

	return (1ULL << (AX_STATS_LATENCY_BUCKETS - 1)) * NSEC_PER_USEC;
}

static u64 ax_stats_ptp_available(struct ax_device *axdev)
{
#ifdef ENABLE_PTP_FUNC
	return !!axdev->ptp_cfg;
#else
	return 0;
#endif
}

int ax88179a_get_sset_count(struct net_device *netdev, int sset)
{
	switch (sset) {
	case ETH_SS_STATS:
		return ARRAY_SIZE(ax88179a_gstrings);
	default:
		return -EOPNOTSUPP;
	}
}

void ax88179a_get_strings(struct net_device *netdev, u32 stringset, u8 *data)
{
	switch (stringset) {
	case ETH_SS_STATS:
		memcpy(data, ax88179a_gstrings, sizeof(ax88179a_gstrings));
		break;
	default:
		break;
	}
}

void ax88179a_get_ethtool_stats(struct net_device *netdev,
			  struct ethtool_stats *stats, u64 *data)
{
	struct net_device_stats *net_stats = ax_get_stats(netdev);
	struct ax_device *axdev = netdev_priv(netdev);
	u64 tx_inflight[AX_TX_MAX_QUEUE_SIZE] = { 0 };
	u64 tx_queue_depths[AX_TX_MAX_QUEUE_SIZE] = { 0 };
	u64 total_tx_inflight = 0, total_tx_queue_depth = 0;
	u32 link_speed_mbps = 0;
	struct ax_latency_histogram rx_urb_hist, tx_urb_hist;
	struct ax_latency_histogram rx_fixup_hist, tx_batch_hist;
	struct ax_latency_histogram usb_ctrl_hist;
	unsigned long flags;
	int i;

	for (i = 0; i < axdev->tx_queue_num; i++) {
		tx_inflight[i] = atomic_read(&axdev->tx_inflight[i]);
		tx_queue_depths[i] = skb_queue_len(&axdev->tx_queue[i]);
		total_tx_inflight += tx_inflight[i];
		total_tx_queue_depth += tx_queue_depths[i];
	}

	if (netif_carrier_ok(netdev)) {
		switch (axdev->link_info.eth_speed) {
		case ETHER_LINK_10:
			link_speed_mbps = 10;
			break;
		case ETHER_LINK_100:
			link_speed_mbps = 100;
			break;
		case ETHER_LINK_1000:
			link_speed_mbps = 1000;
			break;
		default:
			break;
		}
	}

	spin_lock_irqsave(&axdev->diag_lock, flags);
	rx_urb_hist = axdev->rx_urb_latency;
	tx_urb_hist = axdev->tx_urb_latency;
	rx_fixup_hist = axdev->rx_fixup_latency;
	tx_batch_hist = axdev->tx_batch_latency;
	usb_ctrl_hist = axdev->usb_ctrl_latency;
	spin_unlock_irqrestore(&axdev->diag_lock, flags);

#define AX_STATS_VALUE(name, value) *data++ = (value);
	AX_STATS_TABLE(AX_STATS_VALUE)
#undef AX_STATS_VALUE
}

#undef AX_STATS_TABLE



#ifdef ENABLE_PTP_FUNC
static int ax88179a_set_wol_get_ts_info
(struct net_device *dev, struct kernel_ethtool_ts_info *info)
{
	struct ax_device *axdev = (struct ax_device *)netdev_priv(dev);
	struct ax_ptp_cfg *ptp_cfg = axdev->ptp_cfg;

	info->so_timestamping =
			SOF_TIMESTAMPING_TX_SOFTWARE |
			SOF_TIMESTAMPING_RX_SOFTWARE |
			SOF_TIMESTAMPING_SOFTWARE |
			SOF_TIMESTAMPING_TX_HARDWARE |
			SOF_TIMESTAMPING_RX_HARDWARE |
			SOF_TIMESTAMPING_RAW_HARDWARE;

	info->phc_index = ptp_cfg->phc_index;

	info->tx_types = BIT(HWTSTAMP_TX_OFF) |
			 BIT(HWTSTAMP_TX_ON) |
			 BIT(HWTSTAMP_TX_ONESTEP_SYNC) |
			 BIT(HWTSTAMP_TX_ONESTEP_P2P);

	info->rx_filters = BIT(HWTSTAMP_FILTER_NONE) |
			   BIT(HWTSTAMP_FILTER_PTP_V1_L4_EVENT) |
			   BIT(HWTSTAMP_FILTER_PTP_V1_L4_SYNC) |
			   BIT(HWTSTAMP_FILTER_PTP_V1_L4_DELAY_REQ) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_L4_EVENT) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_L4_SYNC) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_L2_EVENT) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_L2_SYNC) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ);

	return 0;
}
#endif

static const struct ethtool_ops ax88179a_ethtool_ops = {
	.supported_coalesce_params 	= ETHTOOL_COALESCE_RX_USECS |
					  ETHTOOL_COALESCE_RX_MAX_FRAMES |
					  ETHTOOL_COALESCE_USE_ADAPTIVE_RX |
					  ETHTOOL_COALESCE_TX_AGGR,
	.supported_ring_params		= ETHTOOL_RING_USE_RX_BUF_LEN,
	.get_drvinfo				= ax_get_drvinfo,
	.get_link_ksettings 		= ax_get_link_ksettings,
	.set_link_ksettings 		= ax_set_link_ksettings,
	.get_link					= ethtool_op_get_link,
	.get_msglevel				= ax_get_msglevel,
	.set_msglevel				= ax_set_msglevel,
	.get_wol					= ax_get_wol,
	.set_wol					= ax_set_wol,
	.get_eee					= ax88179a_get_eee,
	.set_eee					= ax88179a_set_eee,
	.get_coalesce				= ax88179a_get_coalesce,
	.set_coalesce				= ax88179a_set_coalesce,
	.get_ringparam				= ax88179a_get_ringparam,
	.set_ringparam				= ax88179a_set_ringparam,
	.get_tunable				= ax88179a_get_tunable,
	.set_tunable				= ax88179a_set_tunable,
	.get_phy_tunable			= ax88179a_get_phy_tunable,
	.set_phy_tunable			= ax88179a_set_phy_tunable,
	.get_strings				= ax88179a_get_strings,
	.get_sset_count 			= ax88179a_get_sset_count,
	.get_ethtool_stats 			= ax88179a_get_ethtool_stats,
	.get_pauseparam 			= ax_get_pauseparam,
	.set_pauseparam 			= ax_set_pauseparam,
	.get_regs_len				= ax_get_regs_len,
	.get_regs					= ax_get_regs,
#ifdef ENABLE_PTP_FUNC
	.get_ts_info				= ax88179a_set_wol_get_ts_info,
#else
	.get_ts_info				= ethtool_op_get_ts_info,
#endif
};

__cold int ax88179a_get_fw_version(struct ax_device *axdev)
{
	int i, ret = 0;

	for (i = 0; i < 3; i++) {
		ret = ax_read_cmd(axdev, AX88179A_ACCESS_BL, (0xFD + i),
				1, 1, &axdev->fw_version[i], 1);
		if (unlikely(ret < 0)) {
			axdev->fw_version[i] = ~0;
		}
	}

	ret = ax_read_cmd(axdev, AX88179A_ACCESS_BL, AX88179A_SW_REVERSION,
				1, 1, &axdev->fw_version[3], 0);
	if (unlikely(ret < 0))
		axdev->fw_version[3] = ~0;
	else
		axdev->fw_version[3] &= 0xFF;

	return ret;
}

__cold int ax88179a_signature(struct ax_device *axdev, struct _ax_ioctl_command *info)
{	
	// maybe simplify
	strscpy(info->sig, AX88179A_SIGNATURE, sizeof(info->sig));
    return 0;
}

__cold int ax88179a_read_version(struct ax_device *axdev,
			  struct _ax_ioctl_command *info)
{
	unsigned char temp[32] = {0};
	int ret;

	DEBUG_PRINTK("%s - Start", __func__);

	ret = ax88179a_get_fw_version(axdev);
	if (ret < 0){
        return ret;
	}

	scnprintf(temp, sizeof(temp), "v%d.%d.%d.%d",
			axdev->fw_version[0], axdev->fw_version[1],
			axdev->fw_version[2], axdev->fw_version[3]);

	memcpy(&info->version.version, temp, 16);

	return ret;
}

int ax88179a_get_dev_desc(struct ax_device *axdev,
				struct _ax_ioctl_command *info)
{
	char serial_num[19] = {0};
	uint32_t serial_num_size = sizeof(serial_num);
	int ret;

	DEBUG_PRINTK("%s - Start", __func__);

	info->ax_dev_desc.bcd_id = le16_to_cpu(axdev->udev->descriptor.bcdDevice);

	ret = usb_string(axdev->udev, axdev->udev->descriptor.iSerialNumber,
			 serial_num, serial_num_size);
	if (ret < 0)
		return ret;
	memcpy(info->ax_dev_desc.serial_num, serial_num, serial_num_size);

	return 0;
}

int ax88179a_write_flash(struct ax_device *axdev,
			 struct _ax_ioctl_command *info)
{
	int i, ret;
	u8 *buf = NULL;
	u8 *block;

	DEBUG_PRINTK("%s - Start", __func__);

	buf = kzalloc(256, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	block = buf;

	ret = ax_write_cmd(axdev, AX88179A_FLASH_WEN, 0, 0, 0, NULL);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash write enable failed");
		info->flash.status = -ERR_FALSH_WRITE_EN;
		goto out;
	}

	for (i = info->flash.offset;
	     i < (info->flash.length + info->flash.offset);
	     i += 256) {
		if (copy_from_user(block,
				   (void __user *)&info->flash.buf[i], 256)) {
			netdev_err(axdev->netdev,
				   "copy_from_user offset: 0x%x failed", i);
			ret = -EFAULT;
			goto out;
		}

		ret = ax_write_cmd(axdev, AX88179A_FLASH_WRITE,
					(u16)((i >> 16) & 0xFFFF),
					(u16)(i & 0xFFFF), 256, block);
		if (ret < 0) {
			netdev_err(axdev->netdev,
				   "Flash write offset: 0x%x failed", i);
			info->flash.status = -ERR_FALSH_WRITE;
			goto out;
		}
		udelay(10000);
	}

	ret = ax_write_cmd(axdev, AX88179A_FLASH_WDIS, 0, 0, 0, NULL);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash write disable failed");
		info->flash.status = -ERR_FALSH_WRITE_DIS;
		return ret;
	}
out:
	kfree(buf);

	return ret;
}

int ax88179a_read_flash(struct ax_device *axdev, struct _ax_ioctl_command *info)
{
	int i, ret = 0;
	void *buf = NULL;
	u8 *block;

	DEBUG_PRINTK("%s - Start", __func__);

	buf = kzalloc(256, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	block = buf;

	for (i = info->flash.offset;
	     i < (info->flash.length + info->flash.offset);
	     i += 256) {
		ret = ax_read_cmd(axdev, AX88179A_FLASH_READ,
				  (u16)((i >> 16) & 0xFFFF),
				  (u16)(i & 0xFFFF), 256, block, 0);
		if (ret < 0) {
			netdev_err(axdev->netdev,
				   "Flash read offset: 0x%x failed", i);
			info->flash.status = -ERR_FALSH_READ;
			break;
		}

		if (copy_to_user((void __user *)&info->flash.buf[i],
				 block, 256)) {
			netdev_err(axdev->netdev,
				   "copy_to_user offset: 0x%x failed", i);
			ret = -EFAULT;
			break;
		}
	}

	kfree(buf);

	return ret;
}

int ax88179a_program_efuse(struct ax_device *axdev,
			   struct _ax_ioctl_command *info)
{
	int ret = 0;
	u16 offset = (u16)(info->flash.offset * 16);
	u8 buf[20] = {0};

	DEBUG_PRINTK("%s - Start offset: %d (0x%x)", __func__, offset, offset);

	if (copy_from_user(buf, (void __user *)info->flash.buf, 20)) {
		netdev_err(axdev->netdev,
			   "copy_from_user efuse offset: 0x%x failed", offset);
		return -EFAULT;
	}

	ret = ax_write_cmd(axdev, AX_ACCESS_EFUSE, offset, 0, 20, buf);
	if (ret < 0) {
		netdev_err(axdev->netdev,
			   "eFuse write offset: 0x%x failed", offset);
		info->flash.status = -ERR_EFUSE_WRITE;
		return ret;
	}

	return ret;
}

int ax88179a_dump_efuse(struct ax_device *axdev, struct _ax_ioctl_command *info)
{
	int ret = 0;
	u16 offset = (u16)(info->flash.offset * 16);
	u8 buf[20] = {0};

	DEBUG_PRINTK("%s - Start offset: %d (0x%x)", __func__, offset, offset);

	ret = ax_read_cmd(axdev, AX_ACCESS_EFUSE, offset, 0, 20, buf, 0);
	if (ret < 0) {
		netdev_err(axdev->netdev,
			   "eFuse read offset: 0x%x failed", offset);
		info->flash.status = -ERR_EFUSE_READ;
		return ret;
	}

	if (copy_to_user((void __user *)info->flash.buf, buf, 20)) {
		netdev_err(axdev->netdev,
			   "copy_to_user efuse offset: 0x%x failed", offset);
		return -EFAULT;
	}

	return 0;
}

int ax88179a_boot_to_rom(struct ax_device *axdev,
			 struct _ax_ioctl_command *info)
{
	u8 reg8;

	DEBUG_PRINTK("%s - Start", __func__);

	ax_read_cmd(axdev, AX_ACCESS_MAC, AX_MONITOR_MODE, 1, 1, &reg8, 1);

	usb_control_msg(axdev->udev, usb_sndctrlpipe(axdev->udev, 0),
			      AX88179A_BOOT_TO_ROM,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      0x5A5A, 0xA5A5, NULL, 0, 1000);

	return 0;
}

int ax88179a_erase_flash(struct ax_device *axdev,
			 struct _ax_ioctl_command *info)
{
	int ret = 0;
	int reg;

	DEBUG_PRINTK("%s - Start", __func__);

	ret = ax_write_cmd(axdev, AX88179A_FLASH_WEN, 0, 0, 0, NULL);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash write enable failed");
		info->flash.status = -ERR_FALSH_WRITE_EN;
		return ret;
	}
	if (axdev->chip_version == AX_VERSION_AX88279A) {
		reg = AX_FLASH_TIMEOUT;
		ret = ax_write_cmd(axdev, AX88179A_FLASH_ACCESS_TIMER,
							1, 0, 4, &reg);
	}
	ret = usb_control_msg(axdev->udev, usb_sndctrlpipe(axdev->udev, 0),
			      AX88179A_FLASH_ERASE_ALL,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      0, 0, NULL, 0, AX_FLASH_TIMEOUT);

	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash erase all failed");
		info->flash.status = -ERR_FALSH_ERASE_ALL;
		return ret;
	}

	ret = ax_write_cmd(axdev, AX88179A_FLASH_WDIS, 0, 0, 0, NULL);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash write disable failed");
		info->flash.status = -ERR_FALSH_WRITE_DIS;
		return ret;
	}

	return 0;
}

int ax88179a_erase_sector_flash(struct ax_device *axdev,
			 struct _ax_ioctl_command *info)
{
	int ret = 0;

	DEBUG_PRINTK("%s - Start", __func__);

	ret = ax_write_cmd(axdev, AX88179A_FLASH_WEN, 0, 0, 0, NULL);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash write enable failed");
		info->flash.status = -ERR_FALSH_WRITE_EN;
		return ret;
	}

	ret = usb_control_msg(axdev->udev, usb_sndctrlpipe(axdev->udev, 0),
			      AX88179A_FLASH_ERASE_SECTION,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      (info->flash.offset >> 16) & 0xFFFF, info->flash.offset & 0xFFFF,
				  NULL, 0, 600000);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash erase sector failed");
		info->flash.status = -ERR_FALSH_ERASE_ALL;
		return ret;
	}

	ret = ax_write_cmd(axdev, AX88179A_FLASH_WDIS, 0, 0, 0, NULL);
	if (ret < 0) {
		netdev_err(axdev->netdev, "Flash write disable failed");
		info->flash.status = -ERR_FALSH_WRITE_DIS;
		return ret;
	}

	return 0;
}

int ax88179a_sw_reset(struct ax_device *axdev, struct _ax_ioctl_command *info)
{
	void *buf = NULL;

	DEBUG_PRINTK("%s - Start", __func__);

	buf = kzalloc(sizeof(u32), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	{
		u32 init_val = 1;

		memcpy(buf, &init_val, sizeof(init_val));
	}
	if (axdev->chip_version == AX_VERSION_AX88279A) {
		ax_write_cmd(axdev, 0xE2, 0, 0, 0, NULL);
	} else if (axdev->chip_version >= AX_VERSION_AX88279) {
		*((u8 *)buf) = 0x41;
		ax_write_cmd(axdev, 0x2A, 0xAA00, 0, 1, buf);
	} else {
		usb_control_msg(axdev->udev, usb_sndctrlpipe(axdev->udev, 0), 0x10,
			USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			0x18E8, 0x000F, buf, 4, 10);
	}

	kfree(buf);

	return 0;
}

#define AX_MDIO_WRITE(offset, value) \
	ax_mdio_write(netdev, phy_id, (offset), (value))

#define AX_PBUS_WRITE(offset, value) ({\
	u32 __reg32 = (u32)(value);\
	ax_write_cmd(axdev, AX_PBUS_A32,\
		((offset) & 0xFFFF), ((offset) >> 16),\
		4, &__reg32);\
})

int ax88179a_ieee_test(struct ax_device *axdev, struct _ax_ioctl_command *info)
{
	struct net_device *netdev = axdev->netdev;
	int phy_id = axdev->mii.phy_id;
	int ret;

	DEBUG_PRINTK("%s - Start", __func__);
	DEBUG_PRINTK("Stop: %d", info->ieee.stop);
	DEBUG_PRINTK("Speed: %d", info->ieee.speed);
	DEBUG_PRINTK("Type: %d", info->ieee.type);
	DEBUG_PRINTK("Subtype: %d", info->ieee.subtype);

	if (info->ieee.speed == 1000 && axdev->chip_pin == CHIP_32PIN) {
		netdev_err(axdev->netdev, "Invalid Chip pin");
		info->ieee.status = -ERR_IEEE_INVALID_CHIP;
		return -EINVAL;
	}

	if (info->ieee.stop) {
		ret = ax88179a_set_phy_power(axdev, false, 0);
		if (ret < 0)
			return ret;
		msleep(500);

		ret = ax88179a_set_phy_power(axdev, true, 0);
		if (ret < 0)
			return ret;
		msleep(500);

		switch (info->ieee.speed) {
		case 1000:
		case 100:
			break;
		case 10:
			AX_MDIO_WRITE(0x00, 0x0100);
			AX_MDIO_WRITE(0x0D, 0x001E);
			AX_MDIO_WRITE(0x0E, 0x0145);
			AX_MDIO_WRITE(0x0D, 0x401E);
			AX_MDIO_WRITE(0x0E, 0x5010);
			AX_MDIO_WRITE(0x0D, 0x001F);
			AX_MDIO_WRITE(0x0E, 0x027B);
			AX_MDIO_WRITE(0x0D, 0x401F);
			AX_MDIO_WRITE(0x0E, 0x1177);
			break;
		default:
			return -EINVAL;
		};
	} else {
		switch (info->ieee.type) {
		case IEEE_1000M1:
			AX_MDIO_WRITE(0x09, 0x2700);
			break;
		case IEEE_1000M2:
			AX_MDIO_WRITE(0x09, 0x4700);
			break;
		case IEEE_1000M3:
			AX_MDIO_WRITE(0x09, 0x6700);
			break;
		case IEEE_1000M4:
			AX_MDIO_WRITE(0x09, 0x8700);
			break;
		case IEEE_100CA:
			AX_MDIO_WRITE(0x00, 0x2100);
			AX_MDIO_WRITE(0x0D, 0x001E);
			AX_MDIO_WRITE(0x0E, 0x0145);
			AX_MDIO_WRITE(0x0D, 0x401E);
			AX_MDIO_WRITE(0x0E, 0x5010);
			break;
		case IEEE_100CB:
			AX_MDIO_WRITE(0x00, 0x2100);
			AX_MDIO_WRITE(0x0D, 0x001E);
			AX_MDIO_WRITE(0x0E, 0x0145);
			AX_MDIO_WRITE(0x0D, 0x401E);
			AX_MDIO_WRITE(0x0E, 0x5018);
			break;
		case IEEE_10R:
			ret = ax88179a_set_phy_power(axdev, false, 0);
			if (ret < 0)
				return ret;
			msleep(100);

			ret = ax88179a_set_phy_power(axdev, true, 0);
			if (ret < 0)
				return ret;
			AX_MDIO_WRITE(0x00, 0x0100);
			AX_MDIO_WRITE(0x0D, 0x001E);
			AX_MDIO_WRITE(0x0E, 0x0145);
			AX_MDIO_WRITE(0x0D, 0x401E);
			AX_MDIO_WRITE(0x0E, 0x5010);
			AX_MDIO_WRITE(0x0D, 0x001F);
			AX_MDIO_WRITE(0x0E, 0x027B);
			AX_MDIO_WRITE(0x0D, 0x401F);
			AX_MDIO_WRITE(0x0E, 0x1177);
			AX_MDIO_WRITE(0x00, 0x0800);
			AX_MDIO_WRITE(0x1F, 0x0001);
			AX_MDIO_WRITE(0x1D, 0xF842);
			ret = ax_mmd_write(axdev->netdev, 0x1E, 0x01A3, 0x2);
			if (ret < 0)
				return ret;
			ret = ax_mmd_write(axdev->netdev, 0x1E, 0x01A4, 0x110e);
			if (ret < 0)
				return ret;
			AX_MDIO_WRITE(0x1F, 0x0000);
			AX_MDIO_WRITE(0x00, 0x0100);
			break;
		case IEEE_10FF:
			ret = ax88179a_set_phy_power(axdev, false, 0);
			if (ret < 0)
				return ret;
			msleep(100);

			ret = ax88179a_set_phy_power(axdev, true, 0);
			if (ret < 0)
				return ret;
			AX_MDIO_WRITE(0x00, 0x0100);
			AX_MDIO_WRITE(0x0D, 0x001E);
			AX_MDIO_WRITE(0x0E, 0x0145);
			AX_MDIO_WRITE(0x0D, 0x401E);
			AX_MDIO_WRITE(0x0E, 0x5010);
			AX_MDIO_WRITE(0x0D, 0x001F);
			AX_MDIO_WRITE(0x0E, 0x027B);
			AX_MDIO_WRITE(0x0D, 0x401F);
			AX_MDIO_WRITE(0x0E, 0x1177);
			AX_MDIO_WRITE(0x00, 0x0800);
			AX_MDIO_WRITE(0x1F, 0x0001);
			AX_MDIO_WRITE(0x1D, 0xF840);
			ret = ax_mmd_write(axdev->netdev, 0x1E, 0x01A3, 0x0000);
			if (ret < 0)
				return ret;
			AX_MDIO_WRITE(0x1F, 0x0000);
			AX_MDIO_WRITE(0x00, 0x0100);
			break;
		case IEEE_10MDI:
			AX_MDIO_WRITE(0x00, 0x0100);
			AX_MDIO_WRITE(0x0D, 0x001E);
			AX_MDIO_WRITE(0x0E, 0x0145);
			AX_MDIO_WRITE(0x0D, 0x401E);
			AX_MDIO_WRITE(0x0E, 0x5010);
			AX_MDIO_WRITE(0x0D, 0x001F);
			AX_MDIO_WRITE(0x0E, 0x027B);
			AX_MDIO_WRITE(0x0D, 0x401F);
			AX_MDIO_WRITE(0x0E, 0x1177);
			break;
		default:
			return -EINVAL;
		};
	}

	return 0;
}

int ax88179a_autosuspend_en(struct ax_device *axdev,
			    struct _ax_ioctl_command *info)
{
	DEBUG_PRINTK("%s - Start", __func__);

	if (axdev->autosuspend_is_supported) {
		if (info->autosuspend.enable)
			usb_enable_autosuspend(axdev->udev);
		else
			usb_disable_autosuspend(axdev->udev);
	}

	return 0;
}

static IOCTRL_TABLE ax88179a_tbl[] = {
	ax88179a_signature,
	ax_usb_command,
	ax88179a_read_version,
	ax88179a_write_flash,
	ax88179a_boot_to_rom,
	ax88179a_erase_flash,
	ax88179a_sw_reset,
	ax88179a_read_flash,
	ax88179a_program_efuse,
	ax88179a_dump_efuse,
	ax88179a_ieee_test,
	ax88179a_autosuspend_en,
	ax88179a_erase_sector_flash,
	ax88179a_get_dev_desc,
};

#ifdef ENABLE_PTP_FUNC
static int ax88179a_hwtstamp_ioctl
(struct net_device *dev, struct ifreq *ifr, int cmd)
{
	struct hwtstamp_config config;

	if (copy_from_user(&config, ifr->ifr_data, sizeof(config)))
		return -EFAULT;

	if (config.flags)
		return -EINVAL;

	switch (config.rx_filter) {
	case HWTSTAMP_FILTER_NONE:
		break;
	case HWTSTAMP_FILTER_PTP_V1_L4_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L4_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L2_EVENT:
	case HWTSTAMP_FILTER_ALL:
	case HWTSTAMP_FILTER_PTP_V1_L4_SYNC:
	case HWTSTAMP_FILTER_PTP_V1_L4_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_L2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L4_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_DELAY_REQ:
		config.rx_filter = HWTSTAMP_FILTER_ALL;
		break;
	default:
		return -ERANGE;
	}

	return copy_to_user(ifr->ifr_data, &config, sizeof(config)) ?
		-EFAULT : 0;
}
#endif

int __cold ax88179a_siocdevprivate(struct net_device *netdev, struct ifreq *rq,
			    void __user *udata, int cmd)
{
	struct ax_device *axdev = netdev_priv(netdev);
	struct _ax_ioctl_command info;
	void __user *uptr = (void __user *) rq->ifr_data;
	int ret = 0;

	switch (cmd) {
	case AX_PRIVATE:
		if (copy_from_user(&info, uptr,
				   sizeof(struct _ax_ioctl_command))) {
			netdev_err(netdev, "copy_from_user, return -EFAULT");
			return -EFAULT;
		}
		if (info.ax_cmd_sig != AX_PRIV_SIGNATURE) {
			netdev_err(netdev, "IOCTL command isn't private");
			return -EFAULT;
		}
		DEBUG_PRINTK("ioctl_cmd: %d", info.ioctl_cmd);
		if (info.ioctl_cmd >= ARRAY_SIZE(ax88179a_tbl))
			return -EINVAL;
		ret = (*ax88179a_tbl[info.ioctl_cmd])(axdev, &info);
		if (ret < 0)
			netdev_err(netdev, "ax88179a_tbl, return %d", ret);

		if (copy_to_user(uptr, &info,
				 sizeof(struct _ax_ioctl_command))) {
			netdev_err(netdev, "copy_to_user failed");
			return ret;
		}

		break;
	default:
		ret = -EOPNOTSUPP;
	}

	return ret;
}

int ax88179a_ioctl(struct net_device *netdev, struct ifreq *rq, int cmd)
{
	struct ax_device *axdev = netdev_priv(netdev);

#ifdef ENABLE_PTP_FUNC
	if (cmd == SIOCSHWTSTAMP)
		return ax88179a_hwtstamp_ioctl(netdev, rq, cmd);
#endif
	return generic_mii_ioctl(&axdev->mii, if_mii(rq), cmd, NULL);
}

static __cold int ax88179a_autodetach(struct ax_device *axdev, int no_pm)
{
	usb_write_function fnw;
	u16 value;

	if (!no_pm)
		fnw = ax_write_cmd;
	else
		fnw = ax_write_cmd_nopm;

	value = ((axdev->autodetach) ? 1 : 0) | (u16)AX88179A_AUTODETACH_DELAY;

	return fnw(axdev, AX88179A_AUTODETACH, value, 0, 0, NULL);
}

static __cold bool ax88179a_check_phy_power(struct ax_device *axdev)
{
	u8 reg8 = 0;
	int ret = 0;

	ret = ax_read_cmd_nopm(axdev, AX88179A_PHY_POWER, 0, 0, 1, &reg8, 1);
	if (ret < 0)
		return false;

	return !!(reg8 & AX_PHY_POWER);
}

static __cold int ax88179a_set_phy_power(struct ax_device *axdev, bool on, int no_pm)
{
	u8 reg8;
	int ret;
	usb_write_function fnw;

	if (!no_pm)
		fnw = ax_write_cmd;
	else
		fnw = ax_write_cmd_nopm;

	reg8 = (on) ? AX_PHY_POWER : 0;

	ret = fnw(axdev, AX88179A_PHY_POWER, 0, 0, 1, &reg8);
	if (ret < 0)
		return ret;

	msleep(250);

#ifdef ENABLE_INT_AGGRESSIVE
	if (on) {
		ret = fnw(axdev, 0x32, 0x0003, 0, 0, NULL);
		if (ret < 0) {
			axdev->int_aggressive_apply_errors++;
			ax_netdev_warn_ratelimited(axdev->netdev,
				"INT_AGGRESSIVE vendor request 0x32 failed: %d\n",
				ret);
		} else {
			axdev->int_aggressive_apply_count++;
			netdev_info(axdev->netdev,
				"INT_AGGRESSIVE issued vendor request 0x32 (value=0x0003, index=0, length=0); hardware effect is undocumented\n");
		}
	}
#endif
	return 0;
}

static __cold int ax88179a_bind(struct ax_device *axdev)
{
	struct net_device *netdev = axdev->netdev;
	u16 wvalue = 0;
	int max_mtu;
	int ret;

        ax88179a_get_fw_version(axdev);
        
	PRINT_VERSION_179(axdev, AX_DRIVER_STRING_179A_772D);

#ifdef ENABLE_PTP_FUNC
	wvalue |= AX_USB_EP4_EN;
#endif

	ret = ax_write_cmd_nopm(axdev, AX_FW_MODE, AX_FW_MODE_179A, wvalue, 0, NULL);
	if (ret < 0)
		return ret;

	ret = ax_write_cmd_nopm(axdev, AX_RELOAD_FLASH_EFUSE, 0, 0, 0, NULL);
	if (ret < 0)
		return ret;

#ifndef ENABLE_LPM
	u32 reg32;
	ret = ax_read_cmd_nopm(axdev, AX88179A_USB_DC, 0x3404, 0, 4, &reg32, 0);
	if (ret < 0)
		return ret;

	reg32 &= 0xFFFF98FF;
	reg32 |= 0x00006100;

	ret = ax_write_cmd_nopm(axdev, AX88179A_USB_DC, 0x3404, 0, 4, &reg32);
	if (ret < 0)
		return ret;
	ret = 0;
#endif

	netdev_features_t ax_safe_offloads =
		/* Verified working in live QEMU + USB passthrough Ping/TCP/GRE/IPIP/IPv6 tests: */
		NETIF_F_HW_CSUM | /* tx-checksum-ip-generic: on (mutually exclusive with IP_CSUM|IPV6_CSUM) */
		// disabled (mutually exclusive with NETIF_F_HW_CSUM): NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM |
		NETIF_F_SG |
		NETIF_F_TSO |
		NETIF_F_TSO6 |
		NETIF_F_TSO_ECN |
		NETIF_F_TSO_MANGLEID |
		NETIF_F_GSO_ACCECN |
		NETIF_F_FRAGLIST |
		NETIF_F_RXCSUM |
		NETIF_F_HIGHDMA |
		NETIF_F_NTUPLE |
		NETIF_F_RXHASH |
		NETIF_F_GSO_ROBUST |
		NETIF_F_GSO_PARTIAL |
		NETIF_F_GRO_HW |
		NETIF_F_GRO_FRAGLIST |
		NETIF_F_GSO_FRAGLIST |
		NETIF_F_GSO_IPXIP4 |
		NETIF_F_GSO_IPXIP6 |
		NETIF_F_GSO_GRE |
		NETIF_F_GSO_GRE_CSUM |
		NETIF_F_GSO_UDP_TUNNEL |
		NETIF_F_GSO_UDP_TUNNEL_CSUM |
		NETIF_F_GSO_TUNNEL_REMCSUM |
		NETIF_F_GSO_SCTP |
		NETIF_F_SCTP_CRC |
		NETIF_F_GSO_ESP |
		NETIF_F_GSO_UDP_L4 |
		NETIF_F_HW_TC |
		// disabled (NULL instruction jump RIP 0x0 in macvlan_open; requires ndo_dfwd_add_station): NETIF_F_HW_L2FW_DOFFLOAD |
		NETIF_F_RX_UDP_TUNNEL_PORT |
		// disabled (not an offload): NETIF_F_LOOPBACK |
		NETIF_F_HW_VLAN_STAG_TX |
		NETIF_F_HW_VLAN_STAG_RX |
		NETIF_F_NOCACHE_COPY;

	/* Verified failing/crashing in empirical tests (kept commented for reference):
	 * // disabled (breaks PING & TCP connectivity in live test; requires xfrmdev_ops): NETIF_F_HW_ESP |
	 * // disabled (breaks PING & TCP connectivity in live test; requires xfrmdev_ops): NETIF_F_HW_ESP_TX_CSUM |
	 * // disabled (instant kernel NULL deref CR2 0x10 on modprobe tls; requires tlsdev_ops): NETIF_F_HW_TLS_TX | NETIF_F_HW_TLS_RX |
	 * // disabled (instant kernel NULL deref on macsec link creation; requires macsec_ops): NETIF_F_HW_MACSEC |
	 * // disabled (instant kernel NULL deref Oops 0010 on 802.1ad VLAN add; requires ndo_vlan_rx_add_vid): NETIF_F_HW_VLAN_STAG_FILTER |
	 * // disabled (triggers net/core/dev.c WARN 'Buggy VLAN acceleration in driver!' on register_netdevice): NETIF_F_HW_VLAN_CTAG_FILTER |
	 * // disabled (FCoE storage frames without ASIC FCoE support): NETIF_F_FCOE_CRC | NETIF_F_FSO |
	 * // disabled (IEC 62439-3 dual-port HSR ring tag insertion/duplication): NETIF_F_HW_HSR_TAG_INS | NETIF_F_HW_HSR_TAG_RM | NETIF_F_HW_HSR_FWD | NETIF_F_HW_HSR_DUP |
	 * // disabled (negative flag that disables all VLAN support): NETIF_F_VLAN_CHALLENGED |
	 */

	netdev_features_t ax_vlan_tag_offloads =
		NETIF_F_HW_VLAN_CTAG_RX |
		NETIF_F_HW_VLAN_CTAG_TX;

	/* Auto-enable all verified safe offloads at boot without manual ethtool -K */
	netdev->features |= ax_safe_offloads | ax_vlan_tag_offloads;
	netdev->hw_features |= ax_safe_offloads | ax_vlan_tag_offloads | NETIF_F_RXALL;
	/* Inherited by 802.1Q VLAN upper interfaces */
	netdev->vlan_features |= ax_safe_offloads;
	/* Inherited by encapsulated tunnels (GRE, IPIP, VXLAN, Geneve); keep inner csums in SW */
	netdev->hw_enc_features |= ax_safe_offloads & ~(NETIF_F_HW_CSUM | NETIF_F_GSO_GRE_CSUM | NETIF_F_GSO_UDP_TUNNEL_CSUM);
	/* Inherited by MPLS upper interfaces & IP header ID mangling for TSO/GSO */
	netdev->mpls_features |= ax_safe_offloads;
	netdev->mangleid_features |= NETIF_F_TSO | NETIF_F_TSO6 | NETIF_F_GSO_GRE | NETIF_F_GSO_IPXIP4;

	if (axdev->chip_version == AX_VERSION_AX88279A)
		max_mtu = AX88279A_MAX_MTU;
	else
		max_mtu = AX88179A_MAX_MTU;

	netdev->max_mtu = max_mtu;
	if (le16_to_cpu(axdev->udev->descriptor.bcdDevice) == AX_BCDDEVICE_ID_772D) {
		axdev->rx_max = AX88772_MAX_RX;
		axdev->tx_max = AX88772_MAX_TX;
		axdev->rx_buf = AX88772_BUF_RX_SIZE;
		axdev->tx_buf = AX88772_BUF_TX_SIZE;
	} else {
		axdev->rx_max = AX88179_MAX_RX;
		axdev->tx_max = AX88179_MAX_TX;
		axdev->rx_buf = axdev->driver_info->buf_rx_size;
		axdev->tx_buf = AX88179_BUF_TX_SIZE;
	}
	if (axdev->chip_version == AX_VERSION_AX88279A) {
		axdev->tx_casecade_size = axdev->tx_buf - (1 * KB_SIZE);
		axdev->gso_max_size = min_t(u32, TX_CASECADES_SIZE, axdev->tx_casecade_size) - AX88179A_TX_HEADER_SIZE;
	} else {
		axdev->tx_casecade_size = (TX_CASECADES_SIZE >= axdev->tx_buf) ?
		  (axdev->tx_buf - (1 * KB_SIZE)) 	   :
								  (TX_CASECADES_SIZE);
		axdev->gso_max_size = axdev->tx_casecade_size - AX88179A_TX_HEADER_SIZE;
	}

	axdev->mii.supports_gmii = true;
	axdev->mii.dev = netdev;
	axdev->mii.mdio_read = ax_mdio_read;
	axdev->mii.mdio_write = ax_mdio_write;
	axdev->mii.phy_id_mask = 0x3F;
	axdev->mii.reg_num_mask = 0x1F;
	axdev->mii.phy_id = AX88179A_PHY_ID;
	netif_set_tso_max_size(netdev, axdev->gso_max_size);
	axdev->bin_setting.custom = false;
	axdev->tx_align_len = 8;
	axdev->coalesce = 0;
	axdev->rx_buf_max = axdev->rx_buf;
	axdev->rx_frames = 0x40;
	axdev->rx_copybreak = 256;
	axdev->tx_copybreak = 128;
	axdev->tx_aggr_max_frames = 0;
	axdev->ephy_edpd = false;
	axdev->rx_free_buf_low_min = 0x11FF;
	axdev->adaptive_rx = true;
	INIT_DELAYED_WORK(&axdev->adaptive_rx_work, ax88179a_adaptive_rx_work);

	netdev->ethtool_ops = &ax88179a_ethtool_ops;

	axdev->netdev->netdev_ops = &ax88179a_netdev_ops;

#ifdef ENABLE_PTP_FUNC
	ret = ax_ptp_register(axdev);
	if (ret < 0)
		netdev_warn(netdev,
			    "Failed to register PHC device. (%d)\n", ret);
#endif

#ifdef ENABLE_AUTOSUSPEND
	axdev->autosuspend_is_supported = true;
	usb_enable_autosuspend(axdev->udev);
#else
	axdev->autosuspend_is_supported = false;
	usb_disable_autosuspend(axdev->udev);
#endif

	return ret;
}

static __cold void ax88179a_unbind(struct ax_device *axdev)
{
	cancel_delayed_work_sync(&axdev->adaptive_rx_work);
#ifdef ENABLE_PTP_FUNC
	ax_ptp_unregister(axdev);
#endif
}

static __cold int ax88179a_stop(struct ax_device *axdev)
{
	u16 reg16;

	cancel_delayed_work_sync(&axdev->adaptive_rx_work);

	reg16 = AX_RX_CTL_STOP;
	ax_write_cmd(axdev, AX_ACCESS_MAC, AX_MEDIUM_STATUS_MODE, 2, 2, &reg16);

#ifdef ENABLE_PTP_FUNC
	ax88279_stop_get_ts(axdev);
#endif

	ax88179a_set_phy_power(axdev, false, 0);

	return 0;
}

__cold void ax88179a_set_multicast(struct net_device *netdev)
{
	struct ax_device *axdev = netdev_priv(netdev);
	u8 *m_filter = axdev->m_filter;
	int mc_count = 0;

	if (!test_bit(AX_ENABLE, &axdev->flags))
		return;

	mc_count = netdev_mc_count(netdev);

	axdev->rxctl = (AX_RX_CTL_START | AX_RX_CTL_AB
				   | ((axdev->ipalign) ? (AX_RX_CTL_IPE) : 0));

	if (netdev->flags & IFF_PROMISC) {
		axdev->rxctl |= AX_RX_CTL_PRO;
	} else if (netdev->flags & IFF_ALLMULTI || mc_count > AX_MAX_MCAST) {
		axdev->rxctl |= AX_RX_CTL_AMALL;
	} else if (netdev_mc_empty(netdev)) {
	} else {
		u32 crc_bits;
		struct netdev_hw_addr *ha = NULL;

		memset(m_filter, 0, AX_MCAST_FILTER_SIZE);
		netdev_for_each_mc_addr(ha, netdev) {
			crc_bits = ether_crc(ETH_ALEN, ha->addr) >> 26;
			*(m_filter + (crc_bits >> 3)) |= 1 << (crc_bits & 7);
		}
		ax_write_cmd_async(axdev, AX_ACCESS_MAC, AX_MULTI_FILTER_ARRY,
				   AX_MCAST_FILTER_SIZE, AX_MCAST_FILTER_SIZE,
				   m_filter);

		axdev->rxctl |= AX_RX_CTL_AM;
	}

	ax_write_cmd_async(axdev, AX_ACCESS_MAC, AX_RX_CTL,
			   2, 2, &axdev->rxctl);
}

static __cold int ax88179a_hw_init(struct ax_device *axdev, int no_pm)
{
	u16 reg16;
	u8 reg8;
	int ret;
	usb_read_function fnr;
	usb_write_function fnw;

	if (!no_pm) {
		fnr = ax_read_cmd;
		fnw = ax_write_cmd;
	} else {
		fnr = ax_read_cmd_nopm;
		fnw = ax_write_cmd_nopm;
	}

	if (axdev->chip_version != AX_VERSION_AX88279) {
		u32 reg32 = 0;
		ret = fnr(axdev, AX88179A_PBUS_REG, 0x18C8, 0, 4,
				  &reg32, 1);
		if (ret < 0)
			return ret;
		axdev->chip_pin = reg32 & 0x03;
		axdev->ipalign = 0;
	}

	ret = ax88179a_set_phy_power(axdev, true, no_pm);
	if (ret < 0)
		return ret;
	msleep(250);

	if (axdev->chip_version == AX_VERSION_AX88279) {
		reg16 = ax_mdio_read(axdev->netdev, axdev->mii.phy_id,
				     MII_ADVERTISE);
		reg16 &= ~(ADVERTISE_10FULL | ADVERTISE_10HALF);
		ax_mdio_write(axdev->netdev, axdev->mii.phy_id, MII_ADVERTISE,
			      (reg16 | ADVERTISE_RESV));
		ax_mdio_write(axdev->netdev, axdev->mii.phy_id, 0,
			      (BMCR_ANRESTART | BMCR_ANENABLE));
		axdev->ipalign = 1;
	}

	ret = ax88179a_autodetach(axdev, no_pm);
	if (ret < 0)
		return ret;

	reg8 = 	AX_TXCOE_IP 	|
			AX_TXCOE_TCP 	|
			AX_TXCOE_UDP 	|
			AX_TXCOE_TCPV6 	|
			AX_TXCOE_UDPV6;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_TXCOE_CTL, 1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = 	AX_RXCOE_IP 	|
			AX_RXCOE_TCP	|
			AX_RXCOE_UDP 	|
			AX_RXCOE_ICMP	|
			AX_RXCOE_IGMP	|
			AX_RXCOE_TCPV6 	|
			AX_RXCOE_UDPV6	|
			AX_RXCOE_ICMPV6;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_RXCOE_CTL, 1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = AX_MAC_EFF_EN;
	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_BULK_OUT_CTRL,
			    1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg16 = 0;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_RX_CTL, 2, 2, &reg16);

	if (ret < 0)
		return ret;

	reg8 = 0x04;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_PAUSE_WATERLVL_HIGH,
			   1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = 0x10;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_PAUSE_WATERLVL_LOW,
			   1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = 0;
	if (axdev->netdev->features & NETIF_F_HW_VLAN_CTAG_FILTER)
		reg8 |= AX_VLAN_CONTROL_VFE;

	if (axdev->netdev->features & NETIF_F_HW_VLAN_CTAG_RX)
		reg8 |= AX_VLAN_CONTROL_VSO;

	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_VLAN_ID_CONTROL,
			   1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = 0xff;
	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_BM_INT_MASK,
			    1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = 0;
	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_BM_RX_DMA_CTL,
			    1, 1, &reg8);
	if (ret < 0)
		return ret;

	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_BM_TX_DMA_CTL,
			    1, 1, &reg8);
	if (ret < 0)
		return ret;

	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_ARC_CTRL,
			    1, 1, &reg8);
	if (ret < 0)
		return ret;

	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_SWP_CTRL,
			    1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg8 = AX_TXHDR_CKSUM_EN;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX88179A_MAC_TX_HDR_CKSUM,
				1, 1, &reg8);
	if (ret < 0)
		return ret;

	reg16 = AX_RX_CTL_START 		|
			AX_RX_CTL_AP 			|
			AX_RX_CTL_AMALL 		|
			AX_RX_CTL_AB 			|
			AX_RX_CTL_DROPCRCERR 	|
			((axdev->ipalign) ? (AX_RX_CTL_IPE) : 0);

	ret = fnw(axdev, AX_ACCESS_MAC, AX_RX_CTL, 1, 1, &reg16);
	if (ret < 0)
		return ret;

	reg8 = 0;
	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_MAC_PATH, 1, 1, &reg8);
	if (ret < 0)
		return ret;

	ret = fnr(axdev, AX_ACCESS_MAC, AX_MONITOR_MODE, 1, 1, &reg8, 1);
	if (ret < 0)
		return ret;
	reg8 &= 0xE0;
	reg8 |= AX_MONITOR_MODE_RWMP;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_MONITOR_MODE, 1, 1, &reg8);
	if (ret < 0)
		return ret;

	ret = fnr(axdev, AX_ACCESS_MAC, AX_MEDIUM_STATUS_MODE,
				 2, 2, &reg16, 2);
	if (ret < 0)
		return ret;

	reg16 &= ~AX_MEDIUM_GIGAMODE;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_MEDIUM_STATUS_MODE,
			    2, 2, &reg16);
	if (ret < 0)
		return ret;

	reg16 |= AX_MEDIUM_GIGAMODE;
	ret = fnw(axdev, AX_ACCESS_MAC, AX_MEDIUM_STATUS_MODE,
			    2, 2, &reg16);
	if (ret < 0)
		return ret;

	reg8 = 0;
	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_BFM_DATA, 1, 1, &reg8);
	if (ret < 0)
		return ret;

	ret = fnw(axdev, AX_ACCESS_MAC, AX88179A_CDC_ECM_CTRL,
			   1, 1, &reg8);
	if (ret < 0)
		return ret;

	ax_set_tx_qlen(axdev);

#ifdef ENABLE_PTP_FUNC
	ax88279_start_get_ts(axdev);
#endif

	return ret;
}

static __cold int ax88179a_get_ether_link(struct ax_device *axdev)
{
	struct ax_link_info *link_info = &axdev->link_info;
	struct ethtool_link_ksettings cmd;

	mii_ethtool_get_link_ksettings(&axdev->mii, &cmd);
	switch (cmd.base.speed) {
	case SPEED_1000:
		link_info->eth_speed = ETHER_LINK_1000;
		break;
	case SPEED_100:
		link_info->eth_speed = ETHER_LINK_100;
		break;
	case SPEED_10:
	default:
		link_info->eth_speed = ETHER_LINK_10;
		break;
	};

	link_info->full_duplex = cmd.base.duplex;
	return 0;
}

static int ax88179a_set_bulkin_setting(struct ax_device *axdev)
{
	struct ax_link_info *link_info = &axdev->link_info;
	struct _ax_buikin_setting *bulkin_data = NULL;
	u8 link_sts;
	int index = 0, ret;

	ret = ax_read_cmd_nopm(axdev, AX_ACCESS_MAC, PHYSICAL_LINK_STATUS,
			       1, 1, &link_sts, 0);
	if (ret < 0)
		return ret;

	switch (link_info->eth_speed) {
	case ETHER_LINK_1000:
		if (link_sts & AX_USB_SS)
			index = 0;
		else if (link_sts & AX_USB_HS)
			index = 1;
		break;
	case ETHER_LINK_100:
		if (link_sts & AX_USB_SS)
			index = 2;
		else if (link_sts & AX_USB_HS)
			index = 4;

		if (!link_info->full_duplex)
			index++;
		break;
	case ETHER_LINK_10:
		index = 6;
		break;
	case ETHER_LINK_NONE:
	default:
		index = 0;
		break;
	};
	//if (le16_to_cpu(axdev->udev->descriptor.bcdDevice) == AX_BCDDEVICE_ID_179A) {
	bulkin_data = AX88179A_BULKIN_SIZE;

	{
		u16 timer = ax88179a_usec_to_bin_timer(axdev,
						       axdev->coalesce);

		bulkin_data[index].timer_l = timer & 0xFF;
		bulkin_data[index].timer_h = (timer >> 8) & 0xFF;
		axdev->rx_coalesce_timer_ticks = timer;
	}
	ax_check_rx_biq_size(axdev, &bulkin_data[index]);

	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX_RX_BULKIN_QCTRL,
				5, 5, &bulkin_data[index]);
	if (ret < 0)
		return ret;

	axdev->last_rx_packets = axdev->netdev->stats.rx_packets;
	axdev->last_rx_bytes = axdev->netdev->stats.rx_bytes;
	axdev->last_tx_packets = axdev->netdev->stats.tx_packets;
	axdev->last_tx_bytes = axdev->netdev->stats.tx_bytes;
	axdev->last_rate_sample_ns = ktime_get_ns();
	axdev->adaptive_down_cnt = 0;
	mod_delayed_work(system_wq, &axdev->adaptive_rx_work,
			 msecs_to_jiffies(axdev->adaptive_rx ? 50 : 1000));

	return 0;
}

static __cold int ax88179a_link_setting(struct ax_device *axdev)
{
	struct ax_link_info *link_info = &axdev->link_info;
	u16 medium_mode, reg16;
	u8 reg8[3];
	int ret;

	reg16 = AX_RX_CTL_STOP;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX_RX_CTL, 2, 2, &reg16);
	if (ret < 0)
		return ret;

	reg8[0] = 0;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX88179A_MAC_PATH,
				1, 1, reg8);
	if (ret < 0)
		return ret;

	reg8[0] = 0xA5;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX88179A_MAC_CDC_DELAY_TX,
				 1, 1, reg8);
	if (ret < 0)
		return ret;

	reg8[0] = 0x10;
	reg8[1] = 0x04;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX_PAUSE_WATERLVL_LOW,
				2, 2, reg8);
	if (ret < 0)
		return ret;

	medium_mode = AX_MEDIUM_RECEIVE_EN;
	//| AX_MEDIUM_RXFLOW_CTRLEN |
	//	      AX_MEDIUM_TXFLOW_CTRLEN;
	reg8[0] = 0x28 | AX_NEW_PAUSE_EN;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX88179A_NEW_PAUSE_CTRL,
			   1, 1, reg8);
	if (ret < 0)
		return ret;

	switch (link_info->eth_speed) {
	case ETHER_LINK_1000:
	case ETHER_LINK_100:
		reg8[0] = 0x78;
		reg8[1] = (AX_LSOFC_WCNT_7_ACCESS << 5) | AX_GMII_CRC_APPEND;
		reg8[2] = 0;
		ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
					AX88179A_MAC_RX_STATUS_CDC, 3, 3, reg8);
		if (ret < 0)
			return ret;

		reg8[0] = axdev->rx_frames ? axdev->rx_frames : 0x40;
		ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
					AX88179A_MAC_RX_DATA_CDC_CNT,
					1, 1, reg8);
		if (ret < 0)
			return ret;
		if (link_info->eth_speed == ETHER_LINK_1000)
			medium_mode |= AX_MEDIUM_GIGAMODE;
		break;
	case ETHER_LINK_10:
		reg8[0] = 0xFA;
		reg8[1] = (AX_LSOFC_WCNT_7_ACCESS << 5) | AX_GMII_CRC_APPEND;
		reg8[2] = 0xFF;
		ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
					AX88179A_MAC_RX_STATUS_CDC, 3, 3, reg8);
		if (ret < 0)
			return ret;

		reg8[0] = 0xFA;
		ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
					AX88179A_MAC_RX_DATA_CDC_CNT,
					1, 1, reg8);
		if (ret < 0)
			return ret;
		break;
	default:
		break;
	};

	reg8[0] = 0;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX88179A_BFM_DATA,
				1, 1, reg8);
	if (ret < 0)
		return ret;

	ret = ax88179a_set_bulkin_setting(axdev);
	if (ret < 0)
		return ret;

	if (link_info->full_duplex) {
		u16 lcladv, rmtadv;
		u8 cap;

		medium_mode |= AX_MEDIUM_FULL_DUPLEX;

		lcladv = ax_mdio_read(axdev->netdev, axdev->mii.phy_id,
				   MII_ADVERTISE);
		rmtadv = ax_mdio_read(axdev->netdev, axdev->mii.phy_id,
				   MII_LPA);
		cap = mii_resolve_flowctrl_fdx(lcladv, rmtadv);

		if (cap & FLOW_CTRL_TX)
			medium_mode |= AX_MEDIUM_TXFLOW_CTRLEN;
		if (cap & FLOW_CTRL_RX)
			medium_mode |= AX_MEDIUM_RXFLOW_CTRLEN;
	}

	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX_MEDIUM_STATUS_MODE,
				2, 2, &medium_mode);
	if (ret < 0)
		return ret;
	axdev->medium_mode = medium_mode;

	axdev->rxctl |= AX_RX_CTL_START | AX_RX_CTL_AB
					| ((axdev->ipalign) ? (AX_RX_CTL_IPE) : 0);
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX_RX_CTL,
				2, 2, &axdev->rxctl);
	if (ret < 0)
		return ret;

	reg8[0] = AX_MAC_RX_PATH_READY | AX_MAC_TX_PATH_READY;
	ret = ax_write_cmd_nopm(axdev, AX_ACCESS_MAC, AX88179A_MAC_PATH,
				1, 1, reg8);
	if (ret < 0)
		return ret;

	return 0;
}

static __cold int ax88179a_link_reset(struct ax_device *axdev)
{
	struct net_device *netdev = axdev->netdev;
	int ret;

	ret = ax88179a_get_ether_link(axdev);
	if (ret < 0)
		return ret;

	ret = ax88179a_link_setting(axdev);
	if (ret < 0)
		return ret;

	ret = ax88179a_chk_eee(axdev);
	if (ret < 0) {
		axdev->eee_status_errors++;
		ax_netdev_warn_ratelimited(netdev,
			"EEE status query failed: %d\n", ret);
	}
	ret = ax88179a_eee_setting(axdev, axdev->eee_enabled);
	if (ret < 0) {
		axdev->eee_apply_errors++;
		ax_netdev_warn_ratelimited(netdev,
			"EEE control write failed: %d\n", ret);
	}

#ifdef ENABLE_PTP_FUNC
	if (axdev->driver_info->ptp_init) {
        axdev->driver_info->ptp_init(axdev);
	}
#endif

	return 0;
}

static inline __attribute__((__hot__)) void ax88179a_rx_checksum(struct sk_buff *skb, const struct _179a_rx_pkt_header *hdr)
{
	if (unlikely(hdr->CE || hdr->L4_err || hdr->L3_err)) {
		skb->ip_summed = CHECKSUM_NONE;
		return;
	}

	switch (hdr->L4_pkt_type) {
	case AX_RXHDR_L4_TYPE_TCP:
	case AX_RXHDR_L4_TYPE_UDP:
	case AX_RXHDR_L4_TYPE_ICMP:
	case AX_RXHDR_L4_TYPE_IGMP:
	case AX_RXHDR_L4_TYPE_ICMPV6:
		skb->ip_summed = CHECKSUM_UNNECESSARY;
		break;
	default:
		skb->ip_summed = CHECKSUM_NONE;
		break;
	}
}

static void ax88179a_rx_fixup(struct ax_device *axdev, struct rx_desc *desc,
			      int *work_done, int budget)
{
	struct napi_struct *rx_napi = &axdev->rx_napi;
	struct net_device *netdev = axdev->netdev;
	struct net_device_stats *stats = ax_get_stats(netdev);
	struct _179a_rx_pkt_header pkt_hdr;
	u8 *pkt_hdr_ptr;
	u64 raw_hdr;
	struct _179a_rx_header rx_header;
	const u32 actual_length = desc->urb->actual_length;
	u8 *rx_data, *buffer_end;
	u32 expected_hdr_offset, rx_hdroffset, table_bytes;
	u64 start_ns = ktime_get_ns();
	u16 pkt_count = 0;

	if (actual_length >= 61440)
		axdev->rx_urb_near_full++;

	if (unlikely(actual_length < AX88179A_RX_HEADER_SIZE)) {
		axdev->rx_bad_footer_short++;
		stats->rx_length_errors++;
		goto out;
	}

	raw_hdr = get_unaligned_le64(((u8 *)desc->head) + actual_length - AX88179A_RX_HEADER_SIZE);
	memcpy(&rx_header, &raw_hdr, sizeof(rx_header));

	rx_hdroffset = rx_header.hdr_off;
	pkt_count = rx_header.pkt_cnt;
	if (unlikely(!pkt_count)) {
		axdev->rx_bad_header_count_zero++;
		stats->rx_length_errors++;
		goto out;
	}

	table_bytes = ((u32)pkt_count + 1) * sizeof(u64);
	if (table_bytes > actual_length) {
		axdev->rx_bad_header_table_overrun++;
		stats->rx_length_errors++;
		goto out;
	}
	expected_hdr_offset = actual_length - table_bytes;
	if (rx_hdroffset >= actual_length - AX88179A_RX_HEADER_SIZE) {
		axdev->rx_bad_header_offset_oob++;
		stats->rx_length_errors++;
		goto out;
	}
	if (rx_hdroffset != expected_hdr_offset) {
		u32 offset_delta = (rx_hdroffset > expected_hdr_offset) ?
			rx_hdroffset - expected_hdr_offset :
			expected_hdr_offset - rx_hdroffset;

		if (offset_delta % 16) {
			axdev->rx_bad_header_offset_misaligned++;
			stats->rx_length_errors++;
			goto out;
		}
	}

	pkt_hdr_ptr = ((u8 *)desc->head) + rx_hdroffset;
	rx_data = desc->head;
	buffer_end = (u8 *)desc->head + rx_hdroffset;
	while (pkt_count--) {
		struct sk_buff *skb;
		u32 raw_len, align_pad, pkt_len, stride;
		u32 hdr_offset = pkt_hdr_ptr - (u8 *)desc->head;
		bool rxall = netdev->features & NETIF_F_RXALL;

		if (hdr_offset > actual_length ||
		    actual_length - hdr_offset < sizeof(u64)) {
			axdev->rx_bad_packet_header_oob++;
			stats->rx_length_errors++;
			break;
		}
		u64 raw_pkt_hdr = get_unaligned_le64(pkt_hdr_ptr);
		memcpy(&pkt_hdr, &raw_pkt_hdr, sizeof(pkt_hdr));

		raw_len = pkt_hdr.length & 0x7FFF;
		align_pad = axdev->ipalign ? 2 : 0;
		if (raw_len <= align_pad) {
			axdev->rx_bad_packet_len_short++;
			stats->rx_length_errors++;
			break;
		}
		if (rx_data > buffer_end ||
		    raw_len > (u32)(buffer_end - rx_data)) {
			axdev->rx_bad_packet_len_overrun++;
			stats->rx_length_errors++;
			break;
		}
		pkt_len = raw_len - align_pad;
		stride = ALIGN(raw_len, 8);
		if (pkt_len < ETH_ZLEN)
			axdev->rx_runt_frames++;
		axdev->rx_max_frame_bytes = max_t(u64, axdev->rx_max_frame_bytes, pkt_len);
		axdev->rx_ipalign_bytes += align_pad;
		axdev->rx_stride_pad_bytes += stride - raw_len;

		if (unlikely(!pkt_hdr.RxOk)) {
			stats->rx_crc_errors++;
			if (!rxall) {
				stats->rx_dropped++;
				goto find_next_rx;
			}
		}

		// if for some reason this will start rapidly incrementing
		// then putting unlikely() is going to harm
		// so it's not used here
		if (pkt_hdr.drop) {
			axdev->rx_hw_drop_flags++;
			if (!rxall) {
				axdev->rx_hw_drop_drops++;
				stats->rx_dropped++;
				goto find_next_rx;
			}
			axdev->rx_hw_drop_passed++;
		}

		{
			const u8 *pkt_ptr = rx_data + ((axdev->ipalign) ? 2 : 0);
			bool do_zc = false;
			u32 alloc_len;

			if (pkt_len > max_t(u32, axdev->rx_copybreak, 128)) {
				axdev->rx_zc_eligible_packets++;
				if (!desc->page)
					axdev->rx_zc_fallback_no_page++;
				else if (desc->zc_blocked)
					axdev->rx_zc_fallback_blocked++;
				else
					do_zc = true;
			} else {
				axdev->rx_zc_fallback_small++;
			}
			alloc_len = do_zc ? 128 : pkt_len;
			skb = napi_alloc_skb(rx_napi, alloc_len);
			if (!skb) {
				axdev->rx_skb_alloc_failures++;
				stats->rx_dropped++;
				goto find_next_rx;
			}

			skb_put(skb, alloc_len);
			memcpy(skb->data, pkt_ptr, alloc_len);

			if (do_zc) {
				u32 page_off = (u32)((pkt_ptr + 128) - (u8 *)page_address(desc->page));
				u32 frag_len = pkt_len - 128;

				get_page(desc->page);
				skb_add_rx_frag(skb, 0, desc->page, page_off, frag_len, frag_len);
				axdev->rx_zc_frags++;
				axdev->rx_zc_used_packets++;
				axdev->rx_copy_bytes += alloc_len;
				axdev->rx_zc_bytes += frag_len;
			} else {
				axdev->rx_copy_pkts++;
				axdev->rx_copy_bytes += pkt_len;
			}
		}
		if (pkt_hdr.CE || pkt_hdr.L4_err || pkt_hdr.L3_err) {
			axdev->rx_checksum_errors++;
			axdev->rx_csum_ce_flags += pkt_hdr.CE;
			axdev->rx_csum_l3_errors += pkt_hdr.L3_err;
			axdev->rx_csum_l4_errors += pkt_hdr.L4_err;
		}
		if (netdev->features & NETIF_F_RXCSUM) {
			ax88179a_rx_checksum(skb, &pkt_hdr);
			if (skb->ip_summed == CHECKSUM_UNNECESSARY)
				axdev->rx_csum_hw_verified++;
			else if (!(pkt_hdr.CE || pkt_hdr.L4_err || pkt_hdr.L3_err))
				axdev->rx_csum_unsupported_l4++;
			else
				axdev->rx_csum_sw_fallback++;
		} else {
			skb->ip_summed = CHECKSUM_NONE;
			axdev->rx_csum_offload_disabled++;
		}

		if (pkt_hdr.vlan_ind)
			__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q),
						     pkt_hdr.vlan_tag & VLAN_VID_MASK);
#ifdef ENABLE_PTP_FUNC
		if (pkt_hdr.PTP_ind) {
			if (hdr_offset + 16 > actual_length - AX88179A_RX_HEADER_SIZE) {
				axdev->rx_bad_ptp_timestamp_oob++;
				stats->rx_length_errors++;
				dev_kfree_skb_any(skb);
				break;
			}
			axdev->ptp_rx_timestamps++;
			ax_rx_get_timestamp(skb, pkt_hdr_ptr + 8, 0);
			pkt_hdr_ptr += 16;
		}
#endif
		skb->protocol = eth_type_trans(skb, netdev);
		if (*work_done < budget) {
			ax_stats_record_gro_result(axdev,
						   napi_gro_receive(rx_napi, skb));

			*work_done += 1;
			stats->rx_packets++;
			stats->rx_bytes += pkt_len;
		} else if (skb_queue_len(&axdev->rx_queue) >= 1000) {
			axdev->rx_queue_overflow_packets++;
			axdev->rx_queue_overflow_bytes += pkt_len;
			stats->rx_dropped++;
			dev_kfree_skb_any(skb);
		} else {
			__skb_queue_tail(&axdev->rx_queue, skb);
			axdev->rx_queue_max_depth = max_t(u64,
				axdev->rx_queue_max_depth,
				skb_queue_len(&axdev->rx_queue));
		}
find_next_rx:
		rx_data += stride;
		pkt_hdr_ptr += 8;
	}
out:
	ax_stats_record_latency(axdev, AX_STATS_RX_FIXUP_LATENCY,
				ktime_get_ns() - start_ns);
}

static int ax_fill_tx_batch(struct ax_device *axdev, struct tx_desc *desc,
				   struct sk_buff_head *tx_queue, int endpoint)
{
	struct sk_buff_head skb_head;
	struct net_device_stats *stats = &axdev->netdev->stats;
	u8 *tx_data = desc->head;
	int remain = axdev->tx_casecade_size;
	bool can_sg = axdev->udev->bus && (axdev->udev->bus->sg_tablesize > 0);
	int max_sgs = can_sg ? min_t(unsigned int, ARRAY_SIZE(desc->sg), axdev->udev->bus->sg_tablesize) : 0;
	int sg_idx = 0;
	u32 total_wire_len = 0;
	u8 *lin_contig_start = NULL;
	u32 lin_contig_len = 0;
	u64 start_ns = ktime_get_ns();
	int ret;


	__skb_queue_head_init(&skb_head);
	spin_lock(&tx_queue->lock);
	skb_queue_splice_init(tx_queue, &skb_head);
	spin_unlock(&tx_queue->lock);

	desc->skb_num = 0;
	desc->skb_len = 0;
	sg_init_table(desc->sg, ARRAY_SIZE(desc->sg));

	while (remain >= (ETH_ZLEN + AX88179A_TX_HEADER_SIZE) &&
	       (!axdev->tx_aggr_max_frames ||
		desc->skb_num < axdev->tx_aggr_max_frames)) {
		struct sk_buff *skb = __skb_dequeue(&skb_head);
		struct _179a_tx_pkt_header tx_hdr = { 0 };
		u64 raw_tx_hdr;
		u16 tci = 0;
		bool want_sg = false;
		bool m2_head_frag = false;
		bool is_gso;
		int nr_frags = 0;
		u32 gso_segs, padded_pkt_len;
		u32 pad_len;

		if (!skb) {
			axdev->tx_batch_empty_dequeues++;
			break;
		}
		is_gso = skb_is_gso(skb);
		gso_segs = skb_shinfo(skb)->gso_segs ?: 1;

		padded_pkt_len = round_up(AX88179A_TX_HEADER_SIZE + skb->len, axdev->tx_align_len);
		pad_len = padded_pkt_len - (AX88179A_TX_HEADER_SIZE + skb->len);

		if (padded_pkt_len > remain) {
			if (total_wire_len > 0) {
				axdev->tx_batch_no_room_requeues++;
				__skb_queue_head(&skb_head, skb);
				break;
			}
			if (padded_pkt_len <= axdev->tx_buf) {
				remain = padded_pkt_len;
			} else {
				stats->tx_dropped += gso_segs;
				dev_kfree_skb_any(skb);
				continue;
			}
		}

		{
			bool has_flist = skb_has_frag_list(skb);

			nr_frags = skb_shinfo(skb)->nr_frags;
			if (skb->head_frag || nr_frags || has_flist) {
				axdev->tx_sg_candidate_packets++;
				if (!can_sg)
					axdev->tx_sg_no_bus_fallbacks++;
			}
			if (can_sg && skb->len > axdev->tx_copybreak) {
			m2_head_frag = skb->head_frag && !skb_cloned(skb);
			if (m2_head_frag || nr_frags > 0 || has_flist) {
				int needed_sgs = (m2_head_frag ? 2 : 1) + nr_frags + (pad_len ? 1 : 0) + (lin_contig_len ? 1 : 0);
				bool flist_ok = true;
				if (has_flist) {
					struct sk_buff *fskb;
					skb_walk_frags(skb, fskb) {
						if (skb_has_frag_list(fskb)) {
							flist_ok = false;
							break;
						}
						needed_sgs += (skb_headlen(fskb) ? 1 : 0) +
							      skb_shinfo(fskb)->nr_frags;
					}
				}
				if (flist_ok && (sg_idx + needed_sgs + 1) <= max_sgs) {
					want_sg = true;
				} else {
					axdev->tx_sg_linear_fallbacks++;
					if (!flist_ok)
						axdev->tx_sg_nested_fraglist_fallbacks++;
					else
						axdev->tx_sg_limit_fallbacks++;
				}
			}
		}
		}

		if (skb->ip_summed == CHECKSUM_PARTIAL)
			axdev->tx_checksum_partial_requests++;
		if (!IS_ALIGNED((unsigned long)skb->data, axdev->tx_align_len))
			axdev->tx_skb_data_unaligned++;
		tx_hdr.length = (skb->len & 0x1FFFFF);
		tx_hdr.checksum = AX88179A_TX_HEADER_CHKSUM(tx_hdr.length);
		tx_hdr.max_seg_size = skb_shinfo(skb)->gso_size;
		if ((axdev->netdev->features & NETIF_F_HW_VLAN_CTAG_TX) &&
		    (vlan_get_tag(skb, &tci) >= 0)) {
			tx_hdr.vlan_tag = 1;
			tx_hdr.vlan_info = tci;
		}

#ifdef ENABLE_PTP_FUNC
		if ((skb_shinfo(skb)->tx_flags & SKBTX_HW_TSTAMP) && axdev->ptp_cfg) {
			struct sk_buff *ts_skb = skb_clone(skb, GFP_ATOMIC);

			axdev->ptp_tx_requests++;
			if (ts_skb) {
				skb_shinfo(skb)->tx_flags |= SKBTX_IN_PROGRESS;
				skb_queue_tail(&axdev->tx_timestamp, ts_skb);
				set_bit(AX_TX_TIMESTAMPS, &desc->flags);
			} else {
				axdev->ptp_tx_clone_failures++;
			}
		}
#endif

		memcpy(&raw_tx_hdr, &tx_hdr, sizeof(raw_tx_hdr));

		if (want_sg) {
			int f;
			u8 *hdr_ptr = tx_data;
			u32 headlen = skb_headlen(skb);

			put_unaligned_le64(raw_tx_hdr, hdr_ptr);
			tx_data += AX88179A_TX_HEADER_SIZE;

			if (m2_head_frag) {
				if (lin_contig_len) {
					sg_set_buf(&desc->sg[sg_idx++], lin_contig_start, lin_contig_len);
					lin_contig_start = NULL;
					lin_contig_len = 0;
				}
				sg_set_buf(&desc->sg[sg_idx++], hdr_ptr, AX88179A_TX_HEADER_SIZE);
				if (headlen)
					sg_set_buf(&desc->sg[sg_idx++], skb->data, headlen);
			} else {
				memcpy(tx_data, skb->data, headlen);
				axdev->tx_linear_copy_bytes += headlen;
				tx_data += headlen;
				if (!lin_contig_start)
					lin_contig_start = hdr_ptr;
				lin_contig_len += AX88179A_TX_HEADER_SIZE + headlen;
				sg_set_buf(&desc->sg[sg_idx++], lin_contig_start, lin_contig_len);
				lin_contig_start = NULL;
				lin_contig_len = 0;
			}

			for (f = 0; f < nr_frags; f++) {
				skb_frag_t *frag = &skb_shinfo(skb)->frags[f];
				sg_set_page(&desc->sg[sg_idx++], skb_frag_page(frag),
					    skb_frag_size(frag), skb_frag_off(frag));
			}

			if (skb_has_frag_list(skb)) {
				struct sk_buff *fskb;
				skb_walk_frags(skb, fskb) {
					int ff;
					if (skb_headlen(fskb))
						sg_set_buf(&desc->sg[sg_idx++], fskb->data,
							   skb_headlen(fskb));
					for (ff = 0; ff < skb_shinfo(fskb)->nr_frags; ff++) {
						skb_frag_t *ffrag = &skb_shinfo(fskb)->frags[ff];
						sg_set_page(&desc->sg[sg_idx++], skb_frag_page(ffrag),
							    skb_frag_size(ffrag), skb_frag_off(ffrag));
					}
				}
			}

			if (pad_len) {
				axdev->tx_pad_packets++;
				axdev->tx_pad_bytes += pad_len;
				axdev->tx_pad_max_bytes =
					max_t(u64, axdev->tx_pad_max_bytes,
					      pad_len);
				memset(tx_data, 0, pad_len);
				lin_contig_start = tx_data;
				lin_contig_len = pad_len;
				tx_data += pad_len;
			}

			desc->skb_len += skb->len;
			desc->skb_num += gso_segs;
			total_wire_len += padded_pkt_len;
			axdev->tx_sg_accepted_packets++;
			axdev->tx_sg_source_bytes += skb->len;
			__skb_queue_tail(&desc->tx_done_q, skb);
		} else {
			u8 *pkt_start = tx_data;

			put_unaligned_le64(raw_tx_hdr, tx_data);
			tx_data += AX88179A_TX_HEADER_SIZE;

			ret = skb_copy_bits(skb, 0, tx_data, skb->len);
			if (ret < 0) {
				axdev->tx_copy_bit_failures++;
				ax_netdev_warn_ratelimited(axdev->netdev,
					"TX skb copy failed: %d; packet dropped\n",
					ret);
				tx_data -= AX88179A_TX_HEADER_SIZE;
				stats->tx_dropped += skb_shinfo(skb)->gso_segs ?: 1;
				dev_kfree_skb_any(skb);
				continue;
			}

			axdev->tx_linear_copy_bytes += skb->len;
			tx_data += skb->len;
			if (pad_len) {
				axdev->tx_pad_packets++;
				axdev->tx_pad_bytes += pad_len;
				axdev->tx_pad_max_bytes =
					max_t(u64, axdev->tx_pad_max_bytes,
					      pad_len);
				memset(tx_data, 0, pad_len);
				tx_data += pad_len;
			}

			if (!lin_contig_start)
				lin_contig_start = pkt_start;
			lin_contig_len += padded_pkt_len;

			desc->skb_len += skb->len;
			desc->skb_num += gso_segs;
			total_wire_len += padded_pkt_len;
			dev_kfree_skb_any(skb);
		}

		if (is_gso)
			axdev->tx_gso_segments += gso_segs;
		remain = axdev->tx_casecade_size - total_wire_len;
	}

	if (sg_idx > 0 && lin_contig_len > 0) {
		sg_set_buf(&desc->sg[sg_idx++], lin_contig_start, lin_contig_len);
		lin_contig_start = NULL;
		lin_contig_len = 0;
	}

	if (desc->skb_num == 1)
		axdev->tx_single_skb_batches++;
	else if (desc->skb_num > 1)
		axdev->tx_multi_skb_batches++;

	if (!skb_queue_empty(&skb_head)) {
		spin_lock(&tx_queue->lock);
		skb_queue_splice(&skb_head, tx_queue);
		spin_unlock(&tx_queue->lock);
	}

	if (desc->skb_len == 0) {
		axdev->tx_empty_batches++;
		ax_stats_record_latency(axdev, AX_STATS_TX_BATCH_LATENCY,
					ktime_get_ns() - start_ns);
		return -1;
	}

	if (sg_idx > 0) {
		sg_mark_end(&desc->sg[sg_idx - 1]);
		axdev->tx_sg_entries_max =
			max_t(u64, axdev->tx_sg_entries_max, sg_idx);
		usb_fill_bulk_urb(desc->urb, axdev->udev,
				  usb_sndbulkpipe(axdev->udev, endpoint),
				  NULL, total_wire_len,
				  (usb_complete_t)ax_write_bulk_callback, desc);
		desc->urb->sg = desc->sg;
		desc->urb->num_sgs = sg_idx;
		desc->urb->transfer_flags &= ~URB_NO_TRANSFER_DMA_MAP;
		axdev->tx_sg_urbs++;
		axdev->tx_sg_frags += sg_idx;
	} else {
		usb_fill_bulk_urb(desc->urb, axdev->udev,
				  usb_sndbulkpipe(axdev->udev, endpoint),
				  desc->head, total_wire_len,
				  (usb_complete_t)ax_write_bulk_callback, desc);
		desc->urb->sg = NULL;
		desc->urb->num_sgs = 0;
		if (desc->is_coherent) {
			desc->urb->transfer_dma = desc->dma;
			desc->urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
		}
	}

	ax_stats_record_latency(axdev, AX_STATS_TX_BATCH_LATENCY,
				ktime_get_ns() - start_ns);
	return 0;
}

static int ax88179a_tx_fixup(struct ax_device *axdev, struct tx_desc *desc)
{
	struct sk_buff_head *tx_queue;
	int ret, endpoint;

	endpoint = 3;
	tx_queue = axdev->tx_queue;

	ret = ax_fill_tx_batch(axdev, desc, tx_queue, endpoint);

	netif_tx_lock(axdev->netdev);
	if (netif_queue_stopped(axdev->netdev) &&
	    skb_queue_len(tx_queue) <= (axdev->tx_qlen >> 1)) {
		netif_wake_queue(axdev->netdev);
	}
	netif_tx_unlock(axdev->netdev);

	if (ret < 0)
		return ret;

	ret = usb_autopm_get_interface_async(axdev->intf);
	if (ret < 0) {
		desc->submit_ns = 0;
		desc->urb->sg = NULL;
		desc->urb->num_sgs = 0;
		__skb_queue_purge(&desc->tx_done_q);
		return ret;
	}

	atomic_inc(&axdev->tx_inflight[desc->q_index]);
	desc->submit_ns = ktime_get_ns();
	ret = usb_submit_urb(desc->urb, GFP_ATOMIC);
	if (ret < 0) {
		axdev->tx_urb_submit_errors++;
		desc->submit_ns = 0;
		desc->urb->sg = NULL;
		desc->urb->num_sgs = 0;
		__skb_queue_purge(&desc->tx_done_q);
		atomic_dec(&axdev->tx_inflight[desc->q_index]);
		usb_autopm_put_interface_async(axdev->intf);
		return ret;
	}

	axdev->tx_urb_submits++;
	axdev->tx_urb_bytes += desc->urb->transfer_buffer_length;
	if (desc->skb_num > axdev->tx_max_batch_pkts)
		axdev->tx_max_batch_pkts = desc->skb_num;
	if (desc->urb->transfer_buffer_length > axdev->tx_max_batch_bytes)
		axdev->tx_max_batch_bytes = desc->urb->transfer_buffer_length;

	return 0;
}

static __cold int ax88179a_system_suspend(struct ax_device *axdev)
{
#ifdef ENABLE_PTP_FUNC
	ax88279_stop_get_ts(axdev);
#endif

#ifdef ENABLE_SUSPEND_LP
	ax_write_cmd_nopm(axdev, AX88179A_WAKEUP_SETTING, 0,
				EPHY_LOW_POWER_EN, 0, NULL);
#else
	ax_write_cmd_nopm(axdev, AX88179A_WAKEUP_SETTING, 0, 0, 0, NULL);
#endif

	return 0;
}

static __cold int ax88179a_system_resume(struct ax_device *axdev)
{
	int ret;

	if (!ax88179a_check_phy_power(axdev))
		ax88179a_set_phy_power(axdev, true, 1);

	ret = ax_write_cmd_nopm(axdev, AX_FW_MODE, AX_FW_MODE_179A, 0, 0, NULL);
	if (ret < 0)
		return ret;

	axdev->driver_info->hw_init(axdev, 1);

	return 0;
}

static int ax88179a_runtime_suspend(struct ax_device *axdev)
{
	u16 reg16, medium_mode;
	u8 reg8;
	int i, ret;
	bool rx_idle = false, tx_idle = false;

#ifdef ENABLE_PTP_FUNC
	ax88279_stop_get_ts(axdev);
#endif

	for (i = 0; i < 100; i++) {
		ret = ax_read_cmd_nopm(axdev, AX_ACCESS_MAC, AX_RX_FREE_BUF_LOW,
				       2, 2, &reg16, 0);
		if (ret < 0) {
			axdev->runtime_pm_control_errors++;
			return ret;
		}
		if (reg16 >= 0x11FF) {
			rx_idle = true;
			break;
		}
		mdelay(10);
	}
	if (!rx_idle) {
		axdev->runtime_pm_rx_idle_timeouts++;
		ax_netdev_warn_ratelimited(axdev->netdev,
			"Runtime suspend: RX free-buffer wait timed out after 100 polls\n");
	}
	for (i = 0; i < 100; i++) {
		u8 reg[4];

		ret = ax_read_cmd_nopm(axdev, AX88179A_USB_DC, 0x1230,
				       4, 4, reg, 0);
		if (ret < 0) {
			axdev->runtime_pm_control_errors++;
			return ret;
		}
		if (reg[2] & 0x02) {
			tx_idle = true;
			break;
		}
		mdelay(10);
	}
	if (!tx_idle) {
		axdev->runtime_pm_tx_idle_timeouts++;
		ax_netdev_warn_ratelimited(axdev->netdev,
			"Runtime suspend: USB TX-idle wait timed out after 100 polls\n");
	}

#define AX_RUNTIME_PM_CMD(command) do { \
	ret = (command); \
	if (ret < 0) { \
		axdev->runtime_pm_control_errors++; \
		return ret; \
	} \
} while (0)

	AX_RUNTIME_PM_CMD(ax_read_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MEDIUM_STATUS_MODE, 2, 2, &medium_mode, 0));
	medium_mode &= ~AX_MEDIUM_RECEIVE_EN;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MEDIUM_STATUS_MODE, 2, 2, &medium_mode));

	reg16 = AX_RX_CTL_STOP;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_RX_CTL, 2, 2, &reg16));

	reg8 = 0x10;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		0x53, 1, 1, &reg8));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		0x53, 1, 1, &reg8));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_PATH, 1, 1, &reg8));

	reg16 = AX_RX_CTL_START | AX_RX_CTL_AB;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_RX_CTL, 2, 2, &reg16));

	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX88179A_WAKEUP_SETTING,
		0, 0, 0, NULL));

	reg16 = AX_RX_CTL_AB;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_RX_CTL, 2, 2, &reg16));

	reg16 = AX_RX_CTL_START | AX_RX_CTL_AB;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_RX_CTL, 2, 2, &reg16));

	AX_RUNTIME_PM_CMD(ax_read_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MONITOR_MODE, 1, 1, &reg8, 0));
	reg8 &= 0xE0;
	reg8 |= AX_MONITOR_MODE_RWLC | AX_MONITOR_MODE_RWMP |
			AX_MONITOR_MODE_PMETYPE;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MONITOR_MODE, 1, 1, &reg8));

	medium_mode |= AX_MEDIUM_RECEIVE_EN;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MEDIUM_STATUS_MODE, 2, 2, &medium_mode));
	axdev->runtime_pm_suspend_count++;

#undef AX_RUNTIME_PM_CMD
	return 0;
}

static int ax88179a_runtime_resume(struct ax_device *axdev)
{
	struct ax_link_info *link_info = &axdev->link_info;
	u16 reg16, medium_mode;
	u8 reg8;
	int ret;

	if (!ax88179a_check_phy_power(axdev)) {
		ret = ax88179a_set_phy_power(axdev, true, 1);
		if (ret < 0) {
			axdev->runtime_pm_control_errors++;
			return ret;
		}
	}

#define AX_RUNTIME_PM_CMD(command) do { \
	ret = (command); \
	if (ret < 0) { \
		axdev->runtime_pm_control_errors++; \
		return ret; \
	} \
} while (0)

	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_FW_MODE,
		AX_FW_MODE_179A, 0, 0, NULL));

	AX_RUNTIME_PM_CMD(ax_read_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MEDIUM_STATUS_MODE, 2, 2, &medium_mode, 0));
	medium_mode &= ~AX_MEDIUM_RECEIVE_EN;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MEDIUM_STATUS_MODE, 2, 2, &medium_mode));

	reg8 = 0xFF;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_BM_INT_MASK, 1, 1, &reg8));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_BM_RX_DMA_CTL, 1, 1, &reg8));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_BM_TX_DMA_CTL, 1, 1, &reg8));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_ARC_CTRL, 1, 1, &reg8));

	reg16 = AX_RX_CTL_STOP;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_RX_CTL, 2, 2, &reg16));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_PATH, 1, 1, &reg8));

	reg8 = 0;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_SWP_CTRL, 1, 1, &reg8));

	reg16 = AX_RX_CTL_START | AX_RX_CTL_AB | ((axdev->ipalign) ? (AX_RX_CTL_IPE) : 0);
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_RX_CTL, 2, 2, &reg16));

	reg8 = AX_MAC_RX_PATH_READY | AX_MAC_TX_PATH_READY;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX88179A_MAC_PATH, 1, 1, &reg8));

	if (link_info->eth_speed == ETHER_LINK_1000)
		medium_mode |= AX_MEDIUM_GIGAMODE;
	if (link_info->full_duplex)
		medium_mode |= AX_MEDIUM_FULL_DUPLEX;

	medium_mode |= AX_MEDIUM_RECEIVE_EN | AX_MEDIUM_RXFLOW_CTRLEN |
			   AX_MEDIUM_TXFLOW_CTRLEN;
	AX_RUNTIME_PM_CMD(ax_write_cmd_nopm(axdev, AX_ACCESS_MAC,
		AX_MEDIUM_STATUS_MODE, 2, 2, &medium_mode));
	axdev->runtime_pm_resume_count++;

#undef AX_RUNTIME_PM_CMD
	return 0;
}

const struct driver_info ax88179a_info = {
	.bind				= ax88179a_bind,
	.unbind				= ax88179a_unbind,
	.hw_init			= ax88179a_hw_init,
	.stop				= ax88179a_stop,
	.link_reset			= ax88179a_link_reset,
	.link_setting		= ax88179a_link_setting,
	.rx_fixup			= ax88179a_rx_fixup,
	.tx_fixup			= ax88179a_tx_fixup,
	.system_suspend 	= ax88179a_system_suspend,
	.system_resume		= ax88179a_system_resume,
	.runtime_suspend 	= ax88179a_runtime_suspend,
	.runtime_resume		= ax88179a_runtime_resume,
#ifdef ENABLE_PTP_FUNC
	.ptp_pps_ctrl 		= ax88179a_ptp_pps_ctrl,
	.ptp_init			= ax88179a_ptp_init,
	.ptp_remove			= ax88179a_ptp_remove,
#endif
	.buf_rx_size		= AX88179A_BUF_RX_SIZE,
	.tx_num				= 1,
};
