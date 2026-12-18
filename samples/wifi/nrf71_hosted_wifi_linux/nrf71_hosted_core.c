// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * cfg80211 FullMAC driver core for the nRF71 hosted Wi-Fi device. Only scan
 * is implemented. The transport is provided by a bus module through
 * struct nrf71h_bus_ops.
 */

#include <linux/completion.h>
#include <linux/etherdevice.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

#include "nrf71_hosted.h"

#define CMD_TIMEOUT_MS	2000

struct nrf71h_evt {
	struct list_head node;
	u8 op;
	u16 len;
	u8 data[];
};

struct nrf71h {
	struct wiphy *wiphy;
	struct wireless_dev wdev;
	struct net_device *ndev;
	struct device *dev;

	const struct nrf71h_bus_ops *ops;
	void *bus_priv;

	/* command / response */
	struct mutex cmd_lock;
	spinlock_t pend_lock;
	struct completion cmd_done;
	bool pend_active;
	u16 pend_seq;
	u8 pend_rsp_op;
	void *pend_rsp;
	size_t pend_rsp_max;
	int pend_rsp_len;
	u16 seq;

	/* events */
	spinlock_t evt_lock;
	struct list_head evt_list;
	struct work_struct evt_work;
	struct workqueue_struct *wq;

	/* scan */
	spinlock_t scan_lock;
	struct cfg80211_scan_request *scan_req;

	u8 mac[ETH_ALEN];
	u16 caps;
	bool registered;

	struct ieee80211_supported_band band_2g;
	struct ieee80211_supported_band band_5g;
};

/* ------------------------------------------------------------------ */
/* Bands                                                               */
/* ------------------------------------------------------------------ */

#define CHAN2G(_ch)	{ .band = NL80211_BAND_2GHZ, .center_freq = 2407 + 5 * (_ch), \
			  .hw_value = (_ch) }
#define CHAN5G(_ch)	{ .band = NL80211_BAND_5GHZ, .center_freq = 5000 + 5 * (_ch), \
			  .hw_value = (_ch) }
#define RATE(_r, _f)	{ .bitrate = (_r), .hw_value = (_r), .flags = (_f) }

static const struct ieee80211_channel nrf71h_chan_2g[] = {
	CHAN2G(1), CHAN2G(2), CHAN2G(3), CHAN2G(4), CHAN2G(5), CHAN2G(6), CHAN2G(7),
	CHAN2G(8), CHAN2G(9), CHAN2G(10), CHAN2G(11), CHAN2G(12), CHAN2G(13),
};

static const struct ieee80211_channel nrf71h_chan_5g[] = {
	CHAN5G(36), CHAN5G(40), CHAN5G(44), CHAN5G(48), CHAN5G(52), CHAN5G(56),
	CHAN5G(60), CHAN5G(64), CHAN5G(100), CHAN5G(104), CHAN5G(108), CHAN5G(112),
	CHAN5G(116), CHAN5G(120), CHAN5G(124), CHAN5G(128), CHAN5G(132), CHAN5G(136),
	CHAN5G(140), CHAN5G(144), CHAN5G(149), CHAN5G(153), CHAN5G(157), CHAN5G(161),
	CHAN5G(165),
};

static struct ieee80211_rate nrf71h_rates[] = {
	RATE(10, 0),
	RATE(20, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(55, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(110, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(60, 0), RATE(90, 0), RATE(120, 0), RATE(180, 0),
	RATE(240, 0), RATE(360, 0), RATE(480, 0), RATE(540, 0),
};

#define NRF71H_RATES_2G		nrf71h_rates
#define NRF71H_N_RATES_2G	ARRAY_SIZE(nrf71h_rates)
#define NRF71H_RATES_5G		(nrf71h_rates + 4)
#define NRF71H_N_RATES_5G	(ARRAY_SIZE(nrf71h_rates) - 4)

static int nrf71h_setup_bands(struct nrf71h *h)
{
	struct ieee80211_channel *c2, *c5;

	c2 = kmemdup(nrf71h_chan_2g, sizeof(nrf71h_chan_2g), GFP_KERNEL);
	c5 = kmemdup(nrf71h_chan_5g, sizeof(nrf71h_chan_5g), GFP_KERNEL);
	if (!c2 || !c5) {
		kfree(c2);
		kfree(c5);
		return -ENOMEM;
	}

	h->band_2g.band = NL80211_BAND_2GHZ;
	h->band_2g.channels = c2;
	h->band_2g.n_channels = ARRAY_SIZE(nrf71h_chan_2g);
	h->band_2g.bitrates = NRF71H_RATES_2G;
	h->band_2g.n_bitrates = NRF71H_N_RATES_2G;

	h->band_5g.band = NL80211_BAND_5GHZ;
	h->band_5g.channels = c5;
	h->band_5g.n_channels = ARRAY_SIZE(nrf71h_chan_5g);
	h->band_5g.bitrates = NRF71H_RATES_5G;
	h->band_5g.n_bitrates = NRF71H_N_RATES_5G;

	h->wiphy->bands[NL80211_BAND_2GHZ] = &h->band_2g;
	h->wiphy->bands[NL80211_BAND_5GHZ] = &h->band_5g;

	return 0;
}

/* ------------------------------------------------------------------ */
/* Command / response                                                  */
/* ------------------------------------------------------------------ */

static int nrf71h_cmd(struct nrf71h *h, u8 op, const void *payload, size_t plen,
		      u8 rsp_op, void *rsp, size_t rsp_max, size_t *rsp_len)
{
	struct hosted_hdr *hdr;
	unsigned long flags;
	size_t total = sizeof(*hdr) + plen;
	u16 seq;
	int err, rlen;
	void *msg;

	if (plen > HOSTED_MAX_CTRL_PAYLOAD)
		return -EMSGSIZE;

	msg = kzalloc(total, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	mutex_lock(&h->cmd_lock);

	seq = ++h->seq;
	hdr = msg;
	hdr->chan = HOSTED_CHAN_CTRL;
	hdr->op = op;
	hdr->seq = cpu_to_le16(seq);
	hdr->len = cpu_to_le16(plen);
	if (plen)
		memcpy(msg + sizeof(*hdr), payload, plen);

	spin_lock_irqsave(&h->pend_lock, flags);
	reinit_completion(&h->cmd_done);
	h->pend_seq = seq;
	h->pend_rsp_op = rsp_op;
	h->pend_rsp = rsp;
	h->pend_rsp_max = rsp_max;
	h->pend_rsp_len = -1;
	h->pend_active = true;
	spin_unlock_irqrestore(&h->pend_lock, flags);

	err = h->ops->tx(h->bus_priv, msg, total);
	if (!err && !wait_for_completion_timeout(&h->cmd_done,
						 msecs_to_jiffies(CMD_TIMEOUT_MS)))
		err = -ETIMEDOUT;

	spin_lock_irqsave(&h->pend_lock, flags);
	h->pend_active = false;
	rlen = h->pend_rsp_len;
	spin_unlock_irqrestore(&h->pend_lock, flags);

	mutex_unlock(&h->cmd_lock);
	kfree(msg);

	if (err)
		return err;
	if (rlen < 0)
		return -EIO;
	if (rsp_len)
		*rsp_len = rlen;

	return 0;
}

static int nrf71h_status_cmd(struct nrf71h *h, u8 op, const void *payload,
			     size_t plen, u8 rsp_op)
{
	struct hosted_status st;
	size_t rlen = 0;
	int err;

	err = nrf71h_cmd(h, op, payload, plen, rsp_op, &st, sizeof(st), &rlen);
	if (err)
		return err;
	if (rlen < sizeof(st))
		return -EPROTO;

	switch (le16_to_cpu(st.status)) {
	case HOSTED_STATUS_OK:
		return 0;
	case HOSTED_STATUS_BUSY:
		return -EBUSY;
	case HOSTED_STATUS_NOTSUP:
		return -EOPNOTSUPP;
	default:
		return -EIO;
	}
}

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

static struct ieee80211_channel *nrf71h_find_chan(struct nrf71h *h, u8 band, u8 ch)
{
	enum nl80211_band nb;
	int freq;

	switch (band) {
	case HOSTED_BAND_2G4:
		nb = NL80211_BAND_2GHZ;
		break;
	case HOSTED_BAND_5G:
		nb = NL80211_BAND_5GHZ;
		break;
	default:
		return NULL;
	}

	freq = ieee80211_channel_to_frequency(ch, nb);
	if (!freq)
		return NULL;

	return ieee80211_get_channel(h->wiphy, freq);
}

static void nrf71h_evt_scan_result(struct nrf71h *h, const struct hosted_scan_result *r)
{
	struct ieee80211_channel *chan;
	struct cfg80211_bss *bss;
	u8 ie[2 + 32 + 3];
	size_t ielen = 0;
	u16 capab = WLAN_CAPABILITY_ESS;
	u8 ssid_len = min_t(u8, r->ssid_len, sizeof(r->ssid));

	chan = nrf71h_find_chan(h, r->band, r->channel);
	if (!chan)
		return;

	ie[ielen++] = WLAN_EID_SSID;
	ie[ielen++] = ssid_len;
	memcpy(&ie[ielen], r->ssid, ssid_len);
	ielen += ssid_len;
	if (r->band == HOSTED_BAND_2G4) {
		ie[ielen++] = WLAN_EID_DS_PARAMS;
		ie[ielen++] = 1;
		ie[ielen++] = r->channel;
	}

	if (r->security != HOSTED_SEC_OPEN)
		capab |= WLAN_CAPABILITY_PRIVACY;

	bss = cfg80211_inform_bss(h->wiphy, chan, CFG80211_BSS_FTYPE_UNKNOWN,
				  r->bssid, ktime_to_us(ktime_get_boottime()), capab, 100,
				  ie, ielen, DBM_TO_MBM(r->rssi), GFP_KERNEL);
	if (bss)
		cfg80211_put_bss(h->wiphy, bss);
}

static void nrf71h_evt_scan_done(struct nrf71h *h, const struct hosted_status *st)
{
	struct cfg80211_scan_info info = {
		.aborted = le16_to_cpu(st->status) != HOSTED_STATUS_OK,
	};
	struct cfg80211_scan_request *req;
	unsigned long flags;

	spin_lock_irqsave(&h->scan_lock, flags);
	req = h->scan_req;
	h->scan_req = NULL;
	spin_unlock_irqrestore(&h->scan_lock, flags);

	if (req)
		cfg80211_scan_done(req, &info);
}

static void nrf71h_evt_work(struct work_struct *work)
{
	struct nrf71h *h = container_of(work, struct nrf71h, evt_work);
	struct nrf71h_evt *e;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&h->evt_lock, flags);
		e = list_first_entry_or_null(&h->evt_list, struct nrf71h_evt, node);
		if (e)
			list_del(&e->node);
		spin_unlock_irqrestore(&h->evt_lock, flags);

		if (!e)
			return;

		switch (e->op) {
		case HOSTED_OP_EVT_SCAN_RESULT:
			if (e->len >= sizeof(struct hosted_scan_result))
				nrf71h_evt_scan_result(h, (void *)e->data);
			break;
		case HOSTED_OP_EVT_SCAN_DONE:
			if (e->len >= sizeof(struct hosted_status))
				nrf71h_evt_scan_done(h, (void *)e->data);
			break;
		default:
			dev_dbg(h->dev, "unknown event 0x%02x\n", e->op);
			break;
		}

		kfree(e);
	}
}

/* ------------------------------------------------------------------ */
/* RX from the bus                                                     */
/* ------------------------------------------------------------------ */

void nrf71h_rx(struct nrf71h *h, const void *msg, size_t len)
{
	const struct hosted_hdr *hdr = msg;
	const u8 *payload;
	unsigned long flags;
	size_t plen;

	if (len < sizeof(*hdr))
		return;

	plen = le16_to_cpu(hdr->len);
	if (plen > len - sizeof(*hdr))
		return;
	payload = msg + sizeof(*hdr);

	if (hdr->chan != HOSTED_CHAN_CTRL)
		return; /* data channel not implemented yet */

	if (hdr->op >= HOSTED_OP_EVT_SCAN_RESULT) {
		struct nrf71h_evt *e = kmalloc(sizeof(*e) + plen, GFP_ATOMIC);

		if (!e)
			return;
		e->op = hdr->op;
		e->len = plen;
		memcpy(e->data, payload, plen);

		spin_lock_irqsave(&h->evt_lock, flags);
		list_add_tail(&e->node, &h->evt_list);
		spin_unlock_irqrestore(&h->evt_lock, flags);
		queue_work(h->wq, &h->evt_work);
		return;
	}

	spin_lock_irqsave(&h->pend_lock, flags);
	if (h->pend_active && le16_to_cpu(hdr->seq) == h->pend_seq &&
	    hdr->op == h->pend_rsp_op && h->pend_rsp_len < 0) {
		size_t n = min(plen, h->pend_rsp_max);

		if (n)
			memcpy(h->pend_rsp, payload, n);
		h->pend_rsp_len = n;
		complete(&h->cmd_done);
	}
	spin_unlock_irqrestore(&h->pend_lock, flags);
}
EXPORT_SYMBOL_GPL(nrf71h_rx);

/* ------------------------------------------------------------------ */
/* cfg80211                                                            */
/* ------------------------------------------------------------------ */

static int nrf71h_cfg_scan(struct wiphy *wiphy, struct cfg80211_scan_request *request)
{
	struct nrf71h *h = wiphy_priv(wiphy);
	struct hosted_scan_req req = { 0 };
	unsigned long flags;
	int err;

	spin_lock_irqsave(&h->scan_lock, flags);
	if (h->scan_req) {
		spin_unlock_irqrestore(&h->scan_lock, flags);
		return -EBUSY;
	}
	h->scan_req = request;
	spin_unlock_irqrestore(&h->scan_lock, flags);

	err = nrf71h_status_cmd(h, HOSTED_OP_SCAN_REQ, &req, sizeof(req), HOSTED_OP_SCAN_RSP);
	if (err) {
		spin_lock_irqsave(&h->scan_lock, flags);
		/* the done event may have already completed the request */
		if (h->scan_req == request)
			h->scan_req = NULL;
		spin_unlock_irqrestore(&h->scan_lock, flags);
		return err;
	}

	return 0;
}

static const struct cfg80211_ops nrf71h_cfg_ops = {
	.scan = nrf71h_cfg_scan,
};

/* ------------------------------------------------------------------ */
/* netdev (data path not implemented yet)                              */
/* ------------------------------------------------------------------ */

static int nrf71h_ndo_open(struct net_device *ndev)
{
	netif_start_queue(ndev);

	return 0;
}

static int nrf71h_ndo_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);

	return 0;
}

static netdev_tx_t nrf71h_ndo_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	ndev->stats.tx_dropped++;
	dev_kfree_skb_any(skb);

	return NETDEV_TX_OK;
}

static const struct net_device_ops nrf71h_netdev_ops = {
	.ndo_open = nrf71h_ndo_open,
	.ndo_stop = nrf71h_ndo_stop,
	.ndo_start_xmit = nrf71h_ndo_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

/* ------------------------------------------------------------------ */
/* Life cycle                                                          */
/* ------------------------------------------------------------------ */

struct nrf71h *nrf71h_alloc(struct device *dev, const struct nrf71h_bus_ops *ops,
			    void *bus_priv)
{
	struct wiphy *wiphy;
	struct nrf71h *h;

	wiphy = wiphy_new(&nrf71h_cfg_ops, sizeof(*h));
	if (!wiphy)
		return NULL;

	h = wiphy_priv(wiphy);
	h->wiphy = wiphy;
	h->dev = dev;
	h->ops = ops;
	h->bus_priv = bus_priv;

	mutex_init(&h->cmd_lock);
	spin_lock_init(&h->pend_lock);
	spin_lock_init(&h->evt_lock);
	spin_lock_init(&h->scan_lock);
	init_completion(&h->cmd_done);
	INIT_LIST_HEAD(&h->evt_list);
	INIT_WORK(&h->evt_work, nrf71h_evt_work);

	h->wq = alloc_ordered_workqueue("nrf71h", 0);
	if (!h->wq) {
		wiphy_free(wiphy);
		return NULL;
	}

	set_wiphy_dev(wiphy, dev);
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	wiphy->max_scan_ssids = 1;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;

	return h;
}
EXPORT_SYMBOL_GPL(nrf71h_alloc);

int nrf71h_register(struct nrf71h *h)
{
	struct hosted_hello hello = { .version = cpu_to_le16(HOSTED_PROTO_VERSION) };
	struct hosted_hello_rsp rsp;
	size_t rlen = 0;
	int err;

	err = nrf71h_cmd(h, HOSTED_OP_HELLO, &hello, sizeof(hello), HOSTED_OP_HELLO_RSP,
			 &rsp, sizeof(rsp), &rlen);
	if (err) {
		dev_err(h->dev, "HELLO failed (%d)\n", err);
		return err;
	}
	if (rlen < sizeof(rsp) || le16_to_cpu(rsp.version) != HOSTED_PROTO_VERSION) {
		dev_err(h->dev, "unsupported device protocol version\n");
		return -EPROTO;
	}

	memcpy(h->mac, rsp.mac, ETH_ALEN);
	h->caps = le16_to_cpu(rsp.caps);
	if (!is_valid_ether_addr(h->mac)) {
		dev_warn(h->dev, "device reported an invalid MAC, using a random one\n");
		eth_random_addr(h->mac);
	}
	memcpy(h->wiphy->perm_addr, h->mac, ETH_ALEN);

	err = nrf71h_setup_bands(h);
	if (err)
		return err;

	err = wiphy_register(h->wiphy);
	if (err)
		goto err_bands;

	h->ndev = alloc_netdev(0, "wlan%d", NET_NAME_ENUM, ether_setup);
	if (!h->ndev) {
		err = -ENOMEM;
		goto err_wiphy;
	}

	h->wdev.wiphy = h->wiphy;
	h->wdev.iftype = NL80211_IFTYPE_STATION;
	h->wdev.netdev = h->ndev;
	h->ndev->ieee80211_ptr = &h->wdev;
	h->ndev->netdev_ops = &nrf71h_netdev_ops;
	h->ndev->needs_free_netdev = true;
	SET_NETDEV_DEV(h->ndev, wiphy_dev(h->wiphy));
	eth_hw_addr_set(h->ndev, h->mac);

	err = register_netdev(h->ndev);
	if (err) {
		free_netdev(h->ndev);
		h->ndev = NULL;
		goto err_wiphy;
	}

	h->registered = true;
	dev_info(h->dev, "nRF71 hosted Wi-Fi %pM, caps 0x%x\n", h->mac, h->caps);

	return 0;

err_wiphy:
	wiphy_unregister(h->wiphy);
err_bands:
	kfree(h->band_2g.channels);
	kfree(h->band_5g.channels);
	return err;
}
EXPORT_SYMBOL_GPL(nrf71h_register);

void nrf71h_unregister(struct nrf71h *h)
{
	struct cfg80211_scan_info info = { .aborted = true };
	struct cfg80211_scan_request *req;
	unsigned long flags;

	if (h->registered) {
		unregister_netdev(h->ndev);
		wiphy_unregister(h->wiphy);
		h->registered = false;
	}

	cancel_work_sync(&h->evt_work);
	flush_workqueue(h->wq);

	spin_lock_irqsave(&h->scan_lock, flags);
	req = h->scan_req;
	h->scan_req = NULL;
	spin_unlock_irqrestore(&h->scan_lock, flags);
	if (req)
		cfg80211_scan_done(req, &info);

	kfree(h->band_2g.channels);
	kfree(h->band_5g.channels);
	h->band_2g.channels = NULL;
	h->band_5g.channels = NULL;
}
EXPORT_SYMBOL_GPL(nrf71h_unregister);

void nrf71h_free(struct nrf71h *h)
{
	struct nrf71h_evt *e, *tmp;

	list_for_each_entry_safe(e, tmp, &h->evt_list, node) {
		list_del(&e->node);
		kfree(e);
	}
	destroy_workqueue(h->wq);
	wiphy_free(h->wiphy);
}
EXPORT_SYMBOL_GPL(nrf71h_free);

MODULE_DESCRIPTION("nRF71 hosted Wi-Fi cfg80211 FullMAC core");
MODULE_LICENSE("GPL");
