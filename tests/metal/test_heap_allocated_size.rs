// SPDX-License-Identifier: BSD-2-Clause-Patent
extern crate self as metal2vulkan_runtime;

use std::cell::Cell;
use std::time::Duration;

#[allow(dead_code)] // Compile the complete production module with the fixture's backend.
#[path = "../../userland/metal/NativeMetal/bridge/NativeMetalPurge.rs"]
mod purge;
use purge::{Cause, Purge, Resource};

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
pub type ResourceOptions = ();
pub type TextureDescriptor = ();

pub struct HeapDescriptor(u64);

impl HeapDescriptor {
    fn new(_: HeapType, size: u64, _: ResourceOptions) -> Self {
        Self(size)
    }
}

impl Device {
    fn spare_age() -> Duration {
        unreachable!("test drives pressure explicitly")
    }
    fn new_buffer(&self, _: u64, _: ResourceOptions) -> Result<Buffer, ()> {
        unreachable!("fixture allocates heaps only")
    }
    fn new_texture(&self, _: &TextureDescriptor) -> Result<Texture, ()> {
        unreachable!("fixture allocates heaps only")
    }
    fn new_heap(&self, desc: &HeapDescriptor) -> Result<Heap, ()> {
        HEAPS_MADE.with(|count| count.set(count.get() + 1));
        Ok(Heap(desc.0, std::sync::Mutex::new(PurgeableState::NonVolatile)))
    }
}

thread_local! {
    static HEAPS_MADE: Cell<u32> = const { Cell::new(0) };
}

pub struct Buffer;
impl Buffer {
    fn set_purgeable_state(&self, _: PurgeableState) -> Result<PurgeableState, ()> {
        unreachable!()
    }
    fn length(&self) -> u64 {
        unreachable!()
    }
}

pub struct Texture;
impl Texture {
    fn set_purgeable_state(&self, _: PurgeableState) -> Result<PurgeableState, ()> {
        unreachable!()
    }
    fn backing_allocation_size(&self) -> u64 {
        unreachable!()
    }
}

pub struct Heap(u64, std::sync::Mutex<PurgeableState>);
impl Heap {
    fn set_purgeable_state(&self, state: PurgeableState) -> Result<PurgeableState, ()> {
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
    #[allow(dead_code)] // The baseline getter does not reach the backing allocation.
    fn current_allocated_size(&self) -> u64 {
        self.0
    }
    fn used_size(&self) -> u64 {
        0
    }
}

mod objects {
    pub fn set_error(error: String) {
        panic!("unexpected heap backend failure: {error}");
    }
    pub fn er<E: std::fmt::Debug>(what: &'static str) -> impl FnOnce(E) -> String {
        move |error| format!("{what}: {error:?}")
    }
}

fn get<'a, T>(handle: *const T) -> Result<&'a T, String> {
    // The test passes a pointer to a live local NmbHeap.
    unsafe { handle.as_ref() }.ok_or_else(|| "null test handle".into())
}

fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    body().unwrap_or(fallback)
}

include!(env!("HEAP_QUERIES"));

#[test]
fn heap_query_observes_discard_without_restoring() {
    const SIZE: u64 = 1 << 20;
    let purge = Purge::new(&Device);
    let heap = NmbHeap(Resource::kept(&purge, Device.new_heap(&HeapDescriptor(SIZE)).unwrap(), ((), SIZE, ())));
    assert!(matches!(&heap.0, Resource::Kept(_)));
    assert_eq!(nmb_heap_size(&heap), SIZE);
    assert_eq!(nmb_heap_allocated_size(&heap), SIZE);
    assert_eq!(nmb_heap_used_size(&heap), 0);

    heap.0.set_state(PurgeableState::Empty).unwrap();
    assert_eq!(nmb_heap_allocated_size(&heap), SIZE, "Empty is a declaration until the sweep");
    assert_eq!(purge.sweep(Cause::Pressure, Duration::ZERO), SIZE);
    assert!(heap.0.peek().is_none());
    assert_eq!(nmb_heap_size(&heap), SIZE);
    assert_eq!(nmb_heap_allocated_size(&heap), 0, "discarded heap holds no backing");
    assert!(heap.0.peek().is_none());
    assert_eq!(HEAPS_MADE.with(Cell::get), 1);

    assert_eq!(heap.0.set_state(PurgeableState::NonVolatile).unwrap(), PurgeableState::Empty.raw());
    assert_eq!(HEAPS_MADE.with(Cell::get), 2);
    assert_eq!(nmb_heap_size(&heap), SIZE);
    assert_eq!(nmb_heap_allocated_size(&heap), SIZE);
}
