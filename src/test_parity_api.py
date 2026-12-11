#!/usr/bin/env python3
"""Exercise the shared Shell API with a fake daemon and isolated config."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ParityApi(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.mod = self.base / 'mod'
        self.data = self.base / 'data'
        (self.mod / 'webroot').mkdir(parents=True)
        (self.data / 'run').mkdir(parents=True)
        shutil.copy(ROOT / 'api.sh', self.mod / 'api.sh')
        shutil.copy(ROOT / 'webroot/api.sh', self.mod / 'webroot/api.sh')
        shutil.copy(ROOT / 'socfreq.conf', self.data / 'socfreq.conf')
        shutil.copy(ROOT / 'app_categories.conf', self.data / 'app_categories.conf')
        (self.data / 'dsleep.conf').write_text('enable=0\n')
        (self.mod / 'socfreqd').write_text('''#!/bin/sh
D=$SOCFREQ_DATA_DIR
case "$1" in
  export) echo alive=$([ -f "$D/alive" ] && echo 1 || echo 0); echo paused=0 ;;
  stop) echo stop >> "$D/calls"; rm -f "$D/alive" ;;
  restart) echo restart >> "$D/calls"; [ ! -f "$D/restart_fail" ] || exit 4
           [ ! -f "$D/no_start" ] || exit 0; touch "$D/alive" ;;
  *) exit 9 ;;
esac
''')
        (self.mod / 'socfreqd').chmod(0o755)

    def api(self, *args):
        return subprocess.run(['sh', str(self.mod / 'webroot/api.sh'), *args],
                              env=dict(os.environ, SOCFREQ_DATA_DIR=str(self.data)),
                              capture_output=True, text=True, timeout=18)

    def test_pause_stops_daemon(self):
        (self.data / 'alive').touch()
        self.assertEqual(self.api('pause').returncode, 0)
        self.assertTrue((self.data / 'pause').exists())
        self.assertFalse((self.data / 'alive').exists())
        self.assertEqual((self.data / 'calls').read_text(), 'stop\n')

    def test_restart_reports_core_failure(self):
        (self.data / 'restart_fail').touch()
        result = self.api('restart')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('E/START', result.stderr)

    def test_restart_does_not_claim_success_without_running_core(self):
        (self.data / 'no_start').touch()
        result = self.api('restart')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('E/START', result.stderr)

    def test_restart_does_not_undo_user_pause(self):
        (self.data / 'pause').touch()
        self.assertNotEqual(self.api('restart').returncode, 0)
        self.assertTrue((self.data / 'pause').exists())
        self.assertFalse((self.data / 'calls').exists())
        self.assertEqual(self.api('resume').returncode, 0)
        self.assertFalse((self.data / 'pause').exists())
        self.assertTrue((self.data / 'alive').exists())

    def test_manager_disable_and_safe_mode_are_not_bypassed(self):
        for dirname, name in ((self.mod, 'disable'), (self.mod, 'remove'),
                              (self.data, 'safemode')):
            with self.subTest(name=name):
                flag = dirname / name
                flag.touch()
                self.assertNotEqual(self.api('resume').returncode, 0)
                self.assertFalse((self.data / 'calls').exists())
                flag.unlink()

    def test_status_does_not_show_stale_pid_or_state(self):
        (self.data / 'run/status').write_text('state=normal\npid=4242\nfg=com.example.app\n')
        output = dict(line.split('=', 1) for line in self.api('status').stdout.splitlines())
        self.assertEqual(output['alive'], '0')
        self.assertEqual(output['state'], 'unknown')
        self.assertEqual(output['pid'], '')

    def test_factory_configuration_can_be_exported_and_reimported(self):
        exported = self.api('conf_export')
        self.assertEqual(exported.returncode, 0, exported.stderr)
        self.assertNotIn('gov_locked=', exported.stdout)
        self.assertNotIn('LIMITER_MARGIN=\n', exported.stdout)
        self.assertIn('SCREEN_STATE_PATH=\n', exported.stdout)
        self.assertIn('CAMERA_HOLD_PKGS=\n', exported.stdout)
        self.assertIn('CPU_PCT_BIG=', exported.stdout)
        result = self.api('conf_import_many', *exported.stdout.splitlines())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.api('conf_export').stdout, exported.stdout)

    def test_export_preserves_camera_packages(self):
        custom = 'CAMERA_HOLD_PKGS=com.example.camera,com.example.video'
        self.assertEqual(self.api('conf_set_many', custom).returncode, 0)
        self.assertIn(custom + '\n', self.api('conf_export').stdout)
        self.assertNotEqual(self.api('conf_set_many', 'CAMERA_HOLD_PKGS=com.example.camera,').returncode, 0)
        self.assertIn(custom + '\n', self.api('conf_export').stdout)

    def test_application_scene_is_shared_and_overrides_are_removed(self):
        pkg = 'com.example.local'
        (self.data / 'games.txt').write_text(pkg + '\n')
        (self.data / 'app_modes.conf').write_text(pkg + '=70\n')
        for scene in ('video', 'social', 'reading'):
            self.assertEqual(self.api('app_scene_set', scene, pkg).returncode, 0)
            categories = self.api('cat_get').stdout.splitlines()
            self.assertEqual([x for x in categories if x.endswith('=' + pkg)], [scene + '=' + pkg])
            self.assertNotIn(pkg, (self.data / 'games.txt').read_text())
            self.assertNotIn(pkg, self.api('modes_list').stdout)
        self.assertEqual(self.api('app_scene_set', 'game', pkg).returncode, 0)
        self.assertEqual((self.data / 'games.txt').read_text().split(), [pkg])
        self.assertNotIn(pkg, self.api('cat_get').stdout)
        self.assertEqual(self.api('app_scene_set', 'none', pkg).returncode, 0)
        self.assertNotIn(pkg, (self.data / 'games.txt').read_text())

    def test_batch_validates_all_packages_before_writing(self):
        games = self.data / 'games.txt'
        games.write_text('com.example.previous\n')
        self.assertNotEqual(self.api('app_scene_set', 'game', 'com.example.good', 'invalid').returncode, 0)
        self.assertEqual(games.read_text(), 'com.example.previous\n')
        self.assertFalse((self.data / '.api-write.lock').exists())
        self.assertEqual(self.api('app_scene_set', 'game', 'com.example.good', 'com.example.other').returncode, 0)
        self.assertEqual(set(games.read_text().split()), {'com.example.previous', 'com.example.good', 'com.example.other'})

    def test_config_readback_is_available_without_ui_metadata(self):
        result = self.api('conf_sync')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('CPU_PCT_BIG=', result.stdout)


if __name__ == '__main__':
    unittest.main()
