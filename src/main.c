#include "fat16.h"
#include "sd.h"
#include "spi.h"
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
        "  rm <path>         WRITES: delete a file\n"
        "  check             check the file system for errors (read-only)\n"
        "  dump <lba> <n>    copy n raw blocks to stdout (backup: > image.img)\n"
        "  restore <lba>     WRITES: copy raw blocks from stdin to the card (< image.img)\n"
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
    int nnum = !strcmp(cmd, "dump") ? 2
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
    if ((!strcmp(cmd, "put") || !strcmp(cmd, "rm")) && optind + 1 >= argc) usage(argv[0]);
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
            else if (!strcmp(cmd, "cat"))  rc = fat16_cat(&fs, path, stdout);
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
            if (!rc) rc = fat16_put(&fs, dir, base, in, (uint32_t)st.st_size);
        }
        if (in) fclose(in);
    } else if (!strcmp(cmd, "rm") || !strcmp(cmd, "check")) {
        fat16_t fs;
        rc = fat16_mount(&fs, &sd);
        if (!rc && !strcmp(cmd, "rm")) {
            rc = fat16_rm(&fs, argv[optind + 1]);
        } else if (!rc) {
            fat16_check_t r;
            rc = fat16_check(&fs, &r, 1) != 0;          /* problems or error -> exit 1 */
        }
    } else if (!strcmp(cmd, "dump")) {
        for (uint32_t i = 0; i < count && !rc; i++) {
            rc = sd_read_block(&sd, lba + i, buf);
            if (!rc && fwrite(buf, 1, sizeof buf, stdout) != sizeof buf) rc = 1;
        }
        if (!rc) fprintf(stderr, "dumped %u blocks, LBA %u..%u\n", count, lba, lba + count - 1);
    } else if (!strcmp(cmd, "restore")) {
        uint32_t n = 0;
        while (fread(buf, 1, sizeof buf, stdin) == sizeof buf) {
            if ((rc = sd_write_block(&sd, lba + n, buf)) != 0) break;
            n++;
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
