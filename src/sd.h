#ifndef SD_H
#define SD_H
#include "hal.h"
#include <stdint.h>

#define SD_BLOCK_SIZE 512

typedef enum { SD_UNKNOWN, SD_V1_SDSC, SD_V2_SDSC, SD_V2_SDHC } sd_type_t;

typedef struct {
    spi_t    *spi;
    sd_type_t type;
    uint32_t  ocr;
    uint8_t   cid[16];
    uint8_t   csd[16];
    uint64_t  capacity_bytes;
    int       verbose;

    /* receive buffer (lesson 14): bytes already clocked in, not yet used */
    uint8_t   rx[64];
    uint8_t   rx_pos, rx_len;
    uint8_t   poll_chunk;       /* bytes per poll while waiting for a token (1..64) */

    /* writing (lesson 15) */
    uint8_t   crc_on;           /* CMD59 accepted: the card checks our CRCs     */
    uint8_t   pre_erase;        /* 1: ACMD23 before multi-block writes. Off by
                                   default: no reliable gain measured (lesson 15) */
    uint8_t   test_bad_crc;     /* test hook: send ONE data block with a wrong CRC */

    /* statistics (lesson 14) */
    uint64_t  n_token_polls;    /* bytes polled while waiting for a data token */
    uint64_t  n_busy_polls;     /* bytes polled while the card was busy        */
    uint64_t  n_blocks_written; /* blocks the card accepted (lesson 19)         */
} sd_t;

int  sd_init(sd_t *sd, spi_t *spi, uint32_t fast_hz);
int  sd_read_block(sd_t *sd, uint32_t lba, uint8_t buf[SD_BLOCK_SIZE]);
/* n consecutive blocks with ONE command (CMD18), buf holds n * 512 bytes */
int  sd_read_blocks(sd_t *sd, uint32_t lba, uint32_t n, uint8_t *buf);
int  sd_write_block(sd_t *sd, uint32_t lba, const uint8_t buf[SD_BLOCK_SIZE]);
/* n consecutive blocks with ONE command (CMD25), buf holds n * 512 bytes */
int  sd_write_blocks(sd_t *sd, uint32_t lba, uint32_t n, const uint8_t *buf);
/* ACMD13: the 64-byte SD status (speed class, allocation unit size).
 * Read-only. Added after the project, for the blog's part 4. */
int  sd_read_status(sd_t *sd, uint8_t status[64]);
const char *sd_type_name(sd_type_t t);
#endif
