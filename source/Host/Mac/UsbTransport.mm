#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/AppleUSBDefinitions.h>

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <chrono>
#include <IOKit/serial/ioss.h>

#include "UsbTransport.h"
#include "BromProtocol.h"

struct SpftUsbHandle {
    IOUSBHostDevice *device;
    IOUSBHostInterface *interface;
    IOUSBHostPipe *pipe_in;
    IOUSBHostPipe *pipe_out;
    io_service_t device_service;
    int serial_fd;
    uint16_t product_id;
    uint32_t xflash_write_packet_length;
};

static unsigned g_serial_baudrate = 115200;
static char g_usb_last_error[512];
static char g_brom_handshake_error[512];
static char g_cdc_prepare_error[256];

const char *spft_usb_last_error(void) {
    return g_usb_last_error;
}

const char *spft_brom_last_handshake_error(void) {
    return g_brom_handshake_error;
}

void spft_usb_set_serial_baudrate(unsigned baudrate) {
    g_serial_baudrate = baudrate ? baudrate : 115200;
}

static speed_t serial_speed(unsigned baudrate) {
    switch (baudrate) {
    case 110: return B110;
    case 300: return B300;
    case 1200: return B1200;
    case 2400: return B2400;
    case 4800: return B4800;
    case 9600: return B9600;
    case 19200: return B19200;
    case 38400: return B38400;
    case 57600: return B57600;
    case 115200: return B115200;
    case 230400: return B230400;
    // macOS does not define termios constants above B230400.  These rates
    // are selected with IOSSIOSPEED after tcsetattr() below.
    case 460800: return B38400;
    case 921600: return B38400;
    default: return (speed_t)0;
    }
}

static int set_handle_serial_baudrate(SpftUsbHandle *handle, unsigned baudrate) {
    if (!handle || handle->serial_fd < 0) return -1;
    const speed_t speed = serial_speed(baudrate);
    if (!speed) return -2;
    struct termios tty;
    if (tcgetattr(handle->serial_fd, &tty) != 0) return -3;
    cfsetispeed(&tty, speed);
    cfsetospeed(&tty, speed);
    if (tcsetattr(handle->serial_fd, TCSANOW, &tty) != 0) return -4;
    if (baudrate > 230400) {
        speed_t custom = (speed_t)baudrate;
        if (ioctl(handle->serial_fd, IOSSIOSPEED, &custom) != 0) return -5;
    }
    g_serial_baudrate = baudrate;
    return 0;
}

static int milliseconds_left(std::chrono::steady_clock::time_point deadline) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (ms < 1) ms = 1;
    if (ms > 0x7fffffff) ms = 0x7fffffff;
    return (int)ms;
}

static void copy_error(char *text, size_t size, NSString *message) {
    if (!text || size == 0) return;
    const char *utf8 = message ? [message UTF8String] : "unknown IOUSBHost error";
    if (!utf8) utf8 = "unknown IOUSBHost error";
    strncpy(text, utf8, size - 1);
    text[size - 1] = '\0';
}

static void destroy_handle(SpftUsbHandle *handle) {
    if (!handle) return;
    if (handle->serial_fd >= 0) close(handle->serial_fd);
    if (handle->pipe_in) [handle->pipe_in release];
    if (handle->pipe_out) [handle->pipe_out release];
    if (handle->interface) {
        [handle->interface destroy];
        [handle->interface release];
    }
    if (handle->device) {
        [handle->device destroy];
        [handle->device release];
    }
    if (handle->device_service) IOObjectRelease(handle->device_service);
    free(handle);
}

void spft_usb_close(SpftUsbHandle *handle) {
    @autoreleasepool {
        destroy_handle(handle);
    }
}

SpftUsbHandle *spft_usb_open(const char *service_path, char *error_text, size_t error_size) {
    if (error_text && error_size) error_text[0] = '\0';
    if (!service_path || service_path[0] == '\0') {
        copy_error(error_text, error_size, @"empty IOService path");
        return NULL;
    }

    // DeviceConn::find_serial returns /dev/cu.* paths.  They are character
    // devices, not IORegistry service paths, so handle them with termios.
    if (strncmp(service_path, "/dev/", 5) == 0) {
        speed_t speed = serial_speed(g_serial_baudrate);
        if (!speed) {
            snprintf(error_text, error_size, "unsupported serial baud rate %u",
                     g_serial_baudrate);
            return NULL;
        }
        int fd = open(service_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd < 0) {
            snprintf(error_text, error_size, "open %s: %s", service_path,
                     strerror(errno));
            return NULL;
        }
        struct termios tty;
        if (tcgetattr(fd, &tty) != 0) {
            snprintf(error_text, error_size, "tcgetattr %s: %s", service_path,
                     strerror(errno));
            close(fd);
            return NULL;
        }
        cfmakeraw(&tty);
        tty.c_cflag |= (CLOCAL | CREAD);
        tty.c_cflag &= ~(CSTOPB | PARENB | CRTSCTS);
        cfsetispeed(&tty, speed);
        cfsetospeed(&tty, speed);
        tty.c_cc[VMIN] = 0;
        tty.c_cc[VTIME] = 0;
        if (tcsetattr(fd, TCSANOW, &tty) != 0) {
            snprintf(error_text, error_size, "tcsetattr %s: %s", service_path,
                     strerror(errno));
            close(fd);
            return NULL;
        }
        if (g_serial_baudrate > 230400) {
            speed_t custom = (speed_t)g_serial_baudrate;
            if (ioctl(fd, IOSSIOSPEED, &custom) != 0) {
                snprintf(error_text, error_size, "IOSSIOSPEED %s: %s", service_path,
                         strerror(errno));
                close(fd);
                return NULL;
            }
        }
        tcflush(fd, TCIOFLUSH);
        SpftUsbHandle *handle = (SpftUsbHandle *)calloc(1, sizeof(SpftUsbHandle));
        if (!handle) {
            copy_error(error_text, error_size, @"out of memory");
            close(fd);
            return NULL;
        }
        handle->serial_fd = fd;
        return handle;
    }

    SpftUsbHandle *result = NULL;
    @autoreleasepool {
        io_service_t service = IORegistryEntryFromPath(kIOMainPortDefault, service_path);
        if (!service) {
            copy_error(error_text, error_size, @"IOService path not found");
            return NULL;
        }

        NSError *error = nil;
        IOUSBHostDevice *device =
            [[IOUSBHostDevice alloc] initWithIOService:service
                                                options:0
                                                  queue:nil
                                                  error:&error
                                        interestHandler:nil];
        if (!device) {
            copy_error(error_text, error_size,
                       error ? [NSString stringWithFormat:@"open device: %@", error.localizedDescription]
                             : @"open device failed");
            IOObjectRelease(service);
            return NULL;
        }

        SpftUsbHandle *handle = (SpftUsbHandle *)calloc(1, sizeof(SpftUsbHandle));
        if (!handle) {
            copy_error(error_text, error_size, @"out of memory");
            [device destroy];
            [device release];
            IOObjectRelease(service);
            return NULL;
        }
        handle->serial_fd = -1;
        handle->device = device;
        handle->device_service = service;
        IOObjectRetain(service);

        CFTypeRef product = IORegistryEntryCreateCFProperty(
            service, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        if (product && CFGetTypeID(product) == CFNumberGetTypeID()) {
            int product_id = 0;
            if (CFNumberGetValue((CFNumberRef)product, kCFNumberIntType, &product_id))
                handle->product_id = (uint16_t)product_id;
        }
        if (product) CFRelease(product);

        io_iterator_t iterator = 0;
        if (IORegistryEntryCreateIterator(service, kIOServicePlane,
                                          kIORegistryIterateRecursively, &iterator) == KERN_SUCCESS) {
            io_service_t child = 0;
            while ((child = IOIteratorNext(iterator)) != 0) {
                char class_name[128] = {0};
                IOObjectGetClass(child, class_name);
                if (strcmp(class_name, "IOUSBHostInterface") != 0) {
                    IOObjectRelease(child);
                    continue;
                }

                NSError *interface_error = nil;
                IOUSBHostInterface *intf =
                    [[IOUSBHostInterface alloc] initWithIOService:child
                                                         options:0
                                                           queue:nil
                                                           error:&interface_error
                                                 interestHandler:nil];
                if (!intf) {
                    IOObjectRelease(child);
                    continue;
                }

                IOUSBHostPipe *in_pipe = [intf copyPipeWithAddress:0x81 error:&interface_error];
                IOUSBHostPipe *out_pipe = [intf copyPipeWithAddress:0x01 error:&interface_error];
                if (in_pipe && out_pipe) {
                    handle->interface = intf;
                    handle->pipe_in = in_pipe;
                    handle->pipe_out = out_pipe;
                    IOObjectRelease(child);
                    break;
                }
                if (in_pipe) [in_pipe release];
                if (out_pipe) [out_pipe release];
                [intf destroy];
                [intf release];
                IOObjectRelease(child);
            }
            IOObjectRelease(iterator);
        }
        IOObjectRelease(service);

        if (!handle->interface) {
            copy_error(error_text, error_size,
                       @"no IOUSBHostInterface with bulk pipes 0x81/0x01");
            destroy_handle(handle);
            return NULL;
        }
        result = handle;
    }
    return result;
}

int spft_usb_speed_status(SpftUsbHandle *handle) {
    if (!handle || handle->serial_fd >= 0 || !handle->device_service) return 0;

    CFTypeRef value = IORegistryEntryCreateCFProperty(
        handle->device_service, CFSTR("USBSpeed"), kCFAllocatorDefault, 0);
    if (!value) return 0;

    int speed = 0;
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &speed);
    }
    CFRelease(value);
    return speed;
}

int spft_usb_bulk_out(SpftUsbHandle *handle, uint8_t endpoint, const void *data,
                      size_t length, size_t *transferred, double timeout_seconds) {
    if (transferred) *transferred = 0;
    g_usb_last_error[0] = '\0';
    if (!handle || (!data && length)) return -1;
    if (endpoint != 0x01) return -2;

    if (handle->serial_fd >= 0) {
        if (length == 0) return 0;
        const char *bytes = (const char *)data;
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(timeout_seconds));
        size_t total = 0;
        while (total < length) {
            int timeout_ms = milliseconds_left(deadline);
            if (timeout_ms <= 0) break;
            struct pollfd pfd = {handle->serial_fd, POLLOUT, 0};
            int ready = poll(&pfd, 1, timeout_ms);
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ready == 0) break;
            ssize_t n = write(handle->serial_fd, bytes + total, length - total);
            if (n > 0) {
                total += (size_t)n;
                continue;
            }
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            break;
        }
        if (transferred) *transferred = total;
        return total == length ? 0 : -3;
    }

    int result = -3;
    @autoreleasepool {
        NSError *error = nil;
        static const uint8_t dummy = 0;
        const void *bytes = length ? data : &dummy;
        NSMutableData *buffer = [NSMutableData dataWithBytes:bytes length:length];
        NSUInteger count = 0;
        BOOL ok = [handle->pipe_out sendIORequestWithData:buffer
                                         bytesTransferred:&count
                                        completionTimeout:timeout_seconds
                                                    error:&error];
        if (ok) result = 0;
        if (!ok) {
            if (error) {
                snprintf(g_usb_last_error, sizeof(g_usb_last_error),
                         "bulk OUT 0x%02X %s (code=%ld domain=%s)",
                         (unsigned)endpoint, error.localizedDescription.UTF8String,
                         (long)error.code, error.domain.UTF8String);
            } else {
                snprintf(g_usb_last_error, sizeof(g_usb_last_error),
                         "bulk OUT 0x%02X failed without an NSError",
                         (unsigned)endpoint);
            }
        }
        if (transferred) *transferred = (size_t)count;
    }
    return result;
}

int spft_usb_bulk_in(SpftUsbHandle *handle, uint8_t endpoint, void *data,
                     size_t length, size_t *transferred, double timeout_seconds) {
    if (transferred) *transferred = 0;
    g_usb_last_error[0] = '\0';
    if (!handle || !data) return -1;
    if (endpoint != 0x81) return -2;

    if (handle->serial_fd >= 0) {
        if (length == 0) return 0;
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(timeout_seconds));
        char *bytes = (char *)data;
        size_t total = 0;
        while (total < length) {
            int timeout_ms = milliseconds_left(deadline);
            if (timeout_ms <= 0) break;
            struct pollfd pfd = {handle->serial_fd, POLLIN, 0};
            int ready = poll(&pfd, 1, timeout_ms);
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ready == 0) break;
            ssize_t n = read(handle->serial_fd, bytes + total, length - total);
            if (n > 0) {
                total += (size_t)n;
                break;  // return the bytes available; callers loop for more
            }
            if (n == 0) continue;
            if (errno == EINTR || errno == EAGAIN) continue;
            break;
        }
        if (transferred) *transferred = total;
        return total ? 0 : -3;
    }

    int result = -3;
    @autoreleasepool {
        NSError *error = nil;
        NSMutableData *buffer = [NSMutableData dataWithLength:length];
        NSUInteger count = 0;
        BOOL ok = [handle->pipe_in sendIORequestWithData:buffer
                                        bytesTransferred:&count
                                       completionTimeout:timeout_seconds
                                                   error:&error];
        if (ok) {
            if (count > length) count = length;
            memcpy(data, buffer.bytes, (size_t)count);
            result = 0;
        } else if (error) {
            snprintf(g_usb_last_error, sizeof(g_usb_last_error),
                     "bulk IN 0x%02X %s (code=%ld domain=%s)",
                     (unsigned)endpoint, error.localizedDescription.UTF8String,
                     (long)error.code, error.domain.UTF8String);
        } else {
            snprintf(g_usb_last_error, sizeof(g_usb_last_error),
                     "bulk IN 0x%02X failed without an NSError",
                     (unsigned)endpoint);
        }
        if (transferred) *transferred = (size_t)count;
    }
    return result;
}

int spft_usb_control(SpftUsbHandle *handle, uint8_t bm_request_type, uint8_t b_request,
                     uint16_t w_value, uint16_t w_index, void *data, uint16_t length,
                     size_t *transferred, double timeout_seconds) {
    if (transferred) *transferred = 0;
    if (!handle) return -1;
    if (handle->serial_fd >= 0) return -4;

    IOUSBDeviceRequest request;
    request.bmRequestType = bm_request_type;
    request.bRequest = b_request;
    request.wValue = w_value;
    request.wIndex = w_index;
    request.wLength = length;

    int result = -3;
    @autoreleasepool {
        NSError *error = nil;
        NSUInteger count = 0;
        NSMutableData *buffer = nil;
        if (length) {
            BOOL direction_in = (bm_request_type & 0x80) != 0;
            buffer = direction_in ? [NSMutableData dataWithLength:length]
                                  : [NSMutableData dataWithBytes:data length:length];
        }
        BOOL ok = [handle->device sendDeviceRequest:request
                                              data:buffer
                                  bytesTransferred:&count
                                 completionTimeout:timeout_seconds
                                             error:&error];
        if (ok) {
            if ((bm_request_type & 0x80) != 0 && length && data) {
                if (count > length) count = length;
                memcpy(data, buffer.bytes, (size_t)count);
            }
            result = 0;
        }
        if (transferred) *transferred = (size_t)count;
    }
    return result;
}

static bool handshake_exempt_brom_pid(uint16_t pid) {
    return pid == 0x0003 || pid == 0xF200 || pid == 0xD1E9 ||
           pid == 0xD1E2 || pid == 0xD1EC || pid == 0xD1DD;
}

/* mtkclient Port.run_handshake() arms every CDC preloader with 921600 8N1
 * and raises RTS before sending the A0 request.  This is a class request on
 * the USB device; serial_fd paths (real /dev/cu.*) get the same settings in
 * termios instead.  Do not make a failed optional CDC request fatal: some
 * BROM implementations do not support it, but retain its return code so a
 * subsequent handshake failure can be diagnosed from the UI. */
static void cdc_prepare_for_handshake(SpftUsbHandle *handle) {
    g_cdc_prepare_error[0] = '\0';
    if (!handle || handle->serial_fd >= 0) return;
    uint8_t line_coding[7] = {0x00, 0x10, 0x0E, 0x00, 0x00, 0x00, 0x08};
    size_t moved = 0;
    int rc = spft_usb_control(handle, 0x21, 0x20, 0, 0, line_coding,
                             sizeof(line_coding), &moved, 1.0);
    if (rc != 0) {
        snprintf(g_cdc_prepare_error, sizeof(g_cdc_prepare_error),
                 "SET_LINE_CODING rc=%d moved=%zu %s", rc, moved,
                 spft_usb_last_error());
        return;
    }
    moved = 0;
    rc = spft_usb_control(handle, 0x21, 0x22, 2, 0, nullptr, 0, &moved, 1.0);
    if (rc != 0) {
        snprintf(g_cdc_prepare_error, sizeof(g_cdc_prepare_error),
                 "SET_CONTROL_LINE_STATE rc=%d moved=%zu %s", rc, moved,
                 spft_usb_last_error());
    }
}

static void clear_bulk_pipe_stalls(SpftUsbHandle *handle) {
    if (!handle || handle->serial_fd >= 0) return;
    NSError *error = nil;
    if (handle->pipe_in) [handle->pipe_in clearStallWithError:&error];
    error = nil;
    if (handle->pipe_out) [handle->pipe_out clearStallWithError:&error];
}

/* A preloader opens its USB CDC port by printing READY repeatedly.  A
 * one-byte IN request then fails with kIOReturnOverrun because the 5-byte
 * READY word is larger than the requested buffer (observed on MT6765).
 * Always receive a full 512-byte buffer, treat the last byte as the echo and
 * resynchronise on the next byte after a non-echo (mtkclient issue #458).
 * This is the serial_handshake behaviour, adapted to IOUSBHost bulk pipes. */
static int handshake_ready_mode(SpftUsbHandle *handle, int retries) {
    static const uint8_t start_cmd[4] = {0xA0, 0x0A, 0x50, 0x05};
    unsigned char echo[512];
    int step = 0;
    int attempts = 0;
    const int max_attempts = (retries > 0 ? retries : 1) * 20;
    while (step < 4 && attempts < max_attempts) {
        attempts++;
        const unsigned char one = start_cmd[step];
        size_t written = 0;
        int out_rc = spft_usb_bulk_out(handle, 0x01, &one, 1, &written, 0.5);
        if (out_rc != 0 || written != 1) {
            snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                     "ready-mode attempt %d: send 0x%02X OUT rc=%d wrote=%zu; %s",
                     attempts, one, out_rc, written, spft_usb_last_error());
            break;
        }
        size_t got = 0;
        int in_rc = spft_usb_bulk_in(handle, 0x81, echo, sizeof(echo),
                                     &got, 0.2);
        if (in_rc != 0) {
            snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                     "ready-mode attempt %d after 0x%02X: bulk IN rc=%d got=%zu; %s",
                     attempts, one, in_rc, got, spft_usb_last_error());
            break;
        }
        if (got > 0 && echo[got - 1] == (unsigned char)~one) {
            step++;
            continue;
        }
        snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                 "ready-mode attempt %d: sent 0x%02X, got %zu bytes, last 0x%02X, expected 0x%02X",
                 attempts, one, got, got ? echo[got - 1] : 0, (unsigned char)~one);
        step = 0;
        usleep(20000);
        size_t drained = 0;
        (void)spft_usb_bulk_in(handle, 0x81, echo, sizeof(echo), &drained, 0.05);
    }
    return step == 4 ? 0 : -1;
}

int spft_brom_handshake(SpftUsbHandle *handle, int retries) {
    static const uint8_t start_cmd[4] = {0xA0, 0x0A, 0x50, 0x05};
    g_brom_handshake_error[0] = '\0';
    if (!handle) return -1;
    if (retries <= 0) retries = 1;
    cdc_prepare_for_handshake(handle);

    const bool preloader_pid =
        handle->serial_fd < 0 && handle->product_id != 0 &&
        !handshake_exempt_brom_pid(handle->product_id);

    // MT6765 emits READY (52 45 41 44 59) continuously as soon as the CDC
    // port opens.  Drain one chunk and use the READY-aware bytewise state
    // machine before trying the atomic-4-byte variant below.  Verified live:
    // initial READY; A0 -> READY; drain; A0 -> 5F -> F5 -> AF -> FA.
    if (preloader_pid) {
        unsigned char prompt[512];
        size_t prompt_len = 0;
        const int prompt_rc = spft_usb_bulk_in(handle, 0x81, prompt,
                                               sizeof(prompt), &prompt_len, 0.2);
        if (prompt_rc == 0 && prompt_len > 0) {
            if (handshake_ready_mode(handle, retries) == 0) return 0;
            if (g_cdc_prepare_error[0] != '\0') {
                size_t used = strlen(g_brom_handshake_error);
                if (used < sizeof(g_brom_handshake_error))
                    snprintf(g_brom_handshake_error + used,
                             sizeof(g_brom_handshake_error) - used,
                             "; CDC: %s", g_cdc_prepare_error);
            }
            return -1;
        }
    }

    // mtkclient issue #456 (MT6762/modern Helio, PID 0x2000): current
    // preloaders reject a standalone one-byte 0xA0 request.  Send the whole
    // four-byte start command in ONE bulk OUT transfer, then read its four
    // inverted echo bytes.  Request up to four bytes per bulk IN: build57
    // requested one byte at a time and this MT6765 preloader returned
    // kIOReturnOverrun (0xE00002E8), because it sends the complete echo
    // packet in response to the atomic command.  The loop still accepts
    // short packets one byte at a time (as reported in issue #456).
    // Do not send the legacy priming 0xA0 first in this mode.  If this fails,
    // fall back to the bytewise sequence below (older preloaders / BROM PIDs).
    char atomic_error[512] = {0};
    if (preloader_pid) {
        for (int attempt = 0; attempt < retries; ++attempt) {
            size_t written = 0;
            bool ok = false;
            int out_rc = spft_usb_bulk_out(handle, 0x01, start_cmd, 4,
                                           &written, 0.5);
            if (out_rc != 0 || written != 4) {
                snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                         "atomic attempt %d/%d: bulk OUT rc=%d wrote=%zu; %s",
                         attempt + 1, retries, out_rc, written,
                         spft_usb_last_error());
            } else {
                unsigned char echo[4] = {0};
                size_t got = 0;
                ok = true;
                while (got < sizeof(echo)) {
                    size_t received = 0;
                    int in_rc = spft_usb_bulk_in(handle, 0x81, echo + got,
                                                 sizeof(echo) - got,
                                                 &received, 0.5);
                    if (in_rc != 0 || received == 0) {
                        snprintf(g_brom_handshake_error,
                                 sizeof(g_brom_handshake_error),
                                 "atomic attempt %d/%d read %zu/4: bulk IN rc=%d got=%zu; %s",
                                 attempt + 1, retries, got, in_rc, received,
                                 spft_usb_last_error());
                        ok = false;
                        break;
                    }
                    got += received;
                }
                if (ok) {
                    for (int i = 0; i < 4; ++i) {
                        unsigned char inverted = (unsigned char)~start_cmd[i];
                        if (echo[i] != inverted && echo[i] != start_cmd[i]) {
                            snprintf(g_brom_handshake_error,
                                     sizeof(g_brom_handshake_error),
                                     "atomic attempt %d/%d echo %d: got 0x%02X expected 0x%02X or 0x%02X",
                                     attempt + 1, retries, i, echo[i], inverted,
                                     start_cmd[i]);
                            ok = false;
                            break;
                        }
                    }
                }
            }
            if (ok) return 0;
            if (attempt + 1 < retries) {
                usleep(10000);
                clear_bulk_pipe_stalls(handle);
                unsigned char drain[64];
                size_t drained = 0;
                (void)spft_usb_bulk_in(handle, 0x81, drain, sizeof(drain),
                                       &drained, 0.05);
            }
        }
        strncpy(atomic_error, g_brom_handshake_error, sizeof(atomic_error) - 1);
        atomic_error[sizeof(atomic_error) - 1] = '\0';
        clear_bulk_pipe_stalls(handle);
        usleep(10000);
    }

    // Bytewise legacy sequence: BROM PIDs start immediately, non-BROM
    // preloader PIDs that did not accept the atomic packet get the traditional
    // leading 0xA0 priming byte.
    if (preloader_pid) {
        size_t priming = 0;
        if (spft_usb_bulk_out(handle, 0x01, &start_cmd[0], 1, &priming, 0.5) != 0 ||
            priming != 1) {
            snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                     "priming 0xA0 failed: %s", spft_usb_last_error());
        }
    }

    for (int attempt = 0; attempt < retries; ++attempt) {
        bool ok = true;
        for (int i = 0; i < 4; ++i) {
            size_t written = 0;
            size_t received = 0;
            unsigned char echo = 0;
            int out_rc = spft_usb_bulk_out(handle, 0x01, &start_cmd[i], 1,
                                           &written, 0.5);
            if (out_rc != 0 || written != 1) {
                snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                         "attempt %d/%d byte %d (0x%02X): bulk OUT rc=%d wrote=%zu; %s",
                         attempt + 1, retries, i, start_cmd[i], out_rc, written,
                         spft_usb_last_error());
                ok = false;
                break;
            }
            int in_rc = spft_usb_bulk_in(handle, 0x81, &echo, 1, &received, 0.5);
            if (in_rc != 0 || received != 1) {
                snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                         "attempt %d/%d byte %d (0x%02X): bulk IN rc=%d got=%zu; %s",
                         attempt + 1, retries, i, start_cmd[i], in_rc, received,
                         spft_usb_last_error());
                ok = false;
                break;
            }
            unsigned char inverted = (unsigned char)~start_cmd[i];
            if (echo != inverted && echo != start_cmd[i]) {
                snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                         "attempt %d/%d byte %d (0x%02X): echo 0x%02X, expected 0x%02X or 0x%02X",
                         attempt + 1, retries, i, start_cmd[i], echo, inverted,
                         start_cmd[i]);
                ok = false;
                break;
            }
        }
        if (ok) return 0;
        if (attempt + 1 < retries) {
            usleep(10000);
            clear_bulk_pipe_stalls(handle);
            unsigned char drain[64];
            size_t drained = 0;
            (void)spft_usb_bulk_in(handle, 0x81, drain, sizeof(drain),
                                   &drained, 0.05);
        }
    }
    if (g_brom_handshake_error[0] == '\0')
        snprintf(g_brom_handshake_error, sizeof(g_brom_handshake_error),
                 "handshake failed after %d attempt(s) without a traceable byte error",
                 retries);
    if (atomic_error[0] != '\0') {
        size_t used = strlen(g_brom_handshake_error);
        if (used < sizeof(g_brom_handshake_error))
            snprintf(g_brom_handshake_error + used,
                     sizeof(g_brom_handshake_error) - used,
                     "; atomic: %s", atomic_error);
    }
    if (g_cdc_prepare_error[0] != '\0') {
        size_t used = strlen(g_brom_handshake_error);
        if (used < sizeof(g_brom_handshake_error))
            snprintf(g_brom_handshake_error + used,
                     sizeof(g_brom_handshake_error) - used, "; CDC: %s",
                     g_cdc_prepare_error);
    }
    return -1;
}

namespace {

int brom_io_write(void *context, const uint8_t *data, size_t length,
                  size_t *transferred) {
    if (transferred) *transferred = 0;
    size_t total = 0;
    SpftUsbHandle *handle = (SpftUsbHandle *)context;
    while (total < length) {
        size_t n = 0;
        if (spft_usb_bulk_out(handle, 0x01, data + total, length - total, &n, 5.0) != 0)
            return -1;
        if (n == 0)
            return -2;
        total += n;
    }
    if (length == 0)
        return spft_usb_bulk_out(handle, 0x01, nullptr, 0, transferred, 5.0);
    if (transferred) *transferred = total;
    return 0;
}

int brom_io_read(void *context, uint8_t *data, size_t length,
                 size_t *transferred) {
    if (transferred) *transferred = 0;
    SpftUsbHandle *handle = (SpftUsbHandle *)context;
    size_t n = 0;
    // DA_cmd::ReadData is called with a 10 s timeout around
    // CMD_DownloadBootLoader's permission-check ACK (5.2404 da_cmd.cpp).
    // The previous 5 s value made that ACK look like a hard failure.
    if (spft_usb_bulk_in(handle, 0x81, data, length, &n, 10.0) != 0)
        return -1;
    if (transferred) *transferred = n;
    return 0;
}

spft::BromIo make_brom_io(SpftUsbHandle *handle) {
    spft::BromIo io;
    io.context = handle;
    io.write = brom_io_write;
    io.read = brom_io_read;
    return io;
}

} // namespace

int spft_brom_get_hw_code(SpftUsbHandle *handle, uint16_t *hw_code,
                          uint16_t *hw_version) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::BromGetHwCode(&io, hw_code, hw_version);
}

int spft_brom_get_hw_sw_ver(SpftUsbHandle *handle, uint16_t *hw_sub_code,
                            uint16_t *hw_version, uint16_t *sw_version) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::BromGetHwSwVer(&io, hw_sub_code, hw_version, sw_version);
}

int spft_brom_read32_words(SpftUsbHandle *handle, uint32_t address,
                           uint32_t *words, uint32_t dword_count) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::BromRead32Words(&io, address, words, dword_count);
}

int spft_brom_write32_words(SpftUsbHandle *handle, uint32_t address,
                            const uint32_t *words, uint32_t dword_count) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::BromWrite32Words(&io, address, words, dword_count);
}

int spft_brom_send_da(SpftUsbHandle *handle, uint32_t address,
                      const void *data, size_t length, uint32_t sig_len,
                      uint16_t hw_code,
                      int (*sla_challenge)(void *, const unsigned char *,
                                           unsigned int, unsigned char **,
                                           unsigned int *),
                      void *sla_usr_arg,
                      int (*sla_end)(void *, unsigned char *)) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::BromSendDa(&io, address, (const uint8_t *)data, length,
                            sig_len, hw_code, sla_challenge, sla_usr_arg,
                            sla_end);
}

int spft_brom_jump_da(SpftUsbHandle *handle, uint32_t address) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::BromJumpDa(&io, address);
}

int spft_brom_da_sync(SpftUsbHandle *handle, uint32_t log_level, uint32_t log_channel) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::DaSyncAfterJump(&io, log_level, log_channel);
}

int spft_brom_get_chip_id(SpftUsbHandle *handle, uint16_t values[5]) {
    if (!handle || !values) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashChipId chip{};
    int rc = spft::XFlashGetChipId(&io, &chip);
    if (rc == 0) {
        values[0] = chip.hw_code;
        values[1] = chip.hw_sub_code;
        values[2] = chip.hw_version;
        values[3] = chip.sw_version;
        values[4] = chip.chip_evolution;
    }
    return rc;
}

int spft_brom_get_da_version(SpftUsbHandle *handle, char *out,
                             size_t capacity, size_t *out_len) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashGetDaVersion(&io, out, capacity, out_len);
}

int spft_brom_get_connection_agent(SpftUsbHandle *handle, char *out,
                                   size_t capacity, size_t *out_len) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashGetConnectionAgent(&io, out, capacity, out_len);
}

int spft_brom_get_emmc_info(SpftUsbHandle *handle, uint32_t *type,
                            uint32_t *block_size, uint64_t sizes[8],
                            uint32_t cid[4], uint64_t *fwver) {
    if (!handle || !type || !block_size || !sizes || !cid || !fwver) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashEmmcInfo info{};
    int rc = spft::XFlashGetEmmcInfo(&io, &info);
    if (rc == 0) {
        *type = info.type;
        *block_size = info.block_size;
        sizes[0] = info.boot1_size;
        sizes[1] = info.boot2_size;
        sizes[2] = info.rpmb_size;
        sizes[3] = info.gp1_size;
        sizes[4] = info.gp2_size;
        sizes[5] = info.gp3_size;
        sizes[6] = info.gp4_size;
        sizes[7] = info.user_size;
        for (int i = 0; i < 4; ++i) cid[i] = info.cid[i];
        *fwver = info.fwver;
    }
    return rc;
}

int spft_brom_get_ufs_info(SpftUsbHandle *handle, uint32_t *type,
                           uint64_t sizes[3], uint32_t cid[4]) {
    if (!handle || !type || !sizes || !cid) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashUfsInfo info{};
    int rc = spft::XFlashGetUfsInfo(&io, &info);
    if (rc == 0) {
        *type = info.type;
        sizes[0] = info.lu2_size;
        sizes[1] = info.lu1_size;
        sizes[2] = info.lu0_size;
        for (int i = 0; i < 4; ++i) cid[i] = info.cid[i];
    }
    return rc;
}

int spft_brom_get_ram_info(SpftUsbHandle *handle, uint32_t *sram_type,
                           uint64_t *sram_base, uint64_t *sram_size,
                           uint32_t *dram_type, uint64_t *dram_base,
                           uint64_t *dram_size) {
    if (!handle || !sram_type || !sram_base || !sram_size ||
        !dram_type || !dram_base || !dram_size) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashRamInfo info{};
    int rc = spft::XFlashGetRamInfo(&io, &info);
    if (rc == 0) {
        *sram_type = info.sram_type;
        *sram_base = info.sram_base;
        *sram_size = info.sram_size;
        *dram_type = info.dram_type;
        *dram_base = info.dram_base;
        *dram_size = info.dram_size;
    }
    return rc;
}

int spft_brom_get_nand_info(SpftUsbHandle *handle, uint32_t *type,
                            uint32_t *page_size, uint32_t *block_size,
                            uint32_t *spare_size, uint64_t *total_size,
                            uint64_t *available_size, uint8_t *bmt_exist,
                            uint8_t nand_id[12]) {
    if (!handle || !type || !page_size || !block_size || !spare_size ||
        !total_size || !available_size || !bmt_exist || !nand_id) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashNandInfo info{};
    int rc = spft::XFlashGetNandInfo(&io, &info);
    if (rc == 0) {
        *type = info.type;
        *page_size = info.page_size;
        *block_size = info.block_size;
        *spare_size = info.spare_size;
        *total_size = info.total_size;
        *available_size = info.available_size;
        *bmt_exist = info.bmt_exist;
        std::memcpy(nand_id, info.nand_id, 12);
    }
    return rc;
}

int spft_brom_get_nor_info(SpftUsbHandle *handle, uint32_t *type,
                           uint32_t *page_size, uint64_t *available_size) {
    if (!handle || !type || !page_size || !available_size) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashNorInfo info{};
    int rc = spft::XFlashGetNorInfo(&io, &info);
    if (rc == 0) {
        *type = info.type;
        *page_size = info.page_size;
        *available_size = info.available_size;
    }
    return rc;
}

int spft_brom_read_data(SpftUsbHandle *handle, uint32_t storage,
                        uint32_t partition, uint64_t address, uint64_t length,
                        int (*sink)(void *context, const unsigned char *data,
                                    size_t length),
                        void *context) {
    if (!handle || !sink) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashReadData(&io, storage, partition, address, length,
                                sink, context);
}

int spft_brom_write_data(SpftUsbHandle *handle, uint32_t storage,
                         uint32_t partition, uint64_t address,
                         const unsigned char *data, uint64_t length) {
    if (!handle || !data) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashWriteData(&io, storage, partition, address, data,
                                  length, nullptr, nullptr,
                                  handle->xflash_write_packet_length);
}

int spft_brom_write_data_progress(SpftUsbHandle *handle, uint32_t storage,
                                  uint32_t partition, uint64_t address,
                                  const unsigned char *data, uint64_t length,
                                  void (*progress)(void *, uint64_t),
                                  void *progress_context) {
    if (!handle || !data) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashWriteData(&io, storage, partition, address, data,
                                  length, progress, progress_context,
                                  handle->xflash_write_packet_length);
}

int spft_brom_download_image(SpftUsbHandle *handle,
                             const char *partition_name,
                             const unsigned char *data, uint64_t length,
                             void (*progress)(void *, uint64_t),
                             void *progress_context) {
    if (!handle || !partition_name || !data) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashDownloadImage(&io, partition_name, data, length,
                                     progress, progress_context);
}

int spft_brom_write_image61(SpftUsbHandle *handle, uint32_t partition,
                            uint64_t address, const unsigned char *data,
                            uint64_t length, uint32_t image_index,
                            uint32_t image_flags,
                            void (*progress)(void *, uint64_t),
                            void *progress_context) {
    if (!handle || !data) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashWriteImage61(&io, partition, address, data, length,
                                     image_index, image_flags, progress,
                                     progress_context);
}

int spft_brom_download_bootloader(SpftUsbHandle *handle,
                                  uint32_t storage_type,
                                  const unsigned char *key_hash,
                                  const void *images, size_t image_count) {
    if (!handle || !images) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashDownloadBootloader(
        &io, storage_type, key_hash,
        static_cast<const spft::XFlashBootloaderImage *>(images), image_count);
}

int spft_brom_check_sec_info(SpftUsbHandle *handle) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashCheckSecInfo(&io);
}

int spft_brom_format(SpftUsbHandle *handle, uint32_t storage,
                     uint32_t partition, uint64_t address, uint64_t length,
                     uint32_t erase_flag) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashFormat(&io, storage, partition, address, length,
                              erase_flag);
}

int spft_brom_format_partition(SpftUsbHandle *handle, const char *partition_name) {
    if (!handle || !partition_name || !*partition_name) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashFormatPartition(&io, partition_name);
}

int spft_brom_set_reset_key(SpftUsbHandle *handle, uint32_t reset_key) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashSetResetKey(&io, reset_key);
}

int spft_brom_set_checksum_level(SpftUsbHandle *handle, uint32_t level) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashSetChecksumLevel(&io, level);
}

int spft_brom_xflash_shutdown(SpftUsbHandle *handle, uint32_t mode) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashShutdown(&io, mode);
}

int spft_brom_xflash_finish_download(SpftUsbHandle *handle) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashFinishDownload(&io);
}

int spft_brom_init_ext_ram(SpftUsbHandle *handle, const void *emi, size_t length) {
    if (!handle || !emi) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashInitExtRam(&io, (const uint8_t *)emi, length);
}

int spft_brom_boot_to(SpftUsbHandle *handle, uint64_t address,
                      const void *data, uint64_t length) {
    if (!handle || !data) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashBootTo(&io, address, (const uint8_t *)data, length);
}

int spft_brom_get_sla_status(SpftUsbHandle *handle, uint32_t *enabled) {
    if (!handle || !enabled) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashGetSlaEnabledStatus(&io, enabled);
}

int spft_brom_get_packet_length(SpftUsbHandle *handle, uint32_t *write_length,
                                uint32_t *read_length) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    uint32_t write_len = 0, read_len = 0;
    int rc = spft::XFlashGetPacketLength(&io, &write_len, &read_len);
    if (rc == 0) {
        if (write_len >= 512 && (write_len % 512) == 0)
            handle->xflash_write_packet_length = write_len;
        if (write_length) *write_length = write_len;
        if (read_length) *read_length = read_len;
    }
    return rc;
}

int spft_brom_device_ctrl_query(SpftUsbHandle *handle, uint32_t control) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashDeviceCtrlQueryNoParam(&io, control);
}

int spft_brom_post_boot_ctrl(SpftUsbHandle *handle) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashPostBootCtrl(&io);
}

int spft_brom_device_ctrl_no_payload(SpftUsbHandle *handle, uint32_t control) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashDeviceCtrlNoPayload(&io, control);
}

int spft_brom_format_begin(SpftUsbHandle *handle) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashFormatBegin(&io);
}

int spft_brom_read_partition_table(SpftUsbHandle *handle,
                                   const char *partition_name,
                                   unsigned char *buffer, size_t capacity,
                                   size_t *out_length) {
    if (!handle || !partition_name || !buffer || !capacity || !out_length)
        return -1;
    std::vector<uint8_t> data;
    spft::BromIo io = make_brom_io(handle);
    int rc = spft::XFlashReadPartitionTable(&io, partition_name, &data);
    if (rc != 0) return rc;
    *out_length = data.size() < capacity ? data.size() : capacity;
    std::memcpy(buffer, data.data(), *out_length);
    return data.size() <= capacity ? 0 : -2;
}

int spft_brom_get_dev_fw_info(SpftUsbHandle *handle,
                              unsigned char challenge[16]) {
    if (!handle || !challenge) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashGetDevFwInfo(&io, challenge);
}

int spft_brom_set_remote_sec_policy(SpftUsbHandle *handle,
                                    const unsigned char *signature,
                                    size_t length) {
    if (!handle || !signature) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashSetRemoteSecPolicy(
        &io, static_cast<const uint8_t *>(signature), length);
}

int spft_brom_memory_test(SpftUsbHandle *handle, uint32_t memory_device,
                          uint64_t start_addr, uint64_t size,
                          uint32_t memory_io, uint32_t test_method,
                          uint32_t test_pattern, unsigned char *dump_buf,
                          const SpftMemoryTestCallbacks *callbacks,
                          SpftMemoryTestResult *result, int *stop_flag) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    spft::XFlashMemoryTestCallbacks cb;
    if (callbacks) {
        cb.init = callbacks->init;
        cb.init_context = callbacks->init_context;
        cb.progress = callbacks->progress;
        cb.progress_context = callbacks->progress_context;
        cb.bad_block = callbacks->bad_block;
        cb.bad_block_context = callbacks->bad_block_context;
    }
    spft::XFlashMemoryTestResult value;
    int rc = spft::XFlashMemoryTest(&io, memory_device, start_addr, size,
                                    memory_io, test_method, test_pattern,
                                    dump_buf, callbacks ? &cb : nullptr, &value,
                                    stop_flag);
    if (result) {
        result->ret = value.ret;
        result->pass_pattern = value.pass_pattern;
        result->fail_addr = value.fail_addr;
        result->fail_pattern = value.fail_pattern;
        result->fail_value = value.fail_value;
        result->fail_pin = value.fail_pin;
        result->fail_pin2 = value.fail_pin2;
        result->num_bad_blocks = value.num_bad_blocks;
    }
    return rc;
}

int spft_brom_check_battery(SpftUsbHandle *handle, uint32_t *voltage_mv) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashCheckBattery(&io, voltage_mv);
}

int spft_brom_switch_usb_speed(SpftUsbHandle *handle) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashSwitchUsbSpeed(&io);
}

int spft_brom_enable_watchdog(SpftUsbHandle *handle, uint32_t timeout_ms,
                             uint32_t flags) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashEnableWatchdog(&io, timeout_ms, flags);
}

int spft_brom_read_flash_info(SpftUsbHandle *handle, uint8_t storage,
                              uint8_t *version, unsigned char *raw,
                              size_t raw_capacity) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashReadFlashInfo(&io, storage, version, raw,
                                     raw_capacity);
}

int spft_brom_write_cust_flash_info(SpftUsbHandle *handle, uint8_t storage,
                                    const unsigned char *data, size_t length) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashWriteCustFlashInfo(&io, storage, data, length);
}

int spft_brom_otp_get_size(SpftUsbHandle *handle, uint8_t storage,
                           uint32_t *size) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashLegacyOtpGetSize(&io, storage, size);
}

int spft_brom_otp_check_device(SpftUsbHandle *handle, uint8_t storage) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashLegacyOtpCheckDevice(&io, storage);
}

int spft_brom_otp_read(SpftUsbHandle *handle, uint8_t storage,
                       uint32_t offset, uint32_t length,
                       unsigned char *data, uint64_t block_number) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashLegacyOtpRead(&io, storage, offset, length, data,
                                     block_number);
}

int spft_brom_otp_write(SpftUsbHandle *handle, uint8_t storage,
                        uint32_t offset, uint32_t length,
                        const unsigned char *data, uint64_t block_number) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashLegacyOtpWrite(&io, storage, offset, length, data,
                                      block_number);
}

int spft_brom_otp_lock_check(SpftUsbHandle *handle, uint8_t storage,
                             uint64_t block_number, uint32_t *status) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashLegacyOtpLockCheck(&io, storage, block_number, status);
}

int spft_brom_otp_lock(SpftUsbHandle *handle, uint8_t storage,
                       uint64_t block_number) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashLegacyOtpLock(&io, storage, block_number);
}

int spft_brom_rehabilitate(SpftUsbHandle *handle, uint32_t device_status) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashRehabilitate(&io, device_status);
}

int spft_brom_setup_usb_dl_ex(SpftUsbHandle *handle, uint8_t enable_hs,
                              uint16_t pid, uint16_t vid) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashSetupUsbDlEx(&io, enable_hs, pid, vid);
}

int spft_brom_disable_emmc_hw_reset_pin(SpftUsbHandle *handle) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashDisableEmmcHwResetPin(&io);
}

int spft_brom_set_emmc_hw_reset_pin(SpftUsbHandle *handle, uint32_t value) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashSetEmmcHwResetPin(&io, value);
}

int spft_brom_read_imei_pid_swv(SpftUsbHandle *handle, unsigned char *imei,
                                unsigned char *pid, unsigned char *swv) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashReadImeiPidSwv(&io, imei, pid, swv);
}

int spft_brom_get_rpmb_status(SpftUsbHandle *handle, uint32_t *rpmb_status) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashGetRpmbStatus(&io, rpmb_status);
}

int spft_brom_get_pl_sec_version(SpftUsbHandle *handle, uint32_t *bl_sec_version) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashGetPlSecVersion(&io, bl_sec_version);
}

int spft_brom_enable_pl_challenge(SpftUsbHandle *handle) {
    if (!handle) return -1;

    // v1 Enable_PL_Chanllenge (0x100d0690): write 0xE3, expect a one-byte
    // 0x1C response, then a little-endian 16-bit status that must be zero.
    // 0xE3 as the response means the preloader has no challenge handlers.
    // v1 reports both bad-response cases as 0x7FC.
    size_t count = 0;
    const unsigned char command = 0xE3;
    if (spft_usb_bulk_out(handle, 0x01, &command, 1, &count, 30.0) != 0 ||
        count != 1)
        return -2;

    unsigned char response = 0;
    count = 0;
    if (spft_usb_bulk_in(handle, 0x81, &response, 1, &count, 30.0) != 0 ||
        count != 1)
        return -3;
    if (response == 0xE3 || response != 0x1C)
        return 0x7FC;

    unsigned char status[2] = {0, 0};
    count = 0;
    if (spft_usb_bulk_in(handle, 0x81, status, sizeof(status), &count, 30.0) != 0 ||
        count != sizeof(status))
        return -4;
    if (status[0] != 0 || status[1] != 0)
        return 0x7FC;
    return 0;
}

int spft_brom_pl_challenge_write(SpftUsbHandle *handle,
                                 const unsigned char *data, size_t length) {
    if (!handle || (length != 0 && !data)) return -1;
    size_t done = 0;
    while (done < length) {
        size_t n = 0;
        if (spft_usb_bulk_out(handle, 0x01, data + done, length - done, &n,
                              30.0) != 0 || n == 0)
            return -2;
        done += n;
    }
    return 0;
}

int spft_brom_pl_challenge_read(SpftUsbHandle *handle, unsigned char *data,
                                size_t length, size_t *actual_length) {
    if (actual_length) *actual_length = 0;
    if (!handle || (length != 0 && !data)) return -1;
    if (length == 0) return 0;
    size_t n = 0;
    if (spft_usb_bulk_in(handle, 0x81, data, length, &n, 30.0) != 0)
        return -2;
    if (actual_length) *actual_length = n;
    return 0;
}

static int uart_baudrate_from_id(unsigned char baudrate_id) {
    static const unsigned rates[14] = {
        0, 921600, 460800, 230400, 115200, 57600, 38400,
        19200, 9600, 4800, 2400, 1200, 300, 110
    };
    if (baudrate_id < 1 || baudrate_id > 13) return 0;
    return (int)rates[baudrate_id];
}

static int spft_uart_write_all(SpftUsbHandle *handle, const unsigned char *data,
                               size_t length, double timeout_seconds) {
    size_t done = 0;
    while (done < length) {
        size_t n = 0;
        if (spft_usb_bulk_out(handle, 0x01, data + done, length - done, &n,
                              timeout_seconds) != 0)
            return -1;
        if (n == 0) return -2;
        done += n;
    }
    return 0;
}

static int spft_uart_read_byte(SpftUsbHandle *handle, unsigned char *value,
                               double timeout_seconds) {
    size_t n = 0;
    if (spft_usb_bulk_in(handle, 0x81, value, 1, &n, timeout_seconds) != 0)
        return -1;
    return n == 1 ? 0 : -2;
}

int spft_brom_change_uart_speed(SpftUsbHandle *handle, uint8_t baudrate_id,
                                uint8_t full_sync_count,
                                SpftHighSpeedBaudrateCallback callback,
                                void *callback_arg) {
    if (!handle || baudrate_id < 1 || baudrate_id > 13) return 1;

    const unsigned char command[3] = {0xD2, baudrate_id, full_sync_count};
    if (spft_uart_write_all(handle, command, sizeof(command), 5.0) != 0)
        return 2;

    unsigned char ack = 0;
    if (spft_uart_read_byte(handle, &ack, 10.0) != 0) return 3;
    if (ack != 0x5A) return 4;

    // v1 uses the platform callback only for the first three low-speed
    // baudrate IDs.  Higher IDs and the no-callback case set the PC side
    // speed from the DA UART_BAUDRATE table directly.
    if (callback && baudrate_id <= 3) {
        if (callback(handle, baudrate_id, callback_arg) != 0) return 5;
    } else {
        const int speed = uart_baudrate_from_id(baudrate_id);
        if (!speed || set_handle_serial_baudrate(handle, (unsigned)speed) != 0)
            return 6;
    }
    usleep(100000);

    // After the ACK the DA may leave sync characters in flight.  Match v1:
    // send C0, wait for its echo (100 ms timeout), then negotiate a final
    // 5A acknowledge and, when requested, a 256-byte ascending full sync.
    for (int attempt = 0; attempt < 50; ++attempt) {
        const unsigned char sync_byte = 0xC0;
        if (spft_uart_write_all(handle, &sync_byte, 1, 5.0) != 0) continue;
        unsigned char reply = 0;
        if (spft_uart_read_byte(handle, &reply, 0.1) != 0 ||
            reply != 0xC0)
            continue;

        usleep(50000);
        if (handle->serial_fd >= 0 &&
            tcflush(handle->serial_fd, TCIOFLUSH) != 0)
            return 8;

        const unsigned char ack_byte = 0x5A;
        if (spft_uart_write_all(handle, &ack_byte, 1, 5.0) != 0) return 9;
        if (spft_uart_read_byte(handle, &reply, 5.0) != 0) return 0xB;
        if (reply != 0x5A) return 0xA;

        if (full_sync_count != 0) {
            for (unsigned value = 0; value <= 0xFF; ++value) {
                const unsigned char sync_value = (unsigned char)value;
                for (unsigned count = 0; count < full_sync_count; ++count) {
                    if (spft_uart_write_all(handle, &sync_value, 1, 5.0) != 0)
                        return 0xC;
                    if (spft_uart_read_byte(handle, &reply, 10.0) != 0)
                        return 0xE;
                    if (reply != sync_value) return 0xD;
                }
            }
        }
        return 0;
    }
    return 7;
}

int spft_brom_relay_da(SpftUsbHandle *handle) {
    // v1 FlashTool_RelayDA ignores its GPIO/GPS argument and invokes
    // DA_cmd::CMD_ChangeUartSpeed with baudrate id 4, no callback and
    // full_sync_count 0x10.
    return spft_brom_change_uart_speed(handle, 4, 0x10, nullptr, nullptr);
}

int spft_brom_update_flash_tool_cfg(SpftUsbHandle *handle, uint32_t config) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashUpdateFlashToolConfig(&io, config);
}

int spft_brom_enable_dram(SpftUsbHandle *handle, uint32_t dram_version,
                          const uint8_t *configuration,
                          uint32_t configuration_length,
                          uint32_t apply_word, void *out_info) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashEnableDram(
        &io, dram_version, configuration, configuration_length, apply_word,
        reinterpret_cast<spft::XFlashDramInfo *>(out_info));
}

int spft_brom_post_process(SpftUsbHandle *handle,
                           SpftPostProcessInitCallback init_cb,
                           void *init_context,
                           SpftPostProcessCallback progress_cb,
                           void *progress_context) {
    if (!handle) return 1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashPostProcess(&io, init_cb, init_context,
                                   progress_cb, progress_context);
}

int spft_brom_read_efuse_raw(SpftUsbHandle *handle, unsigned char *out,
                             size_t capacity, size_t *out_len) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashReadEfuse(&io, out, capacity, out_len);
}

int spft_brom_write_efuse_raw(SpftUsbHandle *handle,
                              const unsigned char *data, size_t length) {
    if (!handle) return -1;
    spft::BromIo io = make_brom_io(handle);
    return spft::XFlashWriteEfuse(&io, data, length);
}
