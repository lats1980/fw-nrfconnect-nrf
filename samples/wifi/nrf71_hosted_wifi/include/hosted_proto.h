/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause OR GPL-2.0-only
 */

/*
 * Host <-> nRF71 message protocol shared by the device firmware and the Linux
 * driver. It is transport independent: one message is one hdr + payload, and
 * the transport only has to move whole messages in both directions.
 *
 * All multi-byte fields are little endian.
 */

#ifndef HOSTED_PROTO_H_
#define HOSTED_PROTO_H_

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t __u8;
typedef int8_t __s8;
typedef uint16_t __le16;
typedef uint32_t __le32;
#ifndef __packed
#define __packed __attribute__((__packed__))
#endif
#endif

#define HOSTED_PROTO_VERSION	1
#define HOSTED_MAX_MSG		2048
#define HOSTED_MAX_CTRL_PAYLOAD	256
/* largest 802.3 frame carried on the data channel (1500 MTU + header + VLAN) */
#define HOSTED_MAX_DATA_PAYLOAD	1600

enum hosted_chan {
	HOSTED_CHAN_CTRL = 0,	/* commands, responses and events */
	HOSTED_CHAN_DATA = 1,	/* one 802.3 frame per message, op and seq unused */
};

struct hosted_hdr {
	__u8 chan;	/* enum hosted_chan */
	__u8 op;	/* enum hosted_ctrl_op for HOSTED_CHAN_CTRL */
	__le16 seq;	/* host assigned for commands, echoed in responses */
	__le16 len;	/* payload length following this header */
	__le16 rsvd;
} __packed;

enum hosted_ctrl_op {
	/* host -> device */
	HOSTED_OP_HELLO = 0x01,
	HOSTED_OP_SCAN_REQ = 0x02,
	HOSTED_OP_CONNECT_REQ = 0x03,
	HOSTED_OP_DISCONNECT_REQ = 0x04,
	/* device -> host, response to the command with the same seq */
	HOSTED_OP_HELLO_RSP = 0x81,
	HOSTED_OP_SCAN_RSP = 0x82,
	HOSTED_OP_CONNECT_RSP = 0x83,
	HOSTED_OP_DISCONNECT_RSP = 0x84,
	/* device -> host, asynchronous events */
	HOSTED_OP_EVT_SCAN_RESULT = 0xC0,
	HOSTED_OP_EVT_SCAN_DONE = 0xC1,
	HOSTED_OP_EVT_CONNECT_RESULT = 0xC2,
	HOSTED_OP_EVT_DISCONNECTED = 0xC3,
};

struct hosted_hello {
	__le16 version;		/* HOSTED_PROTO_VERSION the host speaks */
	__le16 rsvd;
} __packed;

struct hosted_hello_rsp {
	__le16 version;		/* HOSTED_PROTO_VERSION the device speaks */
	__le16 caps;		/* HOSTED_CAP_* */
	__u8 mac[6];		/* Wi-Fi MAC address of the device */
	__u8 rsvd[2];
} __packed;

#define HOSTED_PSK_LEN		32	/* PMK of WPA2-PSK */
#define HOSTED_SAE_PW_MIN	8	/* SAE password length range */
#define HOSTED_SAE_PW_MAX	128
#define HOSTED_MAX_KEY_LEN	HOSTED_SAE_PW_MAX

#define HOSTED_CAP_SCAN		(1U << 0)
#define HOSTED_CAP_CONNECT_OPEN	(1U << 1)	/* connect to open networks */
#define HOSTED_CAP_DATA		(1U << 2)	/* data channel */
#define HOSTED_CAP_CONNECT_WPA2_PSK	(1U << 3)	/* WPA2-PSK, 4-way handshake on the device */
#define HOSTED_CAP_CONNECT_WPA3_SAE	(1U << 4)	/* WPA3-SAE, handshake on the device */

/* status codes returned in HOSTED_OP_*_RSP and HOSTED_OP_EVT_SCAN_DONE */
#define HOSTED_STATUS_OK	0
#define HOSTED_STATUS_ERR	1
#define HOSTED_STATUS_BUSY	2
#define HOSTED_STATUS_NOTSUP	3

struct hosted_status {
	__le16 status;
	__le16 rsvd;
} __packed;

struct hosted_scan_req {
	__le16 flags;		/* reserved, set to 0 */
	__le16 rsvd;
} __packed;

enum hosted_band {
	HOSTED_BAND_2G4 = 0,
	HOSTED_BAND_5G = 1,
	HOSTED_BAND_6G = 2,
};

enum hosted_sec {
	HOSTED_SEC_OPEN = 0,
	HOSTED_SEC_WPA2_PSK = 1,
	HOSTED_SEC_WPA3_SAE = 2,
	HOSTED_SEC_OTHER = 3,	/* secured, type not classified */
	HOSTED_SEC_WPA2_WPA3 = 4,	/* WPA2-PSK and WPA3-SAE (transition mode) */
};

struct hosted_scan_result {
	__u8 bssid[6];
	__u8 band;		/* enum hosted_band */
	__u8 channel;
	__s8 rssi;		/* dBm */
	__u8 security;		/* enum hosted_sec */
	__u8 ssid_len;		/* 0..32 */
	__u8 rsvd;
	__u8 ssid[32];
} __packed;

struct hosted_connect_req {
	__u8 ssid_len;		/* 1..32 */
	__u8 ssid[32];
	__u8 bssid[6];		/* all zero: any BSSID */
	__u8 band;		/* enum hosted_band, ignored if channel is 0 */
	__u8 channel;		/* 0: any channel */
	__u8 security;		/* HOSTED_SEC_OPEN, _WPA2_PSK or _WPA3_SAE */
	__u8 key_len;		/* 0 for open, HOSTED_PSK_LEN for WPA2-PSK,
				 * HOSTED_SAE_PW_MIN..MAX for WPA3-SAE
				 */
	__u8 rsvd;
	__u8 key[HOSTED_MAX_KEY_LEN];	/* WPA2-PSK: PMK = PBKDF2(passphrase, SSID),
					 * WPA3-SAE: the password
					 */
} __packed;

/* HOSTED_OP_EVT_CONNECT_RESULT */
struct hosted_connect_result {
	__le16 status;		/* HOSTED_STATUS_OK on success */
	__le16 reason;		/* device specific failure reason, 0 if none */
	__u8 bssid[6];
	__u8 band;
	__u8 channel;
} __packed;

/* HOSTED_OP_EVT_DISCONNECTED */
struct hosted_disconnected {
	__le16 reason;		/* IEEE 802.11 reason code, 0 if unknown */
	__le16 rsvd;
} __packed;

#endif /* HOSTED_PROTO_H_ */
