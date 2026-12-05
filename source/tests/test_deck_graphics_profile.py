from pathlib import Path
import sys
import tempfile
import unittest

from paths import ROOT

sys.path.insert(0, str(ROOT / 'packaging/steamdeck'))
from launcher import graphics_config


class DeckGraphicsProfileTests(unittest.TestCase):
    def test_fresh_profiles_have_independent_presentation_settings(self):
        with tempfile.TemporaryDirectory() as folder:
            user = Path(folder)
            default = graphics_config(user, False)
            sports = graphics_config(user, True)
            self.assertEqual(default.name, 'graphics.ini')
            self.assertIn(b'vsync=1\n', default.read_bytes())
            self.assertIn(b'vsync=0\n', sports.read_bytes())
            self.assertIn(b'output_res=1280x720\n', sports.read_bytes())

    def test_upgrade_keeps_custom_settings_and_runs_only_once(self):
        with tempfile.TemporaryDirectory() as folder:
            user = Path(folder)
            old = user / 'graphics-oled-sports.ini'
            settings = b'# custom\r\nvsync=1\r\nframes_queued=2\r\noutput_res=1920x1080\r\n'
            old.write_bytes(settings)
            sports = graphics_config(user, True)
            self.assertEqual(sports.read_bytes(), settings.replace(b'vsync=1', b'vsync=0'))
            self.assertEqual(old.read_bytes(), settings)
            self.assertFalse((user / 'graphics.ini').exists())
            sports.write_bytes(b'vsync=1\n')
            self.assertEqual(graphics_config(user, True).read_bytes(), b'vsync=1\n')

    def test_upgrade_sets_vsync_when_missing(self):
        with tempfile.TemporaryDirectory() as folder:
            user = Path(folder)
            (user / 'graphics-oled-sports.ini').write_bytes(b'frames_queued=2')
            self.assertEqual(graphics_config(user, True).read_bytes(), b'frames_queued=2\nvsync=0\n')


if __name__ == '__main__':
    unittest.main()
