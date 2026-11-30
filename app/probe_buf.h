/*
 * One buffer for the bulk data of the probe mode that runs (the mode is
 * fixed for one boot): ST-Link memory data, or the CMSIS-DAP request
 * queue and response.
 * SPDX-License-Identifier: MIT
 */
#ifndef PROBE_BUF_H
#define PROBE_BUF_H

#include <stdint.h>
#include "stlink.h"

#define PROBE_BUF_SIZE  (STLINK_DATA_MAX + 16u)

extern uint8_t probe_buf[PROBE_BUF_SIZE];

#endif
