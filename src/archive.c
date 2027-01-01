#include <stddef.h>
#include <stdint.h>
#include <core.h>

#include "archive.h"
#include "stdutils.h"
#include "zar.h"

#define HEADER_SIZE 5
#define RECORD_SIZE (4 + ZAR_MAX_FILENAME)
#define TRANSFER_SIZE 512

typedef struct {
    union {
        char filename[FILENAME_LEN_MAX];
        const char* path;
        uint16_t position;
    } source;
    uint16_t size;
    char name[ZAR_MAX_FILENAME];
} archive_entry_t;

typedef struct {
    char path[PATH_MAX];
    uint16_t size;
    union {
        uint8_t bytes[TRANSFER_SIZE];
        zos_stat_t file;
        zos_dir_entry_t entry;
        int32_t offset;
    } data;
} archive_io_t;

static archive_entry_t entries[ZAR_MAX_ENTRIES];
static uint16_t entry_count;
static uint16_t archive_size;

// At least one of the two buffers fits entirely within a ZealOS virtual page.
static archive_io_t io_slots[2];
static archive_io_t* io;

static void start_archive(void)
{
    io = &io_slots[0];
    if (((uintptr_t) io & 0x3fff) + sizeof(*io) > 0x4000) {
        io = &io_slots[1];
    }
    entry_count = 0;
    archive_size = HEADER_SIZE;
}

static zos_err_t finish_file(zos_dev_t fd, zos_err_t err)
{
    zos_err_t close_err = close(fd);
    return err == ERR_SUCCESS ? close_err : err;
}

static const char* basename_of(const char* path)
{
    if (path[0] && path[1] == ':') {
        path += 2;
    }
    const char* base = path;
    for (; *path; path++) {
        if (*path == '/') {
            base = path + 1;
        }
    }
    return base;
}

static zos_err_t source_path(const char* directory, const char* name)
{
    uint16_t length = 0;
    if (directory != NULL) {
        length = str_len(directory);
        if (length >= PATH_MAX - 1) {
            return ERR_PATH_TOO_LONG;
        }
        mem_cpy(io->path, directory, length);
        if (length && io->path[length - 1] != '/') {
            io->path[length++] = '/';
        }
    }
    uint16_t name_length = str_len(name);
    if (length + name_length >= PATH_MAX) {
        return ERR_PATH_TOO_LONG;
    }
    mem_cpy(io->path + length, name, name_length + 1);
    return ERR_SUCCESS;
}

static uint8_t copy_alphanumeric(char* dst, const char* start, const char* end, uint8_t limit)
{
    uint8_t length = 0;
    for (; start < end && length < limit; start++) {
        char ch = *start;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9')) {
            dst[length++] = ch;
        }
    }
    return length;
}

static uint8_t name_used(const char* name, uint16_t count)
{
    for (uint16_t i = 0; i < count; i++) {
        if (mem_cmp(entries[i].name, name, ZAR_MAX_FILENAME) == 0) {
            return 1;
        }
    }
    return 0;
}

static zos_err_t set_entry_name(uint16_t index, const char* filename)
{
    const char* extension = NULL;
    const char* end = filename;
    // Like splitext(), leading dots do not start an extension.
    while (*end == '.') {
        end++;
    }
    for (; *end; end++) {
        if (*end == '.') {
            extension = end;
        }
    }

    char* name = entries[index].name;
    mem_set(name, 0, ZAR_MAX_FILENAME);
    uint8_t length = copy_alphanumeric(name, filename, extension ? extension : end,
                                       ZAR_MAX_BASENAME);
    if (length == 0) {
        return ERR_INVALID_NAME;
    }
    if (extension != NULL) {
        copy_alphanumeric(name + ZAR_MAX_BASENAME, extension + 1, end, ZAR_MAX_EXTENSION);
    }

    if (name_used(name, index)) {
        if (length > ZAR_MAX_BASENAME - 3) {
            length = ZAR_MAX_BASENAME - 3;
        }
        uint16_t suffix = 0;
        do {
            suffix++;
            name[length] = '0' + suffix / 100;
            name[length + 1] = '0' + (suffix / 10) % 10;
            name[length + 2] = '0' + suffix % 10;
        } while (name_used(name, index));
    }
    return ERR_SUCCESS;
}

static zos_err_t reserve_entry(uint32_t size)
{
    if (entry_count == ZAR_MAX_ENTRIES) {
        return ERR_NO_MORE_ENTRIES;
    }
    if (size > (uint32_t) UINT16_MAX - RECORD_SIZE ||
        size + RECORD_SIZE > (uint32_t) UINT16_MAX - archive_size) {
        return ERR_INVALID_OFFSET;
    }
    entries[entry_count++].size = (uint16_t) size;
    archive_size += RECORD_SIZE + (uint16_t) size;
    return ERR_SUCCESS;
}

static zos_err_t external_size(const char* directory, const char* name)
{
    zos_err_t err = source_path(directory, name);
    if (err != ERR_SUCCESS) {
        return err;
    }
    err = stat(io->path, &io->data.file);
    if (err != ERR_SUCCESS) {
        return err;
    }
    if (!D_ISFILE(io->data.file.s_flags)) {
        return ERR_NOT_A_FILE;
    }
    return reserve_entry(io->data.file.s_size);
}

static zos_err_t collect_directory(const char* directory)
{
    zos_err_t err = source_path(NULL, directory);
    if (err != ERR_SUCCESS) {
        return err;
    }
    zos_dev_t dir = opendir(io->path);
    if (dir < 0) {
        return -dir;
    }

    for (;;) {
        err = readdir(dir, &io->data.entry);
        if (err != ERR_SUCCESS) {
            if (err == ERR_NO_MORE_ENTRIES) {
                err = ERR_SUCCESS;
            }
            break;
        }
        if (io->data.entry.d_name[0] == '.') {
            continue;
        }
        if (entry_count == ZAR_MAX_ENTRIES || !D_ISFILE(io->data.entry.d_flags)) {
            err = entry_count == ZAR_MAX_ENTRIES ? ERR_NO_MORE_ENTRIES : ERR_NOT_A_FILE;
            break;
        }
        char filename[FILENAME_LEN_MAX];
        mem_cpy(filename, io->data.entry.d_name, sizeof(filename));
        filename[sizeof(filename) - 1] = '\0';
        err = external_size(directory, filename);
        if (err != ERR_SUCCESS) {
            break;
        }
        mem_cpy(entries[entry_count - 1].source.filename, filename, sizeof(filename));
    }

    err = finish_file(dir, err);
    if (err != ERR_SUCCESS) {
        return err;
    }

    for (uint16_t i = 1; i < entry_count; i++) {
        archive_entry_t entry;
        mem_cpy(&entry, &entries[i], sizeof(entry));
        uint16_t j = i;
        while (j > 0 && str_cmp(entries[j - 1].source.filename, entry.source.filename) > 0) {
            mem_cpy(&entries[j], &entries[j - 1], sizeof(entry));
            j--;
        }
        mem_cpy(&entries[j], &entry, sizeof(entry));
    }
    for (uint16_t i = 0; i < entry_count; i++) {
        err = set_entry_name(i, entries[i].source.filename);
        if (err != ERR_SUCCESS) {
            return err;
        }
    }
    return ERR_SUCCESS;
}

static zos_err_t read_bytes(zos_dev_t fd, uint16_t size)
{
    io->size = size;
    zos_err_t err = read(fd, io->data.bytes, &io->size);
    if (err == ERR_SUCCESS && io->size != size) {
        return ERR_ENTRY_CORRUPTED;
    }
    return err;
}

static zos_err_t write_bytes(zos_dev_t fd, uint16_t size)
{
    io->size = size;
    zos_err_t err = write(fd, io->data.bytes, &io->size);
    if (err == ERR_SUCCESS && io->size != size) {
        return ERR_FAILURE;
    }
    return err;
}

static zos_err_t copy_bytes(zos_dev_t input, zos_dev_t output, uint16_t remaining)
{
    while (remaining > 0) {
        uint16_t size = remaining < TRANSFER_SIZE ? remaining : TRANSFER_SIZE;
        zos_err_t err = read_bytes(input, size);
        if (err != ERR_SUCCESS) {
            return err;
        }
        err = write_bytes(output, size);
        if (err != ERR_SUCCESS) {
            return err;
        }
        remaining -= size;
    }
    return ERR_SUCCESS;
}

static uint16_t get_word(const uint8_t* bytes)
{
    return (uint16_t) bytes[0] | ((uint16_t) bytes[1] << 8);
}

static void put_word(uint8_t* bytes, uint16_t value)
{
    bytes[0] = (uint8_t) value;
    bytes[1] = (uint8_t) (value >> 8);
}

static zos_err_t collect_archive(zos_dev_t fd)
{
    zos_err_t err = dstat(fd, &io->data.file);
    if (err != ERR_SUCCESS) {
        return err;
    }
    uint32_t file_size = io->data.file.s_size;
    if (file_size > UINT16_MAX) {
        return ERR_INVALID_OFFSET;
    }
    err = read_bytes(fd, HEADER_SIZE);
    if (err != ERR_SUCCESS) {
        return err;
    }
    if (mem_cmp(io->data.bytes, "ZAR", 3) != 0 || io->data.bytes[3] != 0) {
        return ERR_INVALID_FILESYSTEM;
    }

    uint8_t count = io->data.bytes[4];
    uint16_t table_end = HEADER_SIZE + count * RECORD_SIZE;
    if (table_end > file_size) {
        return ERR_ENTRY_CORRUPTED;
    }
    for (uint16_t i = 0; i < count; i++) {
        err = read_bytes(fd, RECORD_SIZE);
        if (err != ERR_SUCCESS) {
            return err;
        }
        uint16_t position = get_word(io->data.bytes);
        uint16_t size = get_word(io->data.bytes + 2);
        if (position < table_end || (uint32_t) position + size > file_size) {
            return ERR_ENTRY_CORRUPTED;
        }
        err = reserve_entry(size);
        if (err != ERR_SUCCESS) {
            return err;
        }
        entries[i].source.position = position;
        mem_cpy(entries[i].name, io->data.bytes + 4, ZAR_MAX_FILENAME);
    }
    return ERR_SUCCESS;
}

static zos_err_t copy_external(zos_dev_t output, const char* directory, const char* name,
                               uint16_t size)
{
    zos_err_t err = source_path(directory, name);
    if (err != ERR_SUCCESS) {
        return err;
    }
    zos_dev_t input = open(io->path, O_RDONLY);
    if (input < 0) {
        return -input;
    }
    err = dstat(input, &io->data.file);
    if (err == ERR_SUCCESS) {
        err = io->data.file.s_size == size ? copy_bytes(input, output, size) : ERR_ENTRY_CORRUPTED;
    }
    return finish_file(input, err);
}

static zos_err_t write_archive(zos_dev_t fd, const char* directory, zos_dev_t original,
                               uint16_t original_count, uint8_t verbose)
{
    mem_cpy(io->data.bytes, "ZAR", 3);
    io->data.bytes[3] = 0;
    io->data.bytes[4] = (uint8_t) entry_count;
    zos_err_t err = write_bytes(fd, HEADER_SIZE);
    uint16_t position = HEADER_SIZE + entry_count * RECORD_SIZE;

    for (uint16_t i = 0; err == ERR_SUCCESS && i < entry_count; i++) {
        put_word(io->data.bytes, position);
        put_word(io->data.bytes + 2, entries[i].size);
        mem_cpy(io->data.bytes + 4, entries[i].name, ZAR_MAX_FILENAME);
        err = write_bytes(fd, RECORD_SIZE);
        position += entries[i].size;
    }

    for (uint16_t i = 0; err == ERR_SUCCESS && i < entry_count; i++) {
        const archive_entry_t* entry = &entries[i];
        if (i < original_count) {
            if (entry->size > 0) {
                io->data.offset = entry->source.position;
                err = seek(original, &io->data.offset, SEEK_SET);
                if (err == ERR_SUCCESS) {
                    err = copy_bytes(original, fd, entry->size);
                }
            }
        } else {
            const char* name = directory != NULL ? entry->source.filename : entry->source.path;
            if (verbose) {
                printf("Adding %s\n", name);
            }
            err = copy_external(fd, directory, name, entry->size);
        }
    }
    return err;
}

static void remove_partial(const char* path)
{
    source_path(NULL, path);
    if (rm(io->path) != ERR_SUCCESS) {
        printf("Could not remove %s\n", path);
    }
}

static zos_err_t write_new_archive(const char* path, const char* directory, zos_dev_t original,
                                   uint16_t original_count, uint8_t verbose)
{
    zos_err_t err = source_path(NULL, path);
    if (err != ERR_SUCCESS) {
        return err;
    }
    err = stat(io->path, &io->data.file);
    if (err != ERR_NO_SUCH_ENTRY) {
        return err == ERR_SUCCESS ? ERR_ALREADY_EXIST : err;
    }
    zos_dev_t fd = open(io->path, O_WRONLY | O_CREAT);
    if (fd < 0) {
        return -fd;
    }
    err = finish_file(fd, write_archive(fd, directory, original, original_count, verbose));
    if (err != ERR_SUCCESS) {
        remove_partial(path);
    }
    return err;
}

zos_err_t create_archive(const char* output, const char* directory, uint8_t verbose)
{
    start_archive();
    zos_err_t err = collect_directory(directory);
    if (err != ERR_SUCCESS) {
        return err;
    }
    return write_new_archive(output, directory, -1, 0, verbose);
}

static zos_err_t replace_archive(const char* path, const char* staging)
{
    source_path(NULL, staging);
    zos_dev_t input = open(io->path, O_RDONLY);
    if (input < 0) {
        return -input;
    }

    source_path(NULL, path);
    zos_dev_t output = open(io->path, O_WRONLY | O_TRUNC);
    if (output < 0) {
        return finish_file(input, -output);
    }

    zos_err_t err = finish_file(output, copy_bytes(input, output, archive_size));
    return finish_file(input, err);
}

zos_err_t amend_archive(const char* path, const char* const* files,
                        uint8_t count, uint8_t verbose)
{
    static const char temporary_name[] = "ZARADD.TMP";
    char staging[PATH_MAX];
    uint16_t prefix_size = basename_of(path) - path;
    if (prefix_size + sizeof(temporary_name) > PATH_MAX) {
        return ERR_PATH_TOO_LONG;
    }
    mem_cpy(staging, path, prefix_size);
    mem_cpy(staging + prefix_size, temporary_name, sizeof(temporary_name));

    start_archive();
    zos_err_t err = source_path(NULL, path);
    if (err != ERR_SUCCESS) {
        return err;
    }
    zos_dev_t original = open(io->path, O_RDONLY);
    if (original < 0) {
        return -original;
    }
    err = collect_archive(original);
    uint16_t original_count = entry_count;
    for (uint16_t i = 0; err == ERR_SUCCESS && i < count; i++) {
        uint16_t index = entry_count;
        err = external_size(NULL, files[i]);
        if (err == ERR_SUCCESS) {
            entries[index].source.path = files[i];
            err = set_entry_name(index, basename_of(files[i]));
        }
    }
    if (err == ERR_SUCCESS) {
        err = write_new_archive(staging, NULL, original, original_count, verbose);
    }
    zos_err_t close_err = close(original);
    if (err != ERR_SUCCESS) {
        return err;
    }
    if (close_err == ERR_SUCCESS) {
        close_err = replace_archive(path, staging);
    }
    if (close_err != ERR_SUCCESS) {
        printf("Complete amended archive saved as %s\n", staging);
        return close_err;
    }
    remove_partial(staging);
    return ERR_SUCCESS;
}
