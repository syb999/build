#ifndef WIN_FAT_H
#define WIN_FAT_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    void *ctx;
    int (*read)(void *ctx, uint64_t off, void *buf, size_t len);
    int (*write)(void *ctx, uint64_t off, const void *buf, size_t len);
} FatIo;

typedef struct {
    FatIo io;
    uint64_t base;             /* byte offset of partition in the disk */
    uint32_t bytes_per_sec;
    uint32_t sec_per_clus;
    uint32_t reserved_sec;
    uint32_t num_fats;
    uint32_t root_entries;
    uint32_t total_sec;
    uint32_t fat_size;         /* sectors per FAT */
    uint32_t root_dir_sec;
    uint32_t root_sec;
    uint32_t first_data_sec;
    uint32_t clusters;
    uint32_t root_cluster;
    int is_fat32;
    uint8_t *fat_cache;
    size_t fat_cache_len;
} Fat;

int fat_init(Fat *f, FatIo io, uint64_t part_offset, char *err, size_t errsz);
void fat_close(Fat *f);
int fat_read_file(Fat *f, const char *path, uint8_t **out, size_t *outlen, char *err, size_t errsz);
int fat_write_root_file(Fat *f, const char *name83, const uint8_t *data, size_t len, char *err, size_t errsz);
int fat_file_exists(Fat *f, const char *path, int *exists, char *err, size_t errsz);
#endif
