/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * USB transport: a vendor specific function with one bulk IN and one bulk OUT
 * endpoint. A protocol message may span several USB packets on OUT; the
 * hosted_hdr length field is used to find the end of a message. On IN each
 * message is one transfer terminated by a short packet or a ZLP.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/net_buf.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(hosted_usb, LOG_LEVEL_INF);

#include "hosted_proto.h"
#include "hosted_transport.h"

/* The stack may remap these addresses, always read them from the descriptor */
#define HOSTED_EP_IN		0x81
#define HOSTED_EP_OUT		0x01
#define HOSTED_FS_MPS		64
#define HOSTED_HS_MPS		512

#define HOSTED_MSG_MAX		(sizeof(struct hosted_hdr) + HOSTED_MAX_DATA_PAYLOAD)
#define HOSTED_STATE_ENABLED	0
#define HOSTED_STATE_RX_PAUSED	1

UDC_BUF_POOL_DEFINE(hosted_out_pool, CONFIG_HOSTED_USB_OUT_BUF_COUNT,
		    USBD_MAX_BULK_MPS, sizeof(struct udc_buf_info), NULL);
UDC_BUF_POOL_DEFINE(hosted_in_pool, CONFIG_HOSTED_USB_IN_BUF_COUNT,
		    ROUND_UP(HOSTED_MSG_MAX, HOSTED_HS_MPS),
		    sizeof(struct udc_buf_info), NULL);

struct hosted_usb_desc {
	struct usb_if_descriptor if0;
	struct usb_ep_descriptor if0_in_ep;
	struct usb_ep_descriptor if0_out_ep;
	struct usb_ep_descriptor if0_hs_in_ep;
	struct usb_ep_descriptor if0_hs_out_ep;
	struct usb_desc_header nil_desc;
};

struct hosted_usb_data {
	struct hosted_usb_desc *const desc;
	const struct usb_desc_header *const *const fs_desc;
	const struct usb_desc_header *const *const hs_desc;
	atomic_t state;
	uint8_t rx_msg[HOSTED_MSG_MAX];
	size_t rx_have;
};

static hosted_rx_cb_t hosted_rx_cb;
static struct usbd_class_data *hosted_c_data;

/* No vendor requests are used */
static const struct usbd_cctx_vendor_req hosted_vregs = USBD_VENDOR_REQ(0x00);

static bool hosted_is_hs(struct usbd_class_data *const c_data)
{
	return USBD_SUPPORTS_HIGH_SPEED &&
	       usbd_bus_speed(usbd_class_get_ctx(c_data)) == USBD_SPEED_HS;
}

static uint8_t hosted_ep_in(struct usbd_class_data *const c_data)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);

	return hosted_is_hs(c_data) ? data->desc->if0_hs_in_ep.bEndpointAddress
				    : data->desc->if0_in_ep.bEndpointAddress;
}

static uint8_t hosted_ep_out(struct usbd_class_data *const c_data)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);

	return hosted_is_hs(c_data) ? data->desc->if0_hs_out_ep.bEndpointAddress
				    : data->desc->if0_out_ep.bEndpointAddress;
}

static size_t hosted_mps(struct usbd_class_data *const c_data)
{
	return hosted_is_hs(c_data) ? HOSTED_HS_MPS : HOSTED_FS_MPS;
}

static int hosted_out_start(struct usbd_class_data *const c_data)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);

	if (!atomic_test_bit(&data->state, HOSTED_STATE_ENABLED)) {
		return -EPERM;
	}

	/* Without queued OUT buffers the controller answers NAK, the host waits */
	if (atomic_test_bit(&data->state, HOSTED_STATE_RX_PAUSED)) {
		return 0;
	}

	while (true) {
		struct net_buf *buf = net_buf_alloc(&hosted_out_pool, K_NO_WAIT);
		struct udc_buf_info *bi;
		int err;

		if (buf == NULL) {
			return 0;
		}

		bi = udc_get_buf_info(buf);
		bi->ep = hosted_ep_out(c_data);
		buf->size = MIN(hosted_mps(c_data), buf->size);

		err = usbd_ep_enqueue(c_data, buf);
		if (err) {
			LOG_ERR("OUT enqueue failed (%d)", err);
			net_buf_unref(buf);
			return err;
		}
	}
}

/* Collect OUT packets until the length announced in the header is reached */
static void hosted_rx_chunk(struct usbd_class_data *const c_data,
			    const uint8_t *chunk, size_t n)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);
	const struct hosted_hdr *hdr = (const struct hosted_hdr *)data->rx_msg;
	size_t total;

	if (data->rx_have + n > sizeof(data->rx_msg)) {
		LOG_ERR("OUT message too long, dropped");
		data->rx_have = 0;
		return;
	}

	memcpy(&data->rx_msg[data->rx_have], chunk, n);
	data->rx_have += n;

	if (data->rx_have < sizeof(*hdr)) {
		return;
	}

	total = sizeof(*hdr) + sys_le16_to_cpu(hdr->len);
	if (total > sizeof(data->rx_msg)) {
		LOG_ERR("OUT message len %zu too long, dropped", total);
		data->rx_have = 0;
		return;
	}

	if (data->rx_have >= total) {
		if (hosted_rx_cb) {
			hosted_rx_cb(data->rx_msg, total);
		}
		data->rx_have = 0;
	} else if (n < hosted_mps(c_data)) {
		LOG_ERR("OUT message truncated (%zu of %zu), dropped",
			data->rx_have, total);
		data->rx_have = 0;
	}
}

static int hosted_request(struct usbd_class_data *const c_data,
			  struct net_buf *buf, int err)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct udc_buf_info *bi = udc_get_buf_info(buf);

	if (err && err != -ECONNABORTED) {
		LOG_ERR("ep 0x%02x transfer failed (%d)", bi->ep, err);
	}

	if (USB_EP_DIR_IS_OUT(bi->ep)) {
		if (!err) {
			hosted_rx_chunk(c_data, buf->data, buf->len);
		}
		net_buf_unref(buf);

		return hosted_out_start(c_data);
	}

	return usbd_ep_buf_free(uds_ctx, buf);
}

static void hosted_update(struct usbd_class_data *const c_data,
			  uint8_t iface, uint8_t alternate)
{
	LOG_DBG("interface %u alternate %u", iface, alternate);
}

static void hosted_enable(struct usbd_class_data *const c_data)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);

	data->rx_have = 0;
	atomic_clear_bit(&data->state, HOSTED_STATE_RX_PAUSED);
	atomic_set_bit(&data->state, HOSTED_STATE_ENABLED);
	LOG_INF("Configuration enabled");

	if (hosted_out_start(c_data)) {
		LOG_ERR("Failed to start OUT transfers");
	}
}

static void hosted_disable(struct usbd_class_data *const c_data)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);

	atomic_clear_bit(&data->state, HOSTED_STATE_ENABLED);
	LOG_INF("Configuration disabled");
}

static const void *hosted_get_desc(struct usbd_class_data *const c_data,
				   const enum usbd_speed speed)
{
	struct hosted_usb_data *data = usbd_class_get_private(c_data);

	if (USBD_SUPPORTS_HIGH_SPEED && speed == USBD_SPEED_HS) {
		return data->hs_desc;
	}

	return data->fs_desc;
}

static int hosted_class_init(struct usbd_class_data *const c_data)
{
	hosted_c_data = c_data;

	return 0;
}

static const struct usbd_class_api hosted_api = {
	.request = hosted_request,
	.update = hosted_update,
	.enable = hosted_enable,
	.disable = hosted_disable,
	.get_desc = hosted_get_desc,
	.init = hosted_class_init,
};

#define HOSTED_EP_DESC(addr, mps)						\
	{									\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = addr,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(mps),				\
		.bInterval = 0,							\
	}

static struct hosted_usb_desc hosted_desc_0 = {
	.if0 = {
		.bLength = sizeof(struct usb_if_descriptor),
		.bDescriptorType = USB_DESC_INTERFACE,
		.bInterfaceNumber = 0,
		.bAlternateSetting = 0,
		.bNumEndpoints = 2,
		.bInterfaceClass = USB_BCC_VENDOR,
		.bInterfaceSubClass = 0,
		.bInterfaceProtocol = 0,
		.iInterface = 0,
	},
	.if0_in_ep = HOSTED_EP_DESC(HOSTED_EP_IN, HOSTED_FS_MPS),
	.if0_out_ep = HOSTED_EP_DESC(HOSTED_EP_OUT, HOSTED_FS_MPS),
	.if0_hs_in_ep = HOSTED_EP_DESC(HOSTED_EP_IN, HOSTED_HS_MPS),
	.if0_hs_out_ep = HOSTED_EP_DESC(HOSTED_EP_OUT, HOSTED_HS_MPS),
	.nil_desc = {
		.bLength = 0,
		.bDescriptorType = 0,
	},
};

static const struct usb_desc_header *const hosted_fs_desc_0[] = {
	(struct usb_desc_header *)&hosted_desc_0.if0,
	(struct usb_desc_header *)&hosted_desc_0.if0_in_ep,
	(struct usb_desc_header *)&hosted_desc_0.if0_out_ep,
	(struct usb_desc_header *)&hosted_desc_0.nil_desc,
};

static const __maybe_unused struct usb_desc_header *const hosted_hs_desc_0[] = {
	(struct usb_desc_header *)&hosted_desc_0.if0,
	(struct usb_desc_header *)&hosted_desc_0.if0_hs_in_ep,
	(struct usb_desc_header *)&hosted_desc_0.if0_hs_out_ep,
	(struct usb_desc_header *)&hosted_desc_0.nil_desc,
};

static struct hosted_usb_data hosted_data_0 = {
	.desc = &hosted_desc_0,
	.fs_desc = hosted_fs_desc_0,
	.hs_desc = COND_CODE_1(USBD_SUPPORTS_HIGH_SPEED, (hosted_hs_desc_0), (NULL)),
};

USBD_DEFINE_CLASS(hosted_wifi_0, &hosted_api, &hosted_data_0, &hosted_vregs);

static int hosted_usb_init(hosted_rx_cb_t rx_cb)
{
	hosted_rx_cb = rx_cb;

	return 0;
}

static int hosted_usb_send(const uint8_t *msg, size_t len)
{
	struct hosted_usb_data *data = &hosted_data_0;
	struct udc_buf_info *bi;
	struct net_buf *buf;
	int err;

	if (hosted_c_data == NULL ||
	    !atomic_test_bit(&data->state, HOSTED_STATE_ENABLED)) {
		return -ENOTCONN;
	}

	buf = net_buf_alloc(&hosted_in_pool, K_MSEC(100));
	if (buf == NULL) {
		return -ENOMEM;
	}

	if (len > net_buf_tailroom(buf)) {
		net_buf_unref(buf);
		return -EMSGSIZE;
	}

	bi = udc_get_buf_info(buf);
	bi->ep = hosted_ep_in(hosted_c_data);
	net_buf_add_mem(buf, msg, len);
	udc_ep_buf_set_zlp(buf);

	err = usbd_ep_enqueue(hosted_c_data, buf);
	if (err) {
		LOG_ERR("IN enqueue failed (%d)", err);
		net_buf_unref(buf);
	}

	return err;
}

static void hosted_usb_rx_pause(bool pause)
{
	struct hosted_usb_data *data = &hosted_data_0;

	if (pause) {
		atomic_set_bit(&data->state, HOSTED_STATE_RX_PAUSED);
		return;
	}

	if (atomic_test_and_clear_bit(&data->state, HOSTED_STATE_RX_PAUSED) &&
	    hosted_c_data != NULL) {
		(void)hosted_out_start(hosted_c_data);
	}
}

const struct hosted_transport hosted_transport_usb = {
	.name = "usb",
	.init = hosted_usb_init,
	.send = hosted_usb_send,
	.rx_pause = hosted_usb_rx_pause,
};
