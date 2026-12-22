"""Compare two Git trees without executing their Makefiles."""
import re
import subprocess
import sys


def git(*args):
    return subprocess.check_output(["git", *args]).decode("utf-8")


def version(ref):
    source = git("show", f"{ref}:Makefile")
    parts = []
    for key in ("MAJOR", "MINOR", "PATCH"):
        values = re.findall(rf"^VERSION_{key} *= *(0|[1-9][0-9]*) *$", source, re.M)
        if len(values) != 1:
            sys.exit(f"Expected one numeric VERSION_{key} in {ref}")
        parts.append(int(values[0]))
    return tuple(parts)


base, head = sys.argv[1:]
old, new = version(base), version(head)
paths = git("diff", "--no-renames", "--name-only", "-z", base, head).split("\0")
shipped = any(p.startswith(("src/", "systemd/", "scripts/install", "scripts/http-wake",
                            "scripts/deploy")) or p == "Makefile" for p in paths)
if new < old or (shipped and new == old):
    sys.exit(f"Version must increase for shipped changes: {old} -> {new}")
label = ".".join(map(str, new))
if f"**Version:** {label} |" not in git("show", f"{head}:README.md"):
    sys.exit(f"README.md must show {label}")
entries = re.findall(r"^## \[([0-9]+\.[0-9]+\.[0-9]+)\]", git("show", f"{head}:CHANGELOG.md"), re.M)
if not entries or entries[0] != label:
    sys.exit(f"First version in CHANGELOG.md must be {label}")
print(f"Verified {label}")
