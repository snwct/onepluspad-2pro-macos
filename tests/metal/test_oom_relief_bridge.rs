// SPDX-License-Identifier: MIT
// Host contract test for typed device/host OOM classification and Cause::Oom purge accounting,
// compiling the real NativeMetalPurge.rs together with the extracted guard/er/OOM functions from NativeMetalObjects.rs.

#![allow(dead_code)]
extern crate self as metal2vulkan_runtime;

use std::cell::RefCell;
use std::time::Duration;

#[path = "../../userland/metal/NativeMetal/bridge/NativeMetalPurge.rs"]
mod purge;
use purge::{Cause, Purge, Resource, AGAIN_FAILED};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MemoryKind {
    Host,
    Device,
    Heap,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    OutOfMemory(MemoryKind),
    DeviceLost,
    Invalid,
    Vulkan(i32),
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum PurgeableState {
    KeepCurrent = 1,
    NonVolatile,
    Volatile,
    Empty,
}

impl PurgeableState {
    fn raw(self) -> u64 {
        self as u64
    }
}

#[derive(Clone, Copy)]
pub struct Device;
pub type HeapType = ();
pub type TextureDescriptor = ();

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ResourceOptions;
impl ResourceOptions {
    fn from_raw(_: u64) -> Result<Self, &'static str> {
        Ok(Self)
    }
}

pub struct HeapDescriptor(u64);
impl HeapDescriptor {
    fn new(_: HeapType, size: u64, _: ResourceOptions) -> Self {
        Self(size)
    }
}

thread_local! {
    static NEXT_HEAP_ERR: RefCell<Option<Error>> = const { RefCell::new(None) };
}

impl Device {
    fn spare_age() -> Duration {
        Duration::from_secs(2)
    }
    fn new_buffer(&self, _: u64, _: ResourceOptions) -> Result<Buffer, Error> {
        Err(Error::Invalid)
    }
    fn new_texture(&self, _: &TextureDescriptor) -> Result<Texture, Error> {
        Err(Error::Invalid)
    }
    fn new_heap(&self, desc: &HeapDescriptor) -> Result<Heap, Error> {
        if let Some(err) = NEXT_HEAP_ERR.with(|e| e.borrow_mut().take()) {
            return Err(err);
        }
        Ok(Heap(desc.0, std::sync::Mutex::new(PurgeableState::NonVolatile)))
    }
}

pub struct Buffer;
impl Buffer {
    fn set_purgeable_state(&self, _: PurgeableState) -> Result<PurgeableState, Error> {
        Err(Error::Invalid)
    }
    fn length(&self) -> u64 {
        0
    }
}

pub struct Texture;
impl Texture {
    fn set_purgeable_state(&self, _: PurgeableState) -> Result<PurgeableState, Error> {
        Err(Error::Invalid)
    }
    fn backing_allocation_size(&self) -> u64 {
        0
    }
}

pub struct Heap(u64, std::sync::Mutex<PurgeableState>);
impl Heap {
    fn set_purgeable_state(&self, state: PurgeableState) -> Result<PurgeableState, Error> {
        let mut current = self.1.lock().unwrap();
        let old = *current;
        if state != PurgeableState::KeepCurrent {
            *current = state;
        }
        Ok(old)
    }
    fn size(&self) -> u64 {
        self.0
    }
}

pub mod objects {
    use super::{Error as RuntimeError, MemoryKind, ResourceOptions};
    use std::cell::RefCell;
    use std::ffi::c_char;

    thread_local! {
        static LAST: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
        static LAST_DEVICE_OOM: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    }

    pub(crate) fn set_error(why: String) {
        LAST.with(|last| {
            let mut last = last.borrow_mut();
            last.clear();
            last.extend(why.bytes().filter(|b| *b != 0));
            last.push(0);
        });
    }

    fn e<E: std::fmt::Debug>(what: &'static str) -> impl FnOnce(E) -> String {
        move |error| format!("{what}: {error:?}")
    }

    include!(env!("OOM_GUARD_BRIDGE"));
    include!(env!("OOM_ERROR_BRIDGE"));

    pub fn run_guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
        guard(fallback, body)
    }
}

#[test]
fn typed_error_classification_matches_only_device_and_host_oom() {
    assert!(objects::is_device_oom(&Error::OutOfMemory(MemoryKind::Device)));
    assert!(objects::is_device_oom(&Error::OutOfMemory(MemoryKind::Host)));
    assert!(!objects::is_device_oom(&Error::OutOfMemory(MemoryKind::Heap)));
    assert!(!objects::is_device_oom(&Error::DeviceLost));
    assert!(!objects::is_device_oom(&Error::Invalid));
    assert!(!objects::is_device_oom(&Error::Vulkan(-13)));
}

#[test]
fn guard_tracks_and_resets_device_oom_across_calls_and_panics() {
    // Device OOM sets flag.
    let res = objects::run_guard(0u32, || Err(Error::OutOfMemory(MemoryKind::Device)).map_err(objects::er("texture")));
    assert_eq!(res, 0);
    assert!(objects::nmb_last_error_is_device_oom());

    // Subsequent successful FFI call clears flag.
    let ok = objects::run_guard(0u32, || Ok(7u32));
    assert_eq!(ok, 7);
    assert!(!objects::nmb_last_error_is_device_oom());

    // Host OOM sets flag.
    let res = objects::run_guard(0u32, || Err(Error::OutOfMemory(MemoryKind::Host)).map_err(objects::er("buffer")));
    assert_eq!(res, 0);
    assert!(objects::nmb_last_error_is_device_oom());

    // Heap exhaustion (MemoryKind::Heap) must NOT set flag.
    let res = objects::run_guard(0u32, || Err(Error::OutOfMemory(MemoryKind::Heap)).map_err(objects::er("heap buffer")));
    assert_eq!(res, 0);
    assert!(!objects::nmb_last_error_is_device_oom());

    // DeviceLost must NOT set flag.
    let res = objects::run_guard(0u32, || Err(Error::DeviceLost).map_err(objects::er("texture")));
    assert_eq!(res, 0);
    assert!(!objects::nmb_last_error_is_device_oom());

    // Panic after er() clears flag so callers never treat a runtime panic as OOM.
    let res = objects::run_guard(0u32, || {
        let _ = objects::er("texture")(Error::OutOfMemory(MemoryKind::Device));
        panic!("simulated panic");
    });
    assert_eq!(res, 0);
    assert!(!objects::nmb_last_error_is_device_oom());
}

#[test]
fn cause_oom_sweep_and_discarded_replacement_error_classification() {
    let bytes = 4u64 << 20;
    let purge = Purge::new(&Device);
    let heap = Device.new_heap(&HeapDescriptor::new((), bytes, ResourceOptions)).unwrap();
    let res = Resource::kept(&purge, heap, ((), bytes, ResourceOptions));

    assert_eq!(res.set_state(PurgeableState::Volatile).unwrap(), PurgeableState::NonVolatile.raw());

    // Cause::Oom sweep discards idle Volatile resources and updates out_bytes without charging Pressure or Age counts.
    assert_eq!(purge.sweep(Cause::Oom, Duration::ZERO), bytes);
    let mut counts = [0u64; 16];
    purge.counts(&mut counts);
    assert_eq!(counts[0], 0, "Pressure discard count must stay 0 on Cause::Oom");
    assert_eq!(counts[1], 0, "Pressure discard bytes must stay 0 on Cause::Oom");
    assert_eq!(counts[2], 0, "Age discard count must stay 0 on Cause::Oom");
    assert_eq!(counts[3], 0, "Age discard bytes must stay 0 on Cause::Oom");
    assert_eq!(counts[9], bytes, "out_bytes must track Cause::Oom discards");

    // Re-placement hitting OutOfMemory(Device) returns Empty | AGAIN_FAILED and sets nmb_last_error_is_device_oom().
    NEXT_HEAP_ERR.with(|e| *e.borrow_mut() = Some(Error::OutOfMemory(MemoryKind::Device)));
    let ans = objects::run_guard(0u64, || res.set_state(PurgeableState::NonVolatile));
    assert_eq!(ans, PurgeableState::Empty.raw() | AGAIN_FAILED);
    assert!(objects::nmb_last_error_is_device_oom());

    // Re-placement hitting DeviceLost returns Empty | AGAIN_FAILED and keeps nmb_last_error_is_device_oom() == false.
    NEXT_HEAP_ERR.with(|e| *e.borrow_mut() = Some(Error::DeviceLost));
    let ans = objects::run_guard(0u64, || res.set_state(PurgeableState::NonVolatile));
    assert_eq!(ans, PurgeableState::Empty.raw() | AGAIN_FAILED);
    assert!(!objects::nmb_last_error_is_device_oom());

    // Subsequent re-placement succeeds, clears AGAIN_FAILED, and restores out_bytes to 0.
    let ans = objects::run_guard(0u64, || res.set_state(PurgeableState::NonVolatile));
    assert_eq!(ans, PurgeableState::Empty.raw());
    assert!(!objects::nmb_last_error_is_device_oom());
    purge.counts(&mut counts);
    assert_eq!(counts[9], 0);
}
