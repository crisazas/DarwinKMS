// SPDX-License-Identifier: GPL-3.0-or-later
// Platform-agnostic Layer-1 client inside ikernel talking to oneos-ios-hw over @darwinkms-hw.

#include "host_hw.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "battery.h"
#include "log.h"
#include "signals.h"

namespace idroid::host_hw {
namespace {

int connect_daemon() {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  struct sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  size_t n = strlen(DARWINKMS_HW_SOCK_NAME);
  memcpy(sa.sun_path + 1, DARWINKMS_HW_SOCK_NAME, n);
  socklen_t len = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + n);
  if (connect(fd, reinterpret_cast<struct sockaddr*>(&sa), len) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Per-process (fork-safe) persistent control socket to @darwinkms-hw.
std::mutex g_mu;
int g_fd = -1;
pid_t g_pid = 0;

int ensure_fd_locked() {
  pid_t me = getpid();
  if (g_pid != me) {
    if (g_fd >= 0) close(g_fd);
    g_fd = -1;
    g_pid = me;
  }
  if (g_fd < 0) g_fd = connect_daemon();
  return g_fd;
}

void drop_fd_locked() {
  if (g_fd >= 0) {
    close(g_fd);
    g_fd = -1;
  }
}

bool send_only(const DkmsHwPacket& req) {
  std::lock_guard<std::mutex> hold(g_mu);
  for (int attempt = 0; attempt < 2; ++attempt) {
    int fd = ensure_fd_locked();
    if (fd < 0) return false;
    ssize_t w = send(fd, &req, sizeof(req), MSG_NOSIGNAL);
    if (w == static_cast<ssize_t>(sizeof(req))) return true;
    drop_fd_locked();
  }
  return false;
}

bool rpc(const DkmsHwPacket& req, DkmsHwPacket* rep) {
  std::lock_guard<std::mutex> hold(g_mu);
  for (int attempt = 0; attempt < 2; ++attempt) {
    int fd = ensure_fd_locked();
    if (fd < 0) return false;
    if (send(fd, &req, sizeof(req), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(req))) {
      drop_fd_locked();
      continue;
    }
    struct pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, 500) <= 0 || !(p.revents & POLLIN)) {
      drop_fd_locked();
      continue;
    }
    ssize_t r = recv(fd, rep, sizeof(*rep), 0);
    if (r == static_cast<ssize_t>(sizeof(*rep)) && rep->magic == DKHW_MAGIC) return true;
    drop_fd_locked();
  }
  return false;
}

}  // namespace

bool query_caps(DkmsCapsReply* out) {
  DkmsHwPacket req{}, rep{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_GET_CAPS;
  if (!rpc(req, &rep)) return false;
  *out = rep.u.caps;
  return true;
}

void set_backlight(double norm, bool linear) {
  if (norm < 0.0) norm = 0.0;
  if (norm > 1.0) norm = 1.0;
  DkmsHwPacket req{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_BL_SET;
  req.u.bl_set.level_x10000 = static_cast<uint32_t>(norm * 10000.0 + 0.5);
  req.u.bl_set.linear = linear ? 1u : 0u;
  send_only(req);
}

void set_panel_power(bool on) {
  DkmsHwPacket req{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_BL_POWER;
  req.u.bl_power.on = on ? 1u : 0u;
  send_only(req);
}

bool read_battery(DkmsBatteryState* out) {
  DkmsHwPacket req{}, rep{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_BAT_GET;
  if (!rpc(req, &rep) || !rep.u.bat.valid) return false;
  *out = rep.u.bat;
  return true;
}

int open_battery_stream(DkmsBatteryState* initial) {
  int fd = connect_daemon();
  if (fd < 0) return -1;
  DkmsHwPacket req{}, rep{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_BAT_SUBSCRIBE;
  if (send(fd, &req, sizeof(req), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(req))) {
    close(fd);
    return -1;
  }
  struct pollfd p{fd, POLLIN, 0};
  if (poll(&p, 1, 500) <= 0 || !(p.revents & POLLIN) ||
      recv(fd, &rep, sizeof(rep), 0) != static_cast<ssize_t>(sizeof(rep)) ||
      rep.magic != DKHW_MAGIC) {
    close(fd);
    return -1;
  }
  if (initial) *initial = rep.u.bat;
  return fd;
}

bool recv_battery_event(int fd, DkmsBatteryState* out) {
  if (fd < 0) return false;
  DkmsHwPacket evt{};
  ssize_t r;
  do {
    r = recv(fd, &evt, sizeof(evt), 0);
  } while (r < 0 && errno == EINTR);
  if (r != static_cast<ssize_t>(sizeof(evt)) || evt.magic != DKHW_MAGIC || evt.op != DKHW_EVT_BAT_CHANGED)
    return false;
  *out = evt.u.bat;
  return true;
}

void play_vibrator(const DkmsVibStep* steps, uint32_t count, bool repeat) {
  if (!steps || count == 0) {
    stop_vibrator(false);
    return;
  }
  if (count > DKHW_MAX_VIB_STEPS) count = DKHW_MAX_VIB_STEPS;
  DkmsHwPacket req{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_VIB_PLAY;
  req.u.vib_play.count = count;
  req.u.vib_play.repeat = repeat ? 1u : 0u;
  memcpy(req.u.vib_play.steps, steps, count * sizeof(DkmsVibStep));
  send_only(req);
}

void stop_vibrator(bool only_if_repeating) {
  DkmsHwPacket req{};
  req.magic = DKHW_MAGIC;
  req.op = DKHW_OP_VIB_STOP;
  req.u.vib_stop.only_if_repeating = only_if_repeating ? 1u : 0u;
  send_only(req);
}

void reset_after_fork() {
  new (&g_mu) std::mutex();
  if (g_fd >= 0) {
    close(g_fd);
    g_fd = -1;
  }
  g_pid = 0;
}

namespace {

void publish_battery_state(const DkmsBatteryState& b) {
  if (!b.valid) return;
  battery::Report r{};
  uint32_t cap = b.capacity > 100u ? 100u : b.capacity;
  r.percent = static_cast<int32_t>(cap);
  r.status = b.full ? battery::kStatusFull : (b.charging ? battery::kStatusCharging : 3);
  r.plugged = b.external ? 1 : 0;
  r.present = 1;
  r.temperature = b.temp_c100 / 10;  // 0.1 deg C
  r.voltage = static_cast<int32_t>(b.volt_mv);
  r.current = b.curr_ma;
  uint32_t full = b.full_mah ? b.full_mah : b.design_mah;
  r.charge = full ? static_cast<int32_t>(static_cast<uint64_t>(full) * cap / 100u) : -1;
  r.cycles = b.cycles ? static_cast<int32_t>(b.cycles) : -1;
  battery::report(r);
}

void* battery_feeder_main(void* arg) {
  int fd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  for (;;) {
    if (fd < 0) {
      DkmsBatteryState init{};
      fd = open_battery_stream(&init);
      if (fd < 0) {
        usleep(2000 * 1000);
        continue;
      }
      publish_battery_state(init);
    }
    DkmsBatteryState evt{};
    while (recv_battery_event(fd, &evt)) {
      publish_battery_state(evt);
    }
    close(fd);
    fd = -1;
    usleep(1000 * 1000);
  }
  return nullptr;
}

}  // namespace

void start_battery_feeder() {
  DkmsBatteryState init{};
  int fd = open_battery_stream(&init);
  if (fd < 0) return;
  publish_battery_state(init);
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (create_host_thread(&t, &attr, battery_feeder_main,
                         reinterpret_cast<void*>(static_cast<intptr_t>(fd))) != 0) {
    close(fd);
  }
  pthread_attr_destroy(&attr);
}

}  // namespace idroid::host_hw
