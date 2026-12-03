/*
 * Fake SD card for tests: same function names as src/sd.c, but the
 * "card" is an array in RAM. The test is linked with this file INSTEAD
 * of sd.o, so fat16.c runs unchanged without any hardware.
 */
#include "../src/sd.h"
#include "fake_sd.h"
#include <string.h>

uint8_t  *fake_img;
uint32_t  fake_blocks;
uint32_t  fake_nwrites;
uint32_t  fake_write_log[8192];

int sd_read_block(sd_t *sd, uint32_t lba, uint8_t buf[SD_BLOCK_SIZE])
{
    (void)sd;
    if (lba >= fake_blocks) return -1;
    memcpy(buf, fake_img + (size_t)lba * SD_BLOCK_SIZE, SD_BLOCK_SIZE);
    return 0;
}

int sd_write_block(sd_t *sd, uint32_t lba, const uint8_t buf[SD_BLOCK_SIZE])
{
    (void)sd;
    if (lba >= fake_blocks) return -1;
    memcpy(fake_img + (size_t)lba * SD_BLOCK_SIZE, buf, SD_BLOCK_SIZE);
    if (fake_nwrites < sizeof fake_write_log / sizeof fake_write_log[0])
        fake_write_log[fake_nwrites] = lba;
    fake_nwrites++;
    return 0;
}
