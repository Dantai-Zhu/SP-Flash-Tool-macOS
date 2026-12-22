#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>

int main() {
    @autoreleasepool {
        io_iterator_t it = 0;
        kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault,
                            IOServiceMatching("IOUSBHostDevice"), &it);
        if (kr != KERN_SUCCESS) { printf("IOServiceGetMatchingServices kr=0x%x\n", kr); return 1; }
        io_service_t svc = 0;
        int found = 0;
        while ((svc = IOIteratorNext(it)) != 0) {
            NSString *name = nil;
            CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR("USB Product Name"),
                                                        kCFAllocatorDefault, 0);
            if (p) name = (__bridge NSString *)p;
            printf("IOUSBHostDevice: %s\n", name ? [name UTF8String] : "(null)");
            if (name && [name containsString:@"MT65xx"]) {
                found++;
                NSError *err = nil;
                IOUSBHostDevice *d = [[IOUSBHostDevice alloc] initWithIOService:svc
                                                    options:0 queue:nil error:&err interestHandler:nil];
                if (!d) {
                    printf("init failed: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
                } else {
                    [d destroy];
                    printf("IOUSBHostDevice destroy completed\n");
                }
            }
            if (p) CFRelease(p);
            IOObjectRelease(svc);
        }
        IOObjectRelease(it);
        printf("found=%d\n", found);
        return found ? 0 : 2;
    }
}
