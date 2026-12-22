// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * cfg80211 FullMAC driver core for the nRF71 hosted Wi-Fi device. Only scan
 * and connect to open networks are implemented. The transport is provided by
 * a bus module through struct nrf71h_bus_ops.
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

#define CMD_TIMEOUT_MS		2000
#define CONNECT_CMD_TIMEOUT_MS	5000
#define CONNECT_TIMEOUT_MS	20000
#define TXQ_MAX			256
#define SCAN_TIMEOUT_MS		30000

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
	struct delayed_work scan_timeout;

	/* connection */
	bool connecting;
	bool connected;
	bool local_disconnect;
	u8 req_ssid[IEEE80211_MAX_SSID_LEN];
	u8 req_ssid_len;
	u8 req_sec;		/* enum hosted_sec of the pending connection */
	u8 req_bssid[ETH_ALEN];
	struct delayed_work connect_timeout;
	struct delayed_work authorized_work;	/* cfg80211_port_authorized() */
	u8 auth_bssid[ETH_ALEN];
	unsigned int auth_tries;

	/* data path: the bus tx may sleep, so frames are queued to a worker */
	struct sk_buff_head txq;
	struct work_struct tx_work;
	struct workqueue_struct *tx_wq;
	u8 *tx_buf;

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
		      u8 rsp_op, void *rsp, size_t rsp_max, size_t *rsp_len,
		      unsigned int timeout_ms)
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
						 msecs_to_jiffies(timeout_ms)))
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
			     size_t plen, u8 rsp_op, unsigned int timeout_ms)
{
	struct hosted_status st;
	size_t rlen = 0;
	int err;

	err = nrf71h_cmd(h, op, payload, plen, rsp_op, &st, sizeof(st), &rlen, timeout_ms);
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

/* RSN information element for WPA2-Personal (CCMP, PSK) or WPA3 (CCMP, SAE).
 * The device does not report the real element, but wpa_supplicant needs one
 * to select the network and to build its connect request.
 */
static size_t nrf71h_put_rsn(u8 *p, u8 sec)
{
	static const u8 oui[3] = { 0x00, 0x0f, 0xac };
	size_t n = 0;

	/* The device reports WPA3-SAE for transition mode access points as well and
	 * the two cannot be told apart, so SAE implies PSK is offered too. A pure
	 * WPA3 access point then fails at connect time instead of being hidden.
	 */
	bool psk = true;
	bool sae = sec != HOSTED_SEC_WPA2_PSK;

	p[n++] = WLAN_EID_RSN;
	p[n++] = 0;					/* length, set below */
	p[n++] = 1; p[n++] = 0;				/* version */
	memcpy(&p[n], oui, 3); n += 3; p[n++] = 4;	/* group: CCMP */
	p[n++] = 1; p[n++] = 0;				/* one pairwise */
	memcpy(&p[n], oui, 3); n += 3; p[n++] = 4;	/* CCMP */
	p[n++] = psk + sae; p[n++] = 0;			/* AKM count */
	if (psk) {
		memcpy(&p[n], oui, 3); n += 3; p[n++] = 2;	/* PSK */
	}
	if (sae) {
		memcpy(&p[n], oui, 3); n += 3; p[n++] = 8;	/* SAE */
	}
	/* capabilities: MFP capable */
	p[n++] = 0x80; p[n++] = 0;
	p[1] = n - 2;

	return n;
}

#define NRF71H_MAX_IE	(2 + IEEE80211_MAX_SSID_LEN + 3 + 26)

static size_t nrf71h_build_ie(u8 *ie, const u8 *ssid, u8 ssid_len, u8 band, u8 ch, u8 sec)
{
	size_t n = 0;

	ie[n++] = WLAN_EID_SSID;
	ie[n++] = ssid_len;
	memcpy(&ie[n], ssid, ssid_len);
	n += ssid_len;
	if (band == HOSTED_BAND_2G4) {
		ie[n++] = WLAN_EID_DS_PARAMS;
		ie[n++] = 1;
		ie[n++] = ch;
	}
	/* HOSTED_SEC_OTHER cannot be told apart, only the privacy bit is set */
	if (sec == HOSTED_SEC_WPA2_PSK || sec == HOSTED_SEC_WPA3_SAE ||
	    sec == HOSTED_SEC_WPA2_WPA3)
		n += nrf71h_put_rsn(&ie[n], sec);

	return n;
}

static void nrf71h_evt_scan_result(struct nrf71h *h, const struct hosted_scan_result *r)
{
	struct ieee80211_channel *chan;
	struct cfg80211_bss *bss;
	u8 ie[NRF71H_MAX_IE];
	size_t ielen;
	u16 capab = WLAN_CAPABILITY_ESS;
	u8 ssid_len = min_t(u8, r->ssid_len, sizeof(r->ssid));

	chan = nrf71h_find_chan(h, r->band, r->channel);
	if (!chan)
		return;

	ielen = nrf71h_build_ie(ie, r->ssid, ssid_len, r->band, r->channel, r->security);

	if (r->security != HOSTED_SEC_OPEN)
		capab |= WLAN_CAPABILITY_PRIVACY;

	dev_dbg(h->dev, "scan %pM sec %u\n", r->bssid, r->security);
	bss = cfg80211_inform_bss(h->wiphy, chan, CFG80211_BSS_FTYPE_UNKNOWN,
				  r->bssid, ktime_to_us(ktime_get_boottime()), capab, 100,
				  ie, ielen, DBM_TO_MBM(r->rssi), GFP_KERNEL);
	if (bss)
		cfg80211_put_bss(h->wiphy, bss);
}

/* Complete a pending scan request. cfg80211 requires this before the netdev
 * goes down and the request is invalid afterwards, so it must be done exactly
 * once and only through here.
 */
static void nrf71h_finish_scan(struct nrf71h *h, bool aborted)
{
	struct cfg80211_scan_info info = { .aborted = aborted };
	struct cfg80211_scan_request *req;
	unsigned long flags;

	spin_lock_irqsave(&h->scan_lock, flags);
	req = h->scan_req;
	h->scan_req = NULL;
	spin_unlock_irqrestore(&h->scan_lock, flags);

	if (req)
		cfg80211_scan_done(req, &info);
}

static void nrf71h_scan_timeout_work(struct work_struct *work)
{
	struct nrf71h *h = container_of(work, struct nrf71h, scan_timeout.work);

	dev_warn(h->dev, "scan timed out\n");
	nrf71h_finish_scan(h, true);
}

static void nrf71h_evt_scan_done(struct nrf71h *h, const struct hosted_status *st)
{
	cancel_delayed_work(&h->scan_timeout);
	nrf71h_finish_scan(h, le16_to_cpu(st->status) != HOSTED_STATUS_OK);
}

/* cfg80211 needs the BSS of a successful connection in its table. It is
 * normally there from the scan, add it if the entry has aged out.
 */
static void nrf71h_ensure_bss(struct nrf71h *h, const u8 *bssid, struct ieee80211_channel *chan)
{
	struct cfg80211_bss *bss;
	u8 ie[NRF71H_MAX_IE];
	u16 capab = WLAN_CAPABILITY_ESS;
	size_t ielen;

	if (!chan)
		return;

	bss = cfg80211_get_bss(h->wiphy, chan, bssid, h->req_ssid, h->req_ssid_len,
			       IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
	if (bss) {
		cfg80211_put_bss(h->wiphy, bss);
		return;
	}

	if (h->req_sec != HOSTED_SEC_OPEN)
		capab |= WLAN_CAPABILITY_PRIVACY;
	ielen = nrf71h_build_ie(ie, h->req_ssid, h->req_ssid_len,
				chan->band == NL80211_BAND_5GHZ ? HOSTED_BAND_5G : HOSTED_BAND_2G4,
				ieee80211_frequency_to_channel(chan->center_freq), h->req_sec);
	bss = cfg80211_inform_bss(h->wiphy, chan, CFG80211_BSS_FTYPE_UNKNOWN, bssid,
				  ktime_to_us(ktime_get_boottime()), capab, 100, ie, ielen,
				  DBM_TO_MBM(-60), GFP_KERNEL);
	if (bss)
		cfg80211_put_bss(h->wiphy, bss);
}

static void nrf71h_connect_timeout_work(struct work_struct *work)
{
	struct nrf71h *h = container_of(work, struct nrf71h, connect_timeout.work);

	if (!h->connecting)
		return;

	h->connecting = false;
	dev_warn(h->dev, "connect timed out\n");
	/* make the device stop trying */
	nrf71h_status_cmd(h, HOSTED_OP_DISCONNECT_REQ, NULL, 0, HOSTED_OP_DISCONNECT_RSP,
			  CMD_TIMEOUT_MS);
	cfg80211_connect_result(h->ndev, NULL, NULL, 0, NULL, 0,
				WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
}

#define AUTHORIZED_RETRY_MS	10
#define AUTHORIZED_MAX_TRIES	100

/* The device only reports a connection once its 4-way handshake or SAE exchange
 * is complete. Tell wpa_supplicant, which otherwise waits for the first EAPOL
 * frame and drops the link after 10 seconds. cfg80211 only accepts this once
 * it has processed the connect event, which is queued, so wait for that.
 */
static void nrf71h_authorized_work(struct work_struct *work)
{
	struct nrf71h *h = container_of(work, struct nrf71h, authorized_work.work);
	struct wireless_dev *wdev = h->ndev->ieee80211_ptr;

	if (!READ_ONCE(h->connected))
		return;

	if (!wdev->connected) {
		if (++h->auth_tries < AUTHORIZED_MAX_TRIES)
			queue_delayed_work(h->wq, &h->authorized_work,
					   msecs_to_jiffies(AUTHORIZED_RETRY_MS));
		else
			dev_warn(h->dev, "cfg80211 did not report the connection\n");
		return;
	}

	cfg80211_port_authorized(h->ndev, h->auth_bssid, NULL, 0, GFP_KERNEL);
}

static void nrf71h_evt_connect_result(struct nrf71h *h, const struct hosted_connect_result *r)
{
	bool ok = le16_to_cpu(r->status) == HOSTED_STATUS_OK;
	u8 bssid[ETH_ALEN];

	if (!h->connecting)
		return;

	cancel_delayed_work_sync(&h->connect_timeout);
	h->connecting = false;

	if (!ok) {
		dev_info(h->dev, "connect failed (reason %u)\n", le16_to_cpu(r->reason));
		cfg80211_connect_result(h->ndev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
		return;
	}

	memcpy(bssid, r->bssid, ETH_ALEN);
	if (is_zero_ether_addr(bssid))
		memcpy(bssid, h->req_bssid, ETH_ALEN);
	if (is_zero_ether_addr(bssid)) {
		dev_warn(h->dev, "device did not report the BSSID\n");
		eth_zero_addr(bssid);
		bssid[0] = 0x02;
		bssid[5] = 0x01;
	}

	nrf71h_ensure_bss(h, bssid, nrf71h_find_chan(h, r->band, r->channel));

	WRITE_ONCE(h->connected, true);
	netif_carrier_on(h->ndev);
	cfg80211_connect_result(h->ndev, bssid, NULL, 0, NULL, 0, WLAN_STATUS_SUCCESS, GFP_KERNEL);
	dev_info(h->dev, "connected to %pM\n", bssid);

	if (h->req_sec != HOSTED_SEC_OPEN) {
		memcpy(h->auth_bssid, bssid, ETH_ALEN);
		h->auth_tries = 0;
		queue_delayed_work(h->wq, &h->authorized_work,
				   msecs_to_jiffies(AUTHORIZED_RETRY_MS));
	}
}

/* Tell cfg80211 that the link is gone without help from the device, for a
 * device that vanished. cfg80211 warns if a netdev is removed while it still
 * believes it is connected.
 */
static void nrf71h_drop_link(struct nrf71h *h, u16 reason)
{
	if (!READ_ONCE(h->connected))
		return;

	WRITE_ONCE(h->connected, false);
	cancel_delayed_work(&h->authorized_work);
	netif_carrier_off(h->ndev);
	cfg80211_disconnected(h->ndev, reason, NULL, 0, true, GFP_KERNEL);
}

static void nrf71h_evt_disconnected(struct nrf71h *h, const struct hosted_disconnected *d)
{
	bool local = h->local_disconnect;

	h->local_disconnect = false;

	if (h->connecting) {
		cancel_delayed_work_sync(&h->connect_timeout);
		h->connecting = false;
		cfg80211_connect_result(h->ndev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
		return;
	}

	if (!h->connected)
		return;

	WRITE_ONCE(h->connected, false);
	cancel_delayed_work(&h->authorized_work);
	netif_carrier_off(h->ndev);
	cfg80211_disconnected(h->ndev, le16_to_cpu(d->reason), NULL, 0, local, GFP_KERNEL);
	dev_info(h->dev, "disconnected\n");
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
		case HOSTED_OP_EVT_CONNECT_RESULT:
			if (e->len >= sizeof(struct hosted_connect_result))
				nrf71h_evt_connect_result(h, (void *)e->data);
			break;
		case HOSTED_OP_EVT_DISCONNECTED:
			if (e->len >= sizeof(struct hosted_disconnected))
				nrf71h_evt_disconnected(h, (void *)e->data);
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

static void nrf71h_rx_data(struct nrf71h *h, const void *data, size_t len)
{
	struct net_device *ndev = h->ndev;
	struct sk_buff *skb;

	if (!READ_ONCE(h->connected) || !ndev || len < ETH_HLEN || len > HOSTED_MAX_DATA_PAYLOAD)
		return;

	skb = netdev_alloc_skb_ip_align(ndev, len);
	if (!skb) {
		ndev->stats.rx_dropped++;
		return;
	}

	skb_put_data(skb, data, len);
	skb->protocol = eth_type_trans(skb, ndev);
	ndev->stats.rx_packets++;
	ndev->stats.rx_bytes += len;
	netif_rx(skb);
}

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

	if (hdr->chan == HOSTED_CHAN_DATA) {
		nrf71h_rx_data(h, payload, plen);
		return;
	}

	if (hdr->chan != HOSTED_CHAN_CTRL)
		return;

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

	err = nrf71h_status_cmd(h, HOSTED_OP_SCAN_REQ, &req, sizeof(req), HOSTED_OP_SCAN_RSP,
			       CMD_TIMEOUT_MS);
	if (err) {
		spin_lock_irqsave(&h->scan_lock, flags);
		/* the done event may have already completed the request */
		if (h->scan_req == request)
			h->scan_req = NULL;
		spin_unlock_irqrestore(&h->scan_lock, flags);
		return err;
	}

	queue_delayed_work(h->wq, &h->scan_timeout, msecs_to_jiffies(SCAN_TIMEOUT_MS));

	return 0;
}

static int nrf71h_cfg_connect(struct wiphy *wiphy, struct net_device *ndev,
			      struct cfg80211_connect_params *sme)
{
	struct nrf71h *h = wiphy_priv(wiphy);
	struct hosted_connect_req req = { 0 };
	int err;

	dev_info(h->dev, "connect to \"%.*s\" requested by %s (pid %d)\n", (int)sme->ssid_len,
		 sme->ssid, current->comm, current->pid);

	if (!sme->privacy && !sme->crypto.wpa_versions && !sme->crypto.n_akm_suites) {
		req.security = HOSTED_SEC_OPEN;
	} else if ((sme->crypto.wpa_versions & NL80211_WPA_VERSION_2) &&
		   !(sme->crypto.wpa_versions & ~NL80211_WPA_VERSION_2) &&
		   sme->crypto.n_akm_suites == 1 &&
		   (sme->crypto.akm_suites[0] == WLAN_AKM_SUITE_PSK ||
		    sme->crypto.akm_suites[0] == WLAN_AKM_SUITE_PSK_SHA256) &&
		   (h->caps & HOSTED_CAP_CONNECT_WPA2_PSK)) {
		/* wpa_supplicant hands over the PMK when the 4-way handshake is offloaded */
		if (!sme->crypto.psk) {
			dev_warn(h->dev, "WPA2-PSK connect without a PMK\n");
			return -EINVAL;
		}
		req.security = HOSTED_SEC_WPA2_PSK;
		req.key_len = HOSTED_PSK_LEN;
		memcpy(req.key, sme->crypto.psk, HOSTED_PSK_LEN);
	} else if (sme->crypto.wpa_versions &&
		   !(sme->crypto.wpa_versions &
		     ~(NL80211_WPA_VERSION_2 | NL80211_WPA_VERSION_3)) &&
		   sme->crypto.n_akm_suites == 1 &&
		   sme->crypto.akm_suites[0] == WLAN_AKM_SUITE_SAE &&
		   (h->caps & HOSTED_CAP_CONNECT_WPA3_SAE)) {
		/* SAE offload: the password comes with the connect request */
		if (!sme->crypto.sae_pwd || sme->crypto.sae_pwd_len < HOSTED_SAE_PW_MIN ||
		    sme->crypto.sae_pwd_len > HOSTED_SAE_PW_MAX) {
			dev_warn(h->dev, "WPA3-SAE connect without a usable password\n");
			return -EINVAL;
		}
		req.security = HOSTED_SEC_WPA3_SAE;
		req.key_len = sme->crypto.sae_pwd_len;
		memcpy(req.key, sme->crypto.sae_pwd, sme->crypto.sae_pwd_len);
	} else {
		return -EOPNOTSUPP;
	}

	if (!sme->ssid_len || sme->ssid_len > IEEE80211_MAX_SSID_LEN)
		return -EINVAL;
	if (h->connecting || h->connected)
		return -EBUSY;

	req.ssid_len = sme->ssid_len;
	memcpy(req.ssid, sme->ssid, sme->ssid_len);
	if (sme->bssid)
		memcpy(req.bssid, sme->bssid, ETH_ALEN);
	if (sme->channel) {
		req.channel = ieee80211_frequency_to_channel(sme->channel->center_freq);
		req.band = sme->channel->band == NL80211_BAND_5GHZ ? HOSTED_BAND_5G
								    : HOSTED_BAND_2G4;
	}

	h->req_ssid_len = sme->ssid_len;
	h->req_sec = req.security;
	memcpy(h->req_ssid, sme->ssid, sme->ssid_len);
	memcpy(h->req_bssid, req.bssid, ETH_ALEN);
	h->local_disconnect = false;
	h->connecting = true;

	err = nrf71h_status_cmd(h, HOSTED_OP_CONNECT_REQ, &req, sizeof(req),
				HOSTED_OP_CONNECT_RSP, CONNECT_CMD_TIMEOUT_MS);
	memzero_explicit(req.key, sizeof(req.key));
	if (err) {
		h->connecting = false;
		return err;
	}

	queue_delayed_work(h->wq, &h->connect_timeout, msecs_to_jiffies(CONNECT_TIMEOUT_MS));

	return 0;
}

static int nrf71h_cfg_disconnect(struct wiphy *wiphy, struct net_device *ndev, u16 reason_code)
{
	struct nrf71h *h = wiphy_priv(wiphy);
	int err;

	dev_info(h->dev, "disconnect (reason %u) requested by %s (pid %d)\n", reason_code,
		 current->comm, current->pid);
	h->local_disconnect = true;
	err = nrf71h_status_cmd(h, HOSTED_OP_DISCONNECT_REQ, NULL, 0, HOSTED_OP_DISCONNECT_RSP,
				CMD_TIMEOUT_MS);
	if (err) {
		h->local_disconnect = false;
		/* The device cannot answer (unplugged), nothing else will end the link */
		if (err == -ENODEV || err == -ESHUTDOWN || err == -EPROTO || err == -EPIPE)
			nrf71h_drop_link(h, reason_code);
	}

	return err;
}

static const u32 nrf71h_cipher_suites[] = { WLAN_CIPHER_SUITE_CCMP };

static const struct cfg80211_ops nrf71h_cfg_ops = {
	.scan = nrf71h_cfg_scan,
	.connect = nrf71h_cfg_connect,
	.disconnect = nrf71h_cfg_disconnect,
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
	struct nrf71h *h = wiphy_priv(ndev->ieee80211_ptr->wiphy);

	/* cfg80211 warns if a scan is still pending when the netdev goes down */
	cancel_delayed_work(&h->scan_timeout);
	nrf71h_finish_scan(h, true);
	netif_stop_queue(ndev);

	return 0;
}

static netdev_tx_t nrf71h_ndo_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct nrf71h *h = wiphy_priv(ndev->ieee80211_ptr->wiphy);

	if (!READ_ONCE(h->connected) || skb->len > HOSTED_MAX_DATA_PAYLOAD) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	skb_queue_tail(&h->txq, skb);
	if (skb_queue_len(&h->txq) >= TXQ_MAX)
		netif_stop_queue(ndev);
	queue_work(h->tx_wq, &h->tx_work);

	return NETDEV_TX_OK;
}

static void nrf71h_tx_work(struct work_struct *work)
{
	struct nrf71h *h = container_of(work, struct nrf71h, tx_work);
	struct hosted_hdr *hdr = (struct hosted_hdr *)h->tx_buf;
	struct sk_buff *skb;
	int err;

	while ((skb = skb_dequeue(&h->txq))) {
		hdr->chan = HOSTED_CHAN_DATA;
		hdr->op = 0;
		hdr->seq = 0;
		hdr->len = cpu_to_le16(skb->len);
		hdr->rsvd = 0;
		memcpy(h->tx_buf + sizeof(*hdr), skb->data, skb->len);

		err = h->ops->tx(h->bus_priv, h->tx_buf, sizeof(*hdr) + skb->len);
		if (err) {
			dev_warn_ratelimited(h->dev, "data tx failed (%d), frame %u bytes\n", err,
					     skb->len);
			h->ndev->stats.tx_errors++;
		} else {
			h->ndev->stats.tx_packets++;
			h->ndev->stats.tx_bytes += skb->len;
		}
		dev_kfree_skb(skb);

		if (netif_queue_stopped(h->ndev) && skb_queue_len(&h->txq) < TXQ_MAX / 2)
			netif_wake_queue(h->ndev);
	}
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
	INIT_DELAYED_WORK(&h->connect_timeout, nrf71h_connect_timeout_work);
	INIT_DELAYED_WORK(&h->authorized_work, nrf71h_authorized_work);
	INIT_DELAYED_WORK(&h->scan_timeout, nrf71h_scan_timeout_work);
	INIT_WORK(&h->tx_work, nrf71h_tx_work);
	skb_queue_head_init(&h->txq);

	h->tx_buf = kmalloc(sizeof(struct hosted_hdr) + HOSTED_MAX_DATA_PAYLOAD, GFP_KERNEL);
	h->wq = alloc_ordered_workqueue("nrf71h", 0);
	h->tx_wq = alloc_ordered_workqueue("nrf71h_tx", 0);
	if (!h->tx_buf || !h->wq || !h->tx_wq) {
		if (h->wq)
			destroy_workqueue(h->wq);
		if (h->tx_wq)
			destroy_workqueue(h->tx_wq);
		kfree(h->tx_buf);
		wiphy_free(wiphy);
		return NULL;
	}

	set_wiphy_dev(wiphy, dev);
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	wiphy->max_scan_ssids = 1;
	/* Probe request elements from user space are accepted and ignored, the
	 * device builds its own. Without this cfg80211 rejects every scan that
	 * carries elements, which wpa_supplicant 2.11 does.
	 */
	wiphy->max_scan_ie_len = 512;
	wiphy->cipher_suites = nrf71h_cipher_suites;
	wiphy->n_cipher_suites = ARRAY_SIZE(nrf71h_cipher_suites);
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
			 &rsp, sizeof(rsp), &rlen, CMD_TIMEOUT_MS);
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
	if (h->caps & HOSTED_CAP_CONNECT_WPA2_PSK)
		wiphy_ext_feature_set(h->wiphy, NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK);
	if (h->caps & HOSTED_CAP_CONNECT_WPA3_SAE)
		wiphy_ext_feature_set(h->wiphy, NL80211_EXT_FEATURE_SAE_OFFLOAD);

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
	netif_carrier_off(h->ndev);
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
	nrf71h_drop_link(h, WLAN_REASON_UNSPECIFIED);
	h->connecting = false;
	cancel_delayed_work_sync(&h->connect_timeout);
	cancel_delayed_work_sync(&h->scan_timeout);
	cancel_delayed_work_sync(&h->authorized_work);
	/* before the netdev goes down: cfg80211 warns about pending scans */
	nrf71h_finish_scan(h, true);

	if (h->registered) {
		unregister_netdev(h->ndev);
		wiphy_unregister(h->wiphy);
		h->registered = false;
	}

	cancel_work_sync(&h->evt_work);
	cancel_work_sync(&h->tx_work);
	flush_workqueue(h->wq);
	skb_queue_purge(&h->txq);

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
	destroy_workqueue(h->tx_wq);
	kfree(h->tx_buf);
	wiphy_free(h->wiphy);
}
EXPORT_SYMBOL_GPL(nrf71h_free);

MODULE_DESCRIPTION("nRF71 hosted Wi-Fi cfg80211 FullMAC core");
MODULE_LICENSE("GPL");
