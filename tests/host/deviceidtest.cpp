// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/device_id: clean-room per-installation identity generation,
// parsing/formatting validation, atomic persistence on /private/var, xART gigalocker
// creation, uniqueness across roots, and per-boot session UUID rotation.
//   scripts/test-host.sh
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../../kernel/device_id.h"
#include "../../kernel/path.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static bool is_uuid_v4(const char* s) {
  if (!s || strlen(s) != 36) return false;
  if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
  if (s[14] != '4') return false;
  char v = s[19];
  return v == '8' || v == '9' || v == 'A' || v == 'B';
}

static bool is_laa_unicast(const uint8_t m[6]) {
  return (m[0] & 0x03u) == 0x02u && (m[1] || m[2] || m[3] || m[4] || m[5]);
}

static std::string make_temp_dir(const char* prefix) {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char buf[256];
  snprintf(buf, sizeof buf, "%s/%s.XXXXXX", tmp, prefix);
  char* d = mkdtemp(buf);
  if (!d) {
    perror("mkdtemp");
    exit(1);
  }
  return d;
}

int main() {
  // 1. Generation & format/parse round-trip.
  device_id::Data a{}, b{};
  check(device_id::generate(&a), "generate A");
  check(device_id::generate(&b), "generate B");
  check(strlen(a.serial) == 12, "serial length 12");
  check(strlen(a.mlb) == 17, "mlb length 17");
  check(is_uuid_v4(a.uuid_str), "uuid is RFC 4122 v4");
  check(a.ecid != 0, "ecid non-zero");
  check(is_laa_unicast(a.mac_wifi), "wifi MAC is LAA unicast");
  check(is_laa_unicast(a.mac_bt), "bt MAC is LAA unicast");
  check(is_laa_unicast(a.mac_eth), "eth MAC is LAA unicast");
  check(memcmp(a.mac_wifi, a.mac_bt, 6) != 0 && memcmp(a.mac_wifi, a.mac_eth, 6) != 0 &&
            memcmp(a.mac_bt, a.mac_eth, 6) != 0,
        "three MACs are distinct");
  check(strcmp(a.serial, b.serial) != 0 && strcmp(a.uuid_str, b.uuid_str) != 0 && a.ecid != b.ecid,
        "two generated identities differ");

  char text[512];
  check(device_id::format(a, text, sizeof text), "format A");
  device_id::Data parsed{};
  check(device_id::parse(text, strlen(text), &parsed), "parse formatted A");
  check(strcmp(parsed.serial, a.serial) == 0 && strcmp(parsed.mlb, a.mlb) == 0 &&
            strcmp(parsed.uuid_str, a.uuid_str) == 0 && memcmp(parsed.uuid_bytes, a.uuid_bytes, 16) == 0 &&
            parsed.ecid == a.ecid && memcmp(parsed.mac_wifi, a.mac_wifi, 6) == 0 &&
            memcmp(parsed.mac_bt, a.mac_bt, 6) == 0 && memcmp(parsed.mac_eth, a.mac_eth, 6) == 0,
        "format/parse round-trip matches exactly");

  // Reject malformed / invalid values (multicast MAC, zero ECID, zero UUID, incomplete).
  const char* bad_multicast =
      "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\nuuid=9A3F4E1B-2C8D-4A7E-9B12-4F8C3D2E1A09\n"
      "ecid=004A9F2C18B7E301\nmac_wifi=03:9A:3F:4E:1B:2C\nmac_bt=02:9A:3F:4E:1B:2D\nmac_eth=02:9A:3F:4E:1B:2E\n";
  check(!device_id::parse(bad_multicast, strlen(bad_multicast), &parsed), "reject multicast MAC");
  const char* bad_zero_ecid =
      "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\nuuid=9A3F4E1B-2C8D-4A7E-9B12-4F8C3D2E1A09\n"
      "ecid=0000000000000000\nmac_wifi=02:9A:3F:4E:1B:2C\nmac_bt=02:9A:3F:4E:1B:2D\nmac_eth=02:9A:3F:4E:1B:2E\n";
  check(!device_id::parse(bad_zero_ecid, strlen(bad_zero_ecid), &parsed), "reject zero ECID");
  const char* bad_zero_uuid =
      "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\nuuid=00000000-0000-0000-0000-000000000000\n"
      "ecid=004A9F2C18B7E301\nmac_wifi=02:9A:3F:4E:1B:2C\nmac_bt=02:9A:3F:4E:1B:2D\nmac_eth=02:9A:3F:4E:1B:2E\n";
  check(!device_id::parse(bad_zero_uuid, strlen(bad_zero_uuid), &parsed), "reject zero UUID");
  const char* incomplete = "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\n";
  check(!device_id::parse(incomplete, strlen(incomplete), &parsed), "reject incomplete identity");

  // 2. Root without /private/var stays inactive (synthetic test roots keep registry defaults).
  std::string bare = make_temp_dir("deviceid-bare");
  device_id::reset_for_test();
  path::set_root(bare.c_str());
  bool created = true;
  device_id::init(&created);
  check(!device_id::active() && !created, "bare root without /private/var stays inactive");
  check(is_uuid_v4(device_id::boot_session_uuid()), "boot_session_uuid is valid v4 even on bare root");

  // 3. Root with /private/var generates, persists, and touches /private/xarts/<uuid>.gl.
  std::string root1 = make_temp_dir("deviceid-root1");
  mkdir((root1 + "/private").c_str(), 0755);
  mkdir((root1 + "/private/var").c_str(), 0755);
  mkdir((root1 + "/private/xarts").c_str(), 0755);

  device_id::reset_for_test();
  path::set_root(root1.c_str());
  device_id::init(&created);
  check(device_id::active() && created, "first boot creates persisted identity");
  std::string serial1 = device_id::serial();
  std::string mlb1 = device_id::mlb();
  std::string uuid1 = device_id::uuid_str();
  uint64_t ecid1 = device_id::ecid();
  uint8_t wifi1[6];
  memcpy(wifi1, device_id::mac_wifi(), 6);
  std::string boot1 = device_id::boot_session_uuid();

  struct stat st{};
  check(stat((root1 + "/private/var/db/idroid/device-identity").c_str(), &st) == 0 && (st.st_mode & 0777) == 0644,
        "persisted file exists with mode 0644");
  check(stat((root1 + "/private/xarts/" + uuid1 + ".gl").c_str(), &st) == 0,
        "matching xART gigalocker created");

  // Reloading on the same root keeps the exact identity and rotates kern.bootsessionuuid.
  device_id::reset_for_test();
  device_id::init(&created);
  check(device_id::active() && !created, "second boot loads existing identity without recreating");
  check(serial1 == device_id::serial() && mlb1 == device_id::mlb() && uuid1 == device_id::uuid_str() &&
            ecid1 == device_id::ecid() && memcmp(wifi1, device_id::mac_wifi(), 6) == 0,
        "identity persisted identically across boots");
  check(is_uuid_v4(device_id::boot_session_uuid()) && boot1 != device_id::boot_session_uuid(),
        "kern.bootsessionuuid rotates per boot");

  // 4. Separate installation root gets a distinct identity.
  std::string root2 = make_temp_dir("deviceid-root2");
  mkdir((root2 + "/private").c_str(), 0755);
  mkdir((root2 + "/private/var").c_str(), 0755);
  device_id::reset_for_test();
  path::set_root(root2.c_str());
  device_id::init(&created);
  check(device_id::active() && created, "second root creates its own identity");
  check(serial1 != device_id::serial() && uuid1 != device_id::uuid_str() && ecid1 != device_id::ecid(),
        "two roots have unique identities");

  std::error_code ec;
  std::filesystem::remove_all(bare, ec);
  std::filesystem::remove_all(root1, ec);
  std::filesystem::remove_all(root2, ec);
  if (failures) {
    fprintf(stderr, "deviceidtest: %d failures\n", failures);
    return 1;
  }
  printf("deviceidtest: done\n");
  return 0;
}
