#ifndef FAT16_H
#define FAT16_H
#include "sd.h"
#include <stddef.h>
#include <stdint.h>

/* ---- configuration (lesson 16): override with -D... on small targets ---- */
#define FAT16_LFN_MAX 255         /* longest long file name, in UTF-16 units      */
#ifndef FAT16_NAME_MAX
#define FAT16_NAME_MAX (FAT16_LFN_MAX * 3 + 1)  /* bytes for a UTF-8 long name;
                                                   longer names are cut off      */
#endif
#ifndef FAT16_IO_SECTORS
#define FAT16_IO_SECTORS 8        /* I/O buffer inside fat16_t: 8 x 512 = 4 KB    */
#endif
#ifndef FAT16_CHECK_DEPTH
#define FAT16_CHECK_DEPTH 16      /* deepest directory nesting fat16_check follows */
#endif

/* Everything we need to know about a mounted FAT16 volume.
 * All *_lba fields are absolute block numbers on the card. */
typedef struct {
    sd_t    *sd;
    uint32_t part_lba;          /* first block of the partition (boot sector)   */

    /* copied from the boot sector (BPB) */
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  num_fats;
    uint16_t root_entries;
    uint16_t sectors_per_fat;
    uint32_t total_sectors;
    char     oem[9];
    char     label[12];
    char     fstype[9];

    /* computed layout */
    uint32_t fat_lba;           /* first FAT                                    */
    uint32_t root_lba;          /* root directory                               */
    uint32_t root_sectors;
    uint32_t data_lba;          /* cluster 2 starts here                        */
    uint32_t cluster_count;

    /* one-sector cache for FAT lookups (lesson 9), write-back (lesson 11) */
    uint32_t fat_cache_lba;     /* which FAT sector is in fat_cache, or UINT32_MAX */
    int      fat_cache_dirty;   /* changed in memory, not yet on the card        */
    uint8_t  fat_cache[SD_BLOCK_SIZE];

    /* file data passes through here (lesson 16: instead of malloc) */
    uint8_t  io[FAT16_IO_SECTORS * SD_BLOCK_SIZE];

    int      quiet;             /* 1: fat16_find prints no errors (lesson 19)    */
} fat16_t;

/* Where a 32-byte directory entry lives on the card (lessons 11, 12). */
typedef struct { uint32_t lba; uint16_t off; } fat16_slot_t;

/* One parsed 32-byte directory entry. */
typedef struct {
    char     name[13];          /* "NAME.EXT", '\0'-terminated                  */
    char     long_name[FAT16_NAME_MAX]; /* UTF-8, "" if none (lesson 10)        */
    uint8_t  attr;
    uint16_t first_cluster;     /* 0 = no data (empty file) or the root dir     */
    uint32_t size;
    uint16_t date, time;        /* last write, packed DOS format                */
    int      deleted;
    uint8_t      nslots;        /* entries on disk: LFN pieces + the 8.3 entry  */
    fat16_slot_t slots[21];     /* ... and where they are (lesson 12)           */
} fat16_dirent_t;

/* Result of fat16_check (lesson 12). */
typedef struct {
    uint32_t files, dirs, used_clusters;
    uint32_t fat_mismatch;      /* FAT entries that differ between the copies  */
    uint32_t broken_chains;     /* chain hits a free/bad/invalid entry, or loops */
    uint32_t cross_linked;      /* a cluster claimed by two files              */
    uint32_t size_mismatch;     /* chain length doesn't fit the file size      */
    uint32_t lost_clusters;     /* marked used, but no file owns them          */
} fat16_check_t;

#define FAT_ATTR_READONLY  0x01
#define FAT_ATTR_HIDDEN    0x02
#define FAT_ATTR_SYSTEM    0x04
#define FAT_ATTR_VOLUME_ID 0x08
#define FAT_ATTR_DIRECTORY 0x10
#define FAT_ATTR_ARCHIVE   0x20
#define FAT_ATTR_LFN       0x0F  /* long-file-name piece, not a real file      */

/* FAT16 entry values */
#define FAT16_FREE         0x0000
#define FAT16_BAD          0xFFF7
#define FAT16_EOC          0xFFF8  /* >= this: end of chain                    */

/* Data in and out without FILE* (lesson 16): the caller decides where the
 * bytes come from and where they go (a file, a buffer, a UART, ...). */
typedef size_t (*fat16_read_fn)(void *ctx, uint8_t *buf, size_t n);        /* returns n */
typedef int    (*fat16_write_fn)(void *ctx, const uint8_t *buf, size_t n); /* 0 = ok   */

/* lesson 8 */
int      fat16_mount(fat16_t *fs, sd_t *sd);
void     fat16_print_info(const fat16_t *fs);
uint32_t fat16_cluster_lba(const fat16_t *fs, uint16_t cluster);

/* lesson 9 */
int      fat16_next_cluster(fat16_t *fs, uint16_t cluster, uint16_t *next);
int      fat16_find(fat16_t *fs, const char *path, fat16_dirent_t *out);
int      fat16_list(fat16_t *fs, const char *path, int show_deleted);
int      fat16_cat(fat16_t *fs, const char *path, fat16_write_fn out, void *ctx);
int      fat16_print_chain(fat16_t *fs, const char *path);

/* lesson 11: create a new file `name` in directory `dir_path` with
 * `size` bytes read through `in`. Refuses to overwrite an existing name. */
int      fat16_put(fat16_t *fs, const char *dir_path, const char *name,
                   fat16_read_fn in, void *ctx, uint32_t size);

/* lesson 12 */
int      fat16_rm(fat16_t *fs, const char *path);

/* lesson 13: "a/b/new" creates directory "new" in "a/b"; rmdir needs it empty */
int      fat16_mkdir(fat16_t *fs, const char *path);

/* lesson 18: add n bytes (read through `in`) to the end of an existing file */
int      fat16_append(fat16_t *fs, const char *path, fat16_read_fn in, void *ctx,
                      uint32_t n);
int      fat16_rmdir(fat16_t *fs, const char *path);
/* Read-only consistency check. Returns the number of problems (0 = clean),
 * or -1 on a read error. print = 1 lists each problem on stdout.
 * work: fat16_check_work_size(fs) bytes from the CALLER (lesson 16). */
size_t   fat16_check_work_size(const fat16_t *fs);
int      fat16_check(fat16_t *fs, fat16_check_t *r, int print,
                     uint8_t *work, size_t work_size);
#endif
