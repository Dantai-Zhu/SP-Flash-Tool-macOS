#include "CoreCompat/DaLoader.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: da_header_check <MTK_AllInOne_DA.bin>\n");
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    if (!file) {
        printf("cannot open %s\n", argv[1]);
        return 2;
    }
    std::vector<unsigned char> data((std::istreambuf_iterator<char>(file)),
                                    std::istreambuf_iterator<char>());
    std::vector<spft::DaRecord> records;
    const bool parsed = spft::ParseDaLoader(data, &records);
    printf("parsed=%s bytes=%zu records=%zu\n", parsed ? "yes" : "no",
           data.size(), records.size());
    int failures = 0;
    if (!parsed || records.empty()) return 1;
    const spft::DaRecord *first = &records.front();
    printf("first: hw=0x%04x sub=0x%04x hwver=0x%04x swver=0x%04x regions=%zu\n",
           first->hw_code, first->hw_sub_code, first->hw_version,
           first->sw_version, first->regions.size());
    if (first->hw_code != 0x6739 || first->regions.size() != 3) failures++;
    const spft::DaRecord *r = spft::SelectDaRecord(records, 0x6768, 0xca00, 0x0);
    if (!r) {
        printf("SelectDaRecord(0x6768) => null\n");
        return 1;
    }
    printf("selected: hw=0x%04x sub=0x%04x hwver=0x%04x swver=0x%04x regions=%zu\n",
           r->hw_code, r->hw_sub_code, r->hw_version, r->sw_version,
           r->regions.size());
    for (size_t i = 0; i < r->regions.size(); ++i) {
        const spft::DaRegion &g = r->regions[i];
        printf("  region[%zu]: buf=%u len=%u start=0x%08x offset=%u sig=%u\n",
               i, g.buf, g.len, g.start_addr, g.start_offset, g.sig_len);
    }
    if (r->hw_sub_code != 0x8a00 || r->regions.size() != 3) failures++;
    if (r->regions.size() == 3) {
        const spft::DaRegion &da1 = r->regions[1];
        if (da1.len != 258216 || da1.start_addr != 0x200000 || da1.sig_len != 256)
            failures++;
    }
    // The real MT6765 BROM reports 0x0766; the DA loader record is 0x6765.
    const spft::DaRecord *mapped =
        spft::SelectDaRecord(records, 0x0766, 0xca00, 0x0);
    if (!mapped || mapped->hw_code != 0x6765 || mapped->hw_sub_code != 0x8a00)
        failures++;
    if (spft::SelectDaRecord(records, 0x1234, 0xca00, 0x0) != nullptr) failures++;
    printf("RESULT=%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
