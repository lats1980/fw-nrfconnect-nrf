.. _nrf71_hosted_wifi:

nRF71 hosted Wi-Fi (USB FullMAC adapter)
########################################

.. contents::
   :local:
   :depth: 2

The nRF7120 acts as a USB Wi-Fi adapter for a Linux host. The Wi-Fi driver and
the supplicant stay on the device (FullMAC), the host sends commands and
receives events over a small protocol. The Bluetooth controller is exposed to
the host at the same time through the native USB Bluetooth class.

Implemented: **Wi-Fi scan**, **connect to open networks** and the data path (802.3
frames in both directions). Secured networks are rejected with
``HOSTED_STATUS_NOTSUP``.

Architecture
************

.. code-block:: none

   Linux                       USB composite device (nRF7120)
   -----                       ------------------------------
   cfg80211 FullMAC driver <-> vendor class (bulk IN/OUT) <-> hosted_bridge <-> net_mgmt Wi-Fi
   (nrf71_hosted_wifi_linux)                                  (hosted_bridge.c)
   btusb / BlueZ           <-> USB BT HCI class (USBD_BT_HCI) <-> Bluetooth controller

* ``include/hosted_proto.h``: message format shared with the Linux driver.
* ``src/hosted_transport.h``: transport interface. ``hosted_usb.c`` implements
  it with a vendor class. ``hosted_qspi.c`` is an empty placeholder selected
  with :kconfig:option:`CONFIG_HOSTED_TRANSPORT_QSPI`.
* ``src/hosted_bridge.c``: executes host commands with ``net_mgmt()`` and
  forwards scan results and the connection events.
* ``src/hosted_data.c``: data path. A raw ``AF_PACKET`` socket with ``ETH_P_ALL``
  bound to the Wi-Fi interface delivers every received frame, and ``send()`` on
  it transmits a complete Ethernet frame. The device has no IP stack of its own
  (``CONFIG_NET_IPV4=n``, ``CONFIG_NET_IPV6=n``): the host owns the IP stack and
  uses the MAC address of the device.
* Bluetooth: the Zephyr ``USBD_BT_HCI`` class (wireless controller class,
  interrupt, bulk IN and bulk OUT). It is bound by the Linux ``btusb`` driver.

Building
********

.. code-block:: console

   west build -b nrf7120dk/nrf7120/cpuapp nrf/samples/wifi/nrf71_hosted_wifi

Testing
*******

#. Flash the board and connect the USB port to the Linux host.
#. Build and load the driver from ``samples/wifi/nrf71_hosted_wifi_linux``.
#. ``sudo iw dev wlan0 scan`` lists the access points found by the device.
#. Connect to an **open** access point and get an address from it::

      sudo iw dev wlan0 connect <ssid>
      sudo dhclient -v wlan0
      ping -I wlan0 <gateway>
#. Bluetooth: ``btusb`` binds automatically, check with ``hciconfig`` or ``bluetoothctl list``.

Status
******

Scan and Bluetooth were tested on hardware. Connect and the data path are
compiled only.
