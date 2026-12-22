# touch-timeout
Lightweight touchscreen backlight manager for Raspberry Pi 7" displays. Automatically dims and powers off the display during inactivity, instantly restoring on touch. Optimized for minimal Linux distributions like HifiBerry OS.

**Version:** 0.8.2 | [CHANGELOG](CHANGELOG.md) | [ARCHITECTURE](doc/ARCHITECTURE.md)

## Quick Start

**From your Linux/WSL2 development machine:**

```bash
git clone https://github.com/ajmccaus/touch-timeout.git
cd touch-timeout
# Choose based on your OS:
make deploy-arm64 RPI=<IP_ADDRESS>  # 64-bit OS
make deploy-arm32 RPI=<IP_ADDRESS>  # 32-bit OS
```

This cross-compiles and deploys to your Raspberry Pi in one step. See [INSTALLATION.md](doc/INSTALLATION.md) for prerequisites and options.

**Or build directly on Raspberry Pi:**

```bash
git clone https://github.com/ajmccaus/touch-timeout.git
cd touch-timeout
make && sudo make install
```

---

## Features

- **Works out-of-box** - auto-detects devices, sensible defaults, no configuration required
- **Configurable via CLI** - all options available as command-line arguments
- **Power efficient** - zero CPU when idle (blocking ppoll())
- **External wake support** - HTTP endpoint or direct signal for audio/automation integration
- **Hardware-aware** - respects display max brightness, prevents flicker
- Systemd integration with graceful shutdown

## Default Behavior

| Event | Action |
|-------|--------|
| **Service start** | Full brightness (150), ready for touch |
| **Touch detected** | Restores full brightness, resets idle timer |
| **Idle 30s** | Dims to 10% brightness (minimum 10) |
| **Idle 5 min** | Powers off display (brightness = 0) |
| **SIGUSR1** | Wakes display (for external integration) |
| **Systemd stop** | Restores brightness, graceful shutdown |

## Configuration

**Defaults work for most setups.** To customize, use systemd override:

```bash
sudo systemctl edit touch-timeout
```

Add your options:

```ini
[Service]
ExecStart=/usr/bin/touch-timeout -b 200 -t 600
```

**CLI Options:**

| Option | Description | Default |
|--------|-------------|---------|
| `-b, --brightness=N` | Full brightness (15-255) | 150 |
| `-t, --timeout=N` | Off timeout in seconds (10-86400) | 300 |
| `-d, --dim-percent=N` | Dim at N% of timeout (1-100) | 10 |
| `-l, --backlight=NAME` | Backlight device | auto-detect |
| `-i, --input=NAME` | Input device | auto-detect |
| `-v, --verbose` | Verbose logging | |

**External Wake Integration:**

For containerized services or external systems to wake the display:

```bash
# Option 1: Loopback HTTP endpoint (containers need host networking)
sudo scripts/install-http-wake.sh
# Then integrate: curl -sS -X POST http://127.0.0.1:8765/wake

# Option 2: Direct signal (host processes only)
pkill -USR1 touch-timeout
```

A 200 response confirms signal delivery. Check the actual backlight to verify wake.
See [verification and HTTP errors](doc/INSTALLATION.md#verification) and
[shairport-sync integration](scripts/http-wake.py).

If the input device disconnects, the daemon attempts to restore brightness and
exits with failure. The supplied systemd unit retries after five seconds.

## Pre-merge version check

Pull requests that change the Makefile, daemon, systemd units, installer,
deployment script or HTTP helper must increase the numeric Makefile version.
Keep the README version and newest changelog entry in sync. Documentation
and test changes alone can keep the existing version. After integrating
the latest main branch, run `python3 scripts/check-version.py origin/main HEAD`
to check committed changes locally.

## Security and privacy checks

Use the GitHub noreply address from your email settings for both Git author
and committer. The PR workflow checks proposed commits individually, including
changes later reverted, plus the PR title and description. It reports categories
and commit IDs without printing matched values. Use documentation addresses
such as `192.0.2.1` for examples. Loopback and the Docker gateway are allowed.

With Git, Python 3 and Gitleaks 8.30.1 on PATH, run the checks before pushing:

```sh
python3 tests/test_privacy.py
git fetch origin main
python3 scripts/check-privacy.py FETCH_HEAD HEAD
```

Never post a detected value in a review. Revoke or rotate exposed credentials
immediately. A later deletion leaves the original commit accessible. CI runs
after a push, so it cannot prevent initial exposure.

For local protection, install Gitleaks 8.30.1 on PATH and copy
`scripts/pre-push` and `scripts/check-privacy.py` into your Git hooks directory
(normally `.git/hooks`). Make the hook executable on Linux. Preserve any
existing hook by chaining the checks. Refresh both copies after updates.
Fetch the remote main branch before pushing a new branch. The hook checks
new commits against the remote tip or, for new branches, against remote main.
Hooks are local to a checkout and do not transfer when cloning.

CI runs the C unit tests and Linux integration and signal tests on each PR.
Dependabot monitors pinned GitHub Actions weekly. A separate weekly check
flags a new Gitleaks release for review of its version and checksum.
Keep compiled executables out of Git and attach them to releases with SHA256SUMS.

## Performance

Optimized for 24/7 embedded operation: zero CPU when idle, ~360 KB memory, zero SD card writes, instant touch response.

## Scope & Non-Goals

This daemon manages **touchscreen timeout only**.

**Out of scope:**
- Keyboard/mouse input (use DPMS/xscreensaver)
- Multi-device input monitoring
- Adaptive brightness / ambient light sensing
- Audio activity monitoring (use SIGUSR1 integration instead)
- Web API / D-Bus interface

**Contributing:** Before proposing features, consider: Does this solve a real problem for touchscreen users? Can it be done with SIGUSR1 or existing configuration?

## About This Project

This project is a case study in AI-assisted development by someone learning software engineering. I used Claude as a "consultant" while learning the craft — and found that AI doesn't replace expertise, it accelerates acquiring it. Early versions were a working mess (v0.3) and an over-engineered refactor (v0.4) because I couldn't yet guide the AI or verify its output. Four weeks later, I'd learned enough to produce clean code (v0.7+). Traditional learning would have taken months.

See [PROJECT-HISTORY.md](doc/PROJECT-HISTORY.md) for the full journey.

**Support:**
- Bug reports welcomed with reproduction steps
- Feature requests considered but not guaranteed
- PRs: No guarantees on response time
