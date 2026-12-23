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
#include "hosted_data.h"

#define MSG_MAX (sizeof(struct hosted_hdr) + HOSTED_MAX_DATA_PAYLOAD)
#define CTRL_MSG_MAX (sizeof(struct hosted_hdr) + HOSTED_MAX_CTRL_PAYLOAD)

/* Commands and frames use separate queues and threads: sending a frame can
 * block, which must not hold up the commands.
 */
struct rx_item {
	uint16_t len;
	uint8_t data[CTRL_MSG_MAX];
};

struct data_item {
	uint16_t len;
	uint8_t frame[HOSTED_MAX_DATA_PAYLOAD];
};

K_MSGQ_DEFINE(hosted_rxq, sizeof(struct rx_item), 12, 4);
K_MSGQ_DEFINE(hosted_dataq, sizeof(struct data_item), CONFIG_HOSTED_DATA_QUEUE_SIZE, 4);

/* Flow control: stop the transport when the queue is nearly full, resume when
 * it is half empty. The headroom covers the OUT transfers the transport has
 * already queued.
 */
#define DATAQ_HIGH	(CONFIG_HOSTED_DATA_QUEUE_SIZE - 8)
#define DATAQ_LOW	(CONFIG_HOSTED_DATA_QUEUE_SIZE / 2)
BUILD_ASSERT(CONFIG_HOSTED_DATA_QUEUE_SIZE >= 16, "data queue too small for flow control");

static atomic_t rx_paused;

K_THREAD_STACK_DEFINE(data_stack, 3072);
static struct k_thread data_thread_data;
K_THREAD_STACK_DEFINE(bridge_stack, CONFIG_HOSTED_BRIDGE_STACK_SIZE);
static struct k_thread bridge_thread_data;

static K_MUTEX_DEFINE(tx_lock);
static uint8_t tx_msg[MSG_MAX];

/* net_mgmt(NET_REQUEST_WIFI_CONNECT) can take a long time. It runs on its own
 * work queue so that the bridge thread keeps serving the other commands.
 */
/* The supplicant requests (connect, disconnect, scan) use a lot of stack, the
 * disconnect path overflowed 4096 bytes.
 */
#define CONN_STACK_SIZE 8192
K_THREAD_STACK_DEFINE(conn_stack, CONN_STACK_SIZE);
static struct k_work_q conn_q;
static struct k_work conn_work;
static struct k_work scan_work;
static struct k_work disc_work;
static struct k_work ps_work;
static atomic_t disc_pending;
static atomic_t conn_busy;
static struct {
	uint8_t ssid[WIFI_SSID_MAX_LEN];
	uint8_t ssid_len;
	uint8_t bssid[WIFI_MAC_ADDR_LEN];
	uint8_t band;
	uint8_t channel;
	uint8_t security;
	uint8_t key_len;
	uint8_t key[HOSTED_MAX_KEY_LEN];
} conn_job;

static const struct hosted_transport *transport;
static struct net_mgmt_event_callback wifi_cb;
static atomic_t scan_active;
static atomic_t scan_seq;

static int send_chan(uint8_t chan, uint8_t op, uint16_t seq, const void *payload, size_t plen)
{
	struct hosted_hdr *hdr = (struct hosted_hdr *)tx_msg;
	int err;

	if (plen > (chan == HOSTED_CHAN_DATA ? HOSTED_MAX_DATA_PAYLOAD : HOSTED_MAX_CTRL_PAYLOAD)) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&tx_lock, K_FOREVER);

	hdr->chan = chan;
	hdr->op = op;
	hdr->seq = sys_cpu_to_le16(seq);
	hdr->len = sys_cpu_to_le16(plen);
	hdr->rsvd = 0;
	if (plen) {
		memcpy(tx_msg + sizeof(*hdr), payload, plen);
	}

	err = transport->send(tx_msg, sizeof(*hdr) + plen);

	k_mutex_unlock(&tx_lock);

	if (err && chan == HOSTED_CHAN_CTRL) {
		LOG_WRN("send op 0x%02x failed (%d)", op, err);
	}

	return err;
}

static int send_msg(uint8_t op, uint16_t seq, const void *payload, size_t plen)
{
	return send_chan(HOSTED_CHAN_CTRL, op, seq, payload, plen);
}

/* Frame from the Wi-Fi network to the host */
static int data_to_host(const uint8_t *frame, size_t len)
{
	return send_chan(HOSTED_CHAN_DATA, 0, 0, frame, len);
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
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		return HOSTED_SEC_WPA2_PSK;
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		return HOSTED_SEC_WPA2_WPA3;
	case WIFI_SECURITY_TYPE_SAE_H2E:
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

static void ps_work_handler(struct k_work *work)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_ps_params ps = {
		.enabled = WIFI_PS_DISABLED,
		.type = WIFI_PS_PARAM_STATE,
	};
	int err = iface ? net_mgmt(NET_REQUEST_WIFI_PS, iface, &ps, sizeof(ps)) : -ENODEV;

	LOG_INF("power save disable returned %d", err);
}

static void on_connect_result(struct net_if *iface, const struct wifi_status *status)
{
	struct hosted_connect_result res = { 0 };
	struct wifi_iface_status ist = { 0 };
	bool ok = status->status == WIFI_STATUS_CONN_SUCCESS;

	res.status = sys_cpu_to_le16(ok ? HOSTED_STATUS_OK : HOSTED_STATUS_ERR);
	res.reason = sys_cpu_to_le16(status->status);

	if (ok && net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &ist, sizeof(ist)) == 0) {
		memcpy(res.bssid, ist.bssid, sizeof(res.bssid));
		res.channel = ist.channel;
		res.band = band_to_hosted(ist.band);
	}

	hosted_data_set_connected(ok);
	if (ok && IS_ENABLED(CONFIG_HOSTED_WIFI_PS_DISABLE)) {
		/* Not from this thread: its stack is small for the request */
		k_work_submit_to_queue(&conn_q, &ps_work);
	}
	send_msg(HOSTED_OP_EVT_CONNECT_RESULT, 0, &res, sizeof(res));
}

static void on_disconnect_result(const struct wifi_status *status)
{
	struct hosted_disconnected ev = { .reason = sys_cpu_to_le16(status->disconn_reason) };

	hosted_data_set_connected(false);
	send_msg(HOSTED_OP_EVT_DISCONNECTED, 0, &ev, sizeof(ev));
}

static void wifi_event_handler(struct net_mgmt_event_callback *cb,
			       uint64_t mgmt_event, struct net_if *iface)
{
	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT:
		on_connect_result(iface, (const struct wifi_status *)cb->info);
		break;
	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		on_disconnect_result((const struct wifi_status *)cb->info);
		break;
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
		.caps = sys_cpu_to_le16(HOSTED_CAP_SCAN | HOSTED_CAP_CONNECT_OPEN | HOSTED_CAP_DATA |
				 HOSTED_CAP_CONNECT_WPA2_PSK | HOSTED_CAP_CONNECT_WPA3_SAE),
	};

	if (iface != NULL) {
		struct net_linkaddr *la = net_if_get_link_addr(iface);

		memcpy(rsp.mac, la->addr, MIN(la->len, sizeof(rsp.mac)));
	}

	send_msg(HOSTED_OP_HELLO_RSP, seq, &rsp, sizeof(rsp));
}

#ifdef CONFIG_HOSTED_DEBUG_STUCK_DUMP
static K_SEM_DEFINE(dbg_armed, 0, 1);
static K_SEM_DEFINE(dbg_done, 0, 1);
K_THREAD_STACK_DEFINE(dbg_stack, 2048);
static struct k_thread dbg_thread_data;

static void dbg_dump_thread(const struct k_thread *t, void *user_data)
{
	char state[40];
	const char *name = k_thread_name_get((k_tid_t)t);

	k_thread_state_str((k_tid_t)t, state, sizeof(state));
	LOG_WRN("thread %p %-16s prio %3d %s pended_on %p", t, name ? name : "?",
		k_thread_priority_get((k_tid_t)t), state, (void *)t->base.pended_on);
}

static void dbg_thread(void *p1, void *p2, void *p3)
{
	while (true) {
		k_sem_take(&dbg_armed, K_FOREVER);
		if (k_sem_take(&dbg_done, K_SECONDS(3)) != 0) {
			LOG_WRN("scan request stuck, thread dump:");
			k_thread_foreach_unlocked(dbg_dump_thread, NULL);
			k_sem_take(&dbg_done, K_FOREVER);
			LOG_WRN("scan request finally returned");
		}
	}
}
#endif

static void scan_work_handler(struct k_work *work)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_scan_params params = { 0 };
	int err = -ENODEV;

	params.scan_type = WIFI_SCAN_TYPE_ACTIVE;

	LOG_INF("scan request");
#ifdef CONFIG_HOSTED_DEBUG_STUCK_DUMP
	k_sem_reset(&dbg_done);
	k_sem_give(&dbg_armed);
#endif
	if (iface) {
		err = net_mgmt(NET_REQUEST_WIFI_SCAN, iface, &params, sizeof(params));
	}
#ifdef CONFIG_HOSTED_DEBUG_STUCK_DUMP
	k_sem_give(&dbg_done);
#endif
	LOG_INF("scan request returned %d", err);

	if (err) {
		/* A successful request is followed by HOSTED_OP_EVT_SCAN_DONE */
		atomic_set(&scan_active, 0);
		send_status(HOSTED_OP_EVT_SCAN_DONE, atomic_get(&scan_seq), HOSTED_STATUS_ERR);
	}
}

static void handle_scan_req(uint16_t seq)
{
	if (!atomic_cas(&scan_active, 0, 1)) {
		send_status(HOSTED_OP_SCAN_RSP, seq, HOSTED_STATUS_BUSY);
		return;
	}

	atomic_set(&scan_seq, seq);
	k_work_submit_to_queue(&conn_q, &scan_work);
	send_status(HOSTED_OP_SCAN_RSP, seq, HOSTED_STATUS_OK);
}

static void conn_fail(uint16_t reason)
{
	struct hosted_connect_result res = {
		.status = sys_cpu_to_le16(HOSTED_STATUS_ERR),
		.reason = sys_cpu_to_le16(reason),
	};

	hosted_data_set_connected(false);
	send_msg(HOSTED_OP_EVT_CONNECT_RESULT, 0, &res, sizeof(res));
}

static void conn_work_handler(struct k_work *work)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_connect_req_params params = { 0 };
	int err = -ENODEV;

	params.ssid = conn_job.ssid;
	params.ssid_length = conn_job.ssid_len;
	params.security = WIFI_SECURITY_TYPE_NONE;
	if (conn_job.security == HOSTED_SEC_WPA2_PSK) {
		/* The host derived the PMK, the supplicant runs the 4-way handshake */
		params.security = WIFI_SECURITY_TYPE_PSK;
		params.psk = conn_job.key;
		params.psk_length = conn_job.key_len;
		params.psk_is_pbkdf2 = true;
	} else if (conn_job.security == HOSTED_SEC_WPA3_SAE) {
		/* H2E and hunting-and-pecking are both accepted */
		params.security = WIFI_SECURITY_TYPE_SAE_AUTO;
		params.sae_password = conn_job.key;
		params.sae_password_length = conn_job.key_len;
	}
	/* WPA3 mandates management frame protection */
	params.mfp = conn_job.security == HOSTED_SEC_WPA3_SAE ? WIFI_MFP_REQUIRED
							      : WIFI_MFP_OPTIONAL;
	params.channel = conn_job.channel ? conn_job.channel : WIFI_CHANNEL_ANY;
	params.band = conn_job.channel ? (conn_job.band == HOSTED_BAND_5G ? WIFI_FREQ_BAND_5_GHZ
									  : WIFI_FREQ_BAND_2_4_GHZ)
				       : WIFI_FREQ_BAND_UNKNOWN;
	params.timeout = SYS_FOREVER_MS;
	memcpy(params.bssid, conn_job.bssid, sizeof(params.bssid));

	/* The supplicant needs a moment after the interface comes up */
	for (int i = 0; iface && i < 20; i++) {
		LOG_INF("connect request to \"%.*s\" (try %d)", conn_job.ssid_len, conn_job.ssid,
			i + 1);
		err = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &params, sizeof(params));
		if (err != -ENODEV && err != -EAGAIN) {
			break;
		}
		k_sleep(K_MSEC(500));
	}

	LOG_INF("connect request returned %d", err);
	/* The supplicant keeps its own copy of the key */
	memset(conn_job.key, 0, sizeof(conn_job.key));
	atomic_set(&conn_busy, 0);

	if (err) {
		/* A successful request is followed by HOSTED_OP_EVT_CONNECT_RESULT */
		conn_fail(err < 0 ? -err : err);
	}
}

static void handle_connect_req(uint16_t seq, const uint8_t *payload, size_t plen)
{
	const struct hosted_connect_req *req = (const void *)payload;

	if (net_if_get_first_wifi() == NULL || plen < sizeof(*req) || req->ssid_len == 0 ||
	    req->ssid_len > sizeof(req->ssid)) {
		send_status(HOSTED_OP_CONNECT_RSP, seq, HOSTED_STATUS_ERR);
		return;
	}

	if (req->security == HOSTED_SEC_WPA2_PSK) {
		if (req->key_len != HOSTED_PSK_LEN) {
			send_status(HOSTED_OP_CONNECT_RSP, seq, HOSTED_STATUS_ERR);
			return;
		}
	} else if (req->security == HOSTED_SEC_WPA3_SAE) {
		if (req->key_len < HOSTED_SAE_PW_MIN || req->key_len > HOSTED_SAE_PW_MAX) {
			send_status(HOSTED_OP_CONNECT_RSP, seq, HOSTED_STATUS_ERR);
			return;
		}
	} else if (req->security != HOSTED_SEC_OPEN) {
		send_status(HOSTED_OP_CONNECT_RSP, seq, HOSTED_STATUS_NOTSUP);
		return;
	}

	if (!atomic_cas(&conn_busy, 0, 1)) {
		send_status(HOSTED_OP_CONNECT_RSP, seq, HOSTED_STATUS_BUSY);
		return;
	}

	conn_job.ssid_len = req->ssid_len;
	memcpy(conn_job.ssid, req->ssid, req->ssid_len);
	memcpy(conn_job.bssid, req->bssid, sizeof(conn_job.bssid));
	conn_job.band = req->band;
	conn_job.channel = req->channel;
	conn_job.security = req->security;
	conn_job.key_len = req->key_len;
	memcpy(conn_job.key, req->key, sizeof(conn_job.key));

	/* Accept now, the outcome is reported with HOSTED_OP_EVT_CONNECT_RESULT */
	k_work_submit_to_queue(&conn_q, &conn_work);
	send_status(HOSTED_OP_CONNECT_RSP, seq, HOSTED_STATUS_OK);
}

static void disc_work_handler(struct k_work *work)
{
	struct net_if *iface = net_if_get_first_wifi();
	int err = -ENODEV;

	atomic_set(&disc_pending, 0);

	LOG_INF("disconnect request");
	if (iface) {
		err = net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface, NULL, 0);
	}
	LOG_INF("disconnect request returned %d", err);

	if (err) {
		/* No NET_EVENT_WIFI_DISCONNECT_RESULT will follow, tell the host */
		struct hosted_disconnected ev = { 0 };

		hosted_data_set_connected(false);
		send_msg(HOSTED_OP_EVT_DISCONNECTED, 0, &ev, sizeof(ev));
	}
}

static void handle_disconnect_req(uint16_t seq)
{
	if (net_if_get_first_wifi() == NULL) {
		send_status(HOSTED_OP_DISCONNECT_RSP, seq, HOSTED_STATUS_ERR);
		return;
	}

	/* Accept now, run it on the work queue with its bigger stack */
	if (atomic_cas(&disc_pending, 0, 1)) {
		k_work_submit_to_queue(&conn_q, &disc_work);
	}
	send_status(HOSTED_OP_DISCONNECT_RSP, seq, HOSTED_STATUS_OK);
}

static void handle_msg(const struct rx_item *item)
{
	const struct hosted_hdr *hdr = (const struct hosted_hdr *)item->data;
	const uint8_t *payload = item->data + sizeof(*hdr);
	uint16_t seq = sys_le16_to_cpu(hdr->seq);
	size_t plen = sys_le16_to_cpu(hdr->len);

	LOG_INF("rx chan %u op 0x%02x seq %u len %zu", hdr->chan, hdr->op, seq, plen);

	if (hdr->chan != HOSTED_CHAN_CTRL) {
		return;
	}

	switch (hdr->op) {
	case HOSTED_OP_CONNECT_REQ:
		handle_connect_req(seq, payload, plen);
		break;
	case HOSTED_OP_DISCONNECT_REQ:
		handle_disconnect_req(seq);
		break;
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

	const struct hosted_hdr *hdr = (const struct hosted_hdr *)msg;

	if (len < sizeof(struct hosted_hdr) || len > MSG_MAX) {
		return;
	}

	if (hdr->chan == HOSTED_CHAN_DATA) {
		static struct data_item ditem;
		size_t flen = len - sizeof(*hdr);

		/* Called from the single USB thread: one static item is enough */
		ditem.len = flen;
		memcpy(ditem.frame, msg + sizeof(*hdr), flen);
		if (k_msgq_num_used_get(&hosted_dataq) >= DATAQ_HIGH && transport->rx_pause) {
			transport->rx_pause(true);
			atomic_set(&rx_paused, 1);
			/* The data thread may have emptied the queue before it saw the
			 * flag, nobody would resume the transport then.
			 */
			if (k_msgq_num_used_get(&hosted_dataq) <= DATAQ_LOW &&
			    atomic_cas(&rx_paused, 1, 0)) {
				transport->rx_pause(false);
			}
		}

		if (k_msgq_put(&hosted_dataq, &ditem, K_NO_WAIT)) {
			static atomic_t n_drop;

			if (atomic_inc(&n_drop) < 10) {
				LOG_WRN("data queue full, frame dropped");
			}
		}
		return;
	}

	if (len > sizeof(item.data)) {
		return;
	}

	item.len = len;
	memcpy(item.data, msg, len);

	if (k_msgq_put(&hosted_rxq, &item, K_NO_WAIT)) {
		LOG_WRN("rx queue full, message dropped");
	}
}

static void data_thread(void *p1, void *p2, void *p3)
{
	static struct data_item item;
	static atomic_t n_rx;

	while (true) {
		k_msgq_get(&hosted_dataq, &item, K_FOREVER);

		if (atomic_inc(&n_rx) < 10) {
			LOG_INF("rx data from host %u bytes", item.len);
		}
		hosted_data_from_host(item.frame, item.len);

		if (atomic_get(&rx_paused) && k_msgq_num_used_get(&hosted_dataq) <= DATAQ_LOW &&
		    atomic_cas(&rx_paused, 1, 0)) {
			transport->rx_pause(false);
		}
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
	const struct k_work_queue_config conn_q_cfg = { .name = "hosted_conn" };

	transport = t;

	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_SCAN_RESULT |
				     NET_EVENT_WIFI_SCAN_DONE |
				     NET_EVENT_WIFI_CONNECT_RESULT |
				     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	err = transport->init(transport_rx);
	if (err) {
		LOG_ERR("transport %s init failed (%d)", transport->name, err);
		return err;
	}

	k_work_queue_init(&conn_q);
	k_work_queue_start(&conn_q, conn_stack, K_THREAD_STACK_SIZEOF(conn_stack),
			   K_PRIO_PREEMPT(10), &conn_q_cfg);
	k_work_init(&conn_work, conn_work_handler);
	k_work_init(&scan_work, scan_work_handler);
	k_work_init(&disc_work, disc_work_handler);
	k_work_init(&ps_work, ps_work_handler);
	k_thread_create(&data_thread_data, data_stack, K_THREAD_STACK_SIZEOF(data_stack),
			data_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
	k_thread_name_set(&data_thread_data, "hosted_data_tx");
#ifdef CONFIG_HOSTED_DEBUG_STUCK_DUMP
	k_thread_create(&dbg_thread_data, dbg_stack, K_THREAD_STACK_SIZEOF(dbg_stack), dbg_thread,
			NULL, NULL, NULL, K_PRIO_PREEMPT(11), 0, K_NO_WAIT);
	k_thread_name_set(&dbg_thread_data, "hosted_dbg");
#endif

	err = hosted_data_start(net_if_get_first_wifi(), data_to_host);
	if (err) {
		LOG_ERR("data path init failed (%d)", err);
		return err;
	}

	k_thread_create(&bridge_thread_data, bridge_stack,
			K_THREAD_STACK_SIZEOF(bridge_stack), bridge_thread,
			NULL, NULL, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
	k_thread_name_set(&bridge_thread_data, "hosted_bridge");

	LOG_INF("bridge running over %s", transport->name);

	return 0;
}
