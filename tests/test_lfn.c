/*
 * Unit tests for long file name decoding (lesson 10).
 * Runs on the Pi without the SD card: directory sectors are built in memory.
 *
 * Trick: we #include the .c file itself, so this test can call its
 * static (file-private) functions such as walk_sector and lfn_checksum.
 */
#include "../src/fat16.c"
#include <uchar.h>

static int checks, fails;
#define CHECK(cond, ...) do {                                         \
        checks++;                                                     \
        if (!(cond)) {                                                \
            fails++;                                                  \
            printf("FAIL line %d: ", __LINE__);                       \
            printf(__VA_ARGS__);                                      \
            printf("\n");                                             \
        }                                                             \
    } while (0)

/* Visitor that records every entry it is shown. */
struct seen { int n; fat16_dirent_t d[20]; };
static int collect(fat16_t *fs, const fat16_dirent_t *d, void *ctx)
{
    (void)fs;
    struct seen *s = ctx;
    if (s->n < 20) s->d[s->n++] = *d;
    return 0;
}

static size_t u16len(const char16_t *s) { size_t n = 0; while (s[n]) n++; return n; }

/* Write a short 8.3 entry (name11 = 11 chars, space padded). */
static void make_short(uint8_t *e, const char *name11, uint8_t attr)
{
    memset(e, 0, 32);
    memcpy(e, name11, 11);
    e[11] = attr;
}

/* Write the LFN pieces for `name` in on-disk order (last piece first),
 * as Windows would. Returns the number of 32-byte entries written. */
static int make_lfn(uint8_t *out, const char16_t *name, const char *short11)
{
    int len = (int)u16len(name);
    int n = (len + 12) / 13;
    uint8_t sum = lfn_checksum((const uint8_t *)short11);
    for (int i = 0; i < n; i++) {
        int seq = n - i;
        uint8_t *e = out + 32 * i;
        memset(e, 0, 32);
        e[0]  = (uint8_t)(seq | (i == 0 ? 0x40 : 0));
        e[11] = FAT_ATTR_LFN;
        e[13] = sum;
        for (int k = 0; k < 13; k++) {
            int idx = (seq - 1) * 13 + k;
            uint16_t ch = idx < len ? name[idx] : idx == len ? 0x0000 : 0xFFFF;
            e[lfn_offsets[k]]     = (uint8_t)ch;
            e[lfn_offsets[k] + 1] = (uint8_t)(ch >> 8);
        }
    }
    return n;
}

/* Walk a list of sectors with ONE shared LFN state, like walk_dir does. */
static void walk(uint8_t (*sec)[SD_BLOCK_SIZE], int nsec, struct seen *s)
{
    fat16_t fs = {0};
    lfn_state_t lfn = {0};
    memset(s, 0, sizeof *s);
    for (int i = 0; i < nsec; i++)
        if (walk_sector(&fs, sec[i], (uint32_t)i, 0, &lfn, collect, s)) break;
}

int main(void)
{
    static uint8_t sec[2][SD_BLOCK_SIZE];
    struct seen s;

    /* 1. checksum of a real 8.3 name: your card stores 0x72 for SYSTEM~1 */
    CHECK(lfn_checksum((const uint8_t *)"SYSTEM~1   ") == 0x72, "checksum SYSTEM~1");

    /* 2. the real first 5 entries of your card's root directory (LBA 600) */
    static const uint8_t real[] = {
        0x44,0x41,0x54,0x41,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x08,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0xf4,0x78,0x2e,0x4a,0x00,0x00,0x00,0x00,0x00,0x00,
        0x42,0x20,0x00,0x49,0x00,0x6e,0x00,0x66,0x00,0x6f,0x00,0x0f,0x00,0x72,0x72,0x00,
        0x6d,0x00,0x61,0x00,0x74,0x00,0x69,0x00,0x6f,0x00,0x00,0x00,0x6e,0x00,0x00,0x00,
        0x01,0x53,0x00,0x79,0x00,0x73,0x00,0x74,0x00,0x65,0x00,0x0f,0x00,0x72,0x6d,0x00,
        0x20,0x00,0x56,0x00,0x6f,0x00,0x6c,0x00,0x75,0x00,0x00,0x00,0x6d,0x00,0x65,0x00,
        0x53,0x59,0x53,0x54,0x45,0x4d,0x7e,0x31,0x20,0x20,0x20,0x16,0x00,0xad,0xf5,0x78,
        0x2e,0x4a,0x2e,0x4a,0x00,0x00,0xf6,0x78,0x2e,0x4a,0x02,0x00,0x00,0x00,0x00,0x00,
        0x44,0x41,0x54,0x41,0x4c,0x4f,0x47,0x20,0x54,0x58,0x54,0x00,0x00,0x00,0x00,0x08,
        0x21,0x28,0x2e,0x4a,0x00,0x00,0x00,0x08,0x21,0x28,0x04,0x00,0x10,0x00,0x00,0x00,
    };
    memset(sec, 0, sizeof sec);
    memcpy(sec[0], real, sizeof real);
    walk(sec, 1, &s);
    CHECK(s.n == 3, "real dir: expected 3 entries, got %d", s.n);
    CHECK(!strcmp(s.d[1].name, "SYSTEM~1"), "real dir: short name '%s'", s.d[1].name);
    CHECK(!strcmp(s.d[1].long_name, "System Volume Information"),
          "real dir: long name '%s'", s.d[1].long_name);
    CHECK(s.d[2].long_name[0] == '\0', "DATALOG.TXT must have no long name");

    /* 3. non-ASCII name split across a SECTOR BOUNDARY:
     *    14 filler entries, then 3 LFN pieces: 2 at the end of sector 0,
     *    1 at the start of sector 1, followed by the short entry. */
    const char16_t *gruss = u"Grüße aus Köln - Messwerte 2026.csv";   /* 35 chars, 3 pieces */
    static uint8_t tmp[4 * 32];
    memset(sec, 0, sizeof sec);
    for (int i = 0; i < 14; i++) {
        char nm[12];
        snprintf(nm, sizeof nm, "FILL%02d  TXT", i);
        make_short(sec[0] + 32 * i, nm, FAT_ATTR_ARCHIVE);
    }
    int n = make_lfn(tmp, gruss, "GRSEAU~1CSV");
    CHECK(n == 3, "35 chars need 3 pieces, got %d", n);
    memcpy(sec[0] + 32 * 14, tmp, 2 * 32);              /* pieces 3, 2 */
    memcpy(sec[1], tmp + 2 * 32, 32);                   /* piece 1     */
    make_short(sec[1] + 32, "GRSEAU~1CSV", FAT_ATTR_ARCHIVE);
    walk(sec, 2, &s);
    CHECK(s.n == 15, "boundary: expected 15 entries, got %d", s.n);
    CHECK(!strcmp(s.d[14].long_name, "Grüße aus Köln - Messwerte 2026.csv"),
          "boundary: long name '%s'", s.d[14].long_name);

    /* 4. wrong checksum: the pieces belong to a different short name */
    memset(sec, 0, sizeof sec);
    n = make_lfn(sec[0], u"Some long name.txt", "SOMELO~1TXT");
    make_short(sec[0] + 32 * n, "OTHER   TXT", 0);
    walk(sec, 1, &s);
    CHECK(s.n == 1 && s.d[0].long_name[0] == '\0', "checksum mismatch must drop long name");

    /* 5. orphaned pieces: LFN, then a deleted entry, then an unrelated file */
    memset(sec, 0, sizeof sec);
    n = make_lfn(sec[0], u"Orphan name.txt", "ORPHAN~1TXT");
    make_short(sec[0] + 32 * n, "\xE5RPHAN~1TXT", 0);   /* deleted */
    make_short(sec[0] + 32 * (n + 1), "NEXT    TXT", 0);
    walk(sec, 1, &s);
    CHECK(s.n == 1 && !strcmp(s.d[0].name, "NEXT.TXT") && s.d[0].long_name[0] == '\0',
          "orphaned pieces must not attach to the next file");

    /* 6. emoji = UTF-16 surrogate pair -> 4-byte UTF-8 */
    memset(sec, 0, sizeof sec);
    n = make_lfn(sec[0], u"\U0001F642 smile.txt", "SMILE~1 TXT");
    make_short(sec[0] + 32 * n, "SMILE~1 TXT", 0);
    walk(sec, 1, &s);
    CHECK(s.n == 1 && !strcmp(s.d[0].long_name, "\xF0\x9F\x99\x82 smile.txt"),
          "emoji: got '%s'", s.d[0].long_name);

    /* 7. exactly 13 chars: fills one piece, no 0x0000 terminator */
    memset(sec, 0, sizeof sec);
    n = make_lfn(sec[0], u"ABCDEFGHIJKLM", "ABCDEF~1   ");
    make_short(sec[0] + 32 * n, "ABCDEF~1   ", 0);
    walk(sec, 1, &s);
    CHECK(n == 1 && !strcmp(s.d[0].long_name, "ABCDEFGHIJKLM"),
          "13 chars: got '%s'", s.d[0].long_name);

    /* 8. path matching: long names match case-insensitively (ASCII) */
    CHECK(name_matches("System Volume Information", "system volume information", 25),
          "case-insensitive long name");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
