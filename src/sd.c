/*
 * SD card driver, SPI mode.
 * Reference: SD Association "Physical Layer Simplified Specification",
 * chapter 7 (SPI Mode).
 */
#include "sd.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Command indices */
#define CMD0   0   /* GO_IDLE_STATE           -> R1 */
#define CMD8   8   /* SEND_IF_COND            -> R7 */
#define CMD9   9   /* SEND_CSD                -> R1 + data */
#define CMD10 10   /* SEND_CID                -> R1 + data */
#define CMD12 12   /* STOP_TRANSMISSION       -> R1b */
#define CMD13 13   /* SEND_STATUS             -> R2 */
#define CMD16 16   /* SET_BLOCKLEN            -> R1 */
#define CMD17 17   /* READ_SINGLE_BLOCK       -> R1 + data */
#define CMD24 24   /* WRITE_BLOCK             -> R1 + data */
#define CMD55 55   /* APP_CMD                 -> R1 */
#define CMD58 58   /* READ_OCR                -> R3 */
#define ACMD41 (0x80 | 41) /* SD_SEND_OP_COND -> R1 (bit7 marks "app cmd") */

/* R1 status bits */
#define R1_IDLE        0x01
#define R1_ILLEGAL_CMD 0x04

#define TOKEN_START_BLOCK 0xFE

#define LOG(sd, ...) do { if ((sd)->verbose) fprintf(stderr, __VA_ARGS__); } while (0)

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
}

/* CRC7 over the 5 command bytes (poly x^7 + x^3 + 1). */
static uint8_t crc7(const uint8_t *d, size_t n)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = d[i];
        for (int j = 0; j < 8; j++) {
            crc <<= 1;
            if ((b ^ crc) & 0x80) crc ^= 0x09;
            b <<= 1;
        }
    }
    return crc & 0x7F;
}

/* CRC16-CCITT (poly 0x1021) used on data blocks. */
static uint16_t crc16(const uint8_t *d, size_t n)
{
    uint16_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int j = 0; j < 8; j++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

static uint8_t xfer_byte(sd_t *sd, uint8_t out)
{
    uint8_t in = 0xFF;
    spi_xfer(sd->spi, &out, &in, 1, true);
    return in;
}

/* End a transaction: release CS, then one extra byte so the card
 * releases its DO line. */
static void deselect(sd_t *sd)
{
    uint8_t ff = 0xFF;
    spi_xfer(sd->spi, &ff, NULL, 1, false);
    spi_xfer(sd->spi, &ff, NULL, 1, false);
}

/* Card holds DO low while busy. */
static int wait_ready(sd_t *sd, unsigned timeout_ms)
{
    uint64_t t0 = now_ms();
    do {
        if (xfer_byte(sd, 0xFF) == 0xFF) return 0;
    } while (now_ms() - t0 < timeout_ms);
    return -1;
}

/*
 * Send a command and return R1 (0xFF on timeout). CS stays asserted;
 * caller reads any trailing response/data and then calls deselect().
 */
static uint8_t send_cmd(sd_t *sd, uint8_t cmd, uint32_t arg)
{
    if (cmd & 0x80) {                    /* ACMDn = CMD55 + CMDn */
        cmd &= 0x7F;
        uint8_t r1 = send_cmd(sd, CMD55, 0);
        deselect(sd);
        if (r1 > R1_IDLE) return r1;
    }

    if (cmd != CMD0 && wait_ready(sd, 500) < 0) {
        LOG(sd, "  CMD%u: card busy\n", cmd);
        return 0xFF;
    }

    uint8_t frame[6] = {
        0x40 | cmd,
        (uint8_t)(arg >> 24), (uint8_t)(arg >> 16),
        (uint8_t)(arg >> 8),  (uint8_t)arg,
        0,
    };
    frame[5] = (uint8_t)((crc7(frame, 5) << 1) | 1);
    spi_xfer(sd->spi, frame, NULL, sizeof frame, true);

    if (cmd == CMD12) xfer_byte(sd, 0xFF);  /* skip stuff byte */

    uint8_t r1 = 0xFF;
    for (int i = 0; i < 10; i++) {          /* NCR: 0..8 bytes */
        r1 = xfer_byte(sd, 0xFF);
        if (!(r1 & 0x80)) break;
    }
    LOG(sd, "  CMD%-2u arg=0x%08X -> R1=0x%02X\n", cmd, arg, r1);
    return r1;
}

/* Wait for the start token, then read a data block + CRC. */
static int read_data(sd_t *sd, uint8_t *buf, size_t len)
{
    uint64_t t0 = now_ms();
    uint8_t tok;
    do {
        tok = xfer_byte(sd, 0xFF);
    } while (tok == 0xFF && now_ms() - t0 < 200);

    if (tok != TOKEN_START_BLOCK) {
        LOG(sd, "  bad data token 0x%02X\n", tok);
        return -1;
    }
    uint8_t crc[2];
    spi_xfer(sd->spi, NULL, buf, len, true);
    spi_xfer(sd->spi, NULL, crc, 2, true);

    uint16_t want = (uint16_t)(crc[0] << 8 | crc[1]);
    uint16_t got  = crc16(buf, len);
    if (want != got) {
        fprintf(stderr, "CRC16 mismatch: card 0x%04X, computed 0x%04X\n", want, got);
        return -1;
    }
    return 0;
}

static uint32_t csd_bits(const uint8_t csd[16], int msb, int lsb)
{
    /* CSD is 128 bits, bit 127 = MSB of csd[0] */
    uint32_t v = 0;
    for (int b = msb; b >= lsb; b--) {
        int byte = 15 - b / 8, bit = b % 8;
        v = (v << 1) | ((csd[byte] >> bit) & 1);
    }
    return v;
}

static uint64_t csd_capacity(const uint8_t csd[16])
{
    if (csd_bits(csd, 127, 126) == 1) {             /* CSD v2.0 (SDHC/SDXC) */
        uint64_t c_size = csd_bits(csd, 69, 48);
        return (c_size + 1) * 512ull * 1024ull;
    }
    /* CSD v1.0 */
    uint64_t c_size = csd_bits(csd, 73, 62);
    uint32_t mult   = csd_bits(csd, 49, 47);
    uint32_t bl_len = csd_bits(csd, 83, 80);
    return (c_size + 1) << (mult + 2 + bl_len);
}

int sd_init(sd_t *sd, spi_t *spi, uint32_t fast_hz)
{
    sd->spi  = spi;
    sd->type = SD_UNKNOWN;

    /* 1. Power-up: >= 74 clocks at <= 400 kHz with CS high. */
    spi_set_speed(spi, 400000);
    spi_clock_idle(spi, 10);

    /* 2. CMD0 -> enter SPI mode, expect "idle". */
    uint8_t r1 = 0xFF;
    for (int i = 0; i < 10 && r1 != R1_IDLE; i++) {
        r1 = send_cmd(sd, CMD0, 0);
        deselect(sd);
    }
    if (r1 != R1_IDLE) {
        fprintf(stderr, "CMD0 failed (R1=0x%02X). Check wiring/power/card.\n", r1);
        return -1;
    }

    /* 3. CMD8: voltage check, distinguishes v1 vs v2 cards. */
    uint8_t r7[4] = {0};
    r1 = send_cmd(sd, CMD8, 0x000001AA);  /* 2.7-3.6V, check pattern 0xAA */
    if (r1 == R1_IDLE) spi_xfer(spi, NULL, r7, 4, true);
    deselect(sd);

    int v2 = 0;
    if (r1 == R1_IDLE) {
        if ((r7[2] & 0x0F) != 0x01 || r7[3] != 0xAA) {
            fprintf(stderr, "CMD8 echo mismatch: %02X %02X\n", r7[2], r7[3]);
            return -1;
        }
        v2 = 1;
    } else if (!(r1 & R1_ILLEGAL_CMD)) {
        fprintf(stderr, "CMD8 unexpected R1=0x%02X\n", r1);
        return -1;
    }

    /* 4. ACMD41 until card leaves idle (HCS=1 announces SDHC support). */
    uint64_t t0 = now_ms();
    int verbose = sd->verbose, tries = 0;
    do {
        r1 = send_cmd(sd, ACMD41, v2 ? (1u << 30) : 0);
        deselect(sd);
        sd->verbose = 0;                 /* only trace the first attempt */
        tries++;
    } while (r1 == R1_IDLE && now_ms() - t0 < 1000);
    sd->verbose = verbose;
    LOG(sd, "  ACMD41 ready after %d tries, %llu ms\n", tries,
        (unsigned long long)(now_ms() - t0));
    if (r1 != 0) {
        fprintf(stderr, "ACMD41 failed/timeout (R1=0x%02X)\n", r1);
        return -1;
    }

    /* 5. CMD58: read OCR, CCS bit tells block vs byte addressing. */
    if (v2) {
        uint8_t ocr[4];
        r1 = send_cmd(sd, CMD58, 0);
        if (r1 == 0) spi_xfer(spi, NULL, ocr, 4, true);
        deselect(sd);
        if (r1 != 0) { fprintf(stderr, "CMD58 failed\n"); return -1; }
        sd->ocr  = (uint32_t)ocr[0] << 24 | ocr[1] << 16 | ocr[2] << 8 | ocr[3];
        sd->type = (sd->ocr & (1u << 30)) ? SD_V2_SDHC : SD_V2_SDSC;
    } else {
        sd->type = SD_V1_SDSC;
    }

    /* 6. Byte-addressed cards: force 512-byte blocks. */
    if (sd->type != SD_V2_SDHC) {
        r1 = send_cmd(sd, CMD16, SD_BLOCK_SIZE);
        deselect(sd);
        if (r1 != 0) { fprintf(stderr, "CMD16 failed\n"); return -1; }
    }

    /* 7. Switch to fast clock. */
    spi_set_speed(spi, fast_hz);

    /* 8. Read CID and CSD registers. */
    r1 = send_cmd(sd, CMD10, 0);
    int rc = (r1 == 0) ? read_data(sd, sd->cid, 16) : -1;
    deselect(sd);
    if (rc) { fprintf(stderr, "CMD10 (CID) failed\n"); return -1; }

    r1 = send_cmd(sd, CMD9, 0);
    rc = (r1 == 0) ? read_data(sd, sd->csd, 16) : -1;
    deselect(sd);
    if (rc) { fprintf(stderr, "CMD9 (CSD) failed\n"); return -1; }

    sd->capacity_bytes = csd_capacity(sd->csd);
    return 0;
}

static uint32_t block_addr(sd_t *sd, uint32_t lba)
{
    return sd->type == SD_V2_SDHC ? lba : lba * SD_BLOCK_SIZE;
}

int sd_read_block(sd_t *sd, uint32_t lba, uint8_t buf[SD_BLOCK_SIZE])
{
    uint8_t r1 = send_cmd(sd, CMD17, block_addr(sd, lba));
    int rc = (r1 == 0) ? read_data(sd, buf, SD_BLOCK_SIZE) : -1;
    deselect(sd);
    if (rc) fprintf(stderr, "read LBA %u failed (R1=0x%02X)\n", lba, r1);
    return rc;
}

int sd_write_block(sd_t *sd, uint32_t lba, const uint8_t buf[SD_BLOCK_SIZE])
{
    uint8_t r1 = send_cmd(sd, CMD24, block_addr(sd, lba));
    if (r1 != 0) {
        deselect(sd);
        fprintf(stderr, "CMD24 failed (R1=0x%02X)\n", r1);
        return -1;
    }
    uint16_t crc = crc16(buf, SD_BLOCK_SIZE);
    uint8_t hdr[2] = { 0xFF, TOKEN_START_BLOCK };       /* Nwr gap + token */
    uint8_t tail[2] = { (uint8_t)(crc >> 8), (uint8_t)crc };
    spi_xfer(sd->spi, hdr, NULL, 2, true);
    spi_xfer(sd->spi, buf, NULL, SD_BLOCK_SIZE, true);
    spi_xfer(sd->spi, tail, NULL, 2, true);

    uint8_t resp = xfer_byte(sd, 0xFF) & 0x1F;          /* data response */
    int rc = 0;
    if (resp != 0x05) {
        fprintf(stderr, "write rejected, data response 0x%02X\n", resp);
        rc = -1;
    } else if (wait_ready(sd, 500) < 0) {               /* programming */
        fprintf(stderr, "write busy timeout\n");
        rc = -1;
    }
    deselect(sd);
    return rc;
}

const char *sd_type_name(sd_type_t t)
{
    switch (t) {
    case SD_V1_SDSC: return "SD v1 (SDSC, byte addressed)";
    case SD_V2_SDSC: return "SD v2 (SDSC, byte addressed)";
    case SD_V2_SDHC: return "SD v2 (SDHC/SDXC, block addressed)";
    default:         return "unknown";
    }
}
