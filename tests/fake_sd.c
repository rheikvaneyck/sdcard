/*
 * Fake SD card for tests: same function names as src/sd.c, but the
 * "card" is an array in RAM. The test is linked with this file INSTEAD
 * of sd.o, so fat16.c runs unchanged without any hardware.
 */
#include "../src/sd.h"
#include "fake_sd.h"
#include <string.h>

/* Fixed "now" so tests are repeatable: 2026-12-03 12:00:00 (lesson 16). */
void hal_dos_time(uint16_t *date, uint16_t *time)
{
    *date = (uint16_t)((2026 - 1980) << 9 | 12 << 5 | 3);
    *time = (uint16_t)(12 << 11);
}

uint8_t  *fake_img;
uint32_t  fake_blocks;
uint32_t  fake_nwrites;
uint32_t  fake_write_log[8192];
int32_t   fake_fail_after = -1;      /* crash injection (lesson 18), -1 = off */

int sd_read_block(sd_t *sd, uint32_t lba, uint8_t buf[SD_BLOCK_SIZE])
{
    (void)sd;
    if (lba >= fake_blocks) return -1;
    memcpy(buf, fake_img + (size_t)lba * SD_BLOCK_SIZE, SD_BLOCK_SIZE);
    return 0;
}

int sd_read_blocks(sd_t *sd, uint32_t lba, uint32_t n, uint8_t *buf)
{
    for (uint32_t i = 0; i < n; i++)
        if (sd_read_block(sd, lba + i, buf + (size_t)i * SD_BLOCK_SIZE) < 0) return -1;
    return 0;
}

int sd_write_blocks(sd_t *sd, uint32_t lba, uint32_t n, const uint8_t *buf)
{
    for (uint32_t i = 0; i < n; i++)                 /* logged block by block */
        if (sd_write_block(sd, lba + i, buf + (size_t)i * SD_BLOCK_SIZE) < 0) return -1;
    return 0;
}

int sd_write_block(sd_t *sd, uint32_t lba, const uint8_t buf[SD_BLOCK_SIZE])
{
    (void)sd;
    if (lba >= fake_blocks) return -1;
    if (fake_fail_after == 0) return -1;     /* power is gone: nothing reaches the card */
    if (fake_fail_after > 0) fake_fail_after--;
    memcpy(fake_img + (size_t)lba * SD_BLOCK_SIZE, buf, SD_BLOCK_SIZE);
    if (fake_nwrites < sizeof fake_write_log / sizeof fake_write_log[0])
        fake_write_log[fake_nwrites] = lba;
    fake_nwrites++;
    return 0;
}
