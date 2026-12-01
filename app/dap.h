/*
 * CMSIS-DAP command processor (transport independent), SWD only.
 * Written from the published CMSIS-DAP protocol description.
 * SPDX-License-Identifier: MIT
 */
#ifndef DAP_H
#define DAP_H

#include <stdbool.h>
#include <stdint.h>

/* DAP packets larger than the 64 byte USB packets: one DAP_TransferBlock
 * then carries up to (DAP_PACKET_SIZE - 5) / 4 words instead of 15. The
 * request queue and the response live in the shared probe buffer. */
#ifndef DAP_PACKET_SIZE
#define DAP_PACKET_SIZE     1024u
#endif
#define DAP_PACKET_COUNT    4u

void     dap_init(void);
/* executes one request packet, returns the response length */
uint32_t dap_execute(const uint8_t *req, uint32_t req_len, uint8_t *resp);

/* a DAP_TransferBlock write executed while its request is still arriving:
 * begin once the 5 byte header is in (false: not such a request), run
 * whenever more has come, end with the whole request for the response */
bool     dap_block_write_begin(const uint8_t *req, uint32_t have);
void     dap_block_write_run(const uint8_t *req, uint32_t have);
uint32_t dap_block_write_end(const uint8_t *req, uint32_t req_len, uint8_t *resp);

#endif
