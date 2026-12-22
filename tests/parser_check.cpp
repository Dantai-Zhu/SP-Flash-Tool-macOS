#include "CoreCompat/CoreCompatInternal.h"
#include <cstdio>
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    DL_HANDLE dl;
    int r = spft_scatter_load(&dl, argv[1]);
    std::printf("ret=%d roms=%zu version='%s' platform='%s' storage='%s' head.name='%s' block=0x%x\n",
                r, dl.roms.size(), dl.scatter_info.version, dl.scatter_info.platform,
                dl.scatter_info.storage, dl.scatter_info.name, dl.scatter_info.blockSize);
    for (size_t i = 0; i < dl.roms.size(); ++i) {
        const ROM_INFO &x = dl.roms[i];
        std::printf("[%zu] idx=%u name=%s begin=0x%llx end=0x%llx size=0x%llx type=%d op=%d region=%u visible=%d enable=%d file=%s\n",
                    i, (unsigned)x.index, x.name, (unsigned long long)x.begin_addr,
                    (unsigned long long)x.end_addr, (unsigned long long)x.partition_size,
                    (int)x.rom_type, (int)x.operation_type, x.part_id,
                    (int)x.item_is_visable, (int)x.enable, x.filepath);
    }
    return 0;
}
