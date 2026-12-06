/*
 * SD card driver, SPI mode.
 * Reference: SD Association "Physical Layer Simplified Specification",
 * chapter 7 (SPI Mode).
 */
#include "sd.h"
#include <inttypes.h>   /* PRIu32: printf formats for uint32_t (lesson 17) */
#include <stdio.h>
#include <string.h>

/* Command indices */
#define CMD0   0   /* GO_IDLE_STATE           -> R1 */
#define CMD8   8   /* SEND_IF_COND            -> R7 */
#define CMD9   9   /* SEND_CSD                -> R1 + data */
#define CMD10 10   /* SEND_CID                -> R1 + data */
#define CMD12 12   /* STOP_TRANSMISSION       -> R1b */
#define CMD13 13   /* SEND_STATUS             -> R2 */
#define CMD16 16   /* SET_BLOCKLEN            -> R1 */
#define CMD17 17   /* READ_SINGLE_BLOCK       -> R1 + data */
#define CMD18 18   /* READ_MULTIPLE_BLOCK     -> R1 + data, data, ... until CMD12 */
#define CMD24 24   /* WRITE_BLOCK             -> R1 + data */
#define CMD25 25   /* WRITE_MULTIPLE_BLOCK    -> R1 + data, data, ... until stop token */
#define CMD59 59   /* CRC_ON_OFF              -> R1 */
#define CMD55 55   /* APP_CMD                 -> R1 */
#define CMD58 58   /* READ_OCR                -> R3 */
#define ACMD41 (0x80 | 41) /* SD_SEND_OP_COND -> R1 (bit7 marks "app cmd") */
#define ACMD23 (0x80 | 23) /* SET_WR_BLK_ERASE_COUNT -> R1: pre-erase n blocks */
#define ACMD13 (0x80 | 13) /* SD_STATUS              -> R2 + 64 data bytes */

/* R1 status bits */
#define R1_IDLE        0x01
#define R1_ILLEGAL_CMD 0x04

#define TOKEN_START_BLOCK 0xFE   /* CMD17/18 data, and CMD24 data              */
#define TOKEN_MULTI_WRITE 0xFC   /* each block of a CMD25 write                 */
#define TOKEN_STOP_TRAN   0xFD   /* ends a CMD25 write                          */

#define LOG(sd, ...) do { if ((sd)->verbose) fprintf(stderr, __VA_ARGS__); } while (0)

/* Milliseconds from the platform (lesson 16). 32 bits wrap after 49 days,
 * so always compare differences: (uint32_t)(now - t0) < timeout. */
static uint32_t now_ms(void)
{
    return hal_millis();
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

/* ---- receive buffer (lesson 14) ----------------------------------------
 * Reading ahead (several bytes per system call) is only safe if bytes
 * that arrive "too early" are kept for whoever needs them next. */

/* Forget read-ahead bytes. Must happen before we TRANSMIT anything:
 * whatever the card says next comes after our transmission. */
static void rx_drop(sd_t *sd)
{
    sd->rx_pos = sd->rx_len = 0;
}

/* Next received byte. If the buffer is empty, clock in `chunk` bytes. */
static uint8_t rx_byte(sd_t *sd, size_t chunk)
{
    if (sd->rx_pos == sd->rx_len) {
        if (chunk < 1) chunk = 1;
        if (chunk > sizeof sd->rx) chunk = sizeof sd->rx;
        if (spi_xfer(sd->spi, NULL, sd->rx, chunk, true) < 0) return 0xFF;
        sd->rx_pos = 0;
        sd->rx_len = (uint8_t)chunk;
    }
    return sd->rx[sd->rx_pos++];
}

/* Next n received bytes: buffered ones first, the rest in one transfer. */
static int rx_read(sd_t *sd, uint8_t *dst, size_t n)
{
    size_t have = (size_t)(sd->rx_len - sd->rx_pos);
    if (have > n) have = n;
    memcpy(dst, sd->rx + sd->rx_pos, have);
    sd->rx_pos = (uint8_t)(sd->rx_pos + have);
    if (n > have) return spi_xfer(sd->spi, NULL, dst + have, n - have, true);
    return 0;
}

/* End a transaction: one byte, then CS goes high.
 * (Until lesson 14 a second byte followed, meant to be clocked with CS
 * HIGH so the card releases DO. As lesson 2 found, spidev sent it with CS
 * LOW, so it never did that: it only cost a system call. With one device
 * on the bus it isn't needed; on a shared bus use spi_clock_idle(spi, 1).) */
static void deselect(sd_t *sd)
{
    uint8_t ff = 0xFF;
    rx_drop(sd);
    spi_xfer(sd->spi, &ff, NULL, 1, false);
}

/* Card holds DO low while busy. */
static int wait_ready(sd_t *sd, unsigned timeout_ms)
{
    uint32_t t0 = now_ms();
    do {
        sd->n_busy_polls++;
        if (rx_byte(sd, 32) == 0xFF) return 0;   /* over-reading while busy is harmless */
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

    /* CMD0 resets; CMD12 interrupts a running transfer, the card is
     * sending data then, so "not 0xFF" doesn't mean busy. */
    if (cmd != CMD0 && cmd != CMD12 && wait_ready(sd, 500) < 0) {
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
    rx_drop(sd);                            /* read-ahead is from BEFORE the command */
    spi_xfer(sd->spi, frame, NULL, sizeof frame, true);

    if (cmd == CMD12) rx_byte(sd, 1);       /* skip stuff byte */

    uint8_t r1 = 0xFF;
    for (int i = 0; i < 10; i++) {          /* NCR: 0..8 bytes */
        r1 = rx_byte(sd, 8);                /* extra bytes stay in rx[] */
        if (!(r1 & 0x80)) break;
    }
    LOG(sd, "  CMD%-2u arg=0x%08" PRIX32 " -> R1=0x%02X\n", cmd, arg, r1);
    return r1;
}

/* Wait for the start token, then read a data block + CRC. */
static int read_data(sd_t *sd, uint8_t *buf, size_t len)
{
    uint32_t t0 = now_ms();
    uint8_t tok;
    do {
        sd->n_token_polls++;
        tok = rx_byte(sd, sd->poll_chunk);  /* bytes after the token stay in rx[] */
    } while (tok == 0xFF && now_ms() - t0 < 200);

    if (tok != TOKEN_START_BLOCK) {
        LOG(sd, "  bad data token 0x%02X\n", tok);
        return -1;
    }
    uint8_t tmp[SD_BLOCK_SIZE + 2];         /* data + CRC in one transfer */
    if (len > SD_BLOCK_SIZE || rx_read(sd, tmp, len + 2) < 0) return -1;
    memcpy(buf, tmp, len);
    const uint8_t *crc = tmp + len;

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
    rx_drop(sd);
    if (sd->poll_chunk == 0) sd->poll_chunk = 64;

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
    if (r1 == R1_IDLE) rx_read(sd, r7, 4);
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
    uint32_t t0 = now_ms();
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
        if (r1 == 0) rx_read(sd, ocr, 4);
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

    /* 6b. CMD59: from now on the card checks the CRC of everything we send,
     *     in particular the CRC16 of written data (lesson 15). */
    r1 = send_cmd(sd, CMD59, 1);
    deselect(sd);
    sd->crc_on = (r1 == 0);
    if (!sd->crc_on) fprintf(stderr, "note: CMD59 refused (R1=0x%02X), writes are not CRC-checked\n", r1);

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

/* ACMD13 answers with R2 (R1 plus one status byte), then a 64-byte data
 * block with CRC16, read like CID and CSD. */
int sd_read_status(sd_t *sd, uint8_t status[64])
{
    uint8_t r1 = send_cmd(sd, ACMD13, 0);
    uint8_t r2 = rx_byte(sd, 1);
    int rc = (r1 == 0 && r2 == 0) ? read_data(sd, status, 64) : -1;
    deselect(sd);
    if (rc) LOG(sd, "  ACMD13 failed (R1=0x%02X R2=0x%02X)\n", r1, r2);
    return rc;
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
    if (rc) fprintf(stderr, "read LBA %" PRIu32 " failed (R1=0x%02X)\n", lba, r1);
    return rc;
}

/* Multi-block read (lesson 14): ONE command, then the card streams
 * token + 512 bytes + CRC for each block until we send CMD12. */
int sd_read_blocks(sd_t *sd, uint32_t lba, uint32_t n, uint8_t *buf)
{
    if (n == 0) return 0;
    if (n == 1) return sd_read_block(sd, lba, buf);

    uint8_t r1 = send_cmd(sd, CMD18, block_addr(sd, lba));
    int rc = (r1 == 0) ? 0 : -1;
    for (uint32_t i = 0; i < n && !rc; i++)
        rc = read_data(sd, buf + (size_t)i * SD_BLOCK_SIZE, SD_BLOCK_SIZE);

    /* Stop the stream. CMD12 answers with R1b: R1, then busy. */
    uint8_t r12 = send_cmd(sd, CMD12, 0);
    if (r12 & 0x80 || wait_ready(sd, 500) < 0) rc = -1;
    deselect(sd);
    if (rc) fprintf(stderr, "read LBA %" PRIu32 "..%" PRIu32 " failed (R1=0x%02X, CMD12 R1=0x%02X)\n",
                    lba, lba + n - 1, r1, r12);
    return rc;
}

/* Send one data block (gap, token, 512 bytes, CRC) in ONE transfer, then
 * read the data response and wait until the card has programmed it. */
static int send_data_block(sd_t *sd, uint8_t token, const uint8_t *buf)
{
    uint8_t f[2 + SD_BLOCK_SIZE + 2];
    uint16_t crc = crc16(buf, SD_BLOCK_SIZE);
    if (sd->test_bad_crc) {                             /* test hook, one-shot */
        crc ^= 1;
        sd->test_bad_crc = 0;
    }
    f[0] = 0xFF;                                        /* Nwr gap */
    f[1] = token;
    memcpy(f + 2, buf, SD_BLOCK_SIZE);
    f[2 + SD_BLOCK_SIZE] = (uint8_t)(crc >> 8);
    f[3 + SD_BLOCK_SIZE] = (uint8_t)crc;
    rx_drop(sd);                                        /* about to transmit */
    if (spi_xfer(sd->spi, f, NULL, sizeof f, true) < 0) return -1;

    uint8_t resp = rx_byte(sd, 1) & 0x1F;               /* data response xxx0sss1 */
    if (resp != 0x05) {
        fprintf(stderr, "write rejected, data response 0x%02X (%s)\n", resp,
                resp == 0x0B ? "CRC error" : resp == 0x0D ? "write error" : "invalid");
        return -1;
    }
    if (wait_ready(sd, 500) < 0) {                      /* programming */
        fprintf(stderr, "write busy timeout\n");
        return -1;
    }
    sd->n_blocks_written++;
    return 0;
}

/* CMD13: "did that really work?" The data response only says the block was
 * RECEIVED; errors during programming show up here (lesson 6, 6.4). */
static int check_status(sd_t *sd)
{
    uint8_t r1 = send_cmd(sd, CMD13, 0);
    uint8_t r2 = rx_byte(sd, 1);                        /* R2 = R1 + one more byte */
    deselect(sd);
    if (r1 != 0 || r2 != 0) {
        fprintf(stderr, "card status after write: R1=0x%02X R2=0x%02X\n", r1, r2);
        return -1;
    }
    return 0;
}

int sd_write_block(sd_t *sd, uint32_t lba, const uint8_t buf[SD_BLOCK_SIZE])
{
    uint8_t r1 = send_cmd(sd, CMD24, block_addr(sd, lba));
    if (r1 != 0) {
        deselect(sd);
        fprintf(stderr, "CMD24 failed (R1=0x%02X)\n", r1);
        return -1;
    }
    int rc = send_data_block(sd, TOKEN_START_BLOCK, buf);
    deselect(sd);
    if (!rc) rc = check_status(sd);
    return rc;
}

/* Multi-block write (lesson 15): ONE command, then token 0xFC + block for
 * each block, then the stop token 0xFD. ACMD23 first tells the card how many
 * blocks are coming, so it can erase them in advance. */
int sd_write_blocks(sd_t *sd, uint32_t lba, uint32_t n, const uint8_t *buf)
{
    if (n == 0) return 0;
    if (n == 1) return sd_write_block(sd, lba, buf);

    if (sd->pre_erase) {                                /* an optimisation only: */
        uint8_t r = send_cmd(sd, ACMD23, n);           /* if refused, go on without */
        deselect(sd);
        if (r != 0) LOG(sd, "  ACMD23 refused (R1=0x%02X)\n", r);
    }
    uint8_t r1 = send_cmd(sd, CMD25, block_addr(sd, lba));
    if (r1 != 0) {
        deselect(sd);
        fprintf(stderr, "CMD25 failed (R1=0x%02X)\n", r1);
        return -1;
    }
    int rc = 0;
    uint32_t i;
    for (i = 0; i < n && !rc; i++)
        rc = send_data_block(sd, TOKEN_MULTI_WRITE, buf + (size_t)i * SD_BLOCK_SIZE);

    /* Always end the transfer, also after an error: stop token, one more
     * byte, then the card is busy while it finishes programming. */
    uint8_t stop[2] = { TOKEN_STOP_TRAN, 0xFF };
    rx_drop(sd);
    spi_xfer(sd->spi, stop, NULL, sizeof stop, true);
    if (wait_ready(sd, 500) < 0) rc = -1;
    deselect(sd);
    if (check_status(sd) < 0) rc = -1;
    if (rc) fprintf(stderr, "write LBA %" PRIu32 "..%" PRIu32 " failed at block %" PRIu32 "\n", lba, lba + n - 1, lba + i - 1);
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
