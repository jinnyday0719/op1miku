#ifndef MIKU_DISK_FAT_H
#define MIKU_DISK_FAT_H

#include <stdint.h>

typedef struct {
    int fd;
    uint32_t position; /* Absolute offset of the private tape-image descriptor. */
    uint32_t remaining, cluster_offset, fat_sector;
    uint16_t cluster, last_cluster;
    uint8_t fat[512];
} MkDiskFile;

typedef enum {
    INBOX_UNAVAILABLE, INBOX_EMPTY, INBOX_BANK, INBOX_DELETE,
    INBOX_CONFLICT, INBOX_BAD_BANK, INBOX_BAD_DELETE
} MkInbox;

MkInbox mk_disk_open_inbox(MkDiskFile *file, const char *image_path, unsigned command_size);

/* Reads exactly size bytes on success. An I/O or FAT error closes the reader. */
int mk_disk_read(MkDiskFile *file, void *data, unsigned size);
void mk_disk_close(MkDiskFile *file);

int mk_disk_skip(MkDiskFile *file, unsigned size);

#endif
