#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the event-driven CoreAudio volume persistence LaunchAgent."""
from pathlib import Path
import plistlib
import unittest

DIR = Path(__file__).resolve().parents[1]


class AudioPersistPlistTest(unittest.TestCase):
    def test_launch_agent_plist(self):
        plist = plistlib.loads((DIR / 'org.erhai.audio-persist.plist').read_bytes())
        self.assertEqual(plist['Label'], 'org.erhai.audio-persist')
        self.assertEqual(plist['ProgramArguments'], ['/usr/local/libexec/erhai-audio-persist'])
        self.assertEqual(plist['LimitLoadToSessionType'], 'Aqua')
        self.assertTrue(plist['RunAtLoad'])
        self.assertEqual(plist['KeepAlive'], {'SuccessfulExit': False})
        self.assertEqual(plist['ProcessType'], 'Background')
        self.assertNotIn('StartInterval', plist)

    def test_daemon_is_event_driven(self):
        src = (DIR / 'erhai-audio-persist.m').read_text()
        self.assertIn('AudioObjectAddPropertyListenerBlock', src)
        self.assertIn('kAudioHardwarePropertyServiceRestarted', src)
        self.assertNotIn('osascript', src)
        self.assertNotIn('sleep(', src)


if __name__ == '__main__':
    unittest.main()
