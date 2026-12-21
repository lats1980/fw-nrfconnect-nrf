// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * USB bus module for the nRF71 hosted Wi-Fi device: binds the vendor specific
 * interface with one bulk IN and one bulk OUT endpoint.
 */

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/usb.h>

#include "nrf71_hosted.h"

#define NRF71H_USB_VID		0x1915
#define NRF71H_USB_PID		0x54b0
#define NRF71H_RX_URBS		4
#define NRF71H_TX_TIMEOUT_MS	1000

struct nrf71h_usb {
	struct usb_device *udev;
	struct nrf71h *h;
	struct mutex tx_lock;	/* messages must not interleave on the bulk pipe */
	u8 in_ep;
	u8 out_ep;
	struct usb_anchor rx_anchor;
	struct urb *rx_urb[NRF71H_RX_URBS];
};

static int nrf71h_usb_tx(void *bus_priv, const void *msg, size_t len)
{
	struct nrf71h_usb *u = bus_priv;
	int actual = 0;
	int err;

	/* msg is kmalloc'ed by the core and therefore valid for DMA */
	mutex_lock(&u->tx_lock);
	err = usb_bulk_msg(u->udev, usb_sndbulkpipe(u->udev, u->out_ep), (void *)msg, len,
			   &actual, NRF71H_TX_TIMEOUT_MS);
	mutex_unlock(&u->tx_lock);
	if (err)
		dev_warn_ratelimited(&u->udev->dev, "bulk out failed (%d), %zu bytes, sent %d\n",
				     err, len, actual);
	else if (actual != len)
		err = -EIO;

	return err;
}

static const struct nrf71h_bus_ops nrf71h_usb_ops = {
	.tx = nrf71h_usb_tx,
};

static void nrf71h_usb_rx_complete(struct urb *urb)
{
	struct nrf71h_usb *u = urb->context;
	int err;

	switch (urb->status) {
	case 0:
		nrf71h_rx(u->h, urb->transfer_buffer, urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
	case -ENODEV:
		return;
	default:
		dev_dbg(&u->udev->dev, "rx urb status %d\n", urb->status);
		break;
	}

	usb_anchor_urb(urb, &u->rx_anchor);
	err = usb_submit_urb(urb, GFP_ATOMIC);
	if (err) {
		usb_unanchor_urb(urb);
		/* these are expected while the device is going away */
		if (err != -ENODEV && err != -ESHUTDOWN && err != -EPERM)
			dev_err(&u->udev->dev, "rx urb resubmit failed (%d)\n", err);
	}
}

static void nrf71h_usb_free_urbs(struct nrf71h_usb *u)
{
	int i;

	usb_kill_anchored_urbs(&u->rx_anchor);
	for (i = 0; i < NRF71H_RX_URBS; i++) {
		if (!u->rx_urb[i])
			continue;
		kfree(u->rx_urb[i]->transfer_buffer);
		usb_free_urb(u->rx_urb[i]);
		u->rx_urb[i] = NULL;
	}
}

static int nrf71h_usb_start_rx(struct nrf71h_usb *u)
{
	int i, err;

	for (i = 0; i < NRF71H_RX_URBS; i++) {
		struct urb *urb = usb_alloc_urb(0, GFP_KERNEL);
		void *buf = kmalloc(HOSTED_MAX_MSG, GFP_KERNEL);

		if (!urb || !buf) {
			usb_free_urb(urb);
			kfree(buf);
			return -ENOMEM;
		}

		usb_fill_bulk_urb(urb, u->udev, usb_rcvbulkpipe(u->udev, u->in_ep), buf,
				  HOSTED_MAX_MSG, nrf71h_usb_rx_complete, u);
		u->rx_urb[i] = urb;

		usb_anchor_urb(urb, &u->rx_anchor);
		err = usb_submit_urb(urb, GFP_KERNEL);
		if (err) {
			usb_unanchor_urb(urb);
			return err;
		}
	}

	return 0;
}

static int nrf71h_usb_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_endpoint_descriptor *ep_in, *ep_out;
	struct nrf71h_usb *u;
	int err;

	err = usb_find_common_endpoints(intf->cur_altsetting, &ep_in, &ep_out, NULL, NULL);
	if (err)
		return -ENODEV;

	u = kzalloc(sizeof(*u), GFP_KERNEL);
	if (!u)
		return -ENOMEM;

	u->udev = usb_get_dev(interface_to_usbdev(intf));
	u->in_ep = usb_endpoint_num(ep_in);
	u->out_ep = usb_endpoint_num(ep_out);
	init_usb_anchor(&u->rx_anchor);
	mutex_init(&u->tx_lock);

	u->h = nrf71h_alloc(&intf->dev, &nrf71h_usb_ops, u);
	if (!u->h) {
		err = -ENOMEM;
		goto err_put;
	}

	err = nrf71h_usb_start_rx(u);
	if (err)
		goto err_urbs;

	err = nrf71h_register(u->h);
	if (err)
		goto err_urbs;

	usb_set_intfdata(intf, u);

	return 0;

err_urbs:
	nrf71h_usb_free_urbs(u);
	nrf71h_free(u->h);
err_put:
	usb_put_dev(u->udev);
	kfree(u);
	return err;
}

static void nrf71h_usb_disconnect(struct usb_interface *intf)
{
	struct nrf71h_usb *u = usb_get_intfdata(intf);

	if (!u)
		return;

	usb_set_intfdata(intf, NULL);
	nrf71h_unregister(u->h);
	nrf71h_usb_free_urbs(u);
	nrf71h_free(u->h);
	usb_put_dev(u->udev);
	kfree(u);
}

/* Match only the vendor specific interface, the Bluetooth HCI interfaces of
 * the same device belong to the btusb driver.
 */
static const struct usb_device_id nrf71h_usb_ids[] = {
	{ USB_DEVICE_AND_INTERFACE_INFO(NRF71H_USB_VID, NRF71H_USB_PID,
					USB_CLASS_VENDOR_SPEC, 0, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, nrf71h_usb_ids);

static struct usb_driver nrf71h_usb_driver = {
	.name = "nrf71_hosted_usb",
	.id_table = nrf71h_usb_ids,
	.probe = nrf71h_usb_probe,
	.disconnect = nrf71h_usb_disconnect,
};
module_usb_driver(nrf71h_usb_driver);

MODULE_DESCRIPTION("nRF71 hosted Wi-Fi USB bus driver");
MODULE_LICENSE("GPL");
