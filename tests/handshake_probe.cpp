// Live diagnostic for the modern MTK preloader handshake.
// Prints the raw bulk IN result after sending the 4-byte A0 0A 50 05 packet
// as one USB transfer.  This exists because build57 received
// kIOReturnOverrun (0xE00002E8) for a 1-byte and a 4-byte IN request.
#include "../source/Host/Inc/DeviceConn.h"
#include "../source/Host/Mac/UsbTransport.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

static void dump(const unsigned char *data, size_t n) {
    for (size_t i = 0; i < n && i < 64; ++i) std::printf("%02X ", data[i]);
    std::printf("\n");
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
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
    arg.time_out = argc > 1 ? std::atoi(argv[1]) : 30000;
    USBScanResult result{};
    if (!FindUSBDevice(&arg, &result, false)) {
        std::printf("device not found\n");
        return 3;
    }
    std::printf("found %s\n", result.p_friendly_name);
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
    unsigned char coding[7] = {0x00, 0x10, 0x0E, 0x00, 0x00, 0x00, 0x08};
    size_t n = 0;
    int rc = spft_usb_control(h, 0x21, 0x20, 0, 0, coding, 7, &n, 1.0);
    std::printf("SET_LINE_CODING rc=%d n=%zu %s\n", rc, n, spft_usb_last_error());
    n = 0;
    rc = spft_usb_control(h, 0x21, 0x22, 2, 0, nullptr, 0, &n, 1.0);
    std::printf("SET_CONTROL_LINE_STATE rc=%d n=%zu %s\n", rc, n, spft_usb_last_error());
    unsigned char start[4] = {0xA0, 0x0A, 0x50, 0x05};
    unsigned char buf[512];
    std::memset(buf, 0, sizeof(buf));
    n = 0;
    rc = spft_usb_bulk_in(h, 0x81, buf, sizeof(buf), &n, 0.2);
    std::printf("initial drain rc=%d got=%zu %s\n", rc, n, spft_usb_last_error());
    if (rc == 0 && n) dump(buf, n);
    int step = 0;
    int attempts = 0;
    while (step < 4 && attempts < 400) {
        attempts++;
        unsigned char one = start[step];
        n = 0;
        rc = spft_usb_bulk_out(h, 0x01, &one, 1, &n, 0.5);
        if (rc != 0 || n != 1) {
            std::printf("attempt %d step %d OUT rc=%d wrote=%zu %s\n",
                        attempts, step, rc, n, spft_usb_last_error());
            break;
        }
        std::memset(buf, 0, sizeof(buf));
        n = 0;
        rc = spft_usb_bulk_in(h, 0x81, buf, sizeof(buf), &n, 0.2);
        if (rc != 0) {
            std::printf("attempt %d step %d IN rc=%d got=%zu %s\n",
                        attempts, step, rc, n, spft_usb_last_error());
            break;
        }
        if (n) {
            std::printf("attempt %d step %d sent=%02X got=%zu ", attempts,
                        step, one, n);
            dump(buf, n < 16 ? n : 16);
        }
        if (n > 0 && buf[n - 1] == (unsigned char)~one) {
            step++;
        } else {
            step = 0;
            usleep(20000);
            std::memset(buf, 0, sizeof(buf));
            n = 0;
            rc = spft_usb_bulk_in(h, 0x81, buf, sizeof(buf), &n, 0.05);
            std::printf("drain after mismatch rc=%d got=%zu %s\n", rc, n,
                        spft_usb_last_error());
            if (rc == 0 && n) dump(buf, n < 16 ? n : 16);
        }
    }
    std::printf("handshake loop result step=%d attempts=%d\n", step, attempts);
    spft_usb_close(h);
    return 0;
}
