#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for the boot state and crash reporter (image/bringup/erhai-state.sh)."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / 'image/bringup/erhai-state.sh'

BOOT_TIME = 1_700_000_000


def make_crash_ips(proc_name, exc_type='EXC_BAD_ACCESS', signal='SIGSEGV', bug_type='309'):
    header = {
        'app_name': proc_name,
        'bug_type': bug_type,
        'timestamp': '2026-12-13 00:00:00.00 +0000',
    }
    body = {
        'procName': proc_name,
        'faultingThread': 0,
        'exception': {'type': exc_type, 'signal': signal, 'codes': 'KERN_INVALID_ADDRESS'},
        'termination': {'namespace': 'SIGNAL', 'code': 11, 'indicator': 'Segmentation fault'},
        'threads': [{'triggered': True, 'frames': [{'imageIndex': 0, 'imageOffset': 16, 'symbol': 'main', 'symbolLocation': 4}]}],
        'usedImages': [{'name': proc_name}],
    }
    return json.dumps(header) + '\n' + json.dumps(body) + '\n'


def make_jetsam_ips(bug_type='298'):
    header = {
        'bug_type': bug_type,
        'timestamp': '2026-12-13 00:00:00.00 +0000',
        'os_version': 'macOS 27.3',
    }
    body = {
        'memoryStatus': {'memoryPages': {'free': 1024}},
        'processes': [{'name': 'Example', 'rpages': 100}],
    }
    return json.dumps(header) + '\n' + json.dumps(body) + '\n'


def write_with_mtime(path, text, mtime):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')
    os.utime(path, (mtime, mtime))


def rewrite_script(stub, root, console_path):
    text = SCRIPT.read_text(encoding='utf-8')
    # Run --watch in the foreground in host tests so subprocess.run waits for exit.
    daemon_block = re.compile(
        r'if \(\$watch\) \{\n\s*# Release rc\.server.*?close \$writer;\n\}',
        re.DOTALL,
    )
    assert daemon_block.search(text), 'daemonize block not found in erhai-state.sh'
    text = daemon_block.sub('', text, count=1)

    sleep_stmt = 'sleep($next - $now);'
    assert sleep_stmt in text, 'sleep statement not found in erhai-state.sh'
    text = text.replace(
        sleep_stmt,
        '++$::test_pass; exit 0 if $ENV{STUB_MAX_PASSES} && $::test_pass >= $ENV{STUB_MAX_PASSES};',
        1,
    )

    mapping = [
        ('/dev/console', str(console_path)),
        ('/usr/sbin/sysctl', str(stub / 'sysctl')),
        ('/bin/ps', str(stub / 'ps')),
        ('/usr/bin/log', str(stub / 'log')),
        ('/Users/*/Library/Logs/DiagnosticReports', str(root / 'users/*/diag')),
        ('/Library/Logs/DiagnosticReports', str(root / 'lib-diag')),
        ('/private/var/db', str(root / 'db')),
        ('/private/var/mobile/Library/Logs/CrashReporter', str(root / 'mobile-crash')),
    ]
    for tool in ('/bin/date', '/usr/bin/stat', '/usr/bin/perl'):
        if not Path(tool).exists():
            resolved = shutil.which(Path(tool).name)
            if resolved:
                mapping.append((tool, resolved))
    for old, new in mapping:
        text = text.replace(old, new)
    return text


def run_reporter(root, args, ps_script, boot_time=BOOT_TIME, bootargs='', max_passes=5):
    stub = root / 'stub'
    stub.mkdir(parents=True, exist_ok=True)
    for sub in ('lib-diag', 'db', 'users/tester/diag'):
        (root / sub).mkdir(parents=True, exist_ok=True)
    console = root / 'console.log'
    console.touch()

    sysctl_body = f'''#!/bin/sh
if [ "$1" = "-n" ] && [ "$2" = "kern.bootargs" ]; then
    printf '%s\\n' {bootargs!r}
    exit 0
fi
if [ "$1" = "-n" ] && [ "$2" = "kern.boottime" ]; then
    printf '{{ sec = {boot_time}, usec = 0 }} Thu Jan  1 00:00:00 1970\\n'
    exit 0
fi
echo "kern.maxvnodes: 1000"
'''
    (stub / 'sysctl').write_text(sysctl_body, encoding='utf-8')
    (stub / 'sysctl').chmod(0o755)
    (stub / 'ps').write_text('#!/bin/sh\n' + ps_script + '\n', encoding='utf-8')
    (stub / 'ps').chmod(0o755)
    (stub / 'log').write_text('#!/bin/sh\necho "stub windowserver exit log"\n', encoding='utf-8')
    (stub / 'log').chmod(0o755)

    script = root / 'erhai-state.sh'
    script.write_text(rewrite_script(stub, root, console), encoding='utf-8')
    env = {
        'PATH': '/usr/bin:/bin:/usr/sbin:/sbin',
        'LC_ALL': 'C',
        'STUB_MAX_PASSES': str(max_passes),
        'STUB_ROOT': str(root),
    }
    proc = subprocess.run(['/bin/sh', str(script), *args], env=env,
                          capture_output=True, text=True, timeout=15)
    return proc.returncode, proc.stderr, console.read_text(encoding='utf-8')


HEALTHY_PS = '''
cat <<'EOF'
  207 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
'''


class StateReporterTests(unittest.TestCase):
    def test_settles_after_single_boot_crash_when_desktop_is_healthy(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(
                root / 'users/tester/diag/mediaanalysisd-2026-12-13-01.ips',
                make_crash_ips('mediaanalysisd', exc_type='EXC_CRASH', signal='SIGABRT'),
                BOOT_TIME + 5,
            )
            # Duplicate crash for an already-reported app_name skips body decode and does not block settling.
            write_with_mtime(
                root / 'users/tester/diag/mediaanalysisd-2026-12-13-02.ips',
                json.dumps({'app_name': 'mediaanalysisd', 'bug_type': '309'}) + '\n{not-decoded\n',
                BOOT_TIME + 6,
            )
            rc, err, out = run_reporter(root, ['--watch'], HEALTHY_PS, max_passes=8)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('ERHAI-CRASH process=mediaanalysisd'), 1)
            self.assertIn('ERHAI-STATE settled', out)
            # Pass 1 reports crash (resets healthy_passes), passes 2 and 3 settle.
            self.assertEqual(len(re.findall(r'^ERHAI-STATE uptime_s=', out, re.M)), 3)

    def test_non_crash_ips_is_cached_and_not_reparsed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            jetsam = root / 'lib-diag/Retired/JetsamEvent-2026-12-13.ips'
            other = root / 'lib-diag/CustomMetric-2026-12-13.ips'
            # Put an invalid body after a non-309 header to verify body decoding is skipped too.
            write_with_mtime(
                jetsam,
                json.dumps({'bug_type': '298', 'timestamp': '2026-12-13 00:00:00.00 +0000'}) + '\n{not-decoded\n',
                BOOT_TIME + 5,
            )
            write_with_mtime(
                other,
                json.dumps({'event': 'metric', 'value': 1}) + '\n',
                BOOT_TIME + 5,
            )
            # On pass 2, replace both files with crash reports: if pass 1 cached them, neither is re-read.
            crash_payload = make_crash_ips('ShouldNotReparse')
            swap_ps = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    cat <<'CRASH' > "{jetsam}"
{crash_payload}CRASH
    cat <<'CRASH' > "{other}"
{crash_payload}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ['--watch', '--forever'], swap_ps, max_passes=3)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('ShouldNotReparse', out)

    def test_incomplete_crash_report_retried_when_finished(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            report = root / 'lib-diag/PendingApp-2026-12-13.ips'
            header_only = json.dumps({'app_name': 'PendingApp', 'bug_type': '309'}) + '\n{"procName":'
            write_with_mtime(report, header_only, BOOT_TIME + 5)
            full_report = make_crash_ips('PendingApp')
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    cat <<'CRASH' > "{report}"
{full_report}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ['--watch', '--forever'], ps_script, max_passes=3)
            self.assertEqual(rc, 0, err)
            self.assertEqual(out.count('ERHAI-CRASH process=PendingApp'), 1)

    def test_static_malformed_ips_stops_retrying_after_unchanged_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            broken = root / 'lib-diag/Corrupt-2026-12-13.ips'
            write_with_mtime(broken, 'not json at all\n', BOOT_TIME + 5)
            crash_payload = make_crash_ips('CorruptAfterGiveUp')
            # Pass 1: incomplete (record stamp). Pass 2: unchanged stamp -> mark read.
            # Pass 3: overwrite with crash -> must NOT be re-opened.
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 3 ]; then
    cat <<'CRASH' > "{broken}"
{crash_payload}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ['--watch', '--forever'], ps_script, max_passes=4)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('CorruptAfterGiveUp', out)

    def test_pre_boot_reports_ignored_and_do_not_suppress_current_boot(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old_ws = root / 'lib-diag/Retired/WindowServer-old.ips'
            new_ws = root / 'lib-diag/WindowServer-new.ips'
            write_with_mtime(old_ws, make_crash_ips('WindowServer', signal='SIGABRT'), BOOT_TIME - 3600)
            write_with_mtime(new_ws, make_crash_ips('WindowServer', signal='SIGBUS'), BOOT_TIME + 10)
            rc, err, out = run_reporter(root, [], HEALTHY_PS, max_passes=1)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('signal=SIGABRT', out)
            self.assertIn('ERHAI-CRASH process=WindowServer', out)
            self.assertIn('signal=SIGBUS', out)

    def test_pre_boot_only_reports_still_settle_in_two_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(
                root / 'lib-diag/Retired/WindowServer-old.ips',
                make_crash_ips('WindowServer'),
                BOOT_TIME - 600,
            )
            write_with_mtime(
                root / 'lib-diag/Retired/JetsamEvent-old.ips',
                make_jetsam_ips(),
                BOOT_TIME - 600,
            )
            rc, err, out = run_reporter(root, ['--watch'], HEALTHY_PS, max_passes=6)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('ERHAI-CRASH', out)
            self.assertIn('ERHAI-STATE settled', out)
            self.assertEqual(len(re.findall(r'^ERHAI-STATE uptime_s=', out, re.M)), 2)

    def test_does_not_settle_while_windowserver_keeps_exiting_past_three(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Passes 1..5: WindowServer PID changes every pass (4 exits, past the log cap of 3).
            # Passes 6..7: WindowServer PID stays stable -> settles on pass 7.
            ps_script = '''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
ws_pid=$((200 + n))
if [ "$n" -ge 5 ]; then ws_pid=205; fi
cat <<EOF
  $ws_pid /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
'''
            rc, err, out = run_reporter(root, ['--watch'], ps_script, max_passes=10)
            self.assertEqual(rc, 0, err)
            self.assertIn('ERHAI-STATE settled', out)
            # Only the first 3 WindowServer exits invoke log show.
            self.assertEqual(out.count('ERHAI-WS-EXIT'), 3)
            # Passes: 1 (healthy=1), 2..5 (exits, healthy=0), 6 (healthy=1), 7 (healthy=2 -> settle).
            self.assertEqual(len(re.findall(r'^ERHAI-STATE uptime_s=', out, re.M)), 7)

    def test_windowserver_continuous_exit_loop_never_settles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ps_script = '''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
ws_pid=$((200 + n))
cat <<EOF
  $ws_pid /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
'''
            rc, err, out = run_reporter(root, ['--watch'], ps_script, max_passes=7)
            self.assertEqual(rc, 0, err)
            self.assertNotIn('ERHAI-STATE settled', out)
            self.assertEqual(out.count('ERHAI-WS-EXIT'), 3)

    def test_in_progress_report_blocks_premature_settle_and_removed_file_clears(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pending = root / 'lib-diag/MidWrite.ips'
            retired = root / 'lib-diag/Retired/MidWrite.ips'
            partial = json.dumps({'app_name': 'MidWrite', 'bug_type': '309'}) + '\n{"procName":'
            full = make_crash_ips('MidWrite')
            # Pass 1: healthy=1. Pass 2: partial file appears (must NOT settle on pass 2!).
            # Pass 3: OSAnalytics moves completed file to Retired/ -> parsed on pass 3, stale
            # incomplete entry cleared, then passes 4 and 5 settle cleanly.
            ps_script = f'''
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    printf '%s' '{partial}' > "{pending}"
elif [ "$n" -eq 3 ]; then
    rm -f "{pending}"
    mkdir -p "{retired.parent}"
    cat <<'CRASH' > "{retired}"
{full}CRASH
fi
{HEALTHY_PS}
'''
            rc, err, out = run_reporter(root, ['--watch'], ps_script, max_passes=8)
            self.assertEqual(rc, 0, err)
            self.assertIn('ERHAI-CRASH process=MidWrite', out)
            self.assertIn('ERHAI-STATE settled', out)
            self.assertEqual(len(re.findall(r'^ERHAI-STATE uptime_s=', out, re.M)), 5)

    def test_single_object_json_crash_and_forever_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            single_obj = {
                'procName': 'LegacyApp',
                'faultingThread': 0,
                'exception': {'type': 'EXC_CRASH', 'signal': 'SIGABRT', 'codes': '0'},
                'termination': {'namespace': 'SIGNAL', 'code': 6, 'indicator': 'Abort'},
                'threads': [{'triggered': True, 'frames': [{'imageIndex': 0, 'imageOffset': 8, 'symbol': 'abort', 'symbolLocation': 0}]}],
                'usedImages': [{'name': 'LegacyApp'}],
            }
            write_with_mtime(
                root / 'lib-diag/LegacyApp.ips',
                json.dumps(single_obj, indent=2) + '\n',
                BOOT_TIME + 5,
            )
            rc, err, out = run_reporter(
                root, ['--watch'], HEALTHY_PS,
                bootargs='erhai-watch-forever=1', max_passes=4,
            )
            self.assertEqual(rc, 0, err)
            self.assertIn('ERHAI-CRASH process=LegacyApp', out)
            self.assertNotIn('ERHAI-STATE settled', out)
            self.assertEqual(len(re.findall(r'^ERHAI-STATE uptime_s=', out, re.M)), 4)


if __name__ == '__main__':
    unittest.main()
