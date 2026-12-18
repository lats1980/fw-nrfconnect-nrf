/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#ifndef HOSTED_BRIDGE_H_
#define HOSTED_BRIDGE_H_

#include "hosted_transport.h"

/* Register the Wi-Fi event handlers, initialise the transport and start the
 * thread that serves host commands.
 */
int hosted_bridge_start(const struct hosted_transport *t);

#endif /* HOSTED_BRIDGE_H_ */
