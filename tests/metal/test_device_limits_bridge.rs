// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compiles and executes the real working-set heap query and tessellation factor helpers
// extracted directly from userland/metal/NativeMetal/bridge/NativeMetalObjects.rs.

#[derive(Clone, Copy)]
struct MemoryHeapFlags(u32);

impl MemoryHeapFlags {
    fn as_raw(self) -> u32 {
        self.0
    }
}

#[derive(Clone, Copy)]
struct MemoryHeap {
    size: u64,
    flags: MemoryHeapFlags,
}

struct PhysicalDeviceMemoryProperties {
    memory_heap_count: u32,
    memory_heaps: [MemoryHeap; 16],
}

struct MockInstance {
    memory: PhysicalDeviceMemoryProperties,
}

impl MockInstance {
    unsafe fn get_physical_device_memory_properties(&self, _physical: u64) -> PhysicalDeviceMemoryProperties {
        PhysicalDeviceMemoryProperties {
            memory_heap_count: self.memory.memory_heap_count,
            memory_heaps: self.memory.memory_heaps,
        }
    }
}

struct DeviceHandles<'a> {
    instance: &'a MockInstance,
    physical_device: u64,
}

struct Device {
    instance: MockInstance,
}

impl Device {
    unsafe fn raw(&self) -> DeviceHandles<'_> {
        DeviceHandles {
            instance: &self.instance,
            physical_device: 1,
        }
    }
}

pub struct NmbDevice(Device, (), (), (), std::sync::Mutex<()>);

fn get<'a, T>(handle: *const T) -> Result<&'a T, String> {
    // SAFETY: test passes a valid stack pointer or null.
    unsafe { handle.as_ref() }.ok_or_else(|| "null handle".to_string())
}

fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    body().unwrap_or(fallback)
}

include!(env!("DEVICE_LIMITS_BRIDGE"));

fn make_device(heaps: &[(u32, u64)]) -> NmbDevice {
    let mut array = [MemoryHeap {
        size: 0,
        flags: MemoryHeapFlags(0),
    }; 16];
    for (dst, &(flags, size)) in array.iter_mut().zip(heaps.iter()) {
        *dst = MemoryHeap {
            size,
            flags: MemoryHeapFlags(flags),
        };
    }
    NmbDevice(
        Device {
            instance: MockInstance {
                memory: PhysicalDeviceMemoryProperties {
                    memory_heap_count: heaps.len() as u32,
                    memory_heaps: array,
                },
            },
        },
        (),
        (),
        (),
        std::sync::Mutex::new(()),
    )
}

#[test]
fn working_set_uses_largest_device_local_heap() {
    // Small 16G aperture slot (320 MiB) and decoder slot (1.5 GiB).
    let small = make_device(&[(1, 320u64 << 20)]);
    assert_eq!(nmb_device_working_set_bytes(&small), 320u64 << 20);

    let decoder = make_device(&[(1, 0x5FFFE000u64)]);
    assert_eq!(nmb_device_working_set_bytes(&decoder), 0x5FFFE000u64);

    // Large slots: WindowServer (3.5 GiB) and ordinary 256G slot (4 GiB).
    let ws = make_device(&[(1, 0xE0000000u64)]);
    assert_eq!(nmb_device_working_set_bytes(&ws), 0xE0000000u64);

    let ordinary = make_device(&[(1, 4u64 << 30)]);
    assert_eq!(nmb_device_working_set_bytes(&ordinary), 4u64 << 30);

    // Non-DEVICE_LOCAL host heap (16 GiB) must be ignored in favor of DEVICE_LOCAL heap.
    let mixed = make_device(&[(0, 16u64 << 30), (1, 1536u64 << 20), (1, 512u64 << 20)]);
    assert_eq!(nmb_device_working_set_bytes(&mixed), 1536u64 << 20);

    // Empty heaps or null device return 0 cleanly.
    let empty = make_device(&[]);
    assert_eq!(nmb_device_working_set_bytes(&empty), 0);
    assert_eq!(nmb_device_working_set_bytes(std::ptr::null()), 0);
}

#[test]
fn tessellation_factor_follows_vulkan_feature_and_limit() {
    assert_eq!(tessellation_max_factor(true, 64), 64);
    assert!(tessellation_max_factor(true, 64) >= 16);

    // Clamped to Metal's maximum factor of 64.
    assert_eq!(tessellation_max_factor(true, 128), 64);

    // Minimum supported factor (16) is supported; below 16 is unsupported.
    assert_eq!(tessellation_max_factor(true, 16), 16);
    assert!(tessellation_max_factor(true, 16) >= 16);
    assert_eq!(tessellation_max_factor(true, 8), 8);
    assert!(tessellation_max_factor(true, 8) < 16);

    // Missing tessellationShader feature or zero generation level disables tessellation.
    assert_eq!(tessellation_max_factor(false, 64), 0);
    assert_eq!(tessellation_max_factor(true, 0), 0);
}
