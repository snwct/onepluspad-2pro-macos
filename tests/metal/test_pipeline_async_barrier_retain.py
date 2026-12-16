# SPDX-License-Identifier: MIT
"""Verify async pipeline dispatch, compute barriers, depth clip mode, and command-buffer own: fast-path."""
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between, frontend_source


def extract_method(block: str, signature: str) -> str:
    return between(block, signature, '\n}') + '\n}\n'


def verify_source_and_cache(out: Path | None) -> None:
    frontend = frontend_source()
    bridge_h = (NATIVE_METAL / 'bridge' / 'NativeMetalObjects.h').read_text()
    bridge_rs = (NATIVE_METAL / 'bridge' / 'NativeMetalObjects.rs').read_text()

    # Bridge C ABI + Rust exports
    assert 'bool nmb_compute_memory_barrier(NmbEncoder *, uint64_t scope);' in bridge_h
    assert 'bool nmb_render_set_depth_clip_mode(NmbEncoder *, uint64_t mode);' in bridge_h
    assert 'pub extern "C" fn nmb_compute_memory_barrier(' in bridge_rs
    assert 'compute(encoder)?.memory_barrier_with_scope(scope);' in bridge_rs
    assert 'pub extern "C" fn nmb_render_set_depth_clip_mode(' in bridge_rs
    assert 'render(encoder)?.set_depth_clip_mode(raw::<DepthClipMode>(mode, "depth clip mode")?)' in bridge_rs

    # Frontend compute barrier, depth clip mode, own: cache, and all 7 async pipeline methods
    compute_impl = between(frontend, '@implementation NBComputeEncoder', '\n@end')
    assert 'nmb_compute_memory_barrier(self.handle,s)' in compute_impl
    assert '- (void)memoryBarrierWithResources:' in compute_impl

    render_impl = between(frontend, '@implementation NBRenderEncoder', '\n@end')
    depth_clip = extract_method(render_impl, '- (void)setDepthClipMode:(MTLDepthClipMode)mode {')
    assert '_stateCache.updateDepthClipMode(v)' in depth_clip
    assert 'nmb_render_set_depth_clip_mode(self.handle,v)' in depth_clip

    cb_impl = between(frontend, '@implementation NBCommandBuffer', '\n@end')
    own_method = extract_method(cb_impl, '- (void)own:(id)resource {')
    disown_method = extract_method(cb_impl, '- (void)disown {')
    assert '_ownedRecent.contains(ptr)' in own_method
    assert '_ownedRecent.remember(ptr)' in own_method
    assert '_ownedRecent.clear();' in disown_method

    device_impl = between(frontend, '@implementation NBDeviceMethods', '\n@end')
    descriptor_async_sigs = [
        '- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d completionHandler:',
        '- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options',
        '- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options',
        '- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:',
        '- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options',
    ]
    function_async_sigs = [
        '- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:',
        '- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options',
    ]
    for sig in descriptor_async_sigs:
        body = extract_method(device_impl, sig)
        assert 'snapshot=[d copy];' in body, f'Missing descriptor copy in {sig}'
        assert 'dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),' in body, f'Not async: {sig}'
        assert 'if(handler)handler(' in body, f'Missing nil handler guard in {sig}'
    for sig in function_async_sigs:
        body = extract_method(device_impl, sig)
        assert 'dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),' in body, f'Not async: {sig}'
        assert 'if(handler)handler(' in body, f'Missing nil handler guard in {sig}'

    # Concurrent async pipeline compilation thread-safety checks (atomic gZeroRest, dispatch_once lastProgram).
    assert 'static std::atomic<unsigned> gZeroRest{0};' in frontend
    assert 'gZeroRest.fetch_add(1,std::memory_order_relaxed);' in frontend
    assert 'dispatch_once(&lastProgramOnce,' in frontend

    if out is None:
        return

    # Pure-C++ ASan+UBSan unit test for OwnResourceCache
    cpp_src = out / 'test_own_resource_cache.cpp'
    cpp_src.write_text(r'''
#include "OwnResourceCache.h"
#include <assert.h>
#include <stdint.h>

int main() {
    OwnResourceCache cache;
    assert(cache.count == 0);
    assert(!cache.contains(nullptr));
    cache.remember(nullptr);
    assert(cache.count == 0);

    int objs[24] = {};
    for (int i = 0; i < 16; ++i) {
        assert(!cache.contains(&objs[i]));
        cache.remember(&objs[i]);
        assert(cache.contains(&objs[i]));
        // Duplicate remember must not consume a second slot.
        cache.remember(&objs[i]);
        assert(cache.count == static_cast<uint32_t>(i + 1));
    }

    // All 16 entries hit.
    for (int i = 0; i < 16; ++i)
        assert(cache.contains(&objs[i]));

    // Inserting 17th evicts slot 0 (FIFO ring) and preserves 1..15.
    cache.remember(&objs[16]);
    assert(cache.count == OwnResourceCache::kCapacity);
    assert(!cache.contains(&objs[0]));
    assert(cache.contains(&objs[16]));
    for (int i = 1; i < 16; ++i)
        assert(cache.contains(&objs[i]));

    // Re-inserting evicted entry 0 evicts slot 1.
    cache.remember(&objs[0]);
    assert(cache.contains(&objs[0]));
    assert(!cache.contains(&objs[1]));

    // Clear resets everything.
    cache.clear();
    assert(cache.count == 0 && cache.cursor == 0);
    assert(!cache.contains(&objs[0]));
    assert(!cache.contains(&objs[16]));
    cache.remember(&objs[0]);
    assert(cache.count == 1 && cache.contains(&objs[0]));
    return 0;
}
''')
    cpp_exe = out / 'test-own-resource-cache'
    subprocess.run([
        'c++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
        '-I', str(NATIVE_METAL), str(cpp_src), '-o', str(cpp_exe),
    ], check=True)
    subprocess.run([str(cpp_exe)], check=True)


def run_macos_objc_tests(out: Path, sdk: Path) -> None:
    frontend = frontend_source()
    compute_impl = between(frontend, '@implementation NBComputeEncoder', '\n@end')
    render_impl = between(frontend, '@implementation NBRenderEncoder', '\n@end')
    cb_impl = between(frontend, '@implementation NBCommandBuffer', '\n@end')
    device_impl = between(frontend, '@implementation NBDeviceMethods', '\n@end')

    compute_barriers = (
        extract_method(compute_impl, '- (void)memoryBarrierWithScope:(MTLBarrierScope)s {')
        + extract_method(compute_impl, '- (void)memoryBarrierWithResources:')
    )
    render_depth_clip = extract_method(render_impl, '- (void)setDepthClipMode:(MTLDepthClipMode)mode {')
    cb_own_disown = (
        extract_method(cb_impl, '- (void)own:(id)resource {')
        + extract_method(cb_impl, '- (void)disown {')
    )
    async_methods = ''.join([
        extract_method(device_impl, '- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d completionHandler:'),
        extract_method(device_impl, '- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options'),
        extract_method(device_impl, '- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options'),
        extract_method(device_impl, '- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:'),
        extract_method(device_impl, '- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options'),
        extract_method(device_impl, '- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:'),
        extract_method(device_impl, '- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options'),
    ])

    program = out / 'test_pipeline_async_barrier_retain.mm'
    program.write_text('''
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#include <pthread.h>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <vector>

#include "OwnResourceCache.h"
#include "RenderStateCache.h"

struct NmbEncoder { int tag; };

static std::vector<uint64_t> gComputeBarriers;
static std::vector<uint64_t> gDepthClipModes;
static bool gDrawStats = false;
static unsigned gLateUses = 0;

static void noteLateUse() { ++gLateUses; }

static bool nmb_compute_memory_barrier(NmbEncoder *enc, uint64_t scope) {
    assert(enc != nullptr);
    gComputeBarriers.push_back(scope);
    return true;
}

static bool nmb_render_set_depth_clip_mode(NmbEncoder *enc, uint64_t mode) {
    assert(enc != nullptr);
    gDepthClipModes.push_back(mode);
    return mode <= 1u;
}

#define ENCODE(body) do { body; } while (false)

static constexpr int kDSOther = 0;

// Counting wrapper matching the NSMutableSet interface used by -own: / -disown
@interface CountingOwnerSet : NSObject <NSFastEnumeration> {
@public
    NSMutableSet *_backing;
    unsigned _addCalls;
    unsigned _countCalls;
}
@end
@implementation CountingOwnerSet
- (instancetype)init {
    if ((self = [super init])) {
        _backing = [NSMutableSet set];
    }
    return self;
}
- (NSUInteger)count {
    ++_countCalls;
    return _backing.count;
}
- (void)addObject:(id)obj {
    ++_addCalls;
    [_backing addObject:obj];
}
- (void)removeAllObjects {
    [_backing removeAllObjects];
}
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)state
                                  objects:(id __unsafe_unretained _Nullable [_Nonnull])buffer
                                    count:(NSUInteger)len {
    return [_backing countByEnumeratingWithState:state objects:buffer count:len];
}
@end

@interface NBObject : NSObject {
@public
    int _holdCount;
    BOOL _returnLate;
}
- (BOOL)purgeHold:(BOOL)hold;
@end
@implementation NBObject
- (BOOL)purgeHold:(BOOL)hold {
    if (hold) {
        ++_holdCount;
        return _returnLate;
    }
    --_holdCount;
    return NO;
}
@end

@interface NBBuffer : NBObject
@end
@implementation NBBuffer
@end

@interface NBTexture : NBObject
@end
@implementation NBTexture
@end

@interface NBIndirectCommandBuffer : NBObject
@end
@implementation NBIndirectCommandBuffer
@end

@interface NBCommandBuffer : NBObject {
@private
    OwnResourceCache _ownedRecent;
@public
    CountingOwnerSet *_resourceOwners;
    NSMutableArray<NSString *> *_refusals;
}
- (void)own:(id)resource;
- (void)disown;
- (void)refuse:(NSString *)what;
@end
@implementation NBCommandBuffer
- (instancetype)init {
    if ((self = [super init])) {
        _resourceOwners = [CountingOwnerSet new];
        _refusals = [NSMutableArray array];
    }
    return self;
}
- (void)refuse:(NSString *)what {
    [_refusals addObject:what];
}
''' + cb_own_disown + '''
@end

@interface NBEncoder : NSObject
@property(nonatomic) NmbEncoder *handle;
@property(nonatomic, strong) NBCommandBuffer *commandBuffer;
@property(nonatomic) unsigned checkCalls;
@property(nonatomic) unsigned checkFailures;
- (bool)check:(bool)ok what:(const char *)what;
- (void)noteState:(int)kind key:(uint32_t)key object:(const void *)obj value:(uint64_t)value;
@end
@implementation NBEncoder
- (bool)check:(bool)ok what:(const char *)what {
    (void)what;
    ++_checkCalls;
    if (!ok) {
        ++_checkFailures;
        [_commandBuffer refuse:@"bridge error"];
    }
    return ok;
}
- (void)noteState:(int)kind key:(uint32_t)key object:(const void *)obj value:(uint64_t)value {
    (void)kind; (void)key; (void)obj; (void)value;
}
@end

@interface NBComputeEncoder : NBEncoder
@end
@implementation NBComputeEncoder
''' + compute_barriers + '''
@end

@interface NBRenderEncoder : NBEncoder {
@public
    RenderStateCache _stateCache;
}
@end
@implementation NBRenderEncoder
''' + render_depth_clip + '''
@end

// Mock device exercising all 7 production async completionHandler: implementations
@interface NBDeviceMethods : NSObject {
@public
    dispatch_semaphore_t _gate;
    std::atomic<bool> _failNext;
    std::atomic<unsigned> _buildCount;
    pthread_t _lastBuildThread;
    NSString *_lastLabel;
    MTLPipelineOption _lastOptions;
    id _lastFunction;
}
@end
@implementation NBDeviceMethods
- (instancetype)init {
    if ((self = [super init])) {
        _gate = dispatch_semaphore_create(0);
        _failNext.store(false);
        _buildCount.store(0);
        _lastBuildThread = nullptr;
        _lastOptions = MTLPipelineOptionNone;
    }
    return self;
}
- (id)waitAndRecordLabel:(NSString *)label options:(MTLPipelineOption)options function:(id)fn
              reflection:(id __autoreleasing *)reflection error:(NSError * __autoreleasing *)error {
    // Wait until caller thread has returned and mutated its original descriptor!
    assert(dispatch_semaphore_wait(_gate, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    _lastBuildThread = pthread_self();
    _lastLabel = [label copy];
    _lastOptions = options;
    _lastFunction = fn;
    ++_buildCount;
    if (_failNext.exchange(false)) {
        if (reflection) *reflection = nil;
        if (error) *error = [NSError errorWithDomain:@"test" code:42 userInfo:nil];
        return nil;
    }
    if (reflection && options != MTLPipelineOptionNone) *reflection = (id)@"mock-reflection";
    if (error) *error = nil;
    return (id)[NSString stringWithFormat:@"state:%@", label ?: @"fn"];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error {
    id refl = nil;
    id st = [self waitAndRecordLabel:d.label options:options function:nil reflection:&refl error:error];
    if (reflection) *reflection = (MTLComputePipelineReflection *)refl;
    return (id<MTLComputePipelineState>)st;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLRenderPipelineReflection **)reflection
                                                                 error:(NSError **)error {
    id refl = nil;
    id st = [self waitAndRecordLabel:d.label options:options function:nil reflection:&refl error:error];
    if (reflection) *reflection = (MTLRenderPipelineReflection *)refl;
    return (id<MTLRenderPipelineState>)st;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                                             error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error {
    id refl = nil;
    id st = [self waitAndRecordLabel:d.label options:options function:nil reflection:&refl error:error];
    if (reflection) *reflection = (MTLRenderPipelineReflection *)refl;
    return (id<MTLRenderPipelineState>)st;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                                             error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:function options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    id refl = nil;
    id st = [self waitAndRecordLabel:@"by-function" options:options function:function reflection:&refl error:error];
    if (reflection) *reflection = (MTLComputePipelineReflection *)refl;
    return (id<MTLComputePipelineState>)st;
}
''' + async_methods + '''
@end

static void testCommandBufferOwnFastPath() {
    NBCommandBuffer *cb = [NBCommandBuffer new];
    // nil is safely ignored
    [cb own:nil];
    assert(cb->_resourceOwners->_addCalls == 0);

    // Repeated binds of the same resource hit the inline fast path after the first miss.
    NBBuffer *b0 = [NBBuffer new];
    b0->_returnLate = YES;
    for (int i = 0; i < 100; ++i)
        [cb own:b0];
    assert(cb->_resourceOwners->_addCalls == 1);
    assert(b0->_holdCount == 1);
    assert(gLateUses == 1);

    // Bind 23 more distinct resources (total 24 > 16 cache capacity).
    NSMutableArray<NBBuffer *> *extras = [NSMutableArray array];
    for (int i = 1; i < 24; ++i) {
        NBBuffer *b = [NBBuffer new];
        [extras addObject:b];
        [cb own:b];
        [cb own:b];  // immediate fast-path hit
        assert(b->_holdCount == 1);
    }
    assert(cb->_resourceOwners->_addCalls == 24);
    assert(cb->_resourceOwners->_backing.count == 24);

    // b0 was evicted from the 16-slot ring, so re-owning falls through to _resourceOwners
    // WITHOUT double-calling purgeHold:YES, and re-caches b0 for subsequent binds.
    [cb own:b0];
    assert(cb->_resourceOwners->_addCalls == 25);
    assert(b0->_holdCount == 1);
    assert(gLateUses == 1);
    [cb own:b0];  // fast-path hit again!
    assert(cb->_resourceOwners->_addCalls == 25);

    // disown drops all holds and clears the inline cache.
    [cb disown];
    assert(b0->_holdCount == 0);
    for (NBBuffer *b in extras)
        assert(b->_holdCount == 0);
    assert(cb->_resourceOwners->_backing.count == 0);

    // Re-owning after disown misses the cache and re-acquires the hold.
    b0->_returnLate = NO;
    [cb own:b0];
    assert(cb->_resourceOwners->_addCalls == 26);
    assert(b0->_holdCount == 1);
    [cb disown];
    assert(b0->_holdCount == 0);
}

static void testComputeBarriersAndDepthClip() {
    NmbEncoder encHandle{1};
    NBCommandBuffer *cb = [NBCommandBuffer new];

    NBComputeEncoder *ce = [NBComputeEncoder new];
    ce.handle = &encHandle;
    ce.commandBuffer = cb;

    gComputeBarriers.clear();
    [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
    [ce memoryBarrierWithScope:MTLBarrierScopeTextures];
    [ce memoryBarrierWithScope:(MTLBarrierScopeBuffers | MTLBarrierScopeTextures)];
    assert(gComputeBarriers.size() == 3);
    assert(gComputeBarriers[0] == MTLBarrierScopeBuffers);
    assert(gComputeBarriers[1] == MTLBarrierScopeTextures);
    assert(gComputeBarriers[2] == (MTLBarrierScopeBuffers | MTLBarrierScopeTextures));

    // memoryBarrierWithResources:count:
    [ce memoryBarrierWithResources:nullptr count:0];
    assert(gComputeBarriers.size() == 3 && cb->_refusals.count == 0);

    NBBuffer *buf = [NBBuffer new];
    NBTexture *tex = [NBTexture new];
    NBIndirectCommandBuffer *icb = [NBIndirectCommandBuffer new];
    id<MTLResource> oneBuf[1] = { (id<MTLResource>)buf };
    [ce memoryBarrierWithResources:oneBuf count:1];
    assert(gComputeBarriers.size() == 4 && gComputeBarriers.back() == MTLBarrierScopeBuffers);
    assert(buf->_holdCount == 1);

    id<MTLResource> oneTex[1] = { (id<MTLResource>)tex };
    [ce memoryBarrierWithResources:oneTex count:1];
    assert(gComputeBarriers.size() == 5 && gComputeBarriers.back() == MTLBarrierScopeTextures);
    assert(tex->_holdCount == 1);

    id<MTLResource> mixed[3] = { (id<MTLResource>)buf, (id<MTLResource>)tex, (id<MTLResource>)icb };
    [ce memoryBarrierWithResources:mixed count:3];
    assert(gComputeBarriers.size() == 6 && gComputeBarriers.back() == (MTLBarrierScopeBuffers | MTLBarrierScopeTextures));
    assert(icb->_holdCount == 1);

    // Invalid inputs refuse cleanly without emitting barriers.
    [ce memoryBarrierWithResources:nullptr count:1];
    assert(gComputeBarriers.size() == 6 && cb->_refusals.count == 1);
    id<MTLResource> foreign[1] = { (id<MTLResource>)[NSObject new] };
    [ce memoryBarrierWithResources:foreign count:1];
    assert(gComputeBarriers.size() == 6 && cb->_refusals.count == 2);

    // NBRenderEncoder -setDepthClipMode:
    NBRenderEncoder *re = [NBRenderEncoder new];
    re.handle = &encHandle;
    re.commandBuffer = cb;

    gDepthClipModes.clear();
    // Default is Clip (0): redundant initial set is deduplicated.
    [re setDepthClipMode:MTLDepthClipModeClip];
    assert(gDepthClipModes.empty());
    // Transition to Clamp (1) forwards once and deduplicates repeat.
    [re setDepthClipMode:MTLDepthClipModeClamp];
    [re setDepthClipMode:MTLDepthClipModeClamp];
    assert(gDepthClipModes.size() == 1 && gDepthClipModes[0] == MTLDepthClipModeClamp);
    // Out-of-range forwards (and bridge fails it) without corrupting cached Clamp state.
    [re setDepthClipMode:(MTLDepthClipMode)99];
    assert(gDepthClipModes.size() == 2 && gDepthClipModes[1] == 99 && re.checkFailures == 1);
    [re setDepthClipMode:MTLDepthClipModeClamp];
    assert(gDepthClipModes.size() == 2);
    // Back to Clip (0) forwards once.
    [re setDepthClipMode:MTLDepthClipModeClip];
    assert(gDepthClipModes.size() == 3 && gDepthClipModes[2] == MTLDepthClipModeClip);

    [cb disown];
}

static void testAllSevenAsyncPipelines() {
    NBDeviceMethods *dev = [NBDeviceMethods new];
    const pthread_t caller = pthread_self();

    // 1. newComputePipelineStateWithDescriptor:completionHandler:
    {
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
        d.label = @"compute-short";
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = nil;
        __block NSError *gotErr = nil;
        [dev newComputePipelineStateWithDescriptor:d completionHandler:^(id<MTLComputePipelineState> st, NSError *err) {
            gotState = st; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        // Mutate caller's descriptor BEFORE unblocking worker thread!
        d.label = @"mutated-compute-short";
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert([dev->_lastLabel isEqualToString:@"compute-short"]);
        assert([(NSString *)gotState isEqualToString:@"state:compute-short"] && gotErr == nil);
    }

    // 2. newComputePipelineStateWithDescriptor:options:completionHandler:
    {
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
        d.label = @"compute-refl";
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = nil, gotRefl = nil;
        __block NSError *gotErr = nil;
        [dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionBindingInfo
                                 completionHandler:^(id<MTLComputePipelineState> st, MTLComputePipelineReflection *refl, NSError *err) {
            gotState = st; gotRefl = refl; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        d.label = @"mutated-compute-refl";
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert([dev->_lastLabel isEqualToString:@"compute-refl"]);
        assert(dev->_lastOptions == MTLPipelineOptionBindingInfo);
        assert([(NSString *)gotState isEqualToString:@"state:compute-refl"]);
        assert([(NSString *)gotRefl isEqualToString:@"mock-reflection"] && gotErr == nil);
    }

    // 3. newRenderPipelineStateWithTileDescriptor:options:completionHandler:
    {
        MTLTileRenderPipelineDescriptor *d = [MTLTileRenderPipelineDescriptor new];
        d.label = @"tile-refl";
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = nil, gotRefl = nil;
        __block NSError *gotErr = nil;
        [dev newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo
                                    completionHandler:^(id<MTLRenderPipelineState> st, MTLRenderPipelineReflection *refl, NSError *err) {
            gotState = st; gotRefl = refl; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        d.label = @"mutated-tile-refl";
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert([dev->_lastLabel isEqualToString:@"tile-refl"]);
        assert([(NSString *)gotState isEqualToString:@"state:tile-refl"]);
        assert([(NSString *)gotRefl isEqualToString:@"mock-reflection"] && gotErr == nil);
    }

    // 4. newRenderPipelineStateWithDescriptor:completionHandler:
    {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.label = @"render-short";
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = nil;
        __block NSError *gotErr = nil;
        [dev newRenderPipelineStateWithDescriptor:d completionHandler:^(id<MTLRenderPipelineState> st, NSError *err) {
            gotState = st; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        d.label = @"mutated-render-short";
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert([dev->_lastLabel isEqualToString:@"render-short"]);
        assert([(NSString *)gotState isEqualToString:@"state:render-short"] && gotErr == nil);
    }

    // 5. newRenderPipelineStateWithDescriptor:options:completionHandler: (plus error propagation)
    {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.label = @"render-fail";
        dev->_failNext.store(true);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = (id)@"sentinel", gotRefl = (id)@"sentinel";
        __block NSError *gotErr = nil;
        [dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionBindingInfo
                                completionHandler:^(id<MTLRenderPipelineState> st, MTLRenderPipelineReflection *refl, NSError *err) {
            gotState = st; gotRefl = refl; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        d.label = @"mutated-render-fail";
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert([dev->_lastLabel isEqualToString:@"render-fail"]);
        assert(gotState == nil && gotRefl == nil && gotErr != nil && gotErr.code == 42);
    }

    // 6. newComputePipelineStateWithFunction:completionHandler:
    {
        id<MTLFunction> fn = (id<MTLFunction>)[NSObject new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = nil;
        __block NSError *gotErr = nil;
        [dev newComputePipelineStateWithFunction:fn completionHandler:^(id<MTLComputePipelineState> st, NSError *err) {
            gotState = st; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert(dev->_lastFunction == fn);
        assert([(NSString *)gotState isEqualToString:@"state:by-function"] && gotErr == nil);
    }

    // 7. newComputePipelineStateWithFunction:options:completionHandler: + nil handler safety
    {
        id<MTLFunction> fn = (id<MTLFunction>)[NSObject new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id gotState = nil, gotRefl = nil;
        __block NSError *gotErr = nil;
        [dev newComputePipelineStateWithFunction:fn options:MTLPipelineOptionBindingInfo
                               completionHandler:^(id<MTLComputePipelineState> st, MTLComputePipelineReflection *refl, NSError *err) {
            gotState = st; gotRefl = refl; gotErr = err;
            dispatch_semaphore_signal(done);
        }];
        dispatch_semaphore_signal(dev->_gate);
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(!pthread_equal(dev->_lastBuildThread, caller));
        assert([(NSString *)gotRefl isEqualToString:@"mock-reflection"] && gotErr == nil);

        // Nil handler must not crash.
        const unsigned before = dev->_buildCount.load();
        [dev newRenderPipelineStateWithDescriptor:[MTLRenderPipelineDescriptor new] completionHandler:nil];
        dispatch_semaphore_signal(dev->_gate);
        for (int i = 0; i < 500 && dev->_buildCount.load() == before; ++i)
            usleep(1000);
        assert(dev->_buildCount.load() == before + 1);
    }
}

int main() {
    @autoreleasepool {
        testCommandBufferOwnFastPath();
        testComputeBarriersAndDepthClip();
        testAllSevenAsyncPipelines();
    }
    return 0;
}
''')
    exe = out / 'pipeline-async-barrier-retain'
    subprocess.run([
        'xcrun', 'clang++', '-isysroot', str(sdk), '-std=c++17', '-fobjc-arc',
        '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
        '-I', str(NATIVE_METAL), str(program),
        '-framework', 'Foundation', '-framework', 'Metal', '-o', str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)


if sys.argv[1:2] == ['--verify-frontend']:
    verify_source_and_cache(Path(sys.argv[2]) if len(sys.argv) > 2 else None)
    sys.exit(0)

out, sdk = map(Path, sys.argv[1:])
verify_source_and_cache(out)
run_macos_objc_tests(out, sdk)
