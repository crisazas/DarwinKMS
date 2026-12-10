// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * oneos-ios-audio: Native speaker audio bridge for DarwinKMS (full-takeover mode).
 *
 * Reads raw 48 kHz stereo 16-bit PCM from ikernel's audio link (127.0.0.1:27043,
 * 16-byte 'IDAU' header followed by S16_LE samples) and plays it directly through
 * Qualcomm PAL (/vendor/lib64/libpalclient.so -> vendor.qti.hardware.pal.IPAL/default)
 * on the device's built-in speakers — with TI SmartPA protection active and zero
 * dependency on Android's system_server, zygote, or AudioPolicyService.
 *
 * Run with: LD_LIBRARY_PATH=/system/lib64:/vendor/lib64 oneos-ios-audio
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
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
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define IDAU_MAGIC 0x55414449u /* 'IDAU' little-endian */

/* Qualcomm PAL ABI (SM8750 / Android 15 libpalclient.so, verified live on S25). */
#define PAL_STREAM_LOW_LATENCY  1u
#define PAL_STREAM_DEEP_BUFFER  2u
#define PAL_AUDIO_OUTPUT        1u
#define PAL_AUDIO_FMT_PCM_S16LE 2u
#define PAL_DEVICE_OUT_SPEAKER  3u
#define PAL_CHUNK_BYTES         1024u /* 256 stereo 16-bit frames = 5.33 ms @ 48 kHz */
#define IDLE_CLOSE_MS           1500

struct __attribute__((packed)) pal_ch_info {
    uint16_t channels;
    uint8_t  ch_map[64];
};
_Static_assert(sizeof(struct pal_ch_info) == 66, "pal_ch_info size mismatch");

struct __attribute__((packed)) pal_media_config {
    uint32_t sample_rate;
    uint32_t bit_width;
    uint32_t aud_fmt_id;
    struct pal_ch_info ch_info;
    uint8_t  pad[2];
};
_Static_assert(sizeof(struct pal_media_config) == 0x50, "pal_media_config size mismatch");

struct __attribute__((packed)) pal_stream_attributes {
    uint32_t type;
    uint8_t  info[0x34];
    uint32_t flags;
    uint32_t direction;
    struct pal_media_config in_media_config;
    struct pal_media_config out_media_config;
};
_Static_assert(sizeof(struct pal_stream_attributes) == 0xe0, "pal_stream_attributes size mismatch");
_Static_assert(offsetof(struct pal_stream_attributes, flags) == 0x38, "flags offset mismatch");
_Static_assert(offsetof(struct pal_stream_attributes, direction) == 0x3c, "direction offset mismatch");
_Static_assert(offsetof(struct pal_stream_attributes, in_media_config) == 0x40, "in_media_config offset mismatch");
_Static_assert(offsetof(struct pal_stream_attributes, out_media_config) == 0x90, "out_media_config offset mismatch");

struct __attribute__((packed)) pal_device {
    uint32_t id;
    struct pal_media_config config;
    uint8_t  rest[0x11c];
};
_Static_assert(sizeof(struct pal_device) == 0x170, "pal_device size mismatch");

struct pal_buffer {
    uint8_t *buffer;
    size_t   size;
    size_t   offset;
    void    *ts;
    uint32_t flags;
    uint32_t _pad0;
    uint32_t metadata_size;
    uint32_t _pad1;
    uint8_t *metadata;
    int32_t  alloc_handle;
    uint32_t alloc_size;
    uint32_t alloc_offset;
    uint32_t _pad2;
    size_t   frame_index;
};
_Static_assert(sizeof(struct pal_buffer) == 0x50, "pal_buffer size mismatch");
_Static_assert(offsetof(struct pal_buffer, alloc_handle) == 0x38, "alloc_handle offset mismatch");
_Static_assert(offsetof(struct pal_buffer, frame_index) == 0x48, "frame_index offset mismatch");

struct pal_channel_vol_kv {
    uint32_t channel_mask;
    float    vol;
};

struct pal_volume_data {
    uint32_t no_of_volpair;
    struct pal_channel_vol_kv volume_pair[2];
};

typedef int32_t (*fn_pal_init)(void);
typedef void    (*fn_pal_deinit)(void);
typedef int32_t (*fn_pal_stream_open)(struct pal_stream_attributes *, uint32_t,
                                      struct pal_device *, uint32_t, void *,
                                      void *, uint64_t, uint64_t *);
typedef int32_t (*fn_pal_stream_close)(uint64_t);
typedef int32_t (*fn_pal_stream_start)(uint64_t);
typedef int32_t (*fn_pal_stream_stop)(uint64_t);
typedef ssize_t (*fn_pal_stream_write)(uint64_t, struct pal_buffer *);
typedef int32_t (*fn_pal_stream_set_volume)(uint64_t, struct pal_volume_data *);

struct pal_api {
    void                     *dl;
    fn_pal_init               init;
    fn_pal_deinit             deinit;
    fn_pal_stream_open        stream_open;
    fn_pal_stream_close       stream_close;
    fn_pal_stream_start       stream_start;
    fn_pal_stream_stop        stream_stop;
    fn_pal_stream_write       stream_write;
    fn_pal_stream_set_volume  stream_set_volume;
    bool                      initialized;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static bool pal_load(struct pal_api *api, const char *lib_path) {
    memset(api, 0, sizeof(*api));
    api->dl = dlopen(lib_path, RTLD_NOW);
    if (!api->dl) {
        fprintf(stderr, "oneos-ios-audio: dlopen(%s) failed: %s\n", lib_path, dlerror());
        return false;
    }
    api->init              = (fn_pal_init)dlsym(api->dl, "pal_init");
    api->deinit            = (fn_pal_deinit)dlsym(api->dl, "pal_deinit");
    api->stream_open       = (fn_pal_stream_open)dlsym(api->dl, "pal_stream_open");
    api->stream_close      = (fn_pal_stream_close)dlsym(api->dl, "pal_stream_close");
    api->stream_start      = (fn_pal_stream_start)dlsym(api->dl, "pal_stream_start");
    api->stream_stop       = (fn_pal_stream_stop)dlsym(api->dl, "pal_stream_stop");
    api->stream_write      = (fn_pal_stream_write)dlsym(api->dl, "pal_stream_write");
    api->stream_set_volume = (fn_pal_stream_set_volume)dlsym(api->dl, "pal_stream_set_volume");

    if (!api->init || !api->stream_open || !api->stream_close ||
        !api->stream_start || !api->stream_stop || !api->stream_write) {
        fprintf(stderr, "oneos-ios-audio: missing required PAL symbols in %s\n", lib_path);
        dlclose(api->dl);
        api->dl = NULL;
        return false;
    }
    int32_t rc = api->init();
    if (rc != 0) {
        fprintf(stderr, "oneos-ios-audio: pal_init() failed: %d\n", rc);
        dlclose(api->dl);
        api->dl = NULL;
        return false;
    }
    api->initialized = true;
    fprintf(stderr, "oneos-ios-audio: PAL initialized (%s)\n", lib_path);
    return true;
}

static void pal_unload(struct pal_api *api) {
    if (api->initialized && api->deinit) {
        api->deinit();
        api->initialized = false;
    }
    if (api->dl) {
        dlclose(api->dl);
        api->dl = NULL;
    }
}

static bool pal_open_speaker(struct pal_api *api, uint32_t rate, uint32_t channels,
                             uint32_t bits, uint32_t device_id, float volume,
                             uint64_t *out_handle) {
    const uint32_t stream_types[2] = { PAL_STREAM_LOW_LATENCY, PAL_STREAM_DEEP_BUFFER };
    for (int attempt = 0; attempt < 2; ++attempt) {
        struct pal_stream_attributes attr;
        memset(&attr, 0, sizeof(attr));
        attr.type      = stream_types[attempt];
        attr.flags     = 0;
        attr.direction = PAL_AUDIO_OUTPUT;

        struct pal_media_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.sample_rate        = rate;
        cfg.bit_width          = bits;
        cfg.aud_fmt_id         = PAL_AUDIO_FMT_PCM_S16LE;
        cfg.ch_info.channels   = (uint16_t)channels;
        cfg.ch_info.ch_map[0]  = 1; /* PAL_CHMAP_CHANNEL_FL */
        if (channels >= 2)
            cfg.ch_info.ch_map[1] = 2; /* PAL_CHMAP_CHANNEL_FR */

        attr.in_media_config  = cfg;
        attr.out_media_config = cfg;

        struct pal_device dev;
        memset(&dev, 0, sizeof(dev));
        dev.id     = device_id;
        dev.config = cfg;

        uint64_t handle = 0;
        int32_t rc = api->stream_open(&attr, 1, &dev, 0, NULL, NULL, 0, &handle);
        if (rc != 0 || handle == 0) {
            fprintf(stderr, "oneos-ios-audio: pal_stream_open(type=%u, dev=%u) failed: %d\n",
                    attr.type, device_id, rc);
            continue;
        }
        rc = api->stream_start(handle);
        if (rc != 0) {
            fprintf(stderr, "oneos-ios-audio: pal_stream_start failed: %d\n", rc);
            api->stream_close(handle);
            continue;
        }
        if (api->stream_set_volume) {
            struct pal_volume_data vol;
            memset(&vol, 0, sizeof(vol));
            vol.no_of_volpair = (channels >= 2) ? 2u : 1u;
            vol.volume_pair[0].channel_mask = (channels >= 2) ? 0x03u : 0x01u;
            vol.volume_pair[0].vol          = volume;
            if (channels >= 2) {
                vol.volume_pair[1].channel_mask = 0x03u;
                vol.volume_pair[1].vol          = volume;
            }
            int32_t vrc = api->stream_set_volume(handle, &vol);
            if (vrc != 0)
                fprintf(stderr, "oneos-ios-audio: pal_stream_set_volume(%.2f) rc=%d\n", volume, vrc);
        }
        fprintf(stderr, "oneos-ios-audio: PAL speaker stream opened (type=%u, dev=%u, %uHz %uch %ubit, vol=%.2f)\n",
                attr.type, device_id, rate, channels, bits, volume);
        *out_handle = handle;
        return true;
    }
    return false;
}

static void pal_close_speaker(struct pal_api *api, uint64_t *handle) {
    if (*handle == 0) return;
    api->stream_stop(*handle);
    api->stream_close(*handle);
    *handle = 0;
    fprintf(stderr, "oneos-ios-audio: PAL speaker stream closed (idle)\n");
}

static int connect_audio_link(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_port        = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len && !g_stop) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) continue;
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        got += (size_t)n;
    }
    return got == len;
}

static bool buffer_is_silent(const uint8_t *buf, size_t len) {
    const int16_t *s = (const int16_t *)buf;
    size_t n = len / 2;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] != 0) return false;
    }
    return true;
}

static void drain_backlog(int fd, size_t max_bytes, size_t target_bytes, size_t frame_bytes) {
    int avail = 0;
    if (ioctl(fd, FIONREAD, &avail) < 0 || (size_t)avail <= max_bytes) return;
    size_t drop = (size_t)avail - target_bytes;
    drop -= drop % frame_bytes;
    uint8_t trash[4096];
    while (drop > 0 && !g_stop) {
        size_t chunk = drop < sizeof(trash) ? drop : sizeof(trash);
        ssize_t n = recv(fd, trash, chunk, MSG_DONTWAIT);
        if (n <= 0) break;
        drop -= (size_t)n;
    }
}

int main(int argc, char **argv) {
    uint16_t port = 27043;
    uint32_t device_id = PAL_DEVICE_OUT_SPEAKER;
    float volume = 0.85f;
    const char *lib_path = "/vendor/lib64/libpalclient.so";

    const char *env_vol = getenv("ONEOS_AUDIO_VOL");
    if (env_vol && env_vol[0]) {
        float v = strtof(env_vol, NULL);
        if (v >= 0.0f && v <= 1.0f) volume = v;
    }

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            device_id = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc) {
            volume = strtof(argv[++i], NULL);
            if (volume < 0.0f) volume = 0.0f;
            if (volume > 1.0f) volume = 1.0f;
        } else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
            lib_path = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s [--port 27043] [--device 3] [--volume 0.85] [--lib path]\n", argv[0]);
            return 2;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    setvbuf(stderr, NULL, _IOLBF, 0);

    struct pal_api pal;
    if (!pal_load(&pal, lib_path)) return 1;

    uint64_t stream = 0;

    while (!g_stop) {
        int fd = connect_audio_link(port);
        if (fd < 0) {
            usleep(500 * 1000);
            continue;
        }

        uint32_t hdr[4] = {0};
        if (!read_exact(fd, hdr, sizeof(hdr))) {
            close(fd);
            usleep(200 * 1000);
            continue;
        }
        uint32_t magic = hdr[0], rate = hdr[1], channels = hdr[2], bits = hdr[3];
        if (magic != IDAU_MAGIC || bits != 16 || channels < 1 || channels > 2 ||
            rate < 8000 || rate > 192000) {
            fprintf(stderr, "oneos-ios-audio: bad header magic=0x%08x rate=%u ch=%u bits=%u\n",
                    magic, rate, channels, bits);
            close(fd);
            usleep(500 * 1000);
            continue;
        }

        fprintf(stderr, "oneos-ios-audio: connected to 127.0.0.1:%u (%uHz %uch %ubit)\n",
                port, rate, channels, bits);

        const size_t frame_bytes  = (size_t)channels * 2u;
        const size_t tenth_bytes  = ((size_t)rate / 10u) * frame_bytes;
        uint8_t chunk[PAL_CHUNK_BYTES];
        size_t fill = 0;
        uint64_t last_sound_ms = 0;
        uint64_t total_writes = 0;

        while (!g_stop) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, 250);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) {
                if (stream != 0 && now_ms() - last_sound_ms >= IDLE_CLOSE_MS) {
                    pal_close_speaker(&pal, &stream);
                    fill = 0;
                }
                continue;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;

            ssize_t n = recv(fd, chunk + fill, sizeof(chunk) - fill, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            fill += (size_t)n;
            if (fill < sizeof(chunk)) continue;

            uint64_t t = now_ms();
            bool silent = buffer_is_silent(chunk, fill);
            if (!silent) last_sound_ms = t;

            if (stream == 0) {
                if (silent) {
                    fill = 0;
                    continue;
                }
                if (!pal_open_speaker(&pal, rate, channels, bits, device_id, volume, &stream)) {
                    fill = 0;
                    usleep(200 * 1000);
                    continue;
                }
                last_sound_ms = t;
            } else if (silent && t - last_sound_ms >= IDLE_CLOSE_MS) {
                pal_close_speaker(&pal, &stream);
                fill = 0;
                continue;
            }

            /* Keep latency bounded if PAL write ever stalls briefly. */
            drain_backlog(fd, tenth_bytes * 3u, tenth_bytes, frame_bytes);

            struct pal_buffer pb;
            memset(&pb, 0, sizeof(pb));
            pb.buffer       = chunk;
            pb.size         = fill;
            pb.alloc_handle = 0;
            ssize_t w = pal.stream_write(stream, &pb);
            fill = 0;
            if (w < 0) {
                fprintf(stderr, "oneos-ios-audio: pal_stream_write failed (%zd), reopening\n", w);
                pal_close_speaker(&pal, &stream);
                usleep(100 * 1000);
            } else {
                total_writes++;
                if (total_writes == 1 || (total_writes % 1000u) == 0) {
                    fprintf(stderr, "oneos-ios-audio: playing (%llu chunks written)\n",
                            (unsigned long long)total_writes);
                }
            }
        }

        pal_close_speaker(&pal, &stream);
        close(fd);
        fprintf(stderr, "oneos-ios-audio: audio link closed, reconnecting...\n");
        if (!g_stop) usleep(500 * 1000);
    }

    pal_close_speaker(&pal, &stream);
    pal_unload(&pal);
    return 0;
}
