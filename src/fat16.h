#ifndef FAT16_H
#define FAT16_H
#include "sd.h"
#include <stdint.h>
#include <stdio.h>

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

    /* one-sector cache for FAT lookups (lesson 9) */
    uint32_t fat_cache_lba;     /* which FAT sector is in fat_cache, or UINT32_MAX */
    uint8_t  fat_cache[SD_BLOCK_SIZE];
} fat16_t;

#define FAT16_LFN_MAX 255     /* longest long file name, in UTF-16 units      */

/* One parsed 32-byte directory entry. */
typedef struct {
    char     name[13];          /* "NAME.EXT", '\0'-terminated                  */
    char     long_name[FAT16_LFN_MAX * 3 + 1]; /* UTF-8, "" if none (lesson 10) */
    uint8_t  attr;
    uint16_t first_cluster;     /* 0 = no data (empty file) or the root dir     */
    uint32_t size;
    uint16_t date, time;        /* last write, packed DOS format                */
    int      deleted;
} fat16_dirent_t;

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

/* lesson 8 */
int      fat16_mount(fat16_t *fs, sd_t *sd);
void     fat16_print_info(const fat16_t *fs);
uint32_t fat16_cluster_lba(const fat16_t *fs, uint16_t cluster);

/* lesson 9 */
int      fat16_next_cluster(fat16_t *fs, uint16_t cluster, uint16_t *next);
int      fat16_find(fat16_t *fs, const char *path, fat16_dirent_t *out);
int      fat16_list(fat16_t *fs, const char *path, int show_deleted);
int      fat16_cat(fat16_t *fs, const char *path, FILE *out);
int      fat16_print_chain(fat16_t *fs, const char *path);
#endif
