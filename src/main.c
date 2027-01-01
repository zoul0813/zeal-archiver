#include <stdint.h>
#include <stddef.h>
#include <zos_sys.h>
#include <zos_vfs.h>
#include <zos_video.h>
#include <core.h>


#include "zar.h"
#include "archive.h"
#include "stdutils.h"

#define _VERSION "v0.0.0-beta"
#define NIL      0x00

#define F_NONE    0x00
#define F_EXTRACT 0x01
#define F_LIST    0x02
#define F_VERBOSE 0x04
#define F_FORCE   0x08
#define F_CREATE  0x10
#define F_AMEND   0x20

typedef struct {
        uint8_t flags;
        char input[PATH_MAX];
        char output[PATH_MAX];
        const char* files[ZAR_MAX_ENTRIES];
        uint8_t file_count;
} options_t;

options_t options;
char CWD[PATH_MAX];
uint8_t buffer[1024];

void set_color(uint8_t fg)
{
    ioctl(DEV_STDOUT, CMD_SET_COLORS, TEXT_COLOR(fg, TEXT_COLOR_BLACK));
}

void print_usage(zos_err_t err)
{
    if (err != ERR_SUCCESS) {
        set_color(TEXT_COLOR_RED);
        printf("Invalid Parameter\n\n");
        set_color(TEXT_COLOR_WHITE);
    }

    printf("\nUsage: zar c[v] output.zar input_dir\n");
    printf("       zar a[v] archive.zar file [file ...]\n");
    printf("       zar [xlvf] input.zar [output_dir]\n");
    printf("  c    create archive from a flat directory\n");
    printf("  a    add files to an existing archive\n");
    printf("  x    extract\n");
    printf("  l    list files\n");
    printf("  v    verbose\n");
    printf("  f    allow extraction into an existing directory\n");
    printf("  h    help\n");

    if (err != ERR_SUCCESS) {
        exit(err);
    }
}

void parse_arguments(int argc, char** argv)
{
    // clear options
    options.flags = F_NONE;
    options.file_count = 0;
    mem_set(&options.input, 0, PATH_MAX);
    mem_set(&options.output, 0, PATH_MAX);

    if (argc != 1) {
        print_usage(ERR_INVALID_PARAMETER);
    }
    const char* flags = strtok(argv[0], " ");
    if (flags == NIL) {
        print_usage(ERR_INVALID_PARAMETER);
    }
    for (; *flags; flags++) {
        switch (*flags) {
            case 'c': options.flags |= F_CREATE; break;
            case 'a': options.flags |= F_AMEND; break;
            case 'x': options.flags |= F_EXTRACT; break;
            case 'l': options.flags |= F_LIST; break;
            case 'v': options.flags |= F_VERBOSE; break;
            case 'f': options.flags |= F_FORCE; break;
            case 'h': print_usage(ERR_SUCCESS); exit(ERR_SUCCESS);
            default: print_usage(ERR_INVALID_PARAMETER);
        }
    }

    const char* input = strtok(NIL, " ");
    if (input != NIL) {
        uint16_t len = str_len(input);
        if (len >= PATH_MAX) {
            print_usage(ERR_PATH_TOO_LONG);
        }
        mem_cpy(options.input, input, len);
    }
    const char* output = strtok(NIL, " ");
    if (options.flags & F_AMEND) {
        while (output != NIL) {
            if (options.file_count == ZAR_MAX_ENTRIES) {
                print_usage(ERR_NO_MORE_ENTRIES);
            }
            options.files[options.file_count++] = output;
            output = strtok(NIL, " ");
        }
        return;
    }
    if (strtok(NIL, " ") != NIL) {
        print_usage(ERR_INVALID_PARAMETER);
    }
    if (output != NIL) {
        uint16_t len = str_len(output);
        uint8_t add_slash = !(options.flags & F_CREATE) && output[len - 1] != '/';
        if (len + add_slash >= PATH_MAX) {
            print_usage(ERR_PATH_TOO_LONG);
        }
        mem_cpy(options.output, output, len);
        if (add_slash) {
            options.output[len] = '/';
        }
    }
}

zos_err_t list_files(zar_file_t* zar_file)
{
    zos_err_t err = ERR_SUCCESS;

    set_color(TEXT_COLOR_WHITE);
    printf("Filename        Size   Pos\n");
    printf("------------  ------ -----\n");

    uint8_t i;
    zar_entry_t entry;
    zar_filename filename;
    for (i = 0; i < zar_file->file_count; i++) {
        err = zar_entry_from_index(zar_file, i, &entry);
        if (err != ERR_SUCCESS) {
            printf("\nFailed to get entry at index %d, %d [%02x]\n", i, err, err);
            return err;
        }
        err = zar_entry_name_of_index(zar_file, i, filename);
        if(err != ERR_SUCCESS) {
            printf("\nFailed to get entry name at index %d, %d [%02x]\n", i, err, err);
            exit(err);
        }

        printf("%-12s  %5dB %5d\n", filename, entry.size, entry.position);
    }

    return err;
}

zos_err_t extract_files(zar_file_t* zar_file)
{
    zos_err_t err;
    // dirty trick for determining if the dir exists or not
    zos_dev_t output_dir;
    output_dir = opendir(options.output);
    if (output_dir >= 0)
        close(output_dir);

    // if it exists, or the force flag is not present, error ...
    if ((output_dir >= 0) && !(options.flags & F_FORCE)) {
        printf("\nOutput exists, use `f` flag to force: %s\n", options.output);
        exit(ERR_ALREADY_EXIST);
    }

    set_color(TEXT_COLOR_LIGHT_GRAY);
    if (output_dir == -ERR_NO_SUCH_ENTRY) {
        if (options.flags & F_VERBOSE) {
            printf("Creating %s\n", options.output);
        }
        err = mkdir(options.output);
        if (err != ERR_SUCCESS) {
            printf("Failed to create %s, %d [%02x]\n", options.output, err, err);
            exit(err);
        }
    } else {
        if (options.flags & F_VERBOSE) {
            printf("Overwriting %s\n", options.output);
        }
    }

    // change into the output destination folder
    curdir(CWD);
    chdir(options.output);

    uint8_t i;
    zar_entry_t entry;
    zar_filename filename;
    for (i = 0; i < zar_file->file_count; i++) {
        err = zar_entry_from_index(zar_file, i, &entry);
        if (err != ERR_SUCCESS) {
            printf("\nFailed to get entry at index %d, %d [%02x]\n", i, err, err);
            exit(err);
        }

        err = zar_entry_name_of_index(zar_file, i, filename);
        if(err != ERR_SUCCESS) {
            printf("\nFailed to get entry name at index %d, %d [%02x]\n", i, err, err);
            exit(err);
        }

        // open output file for writing
        zos_dev_t fd = open(filename, O_WRONLY | O_CREAT);
        if (fd < 0) {
            printf("Failed to open %s%s, %d [%02x]\n", options.output, filename, -fd, -fd);
            continue; // try the next file?
        }
        if (options.flags & F_VERBOSE) {
            printf("extracting: %s%s\n", options.output, filename);
        }

        // read 1k at a time
        uint16_t size = sizeof(buffer);
        do {
            err = zar_entry_read(zar_file, &entry, buffer, &size);
            if (size > 0) {
                if (err != ERR_SUCCESS) {
                    printf("Failed to read %d bytes from %s for %s\n", size, options.input, filename);
                    err = close(fd);
                    goto extract_files_done;
                }
                err = write(fd, &buffer, &size);
                if (err != ERR_SUCCESS) {
                    printf("Failed to write %d bytes to %s%s\n", size, options.output, filename);
                    err = close(fd);
                    goto extract_files_done;
                }
            }
        } while (size > 0);
        err = close(fd);
        if(err != ERR_SUCCESS) return err;
    }
    err = chdir(CWD);
extract_files_done:
    return err;
}

int main(int argc, char** argv)
{
    zos_err_t err = ERR_SUCCESS;
    parse_arguments(argc, argv);

    if (options.flags & F_VERBOSE) {
        set_color(TEXT_COLOR_GREEN);
        fprintf(DEV_STDOUT, "Zeal Archiver %s\n\n", _VERSION);
        set_color(TEXT_COLOR_WHITE);
    }

    if (options.flags & (F_CREATE | F_AMEND)) {
        uint8_t amend = options.flags & F_AMEND;
        if (!options.input[0] || (amend ? !options.file_count : !options.output[0]) ||
            (options.flags & (F_EXTRACT | F_LIST | F_FORCE)) ||
            (amend && (options.flags & F_CREATE))) {
            print_usage(ERR_INVALID_PARAMETER);
        }
        uint8_t verbose = options.flags & F_VERBOSE;
        err = amend ? amend_archive(options.input, options.files, options.file_count, verbose)
                    : create_archive(options.input, options.output, verbose);
        if (err != ERR_SUCCESS) {
            printf("Failed to %s %s (error %d)\n",
                   amend ? "amend" : "create", options.input, err);
        }
        return err;
    }

    if (options.flags & F_VERBOSE) {
        printf("Arguments:\n");
        set_color(TEXT_COLOR_LIGHT_GRAY);
        printf("   extract: %s\n", options.flags & F_EXTRACT ? "True" : "False");
        printf("      list: %s\n", options.flags & F_LIST ? "True" : "False");
        printf("   verbose: %s\n", options.flags & F_VERBOSE ? "True" : "False");
        printf("     force: %s\n", options.flags & F_FORCE ? "True" : "False");
        if (options.input[0] != 0x00) {
            printf("     input: ");
            set_color(TEXT_COLOR_YELLOW);
            printf("%s\n", options.input);
            set_color(TEXT_COLOR_WHITE);
        }
        if (options.output[0] != 0x00) {
            printf("    output: ");
            set_color(TEXT_COLOR_YELLOW);
            printf("%s\n", options.output);
            set_color(TEXT_COLOR_WHITE);
        }
        set_color(TEXT_COLOR_WHITE);
    }

    if ((options.flags & F_EXTRACT) && options.output[0] == 0x00) {
        set_color(TEXT_COLOR_RED);
        printf("Output destination is required when extract flag is used.\n");
        set_color(TEXT_COLOR_WHITE);
        print_usage(ERR_INVALID_PARAMETER);
    }

    zar_file_t zar_file;
    err = zar_file_open(options.input, &zar_file);
    if (err != ERR_SUCCESS) {
        printf("\nFailed to open %s archive, %d [%02x]\n", options.input, err, err);
        exit(err);
    }

    if (options.flags & F_VERBOSE) {
        printf("\n");
        printf("Header:\n");
        set_color(TEXT_COLOR_LIGHT_GRAY);
        printf("   Version: %d\n", zar_file.version);
        printf("File Count: %d\n\n", zar_file.file_count);
        set_color(TEXT_COLOR_WHITE);
    }

    if (options.flags & F_LIST) {
        list_files(&zar_file);
    }

    if (options.flags & F_EXTRACT) {
        if (options.flags & F_VERBOSE) {
            printf("Extracting %s to %s\n", options.input, options.output);
        }

        extract_files(&zar_file);
    }

    err = zar_file_close(&zar_file);
    return err;
}
