// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compiles and executes the Turnip DontCareStoreIsOneOfMetals constants and MEASURED rows
// extracted directly from the patched `crates/metal2vulkan/src/device/driver_facts.rs`.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum DriverFact {
    DontCareStoreIsOneOfMetals,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct DriverId(u32);

impl DriverId {
    const MESA_RADV: Self = Self(3);
    const MESA_TURNIP: Self = Self(18);
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Measured<F> {
    fact: F,
    driver: DriverId,
    vendor: u32,
    device: u32,
}

const fn mesa_on<F>(fact: F, driver: DriverId, (vendor, device): (u32, u32)) -> Measured<F> {
    Measured {
        fact,
        driver,
        vendor,
        device,
    }
}

include!(env!("DRIVER_FACTS_ROWS"));

fn matches_dont_care_store(driver: DriverId, vendor: u32, device: u32) -> bool {
    MEASURED_TURNIP.iter().any(|row| {
        row.fact == DriverFact::DontCareStoreIsOneOfMetals
            && row.driver == driver
            && row.vendor == vendor
            && row.device == device
    })
}

#[test]
fn adreno_830_id_and_fact_registered() {
    assert_eq!(QUALCOMM_VENDOR_ID, 0x5143);
    assert_eq!(ADRENO_740, 0x4305_0a01);
    assert_eq!(ADRENO_830, 0x4405_0001);
    assert!(matches_dont_care_store(
        DriverId::MESA_TURNIP,
        QUALCOMM_VENDOR_ID,
        ADRENO_830
    ));
    assert!(matches_dont_care_store(
        DriverId::MESA_TURNIP,
        QUALCOMM_VENDOR_ID,
        ADRENO_740
    ));
}

#[test]
fn unknown_device_or_other_driver_does_not_match() {
    assert!(!matches_dont_care_store(
        DriverId::MESA_TURNIP,
        QUALCOMM_VENDOR_ID,
        0x4405_0002
    ));
    assert!(!matches_dont_care_store(
        DriverId::MESA_RADV,
        QUALCOMM_VENDOR_ID,
        ADRENO_830
    ));
    assert!(!matches_dont_care_store(
        DriverId::MESA_TURNIP,
        0x8086,
        ADRENO_830
    ));
}
