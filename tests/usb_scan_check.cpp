#include "Host/Inc/DeviceConn.h"
#include <cstdio>
#include <cstring>
int main() {
    USBID id = {"2001", "0E8D", "guid-type"};
    USBScanArg arg = {&id, 1, 100};
    USBScanResult result; std::memset(&result, 0, sizeof(result)); result.p_stop_flag = nullptr;
    bool found = FindUSBDevice(&arg, &result, false);
    std::printf("found=%d symbolic='%s' friendly='%s'\n", found, result.p_symbolic_name, result.p_friendly_name);
    return found ? 0 : 3;
}
