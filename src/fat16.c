/*
 * Minimal read-only FAT16 driver.
 * Reference: Microsoft "FAT: General Overview of On-Disk Format" (fatgen103).
 */
#include "fat16.h"
#include <ctype.h>
#include <inttypes.h>   /* PRIu32: printf formats for uint32_t (lesson 17) */
#include <stdio.h>
#include <string.h>
/* lesson 16: no <stdlib.h> -- the library allocates nothing, and any
 * leftover malloc() would now fail to compile. */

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
        fprintf(stderr, "%" PRIu32 " clusters: not FAT16 (FAT12 < 4085 <= FAT16 < 65525)\n",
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
    printf("Root entries      : %u (%" PRIu32 " sectors)\n", fs->root_entries, fs->root_sectors);
    printf("Total sectors     : %" PRIu32 "\n", fs->total_sectors);
    printf("Clusters          : %" PRIu32 "\n", fs->cluster_count);
    printf("\nLayout (absolute LBA on the card):\n");
    printf("  boot sector     : %" PRIu32 "\n", fs->part_lba);
    printf("  FAT 1           : %" PRIu32 "\n", fs->fat_lba);
    printf("  root directory  : %" PRIu32 " .. %" PRIu32 "\n", fs->root_lba, fs->data_lba - 1);
    printf("  data (cluster 2): %" PRIu32 "\n", fs->data_lba);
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

    printf("%-12s %s %10" PRIu32 "  %04u-%02u-%02u %02u:%02u:%02u  cl %5u",
           d->name, a, d->size, year, mon, day, hh, mm, ss, d->first_cluster);
    if (d->first_cluster >= 2)
        printf(" (LBA %5" PRIu32 ")", fat16_cluster_lba(fs, d->first_cluster));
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

/* Write the cached FAT sector back if it was changed (lesson 11).
 * The same sector goes to EVERY copy of the FAT, FAT 1 first. */
static int fat_flush(fat16_t *fs)
{
    if (!fs->fat_cache_dirty) return 0;
    uint32_t rel = fs->fat_cache_lba - fs->fat_lba;       /* sector within FAT */
    for (unsigned i = 0; i < fs->num_fats; i++) {
        uint32_t lba = fs->fat_lba + i * (uint32_t)fs->sectors_per_fat + rel;
        if (sd_write_block(fs->sd, lba, fs->fat_cache) < 0) return -1;
    }
    fs->fat_cache_dirty = 0;
    return 0;
}

/* Make FAT sector `lba` the cached one (flushing the old one first). */
static int fat_load(fat16_t *fs, uint32_t lba)
{
    if (lba == fs->fat_cache_lba) return 0;
    if (fat_flush(fs) < 0) return -1;
    if (sd_read_block(fs->sd, lba, fs->fat_cache) < 0) {
        fs->fat_cache_lba = UINT32_MAX;                   /* cache now invalid */
        return -1;
    }
    fs->fat_cache_lba = lba;
    return 0;
}

/* Look up one FAT entry: "which cluster comes after this one?" */
int fat16_next_cluster(fat16_t *fs, uint16_t cluster, uint16_t *next)
{
    uint32_t offset = (uint32_t)cluster * 2;              /* 2 bytes per entry */
    if (fat_load(fs, fs->fat_lba + offset / SD_BLOCK_SIZE) < 0) return -1;
    *next = le16(fs->fat_cache + offset % SD_BLOCK_SIZE);
    return 0;
}

/* Change one FAT entry: only in the cache, fat_flush() writes it out. */
static int fat_set(fat16_t *fs, uint16_t cluster, uint16_t value)
{
    uint32_t offset = (uint32_t)cluster * 2;
    if (fat_load(fs, fs->fat_lba + offset / SD_BLOCK_SIZE) < 0) return -1;
    uint8_t *p = fs->fat_cache + offset % SD_BLOCK_SIZE;
    p[0] = (uint8_t)value;                                /* little-endian */
    p[1] = (uint8_t)(value >> 8);
    fs->fat_cache_dirty = 1;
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
    fat16_slot_t slots[20];     /* where the pieces are on disk (lesson 12)  */
    int      nslots;
} lfn_state_t;

static void lfn_reset(lfn_state_t *l)
{
    l->next_seq = 0;
    l->complete = 0;
    l->nslots   = 0;
}

/* Feed one LFN entry. Pieces are stored in reverse: N (flag 0x40), N-1, ..., 1. */
static void lfn_add(lfn_state_t *l, const uint8_t *e, fat16_slot_t where)
{
    int seq = e[0] & 0x1F;
    if (e[0] & 0x40) {                         /* first stored = last piece  */
        if (seq < 1 || seq > 20) { lfn_reset(l); return; }
        memset(l->name, 0, sizeof l->name);
        l->total    = seq;
        l->next_seq = seq;
        l->checksum = e[13];
        l->complete = 0;
        l->nslots   = 0;
    }
    /* out of order, missing start, or belongs to another name: discard */
    if (l->next_seq == 0 || seq != l->next_seq || e[13] != l->checksum) {
        lfn_reset(l);
        return;
    }
    for (int k = 0; k < 13; k++)
        l->name[(seq - 1) * 13 + k] = le16(e + lfn_offsets[k]);
    l->slots[l->nslots++] = where;             /* remember where it was */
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
static int walk_sector(fat16_t *fs, const uint8_t *b, uint32_t lba, int show_deleted,
                       lfn_state_t *lfn, dir_visit_fn visit, void *ctx)
{
    for (int i = 0; i < SD_BLOCK_SIZE; i += 32) {
        const uint8_t *e = b + i;
        fat16_slot_t where = { lba, (uint16_t)i };
        if (e[0] == 0x00) return 1;                    /* end of directory   */

        if (e[11] == FAT_ATTR_LFN) {                   /* long-name piece    */
            if (e[0] == 0xE5) lfn_reset(lfn);          /* deleted piece      */
            else              lfn_add(lfn, e, where);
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
        d.nslots = 0;
        if (!d.deleted && lfn->complete && lfn_checksum(e) == lfn->checksum) {
            utf16_to_utf8(lfn->name, (size_t)lfn->total * 13,
                          d.long_name, sizeof d.long_name);
            memcpy(d.slots, lfn->slots, (size_t)lfn->nslots * sizeof *lfn->slots);
            d.nslots = (uint8_t)lfn->nslots;
        }
        d.slots[d.nslots++] = where;                   /* the 8.3 entry itself */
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
            if (walk_sector(fs, b, fs->root_lba + s, show_deleted, &lfn, visit, ctx)) return 0;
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
            if (walk_sector(fs, b, lba + s, show_deleted, &lfn, visit, ctx)) return 0;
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
    /* lesson 16: no local copies of fat16_dirent_t (~1 KB each): the
     * caller's *out is the current directory AND receives the result. */
    memset(out, 0, sizeof *out);
    strcpy(out->name, "/");
    out->attr = FAT_ATTR_DIRECTORY;
    out->first_cluster = 0;                            /* root */

    const char *p = path;
    for (;;) {
        while (*p == '/') p++;                         /* skip separators */
        if (*p == '\0') break;
        size_t len = strcspn(p, "/");                  /* length of this component */

        if (!(out->attr & FAT_ATTR_DIRECTORY)) {
            if (!fs->quiet) fprintf(stderr, "%s: not a directory\n", out->name);
            return -1;
        }
        uint16_t dir = out->first_cluster;             /* read it before *out changes */
        struct find_ctx f = { p, len, out, 0 };
        if (walk_dir(fs, dir, 0, find_visit, &f) < 0) return -1;
        if (!f.found) {
            if (!fs->quiet) fprintf(stderr, "%.*s: not found\n", (int)len, p);
            return -1;
        }
        p += len;
    }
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

int fat16_cat(fat16_t *fs, const char *path, fat16_write_fn out, void *ctx)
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

    /* lesson 14: multi-block reads; lesson 16: in pieces of fs->io */
    uint32_t cluster_bytes = (uint32_t)fs->sectors_per_cluster * SD_BLOCK_SIZE;
    for (uint32_t steps = 0; steps <= fs->cluster_count; steps++) {
        uint32_t lba = fat16_cluster_lba(fs, c);
        uint32_t in_cluster = left < cluster_bytes ? left : cluster_bytes;
        for (uint32_t done = 0; done < in_cluster; ) {
            uint32_t want = in_cluster - done;
            if (want > sizeof fs->io) want = sizeof fs->io;
            uint32_t nsec = (want + SD_BLOCK_SIZE - 1) / SD_BLOCK_SIZE;
            if (sd_read_blocks(fs->sd, lba + done / SD_BLOCK_SIZE, nsec, fs->io) < 0 ||
                out(ctx, fs->io, want) != 0) return -1;
            done += want;
        }
        left -= in_cluster;
        if (left == 0) return 0;                       /* the size says: done */

        int r = chain_next(fs, &c);
        if (r <= 0) {
            if (r == 0) fprintf(stderr, "%s: chain ends, %" PRIu32 " bytes missing\n", path, left);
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
            printf("%s: root directory, fixed area LBA %" PRIu32 "..%" PRIu32 " (no chain)\n",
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
            printf(" -> END   (%" PRIu32 " cluster%s, %" PRIu32 " KiB allocated)\n",
                   n, n == 1 ? "" : "s", n * fs->sectors_per_cluster / 2);
            return 0;
        }
        printf(" -> %u", c);
        n++;
    }
    printf("\nloop in cluster chain\n");
    return -1;
}

/* ======================================================================
 * Lesson 11: creating a file
 * ====================================================================== */

/* --- names --------------------------------------------------------------- */

/* UTF-8 -> UTF-16 (the reverse of lesson 10). Returns the number of
 * UTF-16 units, or -1 for invalid UTF-8 or a name longer than `max`. */
static int utf8_to_utf16(const char *s, uint16_t *out, int max)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) {
        uint32_t cp;
        int extra;
        if      (*p < 0x80)           { cp = *p;        extra = 0; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
        else return -1;                                    /* not a lead byte */
        p++;
        for (int i = 0; i < extra; i++, p++) {
            if ((*p & 0xC0) != 0x80) return -1;            /* missing continuation */
            cp = cp << 6 | (*p & 0x3F);
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) return -1;       /* surrogates aren't characters */
        if (cp >= 0x10000) {                               /* needs a surrogate pair */
            if (cp > 0x10FFFF || n + 2 > max) return -1;
            cp -= 0x10000;
            out[n++] = (uint16_t)(0xD800 + (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            if (n + 1 > max) return -1;
            out[n++] = (uint16_t)cp;
        }
    }
    return n;
}

/* Characters Windows forbids in file names. */
static int name_valid(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    if (name[len - 1] == '.' || name[len - 1] == ' ') return 0;   /* Windows strips these */
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20 || strchr("\"*/:<>?\\|", *p)) return 0;
    return 1;
}

/* Clean up one part of a name for 8.3: upper case, no spaces or dots,
 * anything unusual becomes '_'. Each UTF-8 character counts once. */
static void short_part(const char *src, size_t n, char *dst, size_t dstsz)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < dstsz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '.') continue;                /* dropped in 8.3 */
        if ((c & 0xC0) == 0x80) continue;                  /* UTF-8 continuation */
        if (isalnum(c) || strchr("$%'-_@~`!(){}^#&", c)) dst[o++] = (char)toupper(c);
        else dst[o++] = '_';                               /* non-ASCII etc. */
    }
    dst[o] = '\0';
}

struct exists_ctx { const char *name; int found; };

static int exists_visit(fat16_t *fs, const fat16_dirent_t *d, void *ctx)
{
    (void)fs;
    struct exists_ctx *x = ctx;
    size_t len = strlen(x->name);
    if (name_matches(d->name, x->name, len) || name_matches(d->long_name, x->name, len)) {
        x->found = 1;
        return 1;
    }
    return 0;
}

/* Is `name` already used (as short or long name) in this directory? */
static int name_exists(fat16_t *fs, uint16_t dir_cluster, const char *name)
{
    struct exists_ctx x = { name, 0 };
    if (walk_dir(fs, dir_cluster, 0, exists_visit, &x) < 0) return -1;
    return x.found;
}

/* Make the 11-byte 8.3 name ("NAME    EXT") for `name`.
 * Sets *need_lfn when the 8.3 form can't represent `name` exactly. */
static int make_short_name(fat16_t *fs, uint16_t dir_cluster, const char *name,
                           char name11[11], int *need_lfn)
{
    const char *dot = strrchr(name, '.');
    if (dot == name) dot = NULL;                           /* ".profile": no extension */
    size_t blen = dot ? (size_t)(dot - name) : strlen(name);

    char base[64], ext[64];
    short_part(name, blen, base, sizeof base);
    if (dot) short_part(dot + 1, strlen(dot + 1), ext, sizeof ext);
    else     ext[0] = '\0';
    if (base[0] == '\0') strcpy(base, "FILE");

    /* Does "BASE.EXT" give back exactly the original name? */
    char exact[80];
    snprintf(exact, sizeof exact, ext[0] ? "%s.%s" : "%s", base, ext);
    *need_lfn = strlen(base) > 8 || strlen(ext) > 3 || strcmp(exact, name) != 0;

    ext[3] = '\0';                                         /* truncate extension */
    if (!*need_lfn) {
        snprintf(name11, 12, "%-8s%-3s", base, ext);       /* pad with spaces */
        return 0;
    }

    /* Lossy: try BASE~1 .. BASE~99 until the name is unused. */
    for (int n = 1; n < 100; n++) {
        char tail[4], b[9], candidate[13];
        int tl = snprintf(tail, sizeof tail, "~%d", n);
        snprintf(b, sizeof b, "%.*s%s", 8 - tl, base, tail);
        snprintf(candidate, sizeof candidate, ext[0] ? "%s.%s" : "%s", b, ext);
        int ex = name_exists(fs, dir_cluster, candidate);
        if (ex < 0) return -1;
        if (!ex) {
            snprintf(name11, 12, "%-8s%-3s", b, ext);
            return 0;
        }
    }
    fprintf(stderr, "%s: no free short name (~1..~99 all used)\n", name);
    return -1;
}

/* --- entries ------------------------------------------------------------- */

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

/* The current local time in DOS format (lesson 8, 8.7, in reverse). */
static void dos_now(uint16_t *date, uint16_t *time_)
{
    /* Where "now" comes from is the platform's business (lesson 16): Linux
     * asks the system clock; a board without a clock may say 2000-01-01
     * 01:00, like the Arduino that wrote DATALOG.TXT (lesson 8). */
    hal_dos_time(date, time_);
}

static void build_short_entry(uint8_t *e, const char name11[11], uint8_t attr,
                              uint16_t cluster, uint32_t size)
{
    uint16_t date, tm;
    dos_now(&date, &tm);
    memset(e, 0, 32);
    memcpy(e, name11, 11);
    e[11] = attr;                       /* ARCHIVE for files, DIRECTORY for directories */
    put16(e + 14, tm);                  /* creation time  */
    put16(e + 16, date);                /* creation date  */
    put16(e + 18, date);                /* last access    */
    put16(e + 22, tm);                  /* last write time */
    put16(e + 24, date);                /* last write date */
    put16(e + 26, cluster);             /* 0 for an empty file */
    put32(e + 28, size);
}

/* LFN pieces in on-disk order: last piece first, flagged 0x40 (lesson 10). */
static int build_lfn_entries(uint8_t *out, const uint16_t *name, int len, uint8_t sum)
{
    int n = (len + 12) / 13;
    for (int i = 0; i < n; i++) {
        int seq = n - i;
        uint8_t *e = out + 32 * i;
        memset(e, 0, 32);
        e[0]  = (uint8_t)(seq | (i == 0 ? 0x40 : 0));
        e[11] = FAT_ATTR_LFN;
        e[13] = sum;
        for (int k = 0; k < 13; k++) {
            int idx = (seq - 1) * 13 + k;
            put16(e + lfn_offsets[k], idx < len ? name[idx] : idx == len ? 0x0000 : 0xFFFF);
        }
    }
    return n;
}

/* --- free space ---------------------------------------------------------- */

/* LBA of the idx-th sector of a directory. 1 = found, 0 = past the end. */
static int dir_sector(fat16_t *fs, uint16_t dir_cluster, uint32_t idx, uint32_t *lba)
{
    if (dir_cluster == 0) {                                /* root: fixed area */
        if (idx >= fs->root_sectors) return 0;
        *lba = fs->root_lba + idx;
        return 1;
    }
    uint16_t c = dir_cluster;
    for (uint32_t i = 0; i < idx / fs->sectors_per_cluster; i++) {
        int r = chain_next(fs, &c);
        if (r <= 0) return r;
    }
    *lba = fat16_cluster_lba(fs, c) + idx % fs->sectors_per_cluster;
    return 1;
}

/* Find n consecutive free entries (0x00 or 0xE5) in a directory.
 * Returns 0 when all n were found (out[0..n-1]). Returns 1 when the
 * directory ended first: then out[0..*k-1] is the free run at its very
 * end, which MUST be used first (lesson 13), and for a subdirectory
 * *last is its last cluster, so it can be extended. */
static int find_free_slots(fat16_t *fs, uint16_t dir_cluster, int n, fat16_slot_t *out,
                           int *k, uint16_t *last)
{
    uint8_t b[SD_BLOCK_SIZE];
    int run = 0;
    uint32_t max = fs->root_sectors + fs->cluster_count * fs->sectors_per_cluster;
    for (uint32_t idx = 0; idx < max; idx++) {
        uint32_t lba;
        int r = dir_sector(fs, dir_cluster, idx, &lba);
        if (r < 0) return -1;
        if (r == 0) break;                                 /* end of directory */
        if (sd_read_block(fs->sd, lba, b) < 0) return -1;
        for (uint16_t off = 0; off < SD_BLOCK_SIZE; off += 32) {
            if (b[off] == 0x00 || b[off] == 0xE5) {
                out[run].lba = lba;
                out[run].off = off;
                if (++run == n) return 0;
            } else {
                run = 0;                                   /* must be consecutive */
            }
        }
    }
    *k = run;
    *last = 0;
    if (dir_cluster != 0) {                                /* find the last cluster */
        uint16_t c = dir_cluster;
        for (uint32_t steps = 0;; steps++) {
            if (steps > fs->cluster_count) return -1;      /* loop */
            int r = chain_next(fs, &c);
            if (r < 0) return -1;
            if (r == 0) break;
        }
        *last = c;
    }
    return 1;
}

/* Where the new entries will go, and whether the directory must grow. */
typedef struct {
    int          nslots;        /* LFN pieces + 8.3 entry                       */
    fat16_slot_t slots[21];
    int          grow;          /* 1: the directory needs one more cluster      */
    int          k;             /* slots[0..k-1] exist, the rest go in the new one */
    uint16_t     dir_last;      /* last cluster of the directory (if grow)      */
} slot_plan_t;

static int plan_slots(fat16_t *fs, uint16_t dir_cluster, int n, slot_plan_t *p)
{
    p->nslots = n;
    p->grow = 0;
    int r = find_free_slots(fs, dir_cluster, n, p->slots, &p->k, &p->dir_last);
    if (r <= 0) return r;                                  /* found, or error */
    if (dir_cluster == 0) {
        fprintf(stderr, "root directory full (its size is fixed in FAT16)\n");
        return -1;
    }
    if (n - p->k > (int)(fs->sectors_per_cluster * (SD_BLOCK_SIZE / 32))) {
        fprintf(stderr, "name needs more entries than one new cluster holds\n");
        return -1;
    }
    p->grow = 1;
    return 0;
}

/* Once the new directory cluster is known, place the remaining slots in it. */
static void place_grown_slots(fat16_t *fs, slot_plan_t *p, uint16_t grow_c)
{
    uint32_t base = fat16_cluster_lba(fs, grow_c);
    for (int i = p->k; i < p->nslots; i++) {
        uint32_t byte = (uint32_t)(i - p->k) * 32;
        p->slots[i].lba = base + byte / SD_BLOCK_SIZE;
        p->slots[i].off = (uint16_t)(byte % SD_BLOCK_SIZE);
    }
}

/* Are there at least `need` free clusters? Only counts (lesson 16: no list).
 * Changes nothing on the card. */
static int count_free(fat16_t *fs, uint32_t need)
{
    uint32_t found = 0;
    for (uint32_t c = 2; c < fs->cluster_count + 2 && found < need; c++) {
        uint16_t v;
        if (fat16_next_cluster(fs, (uint16_t)c, &v) < 0) return -1;
        if (v == FAT16_FREE) found++;
    }
    if (found < need) {
        fprintf(stderr, "card full: need %" PRIu32 " clusters, only %" PRIu32 " free\n", need, found);
        return -1;
    }
    return 0;
}

/* The first free cluster after `after` (lowest numbers first). */
static int next_free(fat16_t *fs, uint16_t after, uint16_t *out)
{
    for (uint32_t c = (uint32_t)after + 1; c < fs->cluster_count + 2; c++) {
        uint16_t v;
        if (fat16_next_cluster(fs, (uint16_t)c, &v) < 0) return -1;
        if (v == FAT16_FREE) {
            *out = (uint16_t)c;
            return 0;
        }
    }
    fprintf(stderr, "no free cluster after %u\n", after);
    return -1;
}

/* --- writing ------------------------------------------------------------- */

/* Zero n sectors, FAT16_IO_SECTORS per command, through fs->io. */
static int zero_sectors(fat16_t *fs, uint32_t lba, uint32_t n)
{
    memset(fs->io, 0, sizeof fs->io);
    while (n > 0) {
        uint32_t m = n < FAT16_IO_SECTORS ? n : FAT16_IO_SECTORS;
        if (sd_write_blocks(fs->sd, lba, m, fs->io) < 0) return -1;
        lba += m;
        n -= m;
    }
    return 0;
}

/* Write directory entries into their slots: read-modify-write per sector. */
static int write_entries(fat16_t *fs, const fat16_slot_t *slots, const uint8_t *ents, int n)
{
    uint8_t b[SD_BLOCK_SIZE];
    uint32_t cur = UINT32_MAX;
    for (int i = 0; i < n; i++) {
        if (slots[i].lba != cur) {
            if (cur != UINT32_MAX && sd_write_block(fs->sd, cur, b) < 0) return -1;
            if (sd_read_block(fs->sd, slots[i].lba, b) < 0) return -1;
            cur = slots[i].lba;
        }
        memcpy(b + slots[i].off, ents + 32 * i, 32);
    }
    return sd_write_block(fs->sd, cur, b);
}

/* --- creating any object: file (lesson 11) or directory (lesson 13) ------ */

/* Writes the content of ONE cluster of the new object: the idx-th in chain
 * order (lesson 16: one at a time, no list of clusters in memory). */
typedef int (*fill_fn)(fat16_t *fs, uint32_t idx, uint16_t cluster, void *ctx);

typedef struct {
    char     short_name[13];
    uint16_t first_cluster;
    uint32_t nclusters;
    int      nentries;
    int      grew;              /* the directory got a new cluster */
} create_info_t;

static int create_object(fat16_t *fs, const fat16_dirent_t *dir, const char *name,
                         uint8_t attr, uint32_t size, uint32_t ncl,
                         fill_fn fill, void *ctx, create_info_t *info)
{
    /* 1. Check everything that can be checked before touching the card. */
    if (!(dir->attr & FAT_ATTR_DIRECTORY)) {
        fprintf(stderr, "%s: not a directory\n", dir->name);
        return -1;
    }
    if (!name_valid(name)) {
        fprintf(stderr, "'%s': invalid FAT file name\n", name);
        return -1;
    }
    uint16_t uname[FAT16_LFN_MAX];
    int ulen = utf8_to_utf16(name, uname, FAT16_LFN_MAX);
    if (ulen < 0) {
        fprintf(stderr, "'%s': invalid UTF-8 or longer than 255 characters\n", name);
        return -1;
    }
    int ex = name_exists(fs, dir->first_cluster, name);
    if (ex) {
        if (ex > 0) fprintf(stderr, "'%s' already exists\n", name);
        return -1;
    }

    /* 2. Plan: short name, directory slots, enough free clusters. */
    char name11[12];
    int need_lfn;
    if (make_short_name(fs, dir->first_cluster, name, name11, &need_lfn) < 0) return -1;

    uint8_t ents[21 * 32];                                 /* <= 20 LFN pieces + 8.3 */
    int nlfn = need_lfn ? build_lfn_entries(ents, uname, ulen,
                                            lfn_checksum((const uint8_t *)name11)) : 0;
    slot_plan_t plan;
    if (plan_slots(fs, dir->first_cluster, nlfn + 1, &plan) < 0) return -1;
    uint32_t total = ncl + (plan.grow ? 1 : 0);
    if (total > 0 && count_free(fs, total) < 0) return -1;

    /* 3. Write: data -> FAT -> directory entry (lesson 11, 11.2).
     *    Lesson 16: no list of clusters. Each pass finds "the i-th free
     *    cluster" again; that can't change, because nothing writes the FAT
     *    before step 3b, and 3b only marks clusters behind its search. */
    int rc = 0;
    uint16_t c = 1, first = 0, grow_c = 0;
    for (uint32_t i = 0; i < ncl && !rc; i++) {            /* 3a. content */
        rc = next_free(fs, c, &c);
        if (!rc && i == 0) first = c;
        if (!rc) rc = fill(fs, i, c, ctx);
    }
    if (!rc && plan.grow) {                                /*     + the directory's new */
        rc = next_free(fs, c, &grow_c);                    /*       cluster, all empty */
        if (!rc) {
            place_grown_slots(fs, &plan, grow_c);
            rc = zero_sectors(fs, fat16_cluster_lba(fs, grow_c), fs->sectors_per_cluster);
        }
    }
    uint16_t prev = 0;
    c = 1;
    for (uint32_t i = 0; i < ncl && !rc; i++) {            /* 3b. the same clusters, */
        rc = next_free(fs, c, &c);                         /*     found again: */
        if (!rc && i == 0 && c != first) {
            fprintf(stderr, "internal error: free clusters changed during write\n");
            rc = -1;
        }
        if (!rc) rc = fat_set(fs, c, 0xFFFF);              /*     new end first, */
        if (!rc && i > 0) rc = fat_set(fs, prev, c);       /*     then link it in */
        prev = c;
    }
    if (!rc && plan.grow) {                                /*     + extend the directory */
        rc = fat_set(fs, grow_c, 0xFFFF);
        if (!rc) rc = fat_set(fs, plan.dir_last, grow_c);
    }
    if (!rc) rc = fat_flush(fs);
    if (!rc) {                                             /* 3c. publish */
        build_short_entry(ents + 32 * nlfn, name11, attr, ncl ? first : 0, size);
        rc = write_entries(fs, plan.slots, ents, nlfn + 1);
    }

    if (!rc) {
        format_83(info->short_name, (const uint8_t *)name11);
        info->first_cluster = ncl ? first : 0;
        info->nclusters     = ncl;
        info->nentries      = nlfn + 1;
        info->grew          = plan.grow;
    } else {
        fprintf(stderr, "write FAILED part-way: restore the backup or run 'check'\n");
    }
    return rc;
}

struct put_ctx { fat16_read_fn rd; void *rctx; uint32_t left; };

static int short_input(void)
{
    fprintf(stderr, "input ended early (file changed while copying?)\n");
    return -1;
}

/* Write the next n bytes from the reader into cluster c, starting `off`
 * bytes into the cluster (lesson 18: append starts in the MIDDLE of a
 * cluster). If off is inside a sector, that sector is read first, so the
 * file's existing bytes before off stay exactly as they are. */
static int write_into_cluster(fat16_t *fs, uint16_t c, uint32_t off, uint32_t n,
                              struct put_ctx *p)
{
    uint32_t lba = fat16_cluster_lba(fs, c) + off / SD_BLOCK_SIZE;
    uint32_t so  = off % SD_BLOCK_SIZE;
    if (so != 0 && n > 0) {                                /* a partly used sector */
        uint32_t m = n < SD_BLOCK_SIZE - so ? n : SD_BLOCK_SIZE - so;
        if (sd_read_block(fs->sd, lba, fs->io) < 0) return -1;
        memset(fs->io + so, 0, SD_BLOCK_SIZE - so);        /* old slack -> zeros */
        if (p->rd(p->rctx, fs->io + so, m) != m) return short_input();
        if (sd_write_block(fs->sd, lba, fs->io) < 0) return -1;
        lba++;
        n -= m;
        p->left -= m;
    }
    for (uint32_t done = 0; done < n; ) {                  /* whole sectors (lesson 16) */
        uint32_t k = n - done;
        if (k > sizeof fs->io) k = sizeof fs->io;
        uint32_t nsec = (k + SD_BLOCK_SIZE - 1) / SD_BLOCK_SIZE;
        memset(fs->io + (size_t)(nsec - 1) * SD_BLOCK_SIZE, 0, SD_BLOCK_SIZE); /* pad */
        if (p->rd(p->rctx, fs->io, k) != k) return short_input();
        if (sd_write_blocks(fs->sd, lba + done / SD_BLOCK_SIZE, nsec, fs->io) < 0) return -1;
        done += k;
    }
    p->left -= n;
    return 0;
}

/* One cluster of a NEW file (lesson 11): from its start. */
static int fill_from_reader(fat16_t *fs, uint32_t idx, uint16_t cluster, void *ctx)
{
    (void)idx;
    struct put_ctx *p = ctx;
    uint32_t cluster_bytes = (uint32_t)fs->sectors_per_cluster * SD_BLOCK_SIZE;
    return write_into_cluster(fs, cluster, 0,
                              p->left < cluster_bytes ? p->left : cluster_bytes, p);
}

int fat16_put(fat16_t *fs, const char *dir_path, const char *name,
              fat16_read_fn rd, void *rctx, uint32_t size)
{
    fat16_dirent_t dir;
    if (fat16_find(fs, dir_path, &dir) < 0) return -1;

    uint32_t cluster_bytes = (uint32_t)fs->sectors_per_cluster * SD_BLOCK_SIZE;
    uint32_t ncl = (uint32_t)(((uint64_t)size + cluster_bytes - 1) / cluster_bytes);
    struct put_ctx pc = { rd, rctx, size };
    create_info_t info;
    int rc = create_object(fs, &dir, name, FAT_ATTR_ARCHIVE, size, ncl,
                           fill_from_reader, &pc, &info);
    if (!rc) {
        printf("wrote '%s' (%s), %" PRIu32 " bytes, %" PRIu32 " cluster%s", name, info.short_name, size,
               ncl, ncl == 1 ? "" : "s");
        if (ncl) printf(" starting at %u", info.first_cluster);
        printf(", %d directory entr%s%s\n", info.nentries, info.nentries > 1 ? "ies" : "y",
               info.grew ? ", directory grew by 1 cluster" : "");
    }
    return rc;
}

/* ======================================================================
 * Lesson 12: deleting files and checking the file system
 * ====================================================================== */

/* Walk a chain once to check it, and count its clusters (lesson 16: no
 * list in memory; rm walks it a second time to free it). */
static int validate_chain(fat16_t *fs, uint16_t first, uint32_t *n)
{
    if (!cluster_valid(fs, first)) {
        fprintf(stderr, "invalid first cluster %u\n", first);
        return -1;
    }
    uint16_t c = first;
    uint32_t cnt = 0;
    for (;;) {
        if (++cnt > fs->cluster_count) {
            fprintf(stderr, "loop in cluster chain\n");
            return -1;
        }
        int r = chain_next(fs, &c);
        if (r < 0) return -1;
        if (r == 0) break;                                 /* end of chain */
    }
    *n = cnt;
    return 0;
}

/* Mark entries deleted (first byte 0xE5). The 8.3 entry is the LAST slot
 * and is written FIRST: the file disappears in one step, and pieces left
 * behind by a power cut are orphans that every reader ignores. */
static int mark_deleted(fat16_t *fs, const fat16_slot_t *slots, int n)
{
    uint8_t b[SD_BLOCK_SIZE];
    uint32_t cur = UINT32_MAX;
    for (int i = n - 1; i >= 0; i--) {
        if (slots[i].lba != cur) {
            if (cur != UINT32_MAX && sd_write_block(fs->sd, cur, b) < 0) return -1;
            if (sd_read_block(fs->sd, slots[i].lba, b) < 0) return -1;
            cur = slots[i].lba;
        }
        b[slots[i].off] = 0xE5;
    }
    return n ? sd_write_block(fs->sd, cur, b) : 0;
}

/* Things rm and rmdir must never remove. */
static int removable(const fat16_dirent_t *f, const char *path)
{
    if (f->nslots == 0 || !strcmp(f->name, ".") || !strcmp(f->name, "..")) {
        fprintf(stderr, "%s: cannot remove\n", path);
        return 0;
    }
    if (f->attr & (FAT_ATTR_READONLY | FAT_ATTR_SYSTEM)) {
        fprintf(stderr, "%s: read-only or system entry, not removed\n", path);
        return 0;
    }
    return 1;
}

/* Shared by rm and rmdir: validate the chain, unpublish, then free. */
static int remove_object(fat16_t *fs, const fat16_dirent_t *f, const char *path,
                         const char *what)
{
    /* 1. Check: walk and validate the chain. Nothing written yet. */
    uint32_t ncl = 0;
    if (f->first_cluster != 0 && validate_chain(fs, f->first_cluster, &ncl) < 0) {
        fprintf(stderr, "%s: cluster chain is damaged, not removed (run 'check')\n", path);
        return -1;
    }

    /* 2. Unpublish FIRST: once the entry is gone, nobody uses the clusters.
     * 3. THEN free the clusters in both FATs.  (Creating was the reverse.) */
    int rc = mark_deleted(fs, f->slots, f->nslots);
    uint16_t c = f->first_cluster;                     /* lesson 16: walk it again, */
    for (uint32_t i = 0; i < ncl && !rc; i++) {        /* reading each link before  */
        uint16_t next;                                 /* clearing it               */
        rc = fat16_next_cluster(fs, c, &next);
        if (!rc) rc = fat_set(fs, c, FAT16_FREE);
        c = next;
    }
    if (!rc) rc = fat_flush(fs);

    if (!rc)
        printf("removed %s'%s', freed %" PRIu32 " cluster%s, %u directory entr%s\n", what,
               f->long_name[0] ? f->long_name : f->name, ncl, ncl == 1 ? "" : "s",
               f->nslots, f->nslots == 1 ? "y" : "ies");
    else
        fprintf(stderr, "remove FAILED part-way: run 'check'\n");
    return rc;
}

int fat16_rm(fat16_t *fs, const char *path)
{
    fat16_dirent_t f;
    if (fat16_find(fs, path, &f) < 0 || !removable(&f, path)) return -1;
    if (f.attr & FAT_ATTR_DIRECTORY) {
        fprintf(stderr, "%s: is a directory (use rmdir)\n", path);
        return -1;
    }
    return remove_object(fs, &f, path, "");
}

/* --- check ("fsck") ------------------------------------------------------- */

struct check_ctx {
    fat16_check_t *r;
    uint8_t       *claimed;     /* bit c set = some entry uses cluster c. Lesson 16:
                                   1 bit per cluster instead of a 4-byte owner id */
    int            depth;
    int            print;
    int            io_error;
    char           path[256];
};

#define BIT_GET(m, c) ((m)[(c) >> 3] & (1u << ((c) & 7)))
#define BIT_SET(m, c) ((m)[(c) >> 3] |= (uint8_t)(1u << ((c) & 7)))

#define PROBLEM(x, ...) do {                                              \
        if ((x)->print) { printf("  "); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

/* Is `target` one of the first n clusters of the chain at `first`? Only
 * asked when a claimed cluster shows up: was it OURS (a loop) or someone
 * else's (a cross-link)? Recomputed instead of remembered (lesson 16). */
static int in_chain(fat16_t *fs, uint16_t first, uint16_t target, uint32_t n)
{
    uint16_t c = first;
    for (uint32_t i = 0; i < n; i++) {
        if (c == target) return 1;
        if (fat16_next_cluster(fs, c, &c) < 0) return 0;
    }
    return 0;
}

static int check_visit(fat16_t *fs, const fat16_dirent_t *d, void *ctx)
{
    struct check_ctx *x = ctx;
    if (d->attr & FAT_ATTR_VOLUME_ID) return 0;
    if (!strcmp(d->name, ".") || !strcmp(d->name, "..")) return 0;

    size_t plen = strlen(x->path);
    snprintf(x->path + plen, sizeof x->path - plen, "/%s",
             d->long_name[0] ? d->long_name : d->name);
    int is_dir = (d->attr & FAT_ATTR_DIRECTORY) != 0;
    if (is_dir) x->r->dirs++; else x->r->files++;

    /* Follow the chain and claim every cluster for this entry. */
    uint32_t n = 0;
    int ok = 1;
    uint16_t c = d->first_cluster;
    if (c != 0 && !cluster_valid(fs, c)) {
        x->r->broken_chains++;
        PROBLEM(x, "%s: first cluster %u is out of range", x->path, c);
        ok = 0;
    }
    while (c != 0 && ok) {
        if (BIT_GET(x->claimed, c)) {
            if (in_chain(fs, d->first_cluster, c, n)) {    /* our own: a loop */
                x->r->broken_chains++;
                PROBLEM(x, "%s: loop in chain at cluster %u", x->path, c);
            } else {                                       /* somebody else's */
                x->r->cross_linked++;
                PROBLEM(x, "%s: cluster %u also belongs to another file (cross-linked)",
                        x->path, c);
            }
            ok = 0;
            break;
        }
        BIT_SET(x->claimed, c);
        n++;

        uint16_t next;
        if (fat16_next_cluster(fs, c, &next) < 0) { x->io_error = 1; return 1; }
        if (next >= FAT16_EOC) break;                  /* proper end */
        if (!cluster_valid(fs, next)) {                /* free, bad, out of range */
            x->r->broken_chains++;
            PROBLEM(x, "%s: cluster %u -> 0x%04X (%s)", x->path, c, next,
                    next == FAT16_FREE ? "free" : next == FAT16_BAD ? "bad" : "out of range");
            ok = 0;
            break;
        }
        c = next;
    }

    if (!is_dir) {
        uint32_t cb = (uint32_t)fs->sectors_per_cluster * SD_BLOCK_SIZE;
        uint32_t want = (uint32_t)(((uint64_t)d->size + cb - 1) / cb);
        if (ok && n != want) {
            x->r->size_mismatch++;
            PROBLEM(x, "%s: size %" PRIu32 " needs %" PRIu32 " cluster%s, chain has %" PRIu32 "",
                    x->path, d->size, want, want == 1 ? "" : "s", n);
        }
    } else if (d->first_cluster == 0) {
        x->r->broken_chains++;
        PROBLEM(x, "%s: directory without a cluster", x->path);
    } else if (ok && x->depth < FAT16_CHECK_DEPTH) {   /* descend */
        x->depth++;
        if (walk_dir(fs, d->first_cluster, 0, check_visit, x) < 0) x->io_error = 1;
        x->depth--;
    }

    x->path[plen] = '\0';
    return x->io_error;                                /* stop on read errors */
}

size_t fat16_check_work_size(const fat16_t *fs)
{
    return (fs->cluster_count + 2 + 7) / 8;            /* one bit per cluster number */
}

_Static_assert(FAT16_IO_SECTORS >= 2, "fat16_check compares FAT sectors in fs->io");

int fat16_check(fat16_t *fs, fat16_check_t *r, int print, uint8_t *work, size_t work_size)
{
    memset(r, 0, sizeof *r);
    if (work_size < fat16_check_work_size(fs)) {
        fprintf(stderr, "check: work buffer needs %u bytes\n",
                (unsigned)fat16_check_work_size(fs));
        return -1;
    }
    memset(work, 0, fat16_check_work_size(fs));
    if (fat_flush(fs) < 0) return -1;

    /* 1. Do the FAT copies agree? (two sectors in fs->io, not 1 KB of stack) */
    if (fs->num_fats >= 2) {
        uint8_t *a = fs->io, *b = fs->io + SD_BLOCK_SIZE;
        for (uint32_t s = 0; s < fs->sectors_per_fat; s++) {
            if (sd_read_block(fs->sd, fs->fat_lba + s, a) < 0 ||
                sd_read_block(fs->sd, fs->fat_lba + fs->sectors_per_fat + s, b) < 0) return -1;
            for (int i = 0; i < SD_BLOCK_SIZE; i += 2) {
                if (a[i] == b[i] && a[i + 1] == b[i + 1]) continue;
                if (++r->fat_mismatch <= 5 && print)
                    printf("  FAT 1 and FAT 2 differ at entry %" PRIu32 ": 0x%04X vs 0x%04X\n",
                           s * (SD_BLOCK_SIZE / 2) + i / 2, le16(a + i), le16(b + i));
            }
        }
    }

    /* 2. Walk every directory, claim every cluster, check every chain. */
    struct check_ctx x = { .r = r, .claimed = work, .print = print };
    if (walk_dir(fs, 0, 0, check_visit, &x) < 0 || x.io_error) return -1;

    /* 3. Clusters marked used that nobody claimed are lost. */
    for (uint32_t c = 2; c < fs->cluster_count + 2; c++) {
        uint16_t v;
        if (fat16_next_cluster(fs, (uint16_t)c, &v) < 0) return -1;
        if (v != FAT16_FREE) r->used_clusters++;
        if (v != FAT16_FREE && v != FAT16_BAD && !BIT_GET(work, c)) {
            if (++r->lost_clusters <= 10) PROBLEM(&x, "cluster %" PRIu32 " is used but belongs to no file (lost)", c);
        }
    }

    uint32_t problems = r->fat_mismatch + r->broken_chains + r->cross_linked +
                        r->size_mismatch + r->lost_clusters;
    if (print) {
        printf("%" PRIu32 " files, %" PRIu32 " directories, %" PRIu32 " of %" PRIu32 " clusters used\n",
               r->files, r->dirs, r->used_clusters, fs->cluster_count);
        if (problems)
            printf("PROBLEMS: %" PRIu32 " FAT mismatch, %" PRIu32 " broken chain, %" PRIu32 " cross-linked, "
                   "%" PRIu32 " size mismatch, %" PRIu32 " lost cluster\n",
                   r->fat_mismatch, r->broken_chains, r->cross_linked,
                   r->size_mismatch, r->lost_clusters);
        else
            printf("no problems found\n");
    }
    return (int)problems;
}

/* ======================================================================
 * Lesson 13: directories
 * ====================================================================== */

struct mkdir_ctx { uint16_t parent; };

/* Data phase of mkdir: the new cluster must be COMPLETELY empty apart
 * from "." and "..": any old bytes left in it would be read as entries. */
static int fill_new_dir(fat16_t *fs, uint32_t idx, uint16_t cluster, void *ctx)
{
    (void)idx;
    const struct mkdir_ctx *m = ctx;
    uint32_t lba = fat16_cluster_lba(fs, cluster);
    uint8_t *b = fs->io;                              /* lesson 16: not on the stack */
    memset(b, 0, SD_BLOCK_SIZE);
    build_short_entry(b,      ".          ", FAT_ATTR_DIRECTORY, cluster, 0);    /* itself */
    build_short_entry(b + 32, "..         ", FAT_ATTR_DIRECTORY, m->parent, 0);  /* 0 = root */
    if (sd_write_block(fs->sd, lba, b) < 0) return -1;
    return zero_sectors(fs, lba + 1, fs->sectors_per_cluster - 1U);
}

/* "a/b/new" -> parent "a/b", name "new" (both point into buf). */
static int split_path(const char *path, char *buf, size_t bsz,
                      const char **parent, const char **name)
{
    size_t len = strlen(path);
    while (len > 0 && path[len - 1] == '/') len--;         /* "a/b/" -> "a/b" */
    if (len == 0 || len >= bsz) return -1;
    memcpy(buf, path, len);
    buf[len] = '\0';
    char *slash = strrchr(buf, '/');
    if (slash) { *slash = '\0'; *parent = buf; *name = slash + 1; }
    else       { *parent = "";  *name = buf; }             /* "" = root */
    return 0;
}

int fat16_mkdir(fat16_t *fs, const char *path)
{
    char buf[256];
    const char *parent_path, *name;
    if (split_path(path, buf, sizeof buf, &parent_path, &name) < 0) {
        fprintf(stderr, "'%s': invalid path\n", path);
        return -1;
    }
    fat16_dirent_t parent;
    if (fat16_find(fs, parent_path, &parent) < 0) return -1;

    struct mkdir_ctx m = { parent.first_cluster };
    create_info_t info;
    int rc = create_object(fs, &parent, name, FAT_ATTR_DIRECTORY, 0, 1,
                           fill_new_dir, &m, &info);
    if (!rc)
        printf("created directory '%s' (%s), cluster %u, %d directory entr%s%s\n",
               name, info.short_name, info.first_cluster, info.nentries,
               info.nentries > 1 ? "ies" : "y", info.grew ? ", parent grew by 1 cluster" : "");
    return rc;
}

static int count_visit(fat16_t *fs, const fat16_dirent_t *d, void *ctx)
{
    (void)fs;
    if (!strcmp(d->name, ".") || !strcmp(d->name, "..")) return 0;
    (*(int *)ctx)++;
    return 1;                                              /* one is enough */
}

int fat16_rmdir(fat16_t *fs, const char *path)
{
    fat16_dirent_t d;
    if (fat16_find(fs, path, &d) < 0 || !removable(&d, path)) return -1;
    if (!(d.attr & FAT_ATTR_DIRECTORY)) {
        fprintf(stderr, "%s: not a directory (use rm)\n", path);
        return -1;
    }
    if (d.first_cluster == 0) {                            /* would look like the root */
        fprintf(stderr, "%s: directory has no cluster (run 'check')\n", path);
        return -1;
    }
    int n = 0;
    if (walk_dir(fs, d.first_cluster, 0, count_visit, &n) < 0) return -1;
    if (n) {
        fprintf(stderr, "%s: directory not empty\n", path);
        return -1;
    }
    return remove_object(fs, &d, path, "directory ");
}

/* ======================================================================
 * Lesson 18: appending
 * ====================================================================== */

/* The cluster at position `keep` (1 = the first) of a chain; 0 if shorter. */
static int chain_at(fat16_t *fs, uint16_t first, uint32_t keep, uint16_t *out)
{
    uint16_t c = first;
    for (uint32_t i = 1; i < keep; i++)
        if (chain_next(fs, &c) <= 0) return -1;
    *out = c;
    return 0;
}

/* Cut a chain after `keep` clusters and free the rest: the pointer first
 * (new end of chain), then the targets (lesson 12's order). Used to roll
 * back an append that a power cut stopped before it was published. */
static int trim_chain(fat16_t *fs, uint16_t first, uint32_t keep, uint32_t total)
{
    uint16_t c, next;
    if (chain_at(fs, first, keep, &c) < 0 || fat16_next_cluster(fs, c, &next) < 0) return -1;
    if (fat_set(fs, c, 0xFFFF) < 0) return -1;              /* new end */
    for (uint32_t i = keep; i < total; i++) {               /* free the rest */
        uint16_t after;
        if (fat16_next_cluster(fs, next, &after) < 0 || fat_set(fs, next, FAT16_FREE) < 0)
            return -1;
        next = after;
    }
    return fat_flush(fs);
}

/* Rewrite the 8.3 entry with a new first cluster, size and date: ONE
 * sector write, and the moment the appended bytes become part of the file. */
static int publish_size(fat16_t *fs, const fat16_dirent_t *f, uint16_t first, uint32_t size)
{
    fat16_slot_t s = f->slots[f->nslots - 1];
    if (sd_read_block(fs->sd, s.lba, fs->io) < 0) return -1;
    uint8_t *e = fs->io + s.off;
    if (le16(e + 26) != f->first_cluster || le32(e + 28) != f->size) {
        fprintf(stderr, "directory entry changed unexpectedly, not updated\n");
        return -1;
    }
    uint16_t date, tm;
    dos_now(&date, &tm);
    put16(e + 18, date);                /* last access */
    put16(e + 22, tm);                  /* last write  */
    put16(e + 24, date);
    put16(e + 26, first);
    put32(e + 28, size);
    e[11] |= FAT_ATTR_ARCHIVE;          /* "changed since the last backup" */
    return sd_write_block(fs->sd, s.lba, fs->io);
}

int fat16_append(fat16_t *fs, const char *path, fat16_read_fn rd, void *rctx, uint32_t n)
{
    /* 1. Check, before touching anything. */
    fat16_dirent_t f;
    if (fat16_find(fs, path, &f) < 0) return -1;
    if (f.nslots == 0 || (f.attr & (FAT_ATTR_DIRECTORY | FAT_ATTR_VOLUME_ID))) {
        fprintf(stderr, "%s: not a file\n", path);
        return -1;
    }
    if (f.attr & FAT_ATTR_READONLY) {
        fprintf(stderr, "%s: read-only\n", path);
        return -1;
    }
    if (n == 0) return 0;
    if ((uint64_t)f.size + n > UINT32_MAX) {
        fprintf(stderr, "%s: would grow beyond 4 GiB, the FAT size limit\n", path);
        return -1;
    }

    uint32_t cb   = (uint32_t)fs->sectors_per_cluster * SD_BLOCK_SIZE;
    uint32_t have = (uint32_t)(((uint64_t)f.size + cb - 1) / cb);   /* what the size needs */
    uint32_t chain_n = 0;
    if (f.first_cluster != 0 && validate_chain(fs, f.first_cluster, &chain_n) < 0) {
        fprintf(stderr, "%s: cluster chain is damaged (run 'check')\n", path);
        return -1;
    }
    if (chain_n < have) {               /* data missing: that is real damage */
        fprintf(stderr, "%s: chain shorter than the size (run 'check')\n", path);
        return -1;
    }
    if (chain_n > have) {               /* an earlier append was cut off before step 3c */
        if (have == 0 || trim_chain(fs, f.first_cluster, have, chain_n) < 0) {
            fprintf(stderr, "%s: chain longer than the size and can't be trimmed\n", path);
            return -1;
        }
        printf("rolled back an unfinished append: freed %" PRIu32 " cluster%s\n",
               chain_n - have, chain_n - have == 1 ? "" : "s");
    }
    uint16_t last = 0;
    if (have > 0 && chain_at(fs, f.first_cluster, have, &last) < 0) return -1;

    /* 2. Plan: how many new clusters, and are they free? */
    uint32_t newsize = f.size + n;
    uint32_t need    = (uint32_t)(((uint64_t)newsize + cb - 1) / cb);
    uint32_t extra   = need - have;
    if (extra > 0 && count_free(fs, extra) < 0) return -1;

    /* 3. Write: data -> FAT -> size. Until 3c, every reader sees the OLD file. */
    struct put_ctx p = { rd, rctx, n };
    int rc = 0;
    uint32_t tail = f.size % cb;                           /* 3a. data: the unused end */
    if (have > 0 && tail != 0)                             /*     of the last cluster, */
        rc = write_into_cluster(fs, last, tail, n < cb - tail ? n : cb - tail, &p);
    uint16_t c = 1, first_new = 0;                         /*     then new clusters    */
    for (uint32_t i = 0; i < extra && !rc; i++) {
        rc = next_free(fs, c, &c);
        if (!rc && i == 0) first_new = c;
        if (!rc) rc = write_into_cluster(fs, c, 0, p.left < cb ? p.left : cb, &p);
    }
    uint16_t prev = 0;                                     /* 3b. FAT: the new chain, */
    c = 1;
    for (uint32_t i = 0; i < extra && !rc; i++) {
        rc = next_free(fs, c, &c);
        if (!rc && i == 0 && c != first_new) {
            fprintf(stderr, "internal error: free clusters changed during append\n");
            rc = -1;
        }
        if (!rc) rc = fat_set(fs, c, 0xFFFF);
        if (!rc && i > 0) rc = fat_set(fs, prev, c);
        prev = c;
    }
    if (!rc && extra > 0 && last != 0)                     /*     then hook it onto */
        rc = fat_set(fs, last, first_new);                 /*     the old last cluster */
    if (!rc) rc = fat_flush(fs);
    if (!rc)                                               /* 3c. publish the new size */
        rc = publish_size(fs, &f, f.first_cluster ? f.first_cluster : first_new, newsize);

    if (!rc)
        printf("appended %" PRIu32 " bytes to '%s': now %" PRIu32 " bytes, %" PRIu32
               " new cluster%s\n", n, path, newsize, extra, extra == 1 ? "" : "s");
    else
        fprintf(stderr, "append FAILED part-way: the file keeps its old size\n");
    return rc;
}
