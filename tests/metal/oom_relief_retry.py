# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify Metal allocation-OOM relief retry across Rust bridge, C++ frontend helpers, and lock-scope invariants."""
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
NATIVE_METAL = ROOT / "userland/metal/NativeMetal"


def between(text: str, start: str, end: str) -> str:
    i = text.index(start)
    j = text.index(end, i + len(start))
    return text[i:j]


def strip_comments_and_strings(src: str) -> str:
    """Replace C/C++ comments and string/char literals with spaces of identical length so brace positions stay exact."""
    out = list(src)
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            while i < n and src[i] != "\n":
                out[i] = " "
                i += 1
        elif c == "/" and nxt == "*":
            out[i] = out[i + 1] = " "
            i += 2
            while i < n and not (src[i] == "*" and i + 1 < n and src[i + 1] == "/"):
                if src[i] != "\n":
                    out[i] = " "
                i += 1
            if i + 1 < n:
                out[i] = out[i + 1] = " "
                i += 2
        elif c in ('"', "'"):
            q = c
            out[i] = " "
            i += 1
            while i < n:
                ch = src[i]
                if ch != "\n":
                    out[i] = " "
                i += 1
                if ch == "\\" and i < n:
                    if src[i] != "\n":
                        out[i] = " "
                    i += 1
                elif ch == q:
                    break
        else:
            i += 1
    return "".join(out)


def verify_surface_buffer_lock_scope(frontend: str) -> None:
    sb = between(frontend, "static NBBuffer *surfaceBuffer(", "\n// PVRTC")
    clean = strip_comments_and_strings(sb)
    lock_pos = clean.index("std::lock_guard<std::mutex> lock(gSurfaceImportLock);")
    # Walk backward to find the '{' opening the lock_guard's enclosing block.
    depth = 0
    open_brace = -1
    for pos in range(lock_pos - 1, -1, -1):
        if clean[pos] == "}":
            depth += 1
        elif clean[pos] == "{":
            if depth == 0:
                open_brace = pos
                break
            depth -= 1
    assert open_brace >= 0, "could not locate lock_guard enclosing '{' in surfaceBuffer()"

    # Walk forward from open_brace to find its matching '}'.
    depth = 0
    close_brace = -1
    for pos in range(open_brace, len(clean)):
        if clean[pos] == "{":
            depth += 1
        elif clean[pos] == "}":
            depth -= 1
            if depth == 0:
                close_brace = pos
                break
    assert close_brace > lock_pos, "could not locate matching '}' for gSurfaceImportLock scope"

    gone_pos = clean.index("gone.clear();")
    relieve_pos = clean.index("relieveMemoryForOom()")
    assert close_brace < gone_pos < relieve_pos, (
        f"gSurfaceImportLock scope (ends at {close_brace}) must close before "
        f"gone.clear() ({gone_pos}) and relieveMemoryForOom() ({relieve_pos})"
    )
    # On the OOM relieve branch, pruneHeldImports must not be called redundantly inside the lock.
    oom_if = clean.index("if(attempt==0 && nmb_last_error_is_device_oom())")
    oom_else = clean.index("else if(attempt==0 && isRenderServer())", oom_if)
    assert "pruneHeldImports" not in clean[oom_if:oom_else], "redundant pruneHeldImports on OOM relieve branch"


def verify_frontend_coverage(frontend: str) -> None:
    assert 'OutOfMemory(Device)' not in frontend and 'OutOfMemory(Host)' not in frontend, (
        "frontend must use typed nmb_last_error_is_device_oom(), not string matching on Rust Debug text"
    )
    required_snippets = [
        "retryPurgeableOnDeviceOom([&]{return nmb_buffer_set_purgeable_state(_handle,state);})",
        "retryPurgeableOnDeviceOom([&]{return nmb_texture_set_purgeable_state(_handle,state);})",
        "retryPurgeableOnDeviceOom([&]{return nmb_heap_set_purgeable_state(_handle,state);})",
        "retryOnDeviceOom([&]{return nmb_texture_new_view(_handle,format,0,nullptr,nullptr,true);})",
        "retryOnDeviceOom([&]{return nmb_texture_new_view(_handle,format,type,l,s,false);})",
        "retryOnDeviceOom([&]{return nmb_texture_new_view_swizzle(_handle,format,type,l,r,packedSwizzle(swizzle));})",
        "retryOnDeviceOom([&]{return nmb_texture_new_on_buffer(buffer.handle,&descriptor,offset,row,surface);})",
        "retryOnDeviceOom([&]{return nmb_texture_new_on_surface(buffer.handle,&descriptor,offset,row,",
        "retryOnDeviceOom([&]{return nmb_texture_new_linear(self.handle,&descriptor,offset,row,image);})",
        "retryOnDeviceOom([&]{return nmb_heap_new_buffer(_handle,length,options,offset);})",
        "retryOnDeviceOom([&]{return nmb_heap_new_texture(_handle,&descriptor,offset);})",
        "handle=retryOnDeviceOom([&]{return nmb_texture_new(gDevice,&descriptor);});",
        "retryOnDeviceOom([&]{return nmb_heap_new(gDevice,d.type,d.size,(uint64_t)d.resourceOptions);})",
        "retryOnDeviceOom([&]{return nmb_buffer_new(gDevice,length,options,nullptr);})",
        "retryOnDeviceOom([&]{return nmb_buffer_new(gDevice,length,options,bytes);})",
        "retryOnDeviceOom([&]{return nmb_buffer_new_no_copy_releasing(gDevice,pointer,length,options,context?releaseBlock:nullptr,context);})",
        "NmbBuffer *h=nmb_buffer_new_no_copy_releasing(gDevice,base,bytes,MTLResourceStorageModeShared,releaseSurface,(void *)CFRetain(surface));",
        "NmbTexture *handle=retryOnDeviceOom([&]{return nmb_texture_new(gDevice,&descriptor);});",
        "NmbIndirectCommandBuffer *handle=retryOnDeviceOom([&]{return nmb_icb_new(gDevice,&r,count,(uint64_t)options);});",
    ]
    for snippet in required_snippets:
        assert snippet in frontend, f"missing expected OOM retry site in NativeBridgeMetalFrontend.mm: {snippet}"


def verify_bridge_coverage(objects_rs: str, purge_rs: str) -> None:
    # Ensure every runtime allocation / view error in NativeMetalObjects.rs goes through er(...) not untyped e(...).
    for label in (
        "buffer",
        "no-copy buffer",
        "heap",
        "heap buffer",
        "heap texture",
        "texture",
        "texture over buffer",
        "texture over surface",
        "texture view",
        "indirect command buffer",
    ):
        assert f'.map_err(e("{label}"))' not in objects_rs, (
            f'untyped .map_err(e("{label}")) left in NativeMetalObjects.rs; must use er("{label}")'
        )
        assert f'.map_err(er("{label}"))' in objects_rs, f'missing er("{label}") in NativeMetalObjects.rs'
    lin_fn = between(objects_rs, "pub extern \"C\" fn nmb_texture_new_linear(", "\n/// A view of `texture`:")
    assert '.map_err(er("linear texture"))' in lin_fn and '.map_err(e("linear texture"))' not in lin_fn
    assert "Oom = 2," in purge_rs and "2 => Cause::Oom," in objects_rs
    assert "self.counts.discarded.get(cause as usize)" in purge_rs
    for label in ("texture", "buffer", "heap"):
        assert f'crate::objects::er("{label}")' in purge_rs, f'missing er("{label}") in NativeMetalPurge.rs'
    # Guard against accidental regex/format regression in purge cause log.
    assert not re.search(r"discarded\[cause as usize\]", purge_rs), "Cause::Oom would panic indexing discarded[2]"


def main() -> None:
    out = Path(sys.argv[1])
    frontend = (NATIVE_METAL / "NativeBridgeMetalFrontend.mm").read_text()
    objects_rs = (NATIVE_METAL / "bridge/NativeMetalObjects.rs").read_text()
    purge_rs = (NATIVE_METAL / "bridge/NativeMetalPurge.rs").read_text()

    verify_surface_buffer_lock_scope(frontend)
    verify_frontend_coverage(frontend)
    verify_bridge_coverage(objects_rs, purge_rs)

    # 1. Extract and run C++ frontend OOM relief + retry tests under ASan + UBSan.
    (out / "oom_retry_helpers.inc").write_text(
        between(frontend, "template<typename Fn>\nstatic auto retryOnDeviceOom(", "\n@implementation NBBuffer {")
    )
    (out / "oom_relieve_fn.inc").write_text(
        between(frontend, "static bool relieveMemoryForOom() {", "\n// Pressure events are rare")
    )
    cxx_bin = out / "oom-relief-retry-cxx"
    subprocess.run(
        [
            "c++",
            "-std=c++17",
            "-O1",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{out}",
            str(ROOT / "tests/metal/test_oom_relief_retry.cpp"),
            "-o",
            str(cxx_bin),
        ],
        check=True,
    )
    subprocess.run([str(cxx_bin)], check=True)

    # 2. Extract and run Rust bridge typed OOM classification + guard() tests.
    guard_bridge = out / "oom_guard_bridge.rs"
    guard_bridge.write_text(between(objects_rs, "/// Runs `body`, turning an error", "\nfn boxed<T>("))
    error_bridge = out / "oom_error_bridge.rs"
    error_bridge.write_text(between(objects_rs, "/// Typed classification of runtime allocation errors", "\n/// The GPU scanout's"))
    rs_bin = out / "oom-relief-bridge-rs"
    subprocess.run(
        [
            "rustc",
            "--edition=2024",
            "--test",
            str(ROOT / "tests/metal/test_oom_relief_bridge.rs"),
            "-o",
            str(rs_bin),
        ],
        env={
            **os.environ,
            "OOM_GUARD_BRIDGE": str(guard_bridge.resolve()),
            "OOM_ERROR_BRIDGE": str(error_bridge.resolve()),
        },
        check=True,
    )
    subprocess.run([str(rs_bin)], check=True)


if __name__ == "__main__":
    main()
