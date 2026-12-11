// SPDX-License-Identifier: GPL-3.0-or-later
// Pure protocol, CLI validation, pixel, and input helpers for oneos-ios-drm.
// Kept free of Android/DRM headers so host unit tests run directly on Linux CI.

#ifndef ONEOS_DRM_UTIL_H
#define ONEOS_DRM_UTIL_H

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* DRM constants not always defined in older kernel headers */
#define ONEOS_DRM_PLANE_TYPE_PRIMARY  1u
#define ONEOS_DRM_MOD_QCOM_COMPRESSED ((5ULL << 56) | 1ULL)

/* ikernel hostlink TCP packet magics (little-endian fourCCs, kernel/hostlink.h) */
#define HOSTLINK_MAGIC_NOPANEL 0x504e4449u /* 'IDNP' */
#define HOSTLINK_MAGIC_TIME    0x4d544449u /* 'IDTM' */
#define HOSTLINK_MAGIC_TOUCH   0x43544449u /* 'IDTC' */
#define HOSTLINK_MAGIC_KEY     0x594b4449u /* 'IDKY' */
#define HOSTLINK_MAGIC_POWER   0x57504449u /* 'IDPW' */

/* HID Consumer Page (0x0C) usages forwarded to ikernel */
#define HID_PAGE_CONSUMER   0x0Cu
#define HID_USAGE_POWER     0x30u
#define HID_USAGE_VOL_UP    0xE9u
#define HID_USAGE_VOL_DOWN  0xEAu

/* Hostlink touch phases */
#define TOUCH_PHASE_DOWN 0u
#define TOUCH_PHASE_MOVE 1u
#define TOUCH_PHASE_UP   2u

/* Timing and protocol limits */
#define ONEOS_DEFAULT_DRM_DEV     "/dev/dri/card0"
#define ONEOS_DEFAULT_PANEL_PORT  27042
#define ONEOS_WATCHDOG_FEED_MS    2000u
#define ONEOS_HOST_RETRY_MS       500u
#define ONEOS_EVDEV_REOPEN_MS     500u
#define ONEOS_FLIP_TIMEOUT_MS     500u
#define ONEOS_FPS_LOG_MS          2000u
#define ONEOS_ESCAPE_CHORD_MS     1500u
#define ONEOS_FENCE_WAIT_MS       200
#define ONEOS_AHB_WAIT_MS         500
#define ONEOS_POLL_TIMEOUT_MS     50

/* Edge-snap thresholds for bezel/rim touches (normalized 0..1) */
#define ONEOS_EDGE_SNAP_LO   0.035f
#define ONEOS_EDGE_SNAP_HI   0.965f
#define ONEOS_EDGE_SNAP_MIN  0.002f
#define ONEOS_EDGE_SNAP_MAX  0.998f

typedef struct {
    const char *drm_dev;
    int panel_port;
    bool use_watchdog;
} drm_cli_opts_t;

/* Parse a TCP port strictly in [1, 65535]. Returns 0 on success, -EINVAL on error. */
static inline int drm_parse_port(const char *s, int *port_out) {
    if (!s || !*s || !port_out) return -EINVAL;
    if (s[0] == '+' || s[0] == '-' || s[0] == ' ' || s[0] == '\t') return -EINVAL;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return -EINVAL;
    if (v < 1 || v > 65535) return -EINVAL;
    *port_out = (int)v;
    return 0;
}

/* Parse CLI arguments for oneos-ios-drm. Returns 0 on success, -EINVAL on error. */
static inline int drm_parse_args(int argc, char **argv, drm_cli_opts_t *out) {
    if (!out) return -EINVAL;
    out->drm_dev = ONEOS_DEFAULT_DRM_DEV;
    out->panel_port = ONEOS_DEFAULT_PANEL_PORT;
    out->use_watchdog = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--drm")) {
            if (i + 1 >= argc || !argv[i + 1][0]) return -EINVAL;
            out->drm_dev = argv[++i];
        } else if (!strcmp(argv[i], "--port")) {
            if (i + 1 >= argc) return -EINVAL;
            if (drm_parse_port(argv[++i], &out->panel_port) != 0) return -EINVAL;
        } else if (!strcmp(argv[i], "--watchdog")) {
            out->use_watchdog = true;
        } else {
            return -EINVAL;
        }
    }
    return 0;
}

/* Convert RGBA_8888 (R in low byte) to XRGB_8888 (B in low byte). */
static inline uint32_t drm_rgba_to_xrgb(uint32_t rgba) {
    return ((rgba & 0x000000FFu) << 16) | (rgba & 0x0000FF00u) | ((rgba & 0x00FF0000u) >> 16);
}

static inline float drm_clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static inline float drm_norm_coord(int val, int min_v, int max_v) {
    float span = (float)(max_v - min_v);
    if (span <= 0.0f) return 0.0f;
    return drm_clamp01((float)(val - min_v) / span);
}

static inline float drm_snap_edge(float v) {
    if (v <= ONEOS_EDGE_SNAP_LO) return ONEOS_EDGE_SNAP_MIN;
    if (v >= ONEOS_EDGE_SNAP_HI) return ONEOS_EDGE_SNAP_MAX;
    return v;
}

static inline void drm_hostlink_pack_nopanel(uint32_t pkt[5], uint32_t disable) {
    pkt[0] = HOSTLINK_MAGIC_NOPANEL;
    pkt[1] = disable;
    pkt[2] = 0;
    pkt[3] = 0;
    pkt[4] = 0;
}

static inline void drm_hostlink_pack_time(uint32_t pkt[5], uint64_t tns) {
    pkt[0] = HOSTLINK_MAGIC_TIME;
    pkt[1] = (uint32_t)(tns & 0xFFFFFFFFu);
    pkt[2] = (uint32_t)(tns >> 32);
    pkt[3] = 0;
    pkt[4] = 0;
}

static inline void drm_hostlink_pack_touch(uint32_t pkt[5], uint32_t finger, uint32_t phase, float x, float y) {
    float cx = drm_clamp01(x);
    float cy = drm_clamp01(y);
    pkt[0] = HOSTLINK_MAGIC_TOUCH;
    pkt[1] = finger;
    pkt[2] = phase;
    memcpy(&pkt[3], &cx, sizeof(cx));
    memcpy(&pkt[4], &cy, sizeof(cy));
}

static inline void drm_hostlink_pack_key(uint32_t pkt[5], uint32_t page, uint32_t usage, uint32_t down) {
    pkt[0] = HOSTLINK_MAGIC_KEY;
    pkt[1] = page;
    pkt[2] = usage;
    pkt[3] = down;
    pkt[4] = 0;
}

/* Scan a received hostlink buffer for 'IDPW' display power packets (16 bytes each).
 * Returns true if at least one packet was found, setting *power_on_out to the latest state. */
static inline bool drm_hostlink_scan_power(const uint8_t *buf, size_t len, bool *power_on_out) {
    if (!buf || len < 16 || !power_on_out) return false;
    bool found = false;
    for (size_t off = 0; off + 16 <= len; off += 4) {
        uint32_t magic = 0;
        memcpy(&magic, buf + off, 4);
        if (magic == HOSTLINK_MAGIC_POWER) {
            uint32_t on_val = 0;
            memcpy(&on_val, buf + off + 4, 4);
            *power_on_out = (on_val != 0);
            found = true;
            off += 12;
        }
    }
    return found;
}

#endif /* ONEOS_DRM_UTIL_H */
