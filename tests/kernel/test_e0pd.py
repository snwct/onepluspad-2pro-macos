#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble and verify the exact AArch64 instruction words emitted by arm64-enable-e0pd.patch."""

from __future__ import annotations

import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path


def parse_patch_added_and_context(patch_text: str) -> dict[str, list[list[str]]]:
    files: dict[str, list[list[str]]] = {}
    cur_file: str | None = None
    cur_hunk: list[str] = []
    for line in patch_text.splitlines():
        if line.startswith("diff --git "):
            if cur_file and cur_hunk:
                files.setdefault(cur_file, []).append(cur_hunk)
            m = re.search(r" b/(.+)$", line)
            cur_file = m.group(1) if m else None
            cur_hunk = []
        elif line.startswith("@@ "):
            if cur_file and cur_hunk:
                files.setdefault(cur_file, []).append(cur_hunk)
            cur_hunk = []
        elif cur_file and line[:1] in (" ", "+") and not line.startswith("+++"):
            cur_hunk.append(line[1:])
    if cur_file and cur_hunk:
        files.setdefault(cur_file, []).append(cur_hunk)
    return files


def extract_added_defines(patch_text: str, rel_path: str, prefix: str) -> list[str]:
    in_file = False
    defs: list[str] = []
    for line in patch_text.splitlines():
        if line.startswith("diff --git "):
            in_file = line.endswith(f" b/{rel_path}")
        elif in_file and line.startswith("+") and not line.startswith("+++"):
            body = line[1:].strip()
            if body.startswith("#define ") and prefix in body:
                defs.append(body)
    return defs


def extract_if_block(hunk_lines: list[str], start_marker: str) -> list[str]:
    start = next(i for i, l in enumerate(hunk_lines) if start_marker in l)
    depth = 0
    block: list[str] = []
    for l in hunk_lines[start:]:
        block.append(l)
        s = l.strip()
        if s.startswith("#if"):
            depth += 1
        elif s.startswith("#endif"):
            depth -= 1
            if depth == 0:
                return block
    raise AssertionError(f"unterminated {start_marker}")


def read_macho64_text_words(obj_bytes: bytes) -> list[int]:
    magic, cputype, _, filetype, ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", obj_bytes, 0)
    assert magic == 0xFEEDFACF, f"expected MH_MAGIC_64, got 0x{magic:08x}"
    assert cputype == 0x0100000C, f"expected CPU_TYPE_ARM64, got 0x{cputype:08x}"
    assert filetype == 1, f"expected MH_OBJECT, got {filetype}"
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", obj_bytes, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            _, _, _, _, _, _, _, _, _, nsects, _ = struct.unpack_from("<II16sQQQQIIII", obj_bytes, off)
            sect_off = off + 72
            for _ in range(nsects):
                sectname, segname, _, size, fileoff = struct.unpack_from("<16s16sQQI", obj_bytes, sect_off)
                if sectname.rstrip(b"\x00") == b"__text" and segname.rstrip(b"\x00") == b"__TEXT":
                    assert size % 4 == 0, f"unaligned __text size {size}"
                    return list(struct.unpack_from(f"<{size // 4}I", obj_bytes, fileoff))
                sect_off += 80
        off += cmdsize
    raise AssertionError("__TEXT,__text section not found in Mach-O object")


def verify_e0pd_words(words: list[int], tmp_reg: int, tcr_reg: int) -> None:
    """Verify exact 5-instruction AArch64 sequence:
      0: mrs  x<tmp>, ID_AA64MMFR2_EL1     (0xd5380740 | tmp)
      1: tst  x<tmp>, #0xf000000000000000  (ANDS XZR, X<tmp>, #N=1,immr=4,imms=3)
      2: b.ne +8                           (cond=0x1 NE, imm19=+2 -> skip bic to ret)
      3: bic  x<tcr>, x<tcr>, #(1 << 56)   (AND X<tcr>, X<tcr>, #0xfeffffffffffffff)
      4: ret                               (0xd65f03c0)
    """
    assert len(words) == 5, f"expected 5 AArch64 instructions, got {len(words)}: {[hex(w) for w in words]}"
    w0, w1, w2, w3, w4 = words
    exp_mrs = 0xD5380740 | tmp_reg
    exp_tst = 0xF2440C1F | (tmp_reg << 5)
    exp_bne = 0x54000041  # B.NE +2 instructions (+8 bytes)
    exp_and = 0x9247F800 | (tcr_reg << 5) | tcr_reg
    exp_ret = 0xD65F03C0
    assert w0 == exp_mrs, f"insn 0: expected mrs x{tmp_reg}, ID_AA64MMFR2_EL1 (0x{exp_mrs:08x}), got 0x{w0:08x}"
    assert w1 == exp_tst, f"insn 1: expected tst x{tmp_reg}, #0xf000000000000000 (0x{exp_tst:08x}), got 0x{w1:08x}"
    assert w2 == exp_bne, f"insn 2: expected b.ne +8 (0x{exp_bne:08x}), got 0x{w2:08x}"
    assert w3 == exp_and, f"insn 3: expected bic x{tcr_reg}, #(1<<56) (0x{exp_and:08x}), got 0x{w3:08x}"
    assert w4 == exp_ret, f"insn 4: expected ret (0x{exp_ret:08x}), got 0x{w4:08x}"


def assemble_arm64_words(
    out_dir: Path,
    name: str,
    bcm_defs: list[str],
    proc_defs: list[str],
    block_lines: list[str],
) -> list[int]:
    asm_src = "\n".join([
        "#define ARM64_BOARD_CONFIG_BCM2837 1",
        "#define TCR_E0PD1_BIT (1ULL << 56)",
        *bcm_defs,
        *proc_defs,
        ".text",
        ".align 2",
        f".globl _{name}",
        f"_{name}:",
        *block_lines,
        "  ret",
    ]) + "\n"
    asm_file = out_dir / f"{name}.S"
    obj_file = out_dir / f"{name}.o"
    asm_file.write_text(asm_src)
    subprocess.run(
        [
            "clang",
            "-target", "arm64-apple-darwin",
            "-march=armv8.5a+crypto",
            "-x", "assembler-with-cpp",
            "-c", str(asm_file),
            "-o", str(obj_file),
        ],
        check=True,
    )
    return read_macho64_text_words(obj_file.read_bytes())


def main() -> None:
    patch_path = Path(sys.argv[1])
    out_dir = Path(sys.argv[2])
    patch_text = patch_path.read_text()

    assert "HAS_ARM_FEAT_SSBS2" not in patch_text, "HAS_ARM_FEAT_SSBS2 must not be present"

    bcm_defs = extract_added_defines(patch_text, "pexpert/pexpert/arm64/BCM2837.h", "HAS_E0PD")
    assert len(bcm_defs) == 1, f"expected HAS_E0PD define in BCM2837.h, got {bcm_defs}"

    proc_defs = extract_added_defines(patch_text, "osfmk/arm64/proc_reg.h", "ID_AA64MMFR2_EL1_E0PD_")
    assert len(proc_defs) == 3, f"expected 3 E0PD defines in proc_reg.h, got {proc_defs}"

    files = parse_patch_added_and_context(patch_text)
    assert "osfmk/arm64/arm64_e0pd_policy.h" not in files, "unused header must not exist"
    start_e0pd = extract_if_block(files["osfmk/arm64/start.s"][0], "#if defined(HAS_E0PD)")
    settcr_e0pd = extract_if_block(
        files["osfmk/arm64/machine_routines_asm.s"][0], "#if defined(HAS_E0PD)"
    )

    if shutil.which("clang"):
        start_words = assemble_arm64_words(out_dir, "test_start_e0pd", bcm_defs, proc_defs, start_e0pd)
        settcr_words = assemble_arm64_words(out_dir, "test_settcr_e0pd", bcm_defs, proc_defs, settcr_e0pd)
        verify_e0pd_words(start_words, tmp_reg=0, tcr_reg=1)
        verify_e0pd_words(settcr_words, tmp_reg=1, tcr_reg=0)

        # Negative self-check: flipping b.ne (cond=1) -> b.eq (cond=0) MUST fail verification
        inverted = list(start_words)
        inverted[2] = (inverted[2] & ~0xF) | 0x0
        failed_as_expected = False
        try:
            verify_e0pd_words(inverted, tmp_reg=0, tcr_reg=1)
        except AssertionError:
            failed_as_expected = True
        assert failed_as_expected, "verifier failed to reject inverted b.eq branch!"
    else:
        # GCC-only host fallback: preprocess with cc -E and verify exact guard sequence & branch polarity
        for name, block, tmp_reg, tcr_reg in (
            ("start", start_e0pd, "x0", "x1"),
            ("settcr", settcr_e0pd, "x1", "x0"),
        ):
            src = "\n".join([
                "#define ARM64_BOARD_CONFIG_BCM2837 1",
                "#define TCR_E0PD1_BIT (1ULL << 56)",
                *bcm_defs,
                *proc_defs,
                *block,
            ]) + "\n"
            f = out_dir / f"{name}_pp.S"
            f.write_text(src)
            pp = subprocess.check_output(["cc", "-E", "-P", "-x", "assembler-with-cpp", str(f)], text=True)
            lines = [" ".join(l.strip().split()) for l in pp.splitlines() if l.strip()]
            assert len(lines) == 5, f"{name}: expected 5 preprocessed lines, got {lines}"
            assert lines[0] == f"mrs {tmp_reg}, ID_AA64MMFR2_EL1", f"{name}: {lines[0]}"
            assert lines[1].startswith(f"tst {tmp_reg}, #") and "60" in lines[1], f"{name}: {lines[1]}"
            assert lines[2] == "b.ne 1f", f"{name}: {lines[2]}"
            assert lines[3].startswith(f"bic {tcr_reg}, {tcr_reg}, #") and "56" in lines[3], f"{name}: {lines[3]}"
            assert lines[4] == "1:", f"{name}: {lines[4]}"

    # Also compile and run a C check directly against the extracted proc_reg.h defines
    c_src = "\n".join([
        "#include <assert.h>",
        "#include <stdint.h>",
        *bcm_defs,
        *proc_defs,
        "int main(void) {",
        "  assert(HAS_E0PD == 1);",
        "  assert(ID_AA64MMFR2_EL1_E0PD_OFFSET == 60);",
        "  assert(ID_AA64MMFR2_EL1_E0PD_MASK == (0xfULL << 60));",
        "  assert(ID_AA64MMFR2_EL1_E0PD_EN == (1ULL << 60));",
        "  assert((0ULL & ID_AA64MMFR2_EL1_E0PD_MASK) == 0ULL);",
        "  assert(((~ID_AA64MMFR2_EL1_E0PD_MASK) & ID_AA64MMFR2_EL1_E0PD_MASK) == 0ULL);",
        "  for (uint64_t v = 1; v <= 0xfULL; v++) {",
        "    uint64_t mmfr2 = (v << ID_AA64MMFR2_EL1_E0PD_OFFSET) | 0x00101011ULL;",
        "    assert((mmfr2 & ID_AA64MMFR2_EL1_E0PD_MASK) != 0ULL);",
        "    assert((mmfr2 & ID_AA64MMFR2_EL1_E0PD_MASK) >= ID_AA64MMFR2_EL1_E0PD_EN);",
        "  }",
        "  return 0;",
        "}",
    ]) + "\n"
    c_file = out_dir / "e0pd_macros.c"
    c_bin = out_dir / "e0pd_macros"
    c_file.write_text(c_src)
    subprocess.run(
        [
            "cc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(c_file), "-o", str(c_bin),
        ],
        check=True,
    )
    subprocess.run([str(c_bin)], check=True)
    print("test_e0pd: PASS")


if __name__ == "__main__":
    main()
