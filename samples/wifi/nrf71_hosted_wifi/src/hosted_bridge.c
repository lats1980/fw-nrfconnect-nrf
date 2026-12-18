/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * Bridge between the host protocol (hosted_proto.h) and the Zephyr Wi-Fi
 * management API. Commands from the host are executed with net_mgmt() and
 * the resulting events are forwarded to the host.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/net_event.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(hosted_bridge, LOG_LEVEL_INF);

#include "hosted_proto.h"
#include "hosted_transport.h"
#include "hosted_bridge.h"

#define MSG_MAX (sizeof(struct hosted_hdr) + HOSTED_MAX_CTRL_PAYLOAD)

struct rx_item {
	uint16_t len;
	uint8_t data[MSG_MAX];
};

K_MSGQ_DEFINE(hosted_rxq, sizeof(struct rx_item), 8, 4);
K_THREAD_STACK_DEFINE(bridge_stack, CONFIG_HOSTED_BRIDGE_STACK_SIZE);
static struct k_thread bridge_thread_data;

static K_MUTEX_DEFINE(tx_lock);
static uint8_t tx_msg[MSG_MAX];

static const struct hosted_transport *transport;
static struct net_mgmt_event_callback wifi_cb;
static atomic_t scan_active;
static atomic_t scan_seq;

static int send_msg(uint8_t op, uint16_t seq, const void *payload, size_t plen)
{
	struct hosted_hdr *hdr = (struct hosted_hdr *)tx_msg;
	int err;

	if (plen > HOSTED_MAX_CTRL_PAYLOAD) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&tx_lock, K_FOREVER);

	hdr->chan = HOSTED_CHAN_CTRL;
	hdr->op = op;
	hdr->seq = sys_cpu_to_le16(seq);
	hdr->len = sys_cpu_to_le16(plen);
	hdr->rsvd = 0;
	if (plen) {
		memcpy(tx_msg + sizeof(*hdr), payload, plen);
	}

	err = transport->send(tx_msg, sizeof(*hdr) + plen);

	k_mutex_unlock(&tx_lock);

	if (err) {
		LOG_WRN("send op 0x%02x failed (%d)", op, err);
	}

	return err;
}

static int send_status(uint8_t op, uint16_t seq, uint16_t status)
{
	struct hosted_status st = { .status = sys_cpu_to_le16(status) };

	return send_msg(op, seq, &st, sizeof(st));
}

static uint8_t sec_to_hosted(enum wifi_security_type sec)
{
	switch (sec) {
	case WIFI_SECURITY_TYPE_NONE:
		return HOSTED_SEC_OPEN;
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		return HOSTED_SEC_WPA2_PSK;
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
	case WIFI_SECURITY_TYPE_SAE:
		return HOSTED_SEC_WPA3_SAE;
	default:
		return HOSTED_SEC_OTHER;
	}
}

static uint8_t band_to_hosted(uint8_t band)
{
	switch (band) {
	case WIFI_FREQ_BAND_5_GHZ:
		return HOSTED_BAND_5G;
	case WIFI_FREQ_BAND_6_GHZ:
		return HOSTED_BAND_6G;
	default:
		return HOSTED_BAND_2G4;
	}
}

static void on_scan_result(const struct wifi_scan_result *entry)
{
	struct hosted_scan_result r = { 0 };

	if (!atomic_get(&scan_active)) {
		return;
	}

	memcpy(r.bssid, entry->mac, MIN(entry->mac_length, sizeof(r.bssid)));
	r.band = band_to_hosted(entry->band);
	r.channel = entry->channel;
	r.rssi = entry->rssi;
	r.security = sec_to_hosted(entry->security);
	r.ssid_len = MIN(entry->ssid_length, sizeof(r.ssid));
	memcpy(r.ssid, entry->ssid, r.ssid_len);

	send_msg(HOSTED_OP_EVT_SCAN_RESULT, atomic_get(&scan_seq), &r, sizeof(r));
}

static void on_scan_done(const struct wifi_status *status)
{
	if (!atomic_cas(&scan_active, 1, 0)) {
		return;
	}

	send_status(HOSTED_OP_EVT_SCAN_DONE, atomic_get(&scan_seq),
		    status->status ? HOSTED_STATUS_ERR : HOSTED_STATUS_OK);
}

static void wifi_event_handler(struct net_mgmt_event_callback *cb,
			       uint64_t mgmt_event, struct net_if *iface)
{
	switch (mgmt_event) {
	case NET_EVENT_WIFI_SCAN_RESULT:
		on_scan_result((const struct wifi_scan_result *)cb->info);
		break;
	case NET_EVENT_WIFI_SCAN_DONE:
		on_scan_done((const struct wifi_status *)cb->info);
		break;
	default:
		break;
	}
}

static void handle_hello(uint16_t seq)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct hosted_hello_rsp rsp = {
		.version = sys_cpu_to_le16(HOSTED_PROTO_VERSION),
		.caps = sys_cpu_to_le16(HOSTED_CAP_SCAN),
	};

	if (iface != NULL) {
		struct net_linkaddr *la = net_if_get_link_addr(iface);

		memcpy(rsp.mac, la->addr, MIN(la->len, sizeof(rsp.mac)));
	}

	send_msg(HOSTED_OP_HELLO_RSP, seq, &rsp, sizeof(rsp));
}

static void handle_scan_req(uint16_t seq)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_scan_params params = { 0 };
	int err;

	if (iface == NULL) {
		send_status(HOSTED_OP_SCAN_RSP, seq, HOSTED_STATUS_ERR);
		return;
	}

	if (!atomic_cas(&scan_active, 0, 1)) {
		send_status(HOSTED_OP_SCAN_RSP, seq, HOSTED_STATUS_BUSY);
		return;
	}

	atomic_set(&scan_seq, seq);
	params.scan_type = WIFI_SCAN_TYPE_ACTIVE;

	err = net_mgmt(NET_REQUEST_WIFI_SCAN, iface, &params, sizeof(params));
	if (err) {
		LOG_ERR("Scan request failed (%d)", err);
		atomic_set(&scan_active, 0);
		send_status(HOSTED_OP_SCAN_RSP, seq, HOSTED_STATUS_ERR);
		return;
	}

	send_status(HOSTED_OP_SCAN_RSP, seq, HOSTED_STATUS_OK);
}

static void handle_msg(const struct rx_item *item)
{
	const struct hosted_hdr *hdr = (const struct hosted_hdr *)item->data;
	uint16_t seq = sys_le16_to_cpu(hdr->seq);

	if (hdr->chan != HOSTED_CHAN_CTRL) {
		LOG_DBG("data channel not implemented, dropped");
		return;
	}

	switch (hdr->op) {
	case HOSTED_OP_HELLO:
		handle_hello(seq);
		break;
	case HOSTED_OP_SCAN_REQ:
		handle_scan_req(seq);
		break;
	default:
		LOG_WRN("unknown op 0x%02x", hdr->op);
		send_status(hdr->op | 0x80, seq, HOSTED_STATUS_NOTSUP);
		break;
	}
}

/* Called from the transport context: only queue, never block */
static void transport_rx(const uint8_t *msg, size_t len)
{
	struct rx_item item;

	if (len < sizeof(struct hosted_hdr) || len > sizeof(item.data)) {
		return;
	}

	item.len = len;
	memcpy(item.data, msg, len);

	if (k_msgq_put(&hosted_rxq, &item, K_NO_WAIT)) {
		LOG_WRN("rx queue full, message dropped");
	}
}

static void bridge_thread(void *p1, void *p2, void *p3)
{
	struct rx_item item;

	while (true) {
		k_msgq_get(&hosted_rxq, &item, K_FOREVER);
		handle_msg(&item);
	}
}

int hosted_bridge_start(const struct hosted_transport *t)
{
	int err;

	transport = t;

	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_SCAN_RESULT |
				     NET_EVENT_WIFI_SCAN_DONE);
	net_mgmt_add_event_callback(&wifi_cb);

	err = transport->init(transport_rx);
	if (err) {
		LOG_ERR("transport %s init failed (%d)", transport->name, err);
		return err;
	}

	k_thread_create(&bridge_thread_data, bridge_stack,
			K_THREAD_STACK_SIZEOF(bridge_stack), bridge_thread,
			NULL, NULL, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
	k_thread_name_set(&bridge_thread_data, "hosted_bridge");

	LOG_INF("bridge running over %s", transport->name);

	return 0;
}
