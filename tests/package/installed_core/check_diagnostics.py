# SPDX-License-Identifier: Apache-2.0
"""Verify removed options and mismatched compilers are rejected."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--cmake', required=True)
p.add_argument('--prefix', required=True)
p.add_argument('--wlc', required=True)
a = p.parse_args()
with tempfile.TemporaryDirectory(prefix='wirelink-current-negative-') as temporary:
    root = Path(temporary)
    project = root / 'project'
    project.mkdir()
    (project / 'test.wl').write_text('version 1; message Tick @id(1) {}\n')
    common = '''cmake_minimum_required(VERSION 3.21)
project(current_negative LANGUAGES C)
find_package(Wirelink CONFIG REQUIRED)
add_library(api INTERFACE)
'''
    cases = [
        ('unknown_transport', 'wirelink_target_schema(api test.wl TRANSPORT typo)', a.wlc, "unknown TRANSPORT 'typo'"),
        ('missing_transport', 'wirelink_target_schema(api test.wl TRANSPORT udp)', a.wlc, 'TRANSPORT udp requires Wirelink::udp'),
        ('legacy_profile', 'wirelink_wlc_generate(TARGET probe SCHEMA test.wl PROFILE test.bind.wl)', a.wlc, 'unknown arguments: PROFILE'),
        ('legacy_runtime', 'wirelink_wlc_generate_runtime(TARGET probe)', a.wlc, 'Unknown CMake command'),
        ('missing_compiler', 'wirelink_wlc_generate_codec(TARGET probe SCHEMA test.wl)', str(root / 'absent'), 'does not name a file'),
    ]
    if os.name == 'posix':
        fake = root / 'incompatible-wlc'
        fake.write_text('#!/bin/sh\n[ "$1" = codegen-contract ] || exit 1\nprintf "2\\n"\n')
        fake.chmod(0o755)
        cases.append(('incompatible_compiler', 'wirelink_wlc_generate_codec(TARGET probe SCHEMA test.wl)', str(fake), 'provides generated-code contract 2, expected 1'))
    for name, invocation, compiler, diagnostic in cases:
        (project / 'CMakeLists.txt').write_text(common + invocation + '\n')
        result = subprocess.run([a.cmake, '-S', str(project), '-B', str(root / name),
                                 '-DCMAKE_PREFIX_PATH=' + a.prefix,
                                 '-DWIRELINK_WLC_EXECUTABLE=' + compiler], capture_output=True, text=True)
        output = result.stdout + result.stderr
        assert result.returncode and diagnostic in " ".join(output.split()), (name, output)
        assert not list((root / name).rglob('*_runtime.c'))
print('Generator and transport diagnostics PASS')
