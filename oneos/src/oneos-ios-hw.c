// SPDX-License-Identifier: GPL-3.0-or-later
// DarwinKMS Layer-2 Host Hardware Daemon (oneos-ios-hw)
//
// Single root host process serving Android/Linux hardware to ikernel over the
// abstract UNIX SEQPACKET socket @darwinkms-hw (oneos/include/darwinkms_hw.h):
//   - Display backlight + Samsung sec/tsp/enabled power sequencing
//   - Battery telemetry (/sys/class/power_supply/*) + live change push events
//   - Haptics / LRA vibrator (Linux EV_FF FF_PERIODIC + FF_SINE, e.g. S25 CS40L26A)
//
// Keeping all Android/Samsung/Linux sysfs and evdev access in this standalone daemon
// keeps ikernel clean, fork-safe, and easy to sync with upstream tiann/iDroid.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../include/darwinkms_hw.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool read_sysfs_str(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0) return false;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) n--;
    buf[n] = '\0';
    return true;
}

static bool read_sysfs_ll(const char *path, long long *out) {
    char buf[128];
    if (!read_sysfs_str(path, buf, sizeof(buf)) || buf[0] == '\0') return false;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf) return false;
    *out = v;
    return true;
}

static bool write_sysfs_str(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t w = write(fd, s, strlen(s));
    close(fd);
    return w > 0;
}

static bool write_sysfs_ll(const char *path, long long val) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%lld\n", val);
    if (len <= 0) return false;
    return write_sysfs_str(path, buf);
}

/* ==================== Backlight + Samsung TSP ==================== */

typedef struct {
    bool available;
    char path[128];
    long long max_bl;
    long long initial_bl;
    long long saved_bl;
    bool panel_on;
} bl_state_t;

static bl_state_t g_bl = {.panel_on = true};

static void write_tsp_power(bool on) {
    static const char *kTsp = "/sys/class/sec/tsp/enabled";
    if (access(kTsp, W_OK) != 0) return;
    if (on) {
        write_sysfs_str(kTsp, "2,0\n");
        write_sysfs_str(kTsp, "2,1\n");
    } else {
        write_sysfs_str(kTsp, "1,0\n");
        write_sysfs_str(kTsp, "1,1\n");
    }
}

static void bl_init(void) {
    if (getenv("DARWINKMS_NO_BACKLIGHT") != NULL) return;
    static const char *kDirs[] = {
        "/sys/class/backlight/panel0-backlight",
        "/sys/class/backlight/panel",
        "/sys/class/backlight/backlight",
    };
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        char max_p[160], cur_p[160];
        snprintf(max_p, sizeof(max_p), "%s/max_brightness", kDirs[i]);
        snprintf(cur_p, sizeof(cur_p), "%s/brightness", kDirs[i]);
        long long mx = 0;
        if (read_sysfs_ll(max_p, &mx) && mx > 0 && access(cur_p, W_OK) == 0) {
            snprintf(g_bl.path, sizeof(g_bl.path), "%s", cur_p);
            g_bl.max_bl = (mx == 510 || mx == 51000) ? (mx / 2) : mx;
            long long cur = 0;
            if (read_sysfs_ll(cur_p, &cur) && cur > 0) {
                g_bl.initial_bl = cur;
                g_bl.saved_bl = cur;
            }
            g_bl.available = true;
            g_bl.panel_on = true;
            fprintf(stderr, "[oneos-ios-hw] Backlight: %s (max=%lld cur=%lld)\n",
                    g_bl.path, g_bl.max_bl, g_bl.saved_bl);
            return;
        }
    }
}

static uint32_t bl_current_linear_x10000(void) {
    if (!g_bl.available || g_bl.max_bl <= 0) return 2500;
    long long cur = g_bl.saved_bl;
    if (cur <= 0) read_sysfs_ll(g_bl.path, &cur);
    if (cur <= 0) return 2500;
    double frac = (double)cur / (double)g_bl.max_bl;
    if (frac < 0.001) frac = 0.001;
    if (frac > 1.0) frac = 1.0;
    return (uint32_t)(frac * 10000.0 + 0.5);
}

static void bl_set_level(uint32_t level_x10000, bool linear) {
    if (!g_bl.available) return;
    if (level_x10000 > 10000u) level_x10000 = 10000u;
    double norm = (double)level_x10000 / 10000.0;
    double frac = linear ? norm : (norm * norm);
    long long floor_bl = g_bl.max_bl / 600;
    if (floor_bl < 1) floor_bl = 1;
    if (floor_bl > g_bl.max_bl) floor_bl = 1;
    long long target = floor_bl + (long long)((double)(g_bl.max_bl - floor_bl) * frac + 0.5);
    if (target < floor_bl) target = floor_bl;
    if (target > g_bl.max_bl) target = g_bl.max_bl;
    g_bl.saved_bl = target;
    if (g_bl.panel_on) write_sysfs_ll(g_bl.path, target);
}

static void bl_set_power(bool on) {
    if (!g_bl.available) return;
    g_bl.panel_on = on;
    if (!on) {
        long long cur = 0;
        if (read_sysfs_ll(g_bl.path, &cur) && cur > 0) g_bl.saved_bl = cur;
        write_tsp_power(false);
        write_sysfs_ll(g_bl.path, 0);
    } else {
        long long restore = g_bl.saved_bl > 0 ? g_bl.saved_bl : (g_bl.max_bl / 4 > 0 ? g_bl.max_bl / 4 : 1);
        write_sysfs_ll(g_bl.path, restore);
        write_tsp_power(true);
    }
}

/* ==================== Battery ==================== */

static char g_bat_dir[128] = {0};

static void bat_init(void) {
    static const char *kDirs[] = {
        "/sys/class/power_supply/battery",
        "/sys/class/power_supply/BAT0",
        "/sys/class/power_supply/BAT1",
    };
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        char cap_p[160];
        snprintf(cap_p, sizeof(cap_p), "%s/capacity", kDirs[i]);
        long long cap = 0;
        if (read_sysfs_ll(cap_p, &cap)) {
            snprintf(g_bat_dir, sizeof(g_bat_dir), "%s", kDirs[i]);
            fprintf(stderr, "[oneos-ios-hw] Battery: %s (cap=%lld%%)\n", g_bat_dir, cap);
            return;
        }
    }
}

static void bat_read(DkmsBatteryState *out) {
    memset(out, 0, sizeof(*out));
    if (g_bat_dir[0] == '\0') return;
    char p[192], status[64] = {0};
    long long cap = 100;
    snprintf(p, sizeof(p), "%s/capacity", g_bat_dir);
    if (!read_sysfs_ll(p, &cap)) return;
    if (cap < 0) cap = 0;
    if (cap > 100) cap = 100;

    snprintf(p, sizeof(p), "%s/status", g_bat_dir);
    read_sysfs_str(p, status, sizeof(status));
    bool charging = (strcmp(status, "Charging") == 0);
    bool full = (strcmp(status, "Full") == 0 || cap >= 100);

    long long usb_on = 0, ac_on = 0, wl_on = 0, pogo_on = 0;
    read_sysfs_ll("/sys/class/power_supply/usb/online", &usb_on);
    read_sysfs_ll("/sys/class/power_supply/ac/online", &ac_on);
    read_sysfs_ll("/sys/class/power_supply/wireless/online", &wl_on);
    read_sysfs_ll("/sys/class/power_supply/pogo/online", &pogo_on);
    bool external = charging || strcmp(status, "Full") == 0 || strcmp(status, "Not charging") == 0 ||
                    usb_on > 0 || ac_on > 0 || wl_on > 0 || pogo_on > 0;

    long long volt_raw = 4200000;
    snprintf(p, sizeof(p), "%s/voltage_now", g_bat_dir);
    read_sysfs_ll(p, &volt_raw);
    long long volt_mv = (volt_raw >= 100000) ? (volt_raw / 1000) : volt_raw;

    long long curr_raw = 0;
    snprintf(p, sizeof(p), "%s/current_now", g_bat_dir);
    read_sysfs_ll(p, &curr_raw);
    long long curr_abs = curr_raw < 0 ? -curr_raw : curr_raw;
    long long curr_ma = (curr_abs >= 20000) ? (curr_abs / 1000) : curr_abs;
    if (strcmp(status, "Discharging") == 0) curr_ma = -curr_ma;
    else if (!charging && curr_raw < 0) curr_ma = -curr_ma;

    long long temp_t = 300;
    snprintf(p, sizeof(p), "%s/temp", g_bat_dir);
    read_sysfs_ll(p, &temp_t);

    long long design_raw = 4000000;
    snprintf(p, sizeof(p), "%s/charge_full_design", g_bat_dir);
    read_sysfs_ll(p, &design_raw);
    long long design_mah = (design_raw >= 100000) ? (design_raw / 1000) : design_raw;
    if (design_mah <= 0) design_mah = 4000;

    long long full_raw = design_raw;
    snprintf(p, sizeof(p), "%s/charge_full", g_bat_dir);
    read_sysfs_ll(p, &full_raw);
    long long full_mah = (full_raw >= 100000) ? (full_raw / 1000) : full_raw;
    if (full_mah <= 0) full_mah = design_mah;

    long long cycles = -1;
    snprintf(p, sizeof(p), "%s/cycle_count", g_bat_dir);
    if (!read_sysfs_ll(p, &cycles) || cycles < 0) {
        snprintf(p, sizeof(p), "%s/battery_cycle", g_bat_dir);
        read_sysfs_ll(p, &cycles);
    }
    if (cycles < 0) cycles = 0;

    out->valid = 1;
    out->capacity = (uint32_t)cap;
    out->charging = charging ? 1u : 0u;
    out->external = external ? 1u : 0u;
    out->full = full ? 1u : 0u;
    out->volt_mv = (uint32_t)volt_mv;
    out->curr_ma = (int32_t)curr_ma;
    out->temp_c100 = (int32_t)(temp_t * 10);
    out->design_mah = (uint32_t)design_mah;
    out->full_mah = (uint32_t)full_mah;
    out->cycles = (uint32_t)cycles;
}

/* ==================== Vibrator (Linux EV_FF) ==================== */

typedef struct {
    bool available;
    char path[128];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t th;
    bool th_started;
    bool quit;
    uint64_t seq;
    uint32_t count;
    bool repeat;
    DkmsVibStep steps[DKHW_MAX_VIB_STEPS];
} vib_state_t;

static vib_state_t g_vib;

static bool test_bit(const uint8_t *bits, int bit) {
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static void vib_emit_ff(int fd, uint16_t code, int32_t value) {
    struct input_event ev = {0};
    ev.type = EV_FF;
    ev.code = code;
    ev.value = value;
    ssize_t w = write(fd, &ev, sizeof(ev));
    (void)w;
}

static void *vib_worker(void *arg) {
    (void)arg;
    int fd = open(g_vib.path, O_RDWR | O_CLOEXEC);
    if (fd >= 0) vib_emit_ff(fd, FF_GAIN, 10000);
    int16_t eff_id = -1;
    bool playing = false;
    uint64_t seen = 0;

    for (;;) {
        DkmsVibStep cur[DKHW_MAX_VIB_STEPS];
        uint32_t cnt = 0;
        bool rep = false;
        pthread_mutex_lock(&g_vib.mu);
        while (!g_vib.quit && g_vib.seq == seen) {
            pthread_cond_wait(&g_vib.cv, &g_vib.mu);
        }
        if (g_vib.quit) {
            pthread_mutex_unlock(&g_vib.mu);
            break;
        }
        seen = g_vib.seq;
        cnt = g_vib.count;
        rep = g_vib.repeat;
        if (cnt > 0) memcpy(cur, g_vib.steps, cnt * sizeof(DkmsVibStep));
        pthread_mutex_unlock(&g_vib.mu);

        if (cnt == 0 || fd < 0) {
            if (fd >= 0 && playing && eff_id >= 0) vib_emit_ff(fd, (uint16_t)eff_id, 0);
            playing = false;
            continue;
        }

        uint32_t elapsed = 0;
        bool cancelled = false;
        do {
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t ms = cur[i].ms;
                if (ms == 0) continue;
                if (cur[i].on && cur[i].intensity > 0) {
                    uint32_t inten = cur[i].intensity > 1000u ? 1000u : cur[i].intensity;
                    uint32_t mag = 40u + (215u * inten) / 1000u;
                    uint32_t len_ms = ms + 10u;
                    if (len_ms > 10000u) len_ms = 10000u;
                    struct ff_effect eff = {0};
                    eff.type = FF_PERIODIC;
                    eff.id = eff_id;
                    eff.replay.length = (uint16_t)len_ms;
                    eff.u.periodic.waveform = FF_SINE;
                    eff.u.periodic.period = 6; /* ~166 Hz CS40L26A resonance */
                    eff.u.periodic.magnitude = (int16_t)mag;
                    if (ioctl(fd, EVIOCSFF, &eff) == 0) {
                        eff_id = eff.id;
                        vib_emit_ff(fd, (uint16_t)eff_id, 1);
                        playing = true;
                    }
                } else {
                    if (playing && eff_id >= 0) vib_emit_ff(fd, (uint16_t)eff_id, 0);
                    playing = false;
                }

                uint32_t wait_ms = ms > 10000u ? 10000u : ms;
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                uint64_t nsec = (uint64_t)ts.tv_nsec + (uint64_t)(wait_ms % 1000u) * 1000000ULL;
                ts.tv_sec += (time_t)(wait_ms / 1000u) + (time_t)(nsec / 1000000000ULL);
                ts.tv_nsec = (long)(nsec % 1000000000ULL);

                pthread_mutex_lock(&g_vib.mu);
                while (!g_vib.quit && g_vib.seq == seen) {
                    if (pthread_cond_timedwait(&g_vib.cv, &g_vib.mu, &ts) == ETIMEDOUT) break;
                }
                bool interrupted = (g_vib.quit || g_vib.seq != seen);
                pthread_mutex_unlock(&g_vib.mu);
                if (interrupted) { cancelled = true; break; }
                elapsed += wait_ms;
                if (rep && elapsed >= 60000u) { cancelled = true; break; }
            }
        } while (rep && !cancelled);

        if (fd >= 0 && playing && eff_id >= 0) vib_emit_ff(fd, (uint16_t)eff_id, 0);
        playing = false;
    }

    if (fd >= 0) {
        if (playing && eff_id >= 0) vib_emit_ff(fd, (uint16_t)eff_id, 0);
        close(fd);
    }
    return NULL;
}

static void vib_init(void) {
    if (getenv("DARWINKMS_NO_HAPTICS") != NULL) return;
    pthread_mutex_init(&g_vib.mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_vib.cv, &attr);
    pthread_condattr_destroy(&attr);

    char fallback[128] = {0};
    for (int i = 0; i < 32; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/dev/input/event%d", i);
        int fd = open(p, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        uint8_t evbits[(EV_MAX + 7) / 8] = {0};
        uint8_t ffbits[(FF_MAX + 7) / 8] = {0};
        bool ok = (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) >= 0) &&
                  test_bit(evbits, EV_FF) &&
                  (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffbits)), ffbits) >= 0) &&
                  test_bit(ffbits, FF_PERIODIC) && test_bit(ffbits, FF_SINE);
        char name[128] = {0};
        if (ok) ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        close(fd);
        if (!ok) continue;
        if (strcmp(name, "sec_vibrator_inputff") == 0) {
            snprintf(g_vib.path, sizeof(g_vib.path), "%s", p);
            break;
        }
        if (fallback[0] == '\0') snprintf(fallback, sizeof(fallback), "%s", p);
    }
    if (g_vib.path[0] == '\0' && fallback[0] != '\0') {
        snprintf(g_vib.path, sizeof(g_vib.path), "%s", fallback);
    }
    if (g_vib.path[0] == '\0') return;

    g_vib.available = true;
    if (pthread_create(&g_vib.th, NULL, vib_worker, NULL) == 0) {
        g_vib.th_started = true;
        fprintf(stderr, "[oneos-ios-hw] Vibrator: %s (FF_PERIODIC+FF_SINE)\n", g_vib.path);
    } else {
        g_vib.available = false;
    }
}

static void vib_shutdown(void) {
    if (!g_vib.th_started) return;
    pthread_mutex_lock(&g_vib.mu);
    g_vib.quit = true;
    pthread_cond_signal(&g_vib.cv);
    pthread_mutex_unlock(&g_vib.mu);
    pthread_join(g_vib.th, NULL);
    g_vib.th_started = false;
}

/* ==================== UNIX SEQPACKET Server ==================== */

#define MAX_CLIENTS 32

typedef struct {
    int fd;
    bool bat_sub;
} client_t;

static int hw_listen(void) {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    size_t n = strlen(DARWINKMS_HW_SOCK_NAME);
    memcpy(sa.sun_path + 1, DARWINKMS_HW_SOCK_NAME, n);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
    if (bind(fd, (struct sockaddr *)&sa, len) < 0 || listen(fd, 16) < 0) {
        perror("bind/listen @" DARWINKMS_HW_SOCK_NAME);
        close(fd);
        return -1;
    }
    return fd;
}

static void send_pkt(int fd, const DkmsHwPacket *pkt) {
    send(fd, pkt, sizeof(*pkt), MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void handle_req(client_t *cl, const DkmsHwPacket *req) {
    if (req->magic != DKHW_MAGIC) return;
    DkmsHwPacket rep = {0};
    rep.magic = DKHW_MAGIC;
    rep.op = req->op;

    switch (req->op) {
        case DKHW_OP_GET_CAPS: {
            uint32_t caps = 0;
            if (g_bl.available) caps |= DKHW_CAP_BACKLIGHT;
            if (g_bat_dir[0] != '\0') caps |= DKHW_CAP_BATTERY;
            if (g_vib.available) caps |= DKHW_CAP_VIBRATOR;
            rep.u.caps.caps = caps;
            rep.u.caps.bl_linear_x10000 = bl_current_linear_x10000();
            bat_read(&rep.u.caps.bat);
            send_pkt(cl->fd, &rep);
            break;
        }
        case DKHW_OP_BL_SET:
            bl_set_level(req->u.bl_set.level_x10000, req->u.bl_set.linear != 0);
            break;
        case DKHW_OP_BL_POWER:
            bl_set_power(req->u.bl_power.on != 0);
            break;
        case DKHW_OP_BAT_GET:
            bat_read(&rep.u.bat);
            send_pkt(cl->fd, &rep);
            break;
        case DKHW_OP_BAT_SUBSCRIBE:
            cl->bat_sub = true;
            bat_read(&rep.u.bat);
            send_pkt(cl->fd, &rep);
            break;
        case DKHW_OP_VIB_PLAY:
            if (g_vib.available) {
                uint32_t cnt = req->u.vib_play.count;
                if (cnt > DKHW_MAX_VIB_STEPS) cnt = DKHW_MAX_VIB_STEPS;
                pthread_mutex_lock(&g_vib.mu);
                g_vib.count = cnt;
                g_vib.repeat = (req->u.vib_play.repeat != 0);
                if (cnt > 0) memcpy(g_vib.steps, req->u.vib_play.steps, cnt * sizeof(DkmsVibStep));
                g_vib.seq++;
                pthread_cond_signal(&g_vib.cv);
                pthread_mutex_unlock(&g_vib.mu);
            }
            break;
        case DKHW_OP_VIB_STOP:
            if (g_vib.available) {
                pthread_mutex_lock(&g_vib.mu);
                if (!req->u.vib_stop.only_if_repeating || g_vib.repeat) {
                    g_vib.count = 0;
                    g_vib.repeat = false;
                    g_vib.seq++;
                    pthread_cond_signal(&g_vib.cv);
                }
                pthread_mutex_unlock(&g_vib.mu);
            }
            break;
        default:
            break;
    }
}

int main(void) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    bl_init();
    bat_init();
    vib_init();

    int listen_fd = hw_listen();
    if (listen_fd < 0) {
        vib_shutdown();
        return 1;
    }
    fprintf(stderr, "[oneos-ios-hw] Listening on @%s\n", DARWINKMS_HW_SOCK_NAME);

    client_t clients[MAX_CLIENTS];
    for (int i = 0; i < MAX_CLIENTS; i++) { clients[i].fd = -1; clients[i].bat_sub = false; }

    DkmsBatteryState prev_bat = {0};
    bat_read(&prev_bat);
    uint64_t last_bat_ms = now_ms();

    while (!g_stop) {
        struct pollfd pfds[MAX_CLIENTS + 1];
        int cmap[MAX_CLIENTS + 1];
        int np = 0;
        pfds[np++] = (struct pollfd){listen_fd, POLLIN, 0};
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                cmap[np] = i;
                pfds[np++] = (struct pollfd){clients[i].fd, POLLIN, 0};
            }
        }

        int rc = poll(pfds, (nfds_t)np, 500);
        if (rc < 0 && errno != EINTR) break;

        if (pfds[0].revents & POLLIN) {
            int c = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (c >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd < 0) { slot = i; break; }
                }
                if (slot >= 0) {
                    clients[slot].fd = c;
                    clients[slot].bat_sub = false;
                } else {
                    close(c);
                }
            }
        }

        for (int p = 1; p < np; p++) {
            if (!(pfds[p].revents & (POLLIN | POLLERR | POLLHUP))) continue;
            int idx = cmap[p];
            DkmsHwPacket req = {0};
            ssize_t r = recv(clients[idx].fd, &req, sizeof(req), 0);
            if (r == (ssize_t)sizeof(req)) {
                handle_req(&clients[idx], &req);
            } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                close(clients[idx].fd);
                clients[idx].fd = -1;
                clients[idx].bat_sub = false;
            }
        }

        /* Poll battery every 2 s in this single daemon and fan out changes to subscribers. */
        uint64_t t = now_ms();
        if (g_bat_dir[0] != '\0' && (t - last_bat_ms >= 2000)) {
            last_bat_ms = t;
            DkmsBatteryState cur = {0};
            bat_read(&cur);
            if (cur.valid && (!prev_bat.valid ||
                              cur.capacity != prev_bat.capacity ||
                              cur.charging != prev_bat.charging ||
                              cur.external != prev_bat.external)) {
                prev_bat = cur;
                DkmsHwPacket evt = {0};
                evt.magic = DKHW_MAGIC;
                evt.op = DKHW_EVT_BAT_CHANGED;
                evt.u.bat = cur;
                int sent = 0;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd >= 0 && clients[i].bat_sub) {
                        send_pkt(clients[i].fd, &evt);
                        sent++;
                    }
                }
                fprintf(stderr, "[oneos-ios-hw] Battery changed -> cap=%u%% chg=%u ext=%u (pushed to %d)\n",
                        cur.capacity, cur.charging, cur.external, sent);
            }
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0) close(clients[i].fd);
    }
    close(listen_fd);
    vib_shutdown();
    return 0;
}
