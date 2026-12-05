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
bool     dap_connected(void);           /* between DAP_Connect and DAP_Disconnect */

/* a DAP_TransferBlock write executed while its request is still arriving:
 * begin once the 5 byte header is in (false: not such a request), run
 * whenever more has come, end with the whole request for the response */
/* length of the request starting at req, from its first have bytes:
 * DAP_LEN_MORE when more bytes are needed to tell, DAP_LEN_UNKNOWN for a
 * command whose length is not known (it may exceed have) */
#define DAP_LEN_MORE        0u
#define DAP_LEN_UNKNOWN     0xFFFFFFFFu
uint32_t dap_request_len(const uint8_t *req, uint32_t have);

bool     dap_block_write_begin(const uint8_t *req, uint32_t have);
void     dap_block_write_run(const uint8_t *req, uint32_t have);
uint32_t dap_block_write_end(const uint8_t *req, uint32_t req_len, uint8_t *resp);

#endif
