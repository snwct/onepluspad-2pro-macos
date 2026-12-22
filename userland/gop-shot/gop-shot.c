// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb, adapted for XN242.
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "Pixels.h"

int gop_shot_decode_ubwc5(const uint8_t *payload, size_t payload_bytes,
                          uint32_t width, uint32_t height, uint8_t *out_rgbx);

static CFDataRef encode_png(const uint8_t *pixels, uint32_t width, uint32_t height)
{
    const size_t row_bytes = (size_t)width * 4u;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, pixels, row_bytes * (size_t)height, NULL);
    CGImageRef image = srgb && provider ?
        CGImageCreate(width, height, 8, 32, row_bytes, srgb,
                      kCGBitmapByteOrder32Big | kCGImageAlphaNoneSkipLast, provider, NULL, false,
                      kCGRenderingIntentDefault) : NULL;
    CFMutableDataRef png = CFDataCreateMutable(NULL, 0);
    CGImageDestinationRef destination = png ? CGImageDestinationCreateWithData(png, CFSTR("public.png"), 1, NULL) : NULL;
    bool encoded = false;
    if (image && destination) {
        CGImageDestinationAddImage(destination, image, NULL);
        encoded = CGImageDestinationFinalize(destination);
    }
    if (destination)
        CFRelease(destination);
    if (image)
        CGImageRelease(image);
    if (provider)
        CGDataProviderRelease(provider);
    if (srgb)
        CFRelease(srgb);
    if (png && !encoded)
        CFRelease(png);
    return encoded ? png : NULL;
}

static int write_png_fd(int fd, CFDataRef png)
{
    const uint8_t *next = CFDataGetBytePtr(png);
    size_t remaining = (size_t)CFDataGetLength(png);
    while (remaining) {
        const ssize_t count = write(fd, next, remaining);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return count < 0 ? errno : EIO;
        next += count;
        remaining -= (size_t)count;
    }
    return 0;
}

static int write_png(const char *path, CFDataRef png)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return errno;
    int error = write_png_fd(fd, png);
    if (close(fd) && !error)
        error = errno;
    if (error)
        unlink(path);
    return error;
}

// Probe the size of the current scanout, then read it once. ENOMEM from the read means a larger
// display mode replaced the scanout between the two calls.
static int read_frame(GopShotHeader **out_frame, GopShotLayout override_layout, GopShotLayout *layout,
                      bool *alloc_failed)
{
    *out_frame = NULL;
    *alloc_failed = false;
    size_t size = 0;
    if (sysctlbyname(GOP_SHOT_SYSCTL, NULL, &size, NULL, 0) != 0)
        return errno;
    GopShotHeader *frame = malloc(size);
    if (!frame) {
        *alloc_failed = true;
        return ENOMEM;
    }
    const int error = sysctlbyname(GOP_SHOT_SYSCTL, frame, &size, NULL, 0) != 0 ? errno :
        gop_shot_decode_reply(frame, size, override_layout, layout);
    if (!error && *layout == GOP_SHOT_LAYOUT_UBWC5) {
        size_t rgbx_frame_bytes = 0;
        const int sz_err = gop_shot_frame_bytes(frame->width, frame->height, &rgbx_frame_bytes);
        GopShotHeader *decoded = !sz_err ? malloc(rgbx_frame_bytes) : NULL;
        if (!decoded) {
            free(frame);
            *alloc_failed = sz_err == 0;
            return sz_err ? sz_err : ENOMEM;
        }
        *decoded = *frame;
        const int dec_err = gop_shot_decode_ubwc5((const uint8_t *)(frame + 1),
                                                  size - sizeof(GopShotHeader),
                                                  frame->width, frame->height,
                                                  (uint8_t *)(decoded + 1));
        free(frame);
        if (dec_err) {
            free(decoded);
            return dec_err;
        }
        *out_frame = decoded;
        return 0;
    }
    if (error)
        free(frame);
    else
        *out_frame = frame;
    return error;
}

int main(int argc, char **argv)
{
    GopShotLayout override_layout = GOP_SHOT_LAYOUT_AUTO;
    if (argc == 3 && strcmp(argv[1], "--bga8") == 0)
        override_layout = GOP_SHOT_LAYOUT_BGRA8;
    else if (argc == 3 && strcmp(argv[1], "--10bit") == 0)
        override_layout = GOP_SHOT_LAYOUT_PACKED10;
    const char *output = argc > 1 ? argv[argc - 1] : "";
    const bool to_stdout = strcmp(output, "--stdout") == 0;
    if ((argc != 2 && override_layout == GOP_SHOT_LAYOUT_AUTO) ||
        (!to_stdout && output[0] == '-') || !output[0]) {
        fputs("usage: gop-shot [--bga8|--10bit] {OUTPUT.png|--stdout}\n", stderr);
        return 2;
    }
    if (geteuid() != 0) {
        fputs("gop-shot: root required\n", stderr);
        return 1;
    }
    GopShotHeader *frame = NULL;
    GopShotLayout layout = GOP_SHOT_LAYOUT_AUTO;
    bool alloc_failed = false;
    int read_error = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        GopShotHeader *candidate = NULL;
        GopShotLayout candidate_layout = GOP_SHOT_LAYOUT_AUTO;
        read_error = read_frame(&candidate, override_layout, &candidate_layout, &alloc_failed);
        if (read_error || alloc_failed) {
            if (frame) {
                read_error = 0;
                alloc_failed = false;
            }
            break;
        }
        free(frame);
        frame = candidate;
        layout = candidate_layout;
        if (layout != GOP_SHOT_LAYOUT_UBWC5 || !(frame->flags & GOP_SHOT_FLAG_FLIPPED))
            break;
    }
    if (alloc_failed) {
        fputs("gop-shot: cannot allocate the caller frame buffer\n", stderr);
        return 1;
    }
    if (read_error) {
        const char *message = strerror(read_error);
        if (read_error == ENOENT)
            message = "shot sysctl absent (requires native-gop-display-shot=1 and NativeGopDisplay)";
        else if (read_error == ENXIO)
            message = "no readable scanout";
        else if (read_error == ENOMEM)
            message = "display mode changed during the screenshot";
        fprintf(stderr, "gop-shot: %s\n", message);
        return 1;
    }
    const uint32_t width = frame->width, height = frame->height;
    const uint32_t source = frame->source, format = frame->format, flags = frame->flags;
    CFDataRef png = encode_png((const uint8_t *)(frame + 1), width, height);
    free(frame);
    if (!png) {
        fputs("gop-shot: PNG encoding failed\n", stderr);
        return 1;
    }
    const int write_error = to_stdout ? write_png_fd(STDOUT_FILENO, png) : write_png(output, png);
    CFRelease(png);
    if (write_error) {
        fprintf(stderr, "gop-shot: cannot write output: %s\n", strerror(write_error));
        return 1;
    }
    const int flipped = (flags & GOP_SHOT_FLAG_FLIPPED) != 0;
    if (flipped)
        fputs("gop-shot: scanout flipped during copy (frame may mix adjacent frames)\n", stderr);
    fprintf(to_stdout ? stderr : stdout, "source=%s size=%ux%u format=%c%c%c%c layout=%s flipped=%d\n",
            source == GOP_SHOT_FLIP ? "flip" : "boot", width, height, (uint8_t)(format >> 24),
            (uint8_t)(format >> 16), (uint8_t)(format >> 8), (uint8_t)format,
            layout == GOP_SHOT_LAYOUT_PACKED10 ? "10-bit" : layout == GOP_SHOT_LAYOUT_UBWC5 ? "ubwc5" : "8-bit",
            flipped);
    return 0;
}
