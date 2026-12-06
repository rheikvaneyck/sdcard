#include "fat16.h"
#include "sd.h"
#include "hal_linux.h"
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void hexdump(const uint8_t *d, size_t n, uint32_t base)
{
    for (size_t i = 0; i < n; i += 16) {
        printf("%08zx  ", base + i);
        for (size_t j = 0; j < 16; j++) printf("%02x%s", d[i + j], j == 7 ? "  " : " ");
        printf(" |");
        for (size_t j = 0; j < 16; j++) putchar(d[i + j] >= 32 && d[i + j] < 127 ? d[i + j] : '.');
        printf("|\n");
    }
}

static void print_info(const sd_t *sd)
{
    const uint8_t *c = sd->cid;
    printf("Type      : %s\n", sd_type_name(sd->type));
    printf("OCR       : 0x%08X\n", sd->ocr);
    printf("Capacity  : %llu bytes (%.2f GB, %llu blocks)\n",
           (unsigned long long)sd->capacity_bytes, sd->capacity_bytes / 1e9,
           (unsigned long long)(sd->capacity_bytes / SD_BLOCK_SIZE));
    printf("CID       : MID=0x%02X OID=%c%c PNM=%.5s PRV=%u.%u PSN=0x%08X MDT=%u/%02u\n",
           c[0], c[1], c[2], (const char *)&c[3], c[8] >> 4, c[8] & 0xF,
           (unsigned)c[9] << 24 | c[10] << 16 | c[11] << 8 | c[12],
           2000 + ((c[13] & 0xF) << 4 | c[14] >> 4), c[14] & 0xF);
    printf("CID raw   : "); for (int i = 0; i < 16; i++) printf("%02x", c[i]); puts("");
    printf("CSD raw   : "); for (int i = 0; i < 16; i++) printf("%02x", sd->csd[i]); puts("");
}

/* SD status (ACMD13), 512 bits, bit 511 = MSB of s[0]. Fields per the
 * SD Physical Layer Simplified Specification, "SD Status". */
static void print_status(const uint8_t s[64])
{
    static const char *speed[] = { "Class 0", "Class 2", "Class 4", "Class 6", "Class 10" };
    /* AU_SIZE code -> KiB; doubles up to 0xA (8 MB), then 12/16/24/32/64 MB */
    static const unsigned au_kib[16] = { 0, 16, 32, 64, 128, 256, 512, 1024, 2048,
                                         4096, 8192, 12288, 16384, 24576, 32768, 65536 };
    unsigned sc = s[8];                         /* SPEED_CLASS  447:440 */
    unsigned au = s[10] >> 4;                   /* AU_SIZE      431:428 */
    unsigned es = (unsigned)s[11] << 8 | s[12]; /* ERASE_SIZE   423:408, in AUs */
    printf("Speed     : %s\n", sc < 5 ? speed[sc] : "unknown");
    if (au == 0)
        printf("AU size   : not defined\n");
    else
        printf("AU size   : %u KiB (AU_SIZE=%u), erase in units of %u AU\n",
               au_kib[au], au, es);
}

static void print_mbr(const uint8_t *b)
{
    if (b[510] != 0x55 || b[511] != 0xAA) { puts("No MBR signature (55 AA) in block 0"); return; }
    puts("#  boot type  start LBA    sectors      size");
    for (int i = 0; i < 4; i++) {
        const uint8_t *p = b + 446 + 16 * i;
        uint32_t start = p[8] | p[9] << 8 | p[10] << 16 | (uint32_t)p[11] << 24;
        uint32_t count = p[12] | p[13] << 8 | p[14] << 16 | (uint32_t)p[15] << 24;
        if (p[4] == 0) continue;
        printf("%d  %s   0x%02X  %-12u %-12u %.1f MB\n", i + 1, p[0] == 0x80 ? "*" : " ",
               p[4], start, count, count / 2048.0);
    }
}

/*
 * Parse a block number or speed. Accepts decimal ("128") or hex ("0x80").
 * Rejects empty input, signs, spaces, trailing junk and values > 32 bits.
 * Unlike strtoul(..., 0), a leading zero is NOT octal: "010" is 10.
 * Returns 0 on success, -1 on invalid input.
 */
static int parse_u32(const char *s, uint32_t *out)
{
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    }
    /* strtoul would accept " 12", "+12" and "-1" (which wraps to a huge value) */
    if (base == 10 ? !isdigit((unsigned char)*s) : !isxdigit((unsigned char)*s))
        return -1;

    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, base);
    if (errno || *end != '\0' || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* ---- lesson 14: measuring ---------------------------------------------- */

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static double cpu_s(struct timeval tv) { return (double)tv.tv_sec + (double)tv.tv_usec / 1e6; }

/* Read n blocks one way and print one line of results. Read-only.
 * mode 0: CMD17 per block, mode 1: CMD18 with 64 blocks per command. */
static int bench_one(sd_t *sd, spi_t *spi, uint32_t lba, uint32_t n, int mode, const char *label)
{
    static uint8_t buf[64 * SD_BLOCK_SIZE];
    spi_t s0 = *spi;
    sd_t  d0 = *sd;
    struct rusage r0, r1;
    getrusage(RUSAGE_SELF, &r0);
    double t0 = now_s();

    for (uint32_t i = 0; i < n; ) {
        uint32_t m = mode == 1 ? (n - i < 64 ? n - i : 64) : 1;
        if ((mode == 1 ? sd_read_blocks(sd, lba + i, m, buf)
                       : sd_read_block(sd, lba + i, buf)) < 0) return -1;
        i += m;
    }

    double t = now_s() - t0;
    getrusage(RUSAGE_SELF, &r1);
    double io  = (double)(spi->n_ioctl - s0.n_ioctl);
    double cpu = cpu_s(r1.ru_utime) - cpu_s(r0.ru_utime) + cpu_s(r1.ru_stime) - cpu_s(r0.ru_stime);
    printf("%-28s %6.0f KB/s  %7.0f us  %6.1f  %7.1f  %5.0f %%\n", label, n * 0.512 / t,
           t / n * 1e6, io / n, (double)(sd->n_token_polls - d0.n_token_polls) / n, cpu / t * 100);
    return 0;
}

static int bench_read(sd_t *sd, spi_t *spi, uint32_t lba, uint32_t n)
{
    printf("reading %u blocks from LBA %u, SPI clock %.1f MHz (requested)\n\n",
           n, lba, spi->speed_hz / 1e6);
    printf("%-28s %11s  %10s  %6s  %7s  %7s\n", "method", "speed", "per block",
           "calls", "polled", "CPU");
    printf("%-28s %11s  %10s  %6s  %7s  %7s\n", "", "", "", "/block", "bytes", "busy");
    uint8_t keep = sd->poll_chunk;
    int rc = 0;
    sd->poll_chunk = 1;
    rc |= bench_one(sd, spi, lba, n, 0, "CMD17, poll 1 byte");
    sd->poll_chunk = 64;
    rc |= bench_one(sd, spi, lba, n, 0, "CMD17, poll 64 bytes");
    rc |= bench_one(sd, spi, lba, n, 1, "CMD18, 64 blocks/command");
    sd->poll_chunk = keep;
    return rc;
}

/* ---- lesson 15: write speed --------------------------------------------
 * wbench writes ONLY to LBA 16..111: inside the unused gap between the MBR
 * (LBA 0) and the partition (LBA 128), and restores the original content. */
#define WB_LBA    16
#define WB_N      96
#define WB_ROUNDS 4

static int wbench_one(sd_t *sd, spi_t *spi, int method, uint8_t seed, const char *label)
{
    static uint8_t pat[WB_N * SD_BLOCK_SIZE], back[WB_N * SD_BLOCK_SIZE];
    for (size_t i = 0; i < sizeof pat; i++) pat[i] = (uint8_t)(i * 13 + seed + i / 512);

    spi_t s0 = *spi;
    sd_t  d0 = *sd;
    double t0 = now_s();
    for (int r = 0; r < WB_ROUNDS; r++) {
        if (method == 0) {                              /* CMD24 per block */
            for (uint32_t i = 0; i < WB_N; i++)
                if (sd_write_block(sd, WB_LBA + i, pat + (size_t)i * SD_BLOCK_SIZE) < 0) return -1;
        } else {                                        /* CMD25, with/without ACMD23 */
            sd->pre_erase = (method == 2);
            int rc = sd_write_blocks(sd, WB_LBA, WB_N, pat);
            sd->pre_erase = 0;
            if (rc < 0) return -1;
        }
    }
    double t = now_s() - t0;
    double nb = WB_N * WB_ROUNDS;
    int ok = sd_read_blocks(sd, WB_LBA, WB_N, back) == 0 && !memcmp(back, pat, sizeof pat);
    printf("%-30s %6.0f KB/s  %7.0f us  %6.1f  %7.1f   %s\n", label, nb * 0.512 / t, t / nb * 1e6,
           (double)(spi->n_ioctl - s0.n_ioctl) / nb,
           (double)(sd->n_busy_polls - d0.n_busy_polls) / nb, ok ? "verified" : "MISMATCH");
    return ok ? 0 : -1;
}

static int wbench(sd_t *sd, spi_t *spi)
{
    static uint8_t orig[WB_N * SD_BLOCK_SIZE], back[WB_N * SD_BLOCK_SIZE];
    if (sd_read_blocks(sd, WB_LBA, WB_N, orig) < 0) return -1;     /* save first */

    printf("writing LBA %u..%u (unused gap before the partition), %d rounds per method\n",
           WB_LBA, WB_LBA + WB_N - 1, WB_ROUNDS);
    printf("SPI clock %.1f MHz (requested), card CRC check (CMD59): %s\n\n",
           spi->speed_hz / 1e6, sd->crc_on ? "on" : "OFF");
    printf("%-30s %11s  %10s  %6s  %7s   %s\n", "method", "speed", "per block", "calls",
           "busy", "read back");
    printf("%-30s %11s  %10s  %6s  %7s\n", "", "", "", "/block", "bytes");
    int rc = 0;
    rc |= wbench_one(sd, spi, 0, 1, "CMD24, 1 block per command");
    rc |= wbench_one(sd, spi, 1, 2, "CMD25, 96 blocks per command");
    rc |= wbench_one(sd, spi, 2, 3, "CMD25 + ACMD23 pre-erase");

    if (sd->crc_on) {                       /* a block with a wrong CRC must be refused */
        uint8_t before[SD_BLOCK_SIZE], blk[SD_BLOCK_SIZE], now[SD_BLOCK_SIZE];
        memset(blk, 0x5A, sizeof blk);
        int rd = sd_read_block(sd, WB_LBA, before);
        printf("\nsending one block with a WRONG CRC (an error message is expected):\n");
        fflush(stdout);
        sd->test_bad_crc = 1;
        int wrc = sd_write_block(sd, WB_LBA, blk);
        sd->test_bad_crc = 0;
        int changed = rd || sd_read_block(sd, WB_LBA, now) || memcmp(now, before, sizeof now);
        printf("wrong CRC: %s, block %s\n", wrc ? "rejected" : "ACCEPTED",
               changed ? "CHANGED" : "unchanged");
        if (!wrc || changed) rc = -1;
    }

    if (sd_write_blocks(sd, WB_LBA, WB_N, orig) < 0 ||
        sd_read_blocks(sd, WB_LBA, WB_N, back) < 0 || memcmp(back, orig, sizeof orig)) {
        fprintf(stderr, "RESTORE OF LBA %u..%u FAILED\n", WB_LBA, WB_LBA + WB_N - 1);
        return -1;
    }
    printf("original content of LBA %u..%u restored and verified\n", WB_LBA, WB_LBA + WB_N - 1);
    return rc;
}

/* FILE* adapters for fat16's data callbacks (lesson 16): the library knows
 * nothing about files; the Linux tool plugs stdio in. */
static size_t file_read(void *ctx, uint8_t *buf, size_t n)
{
    return fread(buf, 1, n, (FILE *)ctx);
}

static int file_write(void *ctx, const uint8_t *buf, size_t n)
{
    return fwrite(buf, 1, n, (FILE *)ctx) == n ? 0 : -1;
}

static void usage(const char *p)
{
    fprintf(stderr,
        "usage: %s [-d /dev/spidevX.Y] [-s hz] [-v] [-a] <command>\n"
        "commands:\n"
        "  info              show card type, capacity, CID/CSD\n"
        "  read <lba>        hexdump one 512-byte block\n"
        "  mbr               parse partition table in block 0\n"
        "  fatinfo           show FAT16 boot sector and layout\n"
        "  ls [path]         list a directory (-a: include deleted entries)\n"
        "  cat <path>        print a file, e.g. cat DATALOG.TXT\n"
        "  chain <path>      show the cluster chain of a file or directory\n"
        "  put <file> [dir]  WRITES: copy a local file onto the card (default dir /)\n"
        "  append <file> <path>  WRITES: add a local file's bytes to the end of <path>\n"
        "  rm <path>         WRITES: delete a file\n"
        "  mkdir <path>      WRITES: create a directory, e.g. mkdir LOGS/2026\n"
        "  rmdir <path>      WRITES: remove an empty directory\n"
        "  check             check the file system for errors (read-only)\n"
        "  dump <lba> <n>    copy n raw blocks to stdout (backup: > image.img)\n"
        "  restore <lba>     WRITES: copy raw blocks from stdin to the card (< image.img)\n"
        "  bench <lba> <n>   measure reading n blocks (read-only)\n"
        "  wbench            measure writing (only LBA 16..111, restored afterwards)\n"
        "  writetest <lba>   WRITES to the card: pattern, verify, restore original\n"
        "numbers: decimal (128) or hex (0x80)\n", p);
    exit(2);
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/spidev1.0";
    uint32_t hz = 10000000;
    int verbose = 0, all = 0, opt;
    while ((opt = getopt(argc, argv, "d:s:va")) != -1) {
        switch (opt) {
        case 'd': dev = optarg; break;
        case 's':
            if (parse_u32(optarg, &hz) < 0 || hz == 0) {
                fprintf(stderr, "invalid speed: '%s'\n", optarg);
                return 2;
            }
            break;
        case 'v': verbose = 1; break;
        case 'a': all = 1; break;
        default: usage(argv[0]);
        }
    }
    if (optind >= argc) usage(argv[0]);
    const char *cmd = argv[optind];

    /* Numeric arguments are checked before the card is touched. */
    uint32_t lba = 0, count = 0;
    int nnum = (!strcmp(cmd, "dump") || !strcmp(cmd, "bench")) ? 2
             : (!strcmp(cmd, "read") || !strcmp(cmd, "writetest") ||
                !strcmp(cmd, "restore")) ? 1 : 0;
    for (int i = 0; i < nnum; i++) {
        if (optind + 1 + i >= argc) usage(argv[0]);
        const char *a = argv[optind + 1 + i];
        if (parse_u32(a, i == 0 ? &lba : &count) < 0) {
            fprintf(stderr, "invalid number: '%s'\n", a);
            return 2;
        }
    }
    if ((!strcmp(cmd, "put") || !strcmp(cmd, "rm") || !strcmp(cmd, "mkdir") ||
         !strcmp(cmd, "rmdir")) && optind + 1 >= argc) usage(argv[0]);
    if (!strcmp(cmd, "append") && optind + 2 >= argc) usage(argv[0]);
    if (!strcmp(cmd, "dump") && isatty(STDOUT_FILENO)) {
        fprintf(stderr, "dump writes binary data: redirect it, e.g. > backup.img\n");
        return 2;
    }
    if (!strcmp(cmd, "restore")) {
        struct stat st;
        if (isatty(STDIN_FILENO)) {
            fprintf(stderr, "restore reads an image from stdin, e.g. < backup.img\n");
            return 2;
        }
        if (fstat(STDIN_FILENO, &st) == 0 && S_ISREG(st.st_mode) && st.st_size % SD_BLOCK_SIZE) {
            fprintf(stderr, "image size %lld is not a multiple of 512\n", (long long)st.st_size);
            return 2;
        }
    }

    spi_t spi;
    if (spi_open(&spi, dev, 400000) < 0) return 1;

    sd_t sd = { .verbose = verbose };
    if (sd_init(&sd, &spi, hz) < 0) { spi_close(&spi); return 1; }

    uint8_t buf[SD_BLOCK_SIZE];
    int rc = 0;

    if (!strcmp(cmd, "info")) {
        print_info(&sd);
        uint8_t st[64];
        if (sd_read_status(&sd, st) == 0) print_status(st);
    } else if (!strcmp(cmd, "read")) {
        if ((rc = sd_read_block(&sd, lba, buf)) == 0) hexdump(buf, sizeof buf, 0);
    } else if (!strcmp(cmd, "mbr")) {
        if ((rc = sd_read_block(&sd, 0, buf)) == 0) print_mbr(buf);
    } else if (!strcmp(cmd, "fatinfo") || !strcmp(cmd, "ls") ||
               !strcmp(cmd, "cat") || !strcmp(cmd, "chain")) {
        const char *path = optind + 1 < argc ? argv[optind + 1] : "/";
        if ((!strcmp(cmd, "cat") || !strcmp(cmd, "chain")) && optind + 1 >= argc)
            usage(argv[0]);

        fat16_t fs;
        rc = fat16_mount(&fs, &sd);
        if (!rc) {
            if (!strcmp(cmd, "fatinfo"))   fat16_print_info(&fs);
            else if (!strcmp(cmd, "ls"))   rc = fat16_list(&fs, path, all);
            else if (!strcmp(cmd, "cat"))  rc = fat16_cat(&fs, path, file_write, stdout);
            else                           rc = fat16_print_chain(&fs, path);
        }
    } else if (!strcmp(cmd, "put")) {
        const char *local = argv[optind + 1];
        const char *dir = optind + 2 < argc ? argv[optind + 2] : "/";
        struct stat st;
        FILE *in = fopen(local, "rb");
        if (!in) {
            perror(local);
            rc = 1;
        } else if (fstat(fileno(in), &st) < 0 || !S_ISREG(st.st_mode) ||
                   (uint64_t)st.st_size > UINT32_MAX) {
            fprintf(stderr, "%s: not a regular file below 4 GiB\n", local);
            rc = 1;
        } else {
            const char *base = strrchr(local, '/');
            base = base ? base + 1 : local;
            fat16_t fs;
            rc = fat16_mount(&fs, &sd);
            if (!rc) rc = fat16_put(&fs, dir, base, file_read, in, (uint32_t)st.st_size);
        }
        if (in) fclose(in);
    } else if (!strcmp(cmd, "rm") || !strcmp(cmd, "check") ||
               !strcmp(cmd, "mkdir") || !strcmp(cmd, "rmdir")) {
        fat16_t fs;
        rc = fat16_mount(&fs, &sd);
        if (!rc && !strcmp(cmd, "rm")) {
            rc = fat16_rm(&fs, argv[optind + 1]);
        } else if (!rc && !strcmp(cmd, "mkdir")) {
            rc = fat16_mkdir(&fs, argv[optind + 1]);
        } else if (!rc && !strcmp(cmd, "rmdir")) {
            rc = fat16_rmdir(&fs, argv[optind + 1]);
        } else if (!rc) {
            fat16_check_t r;
            size_t ws = fat16_check_work_size(&fs);    /* the APPLICATION decides  */
            uint8_t *work = malloc(ws);                /* where memory comes from  */
            rc = !work || fat16_check(&fs, &r, 1, work, ws) != 0;
            free(work);
        }
    } else if (!strcmp(cmd, "wbench")) {
        rc = wbench(&sd, &spi);
    } else if (!strcmp(cmd, "bench")) {
        rc = bench_read(&sd, &spi, lba, count);
    } else if (!strcmp(cmd, "append")) {
        const char *local = argv[optind + 1];
        struct stat st;
        FILE *in = fopen(local, "rb");
        if (!in) {
            perror(local);
            rc = 1;
        } else if (fstat(fileno(in), &st) < 0 || !S_ISREG(st.st_mode) ||
                   (uint64_t)st.st_size > UINT32_MAX) {
            fprintf(stderr, "%s: not a regular file below 4 GiB\n", local);
            rc = 1;
        } else {
            fat16_t fs;
            rc = fat16_mount(&fs, &sd);
            if (!rc) rc = fat16_append(&fs, argv[optind + 2], file_read, in, (uint32_t)st.st_size);
        }
        if (in) fclose(in);
    } else if (!strcmp(cmd, "dump")) {
        static uint8_t big[64 * SD_BLOCK_SIZE];            /* 64 blocks per CMD18 */
        for (uint32_t i = 0; i < count && !rc; ) {
            uint32_t m = count - i < 64 ? count - i : 64;
            rc = sd_read_blocks(&sd, lba + i, m, big);
            if (!rc && fwrite(big, SD_BLOCK_SIZE, m, stdout) != m) rc = 1;
            i += m;
        }
        if (!rc) fprintf(stderr, "dumped %u blocks, LBA %u..%u\n", count, lba, lba + count - 1);
    } else if (!strcmp(cmd, "restore")) {
        static uint8_t big[64 * SD_BLOCK_SIZE];            /* 64 blocks per CMD25 */
        uint32_t n = 0;
        size_t got;
        while ((got = fread(big, 1, sizeof big, stdin)) > 0) {
            if (got % SD_BLOCK_SIZE) {
                fprintf(stderr, "input is not a multiple of 512 bytes\n");
                rc = 1;
                break;
            }
            uint32_t m = (uint32_t)(got / SD_BLOCK_SIZE);
            if ((rc = sd_write_blocks(&sd, lba + n, m, big)) != 0) break;
            n += m;
        }
        fprintf(stderr, "restored %u blocks, LBA %u..%u%s\n", n, lba, lba + n - 1,
                rc ? " (STOPPED by an error)" : "");
    } else if (!strcmp(cmd, "writetest")) {
        uint8_t orig[SD_BLOCK_SIZE], pat[SD_BLOCK_SIZE];
        for (int i = 0; i < SD_BLOCK_SIZE; i++) pat[i] = (uint8_t)(i * 7 + lba);

        /* Only ever write back data we actually read: if this fails,
         * orig is uninitialised and must not reach the card. */
        if (sd_read_block(&sd, lba, orig) < 0) {
            fprintf(stderr, "could not read LBA %u, nothing written\n", lba);
            rc = 1;
        } else {
            rc = sd_write_block(&sd, lba, pat)
              || sd_read_block(&sd, lba, buf);
            if (!rc) {
                int ok = !memcmp(buf, pat, sizeof buf);
                printf("LBA %u: pattern %s\n", lba, ok ? "verified" : "MISMATCH");
                rc = !ok;
            }
            if (sd_write_block(&sd, lba, orig) == 0) printf("LBA %u: original restored\n", lba);
            else { fprintf(stderr, "WARNING: failed to restore LBA %u\n", lba); rc = 1; }
        }
    } else {
        usage(argv[0]);
    }

    spi_close(&spi);
    return rc ? 1 : 0;
}
