# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the production memory-reclaim helpers from the metal2vulkan patch for host testing."""
from pathlib import Path
import sys


def patch_post_by_file(patch_text: str) -> dict[str, str]:
    files: dict[str, list[str]] = {}
    current = None
    for line in patch_text.splitlines():
        if line.startswith("diff --git "):
            parts = line.split()
            current = parts[3][2:] if len(parts) >= 4 and parts[3].startswith("b/") else None
            if current is not None:
                files.setdefault(current, [])
            continue
        if current is None or line.startswith(("+++ ", "--- ", "@@ ", "index ", "new file", "deleted file")):
            continue
        if line.startswith((" ", "+")):
            files[current].append(line[1:])
    return {path: "\n".join(lines) for path, lines in files.items()}


def extract_block(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        ch = source[pos]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise ValueError(f"unterminated item {signature!r}")


def main() -> None:
    patch_path = Path(sys.argv[1])
    by_file = patch_post_by_file(patch_path.read_text())
    device = by_file["crates/metal2vulkan-runtime/src/device/mod.rs"]
    memory = by_file["crates/metal2vulkan-runtime/src/memory.rs"]

    # Verify structural invariants in the patch's post-image so regressions fail the host test.
    if "crate::memory::release_all_kept(&shared.memory, shared.vk())" not in device:
        raise SystemExit("device/mod.rs must delegate release_kept_memory to crate::memory::release_all_kept")

    required = [
        "added: Instant::now(),",
        "let room = ahead_room_for_pool(self.largest_pooled(), bytes);",
        "let room = ahead_room_for_pool(pool.largest_pooled(), bytes);",
        "let bytes = memory.pooled_bytes(pool);",
        "if !host_copy_needs_ahead(current, room, bytes)",
        "let cause = trim_free_cause(idle);",
        "let since = block_idle_since(block.emptied, block.added);",
        "let detached = guard.take_reclaimable_ahead(Instant::now(), Duration::ZERO);",
        "count + release_detached_ahead(memory, device, detached, FreeCause::KeptForRoom)",
        "let detached = memory.take_reclaimable_ahead(now, idle);",
        "count + release_detached_ahead(&shared.memory, shared.vk(), detached, cause)",
    ]
    for snippet in required:
        if snippet not in memory:
            raise SystemExit(f"missing expected production snippet: {snippet!r}")

    # Verify Readying::stop() is NOT called inside take_reclaimable_ahead (must happen outside Mutex<Memory>).
    take_fn = extract_block(memory, "fn take_reclaimable_ahead(")
    if ".stop()" in take_fn:
        raise SystemExit("take_reclaimable_ahead must not call Readying::stop() under Mutex<Memory>")

    # Verify release_detached_ahead calls readying.stop() BEFORE locking memory.
    release_fn = extract_block(memory, "fn release_detached_ahead(")
    stop_pos = release_fn.index("readying.stop()")
    lock_pos = release_fn.index("lock(memory)")
    if stop_pos > lock_pos:
        raise SystemExit("release_detached_ahead must stop/join readying before acquiring lock(memory)")

    extracted = [
        extract_block(memory, "pub(super) fn ahead_room_for_pool("),
        extract_block(memory, "fn block_idle_since("),
        extract_block(memory, "fn ahead_idle_since("),
        extract_block(memory, "fn host_copy_needs_ahead("),
        extract_block(memory, "struct AheadReclaimCheck"),
        extract_block(memory, "fn ahead_reclaimable("),
        extract_block(memory, "fn trim_free_cause("),
    ]
    code = "\n\n".join(extracted)
    code = code.replace("pub(super) fn ", "fn ")
    print("use std::time::{Duration, Instant};\n")
    print(code)


if __name__ == "__main__":
    main()
