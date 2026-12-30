"""Check the CI entry points."""
from pathlib import Path
import unittest


class Safeguards(unittest.TestCase):
    def test_workflows(self):
        workflows = Path(".github/workflows")
        for name, commands in {
            "regression": ("make test", "python3 tests/test_integration.py",
                           "python3 tests/test_signals.py", "python3 tests/test_safeguards.py"),
        }.items():
            workflow = workflows / (name + ".yml")
            self.assertTrue(workflow.exists(), name)
            for command in commands:
                self.assertIn(command, workflow.read_text())
        self.assertIn("github-actions", Path(".github/dependabot.yml").read_text())
        for workflow in workflows.glob("*.yml"):
            self.assertNotIn("actions/checkout@v", workflow.read_text())


if __name__ == "__main__":
    unittest.main()
