// SPDX-License-Identifier: GPL-3.0-or-later
// Host unit tests for oneos-ios-drm pure helpers (CLI validation, pixel conversion,
// touch normalization/edge-snapping, and hostlink packet packing/scanning).

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../src/drm_util.h"

static int g_pass = 0;
static int g_fail = 0;

static float abs_f(float x) {
    return x < 0.0f ? -x : x;
}

#define CHECK(cond) do { \
    if (cond) { \
        g_pass++; \
    } else { \
        g_fail++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_NEAR(a, b) CHECK(abs_f((a) - (b)) < 1e-5f)

static void test_parse_port(void) {
    int port = -1;
    CHECK(drm_parse_port("1", &port) == 0 && port == 1);
    CHECK(drm_parse_port("80", &port) == 0 && port == 80);
    CHECK(drm_parse_port("27042", &port) == 0 && port == 27042);
    CHECK(drm_parse_port("65535", &port) == 0 && port == 65535);

    port = 1234;
    CHECK(drm_parse_port(NULL, &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("0", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("-1", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("+80", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port(" 80", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("\t80", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("65536", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("999999999999999999999", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("123abc", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("abc", &port) == -EINVAL && port == 1234);
    CHECK(drm_parse_port("27042", NULL) == -EINVAL);
}

static void test_parse_args(void) {
    drm_cli_opts_t opts;

    char *argv_default[] = {"oneos-ios-drm"};
    CHECK(drm_parse_args(1, argv_default, &opts) == 0);
    CHECK(strcmp(opts.drm_dev, ONEOS_DEFAULT_DRM_DEV) == 0);
    CHECK(opts.panel_port == ONEOS_DEFAULT_PANEL_PORT);
    CHECK(!opts.use_watchdog);

    char *argv_full[] = {"oneos-ios-drm", "--drm", "/dev/dri/card1", "--port", "28000", "--watchdog"};
    CHECK(drm_parse_args(6, argv_full, &opts) == 0);
    CHECK(strcmp(opts.drm_dev, "/dev/dri/card1") == 0);
    CHECK(opts.panel_port == 28000);
    CHECK(opts.use_watchdog);

    char *argv_missing_drm[] = {"oneos-ios-drm", "--drm"};
    CHECK(drm_parse_args(2, argv_missing_drm, &opts) == -EINVAL);

    char *argv_empty_drm[] = {"oneos-ios-drm", "--drm", ""};
    CHECK(drm_parse_args(3, argv_empty_drm, &opts) == -EINVAL);

    char *argv_missing_port[] = {"oneos-ios-drm", "--port"};
    CHECK(drm_parse_args(2, argv_missing_port, &opts) == -EINVAL);

    char *argv_bad_port0[] = {"oneos-ios-drm", "--port", "0"};
    CHECK(drm_parse_args(3, argv_bad_port0, &opts) == -EINVAL);

    char *argv_bad_port_hi[] = {"oneos-ios-drm", "--port", "70000"};
    CHECK(drm_parse_args(3, argv_bad_port_hi, &opts) == -EINVAL);

    char *argv_bad_port_str[] = {"oneos-ios-drm", "--port", "notaport"};
    CHECK(drm_parse_args(3, argv_bad_port_str, &opts) == -EINVAL);

    char *argv_unknown[] = {"oneos-ios-drm", "--bogus"};
    CHECK(drm_parse_args(2, argv_unknown, &opts) == -EINVAL);

    CHECK(drm_parse_args(1, argv_default, NULL) == -EINVAL);
}

static void test_rgba_to_xrgb(void) {
    CHECK(drm_rgba_to_xrgb(0x00000000u) == 0x00000000u);
    CHECK(drm_rgba_to_xrgb(0xFF0000FFu) == 0x00FF0000u); /* R=0xFF -> XRGB R */
    CHECK(drm_rgba_to_xrgb(0xFF00FF00u) == 0x0000FF00u); /* G=0xFF -> XRGB G */
    CHECK(drm_rgba_to_xrgb(0xFFFF0000u) == 0x000000FFu); /* B=0xFF -> XRGB B */
    CHECK(drm_rgba_to_xrgb(0xAA112233u) == 0x00332211u); /* alpha cleared, R/B swapped */
    CHECK(drm_rgba_to_xrgb(0xFFFFFFFFu) == 0x00FFFFFFu);
}

static void test_coords_and_snap(void) {
    CHECK_NEAR(drm_clamp01(-0.5f), 0.0f);
    CHECK_NEAR(drm_clamp01(0.0f), 0.0f);
    CHECK_NEAR(drm_clamp01(0.25f), 0.25f);
    CHECK_NEAR(drm_clamp01(1.0f), 1.0f);
    CHECK_NEAR(drm_clamp01(1.5f), 1.0f);

    CHECK_NEAR(drm_norm_coord(0, 0, 1000), 0.0f);
    CHECK_NEAR(drm_norm_coord(500, 0, 1000), 0.5f);
    CHECK_NEAR(drm_norm_coord(1000, 0, 1000), 1.0f);
    CHECK_NEAR(drm_norm_coord(-50, 0, 1000), 0.0f);
    CHECK_NEAR(drm_norm_coord(1500, 0, 1000), 1.0f);
    CHECK_NEAR(drm_norm_coord(0, -100, 100), 0.5f);
    /* Zero or inverted span must not divide by zero */
    CHECK_NEAR(drm_norm_coord(10, 10, 10), 0.0f);
    CHECK_NEAR(drm_norm_coord(10, 20, 10), 0.0f);

    CHECK_NEAR(drm_snap_edge(0.0f), ONEOS_EDGE_SNAP_MIN);
    CHECK_NEAR(drm_snap_edge(ONEOS_EDGE_SNAP_LO), ONEOS_EDGE_SNAP_MIN);
    CHECK_NEAR(drm_snap_edge(0.5f), 0.5f);
    CHECK_NEAR(drm_snap_edge(ONEOS_EDGE_SNAP_HI), ONEOS_EDGE_SNAP_MAX);
    CHECK_NEAR(drm_snap_edge(1.0f), ONEOS_EDGE_SNAP_MAX);
}

static void test_hostlink_pack(void) {
    uint32_t pkt[5];

    drm_hostlink_pack_nopanel(pkt, 1u);
    CHECK(pkt[0] == HOSTLINK_MAGIC_NOPANEL);
    CHECK(pkt[1] == 1u && pkt[2] == 0u && pkt[3] == 0u && pkt[4] == 0u);

    uint64_t ts = 0x0123456789ABCDEFULL;
    drm_hostlink_pack_time(pkt, ts);
    CHECK(pkt[0] == HOSTLINK_MAGIC_TIME);
    CHECK(pkt[1] == 0x89ABCDEFu);
    CHECK(pkt[2] == 0x01234567u);
    CHECK(pkt[3] == 0u && pkt[4] == 0u);

    drm_hostlink_pack_touch(pkt, 3u, TOUCH_PHASE_DOWN, -0.2f, 1.4f);
    float fx = -1.0f, fy = -1.0f;
    memcpy(&fx, &pkt[3], sizeof(fx));
    memcpy(&fy, &pkt[4], sizeof(fy));
    CHECK(pkt[0] == HOSTLINK_MAGIC_TOUCH);
    CHECK(pkt[1] == 3u && pkt[2] == TOUCH_PHASE_DOWN);
    CHECK_NEAR(fx, 0.0f);
    CHECK_NEAR(fy, 1.0f);

    drm_hostlink_pack_touch(pkt, 0u, TOUCH_PHASE_MOVE, 0.25f, 0.75f);
    memcpy(&fx, &pkt[3], sizeof(fx));
    memcpy(&fy, &pkt[4], sizeof(fy));
    CHECK_NEAR(fx, 0.25f);
    CHECK_NEAR(fy, 0.75f);

    drm_hostlink_pack_key(pkt, HID_PAGE_CONSUMER, HID_USAGE_POWER, 1u);
    CHECK(pkt[0] == HOSTLINK_MAGIC_KEY);
    CHECK(pkt[1] == HID_PAGE_CONSUMER);
    CHECK(pkt[2] == HID_USAGE_POWER);
    CHECK(pkt[3] == 1u && pkt[4] == 0u);
}

static void test_hostlink_scan_power(void) {
    bool on = true;
    uint8_t short_buf[12] = {0};
    CHECK(!drm_hostlink_scan_power(NULL, 16, &on));
    CHECK(!drm_hostlink_scan_power(short_buf, sizeof(short_buf), &on));
    CHECK(!drm_hostlink_scan_power(short_buf, sizeof(short_buf), NULL));

    uint32_t noise[8] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
                         0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u};
    CHECK(!drm_hostlink_scan_power((const uint8_t *)noise, sizeof(noise), &on));

    /* Single power-off packet */
    uint32_t pkt_off[4] = {HOSTLINK_MAGIC_POWER, 0u, 0u, 0u};
    on = true;
    CHECK(drm_hostlink_scan_power((const uint8_t *)pkt_off, sizeof(pkt_off), &on) && !on);

    /* Single power-on packet */
    uint32_t pkt_on[4] = {HOSTLINK_MAGIC_POWER, 1u, 0u, 0u};
    on = false;
    CHECK(drm_hostlink_scan_power((const uint8_t *)pkt_on, sizeof(pkt_on), &on) && on);

    /* Multiple transitions in one buffer (with 4-byte prefix noise + trailing truncated packet):
     * must return the last complete packet's state (OFF). */
    uint32_t stream[12] = {
        0xDEADBEEFu,
        HOSTLINK_MAGIC_POWER, 0u, 0u, 0u,
        HOSTLINK_MAGIC_POWER, 1u, 0u, 0u,
        HOSTLINK_MAGIC_POWER, 0u, 0u, /* truncated: only 12 bytes remain */
    };
    on = false;
    CHECK(drm_hostlink_scan_power((const uint8_t *)stream, sizeof(stream), &on) && on);

    /* Two complete transitions: ON -> OFF -> ON */
    uint32_t multi[12] = {
        HOSTLINK_MAGIC_POWER, 1u, 0u, 0u,
        HOSTLINK_MAGIC_POWER, 0u, 0u, 0u,
        HOSTLINK_MAGIC_POWER, 1u, 0u, 0u,
    };
    on = false;
    CHECK(drm_hostlink_scan_power((const uint8_t *)multi, sizeof(multi), &on) && on);
}

int main(void) {
    test_parse_port();
    test_parse_args();
    test_rgba_to_xrgb();
    test_coords_and_snap();
    test_hostlink_pack();
    test_hostlink_scan_power();

    printf("test_drm_util: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
