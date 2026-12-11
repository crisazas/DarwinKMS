// SPDX-License-Identifier: GPL-3.0-or-later
// DarwinKMS 2-Layer Host Hardware IPC Protocol (@darwinkms-hw)
//
// Shared between:
//   - Layer 2 (host daemon): oneos/src/oneos-ios-hw.c (Android/Linux sysfs, EV_FF, HALs)
//   - Layer 1 (ikernel client): kernel/host_hw.cpp (platform-agnostic Darwin IOKit bridge)
#ifndef DARWINKMS_HW_H
#define DARWINKMS_HW_H

#include <stdint.h>

#define DARWINKMS_HW_SOCK_NAME "darwinkms-hw"
#define DKHW_MAGIC 0x57484b44u /* 'DKHW' */
#define DKHW_MAX_VIB_STEPS 64u

enum DkmsHwCap {
    DKHW_CAP_BACKLIGHT = 1u << 0,
    DKHW_CAP_BATTERY   = 1u << 1,
    DKHW_CAP_VIBRATOR  = 1u << 2,
};

enum DkmsHwOp {
    DKHW_OP_GET_CAPS      = 1,
    DKHW_OP_BL_SET        = 2,
    DKHW_OP_BL_POWER      = 3,
    DKHW_OP_BAT_GET       = 4,
    DKHW_OP_BAT_SUBSCRIBE = 5,
    DKHW_OP_VIB_PLAY      = 6,
    DKHW_OP_VIB_STOP      = 7,
    DKHW_EVT_BAT_CHANGED  = 100,
};

typedef struct DkmsBatteryState {
    uint32_t valid;
    uint32_t capacity;     /* 0..100 */
    uint32_t charging;     /* 0 or 1 */
    uint32_t external;     /* 0 or 1 */
    uint32_t full;         /* 0 or 1 */
    uint32_t volt_mv;      /* millivolts */
    int32_t  curr_ma;      /* signed milliamps (+ charging, - discharging) */
    int32_t  temp_c100;    /* centidegrees C (e.g. 3950 = 39.50 C) */
    uint32_t design_mah;
    uint32_t full_mah;
    uint32_t cycles;
    uint32_t reserved;
} DkmsBatteryState;

typedef struct DkmsCapsReply {
    uint32_t caps;
    uint32_t bl_linear_x10000; /* 0..10000 initial linear panel fraction */
    DkmsBatteryState bat;
} DkmsCapsReply;

typedef struct DkmsBlSetReq {
    uint32_t level_x10000; /* 0..10000 */
    uint32_t linear;       /* 0 = slider (squared), 1 = linear nits */
} DkmsBlSetReq;

typedef struct DkmsBlPowerReq {
    uint32_t on; /* 0 = off, 1 = on */
} DkmsBlPowerReq;

typedef struct DkmsVibStep {
    uint16_t ms;
    uint16_t intensity; /* 0..1000 */
    uint8_t  on;
    uint8_t  pad[3];
} DkmsVibStep;

typedef struct DkmsVibPlayReq {
    uint32_t count;
    uint32_t repeat;
    DkmsVibStep steps[DKHW_MAX_VIB_STEPS];
} DkmsVibPlayReq;

typedef struct DkmsVibStopReq {
    uint32_t only_if_repeating;
} DkmsVibStopReq;

typedef struct DkmsHwPacket {
    uint32_t magic;
    uint16_t op;
    uint16_t status; /* 0 = ok, non-zero = error */
    union {
        DkmsCapsReply    caps;
        DkmsBlSetReq     bl_set;
        DkmsBlPowerReq   bl_power;
        DkmsBatteryState bat;
        DkmsVibPlayReq   vib_play;
        DkmsVibStopReq   vib_stop;
    } u;
} DkmsHwPacket;

#endif /* DARWINKMS_HW_H */
