/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * Data path. The Wi-Fi interface of the device is a plain layer 2 pipe: a raw
 * AF_PACKET socket bound to it with ETH_P_ALL sees every received frame (the
 * stack hands the sockets a copy before the L2 processing), and sending on
 * the same socket puts a complete Ethernet frame on the air. The host owns
 * the IP stack and uses the MAC address of this device.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/arpa/inet.h>
#include <zephyr/posix/unistd.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(hosted_data, LOG_LEVEL_INF);

#include "hosted_proto.h"
#include "hosted_data.h"

#define RX_STACK_SIZE 2048

K_THREAD_STACK_DEFINE(hosted_data_rx_stack, RX_STACK_SIZE);
static struct k_thread hosted_data_rx_thread;

static int sock = -1;
static int sock_ifindex;
static hosted_data_to_host_t to_host;
static atomic_t connected;
static atomic_t n_to_host, n_to_host_err, n_from_host, n_from_host_err;

static void rx_thread(void *p1, void *p2, void *p3)
{
	static uint8_t frame[HOSTED_MAX_DATA_PAYLOAD];

	struct zsock_pollfd pfd = { .fd = sock, .events = ZSOCK_POLLIN };

	while (true) {
		int len;

		/* A blocking recv() holds the lock of the file descriptor while it
		 * waits, which blocks every sendto() on the same socket until the
		 * next frame arrives. poll() releases the lock while it waits.
		 */
		if (zsock_poll(&pfd, 1, -1) < 0) {
			k_msleep(10);
			continue;
		}

		len = recv(sock, frame, sizeof(frame), ZSOCK_MSG_DONTWAIT);
		if (len <= 0) {
			if (len < 0 && errno != EAGAIN) {
				k_msleep(10);
			}
			continue;
		}

		if (!atomic_get(&connected)) {
			continue;
		}

		if (to_host(frame, len)) {
			atomic_inc(&n_to_host_err);
		} else if (atomic_inc(&n_to_host) < 10) {
			LOG_INF("wifi->host frame %d bytes", len);
		}
	}
}

void hosted_data_set_connected(bool on)
{
	atomic_set(&connected, on);
}

int hosted_data_from_host(const uint8_t *frame, size_t len)
{
	/* A packet socket needs a destination for each frame: send() fails with
	 * EDESTADDRREQ. The frame already holds the Ethernet header.
	 */
	struct sockaddr_ll ll = {
		.sll_family = AF_PACKET,
		.sll_ifindex = sock_ifindex,
		.sll_halen = 6,
	};

	if (sock < 0 || !atomic_get(&connected)) {
		return -ENOTCONN;
	}

	if (len < 14) {
		return -EINVAL;
	}

	memcpy(ll.sll_addr, frame, 6);
	ll.sll_protocol = htons((frame[12] << 8) | frame[13]);

	if (sendto(sock, frame, len, 0, (const struct sockaddr *)&ll, sizeof(ll)) < 0) {
		int err = errno;

		if (atomic_inc(&n_from_host_err) < 10) {
			LOG_WRN("host->wifi frame %zu bytes send failed (%d)", len, err);
		}
		return -err;
	}

	if (atomic_inc(&n_from_host) < 10) {
		LOG_INF("host->wifi frame %zu bytes", len);
	}

	return 0;
}

int hosted_data_start(struct net_if *iface, hosted_data_to_host_t cb)
{
	struct sockaddr_ll ll = { 0 };
	int ifindex = net_if_get_by_iface(iface);

	to_host = cb;
	sock_ifindex = ifindex;

	sock = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (sock < 0) {
		LOG_ERR("packet socket failed (%d)", errno);
		return -errno;
	}

	ll.sll_family = AF_PACKET;
	ll.sll_ifindex = ifindex;
	ll.sll_protocol = htons(ETH_P_ALL);

	if (bind(sock, (const struct sockaddr *)&ll, sizeof(ll)) < 0) {
		LOG_ERR("bind failed (%d)", errno);
		close(sock);
		sock = -1;
		return -errno;
	}

	/* Same priority as the Wi-Fi driver threads. A lower priority leaves the received
	 * frames waiting and exhausts the packet pools, a higher one delays the driver
	 * when it completes transmissions.
	 */
	k_thread_create(&hosted_data_rx_thread, hosted_data_rx_stack, K_THREAD_STACK_SIZEOF(hosted_data_rx_stack), rx_thread,
			NULL, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	k_thread_name_set(&hosted_data_rx_thread, "hosted_data_rx");

	LOG_INF("data path on interface %d", ifindex);

	return 0;
}
