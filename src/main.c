/*
 * main.c - Touch-timeout daemon entry point and I/O layer
 *
 * ARCHITECTURE ROLE:
 *   I/O and platform layer wrapping the pure state machine (state.c).
 *   Owns: CLI parsing, device discovery, sysfs/input I/O, event loop, signals.
 *
 * DESIGN CONSTRAINTS:
 *   - Zero CPU when idle: Uses blocking ppoll() with timeout from state machine
 *   - Zero writes when idle: Caches brightness to avoid redundant sysfs writes
 *   - No dynamic allocation: Fixed buffers with compile-time bounds checking
 *   - Monotonic time only: CLOCK_MONOTONIC for wraparound-safe timeouts
 *   - Block SIGTERM/SIGINT/SIGUSR1 between waits. ppoll() temporarily
 *     restores the previous mask. Check the wake flag after each return.
 *
 * EVENT LOOP DESIGN:
 *   1. ppoll() blocks on /dev/input/eventX with timeout from state_get_timeout_sec()
 *   2. On POLLIN: drain_touch_events() → state_touch() → set_brightness() if changed
 *   3. On timeout: state_timeout() → set_brightness() if changed
 *   4. On SIGUSR1: state_touch() to wake display (external integration)
 *   5. On SIGTERM/SIGINT: g_running=false → cleanup → exit
 *   6. On POLLERR/POLLHUP/POLLNVAL or fatal wait error: restore brightness,
 *      exit with failure so systemd can restart and rediscover devices.
 *
 * MODULE INTERFACE:
 *   Calls state.c API - pure functions where caller provides timestamps.
 *   See state.h for complete interface.
 *
 * DEVICE AUTO-DETECTION:
 *   Backlight and touchscreen auto-detected at startup via sysfs/ioctl queries.
 *   CLI options (-l, -i) override auto-detection.
 *
 * TESTING:
 *   Unit tests: tests/test_state.c (state machine and daemon helpers)
 *   Linux regression tests: tests/test_integration.py (FIFO hangup and HTTP errors)
 *   Device tests: scripts/test-integration.sh (device deployment validation)
 *   This file is included by test_state.c with UNIT_TEST guard to test static functions
 *
 * DEPENDENCIES:
 *   - state.h (pure state machine)
 *   - version.h (auto-generated build info)
 *   - Linux input subsystem (/dev/input/eventX)
 *   - Linux backlight sysfs (/sys/class/backlight/)
 *   - Optional: libsystemd (sd_notify for startup confirmation)
 *
 * SEE ALSO:
 *   - doc/ARCHITECTURE.md - System architecture overview and block diagram
 *   - systemd/touch-timeout.service - Systemd integration
 *   - CLAUDE.md - Coding standards and naming conventions
 */

/* Project headers */
#include "state.h"
#include "version.h"

/* C standard library */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* POSIX */
#include <dirent.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Linux-specific */
#include <linux/input.h>

/* Systemd notification support */
#ifdef HAVE_SYSTEMD
#include <systemd/sd-daemon.h>
#else
static inline int sd_notify(int unset_environment, const char *state) {
    (void)unset_environment; (void)state;
    return 0;
}
#endif

/* Configuration defaults and limits */

#define DEFAULT_BRIGHTNESS   150
#define DEFAULT_TIMEOUT_SEC  300
#define DEFAULT_DIM_PERCENT  10
#define DEFAULT_BACKLIGHT    "rpi_backlight"
#define DEFAULT_DEVICE       "event0"

#define MIN_BRIGHTNESS       15
#define MAX_BRIGHTNESS       255
#define MIN_TIMEOUT_SEC      10
#define MAX_TIMEOUT_SEC      86400
#define MIN_DIM_PERCENT      1
#define MAX_DIM_PERCENT      100
#define MIN_DIM_BRIGHTNESS   10
#define MIN_DIM_TIMEOUT_SEC  1

/* Retain the conservative bound for millisecond conversion */
_Static_assert(MAX_TIMEOUT_SEC <= INT_MAX / 1000,
               "MAX_TIMEOUT_SEC too large for poll() timeout");

/* Ensure brightness * dim_percent fits in int */
_Static_assert(MAX_BRIGHTNESS * MAX_DIM_PERCENT <= INT_MAX,
               "MAX_BRIGHTNESS * MAX_DIM_PERCENT overflow risk");

/* Buffer sizes and paths */

/* Filesystem paths (Linux sysfs/devfs conventions) */
#define SYSFS_BACKLIGHT_PATH  "/sys/class/backlight"
#define DEV_INPUT_PATH        "/dev/input"

/* Buffer sizes */
#define MAX_DEVICE_NAME_LEN  64
#define SYSFS_VALUE_LEN      16
/* Path buffer: dir + "/" + name + "/max_brightness" + null */
#define PATH_BUFFER_LEN      (sizeof(SYSFS_BACKLIGHT_PATH) + 1 + MAX_DEVICE_NAME_LEN + 16)

/* Compile-time buffer safety checks */
_Static_assert(PATH_BUFFER_LEN >= sizeof(SYSFS_BACKLIGHT_PATH) + 1 + MAX_DEVICE_NAME_LEN + sizeof("/max_brightness"),
               "PATH_BUFFER_LEN too small for backlight paths");
_Static_assert(PATH_BUFFER_LEN >= sizeof(DEV_INPUT_PATH) + 1 + MAX_DEVICE_NAME_LEN,
               "PATH_BUFFER_LEN too small for input paths");

/* Device auto-detection */

#define INPUT_SCAN_MAX  32  /* Max input devices to scan (event0..event31) */

/* Bit manipulation for ioctl capability queries (kernel-style macros) */
#define BITS_PER_LONG   (sizeof(unsigned long) * 8)
#define NBITS(x)        ((((x) - 1) / BITS_PER_LONG) + 1)
#define test_bit(bit, array) \
    ((array[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1)

/* Configuration structure */

typedef struct {
    int brightness;
    int timeout_sec;
    int dim_percent;
    char backlight[MAX_DEVICE_NAME_LEN];
    char device[MAX_DEVICE_NAME_LEN];
} config_s;

/* Global state */

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_wake_requested = 0;
static bool g_verbose = false;

/* Logging macros */

#define log_info(fmt, ...)    fprintf(stderr, "INFO: " fmt "\n", ##__VA_ARGS__)
#define log_warn(fmt, ...)    fprintf(stderr, "WARN: " fmt "\n", ##__VA_ARGS__)
#define log_err(fmt, ...)     fprintf(stderr, "ERROR: " fmt "\n", ##__VA_ARGS__)
#define log_verbose(fmt, ...) do { if (g_verbose) fprintf(stderr, "DEBUG: " fmt "\n", ##__VA_ARGS__); } while(0)

/* Utility functions */

/*
 * Get current time in seconds (CLOCK_MONOTONIC).
 * Returns uint32_t which wraps every ~136 years.
 * Wraparound handled by unsigned arithmetic. See test_wraparound_handling.
 */
static uint32_t now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec;
}

/* Parse integer from string, returns -1 on error */
static int parse_int(const char *str, int *out) {
    char *end;
    errno = 0;
    long val = strtol(str, &end, 10);
    if (end == str || *end != '\0' || errno == ERANGE ||
        val < INT_MIN || val > INT_MAX)
        return -1;
    *out = (int)val;
    return 0;
}

/*
 * Calculate dimmed brightness level
 *
 * Returns brightness * dim_percent / 100, clamped to MIN_DIM_BRIGHTNESS
 */
static int calculate_dim_brightness(int brightness, int dim_percent) {
    int dim = brightness * dim_percent / 100;
    return (dim < MIN_DIM_BRIGHTNESS) ? MIN_DIM_BRIGHTNESS : dim;
}

/*
 * Calculate dim and off timeouts from configuration
 *
 * dim_sec = off_sec * dim_percent / 100, with constraints:
 *   - dim_sec >= MIN_DIM_TIMEOUT_SEC
 *   - dim_sec < off_sec (halved if needed to maintain gap)
 */
static void calculate_timeouts(uint32_t timeout_sec, int dim_percent,
                               uint32_t *dim_sec, uint32_t *off_sec) {
    *off_sec = timeout_sec;
    *dim_sec = (timeout_sec * (uint32_t)dim_percent) / 100U;

    if (*dim_sec < MIN_DIM_TIMEOUT_SEC)
        *dim_sec = MIN_DIM_TIMEOUT_SEC;

    if (*dim_sec >= *off_sec) {
        *dim_sec = *off_sec / 2;
        if (*dim_sec < MIN_DIM_TIMEOUT_SEC)
            *dim_sec = MIN_DIM_TIMEOUT_SEC;
    }
}

/* CLI argument parsing */

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  -b, --brightness=N   Full brightness (15-255, default %d)\n"
        "  -t, --timeout=N      Off timeout in seconds (10-86400, default %d)\n"
        "  -d, --dim-percent=N  Dim at N%% of timeout (1-100, default %d)\n"
        "  -l, --backlight=NAME Backlight device (auto-detect, fallback %s)\n"
        "  -i, --input=NAME     Input device (auto-detect, fallback %s)\n"
        "  -v, --verbose        Verbose logging\n"
        "  -V, --version        Show version\n"
        "  -h, --help           Show this help\n"
        "\n"
        "Devices are auto-detected at startup. Use -l/-i to override.\n"
        "\n"
        "External wake: Send SIGUSR1 to wake display\n"
        "  pkill -USR1 touch-timeout\n",
        prog, DEFAULT_BRIGHTNESS, DEFAULT_TIMEOUT_SEC, DEFAULT_DIM_PERCENT,
        DEFAULT_BACKLIGHT, DEFAULT_DEVICE);
}

static bool validate_device_name(const char *name) {
    /* Reject paths containing / or .. to prevent path traversal */
    if (strchr(name, '/') != NULL || strstr(name, "..") != NULL)
        return false;
    size_t len = strlen(name);
    if (len == 0 || len >= MAX_DEVICE_NAME_LEN)
        return false;
    return true;
}

/*
 * Auto-detect backlight device by scanning /sys/class/backlight/
 * Returns true if found, writing device name to out buffer.
 * Most systems have only one backlight device.
 */
static bool find_backlight_device(char *out, size_t out_len) {
    DIR *dir = opendir(SYSFS_BACKLIGHT_PATH);
    if (!dir) {
        log_verbose("Cannot open %s: %s", SYSFS_BACKLIGHT_PATH, strerror(errno));
        return false;
    }

    struct dirent *entry;
    bool found = false;

    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        if (!validate_device_name(entry->d_name))
            continue;

        /* Length validated above, safe to copy */
        size_t len = strlen(entry->d_name);
        if (len < out_len) {
            memcpy(out, entry->d_name, len + 1);
            found = true;
            break;
        }
    }

    closedir(dir);
    return found;
}

/*
 * Auto-detect touchscreen by scanning /dev/input/event* devices.
 * Looks for devices with multitouch absolute positioning (ABS_MT_POSITION_X/Y).
 * Returns true if found, writing device name (e.g., "event0") to out buffer.
 */
static bool find_touch_device(char *out, size_t out_len) {
    unsigned long evbit[NBITS(EV_MAX + 1)];
    unsigned long absbit[NBITS(ABS_MAX + 1)];
    char path[PATH_BUFFER_LEN];

    for (int i = 0; i < INPUT_SCAN_MAX; i++) {
        snprintf(path, sizeof(path), "%s/event%d", DEV_INPUT_PATH, i);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0)
            continue;

        memset(evbit, 0, sizeof(evbit));
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbit)), evbit) < 0) {
            close(fd);
            continue;
        }

        if (!test_bit(EV_ABS, evbit)) {
            close(fd);
            continue;
        }

        memset(absbit, 0, sizeof(absbit));
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbit)), absbit) < 0) {
            close(fd);
            continue;
        }

        close(fd);

        if (test_bit(ABS_MT_POSITION_X, absbit) &&
            test_bit(ABS_MT_POSITION_Y, absbit)) {
            snprintf(out, out_len, "event%d", i);
            return true;
        }
    }

    return false;
}

static void parse_args(int argc, char **argv, config_s *cfg) {
    static const struct option long_options[] = {
        {"brightness",  required_argument, 0, 'b'},
        {"timeout",     required_argument, 0, 't'},
        {"dim-percent", required_argument, 0, 'd'},
        {"backlight",   required_argument, 0, 'l'},
        {"input",       required_argument, 0, 'i'},
        {"verbose",     no_argument,       0, 'v'},
        {"version",     no_argument,       0, 'V'},
        {"help",        no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "b:t:d:l:i:vVh", long_options, NULL)) != -1) {
        switch (opt) {
            case 'b':
                if (parse_int(optarg, &cfg->brightness) < 0) {
                    log_err("Invalid brightness: %s", optarg);
                    exit(EXIT_FAILURE);
                }
                break;
            case 't':
                if (parse_int(optarg, &cfg->timeout_sec) < 0) {
                    log_err("Invalid timeout: %s", optarg);
                    exit(EXIT_FAILURE);
                }
                break;
            case 'd':
                if (parse_int(optarg, &cfg->dim_percent) < 0) {
                    log_err("Invalid dim-percent: %s", optarg);
                    exit(EXIT_FAILURE);
                }
                break;
            case 'l':
                if (!validate_device_name(optarg)) {
                    log_err("Invalid backlight name: %s", optarg);
                    exit(EXIT_FAILURE);
                }
                snprintf(cfg->backlight, sizeof(cfg->backlight), "%s", optarg);
                break;
            case 'i':
                if (!validate_device_name(optarg)) {
                    log_err("Invalid input device name: %s", optarg);
                    exit(EXIT_FAILURE);
                }
                snprintf(cfg->device, sizeof(cfg->device), "%s", optarg);
                break;
            case 'v':
                g_verbose = true;
                break;
            case 'V':
                printf("touch-timeout %s\n", VERSION_STRING);
                exit(EXIT_SUCCESS);
            case 'h':
                usage(argv[0]);
                exit(EXIT_SUCCESS);
            default:
                usage(argv[0]);
                exit(EXIT_FAILURE);
        }
    }

    /* Validate ranges - use defaults for out-of-range values */
    if (cfg->brightness < MIN_BRIGHTNESS || cfg->brightness > MAX_BRIGHTNESS) {
        log_warn("brightness %d out of range (%d-%d), using default %d",
                 cfg->brightness, MIN_BRIGHTNESS, MAX_BRIGHTNESS, DEFAULT_BRIGHTNESS);
        cfg->brightness = DEFAULT_BRIGHTNESS;
    }
    if (cfg->timeout_sec < MIN_TIMEOUT_SEC || cfg->timeout_sec > MAX_TIMEOUT_SEC) {
        log_warn("timeout %d out of range (%d-%d), using default %d",
                 cfg->timeout_sec, MIN_TIMEOUT_SEC, MAX_TIMEOUT_SEC, DEFAULT_TIMEOUT_SEC);
        cfg->timeout_sec = DEFAULT_TIMEOUT_SEC;
    }
    if (cfg->dim_percent < MIN_DIM_PERCENT || cfg->dim_percent > MAX_DIM_PERCENT) {
        log_warn("dim-percent %d out of range (%d-%d), using default %d",
                 cfg->dim_percent, MIN_DIM_PERCENT, MAX_DIM_PERCENT, DEFAULT_DIM_PERCENT);
        cfg->dim_percent = DEFAULT_DIM_PERCENT;
    }
}

/* Device I/O */

static int open_backlight(const char *name) {
    char path[PATH_BUFFER_LEN];
    snprintf(path, sizeof(path), "%s/%s/brightness", SYSFS_BACKLIGHT_PATH, name);

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        log_err("Cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    return fd;
}

static int get_max_brightness(const char *name) {
    char path[PATH_BUFFER_LEN];
    snprintf(path, sizeof(path), "%s/%s/max_brightness", SYSFS_BACKLIGHT_PATH, name);

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        log_err("Cannot read %s: %s (assuming max=%d)", path, strerror(errno), MAX_BRIGHTNESS);
        return MAX_BRIGHTNESS;
    }

    char buf[SYSFS_VALUE_LEN];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0) {
        log_err("Empty read from %s (assuming max=%d)", path, MAX_BRIGHTNESS);
        return MAX_BRIGHTNESS;
    }

    buf[n] = '\0';
    /* Trim trailing whitespace (sysfs includes newline) */
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == ' '))
        buf[--n] = '\0';

    int val;
    if (parse_int(buf, &val) < 0 || val <= 0) {
        log_err("Invalid max_brightness '%s' (assuming max=%d)", buf, MAX_BRIGHTNESS);
        return MAX_BRIGHTNESS;
    }
    return val;
}

static int set_brightness(int fd, int value) {
    char buf[SYSFS_VALUE_LEN];
    int len = snprintf(buf, sizeof(buf), "%d", value);

    if (len < 0 || len >= (int)sizeof(buf)) {
        log_err("brightness value formatting failed");
        return -1;
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        log_err("lseek failed: %s", strerror(errno));
        return -1;
    }

    ssize_t written = write(fd, buf, (size_t)len);
    if (written != (ssize_t)len) {
        log_err("brightness write failed: %s", strerror(errno));
        return -1;
    }

    return 0;
}

static int open_input(const char *name) {
    char path[PATH_BUFFER_LEN];
    snprintf(path, sizeof(path), "%s/%s", DEV_INPUT_PATH, name);

    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        log_err("Cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    return fd;
}

static bool drain_touch_events(int fd) {
    struct input_event ev;
    bool had_touch = false;

    while (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
        /* Count any event as activity */
        had_touch = true;
    }

    return had_touch;
}

/* Signal handling */

static void handle_signal(int sig) {
    if (sig == SIGUSR1) {
        g_wake_requested = 1;
    } else {
        g_running = 0;
    }
}

/*
 * Register signal handlers for graceful shutdown and external wake.
 *
 * Block SIGTERM/SIGINT/SIGUSR1 outside ppoll() so a signal arriving
 * during event processing can remain pending until the next wait.
 * The pre-block mask is written to poll_mask for use with ppoll().
 *
 * Returns 0 on success, -1 on failure.
 */
static int setup_signals(sigset_t *poll_mask) {
    struct sigaction sa = {0};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGTERM, &sa, NULL) < 0 ||
        sigaction(SIGINT, &sa, NULL) < 0 ||
        sigaction(SIGUSR1, &sa, NULL) < 0) {
        log_err("sigaction failed: %s", strerror(errno));
        return -1;
    }

    signal(SIGPIPE, SIG_IGN);

    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &block, poll_mask) < 0) {
        log_err("sigprocmask failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

#ifndef UNIT_TEST
/* Entry point */

int main(int argc, char *argv[]) {
    /* Initialize configuration with defaults (empty strings = auto-detect) */
    config_s cfg = {
        .brightness = DEFAULT_BRIGHTNESS,
        .timeout_sec = DEFAULT_TIMEOUT_SEC,
        .dim_percent = DEFAULT_DIM_PERCENT,
        .backlight = "",
        .device = ""
    };
    parse_args(argc, argv, &cfg);

    /* Auto-detect devices if not specified by user */
    if (cfg.backlight[0] == '\0') {
        if (find_backlight_device(cfg.backlight, sizeof(cfg.backlight))) {
            log_info("Auto-detected backlight: %s", cfg.backlight);
        } else {
            snprintf(cfg.backlight, sizeof(cfg.backlight), "%s", DEFAULT_BACKLIGHT);
            log_verbose("No backlight found, using default: %s", cfg.backlight);
        }
    }

    if (cfg.device[0] == '\0') {
        if (find_touch_device(cfg.device, sizeof(cfg.device))) {
            log_info("Auto-detected touchscreen: %s", cfg.device);
        } else {
            snprintf(cfg.device, sizeof(cfg.device), "%s", DEFAULT_DEVICE);
            log_verbose("No touchscreen found, using default: %s", cfg.device);
        }
    }

    /* Open devices */
    int bl_fd = open_backlight(cfg.backlight);
    if (bl_fd < 0)
        return EXIT_FAILURE;

    int input_fd = open_input(cfg.device);
    if (input_fd < 0)
        goto cleanup_bl;

    /* Clamp brightness to hardware maximum */
    int hw_max = get_max_brightness(cfg.backlight);
    if (cfg.brightness > hw_max) {
        log_info("brightness %d exceeds hardware max %d, clamping",
                 cfg.brightness, hw_max);
        cfg.brightness = hw_max;
    }

    /* Derive runtime parameters */
    int dim_bright = calculate_dim_brightness(cfg.brightness, cfg.dim_percent);
    uint32_t dim_sec, off_sec;
    calculate_timeouts((uint32_t)cfg.timeout_sec, cfg.dim_percent,
                       &dim_sec, &off_sec);

    /* Initialize state machine */
    state_s state;
    state_init(&state, cfg.brightness, dim_bright, dim_sec, off_sec);
    state_touch(&state, now_sec());

    /* Set initial brightness */
    if (set_brightness(bl_fd, cfg.brightness) < 0) {
        log_err("Cannot set initial brightness - check permissions");
        goto cleanup_all;
    }

    /* Register signal handlers */
    sigset_t poll_mask;
    if (setup_signals(&poll_mask) < 0)
        goto cleanup_all;

    /* Daemon ready */
    sd_notify(0, "READY=1");
    log_info("touch-timeout v%s: brightness=%d, dim=%d, dim=%u:%02u, off=%u:%02u",
             VERSION_STRING, cfg.brightness, dim_bright,
             dim_sec / 60, dim_sec % 60,
             off_sec / 60, off_sec % 60);

    /* Event loop - block on input, wake on touch or timeout */
    int cached_brightness = cfg.brightness;
    int exit_status = EXIT_SUCCESS;
    struct pollfd pfd = { .fd = input_fd, .events = POLLIN };

    while (g_running) {
        uint32_t now = now_sec();
        int timeout_sec = state_get_timeout_sec(&state, now);
        struct timespec poll_timeout;
        struct timespec *timeout_p = NULL;
        if (timeout_sec >= 0) {
            poll_timeout.tv_sec = timeout_sec;
            poll_timeout.tv_nsec = 0;
            timeout_p = &poll_timeout;
        }

        /* ppoll atomically unblocks signals while waiting (see setup_signals) */
        int ret = ppoll(&pfd, 1, timeout_p, &poll_mask);
        int poll_errno = errno;

        /*
         * Handle external wake (SIGUSR1) on every return path: a caught
         * signal may coincide with a ready fd, in which case ppoll()
         * returns the fd count rather than EINTR.
         */
        if (g_wake_requested) {
            g_wake_requested = 0;
            int wake_bright = state_touch(&state, now_sec());
            if (wake_bright >= 0 && wake_bright != cached_brightness) {
                if (set_brightness(bl_fd, wake_bright) == 0) {
                    cached_brightness = wake_bright;
                    log_verbose("SIGUSR1 -> FULL (brightness %d)", wake_bright);
                }
            }
        }

        if (ret < 0) {
            if (poll_errno == EINTR)
                continue;
            log_err("poll() failed: %s", strerror(poll_errno));
            exit_status = EXIT_FAILURE;
            break;
        }

        /* Persistent errors keep ppoll ready. Let systemd reopen the device. */
        if (ret > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            log_err("Input device unavailable (revents=0x%x)", (unsigned)pfd.revents);
            exit_status = EXIT_FAILURE;
            break;
        }

        now = now_sec();
        int new_bright = STATE_NO_CHANGE;

        if (ret > 0 && (pfd.revents & POLLIN)) {
            /* Touch event - wake display */
            if (drain_touch_events(input_fd)) {
                new_bright = state_touch(&state, now);
                if (new_bright >= 0)
                    log_verbose("Touch -> FULL (brightness %d)", new_bright);
            }
        } else if (ret == 0) {
            /* Timeout - advance state machine */
            new_bright = state_timeout(&state, now);
            if (new_bright >= 0) {
                const char *state_name = (new_bright == 0) ? "OFF" : "DIMMED";
                log_verbose("Timeout -> %s (brightness %d)", state_name, new_bright);
            }
        }

        /* Apply brightness change */
        if (new_bright >= 0 && new_bright != cached_brightness) {
            if (set_brightness(bl_fd, new_bright) == 0)
                cached_brightness = new_bright;
        }
    }

    /* Graceful shutdown - restore full brightness */
    if (set_brightness(bl_fd, cfg.brightness) == 0) {
        log_info("Brightness restored to %d, shutting down", cfg.brightness);
    } else {
        log_warn("Could not restore brightness on shutdown");
    }
    sd_notify(0, "STOPPING=1");
    close(input_fd);
    close(bl_fd);
    return exit_status;

cleanup_all:
    close(input_fd);
cleanup_bl:
    close(bl_fd);
    return EXIT_FAILURE;
}
#endif /* UNIT_TEST */
