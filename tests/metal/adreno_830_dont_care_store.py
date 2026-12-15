# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify adreno-830-dont-care-store.patch applies cleanly over the series and extract its driver_facts rows."""
from pathlib import Path
import re
import subprocess
import sys


def main() -> None:
    series_path, main_patch_path, adreno_patch_path, out_dir = map(Path, sys.argv[1:5])

    series = [
        line.strip()
        for line in series_path.read_text().splitlines()
        if line.strip() and not line.strip().startswith("#")
    ]
    assert main_patch_path.name in series, f"{main_patch_path.name} missing from series"
    assert adreno_patch_path.name in series, f"{adreno_patch_path.name} missing from series"
    assert series.index(adreno_patch_path.name) > series.index(main_patch_path.name), (
        f"{adreno_patch_path.name} must appear after {main_patch_path.name} in series"
    )

    main_text = main_patch_path.read_text()
    match = re.search(
        r"(diff --git a/crates/metal2vulkan/src/device/driver_facts\.rs "
        r"b/crates/metal2vulkan/src/device/driver_facts\.rs.*?)(?=^diff --git |\Z)",
        main_text,
        re.S | re.M,
    )
    assert match, "driver_facts.rs section not found in main patch"
    main_sec = match.group(1)

    hunks = list(
        re.finditer(
            r"^@@ -(\d+),(\d+) \+(\d+),(\d+) @@[^\n]*\n(.*?)(?=^@@ |\Z)",
            main_sec,
            re.S | re.M,
        )
    )
    assert len(hunks) == 3, f"expected 3 driver_facts.rs hunks, got {len(hunks)}"

    lines = [f"// synthetic line {i + 1}\n" for i in range(2500)]
    for h in hunks:
        old_start = int(h.group(1))
        old_count = int(h.group(2))
        pre = [line[1:] for line in h.group(5).splitlines(keepends=True) if line.startswith((" ", "-"))]
        assert len(pre) == old_count
        lines[old_start - 1 : old_start - 1 + old_count] = pre

    repo = out_dir / "m2v"
    repo.mkdir(parents=True, exist_ok=True)
    subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
    target = repo / "crates/metal2vulkan/src/device/driver_facts.rs"
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text("".join(lines))

    main_sec_file = out_dir / "main_driver_facts.patch"
    main_sec_file.write_text(main_sec)
    subprocess.run(["git", "apply", str(main_sec_file)], cwd=repo, check=True)
    subprocess.run(["git", "apply", str(adreno_patch_path.resolve())], cwd=repo, check=True)

    patched = target.read_text()
    consts = re.findall(
        r"^(?:pub\(crate\)\s+)?const\s+(?:QUALCOMM_VENDOR_ID|ADRENO_\d+):\s*u32\s*=\s*0x[0-9a-fA-F_]+;",
        patched,
        re.M,
    )
    assert len(consts) >= 3, f"expected Qualcomm/Adreno constants, got {consts!r}"
    rows = re.findall(
        r"mesa_on\(\s*DriverFact::DontCareStoreIsOneOfMetals,\s*DriverId::MESA_TURNIP,\s*\([^)]+\),\s*\)",
        patched,
    )
    assert len(rows) >= 2, f"expected Turnip DontCareStoreIsOneOfMetals rows, got {rows!r}"

    out_rs = out_dir / "driver_facts_rows.rs"
    body = [
        *[c.replace("pub(crate) ", "") for c in consts],
        "const MEASURED_TURNIP: &[Measured<DriverFact>] = &[",
        *[f"    {r}," for r in rows],
        "];",
    ]
    out_rs.write_text("\n".join(body) + "\n")


if __name__ == "__main__":
    main()
