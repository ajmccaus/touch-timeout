"""Exercise the public-data checks in a disposable repository."""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CHECK = ROOT / "scripts/check-privacy.py"


class Privacy(unittest.TestCase):
    def test_workflow(self):
        workflow = ROOT / ".github/workflows/privacy.yml"
        self.assertTrue(workflow.exists(), "missing PR privacy workflow")
        for item in ("pull_request:", "contents: read", "persist-credentials: false",
                     "sha256sum", "scripts/check-privacy.py", "fetch-depth: 0"):
            self.assertIn(item, workflow.read_text())

    def test_history(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            env = os.environ.copy()
            for role in ("AUTHOR", "COMMITTER"):
                env[f"GIT_{role}_NAME"] = "Test"
                env[f"GIT_{role}_EMAIL"] = "123+test@users.noreply.github.com"

            def git(*args):
                return subprocess.check_output(["git", *args], cwd=root, env=env)

            def check(base):
                return subprocess.run([sys.executable, CHECK, base, "HEAD"], cwd=root,
                                      capture_output=True, text=True, env=env)

            git("init", "-q")
            git("commit", "-qm", "base", "--allow-empty")
            file = root / "example"
            file.write_text("localhost 127.0.0.1, documentation 192.0.2.1")
            git("add", ".")
            git("commit", "-qm", "safe")
            clean = check("HEAD^")
            self.assertEqual(clean.returncode, 0, clean.stderr)
            # Dependabot's own address and sign-off are public; they are nobody's personal email.
            person = env["GIT_AUTHOR_EMAIL"]
            env["GIT_AUTHOR_EMAIL"] = "49699333+dependabot[bot]@users.noreply.github.com"
            git("commit", "-qm", "Bump\n\nSigned-off-by: dependabot[bot] <support@github.com>", "--allow-empty")
            bot = check("HEAD^")
            self.assertEqual(bot.returncode, 0, bot.stdout + bot.stderr)
            env["GIT_AUTHOR_EMAIL"] = person
            git("commit", "-qm", "Bump\n\nSigned-off-by: dependabot[bot] <support" + "@github.com.example.org>", "--allow-empty")
            self.assertIn("personal email", check("HEAD^").stdout)
            event = root / "event.json"
            host = "fd12" + ":3456::1"
            event.write_text(json.dumps({"pull_request": {"title": "Review", "body": host}}))
            metadata = subprocess.run([sys.executable, CHECK, "HEAD", "HEAD", event],
                                      cwd=root, capture_output=True, text=True)
            self.assertEqual(metadata.returncode, 1)
            self.assertIn("PR text private IP", metadata.stdout)
            self.assertNotIn(host, metadata.stdout)
            base = git("rev-parse", "HEAD").decode().strip()
            address = "192." + "168.23.42"
            private = "person" + "@example.org"
            token = "gh" + "p_" + "Ab12Cd34Ef56" * 3
            file.write_text(address + "\n" + token + "\n" + "/ho" + "me/user/file\n"
                            + "-----BEGIN " + "PRIVATE KEY-----\n")
            (root / "trial").write_bytes(b"\x7fELF\x00")
            git("add", ".")
            env["GIT_AUTHOR_EMAIL"] = private
            git("commit", "-qm", "https://claude" + ".ai/code/session_example")
            git("rm", "-q", "trial", "example")
            git("commit", "-qm", "remove files")
            result = check(base)
            self.assertEqual(result.returncode, 1)
            output = result.stdout + result.stderr
            for reason in ("identity", "private IP", "local path", "AI session",
                           "compiled binary", "private key", "Gitleaks"):
                self.assertIn(reason, output)
            for value in (private, address, token):
                self.assertNotIn(value, output)


if __name__ == "__main__":
    unittest.main()
