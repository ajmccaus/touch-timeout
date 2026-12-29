"""Check added lines and metadata without printing the matched content."""
import ipaddress
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def git(*args):
    return subprocess.check_output(["git", *args])


# GitHub's own addresses, with those of its bots: Dependabot signs off as support@github.com.
NOREPLY = re.compile(r"[\w+-]+(?:\[bot\])?@users\.noreply\.github\.com|(?:noreply|support)@github\.com", re.I)
EMAIL = re.compile(r"[\w.+-]+@[\w.-]+\.[a-z]{2,}", re.I)
NETWORKS = [ipaddress.ip_network(n) for n in
            ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16")]
RULES = {
    "local path": r"(?:[a-z]:[\\/]+users[\\/]+|/(?:home|users)/)[\w.-]+",
    "AI session": r"(?:claude\.ai/(?:code/session|chat/)|chatgpt\.com/(?:c|share)/|Claude-Session[:]\s*\S+)",
    "private key": r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----",
}


def inspect(data):
    text = data.decode("utf-8", errors="replace")
    issues = {name for name, regex in RULES.items() if re.search(regex, text, re.I)}
    if any(not NOREPLY.fullmatch(email) for email in EMAIL.findall(text)):
        issues.add("personal email")
    for match in re.findall(r"(?<![\d.])(?:\d{1,3}\.){3}\d{1,3}(?!\d)(?:/\d+)?", text):
        if match in {str(net) for net in NETWORKS}:
            continue
        match = match.split("/")[0]
        try:
            ip = ipaddress.IPv4Address(match)
        except ValueError:
            continue
        # The documented Docker bridge gateway is shared across installations.
        if match != "172.17.0.1" and any(ip in net for net in NETWORKS):
            issues.add("private IP")
    for match in re.findall(r"(?i)\b(?:f[cd][0-9a-f]{2}|fe[89ab][0-9a-f]):[0-9a-f:]+", text):
        try:
            ipaddress.IPv6Address(match)
        except ValueError:
            continue
        issues.add("private IP")
    # Isolate scanner defaults from repository config and suppress raw diagnostics.
    with tempfile.TemporaryDirectory() as tmp:
        result = subprocess.run(["gitleaks", "stdin", "--redact", "--ignore-gitleaks-allow",
                                 "--exit-code", "42"], cwd=tmp, input=data, capture_output=True)
    if result.returncode == 42:
        issues.add("Gitleaks finding")
    elif result.returncode:
        sys.exit("Gitleaks execution failed")
    return issues


def check_commit(sha):
    author, committer, message = git("show", "-s", "--format=%ae%x00%ce%x00%B", sha).split(b"\0", 2)
    issues = set()
    if not all(NOREPLY.fullmatch(e.decode(errors="replace")) for e in (author, committer)):
        issues.add("identity")
    # Compare merges to their first parent to cover conflict resolutions.
    parents = git("rev-list", "--parents", "-1", sha).split()[1:]
    args = [parents[0].decode(), sha] if parents else ["--root", sha]
    diff = git("diff-tree", "-r", "--no-commit-id", "--no-renames", "--no-ext-diff",
               "--no-textconv", "--text", "-U0", *args)
    additions = [line[1:] for line in diff.split(b"\n") if line.startswith(b"+")]
    if any(line.startswith((b"\x7fELF", b"MZ", b"!<arch>\n", b"\xcf\xfa\xed\xfe"))
           for line in additions):
        issues.add("compiled binary")
    return issues | inspect(b"\n".join([message, *additions]))


def main():
    base, head = sys.argv[1:3]
    failures = {}
    if len(sys.argv) == 4:
        pr = json.loads(Path(sys.argv[3]).read_bytes())["pull_request"]
        failures["PR text"] = inspect((pr["title"] + "\n" + (pr["body"] or "")).encode())
    for sha in git("rev-list", f"{base}..{head}").decode().splitlines():
        failures[sha[:12]] = check_commit(sha)
    for label, issues in failures.items():
        if issues:
            print(label, ", ".join(sorted(issues)))
    return int(any(failures.values()))


if __name__ == "__main__":
    sys.exit(main())
