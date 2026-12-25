"""Check the remote smoke scripts without connecting to a Rex host."""
import subprocess
import unittest
from unittest.mock import Mock

from smoke_rex import quit_game


class SmokeTests(unittest.TestCase):
    def test_quit_does_not_send_release_to_closed_pane(self):
        rex = Mock()
        quit_game(rex, "session", "game")
        rex.assert_called_once_with("send-key", "-s", "session", "-b", "game",
                                    "--action", "press", "ctrl+q")

    def test_quit_reports_failed_press(self):
        rex = Mock(side_effect=subprocess.CalledProcessError(3, "rex"))
        with self.assertRaises(subprocess.CalledProcessError):
            quit_game(rex, "session", "game")
