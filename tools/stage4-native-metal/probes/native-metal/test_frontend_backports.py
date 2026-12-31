#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the generated Metal frontend without a GPU or Apple frameworks.

    python3 test_frontend_backports.py path/to/build-bundle/obj/NativeAdrenoMetalV2.mm

Only compiler/cache I/O and Objective-C operations are modeled. The command
buffer counters, scope guards, single-flight map and rotations come from the
same translation unit that the bundle compiles. Never edit the supplied file.
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def section(s, start, stop):
    i = s.index(start)
    return s[i:s.index(stop, i + len(start))]


def fragments(s):
    # Substitute condition primitives, leaving the guarded decisions intact.
    enc = section(s, "- (void)_beginActiveRenderEncoder {", "- (void)commit {")
    enc = re.sub(r"- \(void\)(_\w+) \{", r"void \1() {", enc)
    enc = re.sub(r"\[_waitCond (\w+)\]", r"_waitCond->\1()", enc)
    enc = enc.replace("NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:0.25];",
                      "auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);")
    enc = enc.replace("[_waitCond waitUntilDate:deadline]", "_waitCond->wait(deadline)")
    enc = enc.replace("pthread_self()", "std::this_thread::get_id()")
    enc = enc.replace("pthread_equal(_activeEncoderOwnerThread, std::this_thread::get_id())",
                      "(_activeEncoderOwnerThread == std::this_thread::get_id())")
    if s.count("[self _waitForActiveEncodersBeforeCommit];") != 2:
        raise ValueError("both commit paths must wait for open encoders")
    yield "encoder", enc
    for kind, name in [("RenderTail", "renderTailGuard{_cmdBuf};"),
                       ("ParallelEnc", "guard{cb};")]:
        guard = section(s, "struct " + kind + "Guard {", name) + name
        guard = guard.replace("NMV2CommandBuffer *", "Encoder *")
        yield kind, re.sub(r"\[cb (\w+)\]", r"cb->\1()", guard)

    yield "state", section(s, "struct NMV2AirCacheKeyHash {", "#endif")
    yield "map", section(s, "std::shared_ptr<NmAirCompiler> _airCompiler;", "#endif")
    lifetime = section(s, "- (std::shared_ptr<NmAirCompiler>)_acquireAirCompiler {",
                       "- (void)_armAirCompilerTeardownWithDelayNs:")
    lifetime = lifetime.replace("- (std::shared_ptr<NmAirCompiler>)_acquireAirCompiler {",
                                "std::shared_ptr<NmAirCompiler> acquire() {")
    lifetime = lifetime.replace("- (void)_releaseAirCompiler:(std::shared_ptr<NmAirCompiler>)comp {",
                                "void release(std::shared_ptr<NmAirCompiler> comp) {")
    lifetime = lifetime.replace("[self _armAirCompilerTeardownWithDelayNs:nm_v2_air_compiler_idle_teardown_ns()]",
                                "++timers")
    yield "lifetime", lifetime
    yield "retire", section(s, "const uint64_t idleNs = nm_v2_air_compiler_idle_teardown_ns();",
                            "if (rearmDelayNs > 0ULL)")
    body = section(s, "std::shared_ptr<NMV2AirInFlightCompile> inFlight;",
                   "\n            }\n        }\n#else")
    body = body.replace("[st _acquireAirCompiler]", "st->acquire()")
    body = body.replace("[st _releaseAirCompiler:std::move(comp)]", "st->release(std::move(comp))")
    body = body.replace("[st _scheduleDebouncedMallocRelief]", "(void)0")
    # Count cache stores, without doing any filesystem I/O.
    stores = section(body, "if (airPack) {", "\n                    }\n                    if (inFlight)")
    yield "compile", body.replace(stores, "++stores;")
    yield "rotation", section(s, "static inline uint8_t nm_v2_resolve_iosurface_rot_mode",
                             "@interface NMV2IoSurfaceShadowRoot : NSObject")
    yield "bytes", section(s, "static inline uint64_t nm_v2_owned_tex_pool_max_bytes(",
                           "static inline uint64_t nm_v2_owned_tex_pool_max_single_bytes(")
    yield "entries", section(s, "static inline size_t nm_v2_owned_tex_pool_max_count(",
                             "#define kNMV2OwnedTexPoolMaxCount")
    yield "allow_early", section(s, "(nm_v2_device_status_flags(st->_dev)", " &&\n")


def main():
    source = Path(sys.argv[1]).read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory() as temp:
        tmp = Path(temp)
        for key, fragment in fragments(source):
            (tmp / (key + ".inc")).write_text(fragment, encoding="utf-8")
        exe = tmp / ("frontend.exe" if os.name == "nt" else "frontend")
        cpp = Path(__file__).with_name("frontend_backports.cpp")
        subprocess.run([os.getenv("CXX", "clang++"), "-std=c++17", "-pthread", "-O1",
                        "-Wall", "-Wextra", "-Werror", "-fno-omit-frame-pointer",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(tmp), str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], timeout=60, check=True)


if __name__ == "__main__":
    main()
