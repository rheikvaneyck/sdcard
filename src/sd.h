#ifndef SD_H
#define SD_H
#include "spi.h"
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
} sd_t;

int  sd_init(sd_t *sd, spi_t *spi, uint32_t fast_hz);
int  sd_read_block(sd_t *sd, uint32_t lba, uint8_t buf[SD_BLOCK_SIZE]);
int  sd_write_block(sd_t *sd, uint32_t lba, const uint8_t buf[SD_BLOCK_SIZE]);
const char *sd_type_name(sd_type_t t);
#endif
