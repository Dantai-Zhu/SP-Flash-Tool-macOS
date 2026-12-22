#include "../source/Host/Mac/UsbTransport.h"

#include <stdio.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: %s <IOUSBHostDevice IOService path>\n", argv[0]);
        return 0;
    }
    char error[512];
    SpftUsbHandle *handle = spft_usb_open(argv[1], error, sizeof(error));
    if (!handle) {
        printf("spft_usb_open failed: %s\n", error);
        return 1;
    }
    printf("spft_usb_open ok\n");
    int handshake = spft_brom_handshake(handle, 1);
    printf("spft_brom_handshake: %s\n", handshake == 0 ? "ok" : "no response");
    spft_usb_close(handle);
    return handshake == 0 ? 0 : 2;
}
