#ifndef SPFT_CORE_COMPAT_INTERNAL_H
#define SPFT_CORE_COMPAT_INTERNAL_H

#include "BootRom/flashtool_handle.h"

#include <string>
#include <vector>

// State shared between the compatibility API implementation and the
// scatter-file parser.  This is internal to the macOS port.
struct DL_HANDLE {
    std::string scatter_path;
    std::string scatter_version;
    std::vector<ROM_INFO> roms;
    bool combo_sci = false;
    int checksum_level = 0;
    SCATTER_Head_Info scatter_info{};
    DL_PlatformInfo platform_info{};
};

extern "C" int spft_scatter_load(DL_HANDLE *, const char *);

// Fill PART_INFO from a loaded scatter DL handle.  Returns S_DONE and writes
// the number of available partitions to *out_count when out_count is non-null.
int spft_fill_partition_info(DL_HANDLE *dl, PART_INFO *out,
                             unsigned int max_count, unsigned int *out_count);

// Internal helpers for tests and offline tooling: create an API handle that is
// bound to a scatter DL handle, without requiring a USB connection.  The
// regular UI still creates handles through the BROM/DA connection APIs.
FLASHTOOL_API_HANDLE_T spft_create_handle_for_dl(DL_HANDLE_T dl);
void spft_destroy_handle(FLASHTOOL_API_HANDLE_T handle);

#endif
