# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and test the real flow_bits_for()/resolve_flow_bits() policy from NativeMetalObjects.rs."""
import os
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between

out = Path(sys.argv[1])
bridge = (NATIVE_METAL / 'bridge/NativeMetalObjects.rs').read_text()
header = (NATIVE_METAL / 'bridge/NativeMetalObjects.h').read_text()
frontend = (NATIVE_METAL / 'NativeBridgeMetalFrontend.mm').read_text()

# Verify C header and Rust FFI signature parity and wrapper delegation.
assert (
    'NmbDevice *nmb_device_open_with_options(const char *loader, const char *cache, void (*worker_start)(void), bool external_encode_thread);'
    in header
), 'C header signature mismatch for nmb_device_open_with_options'
assert 'nmb_device_open_with_options(loader,cachePath,isRenderServer()?renderWorkerStart:nullptr,encodeThreadOn())' in frontend, \
    'frontend must pass encodeThreadOn() to nmb_device_open_with_options'

open_block = between(bridge, 'pub unsafe extern "C" fn nmb_device_open(', '\n// What the runtime says')
assert 'nmb_device_open_with_options(loader, cache, None, false)' in open_block, \
    'nmb_device_open must delegate with external_encode_thread=false'
assert 'nmb_device_open_with_options(loader, cache, worker_start, false)' in open_block, \
    'nmb_device_open_with_worker_start must delegate with external_encode_thread=false'
assert 'external_encode_thread: bool,' in open_block, 'missing external_encode_thread parameter'
assert 'let flow = flow_bits_for(external_encode_thread);' in open_block, \
    'nmb_device_open_with_options must resolve flow via flow_bits_for(external_encode_thread)'
assert 'if flow & 1 != 0 {' in open_block, 'RenderLoweringPolicy::Worker must gate on flow & 1'
assert 'flow & 4 != 0' in open_block, 'PipelineRecords must gate on flow & 4'

extracted = out / 'flow_policy.rs'
extracted.write_text(
    between(bridge, 'fn parse_flow_env(', '\n/// # Safety\n/// `loader` and `cache` are C strings.')
)

exe = out / 'flow-policy'
subprocess.run(
    ['rustc', '--edition=2021', '--test', 'tests/metal/test_flow_policy.rs', '-o', exe],
    env={**os.environ, 'FLOW_POLICY': str(extracted.resolve())},
    check=True,
)
# Run once without NATIVE_METAL_FLOW (default alternating external_encode_thread checks)
# and once with explicit NATIVE_METAL_FLOW=3 override.
env_clean = {k: v for k, v in os.environ.items() if k != 'NATIVE_METAL_FLOW'}
subprocess.run([exe, '--nocapture'], env=env_clean, check=True)
subprocess.run(
    [exe, 'env_override_applies_through_flow_bits_for', '--ignored'],
    env={**env_clean, 'NATIVE_METAL_FLOW': '3'},
    check=True,
)
