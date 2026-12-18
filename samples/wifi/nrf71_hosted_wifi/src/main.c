/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * nRF71 hosted Wi-Fi: presents the Wi-Fi sub-system of the nRF7120 to a host
 * (Linux cfg80211 FullMAC driver) over a replaceable transport and exposes the
 * Bluetooth controller as a native USB Bluetooth HCI function.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_mgmt.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(hosted_main, LOG_LEVEL_INF);

#include "hosted_bridge.h"
#include "hosted_transport.h"

#if defined(CONFIG_SAMPLE_WIFI_USBD)
int wifi_usbd_init(void);
#endif

#define WIFI_NODE DT_CHOSEN(zephyr_wifi)
static const uint8_t wifi_mac_addr[6] = DT_PROP_OR(WIFI_NODE, local_mac_address, {0});

/* Use the MAC from DTS if the OTP of the device is not programmed */
static int wifi_mac_setup(struct net_if *iface)
{
	struct net_linkaddr *la = net_if_get_link_addr(iface);
	struct ethernet_req_params params;
	int ret;

	if (la && la->len == sizeof(wifi_mac_addr) &&
	    net_eth_is_addr_valid((struct net_eth_addr *)la->addr)) {
		return 0;
	}

	if (!net_eth_is_addr_valid((struct net_eth_addr *)wifi_mac_addr)) {
		LOG_ERR("No valid MAC: OTP not programmed, no local-mac-address in DTS");
		return -EINVAL;
	}

	if (net_if_is_admin_up(iface)) {
		ret = net_if_down(iface);
		if (ret < 0 && ret != -EALREADY) {
			return ret;
		}
	}

	memcpy(params.mac_address.addr, wifi_mac_addr, sizeof(wifi_mac_addr));
	net_mgmt(NET_REQUEST_ETHERNET_SET_MAC_ADDRESS, iface, &params, sizeof(params));

	ret = net_if_up(iface);
	if (ret < 0 && ret != -EALREADY) {
		return ret;
	}

	LOG_INF("Using MAC from DTS");

	return 0;
}

int main(void)
{
	struct net_if *iface = net_if_get_first_wifi();
	const struct hosted_transport *transport = NULL;
	int err;

	LOG_INF("nRF71 hosted Wi-Fi on %s", CONFIG_BOARD);

	if (iface == NULL) {
		LOG_ERR("No Wi-Fi interface");
		return -ENODEV;
	}

	/* Give the Wi-Fi driver time to bring the interface up */
	k_sleep(K_SECONDS(1));

	err = wifi_mac_setup(iface);
	if (err) {
		return err;
	}

	if (IS_ENABLED(CONFIG_HOSTED_TRANSPORT_USB)) {
		transport = &hosted_transport_usb;
	} else if (IS_ENABLED(CONFIG_HOSTED_TRANSPORT_QSPI)) {
		transport = &hosted_transport_qspi;
	}

	err = hosted_bridge_start(transport);
	if (err) {
		return err;
	}

#if defined(CONFIG_SAMPLE_WIFI_USBD)
	/* Registers every USB function built in: Wi-Fi vendor class and BT HCI */
	err = wifi_usbd_init();
	if (err) {
		LOG_ERR("USB init failed (%d)", err);
		return err;
	}
#endif

	return 0;
}
