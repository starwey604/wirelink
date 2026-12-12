# SPDX-License-Identifier: Apache-2.0
"""Verify removed options and mismatched compilers are rejected."""
import argparse
import json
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
project(current_negative VERSION 8.0.0 LANGUAGES C)
find_package(Wirelink CONFIG REQUIRED)
add_library(api INTERFACE)
'''
    cases = [
        ('unknown_transport', 'wirelink_target_schema(api test.wl TRANSPORT typo)', a.wlc, "unknown TRANSPORT 'typo'"),
        ('missing_transport', 'wirelink_target_schema(api test.wl TRANSPORT udp)', a.wlc, 'TRANSPORT udp requires Wirelink::udp'),
        ('legacy_profile', 'wirelink_wlc_generate(TARGET probe SCHEMA test.wl PROFILE test.bind.wl)', a.wlc, 'unknown arguments: PROFILE'),
        ('legacy_runtime', 'wirelink_wlc_generate_runtime(TARGET probe)', a.wlc, 'Unknown CMake command'),
        ('missing_compiler', 'wirelink_wlc_generate(TARGET probe SCHEMA test.wl)', str(root / 'absent'), 'does not name a file'),
    ]
    for name, major, minor, diagnostic in [
        ('wrong_major', 2, 0, 'requires Wirelink 2.x'),
        ('future_minor', 1, 99, 'minimum 1.99.0'),
        ('invalid_minor', 1, '0', 'non-negative integer wirelink_min_minor'),
    ]:
        manifest = project / f'{name}.json'
        manifest.write_text(json.dumps({'wirelink_major': major, 'wirelink_min_minor': minor}))
        cases.append((name, f'wirelink_wlc_verify_manifest("{manifest.as_posix()}")', a.wlc, diagnostic))
    if os.name == 'posix':
        fake = root / 'incompatible-wlc'
        fake.write_text('#!/bin/sh\n[ "$1" = --version ] || exit 1\nprintf "wlc 2.0.0\\n"\n')
        fake.chmod(0o755)
        cases.append(('incompatible_compiler', 'wirelink_wlc_generate(TARGET probe SCHEMA test.wl)', str(fake), 'found wlc 2.0.0, expected wlc 1.x'))
        newer = root / 'newer-wlc'
        newer.write_text("""#!/bin/sh
case "$1" in
  --version) echo 'wlc 1.99.0' ;;
  inspect) echo '{"wirelink_major":1,"wirelink_min_minor":99}' ;;
  *) exit 1 ;;
esac
""")
        newer.chmod(0o755)
        cases.append(('newer_inspect', 'wirelink_wlc_generate(TARGET probe SCHEMA test.wl)', str(newer), 'minimum 1.99.0'))
    for name, invocation, compiler, diagnostic in cases:
        (project / 'CMakeLists.txt').write_text(common + invocation + '\n')
        result = subprocess.run([a.cmake, '-S', str(project), '-B', str(root / name),
                                 '-DCMAKE_PREFIX_PATH=' + a.prefix,
                                 '-DWIRELINK_WLC_EXECUTABLE=' + compiler], capture_output=True, text=True)
        output = result.stdout + result.stderr
        assert result.returncode and diagnostic in " ".join(output.split()), (name, output)
        assert not list((root / name).rglob('*_runtime.c'))
print('Generator and transport diagnostics PASS')
