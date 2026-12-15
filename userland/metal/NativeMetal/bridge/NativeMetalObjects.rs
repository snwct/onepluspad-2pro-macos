// SPDX-License-Identifier: MIT
//! The bridge's Metal objects behind a C ABI (NativeMetalObjects.h): the metal2vulkan runtime's device, resources, states, queues,
//! command buffers and encoders as boxed handles for the Objective-C frontend. Raw Metal enumerations go through the runtime's own
//! checked conversions; a value it does not know fails the call (never a substitute). Failures leave their reason in a per-thread
//! string, and no call unwinds into C.

use metal2vulkan::bind::{ArgumentBufferLayout, ArgumentDescriptor, ArgumentType, SamplerDescriptor};
use metal2vulkan::reflection::{ArrayType, PointerType, StructMember, StructType, TypeDetail};
use metal2vulkan::metal::state::{DepthStencilDescriptor, StencilDescriptor};
use metal2vulkan::library::{FunctionConstantValue, FunctionConstantValues};
use metal2vulkan::metal::{
    BindingAccess, BlendFactor, BlendOperation, ColorWriteMask, CompareFunction, CullMode, DataType, IndexType, PixelFormat, PrimitiveTopologyClass,
    PrimitiveType, RenderStages, ResourceUsage, SamplerAddressMode, SamplerBorderColor, SamplerMinMagFilter, SamplerMipFilter, StencilOperation, TextureType,
    TessellationControlPointIndexType, TessellationFactorFormat, TessellationFactorStepFunction, TessellationPartitionMode, TextureSwizzle,
    TextureSwizzleChannels, TextureUsage,
    TriangleFillMode, VertexFormat, VertexStepFunction, Winding,
};
use metal2vulkan::pipeline::{
    ColorAttachmentDescriptor, ComputePipelineDescriptor, LinkedFunction, LinkedFunctions, RenderPipelineDescriptor, StageSource,
    TessellationDescriptor, TileRenderPipelineDescriptor, VertexAttributeDescriptor, VertexBufferLayoutDescriptor, VertexDescriptor,
};
use metal2vulkan_runtime::{
    BinaryArchive, BinaryArchiveDescriptor, BlitCommandEncoder, Error as RuntimeError, FamilyRow, FeatureRow, GpuFamily, MemoryKind, RowState, BlitOption, Buffer, ClearColor, CommandBuffer, CommandQueue, ComputeCommandEncoder,
    ComputePipelineState, Deallocator, DebugMessage, DepthStencilState, Device, DeviceOptions, MessageSeverity, MessageSink, Event, EventRef, Fence, Function, Heap, HeapDescriptor, HeapType, HostMemory, IoSurfacePlane, IoSurfaceYCbCr, Library, LoadAction, SurfaceYCbCrMatrix,
    Origin, PipelineOption, PipelineOptions, PurgeableState, PrivateCount, PrivateFlag, PrivateProperties, MAX_COLOR_ATTACHMENTS, Region, RenderCommandEncoder, RenderPassDescriptor, RenderPipelineState, ResourceOptions,
    SamplerState, ScissorRect, SharedEvent, SharedEventListener, Size, StoreAction, StoreActionOptions, Texture, TextureDescriptor, Viewport, VisibilityResultMode,
};
use crate::purge::{Cause, Purge, Resource};
use std::cell::RefCell;
use std::ffi::{c_char, c_void, CStr};
use std::path::PathBuf;
use std::ptr::NonNull;
use std::time::Duration;
use metal2vulkan_runtime::{CommandBufferError, FailureOrigin, MultisampleDepthResolveFilter, MultisampleStencilResolveFilter};
use metal2vulkan_runtime::{ArgumentEncoder, ResourceRef};
use metal2vulkan_runtime::{IndirectCommandBuffer, IndirectCommandBufferDescriptor, IndirectComputeCommand, IndirectRenderCommand};
use metal2vulkan::metal::{BarrierScope, IndirectCommandType};

thread_local! {
    static LAST: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
    static LAST_DEVICE_OOM: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// The system allocator, counting the bytes and blocks it holds for the bridge and the runtime (nmb_heap_counts): what of a process's
/// malloc'd memory is the runtime's, against Turnip's, the frontend's and the system's.
struct CountedSystem;

static HEAP_BYTES: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);
static HEAP_BLOCKS: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);

fn heap_add(bytes: isize, blocks: isize) {
    use std::sync::atomic::Ordering::Relaxed;
    HEAP_BYTES.fetch_add(bytes, Relaxed);
    HEAP_BLOCKS.fetch_add(blocks, Relaxed);
}

// SAFETY: each call is the system allocator's own; the counts and the samples change only for what it did, and a free's sample goes
// before the block does (another thread's allocation of the same address samples after it).
unsafe impl std::alloc::GlobalAlloc for CountedSystem {
    unsafe fn alloc(&self, layout: std::alloc::Layout) -> *mut u8 {
        let ptr = unsafe { std::alloc::System.alloc(layout) };
        if !ptr.is_null() {
            heap_add(layout.size() as isize, 1);
            heap_sites::allocated(ptr, layout.size());
        }
        ptr
    }
    unsafe fn alloc_zeroed(&self, layout: std::alloc::Layout) -> *mut u8 {
        let ptr = unsafe { std::alloc::System.alloc_zeroed(layout) };
        if !ptr.is_null() {
            heap_add(layout.size() as isize, 1);
            heap_sites::allocated(ptr, layout.size());
        }
        ptr
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: std::alloc::Layout) {
        heap_sites::freed(ptr);
        unsafe { std::alloc::System.dealloc(ptr, layout) };
        heap_add(-(layout.size() as isize), -1);
    }
    unsafe fn realloc(&self, ptr: *mut u8, layout: std::alloc::Layout, new_size: usize) -> *mut u8 {
        heap_sites::freed(ptr);
        let moved = unsafe { std::alloc::System.realloc(ptr, layout, new_size) };
        if !moved.is_null() {
            heap_add(new_size as isize - layout.size() as isize, 0);
            heap_sites::allocated(moved, new_size);
        }
        moved
    }
}

/// Sampled heap sites (nmb_heap_sampling, nmb_heap_sites), a diagnostic the client memory file turns on: once on, about one allocation
/// in each INTERVAL bytes a thread allocates keeps its call stack (the frame-pointer chain) and stands for INTERVAL bytes (or its own
/// size, if larger) until it is freed, so a site's live samples estimate what that call stack holds. Nothing here allocates: fixed
/// tables under a spin lock, and a bitmap of the sampled addresses that lets every other free pass without the lock.
mod heap_sites {
    use std::cell::{Cell, UnsafeCell};
    use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering::{Acquire, Relaxed, Release}};

    pub const INTERVAL: usize = 32 << 10;
    pub const FRAMES: usize = 12;
    const SLOTS: usize = 1 << 16;
    const SITES: usize = 1 << 12;
    const BITS: usize = 1 << 21;
    const EMPTY: usize = 0;
    const GONE: usize = usize::MAX;

    static ON: AtomicBool = AtomicBool::new(false);
    /// Whether a sample was ever kept: frees look at the bitmap only then.
    static KEPT: AtomicBool = AtomicBool::new(false);
    static LOCK: AtomicBool = AtomicBool::new(false);
    /// Which of the two tables and bitmaps is current (a rebuild fills the other one, then flips this).
    static CURRENT: AtomicUsize = AtomicUsize::new(0);
    static MAPS: [[AtomicU64; BITS / 64]; 2] = [const { [const { AtomicU64::new(0) }; BITS / 64] }; 2];

    #[derive(Clone, Copy)]
    struct Slot {
        ptr: usize,
        site: u32,
        weight: u32,
    }
    #[derive(Clone, Copy)]
    pub struct Site {
        pub hash: u64,
        pub frames: [usize; FRAMES],
        pub bytes: u64,
        pub count: u64,
    }
    struct Tables {
        slots: [[Slot; SLOTS]; 2],
        /// Live samples and tombstones in the current slots.
        live: usize,
        gone: usize,
        sites: [Site; SITES],
    }
    struct Shared(UnsafeCell<Tables>);
    // SAFETY: only reached under LOCK.
    unsafe impl Sync for Shared {}
    const NO_SLOT: Slot = Slot { ptr: EMPTY, site: 0, weight: 0 };
    const NO_SITE: Site = Site { hash: 0, frames: [0; FRAMES], bytes: 0, count: 0 };
    static TABLES: Shared = Shared(UnsafeCell::new(Tables {
        slots: [[NO_SLOT; SLOTS]; 2],
        live: 0,
        gone: 0,
        sites: [NO_SITE; SITES],
    }));

    thread_local! {
        static UNTIL: Cell<usize> = const { Cell::new(INTERVAL) };
    }

    pub fn turn_on() {
        ON.store(true, Relaxed);
    }

    fn mix(value: usize) -> usize {
        let x = (value as u64 ^ (value as u64 >> 29)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
        (x ^ (x >> 32)) as usize
    }

    fn with_tables<R>(f: impl FnOnce(&mut Tables) -> R) -> R {
        while LOCK.compare_exchange_weak(false, true, Acquire, Relaxed).is_err() {
            std::hint::spin_loop();
        }
        // SAFETY: LOCK is held.
        let r = f(unsafe { &mut *TABLES.0.get() });
        LOCK.store(false, Release);
        r
    }

    /// The return addresses of the frame-pointer chain above the allocator's frames, their pointer authentication codes stripped.
    #[inline(never)]
    fn walk() -> [usize; FRAMES] {
        let mut out = [0; FRAMES];
        #[cfg(target_arch = "aarch64")]
        {
            let mut fp: usize;
            // SAFETY: reads this thread's frame pointer register.
            unsafe { std::arch::asm!("mov {}, x29", out(reg) fp) };
            let (mut at, mut skip) = (0, 2);
            while fp != 0 && fp & 7 == 0 && at < FRAMES {
                // SAFETY: a frame record of this thread's stack: the chain rises within it.
                let (next, ret) = unsafe { (*(fp as *const usize), *((fp + 8) as *const usize)) };
                if skip > 0 {
                    skip -= 1;
                } else {
                    out[at] = ret & 0x0000_007f_ffff_ffff;
                    at += 1;
                }
                if next <= fp || next - fp > 1 << 20 {
                    break;
                }
                fp = next;
            }
        }
        out
    }

    pub fn allocated(ptr: *mut u8, size: usize) {
        if !ON.load(Relaxed) {
            return;
        }
        let take = UNTIL.with(|until| {
            let left = until.get();
            let take = size >= left;
            until.set(if take { INTERVAL } else { left - size });
            take
        });
        if take {
            keep(ptr as usize, size);
        }
    }

    fn keep(ptr: usize, size: usize) {
        let frames = walk();
        let hash = frames.iter().fold(0xcbf2_9ce4_8422_2325u64, |h, &f| (h ^ f as u64).wrapping_mul(0x100_0000_01b3)) | 1;
        let weight = size.max(INTERVAL).min(u32::MAX as usize) as u32;
        with_tables(|t| {
            if (t.live + t.gone) * 2 > SLOTS {
                rebuild(t);
            }
            if t.live * 2 > SLOTS {
                return;
            }
            // Its site (the last one stands for every stack past the table).
            let mut site = (hash as usize) % (SITES - 1);
            for _ in 0..SITES - 1 {
                let s = &mut t.sites[site];
                if s.hash == hash || s.hash == 0 {
                    break;
                }
                site = (site + 1) % (SITES - 1);
            }
            if t.sites[site].hash != hash && t.sites[site].hash != 0 {
                site = SITES - 1;
            }
            if t.sites[site].hash == 0 {
                t.sites[site].hash = hash;
                t.sites[site].frames = frames;
            }
            t.sites[site].bytes += weight as u64;
            t.sites[site].count += 1;
            let current = CURRENT.load(Relaxed);
            let slots = &mut t.slots[current];
            let mut at = mix(ptr) % SLOTS;
            while slots[at].ptr != EMPTY && slots[at].ptr != GONE {
                at = (at + 1) % SLOTS;
            }
            if slots[at].ptr == GONE {
                t.gone -= 1;
            }
            slots[at] = Slot { ptr, site: site as u32, weight };
            t.live += 1;
            let bit = mix(ptr) % BITS;
            MAPS[current][bit / 64].fetch_or(1 << (bit % 64), Relaxed);
        });
        KEPT.store(true, Release);
    }

    /// Move the live samples into the other table and bitmap, dropping the tombstones.
    fn rebuild(t: &mut Tables) {
        let from = CURRENT.load(Relaxed);
        let to = 1 - from;
        for word in &MAPS[to] {
            word.store(0, Relaxed);
        }
        // (in place: the table is too large for an allocating thread's stack)
        for slot in t.slots[to].iter_mut() {
            *slot = NO_SLOT;
        }
        for i in 0..SLOTS {
            let slot = t.slots[from][i];
            if slot.ptr == EMPTY || slot.ptr == GONE {
                continue;
            }
            let mut at = mix(slot.ptr) % SLOTS;
            while t.slots[to][at].ptr != EMPTY {
                at = (at + 1) % SLOTS;
            }
            t.slots[to][at] = slot;
            let bit = mix(slot.ptr) % BITS;
            MAPS[to][bit / 64].fetch_or(1 << (bit % 64), Relaxed);
        }
        t.gone = 0;
        CURRENT.store(to, Release);
    }

    pub fn freed(ptr: *mut u8) {
        if !KEPT.load(Relaxed) || ptr.is_null() {
            return;
        }
        let ptr = ptr as usize;
        let bit = mix(ptr) % BITS;
        let current = CURRENT.load(Acquire);
        if MAPS[current][bit / 64].load(Relaxed) & (1 << (bit % 64)) == 0
            && MAPS[1 - current][bit / 64].load(Relaxed) & (1 << (bit % 64)) == 0
        {
            return;
        }
        with_tables(|t| {
            let slots = &mut t.slots[CURRENT.load(Relaxed)];
            let mut at = mix(ptr) % SLOTS;
            for _ in 0..SLOTS {
                match slots[at].ptr {
                    EMPTY => return,
                    p if p == ptr => {
                        let slot = slots[at];
                        slots[at].ptr = GONE;
                        t.live -= 1;
                        t.gone += 1;
                        let site = &mut t.sites[slot.site as usize];
                        site.bytes -= slot.weight as u64;
                        site.count -= 1;
                        return;
                    }
                    _ => at = (at + 1) % SLOTS,
                }
            }
        });
    }

    /// The sites with live samples, most bytes first, into `out`; how many.
    pub fn sites(out: &mut [Site]) -> usize {
        let mut top = [NO_SITE; 64];
        let mut n = 0;
        with_tables(|t| {
            for site in t.sites.iter().filter(|s| s.count > 0) {
                if n < top.len() {
                    top[n] = *site;
                    n += 1;
                } else if let Some(least) = (0..n).min_by_key(|&i| top[i].bytes) {
                    if top[least].bytes < site.bytes {
                        top[least] = *site;
                    }
                }
            }
        });
        top[..n].sort_by(|a, b| b.bytes.cmp(&a.bytes));
        let count = n.min(out.len());
        out[..count].copy_from_slice(&top[..count]);
        count
    }
}

#[global_allocator]
static ALLOCATOR: CountedSystem = CountedSystem;

/// Turn the sampled heap sites on (the client memory file; nothing turns them off).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_sampling() {
    heap_sites::turn_on();
}

/// The sampled heap sites with live samples, most bytes first, into the caller's `max` records of 2 + 12 words: estimated live bytes,
/// live samples, then twelve return addresses (0 past the stack's end), innermost first. Returns the records written.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_sites(out: *mut u64, max: usize) -> usize {
    if out.is_null() {
        return 0;
    }
    let mut sites = [heap_sites::Site { hash: 0, frames: [0; heap_sites::FRAMES], bytes: 0, count: 0 }; 64];
    let n = heap_sites::sites(&mut sites).min(max);
    const WORDS: usize = 2 + heap_sites::FRAMES;
    // SAFETY: the caller's `max` records.
    let out = unsafe { std::slice::from_raw_parts_mut(out, n * WORDS) };
    for (record, site) in out.chunks_mut(WORDS).zip(&sites[..n]) {
        record[0] = site.bytes;
        record[1] = site.count;
        for (word, frame) in record[2..].iter_mut().zip(site.frames) {
            *word = frame as u64;
        }
    }
    n
}

/// The bytes and blocks the bridge and the runtime hold of the system allocator, into the caller's two words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_counts(out: *mut u64) -> bool {
    if out.is_null() {
        return false;
    }
    use std::sync::atomic::Ordering::Relaxed;
    // SAFETY: the caller's two words.
    let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
    out[0] = HEAP_BYTES.load(Relaxed).max(0) as u64;
    out[1] = HEAP_BLOCKS.load(Relaxed).max(0) as u64;
    true
}

pub(crate) fn set_error(why: String) {
    // A refusal on a lost device names the place in the runtime that first recorded the loss.
    let why = match metal2vulkan_runtime::Device::lost_at() {
        // The place within the runtime's sources, not the build tree's path before them.
        Some((file, line)) if why.contains("DeviceLost") => {
            let file = file.rfind("/src/").map_or(file, |at| &file[at + 5..]);
            format!("{why} (lost at {file}:{line})")
        }
        _ => why,
    };
    LAST.with(|last| {
        let mut last = last.borrow_mut();
        last.clear();
        last.extend(why.bytes().filter(|b| *b != 0));
        last.push(0);
    });
}

/// Runs `body`, turning an error or a panic into the per-thread reason and `fallback`.
fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    LAST_DEVICE_OOM.with(|oom| oom.set(false));
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(body)) {
        Ok(Ok(value)) => value,
        Ok(Err(why)) => {
            set_error(why);
            fallback
        }
        Err(payload) => {
            LAST_DEVICE_OOM.with(|oom| oom.set(false));
            let why = payload.downcast_ref::<String>().map(String::as_str)
                .or_else(|| payload.downcast_ref::<&str>().copied()).unwrap_or("unknown panic payload");
            set_error(format!("panic in the Metal runtime: {why}"));
            fallback
        }
    }
}

fn boxed<T>(value: T) -> *mut T {
    Box::into_raw(Box::new(value))
}

/// The object a handle points at.
fn get<'a, T>(handle: *const T) -> Result<&'a T, String> {
    // SAFETY: handles come from `boxed` and live until their release call (the header's contract).
    unsafe { handle.as_ref() }.ok_or_else(|| "null handle".to_string())
}

fn get_mut<'a, T>(handle: *mut T) -> Result<&'a mut T, String> {
    // SAFETY: as in `get`; an encoder is used by one thread at a time (Metal's rule).
    unsafe { handle.as_mut() }.ok_or_else(|| "null handle".to_string())
}

fn release<T>(handle: *mut T) {
    if !handle.is_null() {
        // SAFETY: from `boxed`, released once.
        drop(unsafe { Box::from_raw(handle) });
    }
}

fn copy_out(text: &str, out: *mut c_char, size: usize) -> usize {
    if !out.is_null() && size > 0 {
        let n = text.len().min(size - 1);
        // SAFETY: the caller's buffer holds `size` bytes.
        unsafe {
            std::ptr::copy_nonoverlapping(text.as_ptr(), out as *mut u8, n);
            *out.add(n) = 0;
        }
    }
    text.len()
}

fn raw<T: TryFrom<u32>>(value: u64, what: &str) -> Result<T, String>
where
    T::Error: std::fmt::Debug,
{
    u32::try_from(value).ok().and_then(|v| T::try_from(v).ok()).ok_or_else(|| format!("{what} {value} is not a Metal value"))
}

fn e<E: std::fmt::Debug>(what: &'static str) -> impl FnOnce(E) -> String {
    move |error| format!("{what}: {error:?}")
}

/// Typed classification of runtime allocation errors so the frontend relieves memory and retries only on device/host OOM,
/// never on automatic-heap exhaustion (`MemoryKind::Heap`), device loss, or descriptor misuse.
pub(crate) fn is_device_oom(error: &RuntimeError) -> bool {
    matches!(error, RuntimeError::OutOfMemory(MemoryKind::Device | MemoryKind::Host))
}

pub(crate) fn er(what: &'static str) -> impl FnOnce(RuntimeError) -> String {
    move |error| {
        if is_device_oom(&error) {
            LAST_DEVICE_OOM.with(|oom| oom.set(true));
        }
        format!("{what}: {error:?}")
    }
}

fn options(value: u64) -> Result<ResourceOptions, String> {
    ResourceOptions::from_raw(value).map_err(e("resource options"))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_error() -> *const c_char {
    LAST.with(|last| {
        let last = last.borrow();
        if last.is_empty() { c"".as_ptr() } else { last.as_ptr() as *const c_char }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_error_is_device_oom() -> bool {
    LAST_DEVICE_OOM.with(|oom| oom.get())
}

/// The GPU scanout's half-float conversion kernel (shaders/scanout_convert.ll), assembled to AIR at build time.
static SCANOUT_CONVERT_AIR: &[u8] = include_bytes!(env!("NMB_SCANOUT_AIR"));

/// # Safety
/// `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_scanout_convert_air(length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract.
    if let Some(length) = unsafe { length.as_mut() } {
        *length = SCANOUT_CONVERT_AIR.len();
    }
    SCANOUT_CONVERT_AIR.as_ptr() as *const c_void
}

/// The runtime's kernel_function_constant_gate_fold fixture, assembled to AIR at build time.
static FUNCTION_CONSTANT_AIR: &[u8] = include_bytes!(env!("NMB_FC_AIR"));

/// # Safety
/// `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_fixture_air(length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract.
    if let Some(length) = unsafe { length.as_mut() } {
        *length = crate::FIXTURE_AIR.len();
    }
    crate::FIXTURE_AIR.as_ptr() as *const c_void
}

/// # Safety
/// `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_constant_air(length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract.
    if let Some(length) = unsafe { length.as_mut() } {
        *length = FUNCTION_CONSTANT_AIR.len();
    }
    FUNCTION_CONSTANT_AIR.as_ptr() as *const c_void
}

// ---- device ----

pub struct NmbDevice(
    Device,
    std::sync::OnceLock<PrivateProperties>,
    std::sync::Mutex<NoCopyPages>,
    std::sync::Arc<Purge>,
    std::sync::Mutex<()>,
);

impl NmbDevice {
    /// The runtime judges the private properties by the family rows once.
    fn private(&self) -> &PrivateProperties {
        self.1.get_or_init(|| self.0.private_properties())
    }
}

static PANIC_NOTE: std::sync::atomic::AtomicPtr<c_void> = std::sync::atomic::AtomicPtr::new(std::ptr::null_mut());

/// Sends each panic's message, place and thread to `note` before the panic unwinds, then runs the hook installed before. The
/// runtime's own threads (metal2vulkan-handlers) catch no panic, and on arm64e libunwind failed a pointer authentication while
/// unwinding one (KaleidoscopePoster, EXC_ARM_PAC_FAIL in UnwindCursor::setReg): the process died with the panic's text unseen.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_set_panic_note(note: Option<extern "C" fn(*const c_char)>) {
    PANIC_NOTE.store(note.map_or(std::ptr::null_mut(), |f| f as *mut c_void), std::sync::atomic::Ordering::Release);
    static HOOK: std::sync::Once = std::sync::Once::new();
    HOOK.call_once(|| {
        let earlier = std::panic::take_hook();
        std::panic::set_hook(Box::new(move |info| {
            let note = PANIC_NOTE.load(std::sync::atomic::Ordering::Acquire);
            if !note.is_null() {
                let thread = std::thread::current();
                let text = format!("rust panic on {}: {info}", thread.name().unwrap_or("?")).replace('\0', " ");
                if let Ok(text) = std::ffi::CString::new(text) {
                    // SAFETY: `note` was stored from an `extern "C" fn(*const c_char)`.
                    let note: extern "C" fn(*const c_char) = unsafe { std::mem::transmute(note) };
                    note(text.as_ptr());
                }
            }
            earlier(info);
        }));
    });
}

/// One program's pipeline records in the shader cache directory: each a 32-bit little-endian length and the record's bytes, appended in
/// the order they came, each distinct record once. Deleting the file only costs the next process its warm pass.
#[derive(Clone)]
struct PipelineRecords(std::sync::Arc<PipelineRecordsFile>);

struct PipelineRecordsFile {
    file: std::sync::Mutex<std::fs::File>,
    seen: std::sync::Mutex<std::collections::HashSet<u64>>,
    earlier: std::sync::Mutex<Vec<metal2vulkan_runtime::PipelineRecord>>,
}

fn record_hash(bytes: &[u8]) -> u64 {
    use std::hash::{Hash, Hasher};
    let mut hasher = std::collections::hash_map::DefaultHasher::new();
    bytes.hash(&mut hasher);
    hasher.finish()
}

impl PipelineRecords {
    /// `None` where the directory takes no file (a sandbox's read-only cache) or the program has no name.
    fn open(cache: &str) -> Option<PipelineRecords> {
        let name = std::env::current_exe().ok()?.file_stem()?.to_string_lossy().into_owned();
        let path = PathBuf::from(cache).join(format!("pipeline-records-{name}.bin"));
        let kept = std::fs::read(&path).unwrap_or_default();
        let (mut seen, mut earlier) = (std::collections::HashSet::new(), Vec::new());
        let mut rest = kept.as_slice();
        while let Some((length, after)) = rest.split_first_chunk::<4>() {
            let Some((bytes, after)) = after.split_at_checked(u32::from_le_bytes(*length) as usize) else {
                break;
            };
            rest = after;
            if seen.insert(record_hash(bytes)) {
                earlier.extend(metal2vulkan_runtime::PipelineRecord::from_bytes(bytes));
            }
        }
        let file = std::fs::OpenOptions::new().create(true).append(true).open(&path).ok()?;
        Some(PipelineRecords(std::sync::Arc::new(PipelineRecordsFile {
            file: std::sync::Mutex::new(file),
            seen: std::sync::Mutex::new(seen),
            earlier: std::sync::Mutex::new(earlier),
        })))
    }

    fn keep(&self, record: &metal2vulkan_runtime::PipelineRecord) {
        use std::io::Write;
        let bytes = record.to_bytes();
        let Ok(length) = u32::try_from(bytes.len()) else {
            return;
        };
        if !self.0.seen.lock().unwrap_or_else(|e| e.into_inner()).insert(record_hash(&bytes)) {
            return;
        }
        let mut frame = Vec::with_capacity(bytes.len() + 4);
        frame.extend_from_slice(&length.to_le_bytes());
        frame.extend_from_slice(&bytes);
        // One write of the whole frame, so another process of this program appending to the file does not split it.
        let _ = self.0.file.lock().unwrap_or_else(|e| e.into_inner()).write_all(&frame);
    }

    fn take_earlier(&self) -> Vec<metal2vulkan_runtime::PipelineRecord> {
        std::mem::take(&mut *self.0.earlier.lock().unwrap_or_else(|e| e.into_inner()))
    }
}

/// Work placement: bit 1 lowers on the device's worker, bit 2 submits at commit.
/// iPadOS also supports bit 4 for warming earlier pipeline records. Defaults are
/// 3 on macOS and 7 on iPadOS; `NATIVE_METAL_FLOW` selects the bits.
fn flow_bits() -> u32 {
    static BITS: std::sync::OnceLock<u32> = std::sync::OnceLock::new();
    *BITS.get_or_init(|| {
        let bits = std::env::var("NATIVE_METAL_FLOW").ok().and_then(|value| value.trim().parse::<u32>().ok()).unwrap_or(7);
        if cfg!(target_os = "macos") { bits & 3 } else { bits }
    })
}

/// # Safety
/// `loader` and `cache` are C strings.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_open(loader: *const c_char, cache: *const c_char) -> *mut NmbDevice {
    // SAFETY: unchanged loader/cache contract, with default worker scheduling.
    unsafe { nmb_device_open_with_worker_start(loader, cache, None) }
}

/// # Safety
/// `loader` and `cache` are C strings; `worker_start` is a process-lifetime, thread-safe callback.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_open_with_worker_start(
    loader: *const c_char,
    cache: *const c_char,
    worker_start: Option<extern "C" fn()>,
) -> *mut NmbDevice {
    guard(std::ptr::null_mut(), || {
        if loader.is_null() || cache.is_null() {
            return Err("loader and cache are required".into());
        }
        // SAFETY: the caller's contract.
        let (loader, cache) = unsafe { (CStr::from_ptr(loader), CStr::from_ptr(cache)) };
        let mut options = DeviceOptions::default();
        options.loader = Some(PathBuf::from(loader.to_string_lossy().into_owned()));
        options.worker_start = worker_start.map(|start| {
            std::sync::Arc::new(move || start()) as std::sync::Arc<dyn Fn() + Send + Sync>
        });
        if !cache.to_bytes().is_empty() {
            options.shader_cache = metal2vulkan_runtime::ShaderCacheOptions::in_directory(cache.to_string_lossy().into_owned());
        }
        options.messages = Some(MessageSink::new(observe_message));
        // Render imported surfaces and padded buffers directly under the board policy.
        options.policy.host_page_textures = metal2vulkan::device::HostPageTexturePolicy::InPlaceWrites;
        options.policy.pipeline_waits = metal2vulkan::device::PipelineWaitPolicy::Exact;
        // Render encoder calls are checked at the call and lowered on the device's lowering thread, so the program's thread does not
        // pay for them (the render server's main thread spent most of the plugin's CPU time lowering). A refusal only the lowering
        // finds fails the command buffer, naming the call. `metal-flow=` without bit 1 keeps the lowering at the call.
        if flow_bits() & 1 != 0 {
            options.policy.render_lowering = metal2vulkan::device::RenderLoweringPolicy::Worker;
        }
        let records = (!cache.to_bytes().is_empty() && flow_bits() & 4 != 0).then(|| PipelineRecords::open(cache.to_string_lossy().as_ref())).flatten();
        if let Some(records) = records.clone() {
            options.pipeline_records = Some(std::sync::Arc::new(move |record| records.keep(&record)));
        }
        // Every texture given a shadow image is announced with why no image aliases its bytes (`shadow.log`).
        options.announce_each.insert(metal2vulkan_runtime::Degradation::ShadowedTexture);
        if !cache.to_bytes().is_empty() {
            let _ = SHADOW_LOG.set(PathBuf::from(cache.to_string_lossy().into_owned()).join("shadow.log"));
            open_runtime_diagnostics(cache.to_string_lossy().as_ref());
        }
        let device = match Device::system_default_with(&options) {
            Err(metal2vulkan_runtime::Error::ShaderCache(_)) if options.shader_cache.directory.is_some()
                && std::env::var_os("NATIVE_METAL_PRIMER").is_none() => {
                // CacheSetup precedes Vulkan enumeration. The runtime's default can keep its cache in memory.
                options.shader_cache = Default::default();
                Device::system_default_with(&options)
            }
            outcome => outcome,
        }.map_err(e("device"))?;
        if std::env::var("NATIVE_METAL_TILING_CHECK").as_deref() == Ok("1") {
            let settled = device.settle_tiling_cost_check(std::time::Duration::from_secs(3));
            eprintln!("native-metal tiling-check settled={settled}: {}", device.tiling_cost_check_report());
        }
        write_runtime_policy(&device);
        // No caller moves or detaches the pages of a no-copy buffer (the frontend has no rebind or detach): the encoders log no calls
        // to encode again and hold no surface's buffer per command, which every frame of the render server paid for.
        device.refuse_rebinds();
        // What this program made in earlier processes is made again in the background, below every other making. The shader cache's own
        // capacity bounds the data, so the pass takes no budget of its own.
        if let Some(records) = records {
            device.warm(records.take_earlier(), u64::MAX);
        }
        let purge = Purge::new(&device);
        Ok(boxed(NmbDevice(device, std::sync::OnceLock::new(), std::sync::Mutex::default(), purge, std::sync::Mutex::new(()))))
    })
}

// What the runtime says through the device's sink, kept as numbers for the plugin's telemetry: each render VkPipeline making the
// creation log (METAL2VULKAN_LOG_PIPELINES) reports ("... made in <ms> ms[ after waiting <ms> ms for its turn]"), and the other
// messages by severity with the last warning's text.
static PIPELINE_MAKINGS: [std::sync::atomic::AtomicU64; 5] = [const { std::sync::atomic::AtomicU64::new(0) }; 5]; // n, us, max us, waited us, failed
static OTHER_MESSAGES: [std::sync::atomic::AtomicU64; 2] = [const { std::sync::atomic::AtomicU64::new(0) }; 2];      // info, warning or worse
static LAST_WARNING: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

fn millis_after(text: &str, marker: &str) -> Option<f64> {
    let at = text.find(marker)? + marker.len();
    let rest = &text[at..];
    let end = rest.find(' ').unwrap_or(rest.len());
    rest[..end].parse().ok()
}

// The distinct reasons textures were given shadow images, their numbers masked, each written once to the cache directory's shadow.log
// with the first such texture's message, at most SHADOW_REASONS of them.
static SHADOW_LOG: std::sync::OnceLock<PathBuf> = std::sync::OnceLock::new();
static SHADOW_SEEN: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
const SHADOW_REASONS: usize = 64;

fn note_shadow(text: &str) {
    let masked: String = text.chars().map(|c| if c.is_ascii_digit() { '#' } else { c }).collect();
    let Ok(mut seen) = SHADOW_SEEN.lock() else { return };
    if seen.len() >= SHADOW_REASONS || seen.contains(&masked) {
        return;
    }
    seen.push(masked);
    if let Some(path) = SHADOW_LOG.get() {
        use std::io::Write;
        if let Ok(mut file) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
            let _ = writeln!(file, "{text}");
        }
    }
}

// NATIVE_METAL_WARNINGS=1: each kind of message (its id and the text's first 48 characters) the first time it comes, in full and
// with its severity, to standard error, for the first 400 kinds. The telemetry keeps only the last warning, and a degradation that
// draws nothing is otherwise silent.
const TIMING_LOG_LIMIT: usize = 512 * 1024;
struct TimingLog { file: std::fs::File, bytes: usize }
static TIMING_LOG: std::sync::OnceLock<std::sync::Mutex<TimingLog>> = std::sync::OnceLock::new();
static POLICY_LOG: std::sync::OnceLock<PathBuf> = std::sync::OnceLock::new();

fn open_runtime_diagnostics(cache: &str) {
    if std::env::var_os("SHENG_DIAG").is_none() { return; }
    let root = PathBuf::from(cache);
    let _ = POLICY_LOG.set(root.join("runtime-policy.log"));
    if let Ok(file) = std::fs::OpenOptions::new().create(true).append(true).open(root.join("timing.log")) {
        let bytes = file.metadata().map_or(0, |m| m.len() as usize);
        let _ = TIMING_LOG.set(std::sync::Mutex::new(TimingLog { file, bytes }));
    }
}

fn diagnostic_stamp() -> String {
    let boot = std::env::var("NATIVE_METAL_BOOT_SESSION").unwrap_or_else(|_| "unknown".into());
    let build = option_env!("NMB_COMPONENT_ID").unwrap_or("host-working-tree");
    let uptime = metal2vulkan_runtime::stage_trace::now_nanos() / 1000;
    let time = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_micros());
    format!("boot={boot} build={build} runtime={} uptime_us={uptime} time_us={time}", env!("NMB_RUNTIME_ID"))
}

fn write_runtime_policy(device: &Device) {
    let Some(path) = POLICY_LOG.get() else { return; };
    let profile = device.compile_device();
    let text = format!("{}\npolicy={:#?}\nsubmit={}\nqueue-switch={}\nin-place={:#?}\ntiling-cost={}\nprofile={:#?}\n",
        diagnostic_stamp(), profile.policy(), device.submit_check_report(),
        device.queue_switch_check_report(), device.in_place_check_report(),
        device.tiling_cost_check_report(), profile.profile());
    let text: String = text.chars().take(64 * 1024).collect();
    let _ = std::fs::write(path, text);
}

fn note_encoder_timing(text: &str) {
    use std::io::Write;
    let Some(log) = TIMING_LOG.get() else { return; };
    let Ok(mut log) = log.lock() else { return; };
    let text: String = text.chars().take(4096).collect();
    let line = format!("{} {text}\n", diagnostic_stamp());
    if log.bytes + line.len() > TIMING_LOG_LIMIT {
        if log.file.set_len(0).is_err() { return; }
        log.bytes = 0;
    }
    if log.file.write_all(line.as_bytes()).is_ok() { log.bytes += line.len(); }
}

fn log_message(message: &DebugMessage) {
    static ENABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    static SEEN: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
    if !*ENABLED.get_or_init(|| std::env::var_os("NATIVE_METAL_WARNINGS").is_some()) {
        return;
    }
    let key = format!("{} {}", message.id_name, message.text.chars().take(48).collect::<String>());
    let Ok(mut seen) = SEEN.lock() else { return };
    if seen.len() >= 400 || seen.contains(&key) {
        return;
    }
    seen.push(key);
    eprintln!("native-metal message {} {:?}: [{}] {}", seen.len(), message.severity, message.id_name, message.text);
}

fn observe_message(message: &DebugMessage) {
    use std::sync::atomic::Ordering::Relaxed;
    if message.id_name == "metal2vulkan-encoder-times" { note_encoder_timing(&message.text); }
    if message.id_name.ends_with("-shadowed-texture") {   // the runtime prefixes its degradations' ids (metal2vulkan-degrade-)
        note_shadow(&message.text);
    }
    if message.id_name == "metal2vulkan-pipeline-creation" {
        let made = millis_after(&message.text, " made in ");
        let us = made.or_else(|| millis_after(&message.text, " failed in ")).map_or(0, |ms| (ms * 1000.0) as u64);
        PIPELINE_MAKINGS[0].fetch_add(1, Relaxed);
        PIPELINE_MAKINGS[1].fetch_add(us, Relaxed);
        PIPELINE_MAKINGS[2].fetch_max(us, Relaxed);
        PIPELINE_MAKINGS[3].fetch_add(millis_after(&message.text, " after waiting ").map_or(0, |ms| (ms * 1000.0) as u64), Relaxed);
        if made.is_none() {
            PIPELINE_MAKINGS[4].fetch_add(1, Relaxed);
        }
        return;
    }
    log_message(message);
    if message.severity >= MessageSeverity::Warning {
        OTHER_MESSAGES[1].fetch_add(1, Relaxed);
        if let Ok(mut last) = LAST_WARNING.lock() {
            *last = message.text.chars().take(160).collect();
        }
    } else {
        OTHER_MESSAGES[0].fetch_add(1, Relaxed);
    }
}

/// The translator source the runtime was built from (its pin and recorded patches, `build-native-metal-bridge.py`), which keys the shader
/// cache, as a C string.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_runtime_build() -> *const c_char {
    concat!(env!("NMB_RUNTIME_ID"), "\0").as_ptr().cast()
}

/// The sink's counts into the caller's ten words: pipeline makings (count, total us, longest us, waited us, failed), messages (info,
/// warning or worse), and the device's shader cache hits, misses and writes.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_work_stats(device: *const NmbDevice, out: *mut u64) -> bool {
    use std::sync::atomic::Ordering::Relaxed;
    guard(false, || {
        if out.is_null() {
            return Err("null stats".into());
        }
        // SAFETY: the header's ten words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 10) };
        for (i, v) in PIPELINE_MAKINGS.iter().enumerate() {
            out[i] = v.load(Relaxed);
        }
        out[5] = OTHER_MESSAGES[0].load(Relaxed);
        out[6] = OTHER_MESSAGES[1].load(Relaxed);
        let cache = get(device)?.0.shader_cache_statistics();
        out[7] = cache.hits;
        out[8] = cache.misses;
        out[9] = cache.writes;
        Ok(true)
    })
}

/// The device's shader cache counts into the caller's 24 words (`nmb_device_shader_cache_detail` in the header): everything
/// `ShaderCacheStatistics` holds that tells whether the cache worked and why not.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_shader_cache_detail(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null stats".into());
        }
        // SAFETY: the header's 24 words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 24) };
        let c = get(device)?.0.shader_cache_statistics();
        let words = [
            c.hits,
            c.misses,
            c.function_hits,
            c.function_misses,
            c.driver_data_found,
            c.driver_data_unchanged,
            c.render_pipeline_hits,
            c.render_pipeline_misses,
            c.rejected,
            c.read_failures,
            c.writes,
            c.writes_queued,
            c.writes_on_thread,
            c.written_bytes,
            c.queued_hits,
            c.write_failures,
            c.evictions,
            c.driver_loads,
            c.driver_pipeline_hits,
            c.driver_pipeline_misses,
            c.driver_saves,
            c.driver_data_truncated,
            c.driver_data_mismatched,
        ];
        out.fill(0);
        out[..words.len()].copy_from_slice(&words);
        Ok(true)
    })
}

/// The device's texture copy counts into the caller's eight words: textures over host pages in place, of them linear images at Metal's
/// row pitch, host-page textures shadowed for their pitch and for no image the driver makes, textures given a shadow image, shadow
/// copies in and texels copied back, and host-page textures shadowed as render targets.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_texture_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.host_textures_in_place, w.pitched_host_images, w.host_texture_shadows_refused_pitch,
                              w.host_texture_shadows_refused_image, w.shadowed_textures, w.shadow_copies, w.shadow_texels_copied_back,
                              w.host_texture_shadows_render_target]);
        Ok(true)
    })
}

/// The warm pass and where work ran, into the caller's eight words: records warmed, failed and unread, driver bytes the pass added; scheduler
/// passes and batches submitted on the committing thread; render log waits, and encoder ends the lowering thread lowered.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_flow_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let device = &get(device)?.0;
        let (warm, w) = (device.warm_statistics(), device.work_counts());
        out.copy_from_slice(&[warm.records_warmed, warm.records_failed, warm.records_unread, warm.pipeline_bytes,
                              w.scheduler_passes_at_commit, w.batches_submitted_at_commit, w.render_log_waits, w.render_log_ends_by_thread]);
        Ok(true)
    })
}

/// Submission grouping, command-pool reuse, in-place passes and commit costs, into the header's fifteen words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_fast_path_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's fifteen writable words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 15) };
        let device = &get(device)?.0;
        static SNAPSHOTS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        if POLICY_LOG.get().is_some() && SNAPSHOTS.fetch_add(1, std::sync::atomic::Ordering::Relaxed) % 32 == 0 {
            write_runtime_policy(device);
        }
        let w = device.work_counts();
        out.copy_from_slice(&[w.grouped_submissions, w.batches_grouped, w.command_pools_made,
                              w.spare_command_pools_taken, w.linear_passes_in_place, w.linear_passes_through_copies,
                              w.region_pipelines_evicted, w.commit_calls, w.commit_nanos / 1000,
                              w.commit_lowering_nanos / 1000, w.commit_recording_nanos / 1000,
                              w.commit_pipeline_wait_nanos / 1000, w.commit_lock_wait_nanos / 1000,
                              w.commit_pass_nanos / 1000, w.commit_submit_nanos / 1000]);
        Ok(true)
    })
}

/// Where render passes cost the GPU more than Metal's single pass in tile memory, into the caller's ten words: passes begun as
/// instances, passes split inline, then instance splits for a barrier, tile memory, a memoryless write and a pending pipeline, stand-ins
/// made and their bytes, and stand-in copies made and those made at draws.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pass_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's ten words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 10) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.render_passes_begun_instances, w.inline_passes_split, w.instance_splits_barrier,
                              w.instance_splits_tile_memory, w.instance_splits_memoryless_write, w.instance_splits_pending_pipeline,
                              w.stand_ins_made, w.stand_in_bytes, w.stand_in_copies_made, w.stand_in_copies_made_at_draws]);
        Ok(true)
    })
}

/// Render pass instances begun and why passes split into them, into the caller's thirteen words: instances begun, then splits for a
/// barrier, a tile dispatch, tile memory, an attached read, a feedback loop, a memoryless write, a pending pipeline, an execution, a
/// visibility mode and the shape, then passes begun inline, then memory barriers that ordered no write and split nothing.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_split_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the caller's thirteen words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 13) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.render_passes_begun_instances, w.instance_splits_barrier, w.instance_splits_tile_dispatch,
                              w.instance_splits_tile_memory, w.instance_splits_attached_read, w.instance_splits_feedback,
                              w.instance_splits_memoryless_write, w.instance_splits_pending_pipeline, w.instance_splits_execution,
                              w.instance_splits_visibility, w.instance_splits_shape, w.render_passes_begun_inline,
                              // the board's metal2vulkan 0034 counted memory barriers that split nothing; not carried to 555b13d5
                              0]);
        Ok(true)
    })
}

/// Where the runtime's device memory is, into the caller's ten words: bytes of its pooled blocks with a placement and of those the
/// bytes placed, of its empty kept pooled blocks, of its dedicated blocks (GPU pools, large resources) and of its host imports; then
/// the bytes it allocated so far, its live pooled and dedicated block counts, and the GPU pool blocks made and released.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_memory_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's ten words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 10) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.pooled_memory_bytes_live, w.pooled_memory_bytes_used, w.empty_memory_bytes_live,
                              w.dedicated_memory_bytes_live, w.imported_memory_bytes_live, w.device_memory_allocated,
                              w.memory_blocks_live, w.dedicated_memory_blocks_live, w.gpu_pool_blocks_made, w.gpu_pool_blocks_released]);
        Ok(true)
    })
}

/// The runtime's live blocks of its own device memory by what holds them and by size, into the caller's 48 words:
/// seven size classes each (at most 16, 32, 40, 48, 56 and 64 MiB, and larger) of the pooled blocks with a placement, the pooled
/// blocks kept empty, the spare image blocks, the dedicated blocks of an image and those of a buffer; then the bytes of the spare
/// blocks and of the dedicated blocks of images and of buffers; then, of the blocks of a lazily allocated memory type, those with a
/// placement and those kept without one, each as blocks, bytes, blocks the driver committed and bytes it committed; then the blocks
/// and bytes of buffers' own imported pages.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_memory_kinds(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's 48 words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 48) };
        let k = get(device)?.0.memory_kinds();
        let classes = [k.pooled, k.empty, k.spare, k.dedicated_images, k.dedicated_buffers];
        for (words, counts) in out.chunks_mut(metal2vulkan_runtime::MEMORY_KIND_CLASSES).zip(classes) {
            words.copy_from_slice(&counts);
        }
        out[35..38].copy_from_slice(&[k.spare_bytes, k.dedicated_image_bytes, k.dedicated_buffer_bytes]);
        out[38..42].copy_from_slice(&k.lazy);
        out[42..46].copy_from_slice(&k.lazy_kept);
        out[46..48].copy_from_slice(&k.own_pages);
        Ok(true)
    })
}

/// The driver pipelines the runtime made, into the caller's eight words: `VkPipeline`s its pipeline states' variants made, of them
/// those made at a state's creation and how many of those a draw or dispatch took, those a host step made at a draw or dispatch,
/// the nanoseconds its graphics and its compute pipeline makings spent inside the driver, the functions translated and the shader
/// modules made. Counters the runtime keeps at all times: the creation log need not be on.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pipeline_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.variant_pipelines_made, w.creation_pipelines_made, w.creation_pipelines_drawn, w.host_step_pipelines_made,
                              w.render_pipeline_create_nanos, w.compute_pipeline_create_nanos, w.functions_translated, w.shader_modules_made]);
        Ok(true)
    })
}

/// The runtime's command buffer stages (bridge patch 0022, `stage_trace.rs`) from sequence `from` on, at most `max` records of
/// {u64 host uptime ns, u64 id, u32 sequence, u16 stage, u16 arg}: how many were written; `*next` the sequence to ask for next.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_stage_ring_read(from: u64, out: *mut metal2vulkan_runtime::stage_trace::StageRecord, max: usize,
                                      next: *mut u64) -> usize {
    if out.is_null() || next.is_null() {
        return 0;
    }
    // SAFETY: the caller's `max` records and its word.
    let records = unsafe { std::slice::from_raw_parts_mut(out, max) };
    let (count, following) = metal2vulkan_runtime::stage_trace::read(from, records);
    unsafe { *next = following };
    count
}

/// Name the read-only system cache layer for the device opened after this call (bridge patch 0036): the directory at `root`, read
/// only where it, every directory on the way to an entry and the entry are owned by one of the `count` user ids at `owners` and
/// not writable by group or others, and never through a link. False with the reason in `nmb_last_error` where the directory fails
/// that test; no layer is named then. A null `root` names none.
///
/// # Safety
/// `root` is null or a C string; `owners` points at `count` user ids.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_system_cache_open(root: *const c_char, owners: *const u32, count: usize) -> bool {
    guard(false, || {
        metal2vulkan_runtime::set_system_layer(None);
        if root.is_null() {
            return Ok(true);
        }
        if owners.is_null() || count == 0 {
            return Err("system cache: no owner".into());
        }
        // SAFETY: the caller's contract.
        let (root, owners) = unsafe { (CStr::from_ptr(root), std::slice::from_raw_parts(owners, count)) };
        let layer = metal2vulkan_runtime::SystemLayer::open(&PathBuf::from(root.to_string_lossy().into_owned()), owners)
            .map_err(|why| format!("system cache: {why}"))?;
        metal2vulkan_runtime::set_system_layer(Some(std::sync::Arc::new(layer)));
        Ok(true)
    })
}

/// Whether the cache directory of the device opened after this call makes its directories and entries readable by everyone
/// (0755, 0644) instead of by their owner alone: the directory of the process that fills the system layer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_cache_readable_by_all(on: bool) {
    metal2vulkan_runtime::set_cache_readable_by_all(on);
}

/// The system layer's counts into the caller's four words: entries read from it and accepted, entries whose contents were refused,
/// levels refused for their kind, owner or mode, and the accepted entries' bytes. False without a layer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_system_cache_counts(out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        let Some(layer) = metal2vulkan_runtime::system_layer() else {
            return Ok(false);
        };
        let c = layer.counts();
        // SAFETY: the header's four words.
        unsafe { std::slice::from_raw_parts_mut(out, 4) }.copy_from_slice(&[c.accepted, c.rejected, c.refused, c.accepted_bytes]);
        Ok(true)
    })
}

/// The bytes of the file at `relative` under the system layer, read by the layer's rules, at most `limit`: a block of `malloc`
/// the caller frees, its length in `length`; null where there is no layer or the file is absent, refused or longer. The caller
/// checks the contents and reports the verdict (`nmb_system_cache_verdict`).
///
/// # Safety
/// `relative` is a C string and `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_system_cache_read(relative: *const c_char, limit: u64, length: *mut usize) -> *mut u8 {
    guard(std::ptr::null_mut(), || {
        if relative.is_null() || length.is_null() {
            return Err("system cache read: null argument".into());
        }
        let Some(layer) = metal2vulkan_runtime::system_layer() else {
            return Ok(std::ptr::null_mut());
        };
        // SAFETY: the caller's contract.
        let relative = unsafe { CStr::from_ptr(relative) }.to_string_lossy().into_owned();
        let Some(bytes) = layer.read(std::path::Path::new(&relative), limit) else {
            return Ok(std::ptr::null_mut());
        };
        // SAFETY: a block of the bytes' length (at least one byte), filled from them; `length` is writable.
        unsafe {
            let block = libc::malloc(bytes.len().max(1)).cast::<u8>();
            if block.is_null() {
                return Err("system cache read: no memory".into());
            }
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), block, bytes.len());
            *length = bytes.len();
            Ok(block)
        }
    })
}

/// Count what the caller made of `bytes` bytes `nmb_system_cache_read` gave: accepted, or refused by its own check.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_system_cache_verdict(accepted: bool, bytes: u64) {
    if let Some(layer) = metal2vulkan_runtime::system_layer() {
        if accepted {
            layer.accepted(bytes);
        } else {
            layer.rejected();
        }
    }
}

/// Free the runtime's spare dedicated blocks and kept empty pooled blocks (bridge patch 0021), as Metal gives its resource cache's
/// memory back when the system reports memory pressure: how many blocks went.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_release_kept_memory(device: *const NmbDevice) -> usize {
    guard(0, || Ok(get(device)?.0.release_kept_memory()))
}

/// Discard the device's resources that are Volatile or Empty and idle (NativeMetalPurge.rs): `cause` 0 for the system's memory
/// pressure signal, which takes every such resource, 1 for the age timer, which takes those idle for `idle_ms`, 2 for allocation
/// OOM relief, which takes every such resource without charging OS pressure or age counts. The bytes discarded.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_purge(device: *const NmbDevice, cause: u32, idle_ms: u64) -> u64 {
    guard(0, || {
        let cause = match cause {
            0 => Cause::Pressure,
            1 => Cause::Age,
            2 => Cause::Oom,
            _ => return Err(format!("purge cause {cause}")),
        };
        Ok(get(device)?.3.sweep(cause, Duration::from_millis(idle_ms)))
    })
}

/// How many of the device's resources a later sweep may still discard: Volatile or Empty with memory, in use or not idle long enough.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_purge_pending(device: *const NmbDevice) -> u64 {
    guard(0, || Ok(get(device)?.3.pending() as u64))
}

/// The age an idle Volatile or Empty resource is discarded at, in milliseconds: the runtime's spare block age.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_purge_age_ms() -> u64 {
    Purge::age().as_millis() as u64
}

/// What the device discarded and placed again, into the caller's sixteen words (`Purge::counts`).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_purge_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's sixteen words.
        get(device)?.3.counts(unsafe { std::slice::from_raw_parts_mut(out, 16) });
        Ok(true)
    })
}

/// A command buffer names the buffer from now until `nmb_buffer_unhold`: it is not discarded meanwhile. Called before the command
/// that names it is encoded. True where the buffer is discarded now: its caller names it without having set it NonVolatile first.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_hold(buffer: *const NmbBuffer) -> bool {
    guard(false, || Ok(get(buffer)?.0.hold()))
}

/// The command buffer that held the buffer completed, or went without a commit.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_unhold(buffer: *const NmbBuffer) {
    guard((), || Ok(get(buffer)?.0.unhold()))
}

/// `nmb_buffer_hold` for a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_hold(texture: *const NmbTexture) -> bool {
    guard(false, || Ok(get(texture)?.0.hold()))
}

/// `nmb_buffer_unhold` for a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_unhold(texture: *const NmbTexture) {
    guard((), || Ok(get(texture)?.0.unhold()))
}

/// The call stacks that allocated device memory of 4 MiB or more (bridge patch 0020), most bytes first, into the caller's `max` records
/// of twelve words: bytes, allocations, then ten return addresses (0 past the stack's end). Returns the records written.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_allocation_sites(out: *mut u64, max: usize) -> usize {
    if out.is_null() {
        return 0;
    }
    let sites = metal2vulkan_runtime::allocation_sites();
    let count = sites.len().min(max);
    // SAFETY: the caller's `max` records of twelve words.
    let out = unsafe { std::slice::from_raw_parts_mut(out, count * 12) };
    for (record, site) in out.chunks_mut(12).zip(&sites) {
        record[0] = site.bytes;
        record[1] = site.count;
        for (word, frame) in record[2..].iter_mut().zip(site.frames) {
            *word = frame as u64;
        }
    }
    count
}

/// What held the scheduler's batches back from the GPU, into the caller's sixteen words: heads found held for their host step, of them
/// left waiting at their gate (every `VkQueue` to complete what was submitted before), heads held for an event value and behind an
/// earlier commit; batches held past a look and the nanoseconds they were held; grouped submissions, the batches in them, groups kept
/// pending (two or more earlier submissions not seen complete) and groups that went when no batch was ready; batches submitted with
/// none, one, two or three, and four or more earlier batches of their `VkQueue` pending; and the command buffers submitted.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_scheduler_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's sixteen words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 16) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.heads_held_for_host_steps, w.heads_waiting_at_their_gate, w.heads_held_for_event_values,
                              w.heads_held_for_earlier_commits, w.batches_held_past_a_look, w.batch_hold_nanos, w.grouped_submissions,
                              w.batches_grouped, w.groups_kept_pending, w.group_ends_held, w.batches_with_none_pending,
                              w.batches_with_one_pending, w.batches_with_two_or_three_pending, w.batches_with_four_or_more_pending,
                              w.command_buffers_submitted, w.gate_waits]);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_scheduled_behind_host_steps(device: *const NmbDevice) -> u64 {
    guard(0, || Ok(get(device)?.0.work_counts().scheduled_behind_host_steps))
}

/// While `on`, the runtime keeps no memory for later placements -- no room ahead, no empty pooled block, no spare (the board's
/// patches/metal2vulkan/0020): the frontend turns it on as the system reports memory pressure and off as the level is normal again,
/// since the notification comes as the level changes and a one-time trim came back with the next frame's room. How many blocks
/// went as it turned on.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_hold_back_memory(device: *const NmbDevice, on: bool) -> usize {
    guard(0, || Ok(get(device)?.0.hold_back_memory(on)))
}

/// Frees the runtime's kept empty pooled blocks that have stayed empty for `idle_ms` or longer (0: all of them), answering how many
/// went (the board's patches/metal2vulkan/0013-trim-kept-memory.patch): the frontend trims as its process idles and on memory pressure,
/// since on a guest whose GPU imports its pages every block is wired memory the system cannot reclaim.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_trim_memory(device: *const NmbDevice, idle_ms: u32) -> u32 {
    guard(0, || Ok(get(device)?.0.trim_kept_memory(std::time::Duration::from_millis(u64::from(idle_ms))) as u32))
}


/// Separate artifact and driver-record counters, mirroring the C ABI.
#[repr(C)]
pub struct NmbShaderCacheStats {
    pub hits: u64,
    pub misses: u64,
    pub rejected: u64,
    pub read_failures: u64,
    pub writes: u64,
    pub write_failures: u64,
    pub evictions: u64,
    pub driver_loads: u64,
    pub driver_hits: u64,
    pub driver_misses: u64,
    pub driver_saves: u64,
    pub driver_truncated: u64,
    pub driver_mismatched: u64,
    pub driver_unchanged: u64,
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_shader_cache_stats(device: *const NmbDevice, out: *mut NmbShaderCacheStats) -> bool {
    guard(false, || {
        let out = get_mut(out)?;
        let stats = get(device)?.0.shader_cache_statistics();
        *out = NmbShaderCacheStats {
            hits: stats.hits, misses: stats.misses, rejected: stats.rejected,
            read_failures: stats.read_failures, writes: stats.writes, write_failures: stats.write_failures, evictions: stats.evictions,
            driver_loads: stats.driver_loads, driver_hits: stats.driver_pipeline_hits, driver_misses: stats.driver_pipeline_misses,
            driver_saves: stats.driver_saves, driver_truncated: stats.driver_data_truncated,
            driver_mismatched: stats.driver_data_mismatched, driver_unchanged: stats.driver_data_unchanged,
        };
        Ok(true)
    })
}

/// The last warning the device's sink received, as a C string; returns its length.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_warning(out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(&LAST_WARNING.lock().map(|s| s.clone()).unwrap_or_default(), out, size)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_release(device: *mut NmbDevice) {
    release(device)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_name(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(get(device)?.0.name(), out, size)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_max_buffer_length(device: *const NmbDevice) -> u64 {
    guard(0, || Ok(get(device)?.0.properties().max_buffer_length))
}

const VK_MEMORY_HEAP_DEVICE_LOCAL_BIT: u32 = 1;

fn max_device_local_heap_bytes(heaps: impl IntoIterator<Item = (u32, u64)>) -> u64 {
    heaps
        .into_iter()
        .filter(|(flags, _)| flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT != 0)
        .map(|(_, size)| size)
        .max()
        .unwrap_or(0)
}

fn tessellation_max_factor(has_shader: bool, max_generation_level: u32) -> u64 {
    if has_shader { u64::from(max_generation_level).min(64) } else { 0 }
}

/// Largest `DEVICE_LOCAL` Vulkan memory heap size in bytes (`VkPhysicalDeviceMemoryProperties::memoryHeaps`),
/// which Turnip Darwin bounds by both physical memory and the client's GPU VA window (`va_size`); 0 if unavailable.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_working_set_bytes(device: *const NmbDevice) -> u64 {
    guard(0, || {
        let dev = get(device)?;
        // Serialize root `Device::raw()` (`Line::lend`) so concurrent callers cannot race across GPU recovery.
        let _raw_guard = dev.4.lock().unwrap_or_else(|e| e.into_inner());
        // SAFETY: `dev.0` is a live `Device`; `_raw_guard` serializes `raw()` so no prior `Line::lend`
        // handle is concurrently dropped while reading `vkGetPhysicalDeviceMemoryProperties`.
        let memory = unsafe {
            let raw = dev.0.raw();
            raw.instance.get_physical_device_memory_properties(raw.physical_device)
        };
        let count = (memory.memory_heap_count as usize).min(memory.memory_heaps.len());
        Ok(max_device_local_heap_bytes(
            memory.memory_heaps[..count].iter().map(|heap| (heap.flags.as_raw(), heap.size)),
        ))
    })
}

/// `maxThreadsPerThreadgroup` into the caller's three words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_max_threads_per_threadgroup(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null size".into());
        }
        let s = get(device)?.0.properties().max_threads_per_threadgroup;
        // SAFETY: the header's three words.
        unsafe { std::slice::from_raw_parts_mut(out, 3) }.copy_from_slice(&[s.width, s.height, s.depth]);
        Ok(true)
    })
}

/// The device selectors `nmb_device_answer` takes beyond Apple's private counts and flags: the selector and its kind
/// (the header's NMB_ANSWER_* values).
const PUBLIC_ANSWERS: &[(&str, u32)] = &[
    ("maxThreadgroupMemoryLength", 0),
    ("argumentBuffersSupport", 0),
    ("readWriteTextureSupport", 0),
    ("maxColorAttachments", 0),
    ("minConstantBufferAlignmentBytes", 0),
    ("maxArgumentBufferSamplerCount", 0),
    ("maxTessellationFactor", 0),
    ("deviceLinearReadOnlyTextureAlignmentBytes", 0),
    ("areRasterOrderGroupsSupported", 1),
    ("supportsRasterOrderGroups", 1),
    ("isDepth24Stencil8PixelFormatSupported", 1),
    ("areProgrammableSamplePositionsSupported", 1),
    ("supports32BitFloatFiltering", 1),
    ("supportsMemorylessRenderTargets", 1),
    ("supportsSamplerReductionMode", 1),
    ("supportsYCBCRFormats12", 1),
    ("supportsYCBCRPackedFormats12", 1),
    ("supportsSIMDGroup", 1),
    ("supportsShaderBarycentricCoordinates", 1),
    ("areBarycentricCoordsSupported", 1),
    ("supportsTessellation", 1),
    ("supportsIndirectTessellation", 1),
    ("minimumLinearTextureAlignmentForPixelFormat:", 2),
    ("supportsTextureSampleCount:", 3),
    ("supportsVertexAmplificationCount:", 3),
    ("supportsRasterizationRateMapWithLayerCount:", 3),
    ("supportsFamily:", 4),
    ("supportsPrimitiveType:", 3),
    ("supportsTextureWriteRoundingMode:", 4),
];

/// Every selector `nmb_device_answer` takes, with its kind, as C strings.
fn answer_selectors() -> &'static [(std::ffi::CString, u32)] {
    static ALL: std::sync::OnceLock<Vec<(std::ffi::CString, u32)>> = std::sync::OnceLock::new();
    ALL.get_or_init(|| {
        let counts = PrivateCount::ALL.into_iter().map(|c| (c.selector(), 0));
        let flags = PrivateFlag::ALL.into_iter().map(|f| (f.selector(), 1));
        counts
            .chain(flags)
            .chain(PUBLIC_ANSWERS.iter().copied())
            .map(|(s, kind)| (std::ffi::CString::new(s).expect("selector"), kind))
            .collect()
    })
}

/// The selector at `index` of the ones `nmb_device_answer` takes and its kind; null past the last.
///
/// # Safety
/// `kind` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_answer_selector(index: usize, kind: *mut u32) -> *const c_char {
    let Some((selector, k)) = answer_selectors().get(index) else { return std::ptr::null() };
    // SAFETY: the caller's contract.
    if let Some(kind) = unsafe { kind.as_mut() } {
        *kind = *k;
    }
    selector.as_ptr()
}

/// The families `supportsFamily:` answers true for every caller although rows of Apple's tables are not exact here; each such row stays
/// the runtime's refusal where it is used, and `nmb_device_family_waivers` names them. Core Image's Metal context needs Apple2
/// (`CIMetalDeviceIsSupported`) and QuartzCore batches 128 draws per command buffer without Apple3 (`MetalContext::flush`). Every
/// macOS 27 GPU is Mac2, and ANGLE's Metal display (`IsMetalRendererAvailable`) and ES 3.0 and WebKit's WebGPU adapter gate on it; Mac2's
/// rows past Apple3's share the gaps Apple3 waives but device notifications, which Metal.framework serves for a plugin device.
const TARGET_FAMILIES: [GpuFamily; 7] = [
    GpuFamily::Apple1,
    GpuFamily::Apple2,
    GpuFamily::Apple3,
    GpuFamily::Common1,
    GpuFamily::Common2,
    GpuFamily::Mac1,
    GpuFamily::Mac2,
];

/// The rows of Apple's tables the device does not meet in the target families `supportsFamily:` answers true (`TARGET_FAMILIES`), one
/// family per line ("Apple2 4: <row> ..."), into `out` (NUL-terminated); the length the whole text needs.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_family_waivers(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let d = &get(device)?.0;
        let mut text = String::new();
        for family in TARGET_FAMILIES {
            let blockers = d.family_blockers(family);
            text += &format!("{family:?} {}:", blockers.len());
            for r in &blockers {
                text += &format!(" {}", r.row.label());
                if let FamilyRow::Format(_, capability) = r.row {
                    text += &format!("/{capability:?}");
                }
                text += ";";
            }
            text.push('\n');
        }
        if !out.is_null() && size > 0 {
            let n = text.len().min(size - 1);
            // SAFETY: `out` holds `size` bytes (the caller's contract).
            unsafe {
                std::ptr::copy_nonoverlapping(text.as_ptr(), out.cast::<u8>(), n);
                *out.add(n) = 0;
            }
        }
        Ok(text.len())
    })
}

/// The rows that keep `family` (a raw `MTLGPUFamily`) from being claimed on this device, each with its state ("<row>: <state>"), one per
/// line, into `out` (NUL-terminated); the length the whole text needs. The family's burn-down, which the runtime's validation lane prints on
/// a test device, read here on the guest's own (gfxprobe families); a value that names no family says so.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_family_blockers(device: *const NmbDevice, family: i64, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let d = &get(device)?.0;
        let text = match GpuFamily::from_raw(family) {
            None => format!("{family} names no GPU family\n"),
            Some(family) => {
                let mut text = String::new();
                for r in d.family_blockers(family) {
                    text += &format!("{}", r.row.label());
                    if let FamilyRow::Format(_, capability) = r.row {
                        text += &format!("/{capability:?}");
                    }
                    text += &format!(": {:?}\n", r.state);
                }
                text
            }
        };
        if !out.is_null() && size > 0 {
            let n = text.len().min(size - 1);
            // SAFETY: `out` holds `size` bytes (the caller's contract).
            unsafe {
                std::ptr::copy_nonoverlapping(text.as_ptr(), out.cast::<u8>(), n);
                *out.add(n) = 0;
            }
        }
        Ok(text.len())
    })
}

fn device_answer(device: &NmbDevice, selector: &str, arg: u64) -> Result<u64, String> {
    let d = &device.0;
    let p = d.properties();
    let none = || format!("the device has no answer for {selector}");
    if let Some(c) = PrivateCount::ALL.into_iter().find(|c| c.selector() == selector) {
        return match c {
            PrivateCount::MaxComputeThreadgroupMemory => Ok(p.max_threadgroup_memory_length),
            _ => device.private().count(c).value().ok_or_else(none),
        };
    }
    if let Some(f) = PrivateFlag::ALL.into_iter().find(|f| f.selector() == selector) {
        return device.private().flag(f).value().map(u64::from).ok_or_else(none);
    }
    let gap = |r: Result<bool, metal2vulkan_runtime::RuntimeGap>| r.map(u64::from).map_err(|g| format!("{selector}: {g:?}"));
    let format_supported = |f: PixelFormat| d.pixel_format_capabilities(f) != metal2vulkan_runtime::FormatCapabilities::NONE;
    Ok(match selector {
        "maxThreadgroupMemoryLength" => p.max_threadgroup_memory_length,
        "argumentBuffersSupport" => p.argument_buffers_support.as_raw() as u64,
        "readWriteTextureSupport" => p.read_write_texture_support.as_raw() as u64,
        // The runtime's pass takes MAX_COLOR_ATTACHMENTS; the device's Vulkan limits bound what a pipeline links.
        "maxColorAttachments" => {
            let l = &p.description.limits;
            (MAX_COLOR_ATTACHMENTS as u64).min(l.max_color_attachments.min(l.max_fragment_output_attachments) as u64)
        }
        // The runtime binds a buffer at any offset within it (render.rs, setVertexBuffer); 4 is a scalar's alignment, which the shader's
        // own loads need.
        "minConstantBufferAlignmentBytes" => 4,
        // Metal's 2048 of a tier 2 device, held to what the Vulkan device binds of samplers (an argument buffer's sampler is a
        // resource ID into the device's sampler array). WebKit's WebGPU sizes its samplers per stage from it.
        "maxArgumentBufferSamplerCount" => {
            let l = &p.description.limits;
            2048u64
                .min(l.max_descriptor_set_update_after_bind_samplers as u64)
                .min(l.max_per_stage_descriptor_update_after_bind_samplers as u64)
        }
        "maxTessellationFactor" => tessellation_max_factor(
            d.enabled().features.contains(&metal2vulkan::device::VkFeature::TessellationShader),
            p.description.limits.max_tessellation_generation_level,
        ),
        "supportsTessellation" | "supportsIndirectTessellation" => (tessellation_max_factor(
            d.enabled().features.contains(&metal2vulkan::device::VkFeature::TessellationShader),
            p.description.limits.max_tessellation_generation_level,
        ) >= 16) as u64,
        "deviceLinearReadOnlyTextureAlignmentBytes" => {
            device.private().count(PrivateCount::DeviceLinearTextureAlignmentBytes).value().ok_or_else(none)?
        }
        "areRasterOrderGroupsSupported" | "supportsRasterOrderGroups" => gap(p.are_raster_order_groups_supported())?,
        "isDepth24Stencil8PixelFormatSupported" => gap(p.is_depth24_stencil8_pixel_format_supported())?,
        "areProgrammableSamplePositionsSupported" => gap(p.are_programmable_sample_positions_supported())?,
        "supports32BitFloatFiltering" => p.supports_32bit_float_filtering as u64,
        // A Memoryless texture is a transient render attachment (texture.rs), which every device makes.
        "supportsMemorylessRenderTargets" => 1,
        "supportsSamplerReductionMode" => gap(p.supports_sampler_reduction_mode())?,
        // Apple's SIMD-group functions: the family's SIMD-scoped barrier and permute rows are exact on the device.
        "supportsSIMDGroup" => {
            let rows = d.family_rows(GpuFamily::Apple9);
            let exact = |r: FeatureRow| rows.iter().any(|a| a.row == FamilyRow::Feature(r) && a.state == RowState::Exact);
            (exact(FeatureRow::SimdBarrier) && exact(FeatureRow::SimdPermute)) as u64
        }
        "supportsShaderBarycentricCoordinates" | "areBarycentricCoordsSupported" => {
            let rows = d.family_rows(GpuFamily::Apple7);
            let row = FamilyRow::Feature(FeatureRow::BarycentricCoordinates);
            rows.iter().any(|a| a.row == row && a.state == RowState::Exact) as u64
        }
        "supportsYCBCRFormats12" => format_supported(PixelFormat::YCBCR124202P) as u64,
        "supportsYCBCRPackedFormats12" => format_supported(PixelFormat::YCBCR124202PPACKED) as u64,
        "minimumLinearTextureAlignmentForPixelFormat:" => d
            .minimum_linear_texture_alignment_for_pixel_format(raw::<PixelFormat>(arg, "pixel format")?)
            .map_err(e("minimum linear texture alignment"))?,
        "supportsTextureSampleCount:" => gap(p.supports_texture_sample_count(arg))?,
        "supportsVertexAmplificationCount:" => gap(p.supports_vertex_amplification_count(arg))?,
        "supportsRasterizationRateMapWithLayerCount:" => gap(p.supports_rasterization_rate_map_with_layer_count(arg))?,
        "supportsFamily:" => {
            (d.supports_family(arg as i64) || TARGET_FAMILIES.iter().any(|f| f.raw() == arg as i64)) as u64
        }
        "supportsPrimitiveType:" => p.supports_primitive_type(arg) as u64,
        "supportsTextureWriteRoundingMode:" => p.supports_texture_write_rounding_mode(arg) as u64,
        _ => return Err(format!("{selector} is not a device query of the bridge")),
    })
}

/// The runtime's answer on the device to `selector` (one `nmb_device_answer_selector` lists), with `arg` for a selector that takes one.
/// False, with the reason, where the device has no answer of its own.
///
/// # Safety
/// `selector` is a C string; `out` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_answer(device: *const NmbDevice, selector: *const c_char, arg: u64, out: *mut u64) -> bool {
    guard(false, || {
        if selector.is_null() || out.is_null() {
            return Err("null selector or answer".into());
        }
        // SAFETY: the caller's contract.
        let selector = unsafe { CStr::from_ptr(selector) }.to_str().map_err(e("selector"))?;
        let answer = device_answer(get(device)?, selector, arg)?;
        // SAFETY: as above.
        unsafe { *out = answer };
        Ok(true)
    })
}

/// `requiredLinearTextureBytesPerRowForDescriptor:` (Apple SPI): a row of `width` texels of `format` rounded up to the format's
/// linear alignment, from the runtime's format description; 0, with the reason, for a format no buffer can back.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_linear_bytes_per_row(device: *const NmbDevice, format: u64, width: u64) -> u64 {
    guard(0, || {
        let d = &get(device)?.0;
        let alignment = d
            .minimum_linear_texture_alignment_for_pixel_format(raw::<PixelFormat>(format, "pixel format")?)
            .map_err(e("linear texture"))?;
        let info = d.pixel_format_info(format);
        // Flags bit 0x400: a format of blocks, which the alignment query has refused already.
        if info.flags & 0x400 != 0 || info.words[0] == 0 {
            return Err(format!("pixel format {format} has no texel size"));
        }
        Ok((width * info.words[0]).div_ceil(alignment) * alignment)
    })
}

/// `vendorName`: the Vulkan device's PCI vendor, named where the ID is a known GPU vendor's, else the ID itself.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_vendor_name(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let id = get(device)?.0.properties().vendor_id;
        let name = match id {
            0x5143 => "Qualcomm".to_string(),
            0x106b => "Apple".to_string(),
            0x10de => "NVIDIA".to_string(),
            0x1002 => "AMD".to_string(),
            0x8086 => "Intel".to_string(),
            0x13b5 => "ARM".to_string(),
            _ => format!("0x{id:04x}"),
        };
        Ok(copy_out(&name, out, size))
    })
}

// ---- buffers ----

/// A buffer: the runtime's, behind what keeps its purgeable state (NativeMetalPurge.rs), and whether it has a CPU pointer.
pub struct NmbBuffer(Resource<Buffer>, bool);

impl NmbBuffer {
    fn of(buffer: Resource<Buffer>) -> Result<NmbBuffer, String> {
        let cpu = buffer.live()?.contents().is_some();
        Ok(NmbBuffer(buffer, cpu))
    }
}

/// # Safety
/// `bytes` is null or holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new(device: *mut NmbDevice, length: u64, options_word: u64, bytes: *const c_void) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let device = get(device)?;
        let options = options(options_word)?;
        let buffer = if bytes.is_null() {
            device.0.new_buffer(length, options)
        } else {
            // SAFETY: the caller's contract.
            let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length as usize) };
            device.0.new_buffer_with_bytes(bytes, options)
        };
        Ok(boxed(NmbBuffer::of(Resource::kept(&device.3, buffer.map_err(er("buffer"))?, (length, options)))?))
    })
}

/// # Safety
/// `pointer` is page aligned, holds `length` bytes and stays mapped until the buffer is released.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new_no_copy(device: *mut NmbDevice, pointer: *mut c_void, length: u64, options_word: u64)
                                                -> *mut NmbBuffer {
    // SAFETY: the caller's contract.
    unsafe { no_copy(device, pointer, length, options_word, None) }
}

/// The C side of a no-copy deallocator: `release(context, pointer, length)`.
pub type NmbRelease = unsafe extern "C" fn(*mut c_void, *mut c_void, u64);

struct ReleaseContext(*mut c_void);
// SAFETY: the caller hands the context over for a call on any thread (Metal's deallocator contract).
unsafe impl Send for ReleaseContext {}

/// `nmb_buffer_new_no_copy` with Metal's deallocator: `release` runs once, on any thread, when the runtime frees its import of the pages
/// (the last buffer over them and every command buffer using them are gone), so the pages stay pinned until then and are never unmapped
/// under the GPU. A refused call never runs it: the caller still owns `context`.
///
/// # Safety
/// `pointer` is page aligned, holds `length` bytes and stays mapped until `release` runs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new_no_copy_releasing(device: *mut NmbDevice, pointer: *mut c_void, length: u64, options_word: u64,
                                                          release: Option<NmbRelease>, context: *mut c_void) -> *mut NmbBuffer {
    let deallocator = release.map(|release| {
        let context = ReleaseContext(context);
        Box::new(move |pointer: NonNull<u8>, length: u64| {
            let context = context;
            // SAFETY: the caller's contract.
            unsafe { release(context.0, pointer.as_ptr() as *mut c_void, length) }
        }) as Deallocator
    });
    // SAFETY: the caller's contract.
    unsafe { no_copy(device, pointer, length, options_word, deallocator) }
}

/// The pages each no-copy range had when a buffer was last made over exactly it (`pages_identity`), under the device's no-copy gate.
/// The runtime puts a no-copy buffer over exactly the bytes a live one was made over in that one's import, so over the pages that
/// were there then (`host_aliases.rs`); Metal wires the pages at the address when it makes each buffer. CoreAnimation's render
/// server maps a client's new shared memory (and IOSurfaces) where an earlier one was while its no-copy buffers still live in its
/// caches: the GPU drew the earlier pages, another text mask in a label's place (GFXBench's test list; Metal Check case 40).
#[derive(Default)]
pub struct NoCopyPages {
    seen: std::collections::HashMap<(u64, u64), u64>,
    /// Whether `seen` was ever emptied to bound it: a range without a note may then have a live buffer over it.
    forgot: bool,
}

const NO_COPY_RANGES_NOTED: usize = 8192;
/// Ranges checked, and ranges whose pages had changed (reported to the runtime as remapped).
static NO_COPY_REMAPS: [std::sync::atomic::AtomicU64; 2] = [const { std::sync::atomic::AtomicU64::new(0) }; 2];

/// What the pages under `length` bytes at `start` are, as the kernel names them: for each map entry over the range, the leaf VM
/// object's (hashed) id and the object offset at the range's first byte in it. A remap puts other objects there, and the object of
/// pages a live import pinned outlives the remap (the import holds it), so no new object takes its id while it lives. `None` where
/// a page has no object yet (memory never touched, so not what a live import pinned) or the range is not all mapped.
#[cfg(target_vendor = "apple")]
fn pages_identity(start: u64, length: u64) -> Option<u64> {
    use std::hash::{Hash, Hasher};
    // vm_region_submap_short_info_64 (mach/vm_region.h, packed to 4).
    #[repr(C, packed(4))]
    #[derive(Default)]
    struct Region {
        protection: i32,
        max_protection: i32,
        inheritance: u32,
        offset: u64,
        user_tag: u32,
        ref_count: u32,
        shadow_depth: u16,
        external_pager: u8,
        share_mode: u8,
        is_submap: i32,
        behavior: i32,
        object_id: u32,
        user_wired_count: u16,
    }
    unsafe extern "C" {
        static mach_task_self_: u32;
        fn mach_vm_region_recurse(task: u32, address: *mut u64, size: *mut u64, depth: *mut u32, info: *mut i32, count: *mut u32) -> i32;
    }
    let end = start.checked_add(length)?;
    let mut hash = std::collections::hash_map::DefaultHasher::new();
    let mut at = start;
    while at < end {
        let (mut address, mut size, mut depth) = (at, 0u64, 64u32);
        let mut region = Region::default();
        let mut count = (std::mem::size_of::<Region>() / 4) as u32;
        // SAFETY: the out-parameters are this frame's, `count` words of `region`; the call reads no memory of the range.
        let status = unsafe {
            mach_vm_region_recurse(mach_task_self_, &mut address, &mut size, &mut depth, (&raw mut region).cast(), &mut count)
        };
        let (object, offset) = (region.object_id, region.offset);
        if status != 0 || address > at || object == 0 {
            return None;
        }
        (at, object, offset + (at - address)).hash(&mut hash);
        at = address.checked_add(size)?;
    }
    Some(hash.finish())
}

#[cfg(not(target_vendor = "apple"))]
fn pages_identity(_: u64, _: u64) -> Option<u64> {
    None
}

/// Ranges checked and ranges found remapped since the device opened (`NoCopyPages`).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_no_copy_remaps(out: *mut u64) -> bool {
    use std::sync::atomic::Ordering::Relaxed;
    if out.is_null() {
        return false;
    }
    // SAFETY: the header's two words.
    let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
    out[0] = NO_COPY_REMAPS[0].load(Relaxed);
    out[1] = NO_COPY_REMAPS[1].load(Relaxed);
    true
}

unsafe fn no_copy(device: *mut NmbDevice, pointer: *mut c_void, length: u64, options_word: u64, deallocator: Option<Deallocator>)
                  -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let device = get(device)?;
        // SAFETY: the caller's contract.
        let base = NonNull::new(pointer as *mut u8).ok_or("null memory")?;
        // SAFETY: the caller's contract.
        let memory = unsafe { HostMemory::new(base) };
        let modes = options(options_word)?;
        // The runtime's live-import lookup and subsequent join are separate:
        // simultaneous first constructors can allocate distinct imports of the
        // same pages. Cover every native ABI no-copy call, including mixtures
        // of raw buffers and IOSurface textures. Each call still gets its own
        // buffer object. This ABI passes no dma-buf source; a deallocator runs
        // only when an import is freed, never under this gate. Drop it before
        // returning/formatting a failure; GPU work and resource release never
        // take it. A device's unrelated APIs and other devices remain separate.
        // The gate also holds each range's pages when a buffer was last made over it: pages other than those now (a remap) are
        // reported to the runtime first, so the buffer imports the pages at the address instead of joining a live import of the
        // earlier ones (`NoCopyPages`).
        let buffer = {
            use std::sync::atomic::Ordering::Relaxed;
            let mut gate = device.2.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
            let range = (pointer as u64, length);
            let now = pages_identity(range.0, range.1);
            let changed = match gate.seen.get(&range) {
                Some(&noted) => now != Some(noted),
                None => gate.forgot || now.is_none(),
            };
            NO_COPY_REMAPS[0].fetch_add(1, Relaxed);
            if changed {
                NO_COPY_REMAPS[1].fetch_add(1, Relaxed);
                device.0.host_range_remapped(base, length);
            }
            // SAFETY: as above.
            let buffer = unsafe { device.0.new_buffer_with_bytes_no_copy(memory, length, modes, deallocator) };
            // Noted as they are once the buffer pinned them (pinning for writing may give the range objects of its own).
            match (&buffer, pages_identity(range.0, range.1)) {
                (Ok(_), Some(pages)) => {
                    if gate.seen.len() >= NO_COPY_RANGES_NOTED && !gate.seen.contains_key(&range) {
                        gate.seen.clear();
                        gate.forgot = true;
                    }
                    gate.seen.insert(range, pages);
                }
                _ => {
                    gate.seen.remove(&range);
                }
            }
            buffer
        };
        Ok(boxed(NmbBuffer::of(Resource::fixed(buffer.map_err(er("no-copy buffer"))?))?))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_release(buffer: *mut NmbBuffer) {
    release(buffer)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_contents(buffer: *const NmbBuffer) -> *mut c_void {
    guard(std::ptr::null_mut(), || {
        let buffer = get(buffer)?;
        // The pointer is the buffer's for its life, as Metal's is: one handed out keeps the buffer's memory where it is.
        if buffer.1 {
            buffer.0.pin();
        }
        Ok(buffer.0.live()?.contents().map_or(std::ptr::null_mut(), |p| p.as_ptr() as *mut c_void))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_length(buffer: *const NmbBuffer) -> u64 {
    guard(0, || Ok(get(buffer)?.0.bytes()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_gpu_address(buffer: *const NmbBuffer) -> u64 {
    guard(0, || {
        let buffer = &get(buffer)?.0;
        // The address is the buffer's for its life too.
        buffer.pin();
        Ok(buffer.live()?.gpu_address().0)
    })
}

// ---- heaps ----

pub struct NmbHeap(Resource<Heap>);

/// `newHeapWithDescriptor:`: type (0 automatic, 1 placement), size, resource options. Sparse heaps are not made here.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new(device: *mut NmbDevice, heap_type: u64, size: u64, options_word: u64) -> *mut NmbHeap {
    guard(std::ptr::null_mut(), || {
        let device = get(device)?;
        let heap_type = HeapType::from_raw(heap_type).map_err(e("heap type"))?;
        if heap_type == HeapType::Sparse {
            return Err("sparse heaps are not implemented".into());
        }
        let options = options(options_word)?;
        let heap = device.0.new_heap(&HeapDescriptor::new(heap_type, size, options)).map_err(er("heap"))?;
        Ok(boxed(NmbHeap(Resource::kept(&device.3, heap, (heap_type, size, options)))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_release(heap: *mut NmbHeap) {
    release(heap)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.0.bytes()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_used_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.0.peek().map_or(0, |heap| heap.used_size())))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_allocated_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.0.peek().map_or(0, |heap| heap.current_allocated_size())))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_max_available_size(heap: *const NmbHeap, alignment: u64) -> u64 {
    guard(0, || {
        let heap = &get(heap)?.0;
        if let Some(heap) = heap.peek() {
            return heap.max_available_size(alignment).map_err(e("heap available size"));
        }
        // A discarded heap holds nothing (no resource placed in it lives): an empty heap's answer, placing nothing.
        if alignment != 0 && !alignment.is_power_of_two() {
            return Err(format!("heap available size: alignment {alignment} is not a power of two"));
        }
        Ok(match heap.recipe() {
            Some((HeapType::Automatic, ..)) => heap.bytes(),
            _ => 0,
        })
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_set_purgeable_state(heap: *const NmbHeap, state: u64) -> u64 {
    guard(0, || {
        let state = PurgeableState::from_raw(state).map_err(e("purgeable state"))?;
        get(heap)?.0.set_state(state)
    })
}

/// A buffer in the heap: automatic heaps place it, a placement heap takes `offset` (`u64::MAX` asks for automatic placement).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_buffer(heap: *const NmbHeap, length: u64, options_word: u64, offset: u64) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        // The tie comes first: a heap that holds a resource is not discarded.
        let (tie, heap) = (get(heap)?.0.tie(), get(heap)?.0.live()?);
        let options = options(options_word)?;
        let buffer = if offset == u64::MAX { heap.new_buffer(length, options) } else { heap.new_buffer_at_offset(length, options, offset) };
        Ok(boxed(NmbBuffer::of(Resource::tied(buffer.map_err(er("heap buffer"))?, tie))?))
    })
}

/// A texture in the heap, placed as `nmb_heap_new_buffer` places a buffer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_texture(heap: *const NmbHeap, descriptor: *const NmbTextureDescriptor, offset: u64) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let (tie, heap) = (get(heap)?.0.tie(), get(heap)?.0.live()?);
        let descriptor = texture_descriptor(descriptor)?;
        let texture = if offset == u64::MAX { heap.new_texture(&descriptor) } else { heap.new_texture_at_offset(&descriptor, offset) };
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(er("heap texture"))?, tie))))
    })
}

/// `heapTextureSizeAndAlignWithDescriptor:`: the bytes the texture takes of a heap and the alignment of its offset, into `out[0]` and
/// `out[1]`; false, with the reason, for a descriptor the runtime refuses.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_heap_texture_size_and_align(device: *const NmbDevice, descriptor: *const NmbTextureDescriptor, out: *mut u64) -> bool {
    guard(false, || {
        let answer = get(device)?.0.heap_texture_size_and_align(&texture_descriptor(descriptor)?).map_err(e("heap texture size"))?;
        let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
        (out[0], out[1]) = (answer.size, answer.align);
        Ok(true)
    })
}

/// `heapBufferSizeAndAlignWithLength:options:`, as `nmb_device_heap_texture_size_and_align` answers a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_heap_buffer_size_and_align(device: *const NmbDevice, length: u64, options_word: u64, out: *mut u64) -> bool {
    guard(false, || {
        let answer = get(device)?.0.heap_buffer_size_and_align(length, options(options_word)?);
        let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
        (out[0], out[1]) = (answer.size, answer.align);
        Ok(true)
    })
}

// ---- textures ----

#[repr(C)]
pub struct NmbTextureDescriptor {
    pub kind: u64,
    pub format: u64,
    pub width: u64,
    pub height: u64,
    pub depth: u64,
    pub levels: u64,
    pub samples: u64,
    pub array_length: u64,
    pub usage: u64,
    pub options: u64,
    pub rotation: u64,
    pub framebuffer_only: u64,
    pub is_drawable: u64,
    pub swizzle: u64,
    pub allow_gpu_optimized_contents: u64,
    pub parent_relative_level: u64,
    pub parent_relative_slice: u64,
}

// Bit 32 distinguishes an explicit all-zero swizzle from an omitted descriptor field.
fn swizzle_of(packed: u64) -> Result<Option<TextureSwizzleChannels>, String> {
    if packed == 0 { return Ok(None); }
    let channel = |shift: u32| raw::<TextureSwizzle>((packed >> shift) & 0xff, "texture swizzle");
    Ok(Some(TextureSwizzleChannels { red: channel(0)?, green: channel(8)?, blue: channel(16)?, alpha: channel(24)? }))
}
fn swizzle_packed(s: TextureSwizzleChannels) -> u64 {
    (1u64 << 32) | s.red.as_raw() as u64 | (s.green.as_raw() as u64) << 8 | (s.blue.as_raw() as u64) << 16 | (s.alpha.as_raw() as u64) << 24
}
pub struct NmbTexture(Resource<Texture>);

fn texture_descriptor(d: *const NmbTextureDescriptor) -> Result<TextureDescriptor, String> {
    let d = get(d)?;
    let mut out = TextureDescriptor::default();
    out.texture_type = raw::<TextureType>(d.kind, "texture type")?;
    out.pixel_format = raw::<PixelFormat>(d.format, "pixel format")?;
    out.width = d.width;
    out.height = d.height;
    out.depth = d.depth;
    out.mipmap_level_count = d.levels;
    out.sample_count = d.samples;
    out.array_length = d.array_length;
    out.usage = raw::<TextureUsage>(d.usage, "texture usage")?;
    out.resource_options = options(d.options)?;
    out.rotation = d.rotation;
    out.framebuffer_only = d.framebuffer_only != 0;
    out.is_drawable = d.is_drawable != 0;
    out.allow_gpu_optimized_contents = d.allow_gpu_optimized_contents != 0;
    if let Some(swizzle) = swizzle_of(d.swizzle)? { out.swizzle = swizzle; }
    Ok(out)
}

#[cfg(test)]
mod texture_descriptor_tests {
    use super::*;

    #[test]
    fn heap_layout_preserves_the_callers_optimization_policy() {
        let mut descriptor = NmbTextureDescriptor {
            kind: TextureType::Type2D.as_raw() as u64,
            format: PixelFormat::RGBA16Float.as_raw() as u64,
            width: 242, height: 242, depth: 1, levels: 1, samples: 1, array_length: 1,
            usage: TextureUsage::SHADER_READ.as_raw() as u64,
            options: ResourceOptions::private().raw(),
            rotation: 0, framebuffer_only: 0, is_drawable: 0, swizzle: 0,
            allow_gpu_optimized_contents: 0,
            parent_relative_level: 0, parent_relative_slice: 0,
        };
        assert!(!texture_descriptor(&descriptor).unwrap().allow_gpu_optimized_contents);
        descriptor.allow_gpu_optimized_contents = 1;
        assert!(texture_descriptor(&descriptor).unwrap().allow_gpu_optimized_contents);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new(device: *mut NmbDevice, descriptor: *const NmbTextureDescriptor) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        let device = get(device)?;
        let texture = device.0.new_texture(&descriptor).map_err(er("texture"))?;
        // A drawable's texture is the display's: never discarded.
        Ok(boxed(NmbTexture(match descriptor.is_drawable {
            true => Resource::fixed(texture),
            false => Resource::kept(&device.3, texture, descriptor),
        })))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_buffer(buffer: *mut NmbBuffer, descriptor: *const NmbTextureDescriptor, offset: u64,
                                            bytes_per_row: u64, iosurface: bool) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        // The tie comes first: a buffer with a texture over its bytes is not discarded.
        let (tie, buffer) = (get(buffer)?.0.tie(), get(buffer)?.0.live()?);
        let texture = if iosurface {
            buffer.new_texture_with_iosurface_plane(&descriptor, IoSurfacePlane::new(offset, bytes_per_row, false))
        } else {
            buffer.new_texture(&descriptor, offset, bytes_per_row)
        };
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(er("texture over buffer"))?, tie))))
    })
}

/// `newTextureWithDescriptor:iosurface:plane:` over a surface with planes: `offset` and `bytes_per_row` are the asked plane's, and a
/// two-plane surface also gives its OSType, the asked plane, its size, plane 1's offset and rows (`chroma`, 0 and 0 for one plane),
/// and its optional `kIOSurfaceYCbCrMatrix` attachment string (null if absent), which a two-plane texture reads its second plane
/// and color matrix from.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_surface(buffer: *mut NmbBuffer, descriptor: *const NmbTextureDescriptor, offset: u64,
                                             bytes_per_row: u64, pixel_format: u32, plane: u64, width: u64, height: u64,
                                             chroma_offset: u64, chroma_bytes_per_row: u64,
                                             ycbcr_matrix: *const c_char) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        let (tie, buffer) = (get(buffer)?.0.tie(), get(buffer)?.0.live()?);
        let mut surface = IoSurfacePlane::new(offset, bytes_per_row, true);
        if chroma_bytes_per_row != 0 {
            let mut facts = IoSurfaceYCbCr::new(pixel_format, plane, [width, height], chroma_offset, chroma_bytes_per_row);
            if !ycbcr_matrix.is_null() {
                // SAFETY: caller passes a NUL-terminated UTF-8 string (IOSurfaceYCbCrMatrix) or null.
                if let Ok(name) = unsafe { CStr::from_ptr(ycbcr_matrix) }.to_str() {
                    if !name.is_empty() {
                        facts = facts.with_matrix(SurfaceYCbCrMatrix::from_attachment(name));
                    }
                }
            }
            // A two-plane YCbCr texture that is only sampled is made over the surface's planes alone where the runtime can
            // (bridge patch 0035): no converted image of the picture's size is made or kept for it. Any call but a slot binding
            // makes the texture with its image, as it was always made, and uses that from then on.
            if ycbcr_planes_on() {
                let light = buffer.new_texture_with_iosurface_plane(&descriptor, surface.with_ycbcr(facts.with_planes_alone()));
                let light = light.map_err(er("texture over surface"))?;
                if !light.is_planes_alone() {
                    return Ok(boxed(NmbTexture(Resource::tied(light, tie))));
                }
                let (buffer, whole) = (Buffer::clone(&buffer), surface.with_ycbcr(facts));
                let make = move || buffer.new_texture_with_iosurface_plane(&descriptor, whole).map_err(er("texture over surface"));
                return Ok(boxed(NmbTexture(Resource::forms(light, tie, make))));
            }
            surface = surface.with_ycbcr(facts);
        }
        let texture = buffer.new_texture_with_iosurface_plane(&descriptor, surface);
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(er("texture over surface"))?, tie))))
    })
}

/// False where `NATIVE_METAL_YCBCR_PLANES=0` (the boot argument `gpu-ycbcr-planes=0`) or `/private/var/ngpu/debug/no-ycbcr-planes`
/// exists: every two-plane YCbCr surface texture is then made with its converted image, as before bridge patch 0035, for a
/// comparison on the same image. Read once.
fn ycbcr_planes_on() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| {
        std::env::var_os("NATIVE_METAL_YCBCR_PLANES").is_none_or(|value| value != "0")
            && !std::path::Path::new("/private/var/ngpu/debug/no-ycbcr-planes").exists()
    })
}

/// The process's two-plane YCbCr surface textures, into the caller's fourteen words: made over their planes alone, made with their
/// converted image, images made later for a texture over its planes at a slot binding that needed one, textures over their planes
/// that another call made whole, the converted images alive now and the bytes they and their staging copies hold; then the
/// textures whose planes a function reads in place, and those that keep their image alone by the reason: the device, the layout
/// (another format, plane 1), a swizzle, the planes' offset, their element count, planes past the surface, no texel buffer view.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_ycbcr_surface_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's fourteen words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 14) };
        let (c, w) = (metal2vulkan_runtime::ycbcr_surface_counts(), get(device)?.0.work_counts());
        out.copy_from_slice(&[c.planes_alone, c.with_image, c.images_later, crate::purge::made_whole(), c.images_alive, c.image_bytes_alive,
                              w.ycbcr_textures_in_place, w.ycbcr_images_kept_device, w.ycbcr_images_kept_layout,
                              w.ycbcr_images_kept_swizzle, w.ycbcr_images_kept_alignment, w.ycbcr_images_kept_elements,
                              w.ycbcr_images_kept_reach, w.ycbcr_images_kept_view]);
        Ok(true)
    })
}

/// `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` (Apple SPI).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_linear(buffer: *mut NmbBuffer, descriptor: *const NmbTextureDescriptor, offset: u64, bytes_per_row: u64,
                                         bytes_per_image: u64) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        let (tie, buffer) = (get(buffer)?.0.tie(), get(buffer)?.0.live()?);
        let texture = buffer.new_linear_texture(&descriptor, offset, bytes_per_row, bytes_per_image);
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(er("linear texture"))?, tie))))
    })
}

/// A view of `texture`: of the whole texture as `format` where `whole`, else of `levels` and `slices` (start, count) as `format` and `kind`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_view(texture: *mut NmbTexture, format: u64, kind: u64, levels: *const u64, slices: *const u64, whole: bool)
                                       -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        // The tie comes first: a texture with a view of it is not discarded, since the view shares its memory.
        let (tie, t) = (get(texture)?.0.tie(), get(texture)?.0.live()?);
        let format = raw::<PixelFormat>(format, "pixel format")?;
        let view = if whole {
            t.new_texture_view(format)
        } else {
            if levels.is_null() || slices.is_null() {
                return Err("null levels or slices".into());
            }
            // SAFETY: the header's two words each.
            let (l, s) = unsafe { (std::slice::from_raw_parts(levels, 2), std::slice::from_raw_parts(slices, 2)) };
            let ranges = (l[0]..l[0].checked_add(l[1]).ok_or("levels overflow")?, s[0]..s[0].checked_add(s[1]).ok_or("slices overflow")?);
            t.new_texture_view_with_levels_slices(format, raw::<TextureType>(kind, "texture type")?, ranges.0, ranges.1)
        };
        Ok(boxed(NmbTexture(Resource::tied(view.map_err(er("texture view"))?, tie))))
    })
}

/// `setPurgeableState:` on a texture: the answer as Metal's raw state, 0 where it fails. Bit 8 is set where the texture's contents
/// were discarded and placing it again failed: the answer's low byte is still Empty, and the reason is the last error.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_set_purgeable_state(texture: *const NmbTexture, state: u64) -> u64 {
    guard(0, || {
        let state = PurgeableState::from_raw(state).map_err(e("purgeable state"))?;
        get(texture)?.0.set_state(state)
    })
}

/// `setPurgeableState:` on a buffer, as on a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_set_purgeable_state(buffer: *const NmbBuffer, state: u64) -> u64 {
    guard(0, || {
        let state = PurgeableState::from_raw(state).map_err(e("purgeable state"))?;
        get(buffer)?.0.set_state(state)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_release(texture: *mut NmbTexture) {
    release(texture)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_describe(texture: *const NmbTexture, out: *mut NmbTextureDescriptor) {
    guard((), || {
        let t = get(texture)?.0.slot()?;
        let out = get_mut(out)?;
        *out = NmbTextureDescriptor {
            kind: t.texture_type().as_raw() as u64,
            format: t.pixel_format().as_raw() as u64,
            width: t.width(),
            height: t.height(),
            depth: t.depth(),
            levels: t.mipmap_level_count(),
            samples: t.sample_count(),
            array_length: t.array_length(),
            usage: t.usage().as_raw() as u64,
            options: t.resource_options().raw(),
            rotation: t.rotation(),
            framebuffer_only: u64::from(t.framebuffer_only()),
            is_drawable: u64::from(t.is_drawable()),
            swizzle: swizzle_packed(t.swizzle()),
            allow_gpu_optimized_contents: u64::from(t.allow_gpu_optimized_contents()),
            parent_relative_level: t.parent_relative_level(),
            parent_relative_slice: t.parent_relative_slice(),
        };
        Ok(())
    })
}

fn region(r: *const u64) -> Result<Region, String> {
    if r.is_null() {
        return Err("null region".into());
    }
    // SAFETY: the header's six words.
    let r = unsafe { std::slice::from_raw_parts(r, 6) };
    Ok(Region::new_3d(r[0], r[1], r[2], r[3], r[4], r[5]))
}

fn triple(v: *const u64) -> Result<[u64; 3], String> {
    if v.is_null() {
        return Err("null origin or size".into());
    }
    // SAFETY: the header's three words.
    let v = unsafe { std::slice::from_raw_parts(v, 3) };
    Ok([v[0], v[1], v[2]])
}

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_texture_replace(texture: *mut NmbTexture, region_words: *const u64, level: u64, slice: u64,
                                             bytes: *const c_void, bytes_per_row: u64, bytes_per_image: u64, length: u64) -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length as usize) };
        get(texture)?.0.live()?.replace_region(region(region_words)?, level, slice, bytes, bytes_per_row, bytes_per_image)
            .map_err(e("replace region"))?;
        Ok(true)
    })
}

/// # Safety
/// `bytes` holds `length` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_texture_get_bytes(texture: *const NmbTexture, bytes: *mut c_void, bytes_per_row: u64, bytes_per_image: u64,
                                               length: u64, region_words: *const u64, level: u64, slice: u64) -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts_mut(bytes as *mut u8, length as usize) };
        get(texture)?.0.live()?.get_bytes(bytes, bytes_per_row, bytes_per_image, region(region_words)?, level, slice)
            .map_err(e("get bytes"))?;
        Ok(true)
    })
}

// ---- libraries and functions ----

pub struct NmbLibrary(Library, Vec<String>);
pub struct NmbFunction(Function);

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_library_new(device: *mut NmbDevice, bytes: *const c_void, length: usize, air: bool) -> *mut NmbLibrary {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        if bytes.is_null() || length == 0 {
            return Err("no library bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length) };
        let library = if air {
            device.new_library_with_compile_library(metal2vulkan::library::Library::from_air(bytes).map_err(e("AIR"))?)
        } else {
            device.new_library_with_data(crate::air_slice(bytes).ok_or("metallib without an AIR64 slice")?).map_err(e("metallib"))?
        };
        let names = library.function_names();
        Ok(boxed(NmbLibrary(library, names)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_release(library: *mut NmbLibrary) {
    release(library)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_function_count(library: *const NmbLibrary) -> u32 {
    guard(0, || Ok(get(library)?.1.len() as u32))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_function_name(library: *const NmbLibrary, index: u32, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let names = &get(library)?.1;
        Ok(copy_out(names.get(index as usize).ok_or("function index")?, out, size))
    })
}

/// # Safety
/// `name` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new(library: *mut NmbLibrary, name: *const c_char) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() {
            return Err("null function name".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        Ok(boxed(NmbFunction(get(library)?.0.new_function_with_name(name).map_err(e("function"))?)))
    })
}

#[repr(C)]
pub struct NmbConstant {
    pub kind: u64,
    pub index: u64,
    pub name: *const c_char,
    pub bytes: *const c_void,
    pub length: u64,
}

/// # Safety
/// `name` is a C string; `constants` holds `count` entries whose names are C strings (or null) and whose bytes hold `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_specialized(library: *mut NmbLibrary, name: *const c_char, constants: *const NmbConstant,
                                                      count: u32) -> *mut NmbFunction {
    // SAFETY: the caller's contract.
    unsafe { specialized(library, name, constants, count, false) }
}

/// The same with every declared constant the caller did not give a value set to zero (false for a bool). Metal accepts a function
/// whose code reads a constant nobody set; the translator needs a value (`NeedsInput(FunctionConstant)`), and zero is what such a
/// read yields there. The frontend retries a pipeline with this variant only after the specialized one was refused for that reason.
///
/// # Safety
/// As for `nmb_function_new_specialized`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_specialized_zero_rest(library: *mut NmbLibrary, name: *const c_char,
                                                                constants: *const NmbConstant, count: u32) -> *mut NmbFunction {
    // SAFETY: the caller's contract.
    unsafe { specialized(library, name, constants, count, true) }
}

unsafe fn specialized(library: *mut NmbLibrary, name: *const c_char, constants: *const NmbConstant, count: u32,
                      zero_rest: bool) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() || (constants.is_null() && count > 0) {
            return Err("null function name or constants".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        let constants = if count == 0 { &[][..] } else { unsafe { std::slice::from_raw_parts(constants, count as usize) } };
        let mut values = FunctionConstantValues::defaults();
        for c in constants {
            if c.bytes.is_null() {
                return Err("constant without bytes".into());
            }
            // SAFETY: the caller's contract.
            let bytes = unsafe { std::slice::from_raw_parts(c.bytes as *const u8, c.length as usize) };
            let value = FunctionConstantValue::new(raw::<DataType>(c.kind, "constant type")?, bytes.to_vec());
            if c.name.is_null() {
                values.by_index.insert(u32::try_from(c.index).map_err(e("constant index"))?, value);
            } else {
                // SAFETY: the caller's contract.
                let key = unsafe { CStr::from_ptr(c.name) }.to_str().map_err(e("constant name"))?;
                values.by_name.insert(key.to_string(), value);
            }
        }
        if zero_rest {
            let generic = get(library)?.0.new_function_with_name(name).map_err(e("function"))?;
            for (key, constant) in generic.function_constants_dictionary().map_err(e("function constants"))? {
                if values.by_name.contains_key(&key) || values.by_index.contains_key(&constant.index()) {
                    continue;
                }
                let ty = constant.data_type();
                let bytes = constant_bytes(ty.as_raw());
                if bytes == 0 {
                    return Err(format!("function constant {key} of type {}", ty.as_raw()));
                }
                values.by_index.insert(constant.index(), FunctionConstantValue::new(ty, vec![0; bytes]));
            }
        }
        let function = get(library)?.0.new_function_with_name_constant_values(name, &values).map_err(e("specialized function"))?;
        Ok(boxed(NmbFunction(function)))
    })
}

/// Packed bytes of a function constant's `MTLDataType` (scalars and vectors), 0 for a type that is not given a value.
fn constant_bytes(raw: u32) -> usize {
    // MTLDataType numbers each scalar family's 1-, 2-, 3- and 4-lane types consecutively; a value is packed, lanes times the scalar.
    let (first, scalar) = match raw {
        3..=6 => (3, 4),       // float
        16..=19 => (16, 2),    // half
        29..=32 => (29, 4),    // int
        33..=36 => (33, 4),    // uint
        37..=40 => (37, 2),    // short
        41..=44 => (41, 2),    // ushort
        45..=48 => (45, 1),    // char
        49..=52 => (49, 1),    // uchar
        53..=56 => (53, 1),    // bool
        81..=84 => (81, 8),    // long
        85..=88 => (85, 8),    // ulong
        121..=124 => (121, 2), // bfloat
        _ => return 0,
    };
    (raw - first + 1) as usize * scalar
}

/// The library's function `name` with every function constant it declares set to zero (false for a bool), for shader priming: a
/// function whose code uses a constant's value is otherwise refused (`NeedsInput(FunctionConstant)`), and this variant still takes its
/// module through decoding, translation and the driver. Null when a constant's type takes no value.
///
/// # Safety
/// `name` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_zero_constants(library: *mut NmbLibrary, name: *const c_char) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() {
            return Err("null function name".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        let library = &get(library)?.0;
        let generic = library.new_function_with_name(name).map_err(e("function"))?;
        let mut values = FunctionConstantValues::defaults();
        for (key, constant) in generic.function_constants_dictionary().map_err(e("function constants"))? {
            let ty = constant.data_type();
            let bytes = constant_bytes(ty.as_raw());
            if bytes == 0 {
                return Err(format!("function constant {key} of type {}", ty.as_raw()));
            }
            values.by_index.insert(constant.index(), FunctionConstantValue::new(ty, vec![0; bytes]));
        }
        let function = library.new_function_with_name_constant_values(name, &values).map_err(e("zero-specialized function"))?;
        Ok(boxed(NmbFunction(function)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_release(function: *mut NmbFunction) {
    release(function)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_type(function: *const NmbFunction) -> u64 {
    guard(0, || Ok(get(function)?.0.function_type().map_err(e("function type"))?.as_raw() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_attribute_count(function: *const NmbFunction) -> i32 {
    guard(-1, || Ok(get(function)?.0.stage_input_attributes().map_err(e("function attributes"))?.map_or(0, |a| a.len() as i32)))
}

/// # Safety
/// `name` has `capacity` writable bytes and `facts` holds five writable words.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_attribute_at(function: *const NmbFunction, at: u32, name: *mut c_char,
                                                capacity: usize, facts: *mut u64) -> usize {
    guard(0, || {
        let attributes = get(function)?.0.stage_input_attributes().map_err(e("function attributes"))?.unwrap_or_default();
        let a = attributes.get(at as usize).ok_or("function attribute index")?;
        if facts.is_null() { return Err("null attribute facts".into()); }
        let values = [a.attribute_index() as u64, a.attribute_type().as_raw() as u64, a.is_active() as u64,
                      a.is_patch_data() as u64, a.is_patch_control_point_data() as u64];
        // SAFETY: the caller supplies five writable words.
        unsafe { std::ptr::copy_nonoverlapping(values.as_ptr(), facts, values.len()); }
        Ok(copy_out(a.name(), name, capacity))
    })
}

/// `patchType`: 0 (none) for a function other than a post-tessellation vertex function.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_patch_type(function: *const NmbFunction) -> u64 {
    guard(0, || Ok(get(function)?.0.patch_type().map_err(e("patch type"))?.as_raw() as u64))
}

/// `patchControlPointCount`: -1 for no patch, or a patch that states no count.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_patch_control_point_count(function: *const NmbFunction) -> i64 {
    guard(-1, || Ok(get(function)?.0.patch_control_point_count().map_err(e("patch control point count"))?.map_or(-1, i64::from)))
}

// ---- pipelines and states ----

pub struct NmbComputePipeline(ComputePipelineState);
pub struct NmbRenderPipeline(RenderPipelineState);
pub struct NmbSampler(SamplerState);
pub struct NmbDepthStencil(DepthStencilState);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_new(device: *mut NmbDevice, function: *mut NmbFunction) -> *mut NmbComputePipeline {
    // SAFETY: null options names no array, the existing handles follow this ABI.
    unsafe { nmb_compute_pipeline_new_with_options(device, function, std::ptr::null()) }
}

/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_compute_pipeline_new_with_options(device: *mut NmbDevice, function: *mut NmbFunction,
                                                              options: *const NmbPipelineOptions) -> *mut NmbComputePipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_compute_pipeline_state_with_function(&get(function)?.0, &resolved);
        Ok(boxed(NmbComputePipeline(state.map_err(e("compute pipeline"))?)))
    })
}

#[repr(C)]
pub struct NmbComputePipelineDescriptor {
    pub function: *mut NmbFunction,
    pub max_threads: u64,
    pub multiple_of_execution_width: u64,
    pub indirect: u64,
    pub max_call_stack_depth: u64,
    pub adding_binary_functions: u64,
    pub mutability: [u64; 31],
    pub linked: *const *mut NmbFunction,
    pub linked_count: u64,
    pub private_linked: *const *mut NmbFunction,
    pub private_linked_count: u64,
    pub preloaded: *const *mut NmbDynamicLibrary,
    pub preloaded_count: u64,
    pub required_threads: [u32; 3],
}

/// A Metal dynamic library (`MTLDynamicLibrary`).
pub struct NmbDynamicLibrary(metal2vulkan_runtime::DynamicLibrary);

/// `newDynamicLibraryWithURL:error:`: the dynamic library in the file `path`. iPadOS 27's Core Image keeps its kernel language's
/// standard library so (CoreImage.framework/CoreImage.metallib, every function exported); without it Core Image loaded none of its
/// libraries ("Failed to load 'ci_stdlib' Metal library.") and crashed in program creation (iconservicesagent's icons went blank).
///
/// # Safety
/// `path` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_dynamic_library_new_with_url(device: *const NmbDevice, path: *const c_char) -> *mut NmbDynamicLibrary {
    guard(std::ptr::null_mut(), || {
        if path.is_null() {
            return Err("null dynamic library path".into());
        }
        // SAFETY: the caller's contract.
        let path = unsafe { CStr::from_ptr(path) }.to_str().map_err(e("dynamic library path"))?;
        let library = get(device)?.0.new_dynamic_library_with_url(std::path::Path::new(path)).map_err(e("dynamic library"))?;
        Ok(boxed(NmbDynamicLibrary(library)))
    })
}

/// `newDynamicLibrary:error:`: `library`, of type dynamic, as a dynamic library.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_dynamic_library_new(device: *const NmbDevice, library: *const NmbLibrary) -> *mut NmbDynamicLibrary {
    guard(std::ptr::null_mut(), || {
        let library = get(device)?.0.new_dynamic_library(&get(library)?.0).map_err(e("dynamic library"))?;
        Ok(boxed(NmbDynamicLibrary(library)))
    })
}

/// `installName`, NUL-terminated into `out`; the length it needs.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_dynamic_library_install_name(library: *const NmbDynamicLibrary, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let name = get(library)?.0.install_name().as_bytes().to_vec();
        if !out.is_null() && size > 0 {
            let n = name.len().min(size - 1);
            // SAFETY: the caller's contract: `size` writable bytes at `out`.
            unsafe {
                std::ptr::copy_nonoverlapping(name.as_ptr() as *const c_char, out, n);
                *out.add(n) = 0;
            }
        }
        Ok(name.len())
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_dynamic_library_release(library: *mut NmbDynamicLibrary) {
    release(library)
}

/// The dynamic libraries of a counted array of live handles, as a stage searches them.
fn preloaded_list(libraries: *const *mut NmbDynamicLibrary, count: u64) -> Result<metal2vulkan::pipeline::DynamicLibraries, String> {
    let mut out = metal2vulkan::pipeline::DynamicLibraries::new();
    if count == 0 {
        return Ok(out);
    }
    if libraries.is_null() {
        return Err("null preloaded libraries".into());
    }
    // SAFETY: the caller's contract: `count` live handles.
    let handles = unsafe { std::slice::from_raw_parts(libraries, usize::try_from(count).map_err(e("preloaded library count"))?) };
    for &library in handles {
        out = out.with_preloaded(get(library)?.0.preloaded_library());
    }
    Ok(out)
}

/// The linked functions of a counted array of live function handles.
fn linked_list(functions: *const *mut NmbFunction, count: u64) -> Result<Vec<LinkedFunction>, String> {
    if count == 0 {
        return Ok(Vec::new());
    }
    if functions.is_null() {
        return Err("null linked functions".into());
    }
    // SAFETY: the caller's contract: `count` live handles.
    let handles = unsafe { std::slice::from_raw_parts(functions, usize::try_from(count).map_err(e("linked function count"))?) };
    handles.iter().map(|&function| Ok(get(function)?.0.linked_function())).collect()
}

fn compute_descriptor(descriptor: *const NmbComputePipelineDescriptor) -> Result<ComputePipelineDescriptor, String> {
    let d = get(descriptor)?;
    let mut linked = LinkedFunctions::new();
    linked.functions = linked_list(d.linked, d.linked_count)?;
    linked.private_functions = linked_list(d.private_linked, d.private_linked_count)?;
    let kernel = get(d.function)?.0.function_descriptor().with_linked(linked).with_libraries(preloaded_list(d.preloaded, d.preloaded_count)?);
    let mut out = ComputePipelineDescriptor::new(StageSource::Function(kernel));
    out.max_total_threads_per_threadgroup = if d.max_threads == 0 { None } else { Some(u32::try_from(d.max_threads).map_err(e("compute max threads"))?) };
    if d.required_threads != [0; 3] {
        // The runtime validates the shape against its limits using a u64 volume.
        let [width, height, depth] = d.required_threads.map(u64::from);
        if (width * height).checked_mul(depth).is_none() {
            return Err("required compute threadgroup volume exceeds the runtime's range".into());
        }
        out.required_threads_per_threadgroup = Some(d.required_threads);
    }
    out.threadgroup_size_is_multiple_of_execution_width = d.multiple_of_execution_width != 0;
    out.support_indirect_command_buffers = d.indirect != 0;
    out.max_call_stack_depth = u32::try_from(d.max_call_stack_depth).map_err(e("compute stack depth"))?;
    out.support_adding_binary_functions = d.adding_binary_functions != 0;
    for (index, &mutability) in d.mutability.iter().enumerate() {
        if mutability != 0 {
            out.buffers.insert(index as u32, raw::<metal2vulkan::metal::Mutability>(mutability, "buffer mutability")?);
        }
    }
    Ok(out)
}

/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_compute_pipeline_new_with_descriptor(device: *mut NmbDevice, descriptor: *const NmbComputePipelineDescriptor,
                                                                 options: *const NmbPipelineOptions) -> *mut NmbComputePipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_compute_pipeline_state(&compute_descriptor(descriptor)?, &resolved).map_err(e("compute pipeline"))?;
        Ok(boxed(NmbComputePipeline(state)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_release(pipeline: *mut NmbComputePipeline) {
    release(pipeline)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_max_threads(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.max_total_threads_per_threadgroup() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_execution_width(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.thread_execution_width() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_static_memory_length(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(u64::from(get(pipeline)?.0.static_threadgroup_memory_length())))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_required_threads(pipeline: *const NmbComputePipeline, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null threadgroup size".into());
        }
        let shape = get(pipeline)?.0.required_threads_per_threadgroup();
        // SAFETY: the header's three writable words.
        unsafe { std::slice::from_raw_parts_mut(out, 3) }.copy_from_slice(&[shape.width, shape.height, shape.depth]);
        Ok(true)
    })
}

#[repr(C)]
pub struct NmbColorAttachment {
    pub format: u64,
    pub write_mask: u64,
    pub blending: u64,
    pub source_rgb: u64,
    pub destination_rgb: u64,
    pub rgb_operation: u64,
    pub source_alpha: u64,
    pub destination_alpha: u64,
    pub alpha_operation: u64,
}

#[repr(C)]
pub struct NmbVertexAttribute {
    pub format: u64,
    pub offset: u64,
    pub buffer: u64,
}

#[repr(C)]
pub struct NmbVertexLayout {
    pub stride: u64,
    pub step_function: u64,
    pub step_rate: u64,
}

#[repr(C)]
pub struct NmbRenderPipelineDescriptor {
    pub vertex: *mut NmbFunction,
    pub fragment: *mut NmbFunction,
    pub colors: [NmbColorAttachment; 8],
    pub depth_format: u64,
    pub stencil_format: u64,
    pub samples: u64,
    pub topology: u64,
    pub rasterization: u64,
    pub vertex_inputs: u64,
    pub attributes: [NmbVertexAttribute; 31],
    pub layouts: [NmbVertexLayout; 31],
    pub tessellation: NmbTessellation,
    pub vertex_linked: *const *mut NmbFunction,
    pub vertex_linked_count: u64,
    pub vertex_private_linked: *const *mut NmbFunction,
    pub vertex_private_linked_count: u64,
    pub fragment_linked: *const *mut NmbFunction,
    pub fragment_linked_count: u64,
    pub fragment_private_linked: *const *mut NmbFunction,
    pub fragment_private_linked_count: u64,
    pub vertex_preloaded: *const *mut NmbDynamicLibrary,
    pub vertex_preloaded_count: u64,
    pub fragment_preloaded: *const *mut NmbDynamicLibrary,
    pub fragment_preloaded_count: u64,
    /// `supportIndirectCommandBuffers`: an indirect command may name the state.
    pub indirect: u64,
}

/// A post-tessellation vertex function's state; `tessellates` 0 leaves the descriptor's tessellation unset.
#[repr(C)]
pub struct NmbTessellation {
    pub tessellates: u64,
    pub max_factor: u64,
    pub partition_mode: u64,
    pub factor_format: u64,
    pub factor_step_function: u64,
    pub output_winding: u64,
    pub control_point_index_type: u64,
    pub factor_scale_enabled: u64,
}

fn optional_format(value: u64) -> Result<Option<PixelFormat>, String> {
    if value == 0 { Ok(None) } else { raw::<PixelFormat>(value, "pixel format").map(Some) }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_new(device: *mut NmbDevice, descriptor: *const NmbRenderPipelineDescriptor) -> *mut NmbRenderPipeline {
    // SAFETY: null options names no array; the device/descriptor handles follow the existing ABI.
    unsafe { nmb_render_pipeline_new_with_options(device, descriptor, std::ptr::null()) }
}

#[repr(C)]
pub struct NmbPipelineOptions {
    pub flags: u64,
    pub archives: *const *mut NmbBinaryArchive,
    pub archive_count: usize,
}

/// # Safety
/// The options record and its counted archive array are valid for this call.
unsafe fn pipeline_options(options: *const NmbPipelineOptions) -> Result<PipelineOptions, String> {
    let mut resolved = PipelineOptions::default();
    if let Some(options) = unsafe { options.as_ref() } {
        resolved.options = PipelineOption::from_raw(options.flags);
        if options.archive_count > 0 {
            if options.archives.is_null() || options.archive_count > isize::MAX as usize / std::mem::size_of::<*mut NmbBinaryArchive>() {
                return Err("invalid binary archive array".into());
            }
            let archives = unsafe { std::slice::from_raw_parts(options.archives, options.archive_count) };
            for &archive in archives {
                resolved.binary_archives.push(get(archive)?.0.clone());
            }
        }
    }
    Ok(resolved)
}

/// # Safety
/// `options` is null or a valid record; its array holds `archive_count` live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_render_pipeline_new_with_options(device: *mut NmbDevice, descriptor: *const NmbRenderPipelineDescriptor,
                                                              options: *const NmbPipelineOptions) -> *mut NmbRenderPipeline {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        let resolved = unsafe { pipeline_options(options)? };
        let state = device.new_render_pipeline_state(&render_descriptor(descriptor)?, &resolved).map_err(e("render pipeline"))?;
        Ok(boxed(NmbRenderPipeline(state)))
    })
}

fn render_descriptor(descriptor: *const NmbRenderPipelineDescriptor) -> Result<RenderPipelineDescriptor, String> {
        let d = get(descriptor)?;
        // Each stage's linked functions ride on its function descriptor, as the compute pipeline's do (compute_descriptor).
        let stage_linked = |functions, count, private, private_count| -> Result<LinkedFunctions, String> {
            let mut linked = LinkedFunctions::new();
            linked.functions = linked_list(functions, count)?;
            linked.private_functions = linked_list(private, private_count)?;
            Ok(linked)
        };
        let vertex = get(d.vertex)?.0.function_descriptor()
            .with_linked(stage_linked(d.vertex_linked, d.vertex_linked_count, d.vertex_private_linked, d.vertex_private_linked_count)?)
            .with_libraries(preloaded_list(d.vertex_preloaded, d.vertex_preloaded_count)?);
        let mut out = RenderPipelineDescriptor::new(StageSource::Function(vertex));
        if !d.fragment.is_null() {
            let fragment = get(d.fragment)?.0.function_descriptor().with_linked(stage_linked(
                d.fragment_linked, d.fragment_linked_count, d.fragment_private_linked, d.fragment_private_linked_count)?)
                .with_libraries(preloaded_list(d.fragment_preloaded, d.fragment_preloaded_count)?);
            out.fragment = Some(StageSource::Function(fragment));
        }
        for (slot, c) in out.color_attachments.iter_mut().zip(d.colors.iter()) {
            if c.format == 0 {
                continue;
            }
            let mut a = ColorAttachmentDescriptor::new(raw::<PixelFormat>(c.format, "color format")?);
            a.write_mask = raw::<ColorWriteMask>(c.write_mask, "write mask")?;
            a.blending_enabled = c.blending != 0;
            a.source_rgb_blend_factor = raw::<BlendFactor>(c.source_rgb, "blend factor")?;
            a.destination_rgb_blend_factor = raw::<BlendFactor>(c.destination_rgb, "blend factor")?;
            a.rgb_blend_operation = raw::<BlendOperation>(c.rgb_operation, "blend operation")?;
            a.source_alpha_blend_factor = raw::<BlendFactor>(c.source_alpha, "blend factor")?;
            a.destination_alpha_blend_factor = raw::<BlendFactor>(c.destination_alpha, "blend factor")?;
            a.alpha_blend_operation = raw::<BlendOperation>(c.alpha_operation, "blend operation")?;
            *slot = Some(a);
        }
        out.depth_format = optional_format(d.depth_format)?;
        out.stencil_format = optional_format(d.stencil_format)?;
        out.raster_sample_count = d.samples.max(1) as u32;
        out.input_primitive_topology = raw::<PrimitiveTopologyClass>(d.topology, "topology")?;
        out.rasterization_enabled = d.rasterization != 0;
        out.support_indirect_command_buffers = d.indirect != 0;
        if d.vertex_inputs != 0 {
            let mut inputs = VertexDescriptor::new();
            for (i, a) in d.attributes.iter().enumerate() {
                if a.format == 0 {
                    continue;
                }
                inputs.attributes.insert(i as u32, VertexAttributeDescriptor::new(raw::<VertexFormat>(a.format, "vertex format")?,
                                                                                    a.offset as u32, a.buffer as u32));
                if let Some(l) = d.layouts.get(a.buffer as usize) {
                    let mut layout = VertexBufferLayoutDescriptor::new(Some(l.stride as u32));
                    layout.step_function = raw::<VertexStepFunction>(l.step_function, "step function")?;
                    layout.step_rate = l.step_rate as u32;
                    inputs.layouts.insert(a.buffer as u32, layout);
                }
            }
            out.vertex_descriptor = Some(inputs);
        }
        let t = &d.tessellation;
        if t.tessellates != 0 {
            let mut tessellation = TessellationDescriptor::default();
            tessellation.max_tessellation_factor = u32::try_from(t.max_factor).map_err(|_| "tessellation factor".to_string())?;
            tessellation.partition_mode = raw::<TessellationPartitionMode>(t.partition_mode, "partition mode")?;
            tessellation.factor_format = raw::<TessellationFactorFormat>(t.factor_format, "factor format")?;
            tessellation.factor_step_function = raw::<TessellationFactorStepFunction>(t.factor_step_function, "factor step function")?;
            tessellation.output_winding_order = raw::<Winding>(t.output_winding, "output winding")?;
            tessellation.control_point_index_type = raw::<TessellationControlPointIndexType>(t.control_point_index_type,
                                                                                             "control point index type")?;
            tessellation.factor_scale_enabled = t.factor_scale_enabled != 0;
            out.tessellation = Some(tessellation);
        }
        Ok(out)
}

/// `MTLTileRenderPipelineDescriptor`: the tile function, the colour attachment formats (0 for none), the sample count, whether
/// the threadgroup is the tile, the threadgroup limit (0 for the pipeline's own) and the buffers' mutability.
#[repr(C)]
pub struct NmbTilePipelineDescriptor {
    pub tile: *mut NmbFunction,
    pub formats: [u64; 8],
    pub samples: u64,
    pub threadgroup_matches_tile: u64,
    pub max_threads: u64,
    pub max_call_stack_depth: u64,
    pub adding_binary_functions: u64,
    pub mutability: [u64; 31],
    pub linked: *const *mut NmbFunction,
    pub linked_count: u64,
    pub private_linked: *const *mut NmbFunction,
    pub private_linked_count: u64,
}

fn tile_descriptor(descriptor: *const NmbTilePipelineDescriptor) -> Result<TileRenderPipelineDescriptor, String> {
    let d = get(descriptor)?;
    let mut linked = LinkedFunctions::new();
    linked.functions = linked_list(d.linked, d.linked_count)?;
    linked.private_functions = linked_list(d.private_linked, d.private_linked_count)?;
    let tile = get(d.tile)?.0.function_descriptor().with_linked(linked);
    let mut out = TileRenderPipelineDescriptor::new(StageSource::Function(tile));
    for (index, &format) in d.formats.iter().enumerate() {
        out.color_attachment_formats[index] = optional_format(format)?;
    }
    out.raster_sample_count = u32::try_from(d.samples.max(1)).map_err(e("tile sample count"))?;
    out.threadgroup_size_matches_tile_size = d.threadgroup_matches_tile != 0;
    out.max_total_threads_per_threadgroup = if d.max_threads == 0 { None } else { Some(u32::try_from(d.max_threads).map_err(e("tile max threads"))?) };
    out.max_call_stack_depth = u32::try_from(d.max_call_stack_depth.max(1)).map_err(e("tile stack depth"))?;
    out.support_adding_binary_functions = d.adding_binary_functions != 0;
    for (index, &mutability) in d.mutability.iter().enumerate() {
        if mutability != 0 {
            out.buffers.insert(index as u32, raw::<metal2vulkan::metal::Mutability>(mutability, "buffer mutability")?);
        }
    }
    Ok(out)
}

/// `newRenderPipelineStateWithTileDescriptor:options:reflection:error:` without reflection: a render pipeline state whose
/// tile function a render encoder dispatches per tile.
///
/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_tile_pipeline_new(device: *mut NmbDevice, descriptor: *const NmbTilePipelineDescriptor,
                                              options: *const NmbPipelineOptions) -> *mut NmbRenderPipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_tile_render_pipeline_state(&tile_descriptor(descriptor)?, &resolved).map_err(e("tile pipeline"))?;
        Ok(boxed(NmbRenderPipeline(state)))
    })
}

/// `tileWidth` and `tileHeight` of the encoder's pass, into the caller's two words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_tile_size(encoder: *mut NmbEncoder, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null tile size".into());
        }
        let r = render(encoder)?;
        let size = [r.tile_width().map_err(e("tile width"))?, r.tile_height().map_err(e("tile height"))?];
        // SAFETY: the header's two words.
        unsafe { std::slice::from_raw_parts_mut(out, 2) }.copy_from_slice(&size);
        Ok(true)
    })
}

/// `dispatchThreadsPerTile:`: `threads` is width, height, depth.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_dispatch_threads_per_tile(encoder: *mut NmbEncoder, threads: *const u64) -> bool {
    guard(false, || {
        render(encoder)?.dispatch_threads_per_tile(size(threads)?).map_err(e("dispatch threads per tile"))?;
        Ok(true)
    })
}

/// `dispatchThreadsPerTile:inRegion:`: `region` is the header's six words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_dispatch_threads_per_tile_in_region(encoder: *mut NmbEncoder, threads: *const u64, region_words: *const u64)
                                                                 -> bool {
    guard(false, || {
        render(encoder)?
            .dispatch_threads_per_tile_in_region(size(threads)?, region(region_words)?, None)
            .map_err(e("dispatch threads per tile in region"))?;
        Ok(true)
    })
}

/// `setThreadgroupMemoryLength:offset:atIndex:` of a render encoder (the tile stage's threadgroup memory).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_threadgroup_memory_length(encoder: *mut NmbEncoder, length: u64, offset: u64, index: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_threadgroup_memory_length(length, offset, index).map_err(e("threadgroup memory length"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_release(pipeline: *mut NmbRenderPipeline) {
    release(pipeline)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_imageblock_sample_length(pipeline: *const NmbRenderPipeline) -> u64 {
    guard(0, || get(pipeline)?.0.imageblock_sample_length().map_err(e("imageblock sample length")))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_imageblock_memory_length(pipeline: *const NmbRenderPipeline, dimensions: *const u64) -> u64 {
    guard(0, || get(pipeline)?.0.imageblock_memory_length_for_dimensions(size(dimensions)?).map_err(e("imageblock memory length")))
}

// ---- pipeline reflection ----

/// A pipeline's reflection, as the `reflection:` out-parameter of a pipeline's creation answers it, in JSON for the frontend's
/// MTLArgument/MTLBinding objects: Metal's raw enumeration values, and a buffer's struct, array, pointer and texture reference types
/// nested as Metal nests them. GFXBench's NGL engine (Aztec Ruins) finds every uniform's buffer offset and every texture's index in it.
pub struct NmbReflection {
    json: std::ffi::CString,
    buffers: Vec<(u32, u32, metal2vulkan::reflection::BufferBinding)>,
}

/// A reflected buffer type retained independently of its pipeline reflection.
pub struct NmbBufferBinding(metal2vulkan::reflection::BufferBinding);

mod reflection_json {
    use metal2vulkan::reflection::{ArrayType, Binding, PointerType, StructType, TextureReferenceType};
    use std::fmt::Write;

    pub(super) fn string(out: &mut String, s: &str) {
        out.push('"');
        for c in s.chars() {
            match c {
                '"' => out.push_str("\\\""),
                '\\' => out.push_str("\\\\"),
                c if (c as u32) < 0x20 => {
                    let _ = write!(out, "\\u{:04x}", c as u32);
                }
                c => out.push(c),
            }
        }
        out.push('"');
    }

    fn structure(out: &mut String, s: &StructType) {
        out.push_str("{\"members\":[");
        for (i, m) in s.members().iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str("{\"name\":");
            string(out, m.name());
            let _ = write!(out, ",\"offset\":{},\"dataType\":{},\"argumentIndex\":{}", m.offset(), m.data_type().as_raw(), m.argument_index());
            if let Some(t) = m.struct_type() {
                out.push_str(",\"struct\":");
                structure(out, t);
            }
            if let Some(t) = m.array_type() {
                out.push_str(",\"array\":");
                array(out, t);
            }
            if let Some(t) = m.pointer_type() {
                out.push_str(",\"pointer\":");
                pointer(out, t);
            }
            if let Some(t) = m.texture_reference_type() {
                out.push_str(",\"texture\":");
                texture_reference(out, t);
            }
            out.push('}');
        }
        out.push_str("]}");
    }

    fn array(out: &mut String, a: &ArrayType) {
        let _ = write!(out, "{{\"elementType\":{},\"length\":{},\"stride\":{},\"argumentIndexStride\":{}", a.element_type().as_raw(),
                       a.array_length(), a.stride(), a.argument_index_stride());
        if let Some(t) = a.element_struct_type() {
            out.push_str(",\"struct\":");
            structure(out, t);
        }
        if let Some(t) = a.element_array_type() {
            out.push_str(",\"array\":");
            array(out, t);
        }
        if let Some(t) = a.element_pointer_type() {
            out.push_str(",\"pointer\":");
            pointer(out, t);
        }
        if let Some(t) = a.element_texture_reference_type() {
            out.push_str(",\"texture\":");
            texture_reference(out, t);
        }
        out.push('}');
    }

    fn pointer(out: &mut String, p: &PointerType) {
        let _ = write!(out, "{{\"elementType\":{},\"access\":{},\"alignment\":{},\"size\":{},\"argumentBuffer\":{}", p.element_type().as_raw(),
                       p.access().as_raw(), p.alignment(), p.data_size(), p.element_is_argument_buffer());
        if let Some(t) = p.element_struct_type() {
            out.push_str(",\"struct\":");
            structure(out, t);
        }
        if let Some(t) = p.element_array_type() {
            out.push_str(",\"array\":");
            array(out, t);
        }
        out.push('}');
    }

    fn texture_reference(out: &mut String, t: &TextureReferenceType) {
        let _ = write!(out, "{{\"dataType\":{},\"textureType\":{},\"access\":{},\"depth\":{}}}", t.texture_data_type().as_raw(),
                       t.texture_type().as_raw(), t.access().as_raw(), t.is_depth_texture());
    }

    fn binding(out: &mut String, b: &Binding) {
        out.push_str("{\"name\":");
        string(out, b.name());
        let _ = write!(out, ",\"type\":{},\"access\":{},\"index\":{},\"used\":{},\"argument\":{}", b.binding_type().as_raw(), b.access().as_raw(),
                       b.index(), b.is_used(), b.is_argument());
        if let Some(buffer) = b.buffer() {
            let _ = write!(out, ",\"buffer\":{{\"alignment\":{},\"size\":{},\"dataType\":{}", buffer.buffer_alignment(), buffer.buffer_data_size(),
                           buffer.buffer_data_type().as_raw());
            if let Some(t) = buffer.buffer_struct_type() {
                out.push_str(",\"struct\":");
                structure(out, t);
            }
            if let Some(t) = buffer.buffer_pointer_type() {
                out.push_str(",\"pointer\":");
                pointer(out, t);
            }
            out.push('}');
        }
        if let Some(t) = b.threadgroup() {
            let _ = write!(out, ",\"threadgroup\":{{\"alignment\":{},\"size\":{}}}", t.threadgroup_memory_alignment(), t.threadgroup_memory_data_size());
        }
        if let Some(t) = b.texture() {
            let _ = write!(out, ",\"texture\":{{\"textureType\":{},\"dataType\":{},\"depth\":{},\"arrayLength\":{}}}", t.texture_type().as_raw(),
                           t.texture_data_type().as_raw(), t.is_depth_texture(), t.array_length());
        }
        out.push('}');
    }

    /// `"name":[binding,...]`.
    pub(super) fn stage(out: &mut String, name: &str, bindings: &[Binding]) {
        let _ = write!(out, "\"{name}\":[");
        for (i, b) in bindings.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            binding(out, b);
        }
        out.push(']');
    }
}

fn reflection_handle(json: String, stages: &[(u32, &[metal2vulkan::reflection::Binding])]) -> Result<*mut NmbReflection, String> {
    let buffers = stages.iter().flat_map(|(stage, bindings)| {
        bindings.iter().filter_map(move |b| b.buffer().map(|buffer| (*stage, b.index(), buffer.clone())))
    }).collect();
    Ok(boxed(NmbReflection {
        json: std::ffi::CString::new(json).map_err(|_| "a NUL in the reflection".to_string())?,
        buffers,
    }))
}

/// The generic function's constants; specialized functions answer an empty dictionary as Metal does.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constants(function: *const NmbFunction) -> *mut NmbReflection {
    guard(std::ptr::null_mut(), || {
        use std::fmt::Write;
        let constants = get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?;
        let mut json = String::from("{\"constants\":[");
        for (i, (name, constant)) in constants.iter().enumerate() {
            if i != 0 { json.push(','); }
            json.push_str("{\"name\":");
            reflection_json::string(&mut json, name);
            let _ = write!(json, ",\"type\":{},\"index\":{},\"required\":{}}}",
                constant.data_type().as_raw(), constant.index(), constant.is_required());
        }
        json.push_str("]}");
        reflection_handle(json, &[])
    })
}

/// The reflection of the render pipeline `descriptor` describes: `{"vertex":[...],"fragment":[...]}`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_reflection(descriptor: *const NmbRenderPipelineDescriptor) -> *mut NmbReflection {
    guard(std::ptr::null_mut(), || {
        let budget = metal2vulkan::Budget::with_deadline(None);
        let reflection = render_descriptor(descriptor)?.reflection(&budget).map_err(e("render pipeline reflection"))?;
        let mut json = String::from("{");
        reflection_json::stage(&mut json, "vertex", reflection.vertex_bindings());
        json.push(',');
        reflection_json::stage(&mut json, "fragment", reflection.fragment_bindings());
        json.push('}');
        reflection_handle(json, &[(1, reflection.vertex_bindings()), (2, reflection.fragment_bindings())])
    })
}

/// The reflection of the compute pipeline `descriptor` describes: `{"bindings":[...]}`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_reflection(descriptor: *const NmbComputePipelineDescriptor) -> *mut NmbReflection {
    guard(std::ptr::null_mut(), || {
        let budget = metal2vulkan::Budget::with_deadline(None);
        let reflection = compute_descriptor(descriptor)?.reflection(&budget).map_err(e("compute pipeline reflection"))?;
        let mut json = String::from("{");
        reflection_json::stage(&mut json, "bindings", reflection.bindings());
        json.push('}');
        reflection_handle(json, &[(0, reflection.bindings())])
    })
}

/// The reflection's JSON, valid until its release.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_json(reflection: *const NmbReflection) -> *const c_char {
    guard(std::ptr::null(), || Ok(get(reflection)?.json.as_ptr()))
}

/// Copy a buffer binding for a frontend object that may outlive the reflection.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_buffer_binding(reflection: *const NmbReflection, stage: u32, index: u32) -> *mut NmbBufferBinding {
    guard(std::ptr::null_mut(), || {
        let (_, _, binding) = get(reflection)?.buffers.iter().find(|(s, i, _)| *s == stage && *i == index)
            .ok_or_else(|| "reflection has no buffer binding at this stage and index".to_string())?;
        Ok(boxed(NmbBufferBinding(binding.clone())))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_binding_release(binding: *mut NmbBufferBinding) {
    release(binding)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_release(reflection: *mut NmbReflection) {
    release(reflection)
}

// ---- binary archives ----

pub struct NmbBinaryArchive(BinaryArchive);

/// # Safety
/// `path` is null (an empty archive) or a C string naming the archive's file.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_binary_archive_new(device: *mut NmbDevice, path: *const c_char) -> *mut NmbBinaryArchive {
    guard(std::ptr::null_mut(), || {
        // SAFETY: the caller's contract.
        let url = (!path.is_null()).then(|| PathBuf::from(unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned()));
        let archive = get(device)?.0.new_binary_archive(&BinaryArchiveDescriptor::new(url)).map_err(e("binary archive"))?;
        Ok(boxed(NmbBinaryArchive(archive)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_release(archive: *mut NmbBinaryArchive) {
    release(archive)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_render(archive: *mut NmbBinaryArchive, descriptor: *const NmbRenderPipelineDescriptor) -> bool {
    guard(false, || {
        get(archive)?.0.add_render_pipeline_functions(&render_descriptor(descriptor)?).map_err(e("archive render pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_compute(archive: *mut NmbBinaryArchive, function: *mut NmbFunction) -> bool {
    guard(false, || {
        let descriptor = ComputePipelineDescriptor::new(StageSource::Function(get(function)?.0.function_descriptor()));
        get(archive)?.0.add_compute_pipeline_functions(&descriptor).map_err(e("archive compute pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_compute_descriptor(archive: *mut NmbBinaryArchive, descriptor: *const NmbComputePipelineDescriptor) -> bool {
    guard(false, || {
        get(archive)?.0.add_compute_pipeline_functions(&compute_descriptor(descriptor)?).map_err(e("archive compute pipeline"))?;
        Ok(true)
    })
}

/// # Safety
/// `path` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_binary_archive_serialize(archive: *mut NmbBinaryArchive, path: *const c_char) -> bool {
    guard(false, || {
        if path.is_null() {
            return Err("null path".into());
        }
        // SAFETY: the caller's contract.
        let path = PathBuf::from(unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned());
        get(archive)?.0.serialize_to_url(&path).map_err(e("archive serialize"))?;
        Ok(true)
    })
}

#[repr(C)]
pub struct NmbSamplerDescriptor {
    pub min_filter: u64,
    pub mag_filter: u64,
    pub mip_filter: u64,
    pub s_address: u64,
    pub t_address: u64,
    pub r_address: u64,
    pub border_color: u64,
    pub normalized: u64,
    pub max_anisotropy: u64,
    pub compare: u64,
    pub lod_average: u64,
    pub lod_min: f32,
    pub lod_max: f32,
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_sampler_new(device: *mut NmbDevice, descriptor: *const NmbSamplerDescriptor) -> *mut NmbSampler {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut out = SamplerDescriptor::new();
        out.min_filter = raw::<SamplerMinMagFilter>(d.min_filter, "min filter")?;
        out.mag_filter = raw::<SamplerMinMagFilter>(d.mag_filter, "mag filter")?;
        out.mip_filter = raw::<SamplerMipFilter>(d.mip_filter, "mip filter")?;
        out.s_address_mode = raw::<SamplerAddressMode>(d.s_address, "address mode")?;
        out.t_address_mode = raw::<SamplerAddressMode>(d.t_address, "address mode")?;
        out.r_address_mode = raw::<SamplerAddressMode>(d.r_address, "address mode")?;
        out.border_color = raw::<SamplerBorderColor>(d.border_color, "border color")?;
        out.normalized_coordinates = d.normalized != 0;
        out.max_anisotropy = d.max_anisotropy.max(1) as u32;
        out.compare_function = raw::<CompareFunction>(d.compare, "compare function")?;
        out.lod_average = d.lod_average != 0;
        out.lod_min_clamp = d.lod_min;
        out.lod_max_clamp = d.lod_max;
        Ok(boxed(NmbSampler(get(device)?.0.new_sampler_state(&out).map_err(e("sampler"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_sampler_release(sampler: *mut NmbSampler) {
    release(sampler)
}

#[repr(C)]
pub struct NmbStencil {
    pub compare: u64,
    pub failure: u64,
    pub depth_failure: u64,
    pub pass: u64,
    pub read_mask: u64,
    pub write_mask: u64,
}

#[repr(C)]
pub struct NmbDepthStencilDescriptor {
    pub compare: u64,
    pub write: u64,
    pub front: NmbStencil,
    pub back: NmbStencil,
}

fn stencil(s: &NmbStencil) -> Result<StencilDescriptor, String> {
    let mut out = StencilDescriptor::default();
    out.stencil_compare_function = raw::<CompareFunction>(s.compare, "stencil compare")?;
    out.stencil_failure_operation = raw::<StencilOperation>(s.failure, "stencil operation")?;
    out.depth_failure_operation = raw::<StencilOperation>(s.depth_failure, "stencil operation")?;
    out.depth_stencil_pass_operation = raw::<StencilOperation>(s.pass, "stencil operation")?;
    out.read_mask = s.read_mask as u32;
    out.write_mask = s.write_mask as u32;
    Ok(out)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_depth_stencil_new(device: *mut NmbDevice, descriptor: *const NmbDepthStencilDescriptor) -> *mut NmbDepthStencil {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut out = DepthStencilDescriptor::default();
        out.depth_compare_function = raw::<CompareFunction>(d.compare, "depth compare")?;
        out.depth_write_enabled = d.write != 0;
        out.front_face_stencil = stencil(&d.front)?;
        out.back_face_stencil = stencil(&d.back)?;
        Ok(boxed(NmbDepthStencil(get(device)?.0.new_depth_stencil_state(&out).map_err(e("depth/stencil state"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_depth_stencil_release(state: *mut NmbDepthStencil) {
    release(state)
}

// ---- queues and command buffers ----

pub struct NmbQueue(CommandQueue);
pub struct NmbCommandBuffer(CommandBuffer);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_queue_new(device: *mut NmbDevice) -> *mut NmbQueue {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbQueue(get(device)?.0.new_command_queue().map_err(e("queue"))?))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_queue_release(queue: *mut NmbQueue) {
    release(queue)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_new(queue: *mut NmbQueue) -> *mut NmbCommandBuffer {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbCommandBuffer(get(queue)?.0.command_buffer().map_err(e("command buffer"))?))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_release(command_buffer: *mut NmbCommandBuffer) {
    release(command_buffer)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_uses_buffer(command_buffer: *const NmbCommandBuffer, buffer: *const NmbBuffer) -> i32 {
    guard(-1, || {
        let used = get(command_buffer)?.0.used_resources();
        // A discarded buffer is in no command buffer's work: one that named it held it until it completed.
        Ok(get(buffer)?.0.peek().map_or(0, |buffer| i32::from(used.references_resource(buffer.as_resource()))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_uses_texture(command_buffer: *const NmbCommandBuffer, texture: *const NmbTexture) -> i32 {
    guard(-1, || {
        let used = get(command_buffer)?.0.used_resources();
        Ok(get(texture)?.0.peek().map_or(0, |texture| i32::from(used.references_resource(texture.as_resource()))))
    })
}

struct Context(*mut c_void);
// SAFETY: the context is the caller's, handed back on the runtime's thread as the header states.
unsafe impl Send for Context {}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_on_completed(command_buffer: *mut NmbCommandBuffer, handler: Option<extern "C" fn(*mut c_void)>,
                                                  context: *mut c_void) -> bool {
    guard(false, || {
        let handler = handler.ok_or("null handler")?;
        let context = Context(context);
        get(command_buffer)?.0.add_completed_handler(Box::new(move |_| {
            let context = context;
            handler(context.0)
        })).map_err(e("completed handler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_on_scheduled(command_buffer: *mut NmbCommandBuffer, handler: Option<extern "C" fn(*mut c_void)>,
                                                  context: *mut c_void) -> bool {
    guard(false, || {
        let handler = handler.ok_or("null handler")?;
        let context = Context(context);
        get(command_buffer)?.0.add_scheduled_handler(Box::new(move |_| {
            let context = context;
            handler(context.0)
        })).map_err(e("scheduled handler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_wait_scheduled(command_buffer: *mut NmbCommandBuffer) -> bool {
    guard(false, || {
        get(command_buffer)?.0.wait_until_scheduled().map_err(e("wait scheduled"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_set_scheduled_on_submit(command_buffer: *mut NmbCommandBuffer, enabled: bool) -> bool {
    guard(false, || {
        get(command_buffer)?.0.set_scheduled_on_submit(enabled).map_err(e("set scheduled on submit"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_commit(command_buffer: *mut NmbCommandBuffer) -> bool {
    let began = TIMING_LOG.get().map(|_| std::time::Instant::now());
    let result = guard(false, || {
        // The committing thread submits where no other pass is under way, with no wake of the scheduler thread between commit and GPU.
        let command_buffer = &get(command_buffer)?.0;
        if flow_bits() & 2 != 0 {
            command_buffer.commit_and_submit().map_err(e("commit"))?;
        } else {
            command_buffer.commit().map_err(e("commit"))?;
        }
        Ok(true)
    });
    if let Some(began) = began {
        let nanos = began.elapsed().as_nanos().min(u64::MAX as u128) as u64;
        if nanos >= 8_000_000 {
            note_encoder_timing(&format!("command_buffer={command_buffer:p} commit_us={} accepted={result}", nanos / 1000));
        }
    }
    result
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_wait(command_buffer: *mut NmbCommandBuffer, timeout_ms: u64) -> i32 {
    guard(-1, || {
        let command_buffer = &get(command_buffer)?.0;
        if timeout_ms == 0 {
            command_buffer.wait_until_completed().map_err(e("wait"))?;
            return Ok(0);
        }
        Ok(if command_buffer.wait_until_completed_for(Duration::from_millis(timeout_ms)).is_ok() { 0 } else { 1 })
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_status(command_buffer: *const NmbCommandBuffer) -> u64 {
    guard(5, || {
        Ok(get(command_buffer)?.0.status().raw())
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_error(command_buffer: *const NmbCommandBuffer, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let cb = &get(command_buffer)?.0;
        let description = cb.error_description().or_else(|| cb.error().map(|error| format!("{error:?}")));
        Ok(description.map_or(0, |text| copy_out(&text, out, size)))
    })
}

// Preserve the runtime's distinction between Metal failures and translation refusals.
// In particular, DeviceLost must reach clients as MTLCommandBufferErrorDeviceRemoved.
fn metal_command_buffer_error_code(error: Option<CommandBufferError>) -> u64 {
    error.filter(|error| error.origin() == FailureOrigin::Metal).map_or(0, |error| error.metal_code())
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_metal_error_code(command_buffer: *const NmbCommandBuffer) -> u64 {
    guard(0, || Ok(metal_command_buffer_error_code(get(command_buffer)?.0.error())))
}

#[cfg(test)]
mod command_buffer_error_tests {
    use super::*;

    #[test]
    fn metal_errors_keep_their_codes_and_runtime_refusals_keep_their_domain() {
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::DeviceLost)), 11);
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::PageFault)), 3);
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::OutOfMemory)), 8);
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::Refused)), 0);
        assert_eq!(metal_command_buffer_error_code(None), 0);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_gpu_time(command_buffer: *const NmbCommandBuffer, end: bool) -> f64 {
    guard(0.0, || {
        let command_buffer = &get(command_buffer)?.0;
        let time = if end { command_buffer.gpu_end_time() } else { command_buffer.gpu_start_time() };
        time.map_err(e("GPU time"))
    })
}

// ---- events and fences ----

pub enum NmbEvent {
    Event(Event),
    Shared(SharedEvent),
}
pub struct NmbFence(Fence);

impl NmbEvent {
    fn as_ref(&self) -> EventRef<'_> {
        match self {
            NmbEvent::Event(e) => EventRef::Event(e),
            NmbEvent::Shared(s) => EventRef::Shared(s),
        }
    }
}

fn shared<'a>(event: *const NmbEvent) -> Result<&'a SharedEvent, String> {
    match get(event)? {
        NmbEvent::Shared(s) => Ok(s),
        NmbEvent::Event(_) => Err("not a shared event".into()),
    }
}

/// One listener thread for every notification of this process (Metal's listener only names the queue a block runs on; the frontend
/// forwards to it).
fn listener() -> Result<&'static SharedEventListener, String> {
    static LISTENER: std::sync::OnceLock<Result<SharedEventListener, String>> = std::sync::OnceLock::new();
    LISTENER.get_or_init(|| Ok(SharedEventListener::new())).as_ref().map_err(|why: &String| why.clone())
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_event_new(device: *mut NmbDevice, is_shared: bool) -> *mut NmbEvent {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        Ok(boxed(if is_shared {
            NmbEvent::Shared(device.new_shared_event().map_err(e("shared event"))?)
        } else {
            NmbEvent::Event(device.new_event().map_err(e("event"))?)
        }))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_event_release(event: *mut NmbEvent) {
    release(event)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_value(event: *const NmbEvent) -> u64 {
    guard(0, || Ok(shared(event)?.signaled_value()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_set_value(event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        shared(event)?.set_signaled_value(value);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_wait(event: *mut NmbEvent, value: u64, timeout_ms: u64) -> bool {
    guard(false, || Ok(shared(event)?.wait_until_signaled_value(value, Duration::from_millis(timeout_ms))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_notify(event: *mut NmbEvent, value: u64, handler: Option<extern "C" fn(*mut c_void, u64)>,
                                          context: *mut c_void) -> bool {
    guard(false, || {
        let handler = handler.ok_or("null handler")?;
        let context = Context(context);
        shared(event)?.notify_listener(listener()?, value, Box::new(move |_, reached| {
            let context = context;
            handler(context.0, reached)
        }));
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_signal_event(command_buffer: *mut NmbCommandBuffer, event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        get(command_buffer)?.0.encode_signal_event(get(event)?.as_ref(), value).map_err(e("signal event"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_wait_event(command_buffer: *mut NmbCommandBuffer, event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        get(command_buffer)?.0.encode_wait_for_event(get(event)?.as_ref(), value).map_err(e("wait for event"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_event_signal_failed_command(event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        get(event)?.as_ref().signal_after_command_failure(value);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_fence_new(device: *mut NmbDevice) -> *mut NmbFence {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbFence(get(device)?.0.new_fence()))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_fence_release(fence: *mut NmbFence) {
    release(fence)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_update_fence(encoder: *mut NmbEncoder, fence: *mut NmbFence, stages: u64) -> bool {
    guard(false, || {
        let fence = &get(fence)?.0;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.update_fence(fence),
            NmbEncoder::Blit(b) => b.update_fence(fence),
            NmbEncoder::Render(r) => r.update_fence(fence, raw::<RenderStages>(stages, "render stages")?),
        }
        .map_err(e("update fence"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_wait_fence(encoder: *mut NmbEncoder, fence: *mut NmbFence, stages: u64) -> bool {
    guard(false, || {
        let fence = &get(fence)?.0;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.wait_for_fence(fence),
            NmbEncoder::Blit(b) => b.wait_for_fence(fence),
            NmbEncoder::Render(r) => r.wait_for_fence(fence, raw::<RenderStages>(stages, "render stages")?),
        }
        .map_err(e("wait for fence"))?;
        Ok(true)
    })
}

// ---- argument encoders ----

/// `MTLArgumentEncoder`: the runtime's encoder, which writes each argument's 8 bytes (a buffer's address plus its offset, any other
/// object's resource ID) through the argument buffer's mapping at once.
pub struct NmbArgumentEncoder(ArgumentEncoder);

/// `_MTLIndirectArgumentBufferLayout`: backed directly by `metal2vulkan::bind::ArgumentBufferLayout`.
pub struct NmbArgumentLayout(std::sync::Arc<ArgumentBufferLayout>);
const NMB_STRUCT_MEMBER_IS_ARG_BUFFER: u32 = 1 << 0;
const NMB_STRUCT_MEMBER_ARRAY_OF_ARRAYS: u32 = 1 << 1;
const NMB_STRUCT_MEMBER_HAS_NESTED_STRUCT: u32 = 1 << 2;

#[repr(C)]
pub struct NmbStructMember {
    pub offset: u64, pub stride: u64, pub pointer_alignment: u64,
    pub nested_members: *const NmbStructMember, pub nested_count: usize,
    pub data_type: u32, pub argument_index: u32, pub element_type: u32,
    pub array_length: u32, pub argument_index_stride: u32, pub flags: u32,
}

unsafe fn build_struct_type(members: *const NmbStructMember, count: usize, depth: u64) -> Result<StructType, String> {
    if depth >= ArgumentBufferLayout::MAX_NESTING { return Err("struct nesting exceeds layout limit".to_string()); }
    let slice = if count == 0 { &[][..] } else if members.is_null() { return Err("null struct members with nonzero count".to_string()); }
        else { unsafe { std::slice::from_raw_parts(members, count) } }; // SAFETY: caller guarantees `count` initialized nodes.
    let mut out = Vec::with_capacity(slice.len());
    for m in slice {
        let dt = raw::<DataType>(m.data_type as u64, "struct member data type")?;
        let (has_nested, is_arg_buf) = ((m.flags & NMB_STRUCT_MEMBER_HAS_NESTED_STRUCT) != 0, (m.flags & NMB_STRUCT_MEMBER_IS_ARG_BUFFER) != 0);
        let nested_struct = || -> Result<StructType, String> {
            if !has_nested { return Err("missing nested struct".to_string()); }
            unsafe { build_struct_type(m.nested_members, m.nested_count, depth + 1) } // SAFETY: valid when HAS_NESTED_STRUCT is set.
        };
        let make_pointer = || -> Result<TypeDetail, String> {
            let detail = if is_arg_buf && has_nested { TypeDetail::Struct(nested_struct()?) } else { TypeDetail::Plain };
            Ok(TypeDetail::Pointer(Box::new(PointerType::new(if is_arg_buf { DataType::Struct } else { DataType::None }, BindingAccess::ReadOnly, m.pointer_alignment, 0, is_arg_buf, detail))))
        };
        let detail = match dt {
            DataType::Struct => TypeDetail::Struct(nested_struct()?),
            DataType::Array => {
                if (m.flags & NMB_STRUCT_MEMBER_ARRAY_OF_ARRAYS) != 0 { return Err("array of arrays in layout".to_string()); }
                let elem_dt = raw::<DataType>(m.element_type as u64, "array element data type")?;
                let elem_detail = match elem_dt { DataType::Struct => TypeDetail::Struct(nested_struct()?), DataType::Pointer => make_pointer()?, _ => TypeDetail::Plain };
                TypeDetail::Array(Box::new(ArrayType::new(elem_dt, m.array_length, m.stride, m.argument_index_stride, elem_detail)))
            }
            DataType::Pointer => make_pointer()?,
            _ => TypeDetail::Plain,
        };
        out.push(StructMember::new(String::new(), m.offset, dt, m.argument_index, detail));
    }
    Ok(StructType::new(out))
}

#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_max_nesting() -> u64 { ArgumentBufferLayout::MAX_NESTING }
/// # Safety
/// `members` holds `count` valid `NmbStructMember` nodes (and any referenced nested arrays).
#[unsafe(no_mangle)] pub unsafe extern "C" fn nmb_argument_layout_new(members: *const NmbStructMember, count: usize) -> *mut NmbArgumentLayout {
    guard(std::ptr::null_mut(), || {
        let st = unsafe { build_struct_type(members, count, 0)? }; // SAFETY: caller contract.
        Ok(boxed(NmbArgumentLayout(std::sync::Arc::new(ArgumentBufferLayout::from_struct_type(&st).map_err(e("indirect argument buffer layout"))?))))
    })
}
#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_release(layout: *mut NmbArgumentLayout) { release(layout) }
#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_encoded_length(layout: *const NmbArgumentLayout) -> u64 { guard(0, || Ok(get(layout)?.0.encoded_length)) }
#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_alignment(layout: *const NmbArgumentLayout) -> u64 { guard(1, || Ok(get(layout)?.0.alignment)) }
#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_constant_offset(layout: *const NmbArgumentLayout, index: u32) -> u64 {
    guard(u64::MAX, || Ok(get(layout)?.0.argument(index).filter(|p| p.ty == ArgumentType::Constant).map_or(u64::MAX, |p| p.offset)))
}
#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_nested(layout: *const NmbArgumentLayout, index: u32) -> *mut NmbArgumentLayout {
    guard(std::ptr::null_mut(), || Ok(get(layout)?.0.argument(index).filter(|p| p.ty == ArgumentType::Buffer).and_then(|p| p.nested).map_or(std::ptr::null_mut(), |l| boxed(NmbArgumentLayout(l)))))
}
fn expected_argument_type(dt: DataType) -> Result<ArgumentType, String> {
    match dt {
        DataType::Pointer => Ok(ArgumentType::Buffer), DataType::Texture => Ok(ArgumentType::Texture), DataType::Sampler => Ok(ArgumentType::Sampler),
        DataType::RenderPipeline => Ok(ArgumentType::RenderPipelineState), DataType::ComputePipeline => Ok(ArgumentType::ComputePipelineState),
        DataType::IndirectCommandBuffer => Ok(ArgumentType::IndirectCommandBuffer), DataType::DepthStencilState => Ok(ArgumentType::DepthStencilState),
        DataType::VisibleFunctionTable => Ok(ArgumentType::VisibleFunctionTable), DataType::IntersectionFunctionTable => Ok(ArgumentType::IntersectionFunctionTable),
        DataType::PrimitiveAccelerationStructure | DataType::InstanceAccelerationStructure => Ok(ArgumentType::AccelerationStructure),
        _ => Err(format!("not a handle data type: {dt:?}")),
    }
}
/// Read an 8-byte handle word at `index` from `buffer` at `offset` via `.live()` + `read_mapped` without pinning `buffer`.
#[unsafe(no_mangle)] pub extern "C" fn nmb_argument_layout_read_word(
    layout: *const NmbArgumentLayout, index: u32, expected_data_type: u32, buffer: *const NmbBuffer, offset: u64,
) -> u64 {
    guard(0, || {
        let expected = expected_argument_type(raw::<DataType>(expected_data_type as u64, "layout read data type")?)?;
        let place = get(layout)?.0.argument(index).filter(|p| p.ty == expected).ok_or_else(|| "no matching handle argument".to_string())?;
        let at = offset.checked_add(place.offset).ok_or_else(|| "offset overflow".to_string())?;
        let bytes = get(buffer)?.0.live()?.read_mapped::<8>(at).ok_or_else(|| "buffer not mapped or range out of bounds".to_string())?;
        Ok(u64::from_le_bytes(bytes))
    })
}
#[unsafe(no_mangle)] pub extern "C" fn nmb_layout_argument_encoder(device: *const NmbDevice, layout: *const NmbArgumentLayout) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbArgumentEncoder(get(device)?.0.new_argument_encoder_with_layout(get(layout)?.0.clone()).map_err(e("layout argument encoder"))?))))
}

/// `newArgumentEncoderWithBufferBinding:` uses the reflected layout, not descriptor repacking.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_binding_argument_encoder(device: *const NmbDevice, binding: *const NmbBufferBinding) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        let encoder = get(device)?.0.new_argument_encoder_with_buffer_binding(&get(binding)?.0)
            .map_err(e("buffer binding argument encoder"))?;
        Ok(boxed(NmbArgumentEncoder(encoder)))
    })
}

/// One `MTLArgumentDescriptor`, its raw Metal values.
#[repr(C)]
pub struct NmbArgumentDescriptor {
    pub data_type: u32,
    pub index: u32,
    pub array_length: u32,
    pub access: u32,
    pub texture_type: u32,
    pub constant_block_alignment: u32,
}

/// `newArgumentEncoderWithArguments:`.
///
/// # Safety
/// `arguments` holds `count` descriptors.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_argument_encoder_new(
    device: *const NmbDevice,
    arguments: *const NmbArgumentDescriptor,
    count: usize,
) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        let raw_arguments = if count == 0 || arguments.is_null() {
            &[][..]
        } else {
            // SAFETY: the caller's contract.
            unsafe { std::slice::from_raw_parts(arguments, count) }
        };
        let mut descriptors = Vec::with_capacity(raw_arguments.len());
        for a in raw_arguments {
            let mut d = ArgumentDescriptor::new(raw::<DataType>(a.data_type as u64, "argument data type")?, a.index);
            d.array_length = a.array_length;
            d.access = raw::<BindingAccess>(a.access as u64, "argument access")?;
            d.texture_type = raw::<TextureType>(a.texture_type as u64, "argument texture type")?;
            d.constant_block_alignment = a.constant_block_alignment;
            descriptors.push(d);
        }
        let encoder = get(device)?.0.new_argument_encoder_with_arguments(&descriptors).map_err(e("argument encoder"))?;
        Ok(boxed(NmbArgumentEncoder(encoder)))
    })
}

/// `newArgumentEncoderWithBufferIndex:` of a function.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_argument_encoder(function: *const NmbFunction, index: u32) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbArgumentEncoder(
            get(function)?.0.new_argument_encoder_with_buffer_index(index).map_err(e("function argument encoder"))?,
        )))
    })
}

/// `newArgumentEncoderForBufferAtIndex:`: the encoder of the argument buffer a pointer argument at `index` points to.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_nested(encoder: *const NmbArgumentEncoder, index: u32) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbArgumentEncoder(
            get(encoder)?.0.new_argument_encoder_for_buffer_at_index(index).map_err(e("nested argument encoder"))?,
        )))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_release(encoder: *mut NmbArgumentEncoder) {
    release(encoder)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_encoded_length(encoder: *const NmbArgumentEncoder) -> u64 {
    guard(0, || Ok(get(encoder)?.0.encoded_length()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_alignment(encoder: *const NmbArgumentEncoder) -> u64 {
    guard(0, || Ok(get(encoder)?.0.alignment()))
}

/// `setArgumentBuffer:startOffset:arrayElement:` (`setArgumentBuffer:offset:` is element 0 at `offset`); a null buffer clears it.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_argument_buffer(
    encoder: *mut NmbArgumentEncoder,
    buffer: *const NmbBuffer,
    offset: u64,
    element: u64,
) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|v| v.0.live()).transpose()?;
        get_mut(encoder)?.0.set_argument_buffer_start_offset_array_element(buffer.as_deref(), offset, element).map_err(e("argument buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_buffer(encoder: *const NmbArgumentEncoder, buffer: *const NmbBuffer, offset: u64, index: u32) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|v| v.0.live()).transpose()?;
        get(encoder)?.0.set_buffer(buffer.as_deref(), offset, index).map_err(e("argument encoder buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_texture(encoder: *const NmbArgumentEncoder, texture: *const NmbTexture, index: u32) -> bool {
    guard(false, || {
        let texture = optional(texture)?.map(|v| v.0.live()).transpose()?;
        get(encoder)?.0.set_texture(texture.as_deref(), index).map_err(e("argument encoder texture"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_sampler(encoder: *const NmbArgumentEncoder, sampler: *const NmbSampler, index: u32) -> bool {
    guard(false, || {
        let sampler = if sampler.is_null() { None } else { Some(&get(sampler)?.0) };
        get(encoder)?.0.set_sampler_state(sampler, index).map_err(e("argument encoder sampler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_render_pipeline(
    encoder: *const NmbArgumentEncoder,
    pipeline: *const NmbRenderPipeline,
    index: u32,
) -> bool {
    guard(false, || {
        let pipeline = if pipeline.is_null() { None } else { Some(&get(pipeline)?.0) };
        get(encoder)?.0.set_render_pipeline_state(pipeline, index).map_err(e("argument encoder render pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_compute_pipeline(
    encoder: *const NmbArgumentEncoder,
    pipeline: *const NmbComputePipeline,
    index: u32,
) -> bool {
    guard(false, || {
        let pipeline = if pipeline.is_null() { None } else { Some(&get(pipeline)?.0) };
        get(encoder)?.0.set_compute_pipeline_state(pipeline, index).map_err(e("argument encoder compute pipeline"))?;
        Ok(true)
    })
}

/// `constantDataAtIndex:`: where the constant at `index` lies in the argument buffer's mapping; null when refused.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_constant_data(encoder: *const NmbArgumentEncoder, index: u32) -> *mut c_void {
    guard(std::ptr::null_mut(), || Ok(get(encoder)?.0.constant_data(index).map_err(e("constant data"))?.as_ptr() as *mut c_void))
}

/// `gpuResourceID` of a texture, a sampler state and the pipeline states: the word an argument buffer holds for each.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_resource_id(texture: *const NmbTexture) -> u64 {
    guard(0, || {let texture = &get(texture)?.0; texture.pin(); Ok(texture.live()?.gpu_resource_id().0)})
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_sampler_resource_id(sampler: *const NmbSampler) -> u64 {
    guard(0, || Ok(get(sampler)?.0.gpu_resource_id().0))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_resource_id(pipeline: *const NmbRenderPipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.gpu_resource_id().0))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_resource_id(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.gpu_resource_id().0))
}

/// `useResource:usage:(stages:)`: a buffer (`texture` null) or a texture the encoder's later work may reach through an argument
/// buffer; `stages` (render stages) is ignored on a compute encoder.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_use_resource(
    encoder: *mut NmbEncoder,
    buffer: *const NmbBuffer,
    texture: *const NmbTexture,
    usage: u64,
    stages: u64,
) -> bool {
    guard(false, || {
        let texture = optional(texture)?.map(|v| v.0.live()).transpose()?;
        let buffer = optional(buffer)?.map(|v| v.0.live()).transpose()?;
        let resource = if let Some(texture) = texture.as_deref() {
            ResourceRef::Texture(texture)
        } else if let Some(buffer) = buffer.as_deref() {
            ResourceRef::Buffer(buffer)
        } else {
            return Err("null resource".into());
        };
        let usage = raw::<ResourceUsage>(usage, "resource usage")?;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.use_resource(resource, usage),
            NmbEncoder::Render(r) => r.use_resource(resource, usage, raw::<RenderStages>(stages, "render stages")?),
            NmbEncoder::Blit(_) => return Err("useResource on a blit encoder".into()),
        }
        .map_err(e("use resource"))?;
        Ok(true)
    })
}

/// `useHeap:(stages:)`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_use_heap(encoder: *mut NmbEncoder, heap: *const NmbHeap, stages: u64) -> bool {
    guard(false, || {
        let heap = &get(heap)?.0.live()?;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.use_heap(heap),
            NmbEncoder::Render(r) => r.use_heap(heap, raw::<RenderStages>(stages, "render stages")?),
            NmbEncoder::Blit(_) => return Err("useHeap on a blit encoder".into()),
        }
        .map_err(e("use heap"))?;
        Ok(true)
    })
}

// ---- indirect command buffers ----

/// `MTLIndirectCommandBuffer`: the runtime's records of its commands. The CPU writes a command through the setters below, which name
/// it by index (`indirectRenderCommandAtIndex:` / `indirectComputeCommandAtIndex:` and the command's own setters); a shader writes it
/// through an argument buffer the buffer is set in, once an encoder made it resident for writing. An encoder's
/// `executeCommandsInBuffer:` runs the records as they stand when its work is submitted.
pub struct NmbIndirectCommandBuffer(IndirectCommandBuffer);

/// `MTLIndirectCommandBufferDescriptor`, its raw values. A count of `u64::MAX` leaves the runtime's default (Metal's).
#[repr(C)]
pub struct NmbIndirectCommandBufferDescriptor {
    pub command_types: u64,
    pub inherit_pipeline_state: u64,
    pub inherit_buffers: u64,
    pub max_vertex_buffers: u64,
    pub max_fragment_buffers: u64,
    pub max_kernel_buffers: u64,
    pub max_kernel_threadgroup_memories: u64,
    pub support_dynamic_attribute_stride: u64,
    pub inherit_depth_stencil: u64,
    pub inherit_depth_bias: u64,
    pub inherit_depth_clip_mode: u64,
    pub inherit_cull_mode: u64,
    pub inherit_front_facing_winding: u64,
    pub inherit_triangle_fill_mode: u64,
}

fn count32(value: u64, what: &str) -> Result<u32, String> {
    u32::try_from(value).map_err(|_| format!("{what} {value} does not fit 32 bits"))
}

fn render_command(icb: *const NmbIndirectCommandBuffer, index: u64) -> Result<IndirectRenderCommand, String> {
    get(icb)?.0.indirect_render_command_at(index).map_err(e("indirect render command"))
}

fn compute_command(icb: *const NmbIndirectCommandBuffer, index: u64) -> Result<IndirectComputeCommand, String> {
    get(icb)?.0.indirect_compute_command_at(index).map_err(e("indirect compute command"))
}

/// `newIndirectCommandBufferWithDescriptor:maxCommandCount:options:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_new(device: *mut NmbDevice, descriptor: *const NmbIndirectCommandBufferDescriptor, max_count: u64,
                              options_word: u64) -> *mut NmbIndirectCommandBuffer {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut out = IndirectCommandBufferDescriptor::new();
        out.command_types = raw::<IndirectCommandType>(d.command_types, "indirect command types")?;
        out.inherit_pipeline_state = d.inherit_pipeline_state != 0;
        out.inherit_buffers = d.inherit_buffers != 0;
        out.max_vertex_buffer_bind_count = count32(d.max_vertex_buffers, "vertex buffer count")?;
        out.max_fragment_buffer_bind_count = count32(d.max_fragment_buffers, "fragment buffer count")?;
        out.max_kernel_buffer_bind_count = count32(d.max_kernel_buffers, "kernel buffer count")?;
        if d.max_kernel_threadgroup_memories != u64::MAX {
            out.max_kernel_threadgroup_memory_bind_count = count32(d.max_kernel_threadgroup_memories, "threadgroup memory count")?;
        }
        out.support_dynamic_attribute_stride = d.support_dynamic_attribute_stride != 0;
        out.inherit_depth_stencil_state = d.inherit_depth_stencil != 0;
        out.inherit_depth_bias = d.inherit_depth_bias != 0;
        out.inherit_depth_clip_mode = d.inherit_depth_clip_mode != 0;
        out.inherit_cull_mode = d.inherit_cull_mode != 0;
        out.inherit_front_facing_winding = d.inherit_front_facing_winding != 0;
        out.inherit_triangle_fill_mode = d.inherit_triangle_fill_mode != 0;
        let icb = get(device)?.0.new_indirect_command_buffer(&out, max_count, options(options_word)?)
            .map_err(er("indirect command buffer"))?;
        Ok(boxed(NmbIndirectCommandBuffer(icb)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_release(icb: *mut NmbIndirectCommandBuffer) {
    release(icb)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_size(icb: *const NmbIndirectCommandBuffer) -> u64 {
    guard(0, || Ok(get(icb)?.0.size()))
}

/// `gpuResourceID`: the word an argument buffer holds for the buffer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_resource_id(icb: *const NmbIndirectCommandBuffer) -> u64 {
    guard(0, || Ok(get(icb)?.0.gpu_resource_id().0))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_allocated_size(icb: *const NmbIndirectCommandBuffer) -> u64 {
    guard(0, || Ok(get(icb)?.0.allocated_size()))
}

/// `resetWithRange:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_reset(icb: *const NmbIndirectCommandBuffer, start: u64, count: u64) -> bool {
    guard(false, || {
        get(icb)?.0.reset_with_range(start..start.saturating_add(count)).map_err(e("indirect command buffer reset"))?;
        Ok(true)
    })
}

/// The command at `index` (`kind` 0 compute, else render): `reset`, and `setBarrier` (`barrier` 1) / `clearBarrier` (0).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_command_reset(icb: *const NmbIndirectCommandBuffer, index: u64, kind: u32) -> bool {
    guard(false, || {
        if kind == COMPUTE { compute_command(icb, index)?.reset() } else { render_command(icb, index)?.reset() }
            .map_err(e("indirect command reset"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_command_barrier(icb: *const NmbIndirectCommandBuffer, index: u64, kind: u32, barrier: bool) -> bool {
    guard(false, || {
        match (kind == COMPUTE, barrier) {
            (true, true) => compute_command(icb, index)?.set_barrier(),
            (true, false) => compute_command(icb, index)?.clear_barrier(),
            (false, true) => render_command(icb, index)?.set_barrier(),
            (false, false) => render_command(icb, index)?.clear_barrier(),
        }
        .map_err(e("indirect command barrier"))?;
        Ok(true)
    })
}

/// A render command's `setRenderPipelineState:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_render_set_pipeline(icb: *const NmbIndirectCommandBuffer, index: u64, pipeline: *const NmbRenderPipeline) -> bool {
    guard(false, || {
        render_command(icb, index)?.set_render_pipeline_state(&get(pipeline)?.0)
            .map_err(e("indirect render pipeline"))?;
        Ok(true)
    })
}

/// A command's buffer at `slot` of `stage` (0 kernel, 1 vertex, 2 fragment); a null buffer unsets it. `stride` `u64::MAX`: no attribute
/// stride (`setVertexBuffer:offset:atIndex:`), else `setVertexBuffer:offset:attributeStride:atIndex:` (vertex and kernel buffers).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_set_buffer(icb: *const NmbIndirectCommandBuffer, index: u64, stage: u32, buffer: *const NmbBuffer, offset: u64,
                                     stride: u64, slot: u32) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|b| b.0.live()).transpose()?;
        match (stage, stride) {
            (COMPUTE, u64::MAX) => compute_command(icb, index)?.set_kernel_buffer(buffer.as_deref(), offset, slot),
            (COMPUTE, _) => compute_command(icb, index)?.set_kernel_buffer_with_stride(buffer.as_deref(), offset, stride, slot),
            (VERTEX, u64::MAX) => render_command(icb, index)?.set_vertex_buffer(buffer.as_deref(), offset, slot),
            (VERTEX, _) => render_command(icb, index)?.set_vertex_buffer_with_stride(buffer.as_deref(), offset, stride, slot),
            (FRAGMENT, _) => render_command(icb, index)?.set_fragment_buffer(buffer.as_deref(), offset, slot),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("indirect command buffer binding"))?;
        Ok(true)
    })
}

/// A render command's `drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_render_draw(icb: *const NmbIndirectCommandBuffer, index: u64, primitive: u64, start: u64, count: u64,
                                      instances: u64, base_instance: u64) -> bool {
    guard(false, || {
        render_command(icb, index)?
            .draw_primitives(raw::<PrimitiveType>(primitive, "primitive")?, start, count, instances, base_instance)
            .map_err(e("indirect draw"))?;
        Ok(true)
    })
}

/// A render command's `drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:`.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_icb_render_draw_indexed(icb: *const NmbIndirectCommandBuffer, index: u64, primitive: u64, count: u64,
                                              index_type: u64, indices: *const NmbBuffer, offset: u64, instances: u64, base_vertex: i64,
                                              base_instance: u64) -> bool {
    guard(false, || {
        render_command(icb, index)?
            .draw_indexed_primitives(raw::<PrimitiveType>(primitive, "primitive")?, count, raw::<IndexType>(index_type, "index type")?,
                                     &*get(indices)?.0.live()?, offset, instances, base_vertex, base_instance)
            .map_err(e("indirect indexed draw"))?;
        Ok(true)
    })
}

/// A compute command's `setComputePipelineState:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_compute_set_pipeline(icb: *const NmbIndirectCommandBuffer, index: u64, pipeline: *const NmbComputePipeline) -> bool {
    guard(false, || {
        compute_command(icb, index)?.set_compute_pipeline_state(&get(pipeline)?.0)
            .map_err(e("indirect compute pipeline"))?;
        Ok(true)
    })
}

/// A compute command's `concurrentDispatchThreads:` (`threads`) or `concurrentDispatchThreadgroups:threadsPerThreadgroup:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_compute_dispatch(icb: *const NmbIndirectCommandBuffer, index: u64, grid: *const u64, per_group: *const u64,
                                           threads: bool) -> bool {
    guard(false, || {
        let command = compute_command(icb, index)?;
        let (grid, per_group) = (size(grid)?, size(per_group)?);
        if threads { command.concurrent_dispatch_threads(grid, per_group) } else { command.concurrent_dispatch_threadgroups(grid, per_group) }
            .map_err(e("indirect dispatch"))?;
        Ok(true)
    })
}

/// A compute command's `setThreadgroupMemoryLength:atIndex:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_compute_set_threadgroup_memory(icb: *const NmbIndirectCommandBuffer, index: u64, length: u32, slot: u32) -> bool {
    guard(false, || {
        compute_command(icb, index)?.set_threadgroup_memory_length(length, slot)
            .map_err(e("indirect threadgroup memory"))?;
        Ok(true)
    })
}

/// `setIndirectCommandBuffer:atIndex:` of an argument encoder; a null buffer writes 0.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_icb(encoder: *const NmbArgumentEncoder, icb: *const NmbIndirectCommandBuffer, index: u32) -> bool {
    guard(false, || {
        get(encoder)?.0.set_indirect_command_buffer(optional(icb)?.map(|b| &b.0), index)
            .map_err(e("argument encoder indirect command buffer"))?;
        Ok(true)
    })
}

/// `useResource:usage:(stages:)` of an indirect command buffer: one made resident for writing is a buffer the GPU may write.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_use_icb(encoder: *mut NmbEncoder, icb: *const NmbIndirectCommandBuffer, usage: u64, stages: u64) -> bool {
    guard(false, || {
        let resource = ResourceRef::IndirectCommandBuffer(&get(icb)?.0);
        let usage = raw::<ResourceUsage>(usage, "resource usage")?;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.use_resource(resource, usage),
            NmbEncoder::Render(r) => r.use_resource(resource, usage, raw::<RenderStages>(stages, "render stages")?),
            NmbEncoder::Blit(_) => return Err("useResource on a blit encoder".into()),
        }
        .map_err(e("use indirect command buffer"))?;
        Ok(true)
    })
}

/// `executeCommandsInBuffer:withRange:` (`range_buffer` null) or `executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:` (the
/// range read from `range_buffer` at `range_offset`), in a render or compute encoder.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_execute_icb(encoder: *mut NmbEncoder, icb: *const NmbIndirectCommandBuffer, start: u64, count: u64,
                                          range_buffer: *const NmbBuffer, range_offset: u64) -> bool {
    guard(false, || {
        let icb = &get(icb)?.0;
        let range = start..start.saturating_add(count);
        let range_buffer = optional(range_buffer)?.map(|b| b.0.live()).transpose()?;
        match (get_mut(encoder)?, range_buffer) {
            (NmbEncoder::Render(r), None) => r.execute_commands_in_buffer(icb, range),
            (NmbEncoder::Render(r), Some(b)) => r.execute_commands_in_buffer_indirect(icb, &b, range_offset),
            (NmbEncoder::Compute(c), None) => c.execute_commands_in_buffer(icb, range),
            (NmbEncoder::Compute(c), Some(b)) => c.execute_commands_in_buffer_indirect(icb, &b, range_offset),
            (NmbEncoder::Blit(_), _) => return Err("executeCommandsInBuffer on a blit encoder".into()),
        }
        .map_err(e("execute indirect commands"))?;
        Ok(true)
    })
}

/// A blit encoder's `copyIndirectCommandBuffer:sourceRange:destination:destinationIndex:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_copy_icb(encoder: *mut NmbEncoder, source: *const NmbIndirectCommandBuffer, start: u64, count: u64,
                                    destination: *const NmbIndirectCommandBuffer, destination_index: u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_indirect_command_buffer(&get(source)?.0, start..start.saturating_add(count), &get(destination)?.0,
                                                    destination_index).map_err(e("copy indirect commands"))?;
        Ok(true)
    })
}

/// A blit encoder's `resetCommandsInBuffer:withRange:` (`optimize` false) or `optimizeIndirectCommandBuffer:withRange:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_reset_icb(encoder: *mut NmbEncoder, icb: *const NmbIndirectCommandBuffer, start: u64, count: u64, optimize: bool)
                                     -> bool {
    guard(false, || {
        let (icb, range) = (&get(icb)?.0, start..start.saturating_add(count));
        let blit = blit(encoder)?;
        if optimize { blit.optimize_indirect_command_buffer(icb, range) } else { blit.reset_commands_in_buffer(icb, range) }
            .map_err(e("reset indirect commands"))?;
        Ok(true)
    })
}

/// A render encoder's `memoryBarrierWithScope:afterStages:beforeStages:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_memory_barrier(encoder: *mut NmbEncoder, scope: u64, after: u64, before: u64) -> bool {
    guard(false, || {
        let scope = raw::<BarrierScope>(scope, "barrier scope")?;
        let (after, before) = (raw::<RenderStages>(after, "render stages")?, raw::<RenderStages>(before, "render stages")?);
        render(encoder)?.memory_barrier_with_scope(scope, after, before);
        Ok(true)
    })
}

// ---- encoders ----

pub enum NmbEncoder {
    Compute(ComputeCommandEncoder),
    Render(RenderCommandEncoder),
    Blit(BlitCommandEncoder),
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_encoder_new(command_buffer: *mut NmbCommandBuffer) -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbEncoder::Compute(get(command_buffer)?.0.compute_command_encoder().map_err(e("compute encoder"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_encoder_new(command_buffer: *mut NmbCommandBuffer) -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbEncoder::Blit(get(command_buffer)?.0.blit_command_encoder().map_err(e("blit encoder"))?))))
}

#[repr(C)]
pub struct NmbPassAttachment {
    pub texture: *mut NmbTexture,
    pub level: u64,
    pub slice: u64,
    pub depth_plane: u64,
    pub load: u64,
    pub store: u64,
    pub clear: [f64; 4],
    pub resolve_texture: *mut NmbTexture,
    pub resolve_level: u64,
    pub resolve_slice: u64,
    pub resolve_depth_plane: u64,
    pub resolve_filter: u64,
}

#[repr(C)]
pub struct NmbRenderPassDescriptor {
    pub colors: [NmbPassAttachment; 8],
    pub depth: NmbPassAttachment,
    pub stencil: NmbPassAttachment,
    pub width: u64,
    pub height: u64,
    pub array_length: u64,
    pub samples: u64,
    pub visibility: *const NmbBuffer,
    /// `tileWidth`, `tileHeight`, `imageblockSampleLength` and `threadgroupMemoryLength` of the pass (0 for Metal's defaults).
    pub tile_width: u64,
    pub tile_height: u64,
    pub imageblock_sample_length: u64,
    pub threadgroup_memory_length: u64,
}

fn texture_of(a: &NmbPassAttachment) -> Result<Option<Texture>, String> {
    if a.texture.is_null() { Ok(None) } else { Ok(Some(get(a.texture)?.0.live()?.clone())) }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_encoder_new(command_buffer: *mut NmbCommandBuffer, descriptor: *const NmbRenderPassDescriptor)
                                         -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut pass = RenderPassDescriptor::new();
        for (slot, a) in pass.color_attachments.iter_mut().zip(d.colors.iter()) {
            slot.texture = texture_of(a)?;
            slot.resolve_texture = optional(a.resolve_texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?;
            slot.resolve_level = a.resolve_level;
            slot.resolve_slice = a.resolve_slice;
            slot.resolve_depth_plane = a.resolve_depth_plane;
            slot.level = a.level;
            slot.slice = a.slice;
            slot.depth_plane = a.depth_plane;
            slot.load_action = LoadAction::from_raw(a.load).map_err(e("load action"))?;
            slot.store_action = StoreAction::from_raw(a.store).map_err(e("store action"))?;
            slot.clear_color = ClearColor::new(a.clear[0], a.clear[1], a.clear[2], a.clear[3]);
        }
        let depth = &mut pass.depth_attachment;
        depth.texture = texture_of(&d.depth)?;
        depth.resolve_texture = optional(d.depth.resolve_texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?;
        depth.resolve_level = d.depth.resolve_level;
        depth.resolve_slice = d.depth.resolve_slice;
        depth.resolve_depth_plane = d.depth.resolve_depth_plane;
        depth.depth_resolve_filter = MultisampleDepthResolveFilter::from_raw(d.depth.resolve_filter).map_err(e("depth resolve filter"))?;
        depth.level = d.depth.level;
        depth.slice = d.depth.slice;
        depth.depth_plane = d.depth.depth_plane;
        depth.load_action = LoadAction::from_raw(d.depth.load).map_err(e("load action"))?;
        depth.store_action = StoreAction::from_raw(d.depth.store).map_err(e("store action"))?;
        depth.clear_depth = d.depth.clear[0];
        let stencil = &mut pass.stencil_attachment;
        stencil.texture = texture_of(&d.stencil)?;
        stencil.resolve_texture = optional(d.stencil.resolve_texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?;
        stencil.resolve_level = d.stencil.resolve_level;
        stencil.resolve_slice = d.stencil.resolve_slice;
        stencil.resolve_depth_plane = d.stencil.resolve_depth_plane;
        stencil.stencil_resolve_filter = MultisampleStencilResolveFilter::from_raw(d.stencil.resolve_filter).map_err(e("stencil resolve filter"))?;
        stencil.level = d.stencil.level;
        stencil.slice = d.stencil.slice;
        stencil.depth_plane = d.stencil.depth_plane;
        stencil.load_action = LoadAction::from_raw(d.stencil.load).map_err(e("load action"))?;
        stencil.store_action = StoreAction::from_raw(d.stencil.store).map_err(e("store action"))?;
        stencil.clear_stencil = d.stencil.clear[0] as u32;
        pass.render_target_width = d.width;
        pass.render_target_height = d.height;
        pass.render_target_array_length = d.array_length;
        pass.default_raster_sample_count = d.samples;
        pass.tile_width = d.tile_width;
        pass.tile_height = d.tile_height;
        pass.imageblock_sample_length = d.imageblock_sample_length;
        pass.threadgroup_memory_length = d.threadgroup_memory_length;
        if !d.visibility.is_null() {
            pass.visibility_result_buffer = Some(get(d.visibility)?.0.live()?.clone());
        }
        let encoder = get(command_buffer)?.0.render_command_encoder(&pass).map_err(e("render encoder"))?;
        Ok(boxed(NmbEncoder::Render(encoder)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_end(encoder: *mut NmbEncoder) -> bool {
    guard(false, || {
        if encoder.is_null() {
            return Err("null encoder".into());
        }
        // SAFETY: from `boxed`; ending releases it.
        let encoder = unsafe { Box::from_raw(encoder) };
        match *encoder {
            NmbEncoder::Compute(c) => c.end_encoding(),
            NmbEncoder::Render(r) => r.end_encoding(),
            NmbEncoder::Blit(b) => b.end_encoding(),
        }
        .map_err(e("end encoding"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_discard(encoder: *mut NmbEncoder) {
    release(encoder)
}

fn compute<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut ComputeCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Compute(c) => Ok(c),
        _ => Err("not a compute encoder".into()),
    }
}

fn render<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut RenderCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Render(r) => Ok(r),
        _ => Err("not a render encoder".into()),
    }
}

/// A raw `MTLBlitOption`: the runtime takes one at a time, as Metal's validation does.
fn blit_option(options: u64) -> Result<BlitOption, String> {
    Ok(match options {
        0 => BlitOption::None,
        1 => BlitOption::DepthFromDepthStencil,
        2 => BlitOption::StencilFromDepthStencil,
        4 => BlitOption::RowLinearPVRTC,
        _ => return Err(format!("blit options {options:#x} are not one Metal option")),
    })
}

fn blit<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut BlitCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Blit(b) => Ok(b),
        _ => Err("not a blit encoder".into()),
    }
}

fn optional<'a, T>(handle: *const T) -> Result<Option<&'a T>, String> {
    if handle.is_null() { Ok(None) } else { get(handle).map(Some) }
}

const COMPUTE: u32 = 0;
const VERTEX: u32 = 1;
const FRAGMENT: u32 = 2;
/// The tile stage of a render encoder (`setTileBuffer:` and its kin).
const TILE: u32 = 3;

fn bad_stage(stage: u32) -> String {
    format!("stage {stage} does not fit this encoder")
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_buffer(encoder: *mut NmbEncoder, stage: u32, buffer: *mut NmbBuffer, offset: u64, index: u32) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|b| b.0.live()).transpose()?;
        let buffer = buffer.as_deref();
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_buffer(buffer, offset, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_buffer_offset(encoder: *mut NmbEncoder, stage: u32, offset: u64, index: u32) -> bool {
    guard(false, || {
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_buffer_offset(offset, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_buffer_offset(offset, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_buffer_offset(offset, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_buffer_offset(offset, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set buffer offset"))?;
        Ok(true)
    })
}

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_encoder_set_bytes(encoder: *mut NmbEncoder, stage: u32, bytes: *const c_void, length: usize, index: u32)
                                               -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length) };
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_bytes(bytes, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_bytes(bytes, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_bytes(bytes, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_bytes(bytes, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set bytes"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_texture(encoder: *mut NmbEncoder, stage: u32, texture: *mut NmbTexture, index: u32) -> bool {
    guard(false, || {
        let texture = optional(texture)?.map(|t| t.0.slot()).transpose()?;
        let texture = texture.as_deref();
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_texture(texture, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_texture(texture, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_texture(texture, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_texture(texture, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set texture"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_sampler(encoder: *mut NmbEncoder, stage: u32, sampler: *mut NmbSampler, index: u32) -> bool {
    guard(false, || {
        let sampler = optional(sampler)?.map(|s| &s.0);
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_sampler_state(sampler, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_sampler_state(sampler, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_sampler_state(sampler, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_sampler_state(sampler, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set sampler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_set_pipeline(encoder: *mut NmbEncoder, pipeline: *mut NmbComputePipeline) -> bool {
    guard(false, || {
        compute(encoder)?.set_compute_pipeline_state(&get(pipeline)?.0).map_err(e("compute pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_set_threadgroup_memory(encoder: *mut NmbEncoder, length: u32, index: u32) -> bool {
    guard(false, || {
        compute(encoder)?.set_threadgroup_memory_length(length, index).map_err(e("threadgroup memory"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_dispatch(encoder: *mut NmbEncoder, size: *const u64, per_group: *const u64, threads: bool) -> bool {
    guard(false, || {
        let (s, g) = (triple(size)?, triple(per_group)?);
        let (s, g) = (Size::new(s[0], s[1], s[2]), Size::new(g[0], g[1], g[2]));
        let c = compute(encoder)?;
        if threads { c.dispatch_threads(s, g) } else { c.dispatch_threadgroups(s, g) }.map_err(e("dispatch"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_dispatch_indirect(encoder: *mut NmbEncoder, buffer: *mut NmbBuffer, offset: u64, per_group: *const u64) -> bool {
    guard(false, || {
        let g = triple(per_group)?;
        compute(encoder)?.dispatch_threadgroups_indirect(&*get(buffer)?.0.live()?, offset, Size::new(g[0], g[1], g[2]))
            .map_err(e("indirect dispatch"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_pipeline(encoder: *mut NmbEncoder, pipeline: *mut NmbRenderPipeline) -> bool {
    guard(false, || {
        render(encoder)?.set_render_pipeline_state(&get(pipeline)?.0).map_err(e("render pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_depth_stencil(encoder: *mut NmbEncoder, state: *mut NmbDepthStencil) -> bool {
    guard(false, || {
        render(encoder)?.set_depth_stencil_state(optional(state)?.map(|s| &s.0)).map_err(e("depth/stencil state"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_viewport(encoder: *mut NmbEncoder, viewport: *const f64) -> bool {
    guard(false, || {
        if viewport.is_null() {
            return Err("null viewport".into());
        }
        // SAFETY: the header's six values.
        let v = unsafe { std::slice::from_raw_parts(viewport, 6) };
        render(encoder)?.set_viewport(Viewport::new(v[0], v[1], v[2], v[3], v[4], v[5])).map_err(e("viewport"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_scissor(encoder: *mut NmbEncoder, rect: *const u64) -> bool {
    guard(false, || {
        if rect.is_null() {
            return Err("null scissor".into());
        }
        // SAFETY: the header's four values.
        let r = unsafe { std::slice::from_raw_parts(rect, 4) };
        render(encoder)?.set_scissor_rect(ScissorRect::new(r[0], r[1], r[2], r[3])).map_err(e("scissor"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_raster(encoder: *mut NmbEncoder, cull_mode: u64, winding: u64, fill_mode: u64) -> bool {
    guard(false, || {
        let r = render(encoder)?;
        r.set_cull_mode(raw::<CullMode>(cull_mode, "cull mode")?);
        r.set_front_facing_winding(raw::<Winding>(winding, "winding")?);
        r.set_triangle_fill_mode(raw::<TriangleFillMode>(fill_mode, "fill mode")?).map_err(e("fill mode"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_stencil_reference(encoder: *mut NmbEncoder, front: u32, back: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_stencil_reference_values(front, back);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_depth_bias(encoder: *mut NmbEncoder, bias: f32, slope_scale: f32, clamp: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_depth_bias(bias, slope_scale, clamp).map_err(e("depth bias"))?;
        Ok(true)
    })
}

/// SPI `setLineWidth:`: the runtime accepts Metal's default width of 1 and refuses any other (Apple's wide-line rule is unmeasured).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_line_width(encoder: *mut NmbEncoder, width: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_line_width(width).map_err(e("line width"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_visibility_mode(encoder: *mut NmbEncoder, mode: u64, offset: u64) -> bool {
    guard(false, || {
        let mode = VisibilityResultMode::from_raw(mode).map_err(e("visibility result mode"))?;
        render(encoder)?.set_visibility_result_mode(mode, offset).map_err(e("visibility result mode"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_color_store_action(encoder: *mut NmbEncoder, action: u64, index: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_color_store_action(StoreAction::from_raw(action).map_err(e("store action"))?, index)
            .map_err(e("color store action"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_color_store_action_options(encoder: *mut NmbEncoder, options: u64, index: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_color_store_action_options(StoreActionOptions::from_raw(options).map_err(e("store action options"))?, index)
            .map_err(e("color store action options"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_depth_store_action(encoder: *mut NmbEncoder, action: u64) -> bool {
    guard(false, || {
        render(encoder)?.set_depth_store_action(StoreAction::from_raw(action).map_err(e("store action"))?)
            .map_err(e("depth store action"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_depth_store_action_options(encoder: *mut NmbEncoder, options: u64) -> bool {
    guard(false, || {
        render(encoder)?.set_depth_store_action_options(StoreActionOptions::from_raw(options).map_err(e("store action options"))?)
            .map_err(e("depth store action options"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_stencil_store_action(encoder: *mut NmbEncoder, action: u64) -> bool {
    guard(false, || {
        render(encoder)?.set_stencil_store_action(StoreAction::from_raw(action).map_err(e("store action"))?)
            .map_err(e("stencil store action"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_stencil_store_action_options(encoder: *mut NmbEncoder, options: u64) -> bool {
    guard(false, || {
        render(encoder)?.set_stencil_store_action_options(StoreActionOptions::from_raw(options).map_err(e("store action options"))?)
            .map_err(e("stencil store action options"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_blend_color(encoder: *mut NmbEncoder, color: *const f32) -> bool {
    guard(false, || {
        if color.is_null() {
            return Err("null color".into());
        }
        // SAFETY: the header's four values.
        let c = unsafe { std::slice::from_raw_parts(color, 4) };
        render(encoder)?.set_blend_color(c[0], c[1], c[2], c[3]);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw(encoder: *mut NmbEncoder, primitive: u64, start: u32, count: u32, instances: u32, base_instance: u32)
                                  -> bool {
    guard(false, || {
        render(encoder)?.draw_primitives(raw::<PrimitiveType>(primitive, "primitive")?, start, count, instances, base_instance)
            .map_err(e("draw"))?;
        Ok(true)
    })
}

/// `drawPrimitives:indirectBuffer:indirectBufferOffset:` (`indices` null) or
/// `drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw_indirect(encoder: *mut NmbEncoder, primitive: u64, index_type: u64, indices: *const NmbBuffer,
                                           index_offset: u64, indirect: *const NmbBuffer, indirect_offset: u64) -> bool {
    guard(false, || {
        let primitive = raw::<PrimitiveType>(primitive, "primitive")?;
        let indirect = &get(indirect)?.0.live()?;
        if indices.is_null() {
            render(encoder)?.draw_primitives_indirect(primitive, indirect, indirect_offset)
        } else {
            render(encoder)?.draw_indexed_primitives_indirect(primitive, raw::<IndexType>(index_type, "index type")?, &*get(indices)?.0.live()?,
                                                               index_offset, indirect, indirect_offset)
        }
        .map_err(e("indirect draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_render_draw_indexed(encoder: *mut NmbEncoder, primitive: u64, count: u32, index_type: u64, indices: *mut NmbBuffer,
                                          offset: u64, instances: u32, base_vertex: i32, base_instance: u32) -> bool {
    guard(false, || {
        render(encoder)?.draw_indexed_primitives(raw::<PrimitiveType>(primitive, "primitive")?, count,
                                                 raw::<IndexType>(index_type, "index type")?, &*get(indices)?.0.live()?, offset, instances,
                                                 base_vertex, base_instance).map_err(e("indexed draw"))?;
        Ok(true)
    })
}

/// `setTessellationFactorBuffer:offset:instanceStride:`; a null buffer unsets it.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_tessellation_factor_buffer(encoder: *mut NmbEncoder, buffer: *mut NmbBuffer, offset: u64, instance_stride: u64)
                                                            -> bool {
    guard(false, || {
        let buffer = optional_buffer(buffer)?;
        render(encoder)?.set_tessellation_factor_buffer(buffer.as_deref(), offset, instance_stride).map_err(e("tessellation factor buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_tessellation_factor_scale(encoder: *mut NmbEncoder, scale: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_tessellation_factor_scale(scale);
        Ok(true)
    })
}

fn optional_buffer<'a>(buffer: *mut NmbBuffer) -> Result<Option<crate::purge::Live<'a, Buffer>>, String> {
    if buffer.is_null() { Ok(None) } else { get(buffer)?.0.live().map(Some) }
}

/// The four patch draws: `indirect` null takes `patch_start`, `patch_count`, `instances` and `base_instance`, otherwise reads them from
/// it at `indirect_offset`; `control_points_index` null draws the patches' own control points, otherwise indexes them through it.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_render_draw_patches(encoder: *mut NmbEncoder, control_points: u32, patch_start: u32, patch_count: u32,
                                          patch_index: *mut NmbBuffer, patch_index_offset: u64, control_point_index: *mut NmbBuffer,
                                          control_point_index_offset: u64, instances: u32, base_instance: u32, indirect: *mut NmbBuffer,
                                          indirect_offset: u64) -> bool {
    guard(false, || {
        let r = render(encoder)?;
        let (patch_index, points, indirect) = (optional_buffer(patch_index)?, optional_buffer(control_point_index)?, optional_buffer(indirect)?);
        let patch_index = patch_index.as_deref();
        let result = match (points.as_deref(), indirect.as_deref()) {
            (None, None) => r.draw_patches(control_points, patch_start, patch_count, patch_index, patch_index_offset, instances, base_instance),
            (None, Some(indirect)) => r.draw_patches_indirect(control_points, patch_index, patch_index_offset, indirect, indirect_offset),
            (Some(points), None) => r.draw_indexed_patches(control_points, patch_start, patch_count, patch_index, patch_index_offset, points,
                                                           control_point_index_offset, instances, base_instance),
            (Some(points), Some(indirect)) => r.draw_indexed_patches_indirect(control_points, patch_index, patch_index_offset, points,
                                                                              control_point_index_offset, indirect, indirect_offset),
        };
        result.map_err(e("patch draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_copy_buffer(encoder: *mut NmbEncoder, source: *mut NmbBuffer, source_offset: u64, destination: *mut NmbBuffer,
                                       destination_offset: u64, size: u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_buffer_to_buffer(&*get(source)?.0.live()?, source_offset, &*get(destination)?.0.live()?, destination_offset, size)
            .map_err(e("buffer copy"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_fill_buffer(encoder: *mut NmbEncoder, buffer: *mut NmbBuffer, start: u64, end: u64, value: u8) -> bool {
    guard(false, || {
        blit(encoder)?.fill_buffer(&*get(buffer)?.0.live()?, start..end, value).map_err(e("fill"))?;
        Ok(true)
    })
}

fn origin(v: *const u64) -> Result<Origin, String> {
    let v = triple(v)?;
    Ok(Origin::new(v[0], v[1], v[2]))
}

fn size(v: *const u64) -> Result<Size, String> {
    let v = triple(v)?;
    Ok(Size::new(v[0], v[1], v[2]))
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_blit_copy_texture(encoder: *mut NmbEncoder, source: *mut NmbTexture, source_slice: u64, source_level: u64,
                                        source_origin: *const u64, extent: *const u64, destination: *mut NmbTexture,
                                        destination_slice: u64, destination_level: u64, destination_origin: *const u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_texture_to_texture(&*get(source)?.0.live()?, source_slice, source_level, origin(source_origin)?, size(extent)?,
                                                    &*get(destination)?.0.live()?, destination_slice, destination_level,
                                                    origin(destination_origin)?).map_err(e("texture copy"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_blit_buffer_to_texture(encoder: *mut NmbEncoder, source: *mut NmbBuffer, offset: u64, bytes_per_row: u64,
                                             bytes_per_image: u64, extent: *const u64, destination: *mut NmbTexture, slice: u64,
                                             level: u64, destination_origin: *const u64, options: u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_buffer_to_texture(&*get(source)?.0.live()?, offset, bytes_per_row, bytes_per_image, size(extent)?,
                                                   &*get(destination)?.0.live()?, slice, level, origin(destination_origin)?, blit_option(options)?)
            .map_err(e("buffer to texture"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_blit_texture_to_buffer(encoder: *mut NmbEncoder, source: *mut NmbTexture, slice: u64, level: u64,
                                             source_origin: *const u64, extent: *const u64, destination: *mut NmbBuffer, offset: u64,
                                             bytes_per_row: u64, bytes_per_image: u64, options: u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_texture_to_buffer(&*get(source)?.0.live()?, slice, level, origin(source_origin)?, size(extent)?,
                                                   &*get(destination)?.0.live()?, offset, bytes_per_row, bytes_per_image, blit_option(options)?)
            .map_err(e("texture to buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_generate_mipmaps(encoder: *mut NmbEncoder, texture: *mut NmbTexture) -> bool {
    guard(false, || {
        blit(encoder)?.generate_mipmaps(&*get(texture)?.0.live()?).map_err(e("mipmaps"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_view_swizzle(texture: *mut NmbTexture, format: u64, kind: u64, levels: *const u64, slices: *const u64,
                                               swizzle: u64) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let (tie, t) = (get(texture)?.0.tie(), get(texture)?.0.live()?);
        if levels.is_null() || slices.is_null() {
            return Err("null levels or slices".into());
        }
        // SAFETY: the header's two words each.
        let (l, s) = unsafe { (std::slice::from_raw_parts(levels, 2), std::slice::from_raw_parts(slices, 2)) };
        let ranges = (l[0]..l[0].checked_add(l[1]).ok_or("levels overflow")?, s[0]..s[0].checked_add(s[1]).ok_or("slices overflow")?);
        let channels = swizzle_of(swizzle)?.unwrap_or(TextureSwizzleChannels::DEFAULT);
        let view = t.new_texture_view_with_swizzle(raw::<PixelFormat>(format, "pixel format")?, raw::<TextureType>(kind, "texture type")?,
                                                   ranges.0, ranges.1, channels);
        Ok(boxed(NmbTexture(Resource::tied(view.map_err(er("texture view"))?, tie))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_make_aliasable(texture: *const NmbTexture) -> bool {
    guard(false, || {
        get(texture)?.0.live()?.make_aliasable().map_err(e("make aliasable"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_is_aliasable(texture: *const NmbTexture) -> bool {
    guard(false, || Ok(get(texture)?.0.live()?.is_aliasable()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_make_aliasable(buffer: *const NmbBuffer) -> bool {
    guard(false, || {
        get(buffer)?.0.live()?.make_aliasable().map_err(e("make aliasable"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_is_aliasable(buffer: *const NmbBuffer) -> bool {
    guard(false, || Ok(get(buffer)?.0.live()?.is_aliasable()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constant_count(function: *const NmbFunction) -> u32 {
    guard(0, || Ok(get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?.len() as u32))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constant_at(function: *const NmbFunction, at: u32, name: *mut c_char, capacity: usize, index: *mut u64,
                                           data_type: *mut u64, required: *mut bool) -> bool {
    guard(false, || {
        let constants = get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?;
        let (key, constant) = constants.iter().nth(at as usize).ok_or("no such constant")?;
        if name.is_null() || capacity == 0 || index.is_null() || data_type.is_null() || required.is_null() {
            return Err("null out".into());
        }
        let bytes = key.as_bytes();
        let n = bytes.len().min(capacity - 1);
        // SAFETY: the caller gives `capacity` bytes at `name` and one word at each other pointer.
        unsafe {
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), name as *mut u8, n);
            *name.add(n) = 0;
            *index = u64::from(constant.index());
            *data_type = u64::from(constant.data_type().as_raw());
            *required = constant.is_required();
        }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constant_name_size(function: *const NmbFunction, at: u32) -> usize {
    guard(0, || {
        let constants = get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?;
        Ok(constants.iter().nth(at as usize).ok_or("no such constant")?.0.len() + 1)
    })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_viewports(encoder: *mut NmbEncoder, values: *const f64, count: usize) -> bool {
    guard(false, || {
        if count == 0 || count > 16 || values.is_null() { return Err("invalid viewport array".into()); }
        let v = unsafe { std::slice::from_raw_parts(values, count * 6) };
        let mut viewports = [Viewport::new(0.0, 0.0, 0.0, 0.0, 0.0, 1.0); 16];
        for (dst, chunk) in viewports[..count].iter_mut().zip(v.chunks_exact(6)) {
            *dst = Viewport::new(chunk[0], chunk[1], chunk[2], chunk[3], chunk[4], chunk[5]);
        }
        render(encoder)?.set_viewports(&viewports[..count]).map_err(e("viewports"))?;
        Ok(true)
    })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_scissors(encoder: *mut NmbEncoder, values: *const u64, count: usize) -> bool {
    guard(false, || {
        if count == 0 || count > 16 || values.is_null() { return Err("invalid scissor array".into()); }
        let v = unsafe { std::slice::from_raw_parts(values, count * 4) };
        let mut rects = [ScissorRect::new(0, 0, 0, 0); 16];
        for (dst, chunk) in rects[..count].iter_mut().zip(v.chunks_exact(4)) {
            *dst = ScissorRect::new(chunk[0], chunk[1], chunk[2], chunk[3]);
        }
        render(encoder)?.set_scissor_rects(&rects[..count]).map_err(e("scissor rectangles"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_allocated_size(texture: *const NmbTexture) -> u64 {
    guard(0, || Ok(get(texture)?.0.bytes()))
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_current_allocated_size(device: *const NmbDevice) -> u64 {
    guard(0, || {
        let w = get(device)?.0.work_counts();
        Ok(w.pooled_memory_bytes_live.saturating_add(w.empty_memory_bytes_live)
            .saturating_add(w.dedicated_memory_bytes_live).saturating_add(w.imported_memory_bytes_live))
    })
}

/// Set the link symbol while retaining the source definition and its constants.
///
/// # Safety
/// `name` is null or a readable, NUL-terminated UTF-8 string; `function` is live and exclusively borrowed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_set_specialized_name(function: *mut NmbFunction, name: *const c_char) -> bool {
    guard(false, || {
        let name = if name.is_null() { None } else { Some(unsafe { CStr::from_ptr(name) }.to_str().map_err(|_| "invalid function alias")?.to_string()) };
        let function = get_mut(function)?;
        function.0 = function.0.clone().with_specialized_name(name);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_queue_new_with_max_command_buffer_count(device: *mut NmbDevice, count: usize) -> *mut NmbQueue {
    guard(std::ptr::null_mut(), || {
        let queue = get(device)?.0.new_command_queue_with_max_command_buffer_count(count).map_err(e("command queue"))?;
        Ok(Box::into_raw(Box::new(NmbQueue(queue))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_diagnostic_id(buffer: *const NmbCommandBuffer) -> u64 {
    guard(0, || Ok(get(buffer)?.0.diagnostic_id()))
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_gpu_diagnostic_hook(hook: extern "C" fn(u32,u64,u64,u64)) {
    metal2vulkan_runtime::stage_trace::set_diagnostic_hook(hook);
}
