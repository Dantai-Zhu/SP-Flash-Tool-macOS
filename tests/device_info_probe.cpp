// Live diagnostic for the MT6765 preloader seen on the test device.
// Runs the same FindUSBDevice -> open -> handshake path as CoreCompat, then
// prints the hardware/software version values used to select a DA record.
#include "../source/Host/Inc/DeviceConn.h"
#include "../source/Host/Mac/UsbTransport.h"

#include <cstdio>
#include <cstdlib>
#include <unistd.h>

int main(int argc, char **argv) {
    static const char *pids[] = {"0003", "2000", "2001", "6000", "F200",
                                 "D1E9", "D1E2", "D1EC", "D1DD"};
    USBID ids[9];
    for (size_t i = 0; i < 9; ++i) {
        ids[i].usb_vid = "0E8D";
        ids[i].usb_pid = pids[i];
        ids[i].guid_type = "";
    }
    USBScanArg arg{};
    arg.p_usb_id_set = ids;
    arg.ports = 9;
    arg.time_out = argc > 1 ? std::atoi(argv[1]) : 5000;
    USBScanResult result{};
    if (!FindUSBDevice(&arg, &result, false)) {
        std::printf("device not found\n");
        return 3;
    }
    std::printf("found: %s\nsymbolic: %s\n",
                result.p_friendly_name, result.p_symbolic_name);
    char err[512] = {0};
    SpftUsbHandle *h = nullptr;
    for (int i = 0; i < 100 && !h; ++i) {
        h = spft_usb_open(result.p_symbolic_name, err, sizeof(err));
        if (!h) usleep(50000);
    }
    if (!h) {
        std::printf("open failed: %s\n", err);
        return 1;
    }
    int hs = spft_brom_handshake(h, 3);
    std::printf("handshake rc=%d %s\n", hs,
                hs == 0 ? "ok" : spft_brom_last_handshake_error());
    if (hs != 0) {
        spft_usb_close(h);
        return 2;
    }
    uint16_t hw_code = 0, hw_version = 0, hw_sub_code = 0, sw_version = 0;
    int rc = spft_brom_get_hw_code(h, &hw_code, &hw_version);
    std::printf("get_hw_code rc=%d hw_code=0x%04X hw_version=0x%04X\n",
                rc, hw_code, hw_version);
    if (rc == 0) {
        rc = spft_brom_get_hw_sw_ver(h, &hw_sub_code, &hw_version,
                                     &sw_version);
        std::printf("get_hw_sw_ver rc=%d hw_sub=0x%04X hw_ver=0x%04X "
                    "sw_ver=0x%04X\n", rc, hw_sub_code, hw_version,
                    sw_version);
    }
    spft_usb_close(h);
    return rc == 0 ? 0 : 4;
}
