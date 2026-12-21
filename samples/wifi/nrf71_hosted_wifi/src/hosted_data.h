/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#ifndef HOSTED_DATA_H_
#define HOSTED_DATA_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_if.h>

/* Called for each 802.3 frame received from the Wi-Fi network */
typedef int (*hosted_data_to_host_t)(const uint8_t *frame, size_t len);

/* Open a raw packet socket on the Wi-Fi interface and start forwarding the
 * frames it receives to the host. Frames are only forwarded while the device
 * is connected, see hosted_data_set_connected().
 */
int hosted_data_start(struct net_if *iface, hosted_data_to_host_t to_host);

void hosted_data_set_connected(bool connected);

/* Transmit an 802.3 frame received from the host on the Wi-Fi network */
int hosted_data_from_host(const uint8_t *frame, size_t len);

#endif /* HOSTED_DATA_H_ */
