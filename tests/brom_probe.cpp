#include "../source/Host/Inc/DeviceConn.h"
#include "../source/Host/Mac/UsbTransport.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    static const char *pids[] = {
        "0003", "2000", "2001", "6000", "F200",
        "D1E9", "D1E2", "D1EC", "D1DD"
    };
    USBID ids[sizeof(pids) / sizeof(pids[0])];
    for (size_t i = 0; i < sizeof(pids) / sizeof(pids[0]); ++i) {
        ids[i].usb_vid = "0E8D";
        ids[i].usb_pid = pids[i];
        ids[i].guid_type = "";
    }

    USBScanArg arg;
    arg.p_usb_id_set = ids;
    arg.ports = sizeof(pids) / sizeof(pids[0]);
    bool recovery = false;
    arg.time_out = 3000;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--xflash-reboot") == 0)
            recovery = true;
        else if (atoi(argv[i]) > 0)
            arg.time_out = atoi(argv[i]);
    }
    USBScanResult result = {};
    result.p_stop_flag = nullptr;

    if (!FindUSBDevice(&arg, &result, false)) {
        printf("no MediaTek USB device found within %d ms\n", arg.time_out);
        return 3;
    }
    printf("found: %s\nsymbolic: %s\n", result.p_friendly_name, result.p_symbolic_name);

    char error[512];
    SpftUsbHandle *handle = spft_usb_open(result.p_symbolic_name, error, sizeof(error));
    if (!handle) {
        printf("spft_usb_open failed: %s\n", error);
        return 1;
    }
    if (recovery) {
        int rc = spft_brom_xflash_shutdown(handle, 1);
        printf("spft_brom_xflash_shutdown(mode=1): rc=%d\n", rc);
        spft_usb_close(handle);
        return rc == 0 ? 0 : 2;
    }
    int handshake = spft_brom_handshake(handle, 3);
    printf("spft_brom_handshake: %s\n", handshake == 0 ? "ok" : "no response");
    if (handshake != 0)
        printf("diagnostic: %s\n", spft_brom_last_handshake_error());
    spft_usb_close(handle);
    return handshake == 0 ? 0 : 2;
}
