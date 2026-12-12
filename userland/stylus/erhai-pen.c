// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int read_pen_type(io_service_t device, int32_t *out) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(device, CFSTR("ErhaiPenType"), kCFAllocatorDefault, 0);
    if (!value) return 0;
    int32_t raw = 0;
    const int ok = CFGetTypeID(value) == CFNumberGetTypeID() &&
                   CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &raw) &&
                   raw >= 0;
    CFRelease(value);
    if (ok) *out = raw;
    return ok;
}

int main(int argc, char **argv) {
    int change = 0;
    // Types 1..6 match StylusHid.h kPenTypeMax and stock oplus_bsp_tp_nt36536_noflash.ko
    // nvt_enable_pen_mode; bare "on" maps to type 1 (NVT_EXT_PEN_SCAN_ON = 0x10).
    int32_t target = 0;
    if (argc == 2 && !strcmp(argv[1], "status")) {
        change = 0;
    } else if (argc == 2 && !strcmp(argv[1], "off")) {
        change = 1;
        target = 0;
    } else if ((argc == 2 || argc == 3) && !strcmp(argv[1], "on")) {
        change = 1;
        if (argc == 2) {
            target = 1;
        } else if (argv[2][0] >= '1' && argv[2][0] <= '6' && argv[2][1] == '\0') {
            target = (int32_t)(argv[2][0] - '0');
        } else {
            fprintf(stderr, "Usage: erhai-pen status|on [1-6]|off\n");
            return 2;
        }
    } else {
        fprintf(stderr, "Usage: erhai-pen status|on [1-6]|off\n");
        return 2;
    }
    io_service_t device = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiTouchHID"));
    if (!device) { fprintf(stderr, "Touch controller unavailable\n"); return 1; }
    int result = 0;
    if (change) {
        CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &target);
        kern_return_t rc = num ? IORegistryEntrySetCFProperty(device, CFSTR("ErhaiPenType"), num) : kIOReturnNoMemory;
        if (num) CFRelease(num);
        if (rc != KERN_SUCCESS) { fprintf(stderr, "Pen request failed: 0x%x\n", rc); result = 1; goto done; }
    }
    // Single 0x7f mailbox command takes <= 5 * 20 ms; 30 * 20 ms leaves margin for touch worker scheduling.
    for (unsigned attempt = 0; attempt < (change ? 30u : 1u); ++attempt) {
        int32_t active = 0;
        if (!read_pen_type(device, &active)) { fprintf(stderr, "Pen scan status unavailable\n"); result = 1; break; }
        if (!change || active == target) {
            if (active) printf("on (type %d)\n", active);
            else printf("off\n");
            goto done;
        }
        usleep(20000);
    }
    if (change) { fprintf(stderr, "Pen scan request was not confirmed\n"); result = 1; }
done:
    IOObjectRelease(device);
    return result;
}
