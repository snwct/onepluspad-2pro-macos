# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract production YCbCrInPlace bit-11/sampler helpers from the translator patch for host testing."""
from pathlib import Path
import sys

from host_tile_store_bounds import extract_fn, patch_post_by_file


def main() -> None:
    patch_path = Path(sys.argv[1])
    patch_text = patch_path.read_text()
    by_file = patch_post_by_file(patch_text)

    bind = by_file["crates/metal2vulkan/src/bind/ycbcr_in_place.rs"]
    api_tsv = by_file["crates/metal2vulkan/tests/api_signatures.tsv"]

    assert (
        "method\tmetal2vulkan::bind::YCbCrInPlace::is_codes\tpub fn is_codes(&self) -> bool"
        in api_tsv.splitlines()
    ), "api_signatures.tsv missing YCbCrInPlace::is_codes entry"

    methods = "\n\n".join([
        extract_fn(bind, "pub fn sampler(&self) -> YCbCrPlanesSampler"),
        extract_fn(bind, "pub fn planes_sampler(&self) -> Option<YCbCrPlanesSampler>"),
        extract_fn(bind, "pub fn is_codes(&self) -> bool"),
    ])
    conv_exprs = [
        line.strip()
        for line in bind.splitlines()
        if line.strip().startswith("bits | full << 8")
    ]
    assert len(conv_exprs) == 1, f"expected 1 conversion_word expression, got {conv_exprs!r}"
    conv = (
        "fn conversion_word(bits: u32, range: YCbCrRange, matrix: YCbCrMatrix, codes: bool) -> u32 {\n"
        "    let full = match range {\n"
        "        YCbCrRange::Video => 0,\n"
        "        YCbCrRange::Full => 1,\n"
        "    };\n"
        "    let m = match matrix {\n"
        "        YCbCrMatrix::Bt601 => 0,\n"
        "        YCbCrMatrix::Bt709 => 1,\n"
        "        YCbCrMatrix::Bt2020 => 2,\n"
        "    };\n"
        f"    {conv_exprs[0]}\n"
        "}"
    )
    print(f"impl YCbCrInPlace {{\n{methods}\n}}\n\n{conv}")


if __name__ == "__main__":
    main()
