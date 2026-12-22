# Touch-Timeout Architecture

Current implementation state. This document is descriptive (how it DOES work).

## Functional Requirements
1. Set initial brightness on startup
2. Dim screen after configurable inactivity timeout
3. Turn screen off after further inactivity timeout  
4. Wake and restore brightness on touch event
5. Wake on external signal (IPC from other programs)
6. Restore brightness on graceful shutdown
7. Integrate with systemd
8. Support verbose mode for development/debugging

## Other Requirements
- Zero CPU when idle (blocking I/O only, no polling)
- No SD card writes during normal operation (log to stderr/journal only)
- Work with sensible defaults, no config file required
- Minimal memory footprint, no steady-state dynamic allocation

## Module Structure

Simplified 2-module architecture. See source file headers for detailed architectural context:

```
src/
├── main.c          # CLI, device I/O, event loop (see file header for design constraints)
└── state.c/h       # Pure state machine (see headers for usage patterns, state transitions)
```

**For implementation details**, refer to:
- [src/main.c](../src/main.c) - I/O layer, event loop design, device integration
- [src/state.c](../src/state.c) - Pure state machine implementation
- [src/state.h](../src/state.h) - State machine API and usage patterns

## Block Diagram

```
                              main.c
    ┌────────────────────────────────────────────────────────────┐
    │                                                            │
    │  ┌──────────────┐  ┌──────────────┐  ┌─────────────────┐  │
    │  │ CLI Parsing  │  │  Device I/O  │  │   Event Loop    │  │
    │  │              │  │              │  │                 │  │
    │  │ parse_args() │  │ find_*()     │  │ ppoll()         │  │
    │  │              │  │              │  │ ├─ signalfd     │  │
    │  │ usage()      │  │ open_*()     │  │ ├─ POLLIN: touch│  │
    │  │              │  │ set_bright() │  │ └─ timeout: dim │  │
    │  └──────────────┘  └──────────────┘  └─────────────────┘  │
    │                                               │            │
    │                                               │ state_*()  │
    │                                               ▼            │
    └───────────────────────────────────────────────────────────┘
                                    │
                                    ▼
    ┌────────────────────────────────────────────────────────────┐
    │                        state.c/h                           │
    │                                                            │
    │  Pure Moore State Machine - No I/O, No Time Calls          │
    │                                                            │
    │  ┌─────────┐      ┌───────────┐      ┌──────────┐         │
    │  │  FULL   │─────▶│  DIMMED   │─────▶│   OFF    │         │
    │  │ (bright)│      │   (dim)   │      │   (0)    │         │
    │  └─────────┘      └───────────┘      └──────────┘         │
    │       ▲                 │                  │               │
    │       └─────────────────┴──────────────────┘               │
    │                    touch event                             │
    └────────────────────────────────────────────────────────────┘
```

## Module Interfaces

**state.h** - Pure state machine (caller provides time in seconds):
- `state_init()` - Initialize with brightness and timeout values
- `state_touch()` - Handle touch, return new brightness or -1
- `state_timeout()` - Check timeout, return new brightness or -1
- `state_get_timeout_sec()` - Return seconds until next transition
- `state_get_brightness()` - Return brightness for current state
- `state_get_current()` - Return current state enum

## Event Loop

The main loop uses blocking I/O for zero CPU idle:

1. **Wait**: ppoll() waits for touchscreen input or signalfd with a timeout from the state machine
2. **Touch event**: Drain events, notify state machine, apply brightness if changed
3. **Timeout**: Notify state machine, apply brightness if changed
4. **Signal**: SIGUSR1 wakes display; SIGTERM/SIGINT trigger graceful shutdown

A queued shutdown takes priority over wake. A fatal wait error or `POLLERR`,
`POLLHUP` or `POLLNVAL` ends the loop with failure, avoiding a busy loop.
Both paths attempt to restore brightness before closing the devices.

**Key design choices:**
- Single `ppoll()` with timeout (no timerfd)
- SIGUSR1, SIGTERM and SIGINT stay blocked. A nonblocking, close-on-exec
  signalfd delivers them in the main loop. Concurrent touch and wake reset
  the timer once. Fatal signal read errors use the same cleanup as input loss.
- Pure state machine - caller owns time via `CLOCK_MONOTONIC`
- Brightness caching - avoid redundant sysfs writes
- SIGUSR1 wake support for external integration

## Build System

See `make help` or Makefile for available targets. Key flags: `-std=c11 -D_GNU_SOURCE -Wall -Wextra -Wformat=2 -fstack-protector-strong -D_FORTIFY_SOURCE=2`

## Test Infrastructure

**Test executables:**
- After `make`, run `python3 tests/test_signals.py` on Linux with Python 3.11+
  and procfs. The tests inject signals and descriptor failures in a temporary
  process with simulated devices. No physical screen is required.
- `tests/test_state` - State machine and helper tests (48 tests via `make test`)
- On Linux, run `make` then `python3 tests/test_integration.py` from the repository root. GCC builds a temporary daemon with redirected device paths. The tests check FIFO hangup, brightness restoration and mocked HTTP failures.

**Testing approach:**
- Pure state machine = no mocking needed
- Pass mock timestamps directly to functions
- Coverage target: 95%+

## Systemd Integration

**Service file:** `systemd/touch-timeout.service`

- `Type=simple` - Compatible with minimal systems
- `Restart=on-failure` - Retry after five seconds on failure, including input loss
- The daemon leaves ProtectKernelTunables disabled to keep sysfs brightness writable.
- The optional HTTP unit uses DynamicUser, CAP_KILL and a syscall filter.

**Optional features** (requires libsystemd at build time):
- `sd_notify()` for startup confirmation

## Known Limitations

1. **Linux-only** - Requires input subsystem, sysfs
2. **Single display** - No multi-display support
3. **Fixed device paths** - `/sys/class/backlight`, `/dev/input`
4. **Touchscreen only** - Keyboard/mouse out of scope

## References

- [README.md](../README.md) - User documentation
- [INSTALLATION.md](INSTALLATION.md) - Deployment guide
