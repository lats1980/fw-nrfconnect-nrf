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

Implemented: **Wi-Fi scan**, **connect to open, WPA2-PSK and WPA3-SAE networks** and
the data path (802.3 frames in both directions). For WPA2-PSK the host derives
the PMK (passphrase and SSID, done by wpa_supplicant) and sends it with the
connect request, the supplicant on the device runs the 4-way handshake. For
WPA3-SAE the host sends the password (SAE offload) and the supplicant on the
device runs the SAE exchange, management frame protection is required. Other
security types are rejected with ``HOSTED_STATUS_NOTSUP``.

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
#. Connect to a **WPA2-PSK** access point with NetworkManager::

      nmcli device wifi connect <ssid> password <passphrase> ifname wlan0

   or with a standalone wpa_supplicant, after ``nmcli device set wlan0 managed no``::

      wpa_passphrase <ssid> <passphrase> | sed '/#psk/d' > /tmp/nrf71.conf
      sudo wpa_supplicant -Dnl80211 -iwlan0 -c/tmp/nrf71.conf -B
      sudo dhclient -v wlan0
#. Connect to a **WPA3-SAE** access point. This needs **wpa_supplicant 2.11 or
   newer**, older versions (2.10 is what Ubuntu 22.04, 24.04 and 25.04 ship) do
   not support SAE offload and never select the network. Build it from source
   and run it standalone, the interface must not be managed by NetworkManager::

      nmcli device set wlan0 managed no
      printf 'network={\n ssid="<ssid>"\n key_mgmt=SAE\n sae_password="<password>"\n ieee80211w=2\n}\n' > sae.conf
      sudo ./wpa_supplicant -Dnl80211 -iwlan0 -c sae.conf
      sudo dhclient -v wlan0
#. Bluetooth: ``btusb`` binds automatically, check with ``hciconfig`` or ``bluetoothctl list``.

Status
******

WPA3-SAE was tested with wpa_supplicant 2.11 on the 2.4 GHz band and on the
5 GHz band (channel 36) of a transition mode access point, the connection
completes in well under a second. Connection attempts failed or took several
seconds while the access point used automatic 5 GHz channel selection and while
another wpa_supplicant or NetworkManager scanned on the same interface. Use a
fixed channel and run a single wpa_supplicant on the interface.

Scan, Bluetooth, connect to open and WPA2-PSK networks (WPA2/WPA3 transition
mode access point), DHCP and ping were tested on hardware, with NetworkManager
and with a standalone wpa_supplicant.

Throughput measured with iperf3 over the 5 GHz band of a WPA2/WPA3 transition
mode access point, wpa_supplicant 2.11 running standalone, TCP and UDP with the
traffic generator on the wired side of the access point:

* TCP download about 50 Mbit/s, TCP upload about 37 Mbit/s.
* UDP download 64 Mbit/s with 3 to 7% loss, UDP upload 45 Mbit/s with less than
  1% loss. The loss in the download direction happens on the air, the device
  forwards every frame it receives.

The shell sample reaches about 50 Mbit/s with the same Wi-Fi driver settings,
which the ``prj.conf`` of this sample follows. The host sends the frames to the
device over a USB bulk endpoint, one frame per transfer. When the queue of the
device is nearly full it stops queueing OUT transfers, the host then waits and
the traffic is slowed down instead of frames being dropped.

Known issues:

* The device may stop answering on USB and restart after streaming video for a
  while, the cause has not been found yet.
* A scan request from the host while connected takes the device off the channel
  for several seconds and the throughput drops during that time. NetworkManager
  scans in the background, a standalone wpa_supplicant does not.
