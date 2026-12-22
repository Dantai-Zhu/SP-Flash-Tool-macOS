#include "../source/Host/Mac/UsbTransport.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

static int fail(const char *what) {
    fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}

int main() {
    int master = -1;
    int slave = -1;
    char slave_name[256] = {0};
    if (openpty(&master, &slave, slave_name, nullptr, nullptr) != 0) {
        perror("openpty");
        return 1;
    }
    printf("pty slave: %s\n", slave_name);

    spft_usb_set_serial_baudrate(115200);
    char error[512] = {0};
    SpftUsbHandle *handle = spft_usb_open(slave_name, error, sizeof(error));
    if (!handle) {
        fprintf(stderr, "spft_usb_open failed: %s\n", error);
        return 1;
    }

    const unsigned char to_device[] = "hello";
    size_t n = 0;
    if (spft_usb_bulk_out(handle, 0x01, to_device, sizeof(to_device) - 1, &n, 1.0) != 0 ||
        n != sizeof(to_device) - 1)
        return fail("bulk_out did not write all bytes");
    unsigned char got[64] = {0};
    ssize_t r = read(master, got, sizeof(to_device) - 1);
    if (r != (ssize_t)(sizeof(to_device) - 1) ||
        memcmp(got, to_device, sizeof(to_device) - 1) != 0)
        return fail("pty master did not observe written bytes");

    const unsigned char from_device[] = "world";
    if (write(master, from_device, sizeof(from_device) - 1) != (ssize_t)(sizeof(from_device) - 1))
        return fail("pty master write failed");
    size_t total = 0;
    while (total < sizeof(from_device) - 1) {
        size_t chunk = 0;
        if (spft_usb_bulk_in(handle, 0x81, got + total,
                             sizeof(from_device) - 1 - total, &chunk, 1.0) != 0)
            return fail("bulk_in failed");
        if (chunk == 0)
            return fail("bulk_in made no progress");
        total += chunk;
    }
    if (memcmp(got, from_device, sizeof(from_device) - 1) != 0)
        return fail("bulk_in bytes differ");

    n = 123;
    if (spft_usb_bulk_in(handle, 0x81, got, 1, &n, 0.05) == 0 || n != 0)
        return fail("bulk_in should time out with no bytes available");
    if (spft_usb_control(handle, 0x80, 0, 0, 0, got, 0, &n, 0.1) == 0)
        return fail("spft_usb_control should be rejected on a serial handle");
    if (spft_usb_speed_status(handle) != 0)
        return fail("serial handles must not report a USB connection speed");
    if (spft_usb_speed_status(nullptr) != 0)
        return fail("null handles must not report a USB connection speed");

    spft_usb_close(handle);
    close(slave);
    close(master);
    printf("RESULT=PASS\n");
    return 0;
}
