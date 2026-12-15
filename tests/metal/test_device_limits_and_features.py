# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify fillBaseLimits() once-guard & UB-free dispatch, runtime-queried tessellation, and VA-derived working set."""
import os
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between, frontend_source


PLUGIN_SOURCE = Path("userland/metal/macOS-DroidVM/overlay/metal/NativeAdrenoMetalPlugin.mm")
BRIDGE_RS = NATIVE_METAL / "bridge/NativeMetalObjects.rs"
BRIDGE_H = NATIVE_METAL / "bridge/NativeMetalObjects.h"


def verify_frontend(frontend: str) -> None:
    nb_device = between(frontend, "@implementation NBDeviceMethods", "\n@end")
    assert "- (const void *)limits" not in nb_device, (
        "NBDeviceMethods must not override _MTLDevice -limits with a static array"
    )
    assert "- (NSUInteger)maxVertexAmplificationCount {return 1;}" in nb_device, (
        "maxVertexAmplificationCount must be 1 while vertex amplification is unimplemented"
    )
    assert "- (BOOL)supportsVertexAmplification" not in nb_device, (
        "NBDeviceMethods must not claim supportsVertexAmplification"
    )
    for hardcoded in (
        "- (BOOL)supportsTessellation",
        "- (BOOL)supportsIndirectTessellation",
        "- (NSUInteger)maxTessellationFactor",
        "- (NSUInteger)maxComputeThreadgroupMemory",
    ):
        assert hardcoded not in nb_device, (
            f"NBDeviceMethods must not hardcode {hardcoded}; query it via installAnswers/metal2vulkan-runtime"
        )
    assert "nmb_device_working_set_bytes(gDevice)" in nb_device
    assert "nbRecommendedMaxWorkingSetSize(" in nb_device

    ws_helper = between(frontend, "static uint64_t nbRecommendedMaxWorkingSetSize(", "@interface NBDeviceMethods")
    for forbidden in ("0xE0000000", "4ull<<30", "isRenderServer", "WindowServer"):
        assert forbidden not in ws_helper, f"working-set helper must not hardcode {forbidden}"

    fill_fn = between(frontend, "static bool fillLimitByIvarField(", "static void installAnswers(")
    assert "method_getImplementation(limitsMethod)" in fill_fn
    assert "objc_getAssociatedObject(device,&filledKey)" in fill_fn
    assert "objc_setAssociatedObject(device,&filledKey" in fill_fn
    assert "((uint32_t (*)(id,SEL))imp)(device,sel)" in fill_fn
    assert "fillLimitByIvarField(" in fill_fn
    assert '"maxBufferLength"' in fill_fn

    reg_tail = between(frontend, "objc_registerClassPair(cls);", "if(gDeviceObject && iconMetalTrace())")
    assert "fillBaseLimits(gDeviceObject);" in reg_tail

    plugin = PLUGIN_SOURCE.read_text()
    assert '{"supportsVertexAmplification", (IMP)no, "B16@0:8", false},' in plugin
    assert "sharedMemoryBytes" not in plugin

    header = BRIDGE_H.read_text()
    assert "uint64_t nmb_device_working_set_bytes(const NmbDevice *);" in header

    bridge = BRIDGE_RS.read_text()
    assert "pub extern \"C\" fn nmb_device_working_set_bytes(" in bridge
    assert '("maxTessellationFactor", 0),' in bridge
    assert '("supportsTessellation", 1),' in bridge
    assert '("supportsIndirectTessellation", 1),' in bridge
    assert "PrivateCount::MaxComputeThreadgroupMemory => Ok(p.max_threadgroup_memory_length)" in bridge
    assert "VkFeature::TessellationShader" in bridge
    assert "p.description.limits.max_tessellation_generation_level" in bridge


def run_bridge_rust_test(out: Path) -> None:
    bridge = BRIDGE_RS.read_text()
    snippet = between(
        bridge,
        "const VK_MEMORY_HEAP_DEVICE_LOCAL_BIT: u32 = 1;",
        "\n/// `maxThreadsPerThreadgroup` into the caller's three words.",
    )
    bridge_rs = out / "device_limits_bridge.rs"
    bridge_rs.write_text(snippet + "\n")
    exe = out / "device_limits_bridge"
    subprocess.run(
        [
            "rustc", "--edition=2021", "-D", "warnings", "--test",
            "tests/metal/test_device_limits_bridge.rs", "-o", str(exe),
        ],
        env={**os.environ, "DEVICE_LIMITS_BRIDGE": str(bridge_rs.resolve())},
        check=True,
    )
    subprocess.run([str(exe)], check=True)


def run_sdk_tests(frontend: str, out: Path, sdk: Path) -> None:
    nb_device = between(frontend, "@implementation NBDeviceMethods", "\n@end")
    working_set_helper = between(frontend, "static uint64_t nbRecommendedMaxWorkingSetSize(", "@interface NBDeviceMethods")
    answer_helpers = between(frontend, "static std::unordered_map<SEL,uint64_t> gAnswers;", "// droidvmFamilyBlockers:")
    fill_helpers = between(frontend, "// Locate a named scalar field inside _MTLDevice's _limits", "static void installAnswers(")
    install_answers = between(frontend, "static void installAnswers(Class cls) {", "\n// With metal-flow=")

    device_methods = [
        between(nb_device, "- (NSUInteger)maxVertexAmplificationCount ", "\n- (BOOL)isLargeMRTSupported "),
        between(nb_device, "- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes ", "\n- (uint64_t)registryID "),
        between(nb_device, "- (NSUInteger)maxBufferLength ", "\n- (BOOL)hasUnifiedMemory "),
        between(nb_device, "- (void)initLimits ", "\n- (void)initFeatureQueries "),
    ]

    mm = out / "device_limits_and_features.mm"
    mm.write_text(
        r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <os/log.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

struct NmbDevice {};
static NmbDevice gDevStorage, *gDevice = &gDevStorage;
static constexpr bool kMacOS = true;
static uint64_t gMaxBufferLength = 5ull << 30;  // >= 4 GiB 64-bit value via fillLimitByIvarField
static uint64_t gRuntimeTessFactor = 64;
static uint64_t gRuntimeThreadgroupMem = 32768;
static uint64_t gRuntimeTestU32 = 12345;
static uint64_t gRuntimeTestU64 = 6ull << 30;   // >= 4 GiB 64-bit value via fillByGetter (disjoint offset)
static unsigned gTestU32GetterCalls = 0;
static unsigned gTestU64GetterCalls = 0;
static size_t gTestU32Offset = 0;
static size_t gTestU64Offset = 0;

enum { NMB_ANSWER_COUNT = 0, NMB_ANSWER_FLAG = 1, NMB_ANSWER_COUNT_ARG = 2, NMB_ANSWER_FLAG_ARG = 3, NMB_ANSWER_FLAG_SIGNED_ARG = 4 };

static uint64_t nmb_device_max_buffer_length(const NmbDevice *) { return gMaxBufferLength; }
static void GLOG(NSString *, ...) {}
#define NBLOG(...) do {} while (false)
static NSString *lastError() { return @"fixture"; }
static void noteProblem(NSString *) {}
static NSString *familyBlockers(id, SEL, NSInteger) { return @""; }

static const struct { const char *name; uint32_t kind; } kMockSelectors[] = {
    {"maxTextureWidth1D", NMB_ANSWER_COUNT},
    {"maxTextureWidth2D", NMB_ANSWER_COUNT},
    {"maxTextureHeight2D", NMB_ANSWER_COUNT},
    {"maxTextureWidth3D", NMB_ANSWER_COUNT},
    {"maxTextureDimensionCube", NMB_ANSWER_COUNT},
    {"maxTextureLayers", NMB_ANSWER_COUNT},
    {"maxColorAttachments", NMB_ANSWER_COUNT},
    {"minConstantBufferAlignmentBytes", NMB_ANSWER_COUNT},
    {"linearTextureAlignmentBytes", NMB_ANSWER_COUNT},
    {"iosurfaceTextureAlignmentBytes", NMB_ANSWER_COUNT},
    {"deviceLinearTextureAlignmentBytes", NMB_ANSWER_COUNT},
    {"deviceLinearReadOnlyTextureAlignmentBytes", NMB_ANSWER_COUNT},
    {"maxComputeThreadgroupMemory", NMB_ANSWER_COUNT},
    {"maxTessellationFactor", NMB_ANSWER_COUNT},
    {"supportsTessellation", NMB_ANSWER_FLAG},
    {"supportsIndirectTessellation", NMB_ANSWER_FLAG},
    {"maxTestU32Limit", NMB_ANSWER_COUNT},
    {"maxTestU64Limit", NMB_ANSWER_COUNT},
};

static const char *nmb_device_answer_selector(size_t index, uint32_t *kind) {
    if (index >= sizeof(kMockSelectors) / sizeof(*kMockSelectors)) return nullptr;
    if (kind) *kind = kMockSelectors[index].kind;
    return kMockSelectors[index].name;
}

static bool nmb_device_answer(const NmbDevice *, const char *name, uint64_t, uint64_t *out) {
    if (!strcmp(name, "maxTextureWidth1D") || !strcmp(name, "maxTextureWidth2D") ||
        !strcmp(name, "maxTextureHeight2D") || !strcmp(name, "maxTextureDimensionCube")) { *out = 16384; return true; }
    if (!strcmp(name, "maxTextureWidth3D") || !strcmp(name, "maxTextureLayers")) { *out = 2048; return true; }
    if (!strcmp(name, "maxColorAttachments")) { *out = 8; return true; }
    if (!strcmp(name, "minConstantBufferAlignmentBytes")) { *out = 4; return true; }
    if (!strcmp(name, "linearTextureAlignmentBytes") || !strcmp(name, "deviceLinearTextureAlignmentBytes") ||
        !strcmp(name, "deviceLinearReadOnlyTextureAlignmentBytes")) { *out = 64; return true; }
    if (!strcmp(name, "iosurfaceTextureAlignmentBytes")) { *out = 16; return true; }
    if (!strcmp(name, "maxComputeThreadgroupMemory")) { *out = gRuntimeThreadgroupMem; return true; }
    if (!strcmp(name, "maxTessellationFactor")) { *out = gRuntimeTessFactor; return true; }
    if (!strcmp(name, "supportsTessellation") || !strcmp(name, "supportsIndirectTessellation")) {
        *out = gRuntimeTessFactor >= 16 ? 1 : 0;
        return true;
    }
    if (!strcmp(name, "maxTestU32Limit")) { *out = gRuntimeTestU32; return true; }
    if (!strcmp(name, "maxTestU64Limit")) { *out = gRuntimeTestU64; return true; }
    return false;
}

'''
        + working_set_helper
        + "\nstatic void fillBaseLimits(id device);\n"
        + "@interface TestDeviceMethods : NSObject\n@end\n@implementation TestDeviceMethods\n"
        + "\n".join(device_methods)
        + "\n@end\n"
        + answer_helpers
        + "\n"
        + fill_helpers
        + "\n"
        + install_answers
        + r'''

static uint32_t testBaseU32Getter(id self, SEL) {
    ++gTestU32GetterCalls;
    Class base = objc_getClass("_MTLDevice");
    Method lm = class_getInstanceMethod(base, sel_registerName("limits"));
    const uint8_t *lim = ((const uint8_t *(*)(id, SEL))method_getImplementation(lm))(self, sel_registerName("limits"));
    uint32_t v = 0;
    memcpy(&v, lim + gTestU32Offset, 4);
    return v;
}

static NSUInteger testBaseU64Getter(id self, SEL) {
    ++gTestU64GetterCalls;
    Class base = objc_getClass("_MTLDevice");
    Method lm = class_getInstanceMethod(base, sel_registerName("limits"));
    const uint8_t *lim = ((const uint8_t *(*)(id, SEL))method_getImplementation(lm))(self, sel_registerName("limits"));
    uint64_t v = 0;
    memcpy(&v, lim + gTestU64Offset, 8);
    return (NSUInteger)v;
}

static bool findIvarFieldOffset(const char *typeEnc, size_t size, const char *fieldName, size_t *outOff, size_t *outSize) {
    if (!typeEnc || typeEnc[0] != '{') return false;
    const char *p = strchr(typeEnc, '=');
    if (!p) return false;
    ++p;
    const size_t targetLen = strlen(fieldName);
    size_t off = 0;
    while (*p && *p != '}') {
        const char *nameStart = nullptr;
        size_t nameLen = 0;
        if (*p == '"') {
            nameStart = ++p;
            while (*p && *p != '"') ++p;
            nameLen = (size_t)(p - nameStart);
            if (*p == '"') ++p;
        }
        if (!*p || *p == '}') break;
        NSUInteger fSize = 0, fAlign = 0;
        const char *next = NSGetSizeAndAlignment(p, &fSize, &fAlign);
        if (!next || next == p || !fAlign || !fSize) break;
        off = (off + fAlign - 1) & ~(size_t)(fAlign - 1);
        if (off + fSize > size) break;
        if (nameStart && nameLen == targetLen && !memcmp(nameStart, fieldName, targetLen)) {
            *outOff = off;
            *outSize = fSize;
            return true;
        }
        off += fSize;
        p = next;
    }
    return false;
}

static void checkEncoding(Class cls, Protocol *protocol, const char *selName) {
    SEL sel = sel_registerName(selName);
    Method method = class_getInstanceMethod(cls, sel);
    const char *expected = protocol_getMethodDescription(protocol, sel, YES, YES).types;
    if (!expected) expected = protocol_getMethodDescription(protocol, sel, NO, YES).types;
    assert(expected && method && strcmp(expected, method_getTypeEncoding(method)) == 0);
}

static Class buildDeviceClass(const char *name) {
    Class base = objc_getClass("_MTLDevice");
    assert(base != Nil);
    Class cls = objc_allocateClassPair(base, name, 0);
    assert(cls != Nil);
    unsigned mc = 0;
    Method *methods = class_copyMethodList([TestDeviceMethods class], &mc);
    for (unsigned i = 0; i < mc; ++i) {
        class_addMethod(cls, method_getName(methods[i]), method_getImplementation(methods[i]),
                        method_getTypeEncoding(methods[i]));
    }
    free(methods);
    gAnswers.clear();
    installAnswers(cls);
    objc_registerClassPair(cls);
    return cls;
}

int main() {
    @autoreleasepool {
        // 1. Working-set budget follows runtime-reported VA/heap size, capped cleanly by hw.memsize.
        assert(nbRecommendedMaxWorkingSetSize(320ull << 20, 12ull << 30) == (320ull << 20));
        assert(nbRecommendedMaxWorkingSetSize(0x5FFFE000ull, 12ull << 30) == 0x5FFFE000ull);
        assert(nbRecommendedMaxWorkingSetSize(0xE0000000ull, 12ull << 30) == 0xE0000000ull);
        assert(nbRecommendedMaxWorkingSetSize(4ull << 30, 12ull << 30) == (4ull << 30));
        assert(nbRecommendedMaxWorkingSetSize(4ull << 30, 16ull << 30) == (4ull << 30));
        assert(nbRecommendedMaxWorkingSetSize(8ull << 30, 4ull << 30) == (4ull << 30));
        assert(nbRecommendedMaxWorkingSetSize(0xE0000000ull, 0) == 0xE0000000ull);
        assert(nbRecommendedMaxWorkingSetSize(0, 12ull << 30) == (2ull << 30));
        assert(nbRecommendedMaxWorkingSetSize(0, 4ull << 30) == (1ull << 30));
        assert(nbRecommendedMaxWorkingSetSize(0, 0) == (256ull << 20));

        // 2. Dynamically locate _MTLDevice._limits size and field offsets from the runtime ivar layout.
        Class base = objc_getClass("_MTLDevice");
        assert(base != Nil);
        Ivar limitsIvar = class_getInstanceVariable(base, "_limits");
        assert(limitsIvar != nullptr);
        const ptrdiff_t limitsAt = ivar_getOffset(limitsIvar);
        ptrdiff_t limitsEnd = (ptrdiff_t)class_getInstanceSize(base);
        unsigned ic = 0;
        Ivar *ivars = class_copyIvarList(base, &ic);
        for (unsigned i = 0; i < ic; ++i) {
            const ptrdiff_t off = ivar_getOffset(ivars[i]);
            if (off > limitsAt && off < limitsEnd) limitsEnd = off;
        }
        free(ivars);
        const size_t limitsSize = (size_t)(limitsEnd - limitsAt);
        assert(limitsSize >= 8);

        const char *limitsEnc = ivar_getTypeEncoding(limitsIvar);
        size_t maxBufOff = 0, maxBufSize = 0;
        const bool hasMaxBufField = findIvarFieldOffset(limitsEnc, limitsSize, "maxBufferLength", &maxBufOff, &maxBufSize);
        assert(hasMaxBufField && maxBufSize == 8);

        // Attach synthetic 'I' (32-bit) and 'Q' (64-bit >= 4 GiB) base getters on _MTLDevice in this
        // test process at disjoint unused offsets inside _limits to exercise both UB-free 'I' dispatch
        // and 64-bit wide field probing independently from maxBufferLength.
        size_t u32Off = 0, u32Size = 0;
        assert(findIvarFieldOffset(limitsEnc, limitsSize, "maxIndirectBuffers", &u32Off, &u32Size) && u32Size == 4);
        size_t u64Off = 0, u64FieldSize = 0;
        assert(findIvarFieldOffset(limitsEnc, limitsSize, "maxIndirectTextures", &u64Off, &u64FieldSize) && u64FieldSize == 4);
        if (u64Off % 8 != 0) u64Off += 4;
        assert(u64Off + 8 <= limitsSize && u64Off != maxBufOff && (u64Off + 4) != u32Off && u64Off != u32Off);
        gTestU32Offset = u32Off;
        gTestU64Offset = u64Off;
        assert(class_addMethod(base, sel_registerName("maxTestU32Limit"), (IMP)testBaseU32Getter, "I16@0:8"));
        assert(class_addMethod(base, sel_registerName("maxTestU64Limit"), (IMP)testBaseU64Getter, "Q16@0:8"));

        // 3. Device A: runtime reports tessellation factor 64, threadgroup memory 32 KiB, 5 GiB & 6 GiB 64-bit limits.
        gRuntimeTessFactor = 64;
        gRuntimeThreadgroupMem = 32768;
        gMaxBufferLength = 5ull << 30;
        gRuntimeTestU64 = 6ull << 30;
        Class clsA = buildDeviceClass("NBTestLimitsDeviceTess64");
        id devA = [clsA new];
        assert(devA != nil);

        const uint8_t *limA = ((const uint8_t *(*)(id, SEL))objc_msgSend)(devA, sel_registerName("limits"));
        const ptrdiff_t atA = limA - (const uint8_t *)(__bridge const void *)devA;
        assert(limA != nullptr && atA == limitsAt);

        fillBaseLimits(devA);
        const unsigned u32CallsAfterFirst = gTestU32GetterCalls;
        const unsigned u64CallsAfterFirst = gTestU64GetterCalls;
        assert(u32CallsAfterFirst > 0 && u64CallsAfterFirst > 0);

        // Re-entry via -initLimits and direct fillBaseLimits() must be strictly no-op (zero re-probing,
        // preserving >= 4 GiB 64-bit fields even if answers change).
        gMaxBufferLength = 0xdeadbeefull;
        gRuntimeTestU64 = 0xdeadbeefull;
        ((void (*)(id, SEL))objc_msgSend)(devA, sel_registerName("initLimits"));
        fillBaseLimits(devA);
        assert(gTestU32GetterCalls == u32CallsAfterFirst);
        assert(gTestU64GetterCalls == u64CallsAfterFirst);

        auto readBaseU64 = [&](id dev, const char *selName) -> uint64_t {
            SEL sel = sel_registerName(selName);
            Method orig = class_getInstanceMethod(base, sel);
            assert(orig != nullptr);
            return ((NSUInteger (*)(id, SEL))method_getImplementation(orig))(dev, sel);
        };
        assert(readBaseU64(devA, "maxTextureWidth1D") == 16384);
        assert(readBaseU64(devA, "maxTextureWidth2D") == 16384);
        assert(readBaseU64(devA, "maxTextureHeight2D") == 16384);
        assert(readBaseU64(devA, "maxTextureWidth3D") == 2048);
        assert(readBaseU64(devA, "maxTextureDimensionCube") == 16384);
        assert(readBaseU64(devA, "maxTextureLayers") == 2048);
        assert(readBaseU64(devA, "maxColorAttachments") == 8);
        assert(readBaseU64(devA, "minConstantBufferAlignmentBytes") == 4);
        assert(readBaseU64(devA, "linearTextureAlignmentBytes") == 64);
        assert(readBaseU64(devA, "iosurfaceTextureAlignmentBytes") == 16);
        assert(readBaseU64(devA, "iosurfaceReadOnlyTextureAlignmentBytes") == 16);
        assert(readBaseU64(devA, "deviceLinearTextureAlignmentBytes") == 64);
        assert(readBaseU64(devA, "deviceLinearReadOnlyTextureAlignmentBytes") == 64);
        assert(readBaseU64(devA, "maxTessellationFactor") == 64);
        assert(readBaseU64(devA, "maxVertexAmplificationCount") == 1);
        assert(readBaseU64(devA, "maxComputeThreadgroupMemory") == 32768);

        // Verify 'I' 32-bit field and both disjoint 64-bit >= 4 GiB fields survived -initLimits re-entry intact.
        uint32_t gotU32 = 0;
        memcpy(&gotU32, limA + u32Off, 4);
        assert(gotU32 == gRuntimeTestU32);
        uint64_t gotU64 = 0;
        memcpy(&gotU64, limA + u64Off, 8);
        assert(gotU64 == (6ull << 30));
        uint64_t gotMbl = 0;
        memcpy(&gotMbl, limA + maxBufOff, 8);
        assert(gotMbl == (5ull << 30));

        // IconRendering reads 2D texture dimensions directly from [device limits] at +0x84 and +0x88.
        uint32_t w2d = 0, h2d = 0;
        memcpy(&w2d, limA + 0x84, 4);
        memcpy(&h2d, limA + 0x88, 4);
        assert(w2d == 16384 && h2d == 16384);

        // Protocol encodings and device feature queries on Device A.
        Protocol *devSPI = objc_getProtocol("MTLDeviceSPI");
        assert(devSPI != nil);
        checkEncoding(clsA, devSPI, "supportsTessellation");
        checkEncoding(clsA, devSPI, "supportsIndirectTessellation");
        checkEncoding(clsA, devSPI, "maxTessellationFactor");
        checkEncoding(clsA, devSPI, "supportsVertexAmplification");

        assert(((BOOL (*)(id, SEL))objc_msgSend)(devA, sel_registerName("supportsTessellation")) == YES);
        assert(((BOOL (*)(id, SEL))objc_msgSend)(devA, sel_registerName("supportsIndirectTessellation")) == YES);
        assert(((NSUInteger (*)(id, SEL))objc_msgSend)(devA, sel_registerName("maxTessellationFactor")) == 64);
        assert(((BOOL (*)(id, SEL))objc_msgSend)(devA, sel_registerName("supportsVertexAmplification")) == NO);
        assert(((NSUInteger (*)(id, SEL))objc_msgSend)(devA, sel_registerName("maxVertexAmplificationCount")) == 1);

        // 4. Device B: runtime reports tessellation unsupported (0) and 16 KiB threadgroup memory.
        gRuntimeTessFactor = 0;
        gRuntimeThreadgroupMem = 16384;
        gMaxBufferLength = 1ull << 30;
        gRuntimeTestU64 = 1ull << 30;
        Class clsB = buildDeviceClass("NBTestLimitsDeviceNoTess");
        id devB = [clsB new];
        assert(devB != nil);
        fillBaseLimits(devB);
        assert(((BOOL (*)(id, SEL))objc_msgSend)(devB, sel_registerName("supportsTessellation")) == NO);
        assert(((BOOL (*)(id, SEL))objc_msgSend)(devB, sel_registerName("supportsIndirectTessellation")) == NO);
        assert(((NSUInteger (*)(id, SEL))objc_msgSend)(devB, sel_registerName("maxTessellationFactor")) == 0);
        assert(readBaseU64(devB, "maxTessellationFactor") == 0);
        assert(readBaseU64(devB, "maxComputeThreadgroupMemory") == 16384);
        assert(((BOOL (*)(id, SEL))objc_msgSend)(devB, sel_registerName("supportsVertexAmplification")) == NO);
    }
    std::printf("PASS: metal-device-limits-and-features (once-guarded fillBaseLimits, runtime tessellation, VA working-set, no amplification)\n");
    return 0;
}
'''
    )
    exe = out / "device_limits_and_features"
    subprocess.run(
        [
            "xcrun", "clang++", "-isysroot", str(sdk), "-std=c++17", "-fobjc-arc",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(mm), "-framework", "Foundation", "-framework", "Metal", "-o", str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)


def main() -> None:
    frontend = frontend_source()
    verify_frontend(frontend)
    if len(sys.argv) == 2 and sys.argv[1] == "--verify-frontend":
        print("PASS: metal-device-limits-and-features (--verify-frontend)")
        return
    if len(sys.argv) == 3 and sys.argv[1] == "--bridge-rust":
        run_bridge_rust_test(Path(sys.argv[2]))
        return
    out, sdk = map(Path, sys.argv[1:3])
    run_bridge_rust_test(out)
    run_sdk_tests(frontend, out, sdk)


if __name__ == "__main__":
    main()
