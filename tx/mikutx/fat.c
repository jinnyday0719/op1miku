#include <string.h>
#include "op1_feature.h"
#include "fat.h"

/* Original OP-1 R246 tape image geometry, also used by Hundekraft's four tapes
 * (kennel/kn_tapes.c). The independent read-only descriptor never alters FAT. */
enum {
    SECTOR = 512, CLUSTER = 8192,
    FAT_START = 0x1000, FAT_BYTES = 0x18000,
    ROOT_START = 0x31000, DATA_START = 0x35000,
    DIRECTORY_ENTRY = 32, END_OF_CHAIN = 0xfff8,
};

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16;
}

static int read_at(MkDiskFile *file, uint32_t offset, void *data, unsigned size)
{
    uint8_t *out = data;
    static uint8_t page[2048] __attribute__((aligned(4)));
    while (size) {
        unsigned skip = offset & 1u;
        uint32_t start = offset - skip;
        int staged = skip || ((uintptr_t)out & 1u);
        unsigned count = size;
        if (staged && count > sizeof(page) - (offset % sizeof(page)))
            count = sizeof(page) - (offset % sizeof(page));
        if (file->position != start) {
            if (op1_file_seek(file->fd, (int32_t)start, 0) != (int32_t)start) return 0;
        }
        int got = op1_file_read(file->fd, staged ? page : out, (int)(count + skip));
        if (got <= (int)skip || (unsigned)got > count + skip) return 0;
        file->position = start + (unsigned)got;
        unsigned used = (unsigned)got - skip;
        if (staged) memcpy(out, page + skip, used);
        size -= used;
        offset += used;
        out += used;
    }
    return 1;
}

void mk_disk_close(MkDiskFile *file)
{
    if (file->fd >= 0) {
        op1_file_close(file->fd);
        file->fd = -1;
    }
}

MkInbox mk_disk_open_inbox(MkDiskFile *file, const char *image_path, unsigned command_size)
{
    int fd = op1_file_open(image_path, OP1_FILE_READ);
    file->fd = fd;
    if (fd < 0)
        return INBOX_UNAVAILABLE;
    int32_t image_size = op1_file_seek(fd, 0, 2);
    uint8_t *sector = file->fat;
    MkInbox result = INBOX_UNAVAILABLE;
    MkInbox found = INBOX_EMPTY;
    unsigned first_cluster = 0;
    uint32_t file_size = 0;
    if (image_size < DATA_START)
        goto done;
    file->position = (uint32_t)image_size;
    if (!read_at(file, 0, sector, SECTOR))
        goto done;

    if (get16(sector + 510) != 0xaa55 || get16(sector + 11) != SECTOR ||
        sector[13] != CLUSTER / SECTOR || get16(sector + 14) != FAT_START / SECTOR || sector[16] != 2 ||
        get16(sector + 17) != (DATA_START - ROOT_START) / DIRECTORY_ENTRY ||
        get16(sector + 22) != FAT_BYTES / SECTOR)
        goto done;

    uint32_t sectors = get16(sector + 19);
    if (!sectors)
        sectors = get32(sector + 32);
    if (sectors <= DATA_START / SECTOR || sectors > (uint32_t)image_size / SECTOR)
        goto done;
    uint32_t clusters = (sectors - DATA_START / SECTOR) / (CLUSTER / SECTOR);
    if (clusters < 4085 || clusters >= 65525 || clusters + 2 > FAT_BYTES / 2)
        goto done;

    for (uint32_t offset = ROOT_START; offset < DATA_START; offset += SECTOR) {
        if (!read_at(file, offset, sector, SECTOR))
            goto done;
        for (unsigned i = 0; i < SECTOR; i += DIRECTORY_ENTRY) {
            const uint8_t *entry = sector + i;
            if (!entry[0])
                goto root_end;
            if (entry[0] == 0xe5 || entry[11] == 0x0f)
                continue;
            MkInbox kind;
            if (!memcmp(entry, "MIKU    SCB", 11))
                kind = INBOX_BANK;
            else if (!memcmp(entry, "MIKUDEL TXT", 11))
                kind = INBOX_DELETE;
            else
                continue;

            if (found != INBOX_EMPTY &&
                ((found == INBOX_DELETE || found == INBOX_BAD_DELETE) != (kind == INBOX_DELETE))) {
                result = INBOX_CONFLICT;
                goto done;
            }
            unsigned cluster = get16(entry + 26);
            uint32_t length = get32(entry + 28);
            if (found != INBOX_EMPTY || (entry[11] & 0x18) || get16(entry + 20) ||
                !length || length > clusters * CLUSTER || cluster < 2 || cluster > clusters + 1 ||
                (kind == INBOX_DELETE && length != command_size)) {
                found = kind == INBOX_BANK ? INBOX_BAD_BANK : INBOX_BAD_DELETE;
                continue;
            }
            found = kind;
            first_cluster = cluster;
            file_size = length;
        }
    }

root_end:
    if (found == INBOX_BANK || found == INBOX_DELETE) {
        file->remaining = file_size;
        file->cluster_offset = 0;
        file->fat_sector = UINT32_MAX;
        file->cluster = (uint16_t)first_cluster;
        file->last_cluster = (uint16_t)(clusters + 1);
        return found;
    }
    result = found;
done:
    mk_disk_close(file);
    return result;
}

static int next_cluster(MkDiskFile *file)
{
    uint32_t entry = (uint32_t)file->cluster * 2;
    uint32_t sector = FAT_START + entry / SECTOR * SECTOR;
    if (file->fat_sector != sector) {
        if (!read_at(file, sector, file->fat, SECTOR))
            return -1;
        file->fat_sector = sector;
    }
    return (int)get16(file->fat + entry % SECTOR);
}

static int advance(MkDiskFile *file, void *data, unsigned size)
{
    uint8_t *out = data;
    if (file->fd < 0 || size > file->remaining)
        return 0;
    while (size) {
        uint32_t cluster_start = DATA_START + ((uint32_t)file->cluster - 2) * CLUSTER;
        unsigned count = CLUSTER - file->cluster_offset;
        if (count > size)
            count = size;
        if (out && !read_at(file, cluster_start + file->cluster_offset, out, count))
            break;
        file->remaining -= count;
        file->cluster_offset += count;
        if (file->cluster_offset == CLUSTER || !file->remaining) {
            int next = next_cluster(file);
            if (!file->remaining ? next < END_OF_CHAIN : next < 2 || next > file->last_cluster)
                break;
            file->cluster = (uint16_t)next;
            file->cluster_offset = 0;
        }
        if (out) out += count;
        size -= count;
    }
    if (!size)
        return 1;
    mk_disk_close(file);
    return 0;
}

int mk_disk_read(MkDiskFile *file, void *data, unsigned size)
{
    return (!size || data) && advance(file, data, size);
}

int mk_disk_skip(MkDiskFile *file, unsigned size)
{
    return advance(file, NULL, size);
}
