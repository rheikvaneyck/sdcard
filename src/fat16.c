/*
 * Minimal read-only FAT16 driver.
 * Reference: Microsoft "FAT: General Overview of On-Disk Format" (fatgen103).
 */
#include "fat16.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* FAT is a PC format: all multi-byte numbers are little-endian. */
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Copy a fixed-width, space-padded field into a C string, trimming spaces. */
static void copy_trim(char *dst, const uint8_t *src, size_t n)
{
    memcpy(dst, src, n);
    dst[n] = '\0';
    while (n > 0 && dst[n - 1] == ' ') dst[--n] = '\0';
}

/* ======================================================================
 * Lesson 8: mounting
 * ====================================================================== */

/* Step 1: find a FAT16 partition in the MBR. */
static int find_partition(sd_t *sd, uint32_t *lba)
{
    uint8_t b[SD_BLOCK_SIZE];
    if (sd_read_block(sd, 0, b) < 0) return -1;
    if (b[510] != 0x55 || b[511] != 0xAA) {
        fprintf(stderr, "block 0: no MBR signature\n");
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t *p = b + 446 + 16 * i;
        uint8_t type = p[4];
        if (type == 0x04 || type == 0x06 || type == 0x0E) {   /* FAT16 variants */
            *lba = le32(p + 8);
            return 0;
        }
    }
    fprintf(stderr, "no FAT16 partition (type 04/06/0E) in MBR\n");
    return -1;
}

/* Step 2+3: read the boot sector, parse the BPB, compute the layout. */
int fat16_mount(fat16_t *fs, sd_t *sd)
{
    memset(fs, 0, sizeof *fs);
    fs->sd = sd;
    fs->fat_cache_lba = UINT32_MAX;          /* cache empty */
    if (find_partition(sd, &fs->part_lba) < 0) return -1;

    uint8_t b[SD_BLOCK_SIZE];
    if (sd_read_block(sd, fs->part_lba, b) < 0) return -1;
    if (b[510] != 0x55 || b[511] != 0xAA) {
        fprintf(stderr, "boot sector: no 55 AA signature\n");
        return -1;
    }

    /* BIOS Parameter Block: offsets from the boot sector start */
    copy_trim(fs->oem, b + 3, 8);
    fs->bytes_per_sector    = le16(b + 11);
    fs->sectors_per_cluster = b[13];
    fs->reserved_sectors    = le16(b + 14);
    fs->num_fats            = b[16];
    fs->root_entries        = le16(b + 17);
    uint16_t total16        = le16(b + 19);
    fs->sectors_per_fat     = le16(b + 22);
    uint32_t total32        = le32(b + 32);
    fs->total_sectors       = total16 ? total16 : total32;
    copy_trim(fs->label,  b + 43, 11);
    copy_trim(fs->fstype, b + 54, 8);

    /* Sanity checks: refuse anything this simple driver can't handle. */
    if (fs->bytes_per_sector != SD_BLOCK_SIZE) {
        fprintf(stderr, "unsupported sector size %u\n", fs->bytes_per_sector);
        return -1;
    }
    if (fs->sectors_per_cluster == 0 || fs->num_fats == 0 || fs->sectors_per_fat == 0) {
        fprintf(stderr, "boot sector looks invalid\n");
        return -1;
    }

    /* Layout:  [reserved][FAT 1][FAT 2][root dir][data: cluster 2, 3, ...] */
    fs->fat_lba      = fs->part_lba + fs->reserved_sectors;
    fs->root_lba     = fs->fat_lba + (uint32_t)fs->num_fats * fs->sectors_per_fat;
    fs->root_sectors = ((uint32_t)fs->root_entries * 32 + SD_BLOCK_SIZE - 1) / SD_BLOCK_SIZE;
    fs->data_lba     = fs->root_lba + fs->root_sectors;

    uint32_t data_sectors = fs->total_sectors - (fs->data_lba - fs->part_lba);
    fs->cluster_count = data_sectors / fs->sectors_per_cluster;

    /* The cluster count, not the label, decides the FAT type. */
    if (fs->cluster_count < 4085 || fs->cluster_count >= 65525) {
        fprintf(stderr, "%u clusters: not FAT16 (FAT12 < 4085 <= FAT16 < 65525)\n",
                fs->cluster_count);
        return -1;
    }
    return 0;
}

uint32_t fat16_cluster_lba(const fat16_t *fs, uint16_t cluster)
{
    /* Clusters are numbered from 2; 0 and 1 are reserved. */
    return fs->data_lba + (uint32_t)(cluster - 2) * fs->sectors_per_cluster;
}

void fat16_print_info(const fat16_t *fs)
{
    printf("OEM name          : %s\n", fs->oem);
    printf("Label (boot sec.) : %s\n", fs->label);
    printf("FS type (label)   : %s\n", fs->fstype);
    printf("Bytes per sector  : %u\n", fs->bytes_per_sector);
    printf("Sectors/cluster   : %u (%u KiB clusters)\n",
           fs->sectors_per_cluster, fs->sectors_per_cluster / 2);
    printf("Reserved sectors  : %u\n", fs->reserved_sectors);
    printf("FATs              : %u x %u sectors\n", fs->num_fats, fs->sectors_per_fat);
    printf("Root entries      : %u (%u sectors)\n", fs->root_entries, fs->root_sectors);
    printf("Total sectors     : %u\n", fs->total_sectors);
    printf("Clusters          : %u\n", fs->cluster_count);
    printf("\nLayout (absolute LBA on the card):\n");
    printf("  boot sector     : %u\n", fs->part_lba);
    printf("  FAT 1           : %u\n", fs->fat_lba);
    printf("  root directory  : %u .. %u\n", fs->root_lba, fs->data_lba - 1);
    printf("  data (cluster 2): %u\n", fs->data_lba);
}

/* Turn the 11-byte "NAME    EXT" field into "NAME.EXT". */
static void format_83(char out[13], const uint8_t *e)
{
    char base[9], ext[4];
    copy_trim(base, e, 8);
    copy_trim(ext, e + 8, 3);
    if (ext[0]) snprintf(out, 13, "%s.%s", base, ext);
    else        snprintf(out, 13, "%s", base);
}

static void parse_entry(fat16_dirent_t *d, const uint8_t *e)
{
    format_83(d->name, e);
    d->long_name[0] = '\0';                /* filled in by walk_sector */
    d->deleted = (e[0] == 0xE5);
    if (d->deleted) d->name[0] = '?';      /* first letter is lost on delete */
    else if (e[0] == 0x05) d->name[0] = (char)0xE5;  /* escaped real 0xE5 */
    d->attr          = e[11];
    d->time          = le16(e + 22);
    d->date          = le16(e + 24);
    d->first_cluster = le16(e + 26);
    d->size          = le32(e + 28);
}

static void print_entry(const fat16_t *fs, const fat16_dirent_t *d)
{
    char a[7] = "------";
    if (d->attr & FAT_ATTR_READONLY)  a[0] = 'R';
    if (d->attr & FAT_ATTR_HIDDEN)    a[1] = 'H';
    if (d->attr & FAT_ATTR_SYSTEM)    a[2] = 'S';
    if (d->attr & FAT_ATTR_VOLUME_ID) a[3] = 'V';
    if (d->attr & FAT_ATTR_DIRECTORY) a[4] = 'D';
    if (d->attr & FAT_ATTR_ARCHIVE)   a[5] = 'A';

    /* DOS date: yyyyyyym mmmddddd (year from 1980), time: hhhhhmmm mmmsssss (sec/2) */
    unsigned year = 1980 + (d->date >> 9), mon = (d->date >> 5) & 0x0F, day = d->date & 0x1F;
    unsigned hh = d->time >> 11, mm = (d->time >> 5) & 0x3F, ss = (d->time & 0x1F) * 2;

    printf("%-12s %s %10u  %04u-%02u-%02u %02u:%02u:%02u  cl %5u",
           d->name, a, d->size, year, mon, day, hh, mm, ss, d->first_cluster);
    if (d->first_cluster >= 2)
        printf(" (LBA %5u)", fat16_cluster_lba(fs, d->first_cluster));
    else
        printf("            ");
    if (d->long_name[0]) printf("  %s", d->long_name);
    printf("%s\n", d->deleted ? "  [deleted]" : "");
}

/* ======================================================================
 * Lesson 9: the FAT, cluster chains, paths, reading files
 * ====================================================================== */

static int cluster_valid(const fat16_t *fs, uint32_t c)
{
    return c >= 2 && c < fs->cluster_count + 2;
}

/* Look up one FAT entry: "which cluster comes after this one?" */
int fat16_next_cluster(fat16_t *fs, uint16_t cluster, uint16_t *next)
{
    uint32_t offset = (uint32_t)cluster * 2;              /* 2 bytes per entry */
    uint32_t lba    = fs->fat_lba + offset / SD_BLOCK_SIZE;
    uint32_t pos    = offset % SD_BLOCK_SIZE;

    if (lba != fs->fat_cache_lba) {                       /* 1-sector cache    */
        if (sd_read_block(fs->sd, lba, fs->fat_cache) < 0) return -1;
        fs->fat_cache_lba = lba;
    }
    *next = le16(fs->fat_cache + pos);
    return 0;
}

/* Move *c to the next cluster of its chain.
 * Returns 1 = moved, 0 = end of chain, -1 = error (read error or corrupt FAT). */
static int chain_next(fat16_t *fs, uint16_t *c)
{
    uint16_t n;
    if (fat16_next_cluster(fs, *c, &n) < 0) return -1;
    if (n >= FAT16_EOC) return 0;
    if (!cluster_valid(fs, n)) {
        fprintf(stderr, "FAT: cluster %u -> invalid entry 0x%04X\n", *c, n);
        return -1;
    }
    *c = n;
    return 1;
}

/* ======================================================================
 * Lesson 10: long file names (VFAT)
 * ====================================================================== */

/* Where the 13 UTF-16 characters sit inside a 32-byte LFN entry. */
static const uint8_t lfn_offsets[13] = { 1, 3, 5, 7, 9,           /* 5 chars */
                                         14, 16, 18, 20, 22, 24,   /* 6 chars */
                                         28, 30 };                 /* 2 chars */

/* Checksum of the 11-byte 8.3 name. Every LFN piece stores it, so a
 * long name can be matched to "its" short entry. */
static uint8_t lfn_checksum(const uint8_t name11[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name11[i]);  /* rotate right, add */
    return sum;
}

/* Collects LFN pieces while walking a directory. It lives OUTSIDE
 * walk_sector because a long name may start in one sector (or cluster)
 * and end in the next. */
typedef struct {
    uint16_t name[20 * 13 + 1]; /* up to 20 pieces x 13 chars, UTF-16       */
    int      total;             /* number of pieces announced by the 0x40 one */
    int      next_seq;          /* sequence number we expect next, 0 = none  */
    int      complete;          /* pieces N..1 all seen, in order            */
    uint8_t  checksum;
} lfn_state_t;

static void lfn_reset(lfn_state_t *l)
{
    l->next_seq = 0;
    l->complete = 0;
}

/* Feed one LFN entry. Pieces are stored in reverse: N (flag 0x40), N-1, ..., 1. */
static void lfn_add(lfn_state_t *l, const uint8_t *e)
{
    int seq = e[0] & 0x1F;
    if (e[0] & 0x40) {                         /* first stored = last piece  */
        if (seq < 1 || seq > 20) { lfn_reset(l); return; }
        memset(l->name, 0, sizeof l->name);
        l->total    = seq;
        l->next_seq = seq;
        l->checksum = e[13];
        l->complete = 0;
    }
    /* out of order, missing start, or belongs to another name: discard */
    if (l->next_seq == 0 || seq != l->next_seq || e[13] != l->checksum) {
        lfn_reset(l);
        return;
    }
    for (int k = 0; k < 13; k++)
        l->name[(seq - 1) * 13 + k] = le16(e + lfn_offsets[k]);
    l->next_seq--;
    if (l->next_seq == 0) l->complete = 1;
}

/* UTF-16 -> UTF-8. Stops at 0x0000 (end of name) or after n units. */
static void utf16_to_utf8(const uint16_t *in, size_t n, char *out, size_t outsz)
{
    size_t o = 0;
    for (size_t i = 0; i < n && in[i] != 0x0000; i++) {
        uint32_t cp = in[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n &&
            in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {       /* surrogate pair */
            cp = 0x10000 + ((cp - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            i++;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;                                       /* broken pair -> U+FFFD */
        }

        size_t need = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (o + need >= outsz) break;                          /* keep room for '\0' */
        if (need == 1) {
            out[o++] = (char)cp;
        } else if (need == 2) {
            out[o++] = (char)(0xC0 | cp >> 6);
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (need == 3) {
            out[o++] = (char)(0xE0 | cp >> 12);
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | cp >> 18);
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = '\0';
}

/* A "visitor" is called for every directory entry; return 1 to stop. */
typedef int (*dir_visit_fn)(fat16_t *fs, const fat16_dirent_t *d, void *ctx);

/* Process the 16 entries of one directory sector.
 * Returns 1 to stop (end marker reached or visitor said stop), 0 to go on. */
static int walk_sector(fat16_t *fs, const uint8_t *b, int show_deleted,
                       lfn_state_t *lfn, dir_visit_fn visit, void *ctx)
{
    for (int i = 0; i < SD_BLOCK_SIZE; i += 32) {
        const uint8_t *e = b + i;
        if (e[0] == 0x00) return 1;                    /* end of directory   */

        if (e[11] == FAT_ATTR_LFN) {                   /* long-name piece    */
            if (e[0] == 0xE5) lfn_reset(lfn);          /* deleted piece      */
            else              lfn_add(lfn, e);
            continue;
        }
        if (e[0] == 0xE5) {                            /* deleted entry      */
            lfn_reset(lfn);
            if (!show_deleted) continue;
        }

        fat16_dirent_t d;
        parse_entry(&d, e);
        /* The long name belongs to this entry only if all pieces arrived
         * and their checksum matches this entry's 8.3 name. */
        if (!d.deleted && lfn->complete && lfn_checksum(e) == lfn->checksum)
            utf16_to_utf8(lfn->name, (size_t)lfn->total * 13,
                          d.long_name, sizeof d.long_name);
        lfn_reset(lfn);                                /* used up either way */

        if (visit(fs, &d, ctx)) return 1;
    }
    return 0;
}

/* Visit every entry of a directory.
 * dir_cluster == 0 means the root directory, which lives in its own fixed
 * area. Any other directory is stored in a cluster chain, just like a file. */
static int walk_dir(fat16_t *fs, uint16_t dir_cluster, int show_deleted,
                    dir_visit_fn visit, void *ctx)
{
    uint8_t b[SD_BLOCK_SIZE];
    lfn_state_t lfn = {0};                     /* survives sector boundaries */

    if (dir_cluster == 0) {
        for (uint32_t s = 0; s < fs->root_sectors; s++) {
            if (sd_read_block(fs->sd, fs->root_lba + s, b) < 0) return -1;
            if (walk_sector(fs, b, show_deleted, &lfn, visit, ctx)) return 0;
        }
        return 0;
    }

    if (!cluster_valid(fs, dir_cluster)) return -1;
    uint16_t c = dir_cluster;
    /* A chain can't be longer than the number of clusters: more steps
     * than that means the FAT contains a loop. */
    for (uint32_t steps = 0; steps <= fs->cluster_count; steps++) {
        uint32_t lba = fat16_cluster_lba(fs, c);
        for (uint32_t s = 0; s < fs->sectors_per_cluster; s++) {
            if (sd_read_block(fs->sd, lba + s, b) < 0) return -1;
            if (walk_sector(fs, b, show_deleted, &lfn, visit, ctx)) return 0;
        }
        int r = chain_next(fs, &c);
        if (r <= 0) return r;                          /* end (0) or error   */
    }
    fprintf(stderr, "FAT: loop in directory chain\n");
    return -1;
}

/* --- path lookup -------------------------------------------------------- */

struct find_ctx {
    const char     *name;       /* path component, NOT '\0'-terminated */
    size_t          len;
    fat16_dirent_t *out;
    int             found;
};

static int name_matches(const char *entry, const char *want, size_t len)
{
    if (strlen(entry) != len) return 0;
    for (size_t i = 0; i < len; i++)                   /* FAT is case-insensitive */
        if (toupper((unsigned char)entry[i]) != toupper((unsigned char)want[i])) return 0;
    return 1;
}

static int find_visit(fat16_t *fs, const fat16_dirent_t *d, void *ctx)
{
    (void)fs;
    struct find_ctx *f = ctx;
    if (d->attr & FAT_ATTR_VOLUME_ID) return 0;        /* label is not a file */
    if (!name_matches(d->name, f->name, f->len) &&
        !name_matches(d->long_name, f->name, f->len)) return 0;
    *f->out = *d;
    f->found = 1;
    return 1;                                          /* stop walking */
}

/* Resolve "DIR/SUBDIR/FILE.TXT" to a directory entry. Each component may be
 * the 8.3 name or the long name; ASCII letters match in any case.
 * "" or "/" gives a pseudo-entry for the root directory (cluster 0). */
int fat16_find(fat16_t *fs, const char *path, fat16_dirent_t *out)
{
    fat16_dirent_t cur;
    memset(&cur, 0, sizeof cur);
    strcpy(cur.name, "/");
    cur.attr = FAT_ATTR_DIRECTORY;
    cur.first_cluster = 0;                             /* root */

    const char *p = path;
    for (;;) {
        while (*p == '/') p++;                         /* skip separators */
        if (*p == '\0') break;
        size_t len = strcspn(p, "/");                  /* length of this component */

        if (!(cur.attr & FAT_ATTR_DIRECTORY)) {
            fprintf(stderr, "%s: not a directory\n", cur.name);
            return -1;
        }
        fat16_dirent_t next;
        struct find_ctx f = { p, len, &next, 0 };
        if (walk_dir(fs, cur.first_cluster, 0, find_visit, &f) < 0) return -1;
        if (!f.found) {
            fprintf(stderr, "%.*s: not found\n", (int)len, p);
            return -1;
        }
        cur = next;
        p += len;
    }
    *out = cur;
    return 0;
}

/* --- commands ----------------------------------------------------------- */

static int list_visit(fat16_t *fs, const fat16_dirent_t *d, void *ctx)
{
    (void)ctx;
    print_entry(fs, d);
    return 0;                                          /* keep going */
}

int fat16_list(fat16_t *fs, const char *path, int show_deleted)
{
    fat16_dirent_t dir;
    if (fat16_find(fs, path, &dir) < 0) return -1;

    printf("%-12s %s %10s  %-19s  %-21s  %s\n",
           "Name", "Attr  ", "Size", "Modified", "first cluster", "long name");
    if (!(dir.attr & FAT_ATTR_DIRECTORY)) {            /* ls on a file: show just it */
        print_entry(fs, &dir);
        return 0;
    }
    return walk_dir(fs, dir.first_cluster, show_deleted, list_visit, NULL);
}

int fat16_cat(fat16_t *fs, const char *path, FILE *out)
{
    fat16_dirent_t f;
    if (fat16_find(fs, path, &f) < 0) return -1;
    if (f.attr & FAT_ATTR_DIRECTORY) {
        fprintf(stderr, "%s: is a directory\n", path);
        return -1;
    }

    uint32_t left = f.size;                            /* bytes still to copy */
    if (left == 0) return 0;                           /* empty file: no clusters */

    uint16_t c = f.first_cluster;
    if (!cluster_valid(fs, c)) {
        fprintf(stderr, "%s: invalid first cluster %u\n", path, c);
        return -1;
    }

    uint8_t b[SD_BLOCK_SIZE];
    for (uint32_t steps = 0; steps <= fs->cluster_count; steps++) {
        uint32_t lba = fat16_cluster_lba(fs, c);
        for (uint32_t s = 0; s < fs->sectors_per_cluster && left > 0; s++) {
            if (sd_read_block(fs->sd, lba + s, b) < 0) return -1;
            uint32_t n = left < SD_BLOCK_SIZE ? left : SD_BLOCK_SIZE;
            if (fwrite(b, 1, n, out) != n) return -1;
            left -= n;
        }
        if (left == 0) return 0;                       /* the size says: done */

        int r = chain_next(fs, &c);
        if (r < 0) return -1;
        if (r == 0) {
            fprintf(stderr, "%s: chain ends, %u bytes missing\n", path, left);
            return -1;
        }
    }
    fprintf(stderr, "%s: loop in cluster chain\n", path);
    return -1;
}

int fat16_print_chain(fat16_t *fs, const char *path)
{
    fat16_dirent_t f;
    if (fat16_find(fs, path, &f) < 0) return -1;

    if (f.first_cluster == 0) {
        if (f.attr & FAT_ATTR_DIRECTORY)
            printf("%s: root directory, fixed area LBA %u..%u (no chain)\n",
                   f.name, fs->root_lba, fs->data_lba - 1);
        else
            printf("%s: empty file, no clusters\n", f.name);
        return 0;
    }

    printf("%s: ", f.name);
    uint16_t c = f.first_cluster;
    uint32_t n = 1;
    printf("%u", c);
    for (uint32_t steps = 0; steps <= fs->cluster_count; steps++) {
        int r = chain_next(fs, &c);
        if (r < 0) { printf("\n"); return -1; }
        if (r == 0) {
            printf(" -> END   (%u cluster%s, %u KiB allocated)\n",
                   n, n == 1 ? "" : "s", n * fs->sectors_per_cluster / 2);
            return 0;
        }
        printf(" -> %u", c);
        n++;
    }
    printf("\nloop in cluster chain\n");
    return -1;
}
