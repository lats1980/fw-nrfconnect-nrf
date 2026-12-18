/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

/* QSPI transport placeholder. Not implemented. */

#include <errno.h>

#include "hosted_transport.h"

static int hosted_qspi_init(hosted_rx_cb_t rx_cb)
{
	ARG_UNUSED(rx_cb);

	return -ENOTSUP;
}

static int hosted_qspi_send(const uint8_t *msg, size_t len)
{
	ARG_UNUSED(msg);
	ARG_UNUSED(len);

	return -ENOTSUP;
}

const struct hosted_transport hosted_transport_qspi = {
	.name = "qspi",
	.init = hosted_qspi_init,
	.send = hosted_qspi_send,
};
