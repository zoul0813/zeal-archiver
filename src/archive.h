#ifndef ZAR_ARCHIVE_H
#define ZAR_ARCHIVE_H

#include <stdint.h>
#include <zos_vfs.h>

zos_err_t create_archive(const char* output, const char* directory, uint8_t verbose);
zos_err_t amend_archive(const char* path, const char* const* files,
                        uint8_t count, uint8_t verbose);

#endif
