#include "BootRom/flashtool_handle.h"

#include <cstdio>

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: da_load_check <MTK_AllInOne_DA.bin>\n");
        return 2;
    }
    DA_HANDLE_T handle = nullptr;
    int result = DA_Create(&handle);
    if (result != S_DONE || !handle) return 1;
    result = DA_Load(handle, argv[1], _FALSE, _FALSE);
    DA_INFO info = {};
    DA_GetInfo(handle, &info);
    printf("DA_Load=%d loaded=%s version=%s filepath=%s bytes=%u buf=%s\n",
           result, DA_IsReady(handle, nullptr, _FALSE) == S_DONE ? "yes" : "no",
           info.version, info.filepath, info.buf_len, info.buf ? "nonnull" : "null");
    int ready = DA_IsReady(handle, &info, _FALSE);
    DA_Unload(handle);
    int unloaded = DA_IsReady(handle, nullptr, _FALSE);
    DA_Destroy(&handle);
    printf("DA_IsReady loaded=%d after_unload=%d\n", ready, unloaded);
    return result == S_DONE && info.buf && info.buf_len > 0 && unloaded != S_DONE ? 0 : 1;
}
