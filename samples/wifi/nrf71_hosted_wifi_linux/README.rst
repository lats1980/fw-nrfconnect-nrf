.. _nrf71_hosted_wifi_linux:

nRF71 hosted Wi-Fi: Linux driver
################################

Linux cfg80211 FullMAC driver for the device firmware in
``samples/wifi/nrf71_hosted_wifi``. The device runs the Wi-Fi driver and the
supplicant, Linux only sends high level commands. Scan, connect to open,
WPA2-PSK and WPA3-SAE networks and the data path are implemented.

Layout
******

``nrf71_hosted.ko``
   Transport independent core: cfg80211 wiphy, netdev, command/response
   handling and event processing (``nrf71_hosted_core.c``).

``nrf71_hosted_usb.ko``
   USB bus driver (``nrf71_hosted_usb.c``). It binds only the vendor specific
   interface, the Bluetooth HCI interfaces of the same device stay
   with ``btusb``. A SPI or SDIO bus module only has to implement
   ``struct nrf71h_bus_ops`` in ``nrf71_hosted.h`` and call ``nrf71h_rx()``.

The message format is ``../nrf71_hosted_wifi/include/hosted_proto.h``, shared
with the firmware.

Build and load
**************

.. code-block:: console

   make
   sudo insmod nrf71_hosted.ko
   sudo insmod nrf71_hosted_usb.ko

The kernel headers must match the running kernel. If the kernel was built with
a newer compiler than the one installed, install it (for example ``gcc-12`` on
Ubuntu 22.04) or the build fails.

Scan
****

.. code-block:: console

   iw dev
   sudo iw dev wlan0 scan

The interface name is ``wlan%d``. Bring it up first if needed with
``sudo ip link set wlan0 up``.

Bluetooth
*********

The firmware exposes the Bluetooth controller as a native USB Bluetooth HCI
function, so the in-tree ``btusb`` driver binds it without any extra step:

.. code-block:: console

   bluetoothctl list

Limitations
***********

* Open, WPA2-PSK and WPA3-SAE (CCMP) only. For WPA3-SAE the driver reports
  ``NL80211_EXT_FEATURE_SAE_OFFLOAD`` and passes the password to the device.
  wpa_supplicant 2.11 or newer is required for this.
  For WPA2-PSK it reports ``NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK``, so
  wpa_supplicant passes the PMK and the device performs the handshake. Other
  security is rejected with ``-EOPNOTSUPP``.
* The scan results carry a synthesized RSN element (CCMP and PSK or SAE) built
  from the security type the device reports, not the real one of the access point.
  The device reports WPA3-SAE for WPA2/WPA3 transition mode access points too, so
  SAE implies that PSK is offered as well. A WPA3-only access point therefore
  fails when connecting with PSK instead of being hidden.
* Frames are sent one bulk transfer at a time from a worker, there is no
  aggregation yet.
* Every scan request is passed on to the device, also while connected. The device
  leaves the channel for several seconds during a scan and the throughput drops.
  NetworkManager requests scans in the background, a standalone wpa_supplicant
  does not. Set the interface to unmanaged for throughput measurements.
