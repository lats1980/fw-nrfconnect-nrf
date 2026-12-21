#
# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(nrf71_hosted_wifi)

target_include_directories(app PRIVATE include src)

target_sources(app PRIVATE
  src/main.c
  src/hosted_bridge.c
  src/hosted_data.c
)

target_sources_ifdef(CONFIG_HOSTED_TRANSPORT_USB app PRIVATE src/hosted_usb.c)
target_sources_ifdef(CONFIG_HOSTED_TRANSPORT_QSPI app PRIVATE src/hosted_qspi.c)

# USB device setup shared by the Wi-Fi samples. Needed when USB carries the
# Wi-Fi transport and/or the Bluetooth HCI function.
target_include_directories_ifdef(CONFIG_SAMPLE_WIFI_USBD
  app PRIVATE ${ZEPHYR_NRF_MODULE_DIR}/samples/wifi/common/src
)
target_sources_ifdef(CONFIG_SAMPLE_WIFI_USBD
  app PRIVATE ${ZEPHYR_NRF_MODULE_DIR}/samples/wifi/common/src/wifi_sample_usbd.c
)
