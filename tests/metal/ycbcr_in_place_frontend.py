# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract production YCbCr in-place policy helpers from NativeBridgeMetalFrontend.mm for host testing."""
from pathlib import Path
import sys

from submit_frontend import NATIVE_METAL, between, frontend_source


def main() -> None:
    out = Path(sys.argv[1])
    source = frontend_source()
    helpers = between(
        source,
        'static bool ycbcrPlanesInPlace(bool macOS,',
        'static const char *copyIOSurfaceYCbCrMatrix(',
    )
    wrapper_start = helpers.index('static bool ycbcrPlanesInPlace()')
    wrapper_end = helpers.index('static bool isYCbCr420InPlaceFormat(', wrapper_start)
    pure = helpers[:wrapper_start] + helpers[wrapper_end:]
    (out / 'ycbcr_frontend.inc').write_text(pure)

    # Verify the C/Rust bridge ABI for ycbcr_matrix matches on both sides.
    header = (NATIVE_METAL / 'bridge' / 'NativeMetalObjects.h').read_text()
    rust = (NATIVE_METAL / 'bridge' / 'NativeMetalObjects.rs').read_text()
    h_decl = between(header, 'NmbTexture *nmb_texture_new_on_surface(', ';')
    r_decl = between(rust, 'pub extern "C" fn nmb_texture_new_on_surface(', ') -> *mut NmbTexture')
    assert 'const char *ycbcr_matrix' in h_decl, f'missing ycbcr_matrix in header: {h_decl}'
    assert 'ycbcr_matrix: *const c_char' in r_decl, f'missing ycbcr_matrix in Rust bridge: {r_decl}'

    # Verify the plugin maps /private/var/ngpu/debug/no-ycbcr-planes onto NATIVE_METAL_YCBCR_PLANES=0
    # and does not reference the removed METAL2VULKAN_YCBCR_PLANES_ONLY variable.
    plugin = (NATIVE_METAL.parent / 'macOS-DroidVM' / 'overlay' / 'metal' / 'NativeAdrenoMetalPlugin.mm').read_text()
    assert 'METAL2VULKAN_YCBCR_PLANES_ONLY' not in plugin
    assert 'setenv("NATIVE_METAL_YCBCR_PLANES", "0", 0)' in plugin


if __name__ == '__main__':
    main()
