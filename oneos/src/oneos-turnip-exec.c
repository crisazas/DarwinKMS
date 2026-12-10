// SPDX-License-Identifier: GPL-3.0-or-later
// OneOS iDroid — Private mount-namespace Turnip KGSL Vulkan HAL injector.
//
// Isolates Mesa Turnip (libvulkan_freedreno.so) inside a private mount namespace
// (CLONE_NEWNS + MS_REC|MS_PRIVATE) and bind-mounts it over /vendor/lib64/hw/vulkan.adreno.so
// solely for the exec'd child process (gpu-host). One UI's global mount namespace and
// stock Qualcomm Vulkan HAL are never touched.
//
// Usage: oneos-turnip-exec <turnip_so> <command> [args...]
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <libvulkan_freedreno.so> <cmd> [args...]\n", argv[0]);
        return 2;
    }
    const char *turnip_so = argv[1];
    const char *target = "/vendor/lib64/hw/vulkan.adreno.so";

    if (access(turnip_so, R_OK) != 0) {
        fprintf(stderr, "oneos-turnip-exec: cannot access %s: %s\n", turnip_so, strerror(errno));
        return 1;
    }
    if (unshare(CLONE_NEWNS) != 0) {
        fprintf(stderr, "oneos-turnip-exec: unshare(CLONE_NEWNS) failed: %s (need root)\n", strerror(errno));
        return 1;
    }
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        fprintf(stderr, "oneos-turnip-exec: mount(MS_PRIVATE /) failed: %s\n", strerror(errno));
        return 1;
    }
    if (mount(turnip_so, target, NULL, MS_BIND, NULL) != 0) {
        fprintf(stderr, "oneos-turnip-exec: bind mount %s -> %s failed: %s\n",
                turnip_so, target, strerror(errno));
        return 1;
    }

    execvp(argv[2], &argv[2]);
    fprintf(stderr, "oneos-turnip-exec: execvp(%s) failed: %s\n", argv[2], strerror(errno));
    return 127;
}
