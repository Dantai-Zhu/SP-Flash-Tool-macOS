#include "BootRom/flashtool_api.h"

#include <cstdio>

int main() {
    FLASHTOOL_API_HANDLE_T handle = nullptr;
    int result = FlashTool_Connect_BROM(0, nullptr, &handle, nullptr, _TRUE);
    printf("FlashTool_Connect_BROM => %d (handle=%p)\n", result, (void *)handle);
    if (result == S_DONE && handle) {
        FlashTool_Disconnect(&handle);
        printf("disconnected\n");
        return 0;
    }
    char message[512] = {0};
    FlashTool_GetLastErrorMessage(nullptr, message);
    printf("last error: %s\n", message);
    return 3;
}
