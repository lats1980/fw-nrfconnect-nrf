/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * Interface between the transport independent core (cfg80211 FullMAC) and a
 * bus module (USB today, SPI/SDIO later).
 */

#ifndef NRF71_HOSTED_H
#define NRF71_HOSTED_H

#include <linux/device.h>
#include <linux/types.h>

#include "hosted_proto.h"

struct nrf71h;

struct nrf71h_bus_ops {
	/* Send one complete protocol message. Process context, may sleep. */
	int (*tx)(void *bus_priv, const void *msg, size_t len);
};

struct nrf71h *nrf71h_alloc(struct device *dev, const struct nrf71h_bus_ops *ops,
			    void *bus_priv);
/* Talks to the device (HELLO) and registers the wiphy and the netdev. The bus
 * must already deliver received messages with nrf71h_rx().
 */
int nrf71h_register(struct nrf71h *h);
void nrf71h_unregister(struct nrf71h *h);
void nrf71h_free(struct nrf71h *h);

/* A complete message was received from the device. Any context. */
void nrf71h_rx(struct nrf71h *h, const void *msg, size_t len);

#endif /* NRF71_HOSTED_H */
