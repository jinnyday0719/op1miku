#include <stdint.h>
#include <string.h>

#include "fat.h"
#include "op1_feature.h"
#include "op1_feature_tape.h"

enum { BUNDLE_HEADER_BYTES = 20, BANK_HEADER_BYTES = 20, FORMAT_BYTES = 52, PREFLIGHT_BYTES = 65536, CHUNK_BYTES = 8192, POLL_PASSES = 64, RETRY_PASSES = 512 };
enum Stage { INACTIVE, WAITING, CHECKING, COPYING_ART, COPYING, COMPLETE };

static const char bank_path[] = "/yaffs2/user/miku.scb";
static const char delete_command[] = "MIKU DELETE BANK\n";
static const char *const tape_paths[] = {
    "/yaffs2/user/tape_c.raw", "/yaffs2/user/tape2/tape_c.raw",
    "/yaffs2/user/tape3/tape_c.raw", "/yaffs2/user/tape4/tape_c.raw",
};

static MkDiskFile source = {.fd = -1};
static uint8_t buffer[CHUNK_BYTES] __attribute__((aligned(4)));
static enum Stage stage;
static unsigned poll_delay;
static unsigned bank_size;
static const char art_path[] = "/yaffs2/user/miku.svg";
static unsigned portrait_remaining, portrait_size;
static uint32_t portrait_crc;
static int destination = -1;
static const char *writing_path;
static unsigned first_cluster;

static uint32_t crc, expected_crc;
static const char *complete_message;
static unsigned save_percent, next_mark, refresh_passes;

/* ceil(bank_size * percent / 100), without overflow on Blackfin. */
static unsigned progress_mark(unsigned percent)
{
    return (bank_size / 100) * percent + ((bank_size % 100) * percent + 99) / 100;
}

static void show_progress(void)
{
    char text[20];
    const char *label = "miku save ";
    unsigned value = save_percent;
    unsigned n = 0;
    while (*label)
        text[n++] = *label++;
    if (value >= 10)
        text[n++] = '0' + value / 10;
    text[n++] = '0' + value % 10;
    text[n++] = '%';
    text[n] = 0;
    op1_toast(text);
    refresh_passes = 0;
}

static void start_copy(void)
{
    stage = COPYING;
    save_percent = 0;
    next_mark = progress_mark(1);
    show_progress();
}

static void update_progress(void)
{
    unsigned done = bank_size - source.remaining;
    unsigned before = save_percent;
    while (save_percent < 99 && done >= next_mark) {
        ++save_percent;
        next_mark = progress_mark(save_percent + 1);
    }
    if (++refresh_passes >= 48 || before != save_percent)
        show_progress();
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t update_crc(uint32_t value, const uint8_t *bytes, unsigned count)
{
    /* Reflected CRC-32 polynomial 0xedb88320, advanced by eight bits per entry. */
    static const uint32_t byte_crc[256] = {
        0x00000000u, 0x77073096u, 0xee0e612cu, 0x990951bau, 0x076dc419u, 0x706af48fu,
        0xe963a535u, 0x9e6495a3u, 0x0edb8832u, 0x79dcb8a4u, 0xe0d5e91eu, 0x97d2d988u,
        0x09b64c2bu, 0x7eb17cbdu, 0xe7b82d07u, 0x90bf1d91u, 0x1db71064u, 0x6ab020f2u,
        0xf3b97148u, 0x84be41deu, 0x1adad47du, 0x6ddde4ebu, 0xf4d4b551u, 0x83d385c7u,
        0x136c9856u, 0x646ba8c0u, 0xfd62f97au, 0x8a65c9ecu, 0x14015c4fu, 0x63066cd9u,
        0xfa0f3d63u, 0x8d080df5u, 0x3b6e20c8u, 0x4c69105eu, 0xd56041e4u, 0xa2677172u,
        0x3c03e4d1u, 0x4b04d447u, 0xd20d85fdu, 0xa50ab56bu, 0x35b5a8fau, 0x42b2986cu,
        0xdbbbc9d6u, 0xacbcf940u, 0x32d86ce3u, 0x45df5c75u, 0xdcd60dcfu, 0xabd13d59u,
        0x26d930acu, 0x51de003au, 0xc8d75180u, 0xbfd06116u, 0x21b4f4b5u, 0x56b3c423u,
        0xcfba9599u, 0xb8bda50fu, 0x2802b89eu, 0x5f058808u, 0xc60cd9b2u, 0xb10be924u,
        0x2f6f7c87u, 0x58684c11u, 0xc1611dabu, 0xb6662d3du, 0x76dc4190u, 0x01db7106u,
        0x98d220bcu, 0xefd5102au, 0x71b18589u, 0x06b6b51fu, 0x9fbfe4a5u, 0xe8b8d433u,
        0x7807c9a2u, 0x0f00f934u, 0x9609a88eu, 0xe10e9818u, 0x7f6a0dbbu, 0x086d3d2du,
        0x91646c97u, 0xe6635c01u, 0x6b6b51f4u, 0x1c6c6162u, 0x856530d8u, 0xf262004eu,
        0x6c0695edu, 0x1b01a57bu, 0x8208f4c1u, 0xf50fc457u, 0x65b0d9c6u, 0x12b7e950u,
        0x8bbeb8eau, 0xfcb9887cu, 0x62dd1ddfu, 0x15da2d49u, 0x8cd37cf3u, 0xfbd44c65u,
        0x4db26158u, 0x3ab551ceu, 0xa3bc0074u, 0xd4bb30e2u, 0x4adfa541u, 0x3dd895d7u,
        0xa4d1c46du, 0xd3d6f4fbu, 0x4369e96au, 0x346ed9fcu, 0xad678846u, 0xda60b8d0u,
        0x44042d73u, 0x33031de5u, 0xaa0a4c5fu, 0xdd0d7cc9u, 0x5005713cu, 0x270241aau,
        0xbe0b1010u, 0xc90c2086u, 0x5768b525u, 0x206f85b3u, 0xb966d409u, 0xce61e49fu,
        0x5edef90eu, 0x29d9c998u, 0xb0d09822u, 0xc7d7a8b4u, 0x59b33d17u, 0x2eb40d81u,
        0xb7bd5c3bu, 0xc0ba6cadu, 0xedb88320u, 0x9abfb3b6u, 0x03b6e20cu, 0x74b1d29au,
        0xead54739u, 0x9dd277afu, 0x04db2615u, 0x73dc1683u, 0xe3630b12u, 0x94643b84u,
        0x0d6d6a3eu, 0x7a6a5aa8u, 0xe40ecf0bu, 0x9309ff9du, 0x0a00ae27u, 0x7d079eb1u,
        0xf00f9344u, 0x8708a3d2u, 0x1e01f268u, 0x6906c2feu, 0xf762575du, 0x806567cbu,
        0x196c3671u, 0x6e6b06e7u, 0xfed41b76u, 0x89d32be0u, 0x10da7a5au, 0x67dd4accu,
        0xf9b9df6fu, 0x8ebeeff9u, 0x17b7be43u, 0x60b08ed5u, 0xd6d6a3e8u, 0xa1d1937eu,
        0x38d8c2c4u, 0x4fdff252u, 0xd1bb67f1u, 0xa6bc5767u, 0x3fb506ddu, 0x48b2364bu,
        0xd80d2bdau, 0xaf0a1b4cu, 0x36034af6u, 0x41047a60u, 0xdf60efc3u, 0xa867df55u,
        0x316e8eefu, 0x4669be79u, 0xcb61b38cu, 0xbc66831au, 0x256fd2a0u, 0x5268e236u,
        0xcc0c7795u, 0xbb0b4703u, 0x220216b9u, 0x5505262fu, 0xc5ba3bbeu, 0xb2bd0b28u,
        0x2bb45a92u, 0x5cb36a04u, 0xc2d7ffa7u, 0xb5d0cf31u, 0x2cd99e8bu, 0x5bdeae1du,
        0x9b64c2b0u, 0xec63f226u, 0x756aa39cu, 0x026d930au, 0x9c0906a9u, 0xeb0e363fu,
        0x72076785u, 0x05005713u, 0x95bf4a82u, 0xe2b87a14u, 0x7bb12baeu, 0x0cb61b38u,
        0x92d28e9bu, 0xe5d5be0du, 0x7cdcefb7u, 0x0bdbdf21u, 0x86d3d2d4u, 0xf1d4e242u,
        0x68ddb3f8u, 0x1fda836eu, 0x81be16cdu, 0xf6b9265bu, 0x6fb077e1u, 0x18b74777u,
        0x88085ae6u, 0xff0f6a70u, 0x66063bcau, 0x11010b5cu, 0x8f659effu, 0xf862ae69u,
        0x616bffd3u, 0x166ccf45u, 0xa00ae278u, 0xd70dd2eeu, 0x4e048354u, 0x3903b3c2u,
        0xa7672661u, 0xd06016f7u, 0x4969474du, 0x3e6e77dbu, 0xaed16a4au, 0xd9d65adcu,
        0x40df0b66u, 0x37d83bf0u, 0xa9bcae53u, 0xdebb9ec5u, 0x47b2cf7fu, 0x30b5ffe9u,
        0xbdbdf21cu, 0xcabac28au, 0x53b39330u, 0x24b4a3a6u, 0xbad03605u, 0xcdd70693u,
        0x54de5729u, 0x23d967bfu, 0xb3667a2eu, 0xc4614ab8u, 0x5d681b02u, 0x2a6f2b94u,
        0xb40bbe37u, 0xc30c8ea1u, 0x5a05df1bu, 0x2d02ef8du,
    };
    while (count--)
        value = (value >> 8) ^ byte_crc[(value ^ *bytes++) & 255u];
    return value;
}

static void close_transfer(void)
{
    mk_disk_close(&source);
    if (destination >= 0) {
        op1_file_close(destination);
        destination = -1;
    }
}

static void retry(const char *message)
{
    const char *partial = destination >= 0 ? writing_path : NULL;
    close_transfer();
    if (partial) op1_file_unlink(partial);
    stage = WAITING;
    poll_delay = RETRY_PASSES;
    if (message) op1_toast(message);
}

static void complete(const char *message)
{
    stage = COMPLETE;
    complete_message = message;
    op1_toast(message);
}

static int remove_path(const char *path)
{
    if (!op1_file_unlink(path)) return 1;
    int fd = op1_file_open(path, OP1_FILE_WRITE | OP1_FILE_CREATE);
    if (fd < 0) return 0;
    int closed = op1_file_close(fd);
    int removed = op1_file_unlink(path);
    return !closed && !removed;
}

static int clear_pair(void)
{
    int bank = remove_path(bank_path);
    int art = remove_path(art_path);
    return bank && art;
}

static int current_bank(const uint8_t *p)
{
    if (bank_size < FORMAT_BYTES || memcmp(p, "MIKUSCB4M140", 12)) return 0;
    uint32_t bytes = get32(p + 12);
    return bytes >= 32 && bytes <= 65536 && bytes <= bank_size - BANK_HEADER_BYTES &&
           !memcmp(p + 20, "MIKUDIR1", 8) && get32(p + 32) == 0x42b69017u &&
           p[36] == 4 && p[37] == 0;
}

static void scan_inbox(void)
{
    unsigned tape = (unsigned)op1_tape_current();
    if (tape >= sizeof tape_paths / sizeof tape_paths[0]) return;
    MkInbox entry = mk_disk_open_inbox(&source, tape_paths[tape], sizeof delete_command - 1);
    switch (entry) {
    case INBOX_CONFLICT:
        retry("miku conflict");
        return;
    case INBOX_BAD_BANK:
        retry("miku file invalid");
        return;
    case INBOX_BAD_DELETE:
        retry("miku delete file invalid");
        return;
    case INBOX_DELETE:
        if (!mk_disk_read(&source, buffer, sizeof delete_command - 1) ||
            memcmp(buffer, delete_command, sizeof delete_command - 1)) {
            retry("miku delete file invalid");
            return;
        }
        mk_disk_close(&source);
        if (clear_pair()) complete("miku bank cleared");
        else retry("miku delete fail");
        return;
    case INBOX_BANK:
        break;
    default:
        return;
    }
    if (source.remaining < BUNDLE_HEADER_BYTES || source.remaining > 40000000u || !mk_disk_read(&source, buffer, BUNDLE_HEADER_BYTES)) {
        retry("miku file invalid");
        return;
    }
    portrait_size = get32(buffer + 8);
    bank_size = get32(buffer + 12);
    portrait_crc = get32(buffer + 16);
    if (memcmp(buffer, "MIKUSVG2", 8)) { retry(NULL); return; }
    if (!portrait_size || source.remaining < portrait_size ||
        bank_size != source.remaining - portrait_size || bank_size < FORMAT_BYTES) {
        retry("miku file invalid");
        return;
    }
    portrait_remaining = portrait_size;
    first_cluster = source.cluster;
    stage = CHECKING;
}

static void preflight(void)
{
    if (portrait_remaining) {
        unsigned count = portrait_remaining < PREFLIGHT_BYTES ? portrait_remaining : PREFLIGHT_BYTES;
        if (!mk_disk_skip(&source, count)) { retry("miku read fail"); return; }
        portrait_remaining -= count;
        return;
    }
    if (!mk_disk_read(&source, buffer, FORMAT_BYTES)) { retry("miku read fail"); return; }
    if (!current_bank(buffer)) { retry(NULL); return; }
    source.cluster = (uint16_t)first_cluster;
    source.cluster_offset = BUNDLE_HEADER_BYTES;
    source.remaining = portrait_size + bank_size;
    portrait_remaining = portrait_size;
    writing_path = art_path;
    destination = op1_file_open(art_path, OP1_FILE_WRITE | OP1_FILE_CREATE | OP1_FILE_TRUNC);
    if (destination < 0) {
        retry("miku write fail");
        return;
    }
    crc = UINT32_MAX;
    stage = COPYING_ART;
    op1_toast("miku save art");
}

static int write_chunk(unsigned count, unsigned offset)
{
    uint8_t *cursor = buffer;
    while (count) {
        unsigned request = count;
        uint8_t *data = cursor;
        if ((uintptr_t)cursor & 1u) {
            buffer[0] = *cursor;
            data = buffer;
            request = 1;
        } else if (offset & 1u) {
            unsigned room = 2048 - offset % 2048;
            if (request > room) request = room;
        }
        int wrote = op1_file_write(destination, data, (int)request);
        if (wrote <= 0 || (unsigned)wrote > request) return 0;
        cursor += wrote;
        count -= (unsigned)wrote;
        offset += (unsigned)wrote;
    }
    return 1;
}

static void advance_art(void)
{
    unsigned count = portrait_remaining < CHUNK_BYTES ? portrait_remaining : CHUNK_BYTES;
    if (!mk_disk_read(&source, buffer, count)) { retry("miku read fail"); return; }
    crc = update_crc(crc, buffer, count);
    if (count == portrait_remaining && ~crc != portrait_crc) { retry("miku art invalid"); return; }
    if (!write_chunk(count, portrait_size - portrait_remaining)) { retry("miku write fail"); return; }
    portrait_remaining -= count;
    if (portrait_remaining) return;
    int status = op1_file_close(destination);
    destination = -1;
    if (status) { op1_file_unlink(art_path); retry("miku write fail"); return; }
    start_copy();
}

static void advance_bank(void)
{
    const int first = source.remaining == bank_size;
    const unsigned count = source.remaining < CHUNK_BYTES ? source.remaining : CHUNK_BYTES;
    if (!mk_disk_read(&source, buffer, count)) {
        retry("miku read fail");
        return;
    }

    if (first) {
        if (!current_bank(buffer)) {
            retry(NULL);
            return;
        }
        expected_crc = get32(buffer + 16);
        /* SCB4's CRC covers both counts and the bytes after the header. */
        crc = update_crc(UINT32_MAX, buffer + 8, 8);
    }
    unsigned skip = first ? BANK_HEADER_BYTES : 0;
    crc = update_crc(crc, buffer + skip, count - skip);
    if (!source.remaining && ~crc != expected_crc) {
        retry("miku crc fail");
        return;
    }

    if (first) {
        writing_path = bank_path;
        destination = op1_file_open(bank_path, OP1_FILE_WRITE | OP1_FILE_CREATE | OP1_FILE_TRUNC);
    }
    if (destination < 0 || !write_chunk(count, bank_size - source.remaining - count)) {
        retry("miku write fail");
        return;
    }
    if (source.remaining) {
        update_progress();
        return;
    }

    int closed = op1_file_close(destination);
    destination = -1;
    mk_disk_close(&source);
    if (closed) {
        op1_file_unlink(bank_path);
        retry("miku write fail");
        return;
    }
    complete("miku ready");
}

static void event(int id, int32_t argument)
{
    if (id == OP1_EV_DISK) {
        const char *message = stage == COMPLETE ? complete_message : 0;
        close_transfer();
        stage = argument ? WAITING : INACTIVE;
        poll_delay = POLL_PASSES;
        if (!argument && message)
            op1_toast(message);
        return;
    }
    if (id != OP1_EV_SERVICE)
        return;
    if (stage == WAITING && !--poll_delay) {
        poll_delay = POLL_PASSES;
        scan_inbox();
        return;
    }
    if (stage == CHECKING) preflight();
    else if (stage == COPYING_ART) advance_art();
    else if (stage == COPYING)
        advance_bank();
}

const op1_feature_t FEATURE_mikutx = {
    .api = OP1_FEATURE_API,
    .priority = 1000,
    .name = "mikutx",
    .event = event,
};

