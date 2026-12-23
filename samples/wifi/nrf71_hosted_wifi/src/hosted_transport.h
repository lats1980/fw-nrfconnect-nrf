/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/*
 * Host transport interface. A transport moves whole protocol messages
 * (struct hosted_hdr + payload) between the host and the bridge. USB is the
 * only implemented transport; QSPI or SDIO can be added by providing another
 * struct hosted_transport and selecting it in Kconfig.
 */

#ifndef HOSTED_TRANSPORT_H_
#define HOSTED_TRANSPORT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Called by the transport for each complete message received from the host.
 * May run in the transport's own thread: it must not block.
 */
typedef void (*hosted_rx_cb_t)(const uint8_t *msg, size_t len);

struct hosted_transport {
	const char *name;
	int (*init)(hosted_rx_cb_t rx_cb);
	/* Send one complete message to the host. May block briefly. */
	int (*send)(const uint8_t *msg, size_t len);
	/* Optional flow control. While paused, the transport stops accepting
	 * messages from the host, so that the host waits instead of the bridge
	 * dropping frames. Called from any thread, must be idempotent.
	 */
	void (*rx_pause)(bool pause);
};

extern const struct hosted_transport hosted_transport_usb;
extern const struct hosted_transport hosted_transport_qspi;

#endif /* HOSTED_TRANSPORT_H_ */
