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
#include "drm_util.h"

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

static int xioctl_warn(int fd, unsigned long req, void *arg, const char *label) {
    int r = xioctl(fd, req, arg);
    if (r < 0) {
        fprintf(stderr, "[oneos-ios-drm] WARN: %s failed (%s)\n", label, strerror(errno));
    }
    return r;
}

static void send_pkt_checked(int fd, const void *buf, size_t len, const char *label) {
    if (fd < 0) return;
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EPIPE && errno != ECONNRESET) {
        fprintf(stderr, "[oneos-ios-drm] WARN: %s send failed (%s)\n", label, strerror(errno));
    } else if (n >= 0 && (size_t)n != len) {
        fprintf(stderr, "[oneos-ios-drm] WARN: %s short send (%zd/%zu)\n", label, n, len);
    }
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
    uint32_t crtc_idx;
    uint32_t plane_id;
    uint32_t mode_blob_id;
    /* Atomic KMS property IDs (0 if unavailable) */
    bool atomic;
    bool use_in_fence;
    bool supports_ubwc_mod;
    uint32_t prop_conn_crtc_id;
    uint32_t prop_crtc_active;
    uint32_t prop_crtc_mode_id;
    uint32_t prop_plane_fb_id;
    uint32_t prop_plane_crtc_id;
    uint32_t prop_plane_src_x, prop_plane_src_y, prop_plane_src_w, prop_plane_src_h;
    uint32_t prop_plane_crtc_x, prop_plane_crtc_y, prop_plane_crtc_w, prop_plane_crtc_h;
    uint32_t prop_plane_in_fence_fd;
    struct drm_mode_modeinfo mode;
    struct drm_mode_modeinfo alt_mode;
    bool has_alt_mode;
    uint32_t w, h;
    dumb_buf_t dumb[2];
    int dumb_idx;
    ahb_slot_t slots[MAX_AHB_SLOTS];
    int nslots;
} kms_t;

/* Look up a DRM property by name.
 * Returns 0 on match (*prop_id_out set), -ENOENT if absent, or -errno (< 0) on ioctl/alloc failure. */
static int drm_find_prop(int fd, uint32_t obj_id, uint32_t obj_type,
                         const char *want, uint32_t *prop_id_out, uint64_t *val_out) {
    if (!prop_id_out || !want) return -EINVAL;
    *prop_id_out = 0;
    struct drm_mode_obj_get_properties op = {.obj_id = obj_id, .obj_type = obj_type};
    if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op) < 0) return -errno;
    if (!op.count_props) return -ENOENT;
    uint32_t *pids = calloc(op.count_props, sizeof(uint32_t));
    uint64_t *pvals = calloc(op.count_props, sizeof(uint64_t));
    if (!pids || !pvals) {
        fprintf(stderr, "[oneos-ios-drm] WARN: drm_find_prop(%s) allocation failed\n", want);
        free(pids);
        free(pvals);
        return -ENOMEM;
    }
    int rc = -ENOENT;
    op.props_ptr = (uint64_t)(uintptr_t)pids;
    op.prop_values_ptr = (uint64_t)(uintptr_t)pvals;
    if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op) < 0) {
        rc = -errno;
    } else {
        for (uint32_t i = 0; i < op.count_props; i++) {
            struct drm_mode_get_property gp = {.prop_id = pids[i]};
            if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) == 0 && !strcmp(gp.name, want)) {
                *prop_id_out = pids[i];
                if (val_out) *val_out = pvals[i];
                rc = 0;
                break;
            }
        }
    }
    free(pids);
    free(pvals);
    return rc;
}

static bool drm_plane_has_modifier(int fd, uint32_t plane_id, uint64_t want_mod) {
    uint32_t prop_id = 0;
    uint64_t blob_id = 0;
    if (drm_find_prop(fd, plane_id, DRM_MODE_OBJECT_PLANE, "IN_FORMATS", &prop_id, &blob_id) != 0 || !blob_id)
        return false;
    struct drm_mode_get_blob blob = {.blob_id = (uint32_t)blob_id};
    if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &blob) < 0 || blob.length < sizeof(struct drm_format_modifier_blob))
        return false;
    uint32_t alloc_len = blob.length;
    uint8_t *buf = calloc(1, alloc_len);
    if (!buf) return false;
    blob.data = (uint64_t)(uintptr_t)buf;
    bool hit = false;
    if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &blob) == 0 &&
        blob.length >= sizeof(struct drm_format_modifier_blob)) {
        uint32_t valid_len = blob.length < alloc_len ? blob.length : alloc_len;
        struct drm_format_modifier_blob *hdr = (struct drm_format_modifier_blob *)buf;
        if (hdr->modifiers_offset <= valid_len &&
            (uint64_t)hdr->count_modifiers * sizeof(struct drm_format_modifier) <=
                (uint64_t)(valid_len - hdr->modifiers_offset)) {
            struct drm_format_modifier *mods = (struct drm_format_modifier *)(buf + hdr->modifiers_offset);
            for (uint32_t m = 0; m < hdr->count_modifiers; m++) {
                if (mods[m].modifier == want_mod) { hit = true; break; }
            }
        }
    }
    free(buf);
    return hit;
}

/* Validate and wake a Qualcomm SDE connector left in LP1 (AOD/doze) before modeset.
 * Uses TEST_ONLY before committing ON (technique from akshaynexus/OneiOS #202, MIT). */
static void drm_wake_qcom_lp1(int fd, uint32_t conn_id) {
    uint32_t prop_id = 0;
    uint64_t cur_val = 0;
    int prc = drm_find_prop(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "lp", &prop_id, &cur_val);
    if (prc != 0) {
        if (prc != -ENOENT)
            fprintf(stderr, "[oneos-ios-drm] WARN: querying connector 'lp' prop failed (%s)\n", strerror(-prc));
        return;
    }

    struct drm_mode_get_property gp = {.prop_id = prop_id};
    if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) < 0) return;
    if (!(gp.flags & DRM_MODE_PROP_ENUM) || (gp.flags & DRM_MODE_PROP_IMMUTABLE)) return;
    if (gp.count_enum_blobs < 2 || gp.count_enum_blobs > 16) return;

    struct drm_mode_property_enum enums[16];
    memset(enums, 0, sizeof(enums));
    gp.enum_blob_ptr = (uint64_t)(uintptr_t)enums;
    if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) < 0) return;

    bool has_on = false, has_lp1 = false;
    uint64_t val_on = 0, val_lp1 = 0;
    for (uint32_t i = 0; i < gp.count_enum_blobs && i < 16; i++) {
        if (strcmp(enums[i].name, "ON") == 0) { has_on = true; val_on = enums[i].value; }
        else if (strcmp(enums[i].name, "LP1") == 0) { has_lp1 = true; val_lp1 = enums[i].value; }
    }
    if (!has_on || !has_lp1 || val_on == val_lp1) return;
    if (cur_val != val_lp1) return;

    uint32_t obj = conn_id, cnt = 1, pid = prop_id;
    uint64_t val = val_on;
    struct drm_mode_atomic req = {0};
    req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY;
    req.count_objs = 1;
    req.objs_ptr = (uint64_t)(uintptr_t)&obj;
    req.count_props_ptr = (uint64_t)(uintptr_t)&cnt;
    req.props_ptr = (uint64_t)(uintptr_t)&pid;
    req.prop_values_ptr = (uint64_t)(uintptr_t)&val;
    if (xioctl(fd, DRM_IOCTL_MODE_ATOMIC, &req) < 0) {
        fprintf(stderr, "[oneos-ios-drm] WARN: Qualcomm lp LP1->ON TEST_ONLY rejected (%s)\n", strerror(errno));
        return;
    }
    req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
    if (xioctl(fd, DRM_IOCTL_MODE_ATOMIC, &req) == 0) {
        fprintf(stderr, "[oneos-ios-drm] Woke Qualcomm SDE connector from LP1 -> ON (atomic)\n");
    } else {
        fprintf(stderr, "[oneos-ios-drm] WARN: Qualcomm lp LP1->ON commit failed (%s)\n", strerror(errno));
    }
}

static int kms_atomic_init(kms_t *k) {
    struct drm_set_client_cap cap_u = {DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1};
    struct drm_set_client_cap cap_a = {DRM_CLIENT_CAP_ATOMIC, 1};
    if (xioctl(k->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap_u) < 0 ||
        xioctl(k->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap_a) < 0) {
        return -1;
    }

    drm_wake_qcom_lp1(k->fd, k->conn_id);

    struct drm_mode_get_plane_res pr = {0};
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) < 0 || !pr.count_planes) return -1;
    uint32_t *planes = calloc(pr.count_planes, sizeof(uint32_t));
    if (!planes) return -1;
    pr.plane_id_ptr = (uint64_t)(uintptr_t)planes;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) < 0) { free(planes); return -1; }

    uint32_t best_plane = 0;
    for (uint32_t i = 0; i < pr.count_planes; i++) {
        struct drm_mode_get_plane pl = {.plane_id = planes[i]};
        if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANE, &pl) < 0) continue;
        if (!(pl.possible_crtcs & (1u << k->crtc_idx))) continue;
        uint32_t ptype_prop = 0;
        uint64_t ptype = 0;
        if (drm_find_prop(k->fd, pl.plane_id, DRM_MODE_OBJECT_PLANE, "type", &ptype_prop, &ptype) != 0) continue;
        if (ptype != ONEOS_DRM_PLANE_TYPE_PRIMARY) continue;
        if (!best_plane || pl.crtc_id == k->crtc_id) {
            best_plane = pl.plane_id;
            if (pl.crtc_id == k->crtc_id) break;
        }
    }
    free(planes);
    if (!best_plane) return -1;

    k->plane_id = best_plane;
    (void)drm_find_prop(k->fd, k->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", &k->prop_conn_crtc_id, NULL);
    (void)drm_find_prop(k->fd, k->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", &k->prop_crtc_active, NULL);
    (void)drm_find_prop(k->fd, k->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", &k->prop_crtc_mode_id, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", &k->prop_plane_fb_id, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID", &k->prop_plane_crtc_id, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X", &k->prop_plane_src_x, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y", &k->prop_plane_src_y, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W", &k->prop_plane_src_w, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H", &k->prop_plane_src_h, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X", &k->prop_plane_crtc_x, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y", &k->prop_plane_crtc_y, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W", &k->prop_plane_crtc_w, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H", &k->prop_plane_crtc_h, NULL);
    (void)drm_find_prop(k->fd, k->plane_id, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD", &k->prop_plane_in_fence_fd, NULL);

    if (!k->prop_conn_crtc_id || !k->prop_crtc_active || !k->prop_crtc_mode_id ||
        !k->prop_plane_fb_id || !k->prop_plane_crtc_id ||
        !k->prop_plane_src_w || !k->prop_plane_src_h ||
        !k->prop_plane_crtc_w || !k->prop_plane_crtc_h) {
        return -1;
    }

    /* Check whether the primary plane advertises QCOM UBWC in IN_FORMATS. */
    k->supports_ubwc_mod = drm_plane_has_modifier(k->fd, k->plane_id, ONEOS_DRM_MOD_QCOM_COMPRESSED);

    /* Force a real panel timing transition (e.g. 60Hz -> 120Hz) if an alternate refresh
     * mode exists at the same resolution, so Qualcomm SDE / Samsung LTPO panels always
     * execute dsi_panel_switch_mode() even if DRM's cached MODE_ID already matched 120Hz
     * while the DDI was still idling at 30HS/60HS. */
    if (k->has_alt_mode) {
        struct drm_mode_create_blob alt_cb = {
            .data = (uint64_t)(uintptr_t)&k->alt_mode,
            .length = sizeof(k->alt_mode),
        };
        if (xioctl(k->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &alt_cb) == 0) {
            uint32_t a_objs[3] = {k->conn_id, k->crtc_id, k->plane_id};
            uint32_t a_counts[3] = {1, 2, 10};
            uint32_t a_props[13] = {
                k->prop_conn_crtc_id,
                k->prop_crtc_active, k->prop_crtc_mode_id,
                k->prop_plane_crtc_id, k->prop_plane_fb_id,
                k->prop_plane_src_x, k->prop_plane_src_y, k->prop_plane_src_w, k->prop_plane_src_h,
                k->prop_plane_crtc_x, k->prop_plane_crtc_y, k->prop_plane_crtc_w, k->prop_plane_crtc_h,
            };
            uint64_t a_vals[13] = {
                k->crtc_id,
                1, alt_cb.blob_id,
                k->crtc_id, k->dumb[0].fb_id,
                0, 0, (uint64_t)k->w << 16, (uint64_t)k->h << 16,
                0, 0, k->w, k->h,
            };
            struct drm_mode_atomic areq = {0};
            areq.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
            areq.count_objs = 3;
            areq.objs_ptr = (uint64_t)(uintptr_t)a_objs;
            areq.count_props_ptr = (uint64_t)(uintptr_t)a_counts;
            areq.props_ptr = (uint64_t)(uintptr_t)a_props;
            areq.prop_values_ptr = (uint64_t)(uintptr_t)a_vals;
            if (xioctl(k->fd, DRM_IOCTL_MODE_ATOMIC, &areq) < 0) {
                fprintf(stderr, "[oneos-ios-drm] WARN: alt-mode timing transition (%uHz) failed (%s)\n",
                        k->alt_mode.vrefresh, strerror(errno));
            }
            struct drm_mode_destroy_blob adb = {.blob_id = alt_cb.blob_id};
            xioctl_warn(k->fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &adb, "DESTROYPROPBLOB(alt_mode)");
        }
    }

    struct drm_mode_create_blob cb = {
        .data = (uint64_t)(uintptr_t)&k->mode,
        .length = sizeof(k->mode),
    };
    if (xioctl(k->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &cb) < 0) return -1;
    k->mode_blob_id = cb.blob_id;

    uint32_t objs[3] = {k->conn_id, k->crtc_id, k->plane_id};
    uint32_t counts[3] = {1, 2, 10};
    uint32_t props[13] = {
        k->prop_conn_crtc_id,
        k->prop_crtc_active, k->prop_crtc_mode_id,
        k->prop_plane_crtc_id, k->prop_plane_fb_id,
        k->prop_plane_src_x, k->prop_plane_src_y, k->prop_plane_src_w, k->prop_plane_src_h,
        k->prop_plane_crtc_x, k->prop_plane_crtc_y, k->prop_plane_crtc_w, k->prop_plane_crtc_h,
    };
    uint64_t vals[13] = {
        k->crtc_id,
        1, k->mode_blob_id,
        k->crtc_id, k->dumb[0].fb_id,
        0, 0, (uint64_t)k->w << 16, (uint64_t)k->h << 16,
        0, 0, k->w, k->h,
    };
    struct drm_mode_atomic req = {0};
    req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
    req.count_objs = 3;
    req.objs_ptr = (uint64_t)(uintptr_t)objs;
    req.count_props_ptr = (uint64_t)(uintptr_t)counts;
    req.props_ptr = (uint64_t)(uintptr_t)props;
    req.prop_values_ptr = (uint64_t)(uintptr_t)vals;
    if (xioctl(k->fd, DRM_IOCTL_MODE_ATOMIC, &req) < 0) {
        fprintf(stderr, "[oneos-ios-drm] WARN: Atomic modeset failed (%s), falling back to legacy KMS\n", strerror(errno));
        struct drm_mode_destroy_blob db = {.blob_id = k->mode_blob_id};
        xioctl_warn(k->fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &db, "DESTROYPROPBLOB(mode)");
        k->mode_blob_id = 0;
        return -1;
    }
    k->atomic = true;
    /* Hardware IN_FENCE_FD is opt-in (ONEOS_DRM_IN_FENCE=1); waiting the GPU fence before
     * committing prevents partial-frame flicker on Qualcomm SDE CMD-mode panels. */
    k->use_in_fence = (k->prop_plane_in_fence_fd != 0 && getenv("ONEOS_DRM_IN_FENCE") != NULL);
    return 0;
}

static void dumb_destroy(int fd, dumb_buf_t *b) {
    if (b->map) munmap(b->map, b->size);
    if (b->fb_id) xioctl_warn(fd, DRM_IOCTL_MODE_RMFB, &b->fb_id, "RMFB(dumb)");
    if (b->handle) {
        struct drm_mode_destroy_dumb dreq = {.handle = b->handle};
        xioctl_warn(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq, "DESTROY_DUMB");
    }
    memset(b, 0, sizeof(*b));
}

static int dumb_create(int fd, uint32_t w, uint32_t h, dumb_buf_t *b) {
    memset(b, 0, sizeof(*b));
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
    if (xioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) {
        dumb_destroy(fd, b);
        return -1;
    }
    b->fb_id = fb.fb_id;

    struct drm_mode_map_dumb mreq = {.handle = b->handle};
    if (xioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        dumb_destroy(fd, b);
        return -1;
    }
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        dumb_destroy(fd, b);
        return -1;
    }
    memset(b->map, 0, b->size);
    return 0;
}

static void ahb_slots_clear(kms_t *k) {
    for (int i = 0; i < k->nslots; i++) {
        if (k->slots[i].fb_id) xioctl_warn(k->fd, DRM_IOCTL_MODE_RMFB, &k->slots[i].fb_id, "RMFB(ahb)");
        if (k->slots[i].gem_handle) {
            struct drm_gem_close gc = {.handle = k->slots[i].gem_handle};
            xioctl_warn(k->fd, DRM_IOCTL_GEM_CLOSE, &gc, "GEM_CLOSE(ahb)");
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
        goto fail;
    }
    uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, sizeof(uint32_t));
    uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, sizeof(uint32_t));
    uint32_t *encs  = calloc(res.count_encoders ? res.count_encoders : 1, sizeof(uint32_t));
    uint32_t *fbs   = calloc(res.count_fbs ? res.count_fbs : 1, sizeof(uint32_t));
    if (!conns || !crtcs || !encs || !fbs) {
        free(conns); free(crtcs); free(encs); free(fbs);
        goto fail;
    }
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.crtc_id_ptr      = (uint64_t)(uintptr_t)crtcs;
    res.encoder_id_ptr   = (uint64_t)(uintptr_t)encs;
    res.fb_id_ptr        = (uint64_t)(uintptr_t)fbs;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        free(conns); free(crtcs); free(encs); free(fbs);
        goto fail;
    }

    int best_prio = -1;
    uint32_t best_conn = 0, best_crtc = 0, best_crtc_idx = 0;
    struct drm_mode_modeinfo best_mode = {0};
    struct drm_mode_modeinfo alt_mode = {0};
    bool has_alt_mode = false;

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
        if (!modes || !cencs || !props || !pvals) {
            free(modes); free(cencs); free(props); free(pvals);
            continue;
        }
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
            for (uint32_t ci = 0; ci < res.count_crtcs; ci++) {
                if (crtcs[ci] == crtc_id) { best_crtc_idx = ci; break; }
            }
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
            has_alt_mode = false;
            for (uint32_t mi = 0; mi < c.count_modes; mi++) {
                if (modes[mi].hdisplay == best_mode.hdisplay &&
                    modes[mi].vdisplay == best_mode.vdisplay &&
                    modes[mi].vrefresh != best_mode.vrefresh) {
                    alt_mode = modes[mi];
                    has_alt_mode = true;
                    break;
                }
            }
        }
        free(modes); free(cencs); free(props); free(pvals);
    }
    free(conns); free(crtcs); free(encs); free(fbs);

    if (!best_conn || !best_crtc) {
        fprintf(stderr, "[oneos-ios-drm] ERROR: no connected DRM output\n");
        goto fail;
    }

    k->conn_id = best_conn;
    k->crtc_id = best_crtc;
    k->crtc_idx = best_crtc_idx;
    k->mode = best_mode;
    k->alt_mode = alt_mode;
    k->has_alt_mode = has_alt_mode;
    k->w = best_mode.hdisplay;
    k->h = best_mode.vdisplay;

    if (dumb_create(k->fd, k->w, k->h, &k->dumb[0]) < 0 ||
        dumb_create(k->fd, k->w, k->h, &k->dumb[1]) < 0) {
        fprintf(stderr, "[oneos-ios-drm] ERROR: dumb FB creation failed\n");
        goto fail;
    }

    if (kms_atomic_init(k) < 0) {
        struct drm_mode_crtc crtc = {0};
        crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&k->conn_id;
        crtc.count_connectors = 1;
        crtc.crtc_id = k->crtc_id;
        crtc.fb_id = k->dumb[0].fb_id;
        crtc.mode_valid = 1;
        crtc.mode = k->mode;
        if (xioctl(k->fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
            perror("SETCRTC");
            goto fail;
        }
    }
    fprintf(stderr, "[oneos-ios-drm] Active DRM output: conn=%u crtc=%u plane=%u mode=%ux%u@%uHz atomic=%d in_fence=%d ubwc_mod=%d\n",
            k->conn_id, k->crtc_id, k->plane_id, k->w, k->h, k->mode.vrefresh,
            k->atomic ? 1 : 0, k->prop_plane_in_fence_fd ? 1 : 0, k->supports_ubwc_mod ? 1 : 0);
    return 0;

fail:
    dumb_destroy(k->fd, &k->dumb[0]);
    dumb_destroy(k->fd, &k->dumb[1]);
    xioctl_warn(k->fd, DRM_IOCTL_DROP_MASTER, NULL, "DROP_MASTER(init fail)");
    close(k->fd);
    k->fd = -1;
    return -1;
}

/* Present fb_id, taking ownership of in_fence_fd (always closes it if >= 0).
 * Returns 1 if an async page-flip event is pending, 0 if presentation completed synchronously. */
static int kms_flip_fb(kms_t *k, uint32_t fb_id, int in_fence_fd, bool use_event) {
    if (in_fence_fd >= 0 && !(k->atomic && k->use_in_fence)) {
        struct pollfd fp = {in_fence_fd, POLLIN, 0};
        poll(&fp, 1, ONEOS_FENCE_WAIT_MS);
        close(in_fence_fd);
        in_fence_fd = -1;
    }

    if (k->atomic && k->plane_id && k->prop_plane_fb_id) {
        uint32_t objs[1] = {k->plane_id};
        uint32_t props[2];
        uint64_t vals[2];
        uint32_t nprops = 0;
        props[nprops] = k->prop_plane_fb_id;
        vals[nprops++] = fb_id;
        if (in_fence_fd >= 0 && k->use_in_fence) {
            props[nprops] = k->prop_plane_in_fence_fd;
            vals[nprops++] = (uint64_t)in_fence_fd;
        }
        uint32_t counts[1] = {nprops};
        struct drm_mode_atomic req = {0};
        req.flags = use_event ? (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT) : 0;
        req.count_objs = 1;
        req.objs_ptr = (uint64_t)(uintptr_t)objs;
        req.count_props_ptr = (uint64_t)(uintptr_t)counts;
        req.props_ptr = (uint64_t)(uintptr_t)props;
        req.prop_values_ptr = (uint64_t)(uintptr_t)vals;
        int rc = xioctl(k->fd, DRM_IOCTL_MODE_ATOMIC, &req);
        if (rc == 0) {
            if (in_fence_fd >= 0) close(in_fence_fd);
            return use_event ? 1 : 0;
        }
        /* Atomic failed (e.g. fence/EBUSY): fall back to waiting fence + legacy flip */
    }

    if (in_fence_fd >= 0) {
        struct pollfd fp = {in_fence_fd, POLLIN, 0};
        poll(&fp, 1, ONEOS_FENCE_WAIT_MS);
        close(in_fence_fd);
    }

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
    if (xioctl(k->fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
        static uint64_t last_err_ms = 0;
        uint64_t now = now_ms();
        if (now - last_err_ms >= ONEOS_FPS_LOG_MS) {
            fprintf(stderr, "[oneos-ios-drm] WARN: SETCRTC fallback failed (%s)\n", strerror(errno));
            last_err_ms = now;
        }
    }

    struct drm_clip_rect clip = {0, 0, (unsigned short)k->w, (unsigned short)k->h};
    struct drm_mode_fb_dirty_cmd dirty = {0};
    dirty.fb_id = fb_id;
    dirty.num_clips = 1;
    dirty.clips_ptr = (uint64_t)(uintptr_t)&clip;
    if (xioctl(k->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) < 0 && errno != ENOSYS) {
        static uint64_t last_dirty_ms = 0;
        uint64_t now = now_ms();
        if (now - last_dirty_ms >= ONEOS_FPS_LOG_MS) {
            fprintf(stderr, "[oneos-ios-drm] WARN: DIRTYFB fallback failed (%s)\n", strerror(errno));
            last_dirty_ms = now;
        }
    }
    return 0; /* synchronous fallback completed */
}

static void kms_present_fb(kms_t *k, uint32_t fb_id) {
    (void)kms_flip_fb(k, fb_id, -1, false);
}

static void kms_close(kms_t *k) {
    if (k->fd >= 0) {
        ahb_slots_clear(k);
        dumb_destroy(k->fd, &k->dumb[0]);
        dumb_destroy(k->fd, &k->dumb[1]);
        if (k->mode_blob_id) {
            struct drm_mode_destroy_blob db = {.blob_id = k->mode_blob_id};
            xioctl_warn(k->fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &db, "DESTROYPROPBLOB(close)");
            k->mode_blob_id = 0;
        }
        xioctl_warn(k->fd, DRM_IOCTL_DROP_MASTER, NULL, "DROP_MASTER(close)");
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
        if (s->fb_id) xioctl_warn(k->fd, DRM_IOCTL_MODE_RMFB, &s->fb_id, "RMFB(replace)");
        if (s->gem_handle) {
            struct drm_gem_close gc = {.handle = s->gem_handle};
            xioctl_warn(k->fd, DRM_IOCTL_GEM_CLOSE, &gc, "GEM_CLOSE(replace)");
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

static bool kms_present_ahb(kms_t *k, ahb_slot_t *s) {
    if (s->zero_copy && s->fb_id) {
        kms_present_fb(k, s->fb_id);
        return true;
    }
    /* Fallback: mmap DMA-BUF and convert RGBA -> XRGB into dumb FB */
    const native_handle_t *nh = AHardwareBuffer_getNativeHandle(s->ahb);
    if (!nh || nh->numFds < 1 || nh->data[0] < 0) return false;
    size_t map_sz = (size_t)s->stride * s->h * 4;
    uint32_t *src = mmap(NULL, map_sz, PROT_READ, MAP_SHARED, nh->data[0], 0);
    if (src == MAP_FAILED) return false;

    int back = 1 - k->dumb_idx;
    dumb_buf_t *db = &k->dumb[back];
    uint32_t dst_stride = db->pitch / 4;
    uint32_t cw = s->w < k->w ? s->w : k->w;
    uint32_t ch = s->h < k->h ? s->h : k->h;
    for (uint32_t y = 0; y < ch; y++) {
        const uint32_t *srow = &src[(size_t)y * s->stride];
        uint32_t *drow = &db->map[(size_t)y * dst_stride];
        for (uint32_t x = 0; x < cw; x++) {
            drow[x] = drm_rgba_to_xrgb(srow[x]);
        }
    }
    munmap(src, map_sz);
    kms_present_fb(k, db->fb_id);
    k->dumb_idx = back;
    return true;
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
    struct DisplayPacket p = {magic, a, b, c, d};
    send_pkt_checked(fd, &p, sizeof(p), "display-link");
}

/* ==================== hostlink TCP client (touch + keys) ==================== */

static int hostlink_connect(const char *host, int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        fprintf(stderr, "[oneos-ios-drm] WARN: invalid hostlink address '%s'\n", host);
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        fprintf(stderr, "[oneos-ios-drm] WARN: hostlink O_NONBLOCK failed (%s)\n", strerror(errno));
    }
    /* Tell ikernel not to send GPU-rendered frames over TCP ('IDNP', 1) */
    uint32_t idnp[5];
    drm_hostlink_pack_nopanel(idnp, 1u);
    send_pkt_checked(fd, idnp, sizeof(idnp), "hostlink(IDNP)");
    fprintf(stderr, "[oneos-ios-drm] Connected hostlink %s:%d\n", host, port);
    return fd;
}

static void hostlink_send_time(int fd, uint64_t tns) {
    uint32_t pkt[5];
    drm_hostlink_pack_time(pkt, tns);
    send_pkt_checked(fd, pkt, sizeof(pkt), "hostlink(IDTM)");
}

static void hostlink_send_touch(int fd, uint32_t finger, uint32_t phase, float x, float y) {
    uint32_t pkt[5];
    drm_hostlink_pack_touch(pkt, finger, phase, x, y);
    send_pkt_checked(fd, pkt, sizeof(pkt), "hostlink(IDTC)");
}

static void hostlink_send_key(int fd, uint32_t page, uint32_t usage, uint32_t down) {
    uint32_t pkt[5];
    drm_hostlink_pack_key(pkt, page, usage, down);
    send_pkt_checked(fd, pkt, sizeof(pkt), "hostlink(IDKY)");
}

/* ==================== evdev input ==================== */

#define MAX_EVDEVS 24
#define MAX_SLOTS  10

typedef enum { EV_NONE = 0, EV_TOUCH, EV_KEYS } ev_kind_t;

typedef struct {
    int fd;
    ev_kind_t kind;
    bool mono_clock;
    bool wake_gesture;
    int32_t min_x, max_x, min_y, max_y;
    int slot;
    int32_t tid[MAX_SLOTS];
    int32_t prev_tid[MAX_SLOTS];
    int32_t x[MAX_SLOTS];
    int32_t y[MAX_SLOTS];
    bool dirty[MAX_SLOTS];
} ev_dev_t;

static void wake_samsung_tsp(void) {
    int fd = open("/sys/class/sec/tsp/enabled", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t w = write(fd, "2,0\n", 4);
    (void)w;
    close(fd);
    fd = open("/sys/class/sec/tsp/enabled", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        w = write(fd, "2,1\n", 4);
        (void)w;
        close(fd);
    }
}

static void close_evdevs(ev_dev_t *devs, int nev) {
    for (int i = 0; i < nev; i++) {
        if (devs[i].fd >= 0) close(devs[i].fd);
        devs[i].fd = -1;
    }
}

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

    for (int i = 0; i < 32; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        char name[128] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            snprintf(name, sizeof(name), "event%d", i);
        }
        uint8_t evbits[(EV_MAX + 7) / 8] = {0};
        uint8_t keybits[(KEY_MAX + 7) / 8] = {0};
        uint8_t absbits[(ABS_MAX + 7) / 8] = {0};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) {
            close(fd);
            continue;
        }
        if (test_bit(evbits, EV_KEY) && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
            memset(keybits, 0, sizeof(keybits));
        }
        if (test_bit(evbits, EV_ABS) && ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) {
            memset(absbits, 0, sizeof(absbits));
        }

        ev_kind_t kind = EV_NONE;
        if (test_bit(evbits, EV_ABS) && test_bit(absbits, ABS_MT_POSITION_X)) {
            kind = EV_TOUCH;
        } else if (test_bit(evbits, EV_KEY) &&
                   (test_bit(keybits, KEY_VOLUMEUP) || test_bit(keybits, KEY_VOLUMEDOWN) ||
                    test_bit(keybits, KEY_POWER))) {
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
                if (count >= max_n) { close(fd); continue; }
                best_touch_idx = count;
                best_touch_prio = prio;
                e = &devs[count++];
            }
        } else {
            if (count >= max_n) { close(fd); continue; }
            e = &devs[count++];
        }

        memset(e, 0, sizeof(*e));
        e->fd = fd;
        e->kind = kind;
        for (int s = 0; s < MAX_SLOTS; s++) { e->tid[s] = -1; e->prev_tid[s] = -1; }
        if (kind == EV_TOUCH) {
            int clk = CLOCK_MONOTONIC;
            e->mono_clock = (ioctl(fd, EVIOCSCLOCKID, &clk) == 0);
            const char *wake_env = getenv("ONEOS_TOUCH_WAKE");
            bool wake_ok = (!wake_env || strcmp(wake_env, "0") != 0);
            e->wake_gesture = wake_ok && strcasestr(name, "sec_touchscreen") != NULL &&
                              test_bit(keybits, KEY_WAKEUP);
            struct input_absinfo ax = {0}, ay = {0};
            bool ok_x = (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0 && ax.maximum > ax.minimum);
            bool ok_y = (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0 && ay.maximum > ay.minimum);
            e->min_x = ok_x ? ax.minimum : 0;
            e->max_x = ok_x ? ax.maximum : 1079;
            e->min_y = ok_y ? ay.minimum : 0;
            e->max_y = ok_y ? ay.maximum : 2339;
        }
        fprintf(stderr, "[oneos-ios-drm] Input %s: '%s' kind=%d%s\n",
                path, name, kind, e->wake_gesture ? " (wake_gesture)" : "");
    }
    return count;
}

static void set_oom_immune(void) {
    int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, "-1000\n", 6) != 6) {
        fprintf(stderr, "[oneos-ios-drm] WARN: oom_score_adj write failed (%s)\n", strerror(errno));
    }
    close(fd);
}

static int watchdog_open(void) {
    int fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, "1", 1) != 1) {
            fprintf(stderr, "[oneos-ios-drm] WARN: initial /dev/watchdog kick failed (%s)\n", strerror(errno));
        }
        fprintf(stderr, "[oneos-ios-drm] Hardware /dev/watchdog feeder armed (native C, O_CLOEXEC)\n");
    } else {
        fprintf(stderr, "[oneos-ios-drm] WARN: --watchdog requested but /dev/watchdog open failed (%s)\n",
                strerror(errno));
    }
    return fd;
}

static void watchdog_feed(int fd) {
    if (fd < 0) return;
    if (write(fd, "1", 1) != 1) {
        fprintf(stderr, "[oneos-ios-drm] WARN: /dev/watchdog kick failed (%s)\n", strerror(errno));
    }
}

static void watchdog_close_magic(int *fd) {
    if (*fd >= 0) {
        if (write(*fd, "V", 1) != 1) {
            fprintf(stderr, "[oneos-ios-drm] WARN: /dev/watchdog magic close ('V') failed (%s)\n",
                    strerror(errno));
        }
        close(*fd);
        *fd = -1;
    }
}

/* ==================== Event-loop state & handlers ==================== */

typedef struct {
    kms_t kms;
    int listen_fd;
    int disp_fd;
    int host_fd;
    int wd_fd;
    int panel_port;
    ev_dev_t evdevs[MAX_EVDEVS];
    int nev;

    uint32_t prev_shown_seq;
    uint32_t shown_seq;
    uint32_t inflight_seq;
    bool flip_pending;
    uint64_t flip_sent_ms;

    ahb_slot_t *queued_slot;
    uint32_t queued_seq;
    int queued_fence_fd;

    uint64_t wd_last_ms;
    uint64_t last_host_try;
    uint64_t last_evdev_reopen;
    bool evdev_needs_reopen;
    bool guest_panel_on;
    bool blank_pending;

    bool vol_up;
    bool vol_down;
    bool chord_active;
    uint64_t chord_start;

    uint64_t frames;
    uint64_t fps_t0;
} bridge_state_t;

static void bridge_reset_display(bridge_state_t *st) {
    if (st->disp_fd >= 0) {
        close(st->disp_fd);
        st->disp_fd = -1;
    }
    ahb_slots_clear(&st->kms);
    if (st->queued_fence_fd >= 0) {
        close(st->queued_fence_fd);
        st->queued_fence_fd = -1;
    }
    st->prev_shown_seq = 0;
    st->shown_seq = 0;
    st->inflight_seq = 0;
    st->queued_slot = NULL;
    st->queued_seq = 0;
    st->flip_pending = false;
}

static void bridge_blank_panel(bridge_state_t *st) {
    if (st->kms.dumb[0].map) memset(st->kms.dumb[0].map, 0, st->kms.dumb[0].size);
    if (kms_flip_fb(&st->kms, st->kms.dumb[0].fb_id, -1, true) == 1) {
        st->flip_pending = true;
        st->flip_sent_ms = now_ms();
        st->inflight_seq = 0;
    }
}

/* Present slot `s` with frame sequence `seq`, taking ownership of `fence_fd`. */
static void bridge_present_slot(bridge_state_t *st, ahb_slot_t *s, uint32_t seq, int fence_fd) {
    if (s->zero_copy && s->fb_id) {
        if (kms_flip_fb(&st->kms, s->fb_id, fence_fd, true) == 1) {
            st->flip_pending = true;
            st->flip_sent_ms = now_ms();
            st->inflight_seq = seq;
        } else {
            if (st->shown_seq) display_send_pkt(st->disp_fd, kDisplayReleased, st->shown_seq, 0, 0, 0);
            st->shown_seq = seq;
            st->frames++;
        }
        return;
    }
    if (fence_fd >= 0) {
        struct pollfd fp = {fence_fd, POLLIN, 0};
        poll(&fp, 1, ONEOS_FENCE_WAIT_MS);
        close(fence_fd);
    }
    if (kms_present_ahb(&st->kms, s)) {
        if (st->shown_seq) display_send_pkt(st->disp_fd, kDisplayReleased, st->shown_seq, 0, 0, 0);
        st->shown_seq = seq;
        st->frames++;
    } else {
        /* Fallback mmap failed: release seq immediately so gpu-host never stalls. */
        display_send_pkt(st->disp_fd, kDisplayReleased, seq, 0, 0, 0);
    }
}

static void bridge_handle_flip_done(bridge_state_t *st) {
    st->flip_pending = false;
    /* Keep a 1-frame release delay so Turnip never overwrites a buffer while
     * Qualcomm SDE CMD-mode panel DMA is still finishing scanout. */
    if (st->prev_shown_seq) display_send_pkt(st->disp_fd, kDisplayReleased, st->prev_shown_seq, 0, 0, 0);
    st->prev_shown_seq = st->shown_seq;
    st->shown_seq = st->inflight_seq;
    st->inflight_seq = 0;
    st->frames++;

    uint64_t t = now_ms();
    if (t - st->fps_t0 >= ONEOS_FPS_LOG_MS) {
        fprintf(stderr, "[oneos-ios-drm] %.1f fps (%llu frames, %s)\n",
                st->frames * 1000.0 / (t - st->fps_t0), (unsigned long long)st->frames,
                st->kms.atomic ? (st->kms.use_in_fence ? "atomic+in_fence" : "atomic+fence_wait") : "async_flip=1");
        st->frames = 0;
        st->fps_t0 = t;
    }

    if (!st->guest_panel_on && st->blank_pending) {
        st->blank_pending = false;
        bridge_blank_panel(st);
        return;
    }
    if (!st->queued_slot) return;

    ahb_slot_t *qs = st->queued_slot;
    uint32_t qseq = st->queued_seq;
    int qfence = st->queued_fence_fd;
    st->queued_slot = NULL;
    st->queued_seq = 0;
    st->queued_fence_fd = -1;
    bridge_present_slot(st, qs, qseq, qfence);
}

static void bridge_handle_display_msg(bridge_state_t *st) {
    struct DisplayPacket p = {0};
    struct iovec iov = {&p, sizeof(p)};
    char cbuf[CMSG_SPACE(sizeof(int) * 4)] = {0};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(st->disp_fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;

    int fence_fd = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            memcpy(&fence_fd, CMSG_DATA(cm), sizeof(int));
        }
    }
    if (n != (ssize_t)sizeof(p)) {
        if (fence_fd >= 0) close(fence_fd);
        fprintf(stderr, "[oneos-ios-drm] @idroid-display disconnected\n");
        bridge_reset_display(st);
        return;
    }
    if (p.magic == kDisplayBuffer) {
        if (fence_fd >= 0) close(fence_fd);
        uint64_t id = (uint64_t)p.a | ((uint64_t)p.b << 32);
        struct pollfd bp = {st->disp_fd, POLLIN, 0};
        AHardwareBuffer *ahb = NULL;
        if (poll(&bp, 1, ONEOS_AHB_WAIT_MS) > 0 && (bp.revents & POLLIN) &&
            AHardwareBuffer_recvHandleFromUnixSocket(st->disp_fd, &ahb) == 0 && ahb) {
            kms_register_ahb(&st->kms, id, ahb);
        } else {
            fprintf(stderr, "[oneos-ios-drm] AHardwareBuffer_recvHandleFromUnixSocket timed out or failed\n");
        }
        return;
    }
    if (p.magic != kDisplayFrame) {
        if (fence_fd >= 0) close(fence_fd);
        return;
    }

    uint64_t id = (uint64_t)p.a | ((uint64_t)p.b << 32);
    uint32_t seq = p.c;
    if (!st->guest_panel_on) {
        if (fence_fd >= 0) close(fence_fd);
        display_send_pkt(st->disp_fd, kDisplayReleased, seq, 0, 0, 0);
        return;
    }

    ahb_slot_t *s = NULL;
    for (int i = 0; i < st->kms.nslots; i++) {
        if (st->kms.slots[i].id == id) { s = &st->kms.slots[i]; break; }
    }
    if (!s) {
        if (fence_fd >= 0) close(fence_fd);
        display_send_pkt(st->disp_fd, kDisplayReleased, seq, 0, 0, 0);
        return;
    }
    if (st->flip_pending) {
        if (st->queued_seq) display_send_pkt(st->disp_fd, kDisplayReleased, st->queued_seq, 0, 0, 0);
        if (st->queued_fence_fd >= 0) close(st->queued_fence_fd);
        st->queued_slot = s;
        st->queued_seq = seq;
        st->queued_fence_fd = fence_fd;
        return;
    }
    bridge_present_slot(st, s, seq, fence_fd);
}

static void bridge_handle_hostlink_rx(bridge_state_t *st) {
    uint8_t drain[4096];
    ssize_t r = recv(st->host_fd, drain, sizeof(drain), 0);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
        close(st->host_fd);
        st->host_fd = -1;
        return;
    }
    bool new_on = st->guest_panel_on;
    if (r <= 0 || !drm_hostlink_scan_power(drain, (size_t)r, &new_on) || new_on == st->guest_panel_on) {
        return;
    }
    st->guest_panel_on = new_on;
    fprintf(stderr, "[oneos-ios-drm] Guest display power -> %s\n", st->guest_panel_on ? "ON" : "OFF");
    if (st->guest_panel_on) {
        st->blank_pending = false;
        return;
    }
    /* Flip pure-black OLED framebuffer so every pixel turns off. */
    if (st->queued_seq) {
        display_send_pkt(st->disp_fd, kDisplayReleased, st->queued_seq, 0, 0, 0);
        st->queued_seq = 0;
    }
    if (st->queued_fence_fd >= 0) { close(st->queued_fence_fd); st->queued_fence_fd = -1; }
    st->queued_slot = NULL;
    if (st->flip_pending) {
        st->blank_pending = true;
    } else {
        bridge_blank_panel(st);
    }
}

static void bridge_handle_key_event(bridge_state_t *st, const struct input_event *ev) {
    if (ev->code == KEY_VOLUMEUP || ev->code == KEY_VOLUMEDOWN) {
        bool down = (ev->value != 0);
        if (ev->code == KEY_VOLUMEUP) st->vol_up = down;
        else st->vol_down = down;

        if (st->vol_up && st->vol_down) {
            if (!st->chord_active) {
                hostlink_send_key(st->host_fd, HID_PAGE_CONSUMER, HID_USAGE_VOL_UP, 0);
                hostlink_send_key(st->host_fd, HID_PAGE_CONSUMER, HID_USAGE_VOL_DOWN, 0);
                st->chord_active = true;
                st->chord_start = now_ms();
            }
        } else if (st->chord_active) {
            st->chord_start = 0;
            if (!st->vol_up && !st->vol_down) st->chord_active = false;
        } else {
            uint32_t usage = (ev->code == KEY_VOLUMEUP) ? HID_USAGE_VOL_UP : HID_USAGE_VOL_DOWN;
            hostlink_send_key(st->host_fd, HID_PAGE_CONSUMER, usage, down ? 1u : 0u);
        }
    } else if (ev->code == KEY_POWER) {
        if (ev->value == 1 && !st->guest_panel_on) wake_samsung_tsp();
        hostlink_send_key(st->host_fd, HID_PAGE_CONSUMER, HID_USAGE_POWER, ev->value ? 1u : 0u);
    }
}

static void bridge_handle_touch_event(bridge_state_t *st, ev_dev_t *e, const struct input_event *ev) {
    if (ev->type == EV_KEY && ev->code == KEY_WAKEUP && ev->value == 1) {
        if (e->wake_gesture && !st->guest_panel_on) {
            wake_samsung_tsp();
            hostlink_send_key(st->host_fd, HID_PAGE_CONSUMER, HID_USAGE_POWER, 1u);
            hostlink_send_key(st->host_fd, HID_PAGE_CONSUMER, HID_USAGE_POWER, 0u);
            fprintf(stderr, "[oneos-ios-drm] Hardware touch KEY_WAKEUP -> guest wake\n");
        }
        return;
    }
    if (ev->type == EV_ABS) {
        if (ev->code == ABS_MT_SLOT && ev->value >= 0 && ev->value < MAX_SLOTS) e->slot = ev->value;
        else if (ev->code == ABS_MT_TRACKING_ID) { e->tid[e->slot] = ev->value; e->dirty[e->slot] = true; }
        else if (ev->code == ABS_MT_POSITION_X) { e->x[e->slot] = ev->value; e->dirty[e->slot] = true; }
        else if (ev->code == ABS_MT_POSITION_Y) { e->y[e->slot] = ev->value; e->dirty[e->slot] = true; }
        return;
    }
    if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
        hostlink_send_time(st->host_fd, now_ns());
        for (int s = 0; s < MAX_SLOTS; s++) {
            if (e->prev_tid[s] >= 0) {
                float nx = drm_norm_coord(e->x[s], e->min_x, e->max_x);
                float ny = drm_norm_coord(e->y[s], e->min_y, e->max_y);
                hostlink_send_touch(st->host_fd, (uint32_t)s, TOUCH_PHASE_UP, nx, ny);
            }
            e->tid[s] = -1;
            e->prev_tid[s] = -1;
            e->dirty[s] = false;
        }
        e->slot = 0;
        return;
    }
    if (ev->type != EV_SYN || ev->code != SYN_REPORT) return;

    bool any = false;
    for (int s = 0; s < MAX_SLOTS; s++) {
        if (e->dirty[s]) { any = true; break; }
    }
    if (!any) return;

    uint64_t ev_ns = 0;
    if (e->mono_clock) {
        ev_ns = (uint64_t)ev->time.tv_sec * 1000000000ULL + (uint64_t)ev->time.tv_usec * 1000ULL;
    }
    hostlink_send_time(st->host_fd, ev_ns ? ev_ns : now_ns());
    for (int s = 0; s < MAX_SLOTS; s++) {
        if (!e->dirty[s]) continue;
        e->dirty[s] = false;
        float nx = drm_norm_coord(e->x[s], e->min_x, e->max_x);
        float ny = drm_norm_coord(e->y[s], e->min_y, e->max_y);
        if (e->prev_tid[s] < 0 && e->tid[s] >= 0) {
            hostlink_send_touch(st->host_fd, (uint32_t)s, TOUCH_PHASE_DOWN, drm_snap_edge(nx), drm_snap_edge(ny));
        } else if (e->prev_tid[s] >= 0 && e->tid[s] < 0) {
            hostlink_send_touch(st->host_fd, (uint32_t)s, TOUCH_PHASE_UP, nx, ny);
        } else if (e->tid[s] >= 0) {
            hostlink_send_touch(st->host_fd, (uint32_t)s, TOUCH_PHASE_MOVE, nx, ny);
        }
        e->prev_tid[s] = e->tid[s];
    }
}

static void bridge_handle_evdev(bridge_state_t *st, ev_dev_t *e) {
    struct input_event ev;
    ssize_t r;
    while ((r = read(e->fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
        if (e->kind == EV_KEYS && ev.type == EV_KEY) bridge_handle_key_event(st, &ev);
        else if (e->kind == EV_TOUCH) bridge_handle_touch_event(st, e, &ev);
    }
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
        st->evdev_needs_reopen = true;
    }
}

int main(int argc, char **argv) {
    drm_cli_opts_t opts;
    if (drm_parse_args(argc, argv, &opts) != 0) {
        fprintf(stderr, "Usage: %s [--drm /dev/dri/card0] [--port 1..65535] [--watchdog]\n", argv[0]);
        return 2;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    set_oom_immune();

    bridge_state_t st = {0};
    st.listen_fd = -1;
    st.disp_fd = -1;
    st.host_fd = -1;
    st.wd_fd = opts.use_watchdog ? watchdog_open() : -1;
    st.queued_fence_fd = -1;
    st.panel_port = opts.panel_port;
    st.guest_panel_on = true;
    st.wd_last_ms = now_ms();
    st.fps_t0 = st.wd_last_ms;

    if (kms_init(&st.kms, opts.drm_dev) < 0) { watchdog_close_magic(&st.wd_fd); return 1; }
    st.listen_fd = display_listen();
    if (st.listen_fd < 0) { kms_close(&st.kms); watchdog_close_magic(&st.wd_fd); return 1; }
    fprintf(stderr, "[oneos-ios-drm] Listening on @%s\n", IDROID_DISPLAY_LINK_NAME);

    st.nev = open_evdevs(st.evdevs, MAX_EVDEVS);

    while (!g_stop) {
        uint64_t tnow = now_ms();
        if (st.evdev_needs_reopen && (tnow - st.last_evdev_reopen >= ONEOS_EVDEV_REOPEN_MS)) {
            st.last_evdev_reopen = tnow;
            st.evdev_needs_reopen = false;
            close_evdevs(st.evdevs, st.nev);
            st.vol_up = false; st.vol_down = false; st.chord_active = false; st.chord_start = 0;
            st.nev = open_evdevs(st.evdevs, MAX_EVDEVS);
            if (st.nev == 0) st.evdev_needs_reopen = true;
            fprintf(stderr, "[oneos-ios-drm] Re-scanned evdev input nodes (%d active)\n", st.nev);
        }
        if (st.wd_fd >= 0 && tnow - st.wd_last_ms >= ONEOS_WATCHDOG_FEED_MS) {
            watchdog_feed(st.wd_fd);
            st.wd_last_ms = tnow;
        }
        if (st.host_fd < 0 && tnow - st.last_host_try >= ONEOS_HOST_RETRY_MS) {
            st.last_host_try = tnow;
            st.host_fd = hostlink_connect("127.0.0.1", st.panel_port);
        }

        struct pollfd pfds[MAX_EVDEVS + 4];
        int np = 0;
        int idx_listen = np; pfds[np++] = (struct pollfd){st.listen_fd, POLLIN, 0};
        int idx_drm = -1;
        if (st.flip_pending) { idx_drm = np; pfds[np++] = (struct pollfd){st.kms.fd, POLLIN, 0}; }
        int idx_disp = -1;
        if (st.disp_fd >= 0) { idx_disp = np; pfds[np++] = (struct pollfd){st.disp_fd, POLLIN, 0}; }
        int idx_host = -1;
        if (st.host_fd >= 0) { idx_host = np; pfds[np++] = (struct pollfd){st.host_fd, POLLIN, 0}; }
        int ev_base = np;
        for (int i = 0; i < st.nev; i++) pfds[np++] = (struct pollfd){st.evdevs[i].fd, POLLIN, 0};

        int rc = poll(pfds, (nfds_t)np, ONEOS_POLL_TIMEOUT_MS);
        if (rc < 0 && errno != EINTR) break;

        bool flip_done = false;
        if (idx_drm >= 0 && (pfds[idx_drm].revents & (POLLIN | POLLERR | POLLHUP))) {
            char evbuf[256];
            ssize_t r = read(st.kms.fd, evbuf, sizeof(evbuf));
            if (r > 0 || (pfds[idx_drm].revents & (POLLERR | POLLHUP))) {
                flip_done = true;
            } else if (r < 0 && errno != EAGAIN && errno != EINTR) {
                fprintf(stderr, "[oneos-ios-drm] WARN: DRM event read failed (%s), resetting flip_pending\n",
                        strerror(errno));
                flip_done = true;
            }
        } else if (st.flip_pending && (now_ms() - st.flip_sent_ms >= ONEOS_FLIP_TIMEOUT_MS)) {
            fprintf(stderr, "[oneos-ios-drm] WARN: DRM page-flip event timeout (>%ums), recovering\n",
                    ONEOS_FLIP_TIMEOUT_MS);
            flip_done = true;
        }
        if (flip_done) bridge_handle_flip_done(&st);

        if (pfds[idx_listen].revents & POLLIN) {
            int c = accept4(st.listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (c >= 0) {
                bridge_reset_display(&st);
                st.disp_fd = c;
                display_send_pkt(st.disp_fd, kDisplayShowing, 1, 0, 0, 0);
                fprintf(stderr, "[oneos-ios-drm] Connected @idroid-display client\n");
            }
        }
        if (idx_disp >= 0 && (pfds[idx_disp].revents & (POLLIN | POLLERR | POLLHUP))) {
            bridge_handle_display_msg(&st);
        }
        if (idx_host >= 0 && (pfds[idx_host].revents & (POLLIN | POLLERR | POLLHUP))) {
            bridge_handle_hostlink_rx(&st);
        }
        for (int i = 0; i < st.nev; i++) {
            short rev = pfds[ev_base + i].revents;
            if (rev & (POLLERR | POLLHUP | POLLNVAL)) st.evdev_needs_reopen = true;
            else if (rev & POLLIN) bridge_handle_evdev(&st, &st.evdevs[i]);
        }
        if (st.chord_start && (now_ms() - st.chord_start >= ONEOS_ESCAPE_CHORD_MS)) {
            fprintf(stderr, "[oneos-ios-drm] Vol+ + Vol- held 1.5s -> returning to One UI\n");
            g_stop = 1;
        }
    }

    if (st.disp_fd >= 0) display_send_pkt(st.disp_fd, kDisplayShowing, 0, 0, 0, 0);
    bridge_reset_display(&st);
    if (st.host_fd >= 0) close(st.host_fd);
    close(st.listen_fd);
    close_evdevs(st.evdevs, st.nev);
    kms_close(&st.kms);
    watchdog_close_magic(&st.wd_fd);
    return 0;
}
