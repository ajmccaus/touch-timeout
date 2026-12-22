"""Check the pre-push hook and the CI entry points."""
from pathlib import Path
import subprocess
import tempfile
import unittest
import os
import shutil


class Safeguards(unittest.TestCase):
    def test_workflows(self):
        workflows = Path(".github/workflows")
        for name, commands in {
            "regression": ("make test", "python3 tests/test_integration.py",
                           "python3 tests/test_signals.py", "python3 tests/test_safeguards.py"),
            "scanner-update": ("schedule:", "gitleaks/gitleaks", "releases/latest"),
        }.items():
            workflow = workflows / (name + ".yml")
            self.assertTrue(workflow.exists(), name)
            for command in commands:
                self.assertIn(command, workflow.read_text())
        self.assertIn("github-actions", Path(".github/dependabot.yml").read_text())
        for workflow in workflows.glob("*.yml"):
            self.assertNotIn("actions/checkout@v", workflow.read_text())

    def test_push(self):
        hook = Path("scripts/pre-push").resolve()
        self.assertTrue(hook.exists(), "missing local hook")
        with tempfile.TemporaryDirectory() as tmp:
            env = os.environ.copy()
            for role in ("AUTHOR", "COMMITTER"):
                env[f"GIT_{role}_NAME"] = "Test"
                env[f"GIT_{role}_EMAIL"] = "123+test@users.noreply.github.com"

            def git(*args):
                return subprocess.check_output(["git", *args], cwd=tmp, env=env).decode().strip()

            git("init", "-q")
            folder = Path(tmp, ".git/hooks")
            shutil.copy(hook, folder / "pre-push")
            shutil.copy("scripts/check-privacy.py", folder)
            git("commit", "-qm", "base", "--allow-empty")
            base = git("rev-parse", "HEAD")
            git("update-ref", "refs/remotes/origin/main", base)

            def push(remote):
                line = f"refs/heads/test {git('rev-parse', 'HEAD')} refs/heads/test {remote}\n"
                return subprocess.run(["sh", ".git/hooks/pre-push", "origin", "unused"],
                                      cwd=tmp, input=line.encode(), capture_output=True)

            git("commit", "-qm", "safe", "--allow-empty")
            result = push("0" * 40)
            self.assertEqual(result.returncode, 0, result.stderr)
            git("commit", "-qm", "private " + "192." + "168.23.42", "--allow-empty")
            for remote in (base, "0" * 40):
                result = push(remote)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"private IP", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
