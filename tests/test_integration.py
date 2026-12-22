"""Run from the repository root after make, using Python 3 on Linux."""
import io
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import time
import unittest
from unittest.mock import patch


class Integration(unittest.TestCase):
    def test_disconnect(self):
        # Only redirect device paths. A FIFO writer closing produces POLLHUP.
        source = Path("src/main.c").read_text()
        source = source.replace('"/sys/class/backlight"', '"."').replace('"/dev/input"', '"."')
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp, "trial")
            subprocess.run(["gcc", "-std=c11", "-D_GNU_SOURCE", "-Iinclude",
                            "-Isrc", "-x", "c", "-", "src/state.c", "-o", binary],
                           input=source, text=True, check=True)
            panel = Path(tmp, "panel")
            panel.mkdir()
            (panel / "max_brightness").write_text("255")
            level = panel / "brightness"
            level.touch()
            fifo = Path(tmp, "event0")
            os.mkfifo(fifo)
            with open(fifo, "r+b", buffering=0) as writer, subprocess.Popen(
                [binary, "-l", "panel", "-i", "event0", "-b", "255",
                 "-t", "10", "-d", "20", "-v"], cwd=tmp,
                stderr=subprocess.PIPE, text=True
            ) as proc:
                try:
                    deadline = time.monotonic() + 4
                    while time.monotonic() < deadline:
                        if level.read_text().startswith("51"):
                            break
                        time.sleep(.02)
                    self.assertTrue(level.read_text().startswith("51"))
                    writer.close()
                    log = proc.communicate(timeout=2)[1]
                    self.assertEqual(proc.returncode, 1, log)
                    self.assertIn("Brightness restored", log)
                    self.assertEqual(level.read_text(), "255")
                finally:
                    if proc.poll() is None:
                        proc.kill()

    def test_wake_errors(self):
        handler = runpy.run_path("scripts/http-wake.py")["WakeHandler"]
        for outcome, expected in [(FileNotFoundError(), 500),
                                  (subprocess.CompletedProcess([], 1, stderr=b"denied"), 500),
                                  (subprocess.CompletedProcess([], 1, stderr=b""), 503)]:
            with self.subTest(outcome=outcome), patch("subprocess.run") as run:
                if isinstance(outcome, Exception):
                    run.side_effect = outcome
                else:
                    run.return_value = outcome
                request = handler.__new__(handler)
                request.path = "/wake"
                request.requestline = "POST /wake HTTP/1.1"
                request.request_version = "HTTP/1.1"
                request.wfile = io.BytesIO()
                request.do_POST()
                self.assertTrue(request.wfile.getvalue().startswith(f"HTTP/1.0 {expected} ".encode()))
                self.assertNotIn(b"denied", request.wfile.getvalue())


if __name__ == "__main__":
    unittest.main()
