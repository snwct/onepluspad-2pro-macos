# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify kSurfaceFlush on arm64e macOS 14.0 target, gated gSkipSurfaceFlush, and offset: dump gating."""
from pathlib import Path
import subprocess
import sys

from submit_frontend import between, frontend_source


def verify_frontend(frontend: str) -> None:
    flush_block = between(frontend, "// iPadOS 27 and arm64 macOS sys_dcache_flush", "static uint64_t flushSurfaces")
    assert "__MAC_OS_X_VERSION_MIN_REQUIRED >= 270000" not in flush_block, (
        "kSurfaceFlush must not require macOS 27 when built with -target arm64e-apple-macos14.0"
    )
    assert "TARGET_OS_OSX" in flush_block
    assert "static constexpr bool kSurfaceFlush=false;" in flush_block
    assert "if constexpr (kSurfaceFlush)" in flush_block, (
        "gSkipSurfaceFlush must gate access() under kSurfaceFlush so macOS skips the dead startup syscall"
    )

    offset_method = between(frontend, "- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {", "\n@end")
    assert "if(_dumpBound && dumpMaybe(_commandBuffer))" in offset_method, (
        "offset: must gate _dumpBound lookup and NSNumber boxing behind _dumpBound && dumpMaybe"
    )
    assert offset_method.index("if(_dumpBound && dumpMaybe(_commandBuffer))") < offset_method.index("_dumpBound[@(")


def run_sdk_tests(frontend: str, out: Path, sdk: Path) -> None:
    flush_and_skip = between(
        frontend,
        "#if (defined(__IPHONE_OS_VERSION_MIN_REQUIRED)",
        "static uint64_t flushSurfaces(",
    )
    offset_method = between(frontend, "- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {", "\n@end")

    # 1. Compile kSurfaceFlush and gSkipSurfaceFlush with the exact target triple from tools/build-support/metal.py.
    flush_mm = out / "surface_flush_check.mm"
    flush_mm.write_text(
        "#include <TargetConditionals.h>\n"
        "#include <Availability.h>\n"
        "#include <unistd.h>\n"
        "static_assert(__MAC_OS_X_VERSION_MIN_REQUIRED == 140000, \"expected macOS 14.0 min target\");\n"
        + flush_and_skip
        + "\nstatic_assert(!kSurfaceFlush, \"kSurfaceFlush must be false on IO-coherent macOS\");\n"
        "bool checkUse() { return gSkipSurfaceFlush; }\n"
    )
    subprocess.run(
        [
            "xcrun", "clang++", "-target", "arm64e-apple-macos14.0", "-isysroot", str(sdk),
            "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", "-x", "objective-c++",
            str(flush_mm),
        ],
        check=True,
    )

    # 2. Verify at runtime on host macOS that gSkipSurfaceFlush does not call access() when kSurfaceFlush is false.
    skip_mm = out / "skip_surface_flush_runtime.mm"
    skip_mm.write_text(
        "#include <TargetConditionals.h>\n"
        "#include <Availability.h>\n"
        "#include <cassert>\n"
        "#include <cstdio>\n"
        "static constexpr int F_OK = 0;\n"
        "static unsigned gAccessCalls = 0;\n"
        "static int access(const char *, int) { ++gAccessCalls; return 0; }\n"
        + flush_and_skip
        + "\nint main() {\n"
        "    static_assert(!kSurfaceFlush, \"kSurfaceFlush must be false on macOS\");\n"
        "    assert(!gSkipSurfaceFlush);\n"
        "    assert(gAccessCalls == 0);\n"
        "    (void)&access;\n"
        "    return 0;\n"
        "}\n"
    )
    skip_exe = out / "skip_surface_flush_runtime"
    subprocess.run(
        [
            "xcrun", "clang++", "-isysroot", str(sdk), "-std=c++17",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(skip_mm), "-o", str(skip_exe),
        ],
        check=True,
    )
    subprocess.run([str(skip_exe)], check=True)

    # 3. Compile and execute the production NBEncoder::offset: implementation.
    offset_mm = out / "offset_gate.mm"
    offset_mm.write_text(
        r'''
#import <Foundation/Foundation.h>
#include <cassert>
#include <cstdint>
#include <cstdio>

struct NmbEncoder {};

static bool gDrawStats = false;
static bool gDumpEnabled = false;
static unsigned gDumpMaybeCalls = 0;
static unsigned gSetOffsetCalls = 0;
static uint32_t gLastStage = 0;
static uint32_t gLastIndex = 0;
static uint64_t gLastOffset = 0;

static constexpr int kDSOffset = 0;

static bool nmb_encoder_set_buffer_offset(NmbEncoder *, uint32_t stage, uint64_t offset, uint32_t index) {
    ++gSetOffsetCalls;
    gLastStage = stage;
    gLastIndex = index;
    gLastOffset = offset;
    return true;
}

#define ENCODE(body) do { body; } while (0)

@interface SpyDict : NSMutableDictionary
@property(nonatomic, strong) NSMutableDictionary *backing;
@property(nonatomic) unsigned subscriptReads;
@end
@implementation SpyDict
- (instancetype)init {
    if ((self = [super init])) _backing = [NSMutableDictionary dictionary];
    return self;
}
- (NSUInteger)count { return _backing.count; }
- (id)objectForKey:(id)aKey { return _backing[aKey]; }
- (NSEnumerator *)keyEnumerator { return [_backing keyEnumerator]; }
- (void)setObject:(id)anObject forKey:(id<NSCopying>)aKey { _backing[aKey] = anObject; }
- (void)removeObjectForKey:(id)aKey { [_backing removeObjectForKey:aKey]; }
- (id)objectForKeyedSubscript:(id)key {
    ++_subscriptReads;
    return _backing[key];
}
@end

@interface NBCommandBuffer : NSObject
@end
@implementation NBCommandBuffer
@end

static bool dumpMaybe(NBCommandBuffer *) {
    ++gDumpMaybeCalls;
    return gDumpEnabled;
}

@interface NBEncoder : NSObject {
    @public
    NmbEncoder *_handle;
    NBCommandBuffer *_commandBuffer;
    NSMutableDictionary *_dumpBound;
    unsigned _dumpBindCalls;
}
- (BOOL)check:(bool)ok what:(const char *)what;
- (void)noteState:(int)kind key:(uint32_t)key object:(const void *)obj value:(uint64_t)val;
- (void)dumpBind:(id)what index:(NSUInteger)index stage:(uint32_t)stage;
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage;
@end

@implementation NBEncoder
- (BOOL)check:(bool)ok what:(const char *)what { (void)what; return ok ? YES : NO; }
- (void)noteState:(int)kind key:(uint32_t)key object:(const void *)obj value:(uint64_t)val {
    (void)kind; (void)key; (void)obj; (void)val;
}
- (void)dumpBind:(id)what index:(NSUInteger)index stage:(uint32_t)stage {
    ++_dumpBindCalls;
    if (!_dumpBound) _dumpBound = [NSMutableDictionary dictionary];
    _dumpBound[@(stage << 8 | (uint32_t)index)] = what ?: [NSNull null];
}
'''
        + offset_method
        + r'''
@end

int main() {
    @autoreleasepool {
        NmbEncoder fakeHandle{};
        NBEncoder *enc = [NBEncoder new];
        enc->_handle = &fakeHandle;
        enc->_commandBuffer = [NBCommandBuffer new];

        // Case 1: dump OFF and _dumpBound == nil -> zero dumpMaybe calls and zero dictionary reads.
        gDumpEnabled = false;
        [enc offset:256 index:3 stage:1];
        assert(gSetOffsetCalls == 1 && gLastStage == 1 && gLastIndex == 3 && gLastOffset == 256);
        assert(gDumpMaybeCalls == 0 && enc->_dumpBindCalls == 0 && enc->_dumpBound == nil);

        // Case 2: _dumpBound non-nil but dump OFF -> dumpMaybe short-circuits before subscript lookup.
        SpyDict *spy = [SpyDict new];
        id fakeBuf = @"buf0";
        spy[@((1u << 8) | 3u)] = @[fakeBuf, @(64)];
        enc->_dumpBound = spy;
        [enc offset:512 index:3 stage:1];
        assert(gSetOffsetCalls == 2 && gLastOffset == 512);
        assert(gDumpMaybeCalls == 1 && spy.subscriptReads == 0 && enc->_dumpBindCalls == 0);

        // Case 3: dump ON -> _dumpBound lookup runs and updates tracked offset.
        gDumpEnabled = true;
        [enc offset:1024 index:3 stage:1];
        assert(gSetOffsetCalls == 3 && gLastOffset == 1024);
        assert(gDumpMaybeCalls == 2 && spy.subscriptReads == 1 && enc->_dumpBindCalls == 1);
        NSArray *updated = spy[@((1u << 8) | 3u)];
        assert([updated isKindOfClass:[NSArray class]] && [updated[1] unsignedIntegerValue] == 1024);
    }
    std::printf("PASS: metal-frontend-fastpaths (kSurfaceFlush=false, zero startup access, offset: dump gate)\n");
    return 0;
}
'''
    )
    exe = out / "offset_gate"
    subprocess.run(
        [
            "xcrun", "clang++", "-isysroot", str(sdk), "-std=c++17", "-fobjc-arc",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(offset_mm), "-framework", "Foundation", "-o", str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)


def main() -> None:
    frontend = frontend_source()
    verify_frontend(frontend)
    if len(sys.argv) == 2 and sys.argv[1] == "--verify-frontend":
        print("PASS: metal-frontend-fastpaths (--verify-frontend)")
        return
    out, sdk = map(Path, sys.argv[1:3])
    run_sdk_tests(frontend, out, sdk)


if __name__ == "__main__":
    main()
