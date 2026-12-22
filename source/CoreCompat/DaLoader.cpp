#include "DaLoader.h"

#include <cstring>

namespace {

uint16_t read_le16(const unsigned char *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

uint32_t read_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// The BROM GET_HW_CODE response is not the same value as the hw_code field in
// DA loader records.  For example an MT6765 BROM reports 0x0766 while its DA
// record carries 0x6765.  These mappings are the well-known `dacode` table from
// mtkclient's brom_config.py for the chips present in MTK_AllInOne_DA.bin.
// A value that is not in the table is passed through, which keeps callers that
// already have a DA record's hw_code (and the existing unit tests) working.
uint16_t HwCodeToDaCode(uint16_t hw_code)
{
    switch (hw_code) {
    case 0x699: return 0x6739;
    case 0x6595: return 0x6595;
    case 0x8127: return 0x8127;
    case 0x8172: case 0x8176: return 0x8173;
    case 0x321: case 0x335: case 0x337: return 0x6735;
    case 0x6580: return 0x6580;
    case 0x8590: return 0x8590;
    case 0x8163: return 0x8163;
    case 0x8518: return 0x8518;
    case 0x8512: return 0x8512;
    case 0x8168: return 0x8168;
    case 0x601: case 0x326: return 0x6755;
    case 0x279: return 0x6797;
    case 0x633: return 0x6570;
    case 0x551: return 0x6757;
    case 0x8167: return 0x8167;
    case 0x690: return 0x6763;
    case 0x688: case 0x507: return 0x6758;
    case 0x788: return 0x6771;
    case 0x8695: return 0x8695;
    case 0x766: return 0x6765;
    case 0x717: return 0x6761;
    case 0x707: return 0x6768;
    case 0x725: return 0x6779;
    case 0x816: return 0x6885;
    case 0x886: return 0x6873;
    case 0x813: return 0x6785;
    case 0x996: return 0x6853;
    case 0x950: return 0x6893;
    case 0x989: return 0x6833;
    case 0x908: return 0x8696;
    case 0x930: return 0x8195;
    case 0x959: return 0x6877;
    case 0x1066: return 0x6781;
    default: return hw_code;
    }
}

} // namespace

namespace spft {

bool ParseDaLoader(const std::vector<unsigned char> &data,
                   std::vector<DaRecord> *records)
{
    if (!records)
        return false;
    records->clear();
    if (data.size() < 0x6C)
        return false;

    const uint32_t count = read_le32(&data[0x68]);
    if (count == 0 || count > 4096)
        return false;

    // The loader uses 0xDC-byte records. An older layout uses 0xD8-byte
    // records, detectable by the 0xDADA magic at what would then be the
    // following record.
    const size_t magic_check = 0x6C + 0xD8;
    const size_t record_size = (magic_check + 2 <= data.size() &&
                                read_le16(&data[magic_check]) == 0xDADA)
                                   ? 0xD8
                                   : 0xDC;

    for (uint32_t i = 0; i < count; ++i) {
        const size_t offset = 0x6C + (size_t)i * record_size;
        if (offset + 20 > data.size())
            break;
        const unsigned char *p = &data[offset];
        DaRecord record;
        record.magic = read_le16(p + 0);
        record.hw_code = read_le16(p + 2);
        record.hw_sub_code = read_le16(p + 4);
        record.hw_version = read_le16(p + 6);
        record.sw_version = read_le16(p + 8);
        record.pagesize = read_le16(p + 12);
        record.entry_region_index = read_le16(p + 16);
        const uint16_t region_count = read_le16(p + 18);
        if (record.magic != 0xDADA)
            continue;
        if (offset + 20 + (size_t)region_count * 20 > data.size())
            continue;
        for (uint16_t r = 0; r < region_count; ++r) {
            const unsigned char *q = p + 20 + (size_t)r * 20;
            DaRegion region;
            region.buf = read_le32(q + 0);
            region.len = read_le32(q + 4);
            region.start_addr = read_le32(q + 8);
            region.start_offset = read_le32(q + 12);
            region.sig_len = read_le32(q + 16);
            record.regions.push_back(region);
        }
        records->push_back(record);
    }
    return !records->empty();
}

const DaRecord *SelectDaRecord(const std::vector<DaRecord> &records,
                               uint16_t hw_code, uint16_t hw_version,
                               uint16_t sw_version)
{
    // The BROM hw_code is not the DA record's dacode (e.g. MT6765 BROM reports
    // 0x0766 and the record says 0x6765), so translate it first.  Then match
    // the selection order used by the MTK DA loader: the first record for this
    // chip whose version is not newer than the target's.
    const uint16_t da_code = HwCodeToDaCode(hw_code);
    for (const DaRecord &record : records) {
        if (record.hw_code != da_code)
            continue;
        if (record.hw_version > hw_version && hw_version != 0)
            continue;
        if (record.sw_version > sw_version && sw_version != 0)
            continue;
        return &record;
    }
    return nullptr;
}

} // namespace spft
