// macOS USB / USB-serial discovery for SP Flash Tool.
//
// Windows finds "VID_xxxx&PID_xxxx" COM ports; Linux watches udev netlink
// events.  On macOS we poll IOKit instead: first look at IOSerialBSDClient
// nodes (so a cdc-acm style VCOM port yields its /dev/cu.* dial-in device),
// then at raw IOUSBHostDevice nodes (BROM/preloader can be present before a
// serial driver is attached).  The caller receives an IOService path as the
// symbolic name; a later USB transport can open that service directly.

#include "../Inc/DeviceConn.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/serial/IOSerialKeys.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>

namespace {

struct UsbId {
    unsigned short vid;
    unsigned short pid;
};

static std::vector<UsbId> parse_ids(const USBScanArg *arg)
{
    std::vector<UsbId> ids;
    if (arg == nullptr || arg->p_usb_id_set == nullptr)
        return ids;
    for (size_t i = 0; i < arg->ports; ++i) {
        const char *v = arg->p_usb_id_set[i].usb_vid;
        const char *p = arg->p_usb_id_set[i].usb_pid;
        if (v == nullptr || p == nullptr)
            continue;
        UsbId id;
        id.vid = static_cast<unsigned short>(strtoul(v, nullptr, 16));
        id.pid = static_cast<unsigned short>(strtoul(p, nullptr, 16));
        ids.push_back(id);
    }
    return ids;
}

static bool matches(const std::vector<UsbId> &ids, unsigned short vid, unsigned short pid)
{
    for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i].vid == vid && ids[i].pid == pid)
            return true;
    }
    return false;
}

static bool cf_number_to_ushort(CFTypeRef value, unsigned short *out)
{
    if (value == nullptr || out == nullptr || CFGetTypeID(value) != CFNumberGetTypeID())
        return false;
    long long n = 0;
    if (!CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberLongLongType, &n))
        return false;
    *out = static_cast<unsigned short>(n);
    return true;
}

static bool get_vid_pid(io_registry_entry_t service, unsigned short *vid, unsigned short *pid)
{
    // For a USB interface/device the properties are on the device itself.
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, CFSTR("idVendor"),
                                                   kCFAllocatorDefault, 0);
    CFTypeRef p = IORegistryEntryCreateCFProperty(service, CFSTR("idProduct"),
                                                   kCFAllocatorDefault, 0);
    bool ok = cf_number_to_ushort(v, vid) && cf_number_to_ushort(p, pid);
    if (v) CFRelease(v);
    if (p) CFRelease(p);
    if (ok)
        return true;

    // IOSerialBSDClient is usually a child of the USB interface; walk up the
    // IOService plane to find the USB device's idVendor/idProduct properties.
    CFTypeRef rv = IORegistryEntrySearchCFProperty(service, kIOServicePlane,
        CFSTR("idVendor"), kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
    CFTypeRef rp = IORegistryEntrySearchCFProperty(service, kIOServicePlane,
        CFSTR("idProduct"), kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
    ok = cf_number_to_ushort(rv, vid) && cf_number_to_ushort(rp, pid);
    if (rv) CFRelease(rv);
    if (rp) CFRelease(rp);
    return ok;
}

static std::string cfstring_to_std(CFStringRef s)
{
    if (s == nullptr)
        return std::string();
    char buf[1024];
    buf[0] = '\0';
    if (!CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8))
        return std::string();
    return std::string(buf);
}

static std::string registry_path(io_registry_entry_t service)
{
    io_string_t path;
    path[0] = '\0';
    if (IORegistryEntryGetPath(service, kIOServicePlane, path) == KERN_SUCCESS)
        return std::string(path);
    return std::string();
}

static std::string get_string_property(io_registry_entry_t service, CFStringRef key)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    std::string result;
    if (v != nullptr) {
        if (CFGetTypeID(v) == CFStringGetTypeID())
            result = cfstring_to_std(static_cast<CFStringRef>(v));
        CFRelease(v);
    }
    return result;
}

static std::string baseline_friendly_name(unsigned short vid, unsigned short pid);

// Returns a /dev/cu.* path plus a human-readable name when a matching serial
// node is present.
static bool find_serial(const std::vector<UsbId> &ids, std::string *symbolic, std::string *friendly)
{
    CFMutableDictionaryRef matching = IOServiceMatching(kIOSerialBSDServiceValue);
    if (matching == nullptr)
        return false;

    io_iterator_t iterator = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) != KERN_SUCCESS)
        return false;

    bool found = false;
    io_object_t service = 0;
    while ((service = IOIteratorNext(iterator)) != 0) {
        unsigned short vid = 0, pid = 0;
        if (get_vid_pid(service, &vid, &pid) && matches(ids, vid, pid)) {
            std::string path = get_string_property(service, CFSTR(kIODialinDeviceKey));
            if (path.empty())
                path = get_string_property(service, CFSTR(kIOTTYDeviceKey));
            if (!path.empty()) {
                std::string friendlyName = get_string_property(service, CFSTR(kIOTTYDeviceKey));
                if (friendlyName.empty())
                    friendlyName = baseline_friendly_name(vid, pid);
                *symbolic = path;
                *friendly = friendlyName;
                found = true;
                IOObjectRelease(service);
                break;
            }
        }
        IOObjectRelease(service);
    }
    IOObjectRelease(iterator);
    return found;
}

static std::string baseline_friendly_name(unsigned short vid, unsigned short pid)
{
    char buf[128];
    std::snprintf(buf, sizeof(buf), "MediaTek USB device (VID %04X, PID %04X)", vid, pid);
    return std::string(buf);
}

// Raw USB device fallback (works for BROM/preloader before a serial driver).
static bool find_raw_usb(const std::vector<UsbId> &ids, std::string *symbolic, std::string *friendly)
{
    CFMutableDictionaryRef matching = IOServiceMatching(kIOUSBDeviceClassName);
    if (matching == nullptr)
        return false;

    io_iterator_t iterator = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) != KERN_SUCCESS)
        return false;

    bool found = false;
    io_object_t service = 0;
    while ((service = IOIteratorNext(iterator)) != 0) {
        unsigned short vid = 0, pid = 0;
        if (get_vid_pid(service, &vid, &pid) && matches(ids, vid, pid)) {
            std::string path = registry_path(service);
            if (!path.empty()) {
                *symbolic = path;
                *friendly = baseline_friendly_name(vid, pid);
                found = true;
                IOObjectRelease(service);
                break;
            }
        }
        IOObjectRelease(service);
    }
    IOObjectRelease(iterator);
    return found;
}

static void clear_result(USBScanResult *result)
{
    if (result == nullptr)
        return;
    result->p_friendly_name[0] = '\0';
    result->p_symbolic_name[0] = '\0';
}

static void set_result(USBScanResult *result, const std::string &symbolic, const std::string &friendly)
{
    std::strncpy(result->p_symbolic_name, symbolic.c_str(), sizeof(result->p_symbolic_name) - 1);
    result->p_symbolic_name[sizeof(result->p_symbolic_name) - 1] = '\0';
    std::strncpy(result->p_friendly_name, friendly.c_str(), sizeof(result->p_friendly_name) - 1);
    result->p_friendly_name[sizeof(result->p_friendly_name) - 1] = '\0';
}

} // namespace

bool FindUSBDevice(const USBScanArg *p_arg, USBScanResult *p_result, bool forbidStop)
{
    if (p_arg == nullptr || p_result == nullptr) {
        if (p_result) clear_result(p_result);
        return false;
    }
    clear_result(p_result);

    std::vector<UsbId> ids = parse_ids(p_arg);
    if (ids.empty())
        return false;

    // time_out is in milliseconds; forbidStop keeps the historical 30s limit.
    const int timeoutMs = forbidStop ? 30000 : (p_arg->time_out > 0 ? p_arg->time_out : 30000);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    while (true) {
        int localStop = 0;
        int *stop = forbidStop ? &localStop : p_result->p_stop_flag;
        if (stop != nullptr && *stop != 0)
            return false;

        std::string symbolic, friendly;
        if (find_serial(ids, &symbolic, &friendly) || find_raw_usb(ids, &symbolic, &friendly)) {
            set_result(p_result, symbolic, friendly);
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        usleep(200 * 1000);
    }
    return false;
}

bool FindSpecialUSBDevice(const USBScanArg *p_arg, USBScanResult *p_result, int prefer_com_port)
{
    (void)prefer_com_port; // Windows-only COM port selection; macOS has no COM ports.
    return FindUSBDevice(p_arg, p_result, false);
}
