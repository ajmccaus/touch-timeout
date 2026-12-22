"""Linux process tests. Run from the repository root after make."""
import os
from pathlib import Path
import signal
import struct
import subprocess
import tempfile
import time
import unittest


class SignalTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.binary = Path(tmp.name, "trial")
        source = Path("src/main.c").read_text()
        source = source.replace('"/sys/class/backlight"', '"."').replace('"/dev/input"', '"."')
        # Inject signals exactly before entering the indefinite OFF wait.
        source += r"""
#include <sys/signalfd.h>
int __real_ppoll(struct pollfd *, nfds_t, const struct timespec *, const sigset_t *);
int __wrap_ppoll(struct pollfd *fds, nfds_t n, const struct timespec *t,
                 const sigset_t *mask) {
    static int injected;
    if (!t && !injected && getenv("INJECT_WAKE")) {
        injected = 1;
        raise(SIGUSR1);
    }
    return __real_ppoll(fds, n, t, mask);
}
int __real_signalfd(int, const sigset_t *, int);
int __wrap_signalfd(int fd, const sigset_t *mask, int flags) {
    if (getenv("FAIL_SETUP")) { errno = EMFILE; return -1; }
    int result = __real_signalfd(fd, mask, flags);
    if (getenv("INVALID_FD") && result >= 0) close(result);
    return result;
}
"""
        subprocess.run(["gcc", "-std=c11", "-D_GNU_SOURCE", "-Iinclude", "-Isrc",
                        "-Wl,--wrap=ppoll,--wrap=signalfd", "-x", "c", "-", "src/state.c",
                        "-o", cls.binary], input=source, text=True, check=True)

    def start(self, **env):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        panel = root / "panel"
        panel.mkdir()
        (panel / "max_brightness").write_text("255")
        self.level = panel / "brightness"
        self.level.touch()
        os.mkfifo(root / "event0")
        self.writer = self.enterContext(open(root / "event0", "r+b", buffering=0))
        self.proc = subprocess.Popen(
            [self.binary, "-l", "panel", "-i", "event0", "-b", "200",
             "-t", "10", "-d", "20", "-v"], cwd=root, env=dict(os.environ, **env),
            stderr=subprocess.PIPE, text=True)
        self.addCleanup(self.proc.communicate)
        self.addCleanup(self.proc.kill)

    def wait_level(self, value, seconds=1):
        # A short sysfs write leaves trailing bytes in a regular test file.
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if self.level.read_text().startswith(value):
                return
            time.sleep(.01)
        self.fail(f"Expected {value}, saw {self.level.read_text()}")

    def test_descriptor_and_inherited_mask(self):
        signals = {signal.SIGUSR1, signal.SIGTERM, signal.SIGINT}
        old = signal.pthread_sigmask(signal.SIG_BLOCK, signals)
        try:
            self.start()
        finally:
            signal.pthread_sigmask(signal.SIG_SETMASK, old)
        self.wait_level("200")
        info = Path(f"/proc/{self.proc.pid}/fdinfo")
        masks = [int(line.split()[1], 16) for f in info.iterdir()
                 for line in f.read_text().splitlines() if line.startswith("sigmask:")]
        self.assertEqual(masks, [sum(1 << (s - 1) for s in signals)])
        self.wait_level("40", 4)
        self.proc.send_signal(signal.SIGUSR1)
        self.wait_level("200")
        self.proc.terminate()
        self.assertEqual(self.proc.wait(timeout=2), 0)

    def test_setup_failure_before_write(self):
        self.start(FAIL_SETUP="1")
        log = self.proc.communicate(timeout=2)[1]
        self.assertEqual(self.proc.returncode, 1)
        self.assertIn("signalfd", log)
        self.assertEqual(self.level.read_text(), "")

    def test_invalid_descriptor(self):
        self.start(INVALID_FD="1")
        log = self.proc.communicate(timeout=2)[1]
        self.assertEqual(self.proc.returncode, 1)
        self.assertIn("Brightness restored", log)

    def test_between_waits(self):
        self.start(INJECT_WAKE="1")
        self.wait_level("40", 4)
        self.wait_level("200", 10)
        self.proc.terminate()
        self.assertIn("SIGUSR1", self.proc.communicate(timeout=2)[1])

    def test_simultaneous_input_and_wake(self):
        self.start()
        self.wait_level("40", 4)
        self.proc.send_signal(signal.SIGSTOP)
        os.waitpid(self.proc.pid, os.WUNTRACED)
        self.writer.write(struct.pack("@llHHi", 0, 0, 1, 330, 1))
        for _ in range(10):
            self.proc.send_signal(signal.SIGUSR1)
        self.proc.send_signal(signal.SIGCONT)
        self.wait_level("200")
        time.sleep(1.2)
        self.proc.send_signal(signal.SIGUSR1)
        time.sleep(1.2)
        self.assertEqual(self.level.read_text(), "200")
        self.wait_level("40", 2)

    def test_shutdown_wins_from_off(self):
        for sig in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(sig=sig):
                self.start()
                self.wait_level("0", 12)
                self.proc.send_signal(signal.SIGSTOP)
                os.waitpid(self.proc.pid, os.WUNTRACED)
                self.proc.send_signal(signal.SIGUSR1)
                self.proc.send_signal(sig)
                self.proc.send_signal(signal.SIGCONT)
                log = self.proc.communicate(timeout=2)[1]
                self.assertEqual(self.proc.returncode, 0)
                self.assertNotIn("SIGUSR1 -> FULL", log)
                self.assertEqual(self.level.read_text(), "200")


if __name__ == "__main__":
    unittest.main()
