#ifndef SPFT_DA_LOADER_H
#define SPFT_DA_LOADER_H

#include <cstdint>
#include <vector>

namespace spft {

struct DaRegion {
    uint32_t buf = 0;
    uint32_t len = 0;
    uint32_t start_addr = 0;
    uint32_t start_offset = 0;
    uint32_t sig_len = 0;
};

struct DaRecord {
    uint16_t magic = 0;
    uint16_t hw_code = 0;
    uint16_t hw_sub_code = 0;
    uint16_t hw_version = 0;
    uint16_t sw_version = 0;
    uint16_t pagesize = 0;
    uint16_t entry_region_index = 0;
    std::vector<DaRegion> regions;
};

bool ParseDaLoader(const std::vector<unsigned char> &data,
                   std::vector<DaRecord> *records);

const DaRecord *SelectDaRecord(const std::vector<DaRecord> &records,
                               uint16_t hw_code, uint16_t hw_version,
                               uint16_t sw_version);

} // namespace spft

#endif
