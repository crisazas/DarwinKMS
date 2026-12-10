// SPDX-License-Identifier: GPL-3.0-or-later
// OneOS iDroid — Native Zero-Copy DRM/KMS + evdev Display & Input Bridge
//
// Connects directly to:
//  1. gpu-host's zero-copy display link (@idroid-display, kernel/display_link.h):
//     receives AHardwareBuffer RGBA_8888 swapchain frames + GPU sync fences and
//     scans them out to /dev/dri/card0 (DSI-1 OLED 120 Hz) via PRIME DMA-BUF + ADDFB2
//     (with automatic dumb-FB fallback if ADDFB2 is unsupported).
//  2. ikernel's panel link (127.0.0.1:27042, kernel/hostlink.h):
//     sends native multitouch (sec_touchscreen with CLOCK_MONOTONIC timestamps)
//     and hardware volume keys.
//  3. Exits cleanly on Vol+ + Vol- chord (>= 1500 ms) so oneos-ios-switch.sh
//     restores One UI instantaneously.

#define _GNU_SOURCE
#include <android/hardware_buffer.h>
#include <arpa/inet.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../../kernel/display_link.h"

/* Android native_handle_t layout (stable ABI from cutils/native_handle.h) */
typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[];
} native_handle_t;

extern const native_handle_t *AHardwareBuffer_getNativeHandle(const AHardwareBuffer *buffer);

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int s) {
    (void)s;
    g_stop = 1;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t now_ms(void) {
    return now_ns() / 1000000ULL;
}

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

/* ==================== DRM/KMS ==================== */

typedef struct {
    uint32_t handle;
    uint32_t fb_id;
    uint32_t pitch;
    uint64_t size;
    uint32_t *map;
} dumb_buf_t;

typedef struct {
    uint64_t id;
    AHardwareBuffer *ahb;
    uint32_t w, h, stride;
    uint32_t gem_handle;
    uint32_t fb_id;
    bool zero_copy;
} ahb_slot_t;

#define MAX_AHB_SLOTS 16

typedef struct {
    int fd;
    uint32_t conn_id;
    uint32_t crtc_id;
    struct drm_mode_modeinfo mode;
    uint32_t w, h;
    dumb_buf_t dumb[2];
    int dumb_idx;
    ahb_slot_t slots[MAX_AHB_SLOTS];
    int nslots;
} kms_t;

static int dumb_create(int fd, uint32_t w, uint32_t h, dumb_buf_t *b) {
    struct drm_mode_create_dumb creq = {0};
    creq.width = w;
    creq.height = h;
    creq.bpp = 32;
    if (xioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return -1;
    b->handle = creq.handle;
    b->pitch = creq.pitch;
    b->size = creq.size;

    struct drm_mode_fb_cmd fb = {0};
    fb.width = w;
    fb.height = h;
    fb.pitch = b->pitch;
    fb.bpp = 32;
    fb.depth = 24;
    fb.handle = b->handle;
    if (xioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) return -1;
    b->fb_id = fb.fb_id;

    struct drm_mode_map_dumb mreq = {.handle = b->handle};
    if (xioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return -1;
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    if (b->map == MAP_FAILED) { b->map = NULL; return -1; }
    memset(b->map, 0, b->size);
    return 0;
}

static void dumb_destroy(int fd, dumb_buf_t *b) {
    if (b->map) munmap(b->map, b->size);
    if (b->fb_id) xioctl(fd, DRM_IOCTL_MODE_RMFB, &b->fb_id);
    if (b->handle) {
        struct drm_mode_destroy_dumb dreq = {.handle = b->handle};
        xioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    memset(b, 0, sizeof(*b));
}

static void ahb_slots_clear(kms_t *k) {
    for (int i = 0; i < k->nslots; i++) {
        if (k->slots[i].fb_id) xioctl(k->fd, DRM_IOCTL_MODE_RMFB, &k->slots[i].fb_id);
        if (k->slots[i].gem_handle) {
            struct drm_gem_close gc = {.handle = k->slots[i].gem_handle};
            xioctl(k->fd, DRM_IOCTL_GEM_CLOSE, &gc);
        }
        if (k->slots[i].ahb) AHardwareBuffer_release(k->slots[i].ahb);
    }
    memset(k->slots, 0, sizeof(k->slots));
    k->nslots = 0;
}

static int kms_init(kms_t *k, const char *dev_path) {
    memset(k, 0, sizeof(*k));
    k->fd = open(dev_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (k->fd < 0) {
        perror("open /dev/dri/card0");
        return -1;
    }
    int master_ok = 0;
    for (int tries = 0; tries < 20; tries++) {
        if (xioctl(k->fd, DRM_IOCTL_SET_MASTER, NULL) == 0) {
            master_ok = 1;
            break;
        }
        usleep(50000);
    }
    if (!master_ok) {
        fprintf(stderr, "[oneos-ios-drm] ERROR: DRM_IOCTL_SET_MASTER failed (%s) — is SurfaceFlinger/composer still holding master?\n",
                strerror(errno));
        close(k->fd);
        k->fd = -1;
        return -1;
    }

    struct drm_mode_card_res res = {0};
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        perror("GETRESOURCES");
        return -1;
    }
    uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, sizeof(uint32_t));
    uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, sizeof(uint32_t));
    uint32_t *encs  = calloc(res.count_encoders ? res.count_encoders : 1, sizeof(uint32_t));
    uint32_t *fbs   = calloc(res.count_fbs ? res.count_fbs : 1, sizeof(uint32_t));
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.crtc_id_ptr      = (uint64_t)(uintptr_t)crtcs;
    res.encoder_id_ptr   = (uint64_t)(uintptr_t)encs;
    res.fb_id_ptr        = (uint64_t)(uintptr_t)fbs;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        free(conns); free(crtcs); free(encs); free(fbs);
        return -1;
    }

    int best_prio = -1;
    uint32_t best_conn = 0, best_crtc = 0;
    struct drm_mode_modeinfo best_mode = {0};

    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c = {.connector_id = conns[i]};
        if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) continue;
        if (c.connection != 1 || c.count_modes == 0) continue;
        if (c.connector_type == DRM_MODE_CONNECTOR_VIRTUAL ||
            c.connector_type == DRM_MODE_CONNECTOR_WRITEBACK) continue;

        struct drm_mode_modeinfo *modes = calloc(c.count_modes, sizeof(*modes));
        uint32_t *cencs = calloc(c.count_encoders ? c.count_encoders : 1, sizeof(uint32_t));
        uint32_t *props = calloc(c.count_props ? c.count_props : 1, sizeof(uint32_t));
        uint64_t *pvals = calloc(c.count_props ? c.count_props : 1, sizeof(uint64_t));
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)cencs;
        c.props_ptr = (uint64_t)(uintptr_t)props;
        c.prop_values_ptr = (uint64_t)(uintptr_t)pvals;
        if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) {
            free(modes); free(cencs); free(props); free(pvals);
            continue;
        }

        uint32_t crtc_id = 0;
        if (c.encoder_id) {
            struct drm_mode_get_encoder e = {.encoder_id = c.encoder_id};
            if (xioctl(k->fd, DRM_IOCTL_MODE_GETENCODER, &e) == 0 && e.crtc_id)
                crtc_id = e.crtc_id;
        }
        if (!crtc_id) {
            for (uint32_t ei = 0; ei < c.count_encoders && !crtc_id; ei++) {
                struct drm_mode_get_encoder e = {.encoder_id = cencs[ei]};
                if (xioctl(k->fd, DRM_IOCTL_MODE_GETENCODER, &e) == 0) {
                    for (uint32_t ci = 0; ci < res.count_crtcs; ci++) {
                        if (e.possible_crtcs & (1u << ci)) { crtc_id = crtcs[ci]; break; }
                    }
                }
            }
        }
        /* Prefer built-in DSI OLED panel for portrait iOS */
        int prio = (c.connector_type == DRM_MODE_CONNECTOR_DSI) ? 100 : 50;
        if (crtc_id && prio > best_prio) {
            best_prio = prio;
            best_conn = c.connector_id;
            best_crtc = crtc_id;
            /* First identify the preferred native resolution, then pick the highest
             * refresh rate at that native resolution (avoids picking non-native modes). */
            struct drm_mode_modeinfo pref = modes[0];
            for (uint32_t mi = 0; mi < c.count_modes; mi++) {
                if (modes[mi].type & DRM_MODE_TYPE_PREFERRED) {
                    pref = modes[mi];
                    break;
                }
            }
            best_mode = pref;
            for (uint32_t mi = 0; mi < c.count_modes; mi++) {
                if (modes[mi].hdisplay == pref.hdisplay &&
                    modes[mi].vdisplay == pref.vdisplay &&
                    modes[mi].vrefresh > best_mode.vrefresh) {
                    best_mode = modes[mi];
                }
            }
        }
        free(modes); free(cencs); free(props); free(pvals);
    }
    free(conns); free(crtcs); free(encs); free(fbs);

    if (!best_conn || !best_crtc) {
        fprintf(stderr, "[oneos-ios-drm] ERROR: no connected DRM output\n");
        return -1;
    }

    k->conn_id = best_conn;
    k->crtc_id = best_crtc;
    k->mode = best_mode;
    k->w = best_mode.hdisplay;
    k->h = best_mode.vdisplay;

    if (dumb_create(k->fd, k->w, k->h, &k->dumb[0]) < 0 ||
        dumb_create(k->fd, k->w, k->h, &k->dumb[1]) < 0) {
        fprintf(stderr, "[oneos-ios-drm] ERROR: dumb FB creation failed\n");
        return -1;
    }

    struct drm_mode_crtc crtc = {0};
    crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&k->conn_id;
    crtc.count_connectors = 1;
    crtc.crtc_id = k->crtc_id;
    crtc.fb_id = k->dumb[0].fb_id;
    crtc.mode_valid = 1;
    crtc.mode = k->mode;
    if (xioctl(k->fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
        perror("SETCRTC");
        return -1;
    }
    fprintf(stderr, "[oneos-ios-drm] Active DRM output: conn=%u crtc=%u mode=%ux%u@%uHz\n",
            k->conn_id, k->crtc_id, k->w, k->h, k->mode.vrefresh);
    return 0;
}

static int kms_flip_fb(kms_t *k, uint32_t fb_id, bool use_event) {
    struct drm_mode_crtc_page_flip pf = {0};
    pf.crtc_id = k->crtc_id;
    pf.fb_id = fb_id;
    pf.flags = use_event ? DRM_MODE_PAGE_FLIP_EVENT : 0;
    if (xioctl(k->fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
        return use_event ? 1 : 0; /* 1 = async event pending */
    }
    struct drm_mode_crtc crtc = {0};
    crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&k->conn_id;
    crtc.count_connectors = 1;
    crtc.crtc_id = k->crtc_id;
    crtc.fb_id = fb_id;
    crtc.mode_valid = 1;
    crtc.mode = k->mode;
    xioctl(k->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);

    struct drm_clip_rect clip = {0, 0, (unsigned short)k->w, (unsigned short)k->h};
    struct drm_mode_fb_dirty_cmd dirty = {0};
    dirty.fb_id = fb_id;
    dirty.num_clips = 1;
    dirty.clips_ptr = (uint64_t)(uintptr_t)&clip;
    xioctl(k->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
    return 0; /* synchronous fallback completed */
}

static void kms_present_fb(kms_t *k, uint32_t fb_id) {
    (void)kms_flip_fb(k, fb_id, false);
}

static void kms_close(kms_t *k) {
    if (k->fd >= 0) {
        ahb_slots_clear(k);
        dumb_destroy(k->fd, &k->dumb[0]);
        dumb_destroy(k->fd, &k->dumb[1]);
        xioctl(k->fd, DRM_IOCTL_DROP_MASTER, NULL);
        close(k->fd);
        k->fd = -1;
    }
}

static ahb_slot_t *kms_register_ahb(kms_t *k, uint64_t id, AHardwareBuffer *ahb) {
    AHardwareBuffer_Desc desc = {0};
    AHardwareBuffer_describe(ahb, &desc);

    ahb_slot_t *s = NULL;
    for (int i = 0; i < k->nslots; i++) {
        if (k->slots[i].id == id) { s = &k->slots[i]; break; }
    }
    if (!s) {
        if (k->nslots >= MAX_AHB_SLOTS) {
            fprintf(stderr, "[oneos-ios-drm] WARN: AHB slot table full\n");
            AHardwareBuffer_release(ahb);
            return NULL;
        }
        s = &k->slots[k->nslots++];
    } else {
        if (s->fb_id) xioctl(k->fd, DRM_IOCTL_MODE_RMFB, &s->fb_id);
        if (s->gem_handle) {
            struct drm_gem_close gc = {.handle = s->gem_handle};
            xioctl(k->fd, DRM_IOCTL_GEM_CLOSE, &gc);
        }
        if (s->ahb) AHardwareBuffer_release(s->ahb);
        memset(s, 0, sizeof(*s));
    }

    s->id = id;
    s->ahb = ahb;
    s->w = desc.width;
    s->h = desc.height;
    s->stride = desc.stride;

    const native_handle_t *nh = AHardwareBuffer_getNativeHandle(ahb);
    if (nh && nh->numFds >= 1 && nh->data[0] >= 0 && desc.width == k->w && desc.height == k->h) {
        struct drm_prime_handle prime = {.fd = nh->data[0]};
        if (xioctl(k->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) == 0) {
            s->gem_handle = prime.handle;
            struct drm_mode_fb_cmd2 cmd = {0};
            cmd.width = desc.width;
            cmd.height = desc.height;
            /* AIMAGE_FORMAT_RGBA_8888 (R,G,B,A) -> DRM_FORMAT_XBGR8888 (linear) */
            cmd.pixel_format = DRM_FORMAT_XBGR8888;
            cmd.handles[0] = prime.handle;
            cmd.pitches[0] = desc.stride * 4;
            cmd.offsets[0] = 0;
            if (xioctl(k->fd, DRM_IOCTL_MODE_ADDFB2, &cmd) == 0) {
                s->fb_id = cmd.fb_id;
                s->zero_copy = true;
                fprintf(stderr, "[oneos-ios-drm] Zero-copy linear PRIME FB id=%llu %ux%u stride=%u fb=%u\n",
                        (unsigned long long)id, desc.width, desc.height, desc.stride, s->fb_id);
                return s;
            }
            fprintf(stderr, "[oneos-ios-drm] Linear ADDFB2 failed (%s), falling back to CPU blit\n", strerror(errno));
        }
    }
    fprintf(stderr, "[oneos-ios-drm] Registered AHB id=%llu %ux%u stride=%u (fallback path)\n",
            (unsigned long long)id, desc.width, desc.height, desc.stride);
    return s;
}

static void kms_present_ahb(kms_t *k, ahb_slot_t *s) {
    if (s->zero_copy && s->fb_id) {
        kms_present_fb(k, s->fb_id);
        return;
    }
    /* Fallback: mmap DMA-BUF and convert RGBA -> XRGB into dumb FB */
    const native_handle_t *nh = AHardwareBuffer_getNativeHandle(s->ahb);
    if (!nh || nh->numFds < 1 || nh->data[0] < 0) return;
    size_t map_sz = (size_t)s->stride * s->h * 4;
    uint32_t *src = mmap(NULL, map_sz, PROT_READ, MAP_SHARED, nh->data[0], 0);
    if (src == MAP_FAILED) return;

    int back = 1 - k->dumb_idx;
    dumb_buf_t *db = &k->dumb[back];
    uint32_t dst_stride = db->pitch / 4;
    uint32_t cw = s->w < k->w ? s->w : k->w;
    uint32_t ch = s->h < k->h ? s->h : k->h;
    for (uint32_t y = 0; y < ch; y++) {
        const uint32_t *srow = &src[(size_t)y * s->stride];
        uint32_t *drow = &db->map[(size_t)y * dst_stride];
        for (uint32_t x = 0; x < cw; x++) {
            uint32_t p = srow[x];
            /* RGBA (R in low byte) -> XRGB (B in low byte) */
            drow[x] = ((p & 0x000000FFu) << 16) | (p & 0x0000FF00u) | ((p & 0x00FF0000u) >> 16);
        }
    }
    munmap(src, map_sz);
    kms_present_fb(k, db->fb_id);
    k->dumb_idx = back;
}

/* ==================== @idroid-display listener ==================== */

static int display_listen(void) {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    size_t n = strlen(IDROID_DISPLAY_LINK_NAME);
    memcpy(sa.sun_path + 1, IDROID_DISPLAY_LINK_NAME, n);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
    if (bind(fd, (struct sockaddr *)&sa, len) < 0) {
        perror("bind @idroid-display");
        close(fd);
        return -1;
    }
    if (listen(fd, 4) < 0) {
        perror("listen @idroid-display");
        close(fd);
        return -1;
    }
    return fd;
}

static void display_send_pkt(int fd, uint32_t magic, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (fd < 0) return;
    struct DisplayPacket p = {magic, a, b, c, d};
    send(fd, &p, sizeof(p), MSG_NOSIGNAL);
}

/* ==================== hostlink TCP client (touch + keys) ==================== */

static int hostlink_connect(const char *host, int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    /* Tell ikernel not to send GPU-rendered frames over TCP ('IDNP', 1) */
    uint32_t idnp[5] = {0x504e4449u, 1u, 0u, 0u, 0u};
    send(fd, idnp, sizeof(idnp), MSG_NOSIGNAL);
    fprintf(stderr, "[oneos-ios-drm] Connected hostlink %s:%d\n", host, port);
    return fd;
}

static void hostlink_send_time(int fd, uint64_t tns) {
    if (fd < 0) return;
    uint32_t pkt[5];
    pkt[0] = 0x4d544449u; /* 'IDTM' */
    pkt[1] = (uint32_t)(tns & 0xFFFFFFFFu);
    pkt[2] = (uint32_t)(tns >> 32);
    pkt[3] = 0;
    pkt[4] = 0;
    send(fd, pkt, sizeof(pkt), MSG_NOSIGNAL);
}

static void hostlink_send_touch(int fd, uint32_t finger, uint32_t phase, float x, float y) {
    if (fd < 0) return;
    if (x < 0.0f) x = 0.0f; else if (x > 1.0f) x = 1.0f;
    if (y < 0.0f) y = 0.0f; else if (y > 1.0f) y = 1.0f;
    uint32_t pkt[5];
    pkt[0] = 0x43544449u; /* 'IDTC' */
    pkt[1] = finger;
    pkt[2] = phase;
    memcpy(&pkt[3], &x, 4);
    memcpy(&pkt[4], &y, 4);
    send(fd, pkt, sizeof(pkt), MSG_NOSIGNAL);
}

static void hostlink_send_key(int fd, uint32_t page, uint32_t usage, uint32_t down) {
    if (fd < 0) return;
    uint32_t pkt[5] = {0x594b4449u /* 'IDKY' */, page, usage, down, 0};
    send(fd, pkt, sizeof(pkt), MSG_NOSIGNAL);
}

/* ==================== evdev input ==================== */

#define MAX_EVDEVS 24
#define MAX_SLOTS  10

typedef enum { EV_NONE = 0, EV_TOUCH, EV_KEYS } ev_kind_t;

typedef struct {
    int fd;
    ev_kind_t kind;
    int32_t min_x, max_x, min_y, max_y;
    int slot;
    int32_t tid[MAX_SLOTS];
    int32_t prev_tid[MAX_SLOTS];
    int32_t x[MAX_SLOTS];
    int32_t y[MAX_SLOTS];
    bool dirty[MAX_SLOTS];
} ev_dev_t;

static bool test_bit(const uint8_t *bits, int bit) {
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static int touch_name_prio(const char *name, const char *wanted) {
    if (wanted && *wanted && strcasestr(name, wanted)) return 100;
    if (strcasestr(name, "sec_touchscreen")) return 90;
    if (strcasestr(name, "virtual") || strcasestr(name, "uinput")) return 1;
    if (strcasestr(name, "touch") || strcasestr(name, "fts") || strcasestr(name, "goodix")) return 50;
    return 10;
}

static int open_evdevs(ev_dev_t *devs, int max_n) {
    const char *wanted_touch = getenv("ONEOS_TOUCH_NAME");
    int count = 0;
    int best_touch_idx = -1;
    int best_touch_prio = -1;

    for (int i = 0; i < 32 && count < max_n; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        char name[128] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        uint8_t evbits[(EV_MAX + 7) / 8] = {0};
        uint8_t keybits[(KEY_MAX + 7) / 8] = {0};
        uint8_t absbits[(ABS_MAX + 7) / 8] = {0};
        ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);

        ev_kind_t kind = EV_NONE;
        if (test_bit(evbits, EV_ABS) && test_bit(absbits, ABS_MT_POSITION_X)) {
            kind = EV_TOUCH;
        } else if (test_bit(evbits, EV_KEY) &&
                   (test_bit(keybits, KEY_VOLUMEUP) || test_bit(keybits, KEY_VOLUMEDOWN))) {
            kind = EV_KEYS;
        }
        if (kind == EV_NONE) { close(fd); continue; }

        /* Keep at most one primary touchscreen so virtual/duplicate TSP nodes never double-fire. */
        ev_dev_t *e = NULL;
        if (kind == EV_TOUCH) {
            int prio = touch_name_prio(name, wanted_touch);
            if (best_touch_idx >= 0) {
                if (prio <= best_touch_prio) {
                    fprintf(stderr, "[oneos-ios-drm] Skipping extra touch %s: '%s'\n", path, name);
                    close(fd);
                    continue;
                }
                close(devs[best_touch_idx].fd);
                e = &devs[best_touch_idx];
                best_touch_prio = prio;
            } else {
                best_touch_idx = count;
                best_touch_prio = prio;
                e = &devs[count++];
            }
        } else {
            e = &devs[count++];
        }

        memset(e, 0, sizeof(*e));
        e->fd = fd;
        e->kind = kind;
        for (int s = 0; s < MAX_SLOTS; s++) { e->tid[s] = -1; e->prev_tid[s] = -1; }
        if (kind == EV_TOUCH) {
            struct input_absinfo ax = {0}, ay = {0};
            ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
            ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
            e->min_x = ax.minimum; e->max_x = ax.maximum > ax.minimum ? ax.maximum : 1079;
            e->min_y = ay.minimum; e->max_y = ay.maximum > ay.minimum ? ay.maximum : 2339;
        }
        fprintf(stderr, "[oneos-ios-drm] Input %s: '%s' kind=%d\n", path, name, kind);
    }
    return count;
}

int main(int argc, char **argv) {
    const char *drm_dev = "/dev/dri/card0";
    int panel_port = 27042;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--drm") && i + 1 < argc) drm_dev = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) panel_port = atoi(argv[++i]);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    kms_t kms;
    if (kms_init(&kms, drm_dev) < 0) return 1;

    int listen_fd = display_listen();
    if (listen_fd < 0) { kms_close(&kms); return 1; }
    fprintf(stderr, "[oneos-ios-drm] Listening on @%s\n", IDROID_DISPLAY_LINK_NAME);

    ev_dev_t evdevs[MAX_EVDEVS];
    int nev = open_evdevs(evdevs, MAX_EVDEVS);

    int disp_fd = -1;
    int host_fd = -1;
    uint32_t shown_seq = 0;
    uint32_t inflight_seq = 0;
    bool flip_pending = false;
    uint64_t flip_sent_ms = 0;
    ahb_slot_t *queued_slot = NULL;
    uint32_t queued_seq = 0;
    uint64_t last_host_try = 0;
    bool vol_up = false, vol_down = false, chord_active = false;
    uint64_t chord_start = 0;
    uint64_t frames = 0, fps_t0 = now_ms();

    while (!g_stop) {
        uint64_t tnow = now_ms();
        if (host_fd < 0 && tnow - last_host_try >= 500) {
            last_host_try = tnow;
            host_fd = hostlink_connect("127.0.0.1", panel_port);
        }

        struct pollfd pfds[MAX_EVDEVS + 4];
        int np = 0;
        int idx_listen = np; pfds[np++] = (struct pollfd){listen_fd, POLLIN, 0};
        int idx_drm = -1;
        if (flip_pending) { idx_drm = np; pfds[np++] = (struct pollfd){kms.fd, POLLIN, 0}; }
        int idx_disp = -1;
        if (disp_fd >= 0) { idx_disp = np; pfds[np++] = (struct pollfd){disp_fd, POLLIN, 0}; }
        int idx_host = -1;
        if (host_fd >= 0) { idx_host = np; pfds[np++] = (struct pollfd){host_fd, POLLIN, 0}; }
        int ev_base = np;
        for (int i = 0; i < nev; i++) pfds[np++] = (struct pollfd){evdevs[i].fd, POLLIN, 0};

        int rc = poll(pfds, (nfds_t)np, 50);
        if (rc < 0 && errno != EINTR) break;

        /* Handle DRM page-flip completion event (or watchdog recovery if an event is lost) */
        bool flip_done = false;
        if (idx_drm >= 0 && (pfds[idx_drm].revents & (POLLIN | POLLERR | POLLHUP))) {
            char evbuf[256];
            ssize_t r = read(kms.fd, evbuf, sizeof(evbuf));
            if (r > 0) {
                flip_done = true;
            } else if (r < 0 && errno != EAGAIN && errno != EINTR) {
                fprintf(stderr, "[oneos-ios-drm] WARN: DRM event read failed (%s), resetting flip_pending\n", strerror(errno));
                flip_done = true;
            } else if (pfds[idx_drm].revents & (POLLERR | POLLHUP)) {
                flip_done = true;
            }
        } else if (flip_pending && (now_ms() - flip_sent_ms >= 500)) {
            fprintf(stderr, "[oneos-ios-drm] WARN: DRM page-flip event timeout (>500 ms), recovering\n");
            flip_done = true;
        }
        if (flip_done) {
            flip_pending = false;
            if (shown_seq) display_send_pkt(disp_fd, kDisplayReleased, shown_seq, 0, 0, 0);
            shown_seq = inflight_seq;
            inflight_seq = 0;
            frames++;
            uint64_t t = now_ms();
            if (t - fps_t0 >= 2000) {
                fprintf(stderr, "[oneos-ios-drm] %.1f fps (%llu frames, async_flip=1)\n",
                        frames * 1000.0 / (t - fps_t0), (unsigned long long)frames);
                frames = 0;
                fps_t0 = t;
            }
            if (queued_slot) {
                ahb_slot_t *qs = queued_slot;
                uint32_t qseq = queued_seq;
                queued_slot = NULL;
                queued_seq = 0;
                if (qs->zero_copy && qs->fb_id) {
                    if (kms_flip_fb(&kms, qs->fb_id, true) == 1) {
                        flip_pending = true;
                        flip_sent_ms = now_ms();
                        inflight_seq = qseq;
                    } else {
                        if (shown_seq) display_send_pkt(disp_fd, kDisplayReleased, shown_seq, 0, 0, 0);
                        shown_seq = qseq;
                        frames++;
                    }
                } else {
                    kms_present_ahb(&kms, qs);
                    if (shown_seq) display_send_pkt(disp_fd, kDisplayReleased, shown_seq, 0, 0, 0);
                    shown_seq = qseq;
                    frames++;
                }
            }
        }

        /* Accept @idroid-display connection from gpu-host's display-relay (non-blocking!) */
        if (pfds[idx_listen].revents & POLLIN) {
            int c = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (c >= 0) {
                if (disp_fd >= 0) { close(disp_fd); ahb_slots_clear(&kms); shown_seq = 0; inflight_seq = 0; queued_slot = NULL; queued_seq = 0; flip_pending = false; }
                disp_fd = c;
                display_send_pkt(disp_fd, kDisplayShowing, 1, 0, 0, 0);
                fprintf(stderr, "[oneos-ios-drm] Connected @idroid-display client\n");
            }
        }

        /* Handle zero-copy GPU frames from @idroid-display */
        if (idx_disp >= 0 && (pfds[idx_disp].revents & (POLLIN | POLLERR | POLLHUP))) {
            struct DisplayPacket p = {0};
            struct iovec iov = {&p, sizeof(p)};
            char cbuf[CMSG_SPACE(sizeof(int) * 4)] = {0};
            struct msghdr msg = {0};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cbuf;
            msg.msg_controllen = sizeof(cbuf);
            ssize_t n = recvmsg(disp_fd, &msg, MSG_CMSG_CLOEXEC);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                /* Spurious wakeup on non-blocking socket; keep looping. */
            } else {
                int fence_fd = -1;
                for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
                    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                        memcpy(&fence_fd, CMSG_DATA(cm), sizeof(int));
                    }
                }
                if (n != (ssize_t)sizeof(p)) {
                    if (fence_fd >= 0) close(fence_fd);
                    fprintf(stderr, "[oneos-ios-drm] @idroid-display disconnected\n");
                    close(disp_fd);
                    disp_fd = -1;
                    ahb_slots_clear(&kms);
                    shown_seq = 0; inflight_seq = 0; queued_slot = NULL; queued_seq = 0; flip_pending = false;
                } else if (p.magic == kDisplayBuffer) {
                    if (fence_fd >= 0) close(fence_fd);
                    uint64_t id = (uint64_t)p.a | ((uint64_t)p.b << 32);
                    /* Bounded wait for the follow-up AHardwareBuffer handle message so a stalled
                     * peer can never freeze the main DRM/touch loop indefinitely. */
                    struct pollfd bp = {disp_fd, POLLIN, 0};
                    AHardwareBuffer *ahb = NULL;
                    if (poll(&bp, 1, 500) > 0 && (bp.revents & POLLIN) &&
                        AHardwareBuffer_recvHandleFromUnixSocket(disp_fd, &ahb) == 0 && ahb) {
                        kms_register_ahb(&kms, id, ahb);
                    } else {
                        fprintf(stderr, "[oneos-ios-drm] AHardwareBuffer_recvHandleFromUnixSocket timed out or failed\n");
                    }
                } else if (p.magic == kDisplayFrame) {
                    uint64_t id = (uint64_t)p.a | ((uint64_t)p.b << 32);
                    uint32_t seq = p.c;
                    if (fence_fd >= 0) {
                        struct pollfd fp = {fence_fd, POLLIN, 0};
                        poll(&fp, 1, 200);
                        close(fence_fd);
                    }
                    ahb_slot_t *s = NULL;
                    for (int i = 0; i < kms.nslots; i++) {
                        if (kms.slots[i].id == id) { s = &kms.slots[i]; break; }
                    }
                    if (s) {
                        if (flip_pending) {
                            if (queued_seq) display_send_pkt(disp_fd, kDisplayReleased, queued_seq, 0, 0, 0);
                            queued_slot = s;
                            queued_seq = seq;
                        } else if (s->zero_copy && s->fb_id) {
                            if (kms_flip_fb(&kms, s->fb_id, true) == 1) {
                                flip_pending = true;
                                flip_sent_ms = now_ms();
                                inflight_seq = seq;
                            } else {
                                if (shown_seq) display_send_pkt(disp_fd, kDisplayReleased, shown_seq, 0, 0, 0);
                                shown_seq = seq;
                                frames++;
                            }
                        } else {
                            kms_present_ahb(&kms, s);
                            if (shown_seq) display_send_pkt(disp_fd, kDisplayReleased, shown_seq, 0, 0, 0);
                            shown_seq = seq;
                            frames++;
                        }
                    } else {
                        display_send_pkt(disp_fd, kDisplayReleased, seq, 0, 0, 0);
                    }
                } else {
                    if (fence_fd >= 0) close(fence_fd);
                }
            }
        }

        /* Drain incoming hostlink messages (e.g. IDPW) so TCP buffer never stalls */
        if (idx_host >= 0 && (pfds[idx_host].revents & (POLLIN | POLLERR | POLLHUP))) {
            uint8_t drain[4096];
            ssize_t r = recv(host_fd, drain, sizeof(drain), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                close(host_fd);
                host_fd = -1;
            }
        }

        /* Process evdev touch and hardware keys */
        for (int i = 0; i < nev; i++) {
            if (!(pfds[ev_base + i].revents & POLLIN)) continue;
            ev_dev_t *e = &evdevs[i];
            struct input_event ev;
            while (read(e->fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (e->kind == EV_KEYS && ev.type == EV_KEY) {
                    if (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN) {
                        bool down = (ev.value != 0);
                        if (ev.code == KEY_VOLUMEUP) vol_up = down;
                        else vol_down = down;

                        if (vol_up && vol_down) {
                            /* Entering One UI escape chord: release any held volume key in iOS
                             * and suppress further volume events until both keys are released. */
                            if (!chord_active) {
                                hostlink_send_key(host_fd, 0x0C, 0xE9, 0);
                                hostlink_send_key(host_fd, 0x0C, 0xEA, 0);
                                chord_active = true;
                                chord_start = now_ms();
                            }
                        } else if (chord_active) {
                            chord_start = 0;
                            if (!vol_up && !vol_down) chord_active = false;
                        } else {
                            uint32_t usage = (ev.code == KEY_VOLUMEUP) ? 0xE9u : 0xEAu;
                            hostlink_send_key(host_fd, 0x0C, usage, down ? 1u : 0u);
                        }
                    } else if (ev.code == KEY_POWER) {
                        hostlink_send_key(host_fd, 0x0C, 0x30, ev.value ? 1 : 0);
                    }
                } else if (e->kind == EV_TOUCH) {
                    if (ev.type == EV_ABS) {
                        if (ev.code == ABS_MT_SLOT && ev.value >= 0 && ev.value < MAX_SLOTS) {
                            e->slot = ev.value;
                        } else if (ev.code == ABS_MT_TRACKING_ID) {
                            e->tid[e->slot] = ev.value;
                            e->dirty[e->slot] = true;
                        } else if (ev.code == ABS_MT_POSITION_X) {
                            e->x[e->slot] = ev.value;
                            e->dirty[e->slot] = true;
                        } else if (ev.code == ABS_MT_POSITION_Y) {
                            e->y[e->slot] = ev.value;
                            e->dirty[e->slot] = true;
                        }
                    } else if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                        /* Input queue overflow: release all active fingers and resync slots so
                         * touches can never get stuck down. */
                        hostlink_send_time(host_fd, now_ns());
                        float dx = (float)(e->max_x - e->min_x);
                        float dy = (float)(e->max_y - e->min_y);
                        for (int s = 0; s < MAX_SLOTS; s++) {
                            if (e->prev_tid[s] >= 0) {
                                float nx = (float)(e->x[s] - e->min_x) / (dx > 0 ? dx : 1.0f);
                                float ny = (float)(e->y[s] - e->min_y) / (dy > 0 ? dy : 1.0f);
                                hostlink_send_touch(host_fd, (uint32_t)s, 2 /* up */, nx, ny);
                            }
                            e->tid[s] = -1;
                            e->prev_tid[s] = -1;
                            e->dirty[s] = false;
                        }
                        e->slot = 0;
                    } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        bool any = false;
                        for (int s = 0; s < MAX_SLOTS; s++) {
                            if (e->dirty[s]) { any = true; break; }
                        }
                        if (any) {
                            hostlink_send_time(host_fd, now_ns());
                            float dx = (float)(e->max_x - e->min_x);
                            float dy = (float)(e->max_y - e->min_y);
                            for (int s = 0; s < MAX_SLOTS; s++) {
                                if (!e->dirty[s]) continue;
                                e->dirty[s] = false;
                                float nx = (float)(e->x[s] - e->min_x) / (dx > 0 ? dx : 1.0f);
                                float ny = (float)(e->y[s] - e->min_y) / (dy > 0 ? dy : 1.0f);
                                if (e->prev_tid[s] < 0 && e->tid[s] >= 0) {
                                    /* Snap rim touches on DOWN so iOS recognizes edge swipes
                                     * (Home bar, Back from left edge, Control/Notification Center). */
                                    float sx = nx, sy = ny;
                                    if (sy >= 0.965f) sy = 0.998f;
                                    else if (sy <= 0.035f) sy = 0.002f;
                                    if (sx <= 0.035f) sx = 0.002f;
                                    else if (sx >= 0.965f) sx = 0.998f;
                                    hostlink_send_touch(host_fd, (uint32_t)s, 0 /* down */, sx, sy);
                                } else if (e->prev_tid[s] >= 0 && e->tid[s] < 0) {
                                    hostlink_send_touch(host_fd, (uint32_t)s, 2 /* up */, nx, ny);
                                } else if (e->tid[s] >= 0) {
                                    hostlink_send_touch(host_fd, (uint32_t)s, 1 /* move */, nx, ny);
                                }
                                e->prev_tid[s] = e->tid[s];
                            }
                        }
                    }
                }
            }
        }

        if (chord_start && (now_ms() - chord_start >= 1500)) {
            fprintf(stderr, "[oneos-ios-drm] Vol+ + Vol- held 1.5s -> returning to One UI\n");
            g_stop = 1;
        }
    }

    if (disp_fd >= 0) {
        display_send_pkt(disp_fd, kDisplayShowing, 0, 0, 0, 0);
        close(disp_fd);
    }
    if (host_fd >= 0) close(host_fd);
    close(listen_fd);
    for (int i = 0; i < nev; i++) close(evdevs[i].fd);
    kms_close(&kms);
    return 0;
}
