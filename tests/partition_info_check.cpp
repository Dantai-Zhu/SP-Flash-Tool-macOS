#include "CoreCompat/CoreCompatInternal.h"
#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    DL_HANDLE dl;
    if (spft_scatter_load(&dl, argv[1]) != 0) {
        std::printf("scatter load failed\n");
        return 3;
    }
    unsigned int count = 0;
    if (spft_fill_partition_info(&dl, nullptr, 0, &count) != S_DONE) return 4;
    if (count != dl.roms.size()) return 5;

    PART_INFO parts[32];
    std::memset(parts, 0, sizeof(parts));
    if (spft_fill_partition_info(&dl, parts, 32, nullptr) != S_DONE) return 6;
    int failures = 0;
    if (std::strcmp(parts[0].name, "preloader") != 0) ++failures;
    if (parts[0].image_length != 0x40000) ++failures;
    if (std::strcmp(parts[1].name, "boot") != 0) ++failures;
    if (parts[1].begin_addr != 0x1400000) ++failures;
    if (parts[1].image_length != 0x2000000) ++failures;
    if (std::strcmp(parts[4].name, "userdata") != 0) ++failures;
    std::printf("count=%u p0=%s/0x%llx/0x%llx p1=%s/0x%llx p4=%s\n",
                count, parts[0].name, (unsigned long long)parts[0].begin_addr,
                (unsigned long long)parts[0].image_length, parts[1].name,
                (unsigned long long)parts[1].begin_addr, parts[4].name);
    std::printf("RESULT=%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures ? 1 : 0;
}
