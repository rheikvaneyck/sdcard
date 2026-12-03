/*
 * End-to-end tests for put, rm and check (lessons 11 and 12), without the card.
 *
 * - tests/fake_sd.c replaces the SD driver with a RAM disk,
 * - mkfs() below formats a tiny FAT16 volume into it,
 * - then files are created, deleted and the volume is deliberately damaged.
 */
#include "../src/fat16.h"
#include "../src/logbuf.h"
#include "fake_sd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

static FILE *rep;                         /* test report (stdout/stderr are muted) */
static int checks, fails;
#define CHECK(cond, ...) do {                                         \
        checks++;                                                     \
        if (!(cond)) {                                                \
            fails++;                                                  \
            fprintf(rep, "FAIL line %d: ", __LINE__);                 \
            fprintf(rep, __VA_ARGS__);                                \
            fprintf(rep, "\n");                                       \
        }                                                             \
    } while (0)

/* --- a tiny FAT16 volume: 4200 clusters of g_spc sectors (1 or 4) ---------- */
static uint32_t g_spc = 1;
#define PART_LBA     8
#define FAT_SECTORS  17                    /* (4200 + 2) * 2 bytes / 512, rounded up */
#define ROOT_SECTORS 32                    /* 512 entries * 32 bytes / 512 */
#define CLUSTERS     4200                  /* >= 4085, so it is FAT16 */
#define PART_SECTORS (1 + 2 * FAT_SECTORS + ROOT_SECTORS + CLUSTERS * g_spc)
#define IMG_BLOCKS   (PART_LBA + PART_SECTORS)
#define FAT1_LBA     (PART_LBA + 1)
#define ROOT_LBA     (FAT1_LBA + 2 * FAT_SECTORS)
#define DATA_LBA     (ROOT_LBA + ROOT_SECTORS)

static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, (uint16_t)v); w16(p + 2, (uint16_t)(v >> 16)); }

static void mkfs(uint8_t *img)
{
    memset(img, 0, (size_t)IMG_BLOCKS * 512);
    /* A real card's free clusters hold old data, not zeros. Fill the data
     * area with garbage so "forgot to clear a cluster" makes tests fail. */
    uint32_t x = 2463534242u;                  /* xorshift32: random-looking, repeatable */
    for (size_t i = (size_t)DATA_LBA * 512; i < (size_t)IMG_BLOCKS * 512; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        img[i] = (uint8_t)x;
    }

    uint8_t *pe = img + 446;               /* MBR, partition 1 */
    pe[4] = 0x06;                          /* FAT16 */
    w32(pe + 8, PART_LBA);
    w32(pe + 12, PART_SECTORS);
    img[510] = 0x55; img[511] = 0xAA;

    uint8_t *bs = img + PART_LBA * 512;    /* boot sector / BPB (lesson 8) */
    bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
    memcpy(bs + 3, "SDTOOL  ", 8);
    w16(bs + 11, 512);                     /* bytes per sector */
    bs[13] = (uint8_t)g_spc;               /* sectors per cluster */
    w16(bs + 14, 1);                       /* reserved sectors */
    bs[16] = 2;                            /* number of FATs */
    w16(bs + 17, ROOT_SECTORS * 16);       /* root entries */
    w16(bs + 19, PART_SECTORS);            /* total sectors (16 bit) */
    bs[21] = 0xF8;                         /* media */
    w16(bs + 22, FAT_SECTORS);
    bs[38] = 0x29;
    memcpy(bs + 43, "TESTVOLUME ", 11);
    memcpy(bs + 54, "FAT16   ", 8);
    bs[510] = 0x55; bs[511] = 0xAA;

    for (int f = 0; f < 2; f++) {          /* reserved entries 0 and 1 */
        uint8_t *fat = img + (FAT1_LBA + f * FAT_SECTORS) * 512;
        w16(fat, 0xFFF8);
        w16(fat + 2, 0xFFFF);
    }
}

/* raw access to FAT entries in the image (to damage it on purpose) */
static void set_fat(int copy, uint32_t c, uint16_t v)
{
    w16(fake_img + (size_t)(FAT1_LBA + copy * FAT_SECTORS) * 512 + c * 2, v);
}
static void set_fat_both(uint32_t c, uint16_t v) { set_fat(0, c, v); set_fat(1, c, v); }

/* --- helpers ------------------------------------------------------------- */

static sd_t dummy_sd;

static int mount(fat16_t *fs) { return fat16_mount(fs, &dummy_sd); }

static size_t file_read(void *ctx, uint8_t *buf, size_t n) { return fread(buf, 1, n, (FILE *)ctx); }
static int file_write(void *ctx, const uint8_t *buf, size_t n)
{
    return fwrite(buf, 1, n, (FILE *)ctx) == n ? 0 : -1;
}

static int put_in(fat16_t *fs, const char *dir, const char *name, const void *data, size_t len)
{
    FILE *in = fmemopen((void *)data, len ? len : 1, "rb");
    int rc = fat16_put(fs, dir, name, file_read, in, (uint32_t)len);
    fclose(in);
    return rc;
}
static int put_bytes(fat16_t *fs, const char *name, const void *data, size_t len)
{
    return put_in(fs, "/", name, data, len);
}

static uint32_t chain_len(fat16_t *fs, uint16_t c)
{
    uint32_t n = 0;
    while (c >= 2 && c < FAT16_EOC && n < 10000) {
        n++;
        if (fat16_next_cluster(fs, c, &c) < 0) break;
    }
    return n;
}

static int cat_equals(fat16_t *fs, const char *path, const void *data, size_t len)
{
    char *buf = NULL;
    size_t sz = 0;
    FILE *out = open_memstream(&buf, &sz);
    int rc = fat16_cat(fs, path, file_write, out);
    fclose(out);
    int eq = rc == 0 && sz == len && (len == 0 || memcmp(buf, data, len) == 0);
    free(buf);
    return eq;
}

static uint8_t g_work[65536 / 8];                  /* check's bitmap, from the caller */
static int run_check(fat16_t *fs, fat16_check_t *r)
{
    return fat16_check(fs, r, 0, g_work, sizeof g_work);
}
static int check_clean(fat16_t *fs, fat16_check_t *r) { return run_check(fs, r) == 0; }

/* --- stack painting (lesson 16) -------------------------------------------
 * Run fn on a stack filled with 0xA5, then see how much of it was overwritten.
 * That is the deepest the stack ever got: the number a microcontroller needs. */
enum { STK_SZ = 256 * 1024 };
static uint8_t g_stk[STK_SZ] __attribute__((aligned(64)));
struct job { int (*fn)(void); int rc; size_t used; };

/* The real stack pointer (lesson 19: not the address of a local variable). */
static inline uintptr_t current_sp(void)
{
    uintptr_t sp;
#if defined(__aarch64__) || defined(__arm__)
    __asm volatile("mov %0, sp" : "=r"(sp));
#elif defined(__x86_64__)
    __asm volatile("mov %%rsp, %0" : "=r"(sp));
#else
    sp = (uintptr_t)__builtin_frame_address(0);
#endif
    return sp;
}

/* Repaint everything below the CURRENT stack pointer: the thread library ran
 * helpers at this depth before calling us. noinline + no calls while painting,
 * so no live frame lies in the painted area (lesson 19). */
static uintptr_t __attribute__((noinline)) paint_below_sp(void)
{
    uintptr_t sp = current_sp();
    volatile uint8_t *p = g_stk;
    for (uintptr_t i = 0; i < sp - 64 - (uintptr_t)g_stk; i++) p[i] = 0xA5;
    return sp;
}

/* Measure INSIDE the thread, right after fn returns: the thread library's
 * own exit code may reach deeper than a small fn and would hide it. */
static void *job_thunk(void *p)
{
    struct job *j = p;
    uintptr_t sp = paint_below_sp();
    j->rc = j->fn();
    size_t i = 0;
    while (i < STK_SZ && g_stk[i] == 0xA5) i++;     /* the stack grows down */
    j->used = (size_t)(sp - (uintptr_t)(g_stk + i));
    return NULL;
}

static size_t stack_used(int (*fn)(void), int *rc)
{
    uint8_t *stk = g_stk;
    enum { SZ = STK_SZ };
    memset(stk, 0xA5, SZ);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstack(&a, stk, SZ);
    struct job j = { fn, -1, 0 };
    pthread_t t;
    if (pthread_create(&t, &a, job_thunk, &j) != 0) { *rc = -1; return 0; }
    pthread_join(t, NULL);
    pthread_attr_destroy(&a);
    *rc = j.rc;
    return j.used;
}

static fat16_t *g_fs;
static const char *g_csv = "zeit;wert\n1;42\n";
static char g_data[3000];
static int op_empty(void) { return 0; }
static int op_mount(void) { return mount(g_fs); }
static int op_find(void)  { fat16_dirent_t d; return fat16_find(g_fs, "Messdaten 2026/Januar/werte.csv", &d); }
static int op_ls(void)    { return fat16_list(g_fs, "Messdaten 2026/Januar", 0); }
static int op_cat(void)   { return !cat_equals(g_fs, "Messdaten 2026/Januar/werte.csv", g_csv, strlen(g_csv)); }
static int op_put(void)   { return put_in(g_fs, "Messdaten 2026/Januar", "eine neue lange Datei.txt", g_data, sizeof g_data); }
static int op_mkdir(void) { return fat16_mkdir(g_fs, "Messdaten 2026/Februar"); }
static int op_rm(void)    { return fat16_rm(g_fs, "Messdaten 2026/Januar/eine neue lange Datei.txt"); }
static int op_rmdir(void) { return fat16_rmdir(g_fs, "Messdaten 2026/Februar"); }
static int op_check(void) { fat16_check_t r; return run_check(g_fs, &r) != 0; }

/* rank of an LBA: 0 = data, 1 = FAT, 2 = directory */
static int region(uint32_t lba)
{
    if (lba >= DATA_LBA) return 0;
    if (lba >= ROOT_LBA) return 2;
    return 1;
}

/* Were the writes since `from` done in the order a, then b, then c? */
static int writes_in_order(uint32_t from, const int order[3])
{
    int pos = 0;
    for (uint32_t i = from; i < fake_nwrites; i++) {
        int reg = region(fake_write_log[i]);
        while (pos < 3 && order[pos] != reg) pos++;
        if (pos == 3) return 0;            /* went back to an earlier region */
    }
    return 1;
}

/* ---- lesson 18 ---------------------------------------------------------- */
static int append_bytes(fat16_t *fs, const char *path, const void *data, size_t len)
{
    FILE *in = fmemopen((void *)data, len ? len : 1, "rb");
    int rc = fat16_append(fs, path, file_read, in, (uint32_t)len);
    fclose(in);
    return rc;
}

static char g_pat[2000];                 /* test data */
static char g_old[4096], g_new[4096];    /* log.csv before / after the crash-tested append */
static size_t g_old_len, g_new_len;

/* The three operations that are crash-tested. */
static void crash_op(fat16_t *fs, int kind)
{
    if (kind == 0) put_bytes(fs, "neu.bin", g_pat, 1500);
    if (kind == 1) append_bytes(fs, "log.csv", g_pat, 700);
    if (kind == 2) fat16_rm(fs, "log.csv");
}

/* ---- lesson 19 ---------------------------------------------------------- */
/* Read a whole file into dst; returns its size, or -1 if it doesn't exist. */
static long cat_into(fat16_t *fs, const char *path, char *dst, size_t cap)
{
    char *buf = NULL;
    size_t sz = 0;
    FILE *out = open_memstream(&buf, &sz);
    int rc = fat16_cat(fs, path, file_write, out);
    fclose(out);
    long n = (rc == 0 && sz <= cap) ? (long)sz : -1;
    if (n > 0) memcpy(dst, buf, sz);
    free(buf);
    return n;
}

/* How often was the most-written sector written in log entries [from, to)? */
static uint32_t hottest(uint32_t from, uint32_t to)
{
    static uint32_t lba[512], cnt[512];
    uint32_t nu = 0, best = 0;
    for (uint32_t i = from; i < to && i < 8192; i++) {
        uint32_t k = 0;
        while (k < nu && lba[k] != fake_write_log[i]) k++;
        if (k == nu && nu < 512) { lba[nu] = fake_write_log[i]; cnt[nu++] = 0; }
        if (k < nu && ++cnt[k] > best) best = cnt[k];
    }
    return best;
}

int main(void)
{
    /* report on the real stderr, mute everything the library prints */
    rep = fdopen(dup(2), "w");
    setvbuf(rep, NULL, _IONBF, 0);
    if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) return 2;

    fake_blocks = IMG_BLOCKS;
    fake_img = malloc((size_t)IMG_BLOCKS * 512);
    uint8_t *base = malloc((size_t)IMG_BLOCKS * 512);
    fat16_t fs;
    fat16_check_t r;

    /* 1. a fresh volume mounts and is clean */
    mkfs(fake_img);
    CHECK(mount(&fs) == 0, "mount fresh volume");
    CHECK(fs.cluster_count == CLUSTERS, "cluster count %u", fs.cluster_count);
    CHECK(check_clean(&fs, &r) && r.files == 0, "fresh volume clean");

    /* 2. put: small, multi-cluster with long name, empty */
    const char *hello = "Hallo, Karte!\n";
    static char big[2000];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (char)('a' + i % 26);

    CHECK(put_bytes(&fs, "hello.txt", hello, strlen(hello)) == 0, "put hello.txt");
    uint32_t w0 = fake_nwrites;
    CHECK(put_bytes(&fs, "Grüße vom Pi.txt", big, sizeof big) == 0, "put long name");
    static const int create_order[3] = { 0, 1, 2 };         /* data, FAT, directory */
    CHECK(writes_in_order(w0, create_order), "put writes data -> FAT -> directory");
    CHECK(put_bytes(&fs, "EMPTY.TXT", "", 0) == 0, "put empty file");

    CHECK(cat_equals(&fs, "hello.txt", hello, strlen(hello)), "read back hello.txt");
    CHECK(cat_equals(&fs, "grüße vom pi.txt", big, sizeof big), "read back long-name file");
    CHECK(cat_equals(&fs, "EMPTY.TXT", "", 0), "read back empty file");
    CHECK(check_clean(&fs, &r), "clean after put");
    CHECK(r.files == 3 && r.used_clusters == 1 + 4, "3 files, 5 clusters (got %u, %u)",
          r.files, r.used_clusters);

    /* 3. refusals must not write a single block */
    w0 = fake_nwrites;
    CHECK(put_bytes(&fs, "HELLO.TXT", "x", 1) != 0, "duplicate name refused (any case)");
    CHECK(put_bytes(&fs, "bad:name.txt", "x", 1) != 0, "invalid name refused");
    static char huge[3 * 1024 * 1024];                      /* more than 4200 * 512 */
    CHECK(put_bytes(&fs, "huge.bin", huge, sizeof huge) != 0, "card full refused");
    CHECK(fat16_rm(&fs, "nope.txt") != 0, "rm of missing file refused");
    CHECK(fake_nwrites == w0, "refusals wrote %u blocks", fake_nwrites - w0);

    memcpy(base, fake_img, (size_t)IMG_BLOCKS * 512);       /* snapshot for step 5 */

    /* 4. rm: directory first, then FAT; clusters and all entries freed */
    fat16_dirent_t d;
    CHECK(fat16_find(&fs, "Grüße vom Pi.txt", &d) == 0 && d.nslots == 3, "long name uses 3 entries");
    uint16_t first = d.first_cluster;
    w0 = fake_nwrites;
    CHECK(fat16_rm(&fs, "Grüße vom Pi.txt") == 0, "rm long-name file");
    static const int delete_order[3] = { 2, 1, 0 };         /* directory, FAT */
    CHECK(writes_in_order(w0, delete_order), "rm writes directory -> FAT");
    for (int i = 0; i < d.nslots; i++)
        CHECK(fake_img[(size_t)d.slots[i].lba * 512 + d.slots[i].off] == 0xE5,
              "entry %d marked 0xE5", i);
    for (uint16_t c = first; c < first + 4; c++) {
        uint16_t v = 1;
        fat16_next_cluster(&fs, c, &v);
        CHECK(v == FAT16_FREE, "cluster %u freed", c);
    }
    CHECK(fat16_find(&fs, "Grüße vom Pi.txt", &d) != 0, "file is gone");
    CHECK(check_clean(&fs, &r) && r.files == 2 && r.used_clusters == 1, "clean after rm");
    CHECK(put_bytes(&fs, "again.txt", big, sizeof big) == 0 && check_clean(&fs, &r),
          "freed space and entries can be reused");

    /* 5. damage the volume on purpose; check must find exactly that.
     *    In the snapshot: hello.txt = cluster 2, the long-name file = 3,4,5,6. */
#define DAMAGE(what)  do { memcpy(fake_img, base, (size_t)IMG_BLOCKS * 512); what; mount(&fs); \
                           run_check(&fs, &r); } while (0)

    DAMAGE(set_fat_both(100, 0xFFFF));
    CHECK(r.lost_clusters == 1 && r.broken_chains == 0, "lost cluster found (%u)", r.lost_clusters);

    DAMAGE(set_fat(1, 100, 0xFFFF));
    CHECK(r.fat_mismatch == 1 && r.lost_clusters == 0, "FAT copies differ (%u)", r.fat_mismatch);

    DAMAGE(set_fat_both(4, 0x0000));                        /* 3 -> 4 -> (free!) */
    CHECK(r.broken_chains == 1 && r.lost_clusters == 2, "broken chain + 2 lost (%u, %u)",
          r.broken_chains, r.lost_clusters);
    CHECK(fat16_rm(&fs, "Grüße vom Pi.txt") != 0, "rm refuses a damaged chain");

    DAMAGE(set_fat_both(2, 4));                             /* hello.txt runs into the other file */
    CHECK(r.cross_linked == 1, "cross-link found (%u)", r.cross_linked);

    DAMAGE(set_fat_both(6, 3));                             /* last cluster points to the first */
    CHECK(r.broken_chains == 1, "loop found (%u)", r.broken_chains);

    DAMAGE({
        fat16_t f2; fat16_dirent_t h;
        mount(&f2); fat16_find(&f2, "hello.txt", &h);
        fat16_slot_t s = h.slots[h.nslots - 1];
        w32(fake_img + (size_t)s.lba * 512 + s.off + 28, 5000);   /* size field */
    });
    CHECK(r.size_mismatch == 1, "size mismatch found (%u)", r.size_mismatch);

    /* 6. lesson 13: mkdir, rmdir, growing directories (fresh volume) */
    mkfs(fake_img);
    mount(&fs);
    w0 = fake_nwrites;
    CHECK(fat16_mkdir(&fs, "Messdaten 2026") == 0, "mkdir with long name");
    CHECK(writes_in_order(w0, create_order), "mkdir writes data -> FAT -> directory");
    fat16_dirent_t md, dot, dotdot, jan, jdd;
    CHECK(fat16_find(&fs, "Messdaten 2026", &md) == 0 && (md.attr & FAT_ATTR_DIRECTORY),
          "new directory found");
    CHECK(fat16_find(&fs, "Messdaten 2026/.", &dot) == 0 && dot.first_cluster == md.first_cluster,
          "'.' points to the directory itself");
    CHECK(fat16_find(&fs, "Messdaten 2026/..", &dotdot) == 0 && dotdot.first_cluster == 0,
          "'..' of a top-level directory is 0 (root)");
    CHECK(fat16_mkdir(&fs, "messdaten 2026/Januar/") == 0, "nested mkdir (any case, trailing /)");
    CHECK(fat16_find(&fs, "Messdaten 2026/Januar", &jan) == 0 &&
          fat16_find(&fs, "Messdaten 2026/Januar/..", &jdd) == 0 &&
          jdd.first_cluster == md.first_cluster, "nested '..' points to the parent");
    w0 = fake_nwrites;
    CHECK(fat16_mkdir(&fs, "Messdaten 2026") != 0, "duplicate mkdir refused");
    CHECK(fat16_mkdir(&fs, "nope/x") != 0, "mkdir in a missing parent refused");
    CHECK(fake_nwrites == w0, "refused mkdirs wrote nothing");

    const char *csv = "zeit;wert\n1;42\n";
    CHECK(put_in(&fs, "Messdaten 2026/Januar", "werte.csv", csv, strlen(csv)) == 0,
          "put into nested directory");
    CHECK(cat_equals(&fs, "Messdaten 2026/Januar/werte.csv", csv, strlen(csv)), "read it back");
    CHECK(check_clean(&fs, &r) && r.dirs == 2 && r.files == 1, "clean: 2 dirs, 1 file");

    /* growing: 1 sector per cluster = 16 entries. "Messdaten 2026" holds
     * ".", "..", "Januar" (LFN + 8.3) = 4 slots. F01..F10 make 14: 2 left. */
    char nm[32];
    for (int i = 1; i <= 10; i++) {
        snprintf(nm, sizeof nm, "F%02d.TXT", i);
        put_in(&fs, "Messdaten 2026", nm, "x", 1);
    }
    CHECK(chain_len(&fs, md.first_cluster) == 1, "still 1 cluster with 14 entries");
    w0 = fake_nwrites;
    CHECK(put_in(&fs, "Messdaten 2026", "lange Datei 1.txt", "abc", 3) == 0,
          "3-entry name with only 2 free slots");
    CHECK(chain_len(&fs, md.first_cluster) == 2, "directory grew to 2 clusters");
    fat16_dirent_t ld;
    uint16_t c2 = 0;
    fat16_next_cluster(&fs, md.first_cluster, &c2);
    uint32_t grow_lba = fat16_cluster_lba(&fs, c2);
    CHECK(fat16_find(&fs, "Messdaten 2026/lange Datei 1.txt", &ld) == 0 && ld.nslots == 3 &&
          ld.slots[0].lba != grow_lba && ld.slots[2].lba == grow_lba,
          "free slots at the end used first, 8.3 entry in the new cluster");
    CHECK(cat_equals(&fs, "Messdaten 2026/lange Datei 1.txt", "abc", 3), "read it back");
    int i_zero = -1, i_fat_first = -1, i_fat_last = -1, publish_last = 1;
    for (uint32_t i = w0; i < fake_nwrites; i++) {
        uint32_t l = fake_write_log[i];
        if (l == grow_lba && i_zero < 0 && i_fat_first < 0) i_zero = (int)i;
        if (l >= FAT1_LBA && l < ROOT_LBA) {
            if (i_fat_first < 0) i_fat_first = (int)i;
            i_fat_last = (int)i;
        }
    }
    for (uint32_t i = (uint32_t)i_fat_last + 1; i < fake_nwrites; i++)
        if (fake_write_log[i] != ld.slots[0].lba && fake_write_log[i] != grow_lba) publish_last = 0;
    CHECK(i_zero >= 0 && i_zero < i_fat_first && publish_last,
          "growth order: zero new cluster -> FAT -> entries");
    CHECK(check_clean(&fs, &r) && r.files == 12 && r.dirs == 2, "clean after growing");

    FILE *imgf = fopen("build/test_fs.img", "wb");          /* for an independent check */
    if (imgf) { fwrite(fake_img, 512, IMG_BLOCKS, imgf); fclose(imgf); }

    /* the root directory has a fixed size: 512 - 3 used = 509 more entries */
    int made = 0;
    for (;;) {
        snprintf(nm, sizeof nm, "R%03d.TXT", made);
        w0 = fake_nwrites;
        if (put_bytes(&fs, nm, "", 0) != 0 || made > 600) break;
        made++;
    }
    CHECK(made == 509, "root holds 509 more entries (got %d)", made);
    CHECK(fake_nwrites == w0, "full root: nothing written");

    /* rmdir */
    w0 = fake_nwrites;
    CHECK(fat16_rmdir(&fs, "Messdaten 2026/Januar") != 0, "rmdir refuses a non-empty directory");
    CHECK(fat16_rm(&fs, "Messdaten 2026/Januar") != 0, "rm refuses a directory");
    CHECK(fat16_rmdir(&fs, "Messdaten 2026/Januar/werte.csv") != 0, "rmdir refuses a file");
    CHECK(fat16_rmdir(&fs, "/") != 0, "rmdir refuses the root");
    CHECK(fat16_rmdir(&fs, "Messdaten 2026/Januar/..") != 0, "rmdir refuses '..'");
    CHECK(fake_nwrites == w0, "refused removals wrote nothing");

    CHECK(fat16_rm(&fs, "Messdaten 2026/Januar/werte.csv") == 0, "rm the file inside");
    w0 = fake_nwrites;
    CHECK(fat16_rmdir(&fs, "Messdaten 2026/Januar") == 0, "rmdir the now empty directory");
    /* Januar's entry lives in its PARENT's cluster (data area), so the
     * region test can't be used: check against the entry's own sectors. */
    int seen_fat = 0, order_ok = 1;
    for (uint32_t i = w0; i < fake_nwrites; i++) {
        uint32_t l = fake_write_log[i];
        int is_fat = l >= FAT1_LBA && l < ROOT_LBA, is_entry = 0;
        for (int k = 0; k < jan.nslots; k++) if (l == jan.slots[k].lba) is_entry = 1;
        if (is_fat) seen_fat = 1;
        else if (!is_entry || seen_fat) order_ok = 0;   /* only entries, and only before the FAT */
    }
    CHECK(order_ok && seen_fat, "rmdir writes directory entry -> FAT");
    uint16_t v = 1;
    fat16_next_cluster(&fs, jan.first_cluster, &v);
    CHECK(v == FAT16_FREE && fat16_find(&fs, "Messdaten 2026/Januar", &d) != 0,
          "its cluster is free and it is gone");
    for (int i = 1; i <= 10; i++) {
        snprintf(nm, sizeof nm, "Messdaten 2026/F%02d.TXT", i);
        fat16_rm(&fs, nm);
    }
    fat16_rm(&fs, "Messdaten 2026/lange Datei 1.txt");
    CHECK(fat16_rmdir(&fs, "Messdaten 2026") == 0, "rmdir a grown directory");
    CHECK(check_clean(&fs, &r) && r.dirs == 0 && r.used_clusters == 0,
          "clean, nothing used (dirs %u, used %u)", r.dirs, r.used_clusters);

    /* 7. 4-sector clusters: a new directory cluster must be zeroed BEYOND its
     *    first sector, or old data appears as entries once sector 0 is full. */
    g_spc = 4;
    fake_blocks = IMG_BLOCKS;
    fake_img = realloc(fake_img, (size_t)IMG_BLOCKS * 512);
    mkfs(fake_img);
    CHECK(mount(&fs) == 0 && fs.sectors_per_cluster == 4, "mount 4-sector-cluster volume");
    CHECK(fat16_mkdir(&fs, "D") == 0, "mkdir D");
    for (int i = 0; i < 20; i++) {                  /* 2 + 20 entries > 16 per sector */
        snprintf(nm, sizeof nm, "G%02d.TXT", i);
        put_in(&fs, "D", nm, "y", 1);
    }
    CHECK(check_clean(&fs, &r) && r.files == 20 && r.dirs == 1,
          "20 files spill into sector 2 of the cluster (files %u)", r.files);

    /* 8. stack high-water marks (lesson 16) */
    g_fs = &fs;
    mount(&fs);
    fat16_mkdir(&fs, "Messdaten 2026");
    fat16_mkdir(&fs, "Messdaten 2026/Januar");
    put_in(&fs, "Messdaten 2026/Januar", "werte.csv", g_csv, strlen(g_csv));
    static const struct { const char *name; int (*fn)(void); } ops[] = {
        { "(empty function)", op_empty }, { "mount", op_mount },
        { "find a/b/c", op_find }, { "ls", op_ls }, { "cat", op_cat },
        { "put (long name)", op_put }, { "mkdir", op_mkdir }, { "rm", op_rm },
        { "rmdir", op_rmdir }, { "check", op_check },
    };
    int src = 0;
    size_t worst = 0;
    fprintf(rep, "stack used per operation (bytes):\n");
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        size_t u = stack_used(ops[i].fn, &src);
        if (u > worst) worst = u;
        fprintf(rep, "  %-16s %6zu\n", ops[i].name, u);
        CHECK(src == 0, "%s succeeded under stack measurement", ops[i].name);
    }
    fprintf(rep, "  %-16s %6zu\n", "WORST", worst);

    /* 9. lesson 18: append (fresh volume, 1 sector per cluster) */
    g_spc = 1;
    fake_blocks = IMG_BLOCKS;
    mkfs(fake_img);
    mount(&fs);
    for (size_t i = 0; i < sizeof g_pat; i++) g_pat[i] = (char)('A' + i % 23);
    static char exp[4096];
    size_t el = 0;
#define EXPECT_ADD(p, n) do { memcpy(exp + el, (p), (n)); el += (n); } while (0)

    CHECK(put_bytes(&fs, "log.csv", "header\n", 7) == 0, "create log.csv");
    EXPECT_ADD("header\n", 7);
    w0 = fake_nwrites;
    CHECK(append_bytes(&fs, "log.csv", g_pat, 10) == 0, "append 10 bytes into the same sector");
    EXPECT_ADD(g_pat, 10);
    CHECK(cat_equals(&fs, "log.csv", exp, el), "content after the first append");
    CHECK(writes_in_order(w0, create_order), "small append: data -> directory");
    w0 = fake_nwrites;
    CHECK(append_bytes(&fs, "log.csv", g_pat, 1200) == 0, "append 1200 bytes: tail + 2 new clusters");
    EXPECT_ADD(g_pat, 1200);
    CHECK(writes_in_order(w0, create_order), "big append: data -> FAT -> directory");
    fat16_dirent_t lg;
    CHECK(fat16_find(&fs, "log.csv", &lg) == 0 && lg.size == 1217 &&
          chain_len(&fs, lg.first_cluster) == 3, "1217 bytes in 3 clusters");
    CHECK(append_bytes(&fs, "log.csv", g_pat, 319) == 0, "append exactly to a cluster boundary");
    EXPECT_ADD(g_pat, 319);
    CHECK(fat16_find(&fs, "log.csv", &lg) == 0 && lg.size == 1536 &&
          chain_len(&fs, lg.first_cluster) == 3, "1536 bytes still 3 clusters");
    CHECK(append_bytes(&fs, "log.csv", g_pat + 7, 1) == 0, "append 1 byte after the boundary");
    EXPECT_ADD(g_pat + 7, 1);
    CHECK(fat16_find(&fs, "log.csv", &lg) == 0 && chain_len(&fs, lg.first_cluster) == 4,
          "a 4th cluster for 1 byte");
    CHECK(cat_equals(&fs, "log.csv", exp, el), "full content after 5 appends");

    CHECK(put_bytes(&fs, "EMPTY.TXT", "", 0) == 0 && append_bytes(&fs, "EMPTY.TXT", "12345", 5) == 0 &&
          cat_equals(&fs, "EMPTY.TXT", "12345", 5), "append to an empty file (gets its first cluster)");
    CHECK(fat16_mkdir(&fs, "Messdaten 2026") == 0 &&
          put_in(&fs, "Messdaten 2026", "Tageswerte März.csv", "a\n", 2) == 0 &&
          append_bytes(&fs, "messdaten 2026/tageswerte märz.csv", "b\n", 2) == 0 &&
          cat_equals(&fs, "Messdaten 2026/Tageswerte März.csv", "a\nb\n", 4),
          "append to a long-named file in a subdirectory");
    w0 = fake_nwrites;
    CHECK(append_bytes(&fs, "Messdaten 2026", "x", 1) != 0, "append to a directory refused");
    CHECK(append_bytes(&fs, "nope.txt", "x", 1) != 0, "append to a missing file refused");
    CHECK(append_bytes(&fs, "log.csv", "", 0) == 0, "append of 0 bytes does nothing");
    CHECK(fake_nwrites == w0, "refusals wrote nothing");
    CHECK(check_clean(&fs, &r), "clean after all appends");

    FILE *af = fopen("build/test_append.img", "wb");        /* for the kernel check */
    if (af) { fwrite(fake_img, 512, IMG_BLOCKS, af); fclose(af); }
    af = fopen("build/expect_log.csv", "wb");
    if (af) { fwrite(exp, 1, el, af); fclose(af); }

    /* 10. crash injection: "lose power" after every single write of an operation */
    memcpy(base, fake_img, (size_t)IMG_BLOCKS * 512);
    memcpy(g_old, exp, el);
    g_old_len = el;
    memcpy(g_new, exp, el);
    memcpy(g_new + el, g_pat, 700);
    g_new_len = el + 700;
    static const char *op_name[] = { "put", "append", "rm" };
    for (int kind = 0; kind < 3; kind++) {
        memcpy(fake_img, base, (size_t)IMG_BLOCKS * 512);   /* count an undisturbed run */
        mount(&fs);
        uint32_t before = fake_nwrites;
        crash_op(&fs, kind);
        uint32_t total = fake_nwrites - before;
        int all_safe = 1, rolled_back = 0;
        for (uint32_t cut = 0; cut <= total; cut++) {
            memcpy(fake_img, base, (size_t)IMG_BLOCKS * 512);
            mount(&fs);
            fake_fail_after = (int32_t)cut;                   /* power fails after `cut` writes */
            crash_op(&fs, kind);
            fake_fail_after = -1;
            mount(&fs);                                       /* "reboot": nothing cached */
            run_check(&fs, &r);
            int fs_ok = r.cross_linked == 0 && r.broken_chains == 0;
            int file_ok = 0;
            if (kind == 0)
                file_ok = fat16_find(&fs, "neu.bin", &d) != 0 || cat_equals(&fs, "neu.bin", g_pat, 1500);
            if (kind == 2)
                file_ok = fat16_find(&fs, "log.csv", &d) != 0 || cat_equals(&fs, "log.csv", g_old, g_old_len);
            if (kind == 1) {
                int was_old = cat_equals(&fs, "log.csv", g_old, g_old_len);
                file_ok = was_old || cat_equals(&fs, "log.csv", g_new, g_new_len);
                if (was_old) {                                /* the append is simply retried */
                    if (r.size_mismatch) rolled_back++;
                    file_ok = append_bytes(&fs, "log.csv", g_pat, 700) == 0 &&
                              cat_equals(&fs, "log.csv", g_new, g_new_len) &&
                              run_check(&fs, &r) >= 0 && r.size_mismatch == 0 &&
                              r.cross_linked == 0 && r.broken_chains == 0;
                }
            }
            if (!fs_ok || !file_ok) {
                all_safe = 0;
                fprintf(rep, "  %s: power cut after %u of %u writes: fs_ok %d file_ok %d\n",
                        op_name[kind], cut, total, fs_ok, file_ok);
            }
        }
        fprintf(rep, "crash injection: %-6s %2u writes, %2u power cuts, all safe: %s%s\n",
                op_name[kind], total, total + 1, all_safe ? "yes" : "NO",
                kind == 1 ? (rolled_back ? " (unfinished append rolled back)" : "") : "");
        CHECK(all_safe, "%s survives a power cut after any of its %u writes", op_name[kind], total);
        if (kind == 1) CHECK(rolled_back > 0, "the roll-back path was exercised (%d)", rolled_back);
    }

    /* 11. lesson 19: buffered logging */
    g_spc = 1;
    fake_blocks = IMG_BLOCKS;
    mkfs(fake_img);
    mount(&fs);
    fake_nwrites = 0;                                   /* the write log restarts here */
    static char lx[32768];                              /* expected file content */
    static size_t lx_at[1001];                          /* its length after header + i lines */
    const char *hdr = "n;value\n";
    size_t lxn = strlen(hdr);
    memcpy(lx, hdr, lxn);
    lx_at[0] = lxn;
    char ln[32];
    for (int i = 0; i < 1000; i++) {
        snprintf(ln, sizeof ln, "%d;%d\n", i, (i * 37) % 1000);
        memcpy(lx + lxn, ln, strlen(ln));
        lxn += strlen(ln);
        lx_at[i + 1] = lxn;
    }

    /* A: one append per line (lesson 18) */
    CHECK(put_bytes(&fs, "a.csv", hdr, strlen(hdr)) == 0, "create a.csv");
    uint32_t wa = fake_nwrites;
    for (int i = 0; i < 1000; i++) {
        snprintf(ln, sizeof ln, "%d;%d\n", i, (i * 37) % 1000);
        append_bytes(&fs, "a.csv", ln, strlen(ln));
    }
    uint32_t wA = fake_nwrites - wa, hotA = hottest(wa, fake_nwrites);
    CHECK(cat_equals(&fs, "a.csv", lx, lxn), "unbuffered: content of 1000 lines");

    /* B: buffered, flush only when full */
    static logbuf_t lb;
    uint32_t wb = fake_nwrites;
    CHECK(logbuf_open(&lb, &fs, "b.csv", hdr, 0) == 0, "logbuf_open creates b.csv");
    for (int i = 0; i < 1000; i++) {
        snprintf(ln, sizeof ln, "%d;%d\n", i, (i * 37) % 1000);
        logbuf_line(&lb, ln, (uint32_t)i * 100);
    }
    CHECK(logbuf_flush(&lb) == 0, "final flush");
    uint32_t wB = fake_nwrites - wb, hotB = hottest(wb, fake_nwrites);
    CHECK(cat_equals(&fs, "b.csv", lx, lxn), "buffered: identical content");
    CHECK(wB * 10 < wA, "buffering cuts block writes more than 10x (%u vs %u)", wB, wA);
    fprintf(rep, "1000 lines (%zu bytes): unbuffered %u block writes (%.2f/line, hottest sector %ux),\n"
                 "                        buffered %u (%.2f/line, hottest %ux), %u flushes\n",
            lxn, wA, wA / 1000.0, hotA, wB, wB / 1000.0, hotB, lb.flushes);

    /* C: age limit, one line per second, nothing may wait 5 s; also across the wraparound */
    static const uint32_t t0s[2] = { 0, 0xFFFFC000u };  /* the second run wraps after 16 s */
    for (int run = 0; run < 2; run++) {
        int age_ok = 1;
        CHECK(logbuf_open(&lb, &fs, run ? "d.csv" : "c.csv", hdr, 5000) == 0, "open age-limited log");
        for (uint32_t i = 0; i < 60; i++) {
            uint32_t now = t0s[run] + i * 1000;
            snprintf(ln, sizeof ln, "%u;%u\n", i, now);
            logbuf_line(&lb, ln, now);
            if (lb.len > 0 && now - lb.first_ms >= 5000) age_ok = 0;
        }
        CHECK(age_ok, "%s: no line waits 5 s or longer in RAM", run ? "wrapping clock" : "clock");
        CHECK(lb.flushes == 10, "%s: a flush every 6 lines (%u flushes)",
              run ? "wrapping clock" : "clock", lb.flushes);
        logbuf_flush(&lb);
    }

    /* D: crash injection: the file must always end with a whole line, be a
     *    prefix of what was logged, and lose at most one buffer. */
    memcpy(base, fake_img, (size_t)IMG_BLOCKS * 512);
    mount(&fs);
    uint32_t we = fake_nwrites;
    logbuf_open(&lb, &fs, "e.csv", hdr, 0);
    for (int i = 0; i < 300; i++) {
        snprintf(ln, sizeof ln, "%d;%d\n", i, (i * 37) % 1000);
        logbuf_line(&lb, ln, 0);
    }
    logbuf_flush(&lb);
    uint32_t total = fake_nwrites - we;
    int crash_ok = 1;
    size_t worst_loss = 0;
    static char got[32768];
    for (uint32_t cut = 0; cut <= total; cut++) {
        memcpy(fake_img, base, (size_t)IMG_BLOCKS * 512);
        mount(&fs);
        fake_fail_after = (int32_t)cut;
        size_t given = 0;                               /* bytes handed to the logger */
        if (logbuf_open(&lb, &fs, "e.csv", hdr, 0) == 0) {
            given = strlen(hdr);
            for (int i = 0; i < 300; i++) {             /* a power cut stops the program */
                snprintf(ln, sizeof ln, "%d;%d\n", i, (i * 37) % 1000);
                given += strlen(ln);
                if (logbuf_line(&lb, ln, 0) < 0) break;
            }
            if (given == lx_at[300]) logbuf_flush(&lb);
        }
        fake_fail_after = -1;
        mount(&fs);
        long n = cat_into(&fs, "e.csv", got, sizeof got);
        size_t have = n < 0 ? 0 : (size_t)n;
        int whole = 0;                                  /* ends exactly after a line? */
        for (int i = 0; i <= 300; i++) if (lx_at[i] == have) whole = 1;
        int prefix = memcmp(got, lx, have) == 0;
        size_t loss = given > have ? given - have : 0;
        if (loss > worst_loss) worst_loss = loss;
        run_check(&fs, &r);
        if (!(have == 0 || (whole && prefix)) || loss > LOGBUF_SIZE + 16 ||
            r.cross_linked || r.broken_chains) {
            crash_ok = 0;
            fprintf(rep, "  logger: power cut after %u of %u writes: %zu bytes, whole %d, prefix %d, loss %zu\n",
                    cut, total, have, whole, prefix, loss);
        }
    }
    /* E: a temporary card error must not lose anything: the data waits in RAM */
    mount(&fs);
    CHECK(logbuf_open(&lb, &fs, "f.csv", hdr, 0) == 0, "open f.csv");
    for (int i = 0; i < 20; i++) {
        snprintf(ln, sizeof ln, "%d;%d\n", i, (i * 37) % 1000);
        logbuf_line(&lb, ln, 0);
    }
    size_t waiting = lb.len;
    fake_fail_after = 0;                                /* the card refuses every write */
    int f1 = logbuf_flush(&lb);
    fake_fail_after = -1;                               /* ... and works again */
    CHECK(f1 < 0 && lb.len == waiting, "failed flush keeps its %zu bytes in RAM", waiting);
    CHECK(logbuf_flush(&lb) == 0 && cat_equals(&fs, "f.csv", lx, lx_at[20]),
          "the retry writes all 20 lines");

    fprintf(rep, "crash injection: logger %u writes, %u power cuts, file always ends on a whole line: %s,"
                 " worst loss %zu bytes\n", total, total + 1, crash_ok ? "yes" : "NO", worst_loss);
    CHECK(crash_ok, "buffered logger survives every power cut");

    fprintf(rep, "%d checks, %d failed\n", checks, fails);
    free(fake_img);
    free(base);
    return fails ? 1 : 0;
}
