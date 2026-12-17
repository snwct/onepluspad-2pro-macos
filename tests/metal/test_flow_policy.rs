// SPDX-License-Identifier: MIT
// Host contract test for flow_bits_for() and resolve_flow_bits() in NativeMetalObjects.rs.

include!(env!("FLOW_POLICY"));

fn resolve(env_flow: Option<&str>, external_encode_thread: bool, is_macos: bool) -> u32 {
    resolve_flow_bits(parse_flow_env(env_flow), external_encode_thread, is_macos)
}

#[test]
fn macos_defaults_clear_lowering_worker_only_with_external_encode_thread() {
    assert_eq!(resolve(None, false, true), 3);
    assert_eq!(resolve(None, true, true), 2);
}

#[test]
fn ipados_defaults_preserve_warm_records_and_commit_submit() {
    assert_eq!(resolve(None, false, false), 7);
    assert_eq!(resolve(None, true, false), 6);
}

#[test]
fn explicit_env_overrides_external_encode_thread() {
    assert_eq!(resolve(Some("3"), true, true), 3);
    assert_eq!(resolve(Some(" 7 "), true, true), 3);
    assert_eq!(resolve(Some("2"), false, true), 2);
    assert_eq!(resolve(Some("0"), false, true), 0);
    assert_eq!(resolve(Some("7"), true, false), 7);
    assert_eq!(resolve(Some("4"), true, false), 4);
}

#[test]
fn invalid_env_falls_back_to_policy_default() {
    assert_eq!(resolve(Some(""), true, true), 2);
    assert_eq!(resolve(Some("invalid"), true, true), 2);
    assert_eq!(resolve(Some("invalid"), false, true), 3);
    assert_eq!(resolve(Some("-1"), true, false), 6);
}

#[test]
fn flow_bits_for_honors_per_call_external_encode_thread_in_same_process() {
    let expected_off = if cfg!(target_os = "macos") { 3 } else { 7 };
    let expected_on = if cfg!(target_os = "macos") { 2 } else { 6 };
    // Alternating false/true/false in one process must never latch the first caller's flag.
    assert_eq!(flow_bits(), expected_off);
    assert_eq!(flow_bits_for(true), expected_on);
    assert_eq!(flow_bits_for(false), expected_off);
    assert_eq!(flow_bits_for(true), expected_on);
}

#[test]
#[ignore]
fn env_override_applies_through_flow_bits_for() {
    assert_eq!(flow_bits_for(true), 3);
    assert_eq!(flow_bits_for(false), 3);
    assert_eq!(flow_bits(), 3);
}
