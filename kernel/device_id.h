// SPDX-License-Identifier: GPL-3.0-or-later

// Per-installation device identity persisted on the writable Data volume
// (/private/var/db/idroid/device-identity) and shared by every kernel consumer:
// IOKit / DeviceTree (serial, MLB, IOPlatformUUID, unique-chip-id, MAC addresses),
// gethostuuid(), network interface link addresses (en0), and per-boot
// kern.bootsessionuuid.
#pragma once

#include <cstddef>
#include <cstdint>

namespace idroid::device_id {

struct Data {
  char serial[33] = {};            // uppercase ASCII alphanumeric (12 chars when generated)
  char mlb[33] = {};               // uppercase ASCII alphanumeric (17 chars when generated)
  char uuid_str[37] = {};          // uppercase RFC 4122 UUID string
  uint8_t uuid_bytes[16] = {};     // raw 16-byte UUID for gethostuuid()
  uint64_t ecid = 0;               // non-zero 64-bit unique-chip-id
  uint8_t mac_wifi[6] = {};        // LAA unicast Wi-Fi / en0 MAC
  uint8_t mac_bt[6] = {};          // LAA unicast Bluetooth MAC
  uint8_t mac_eth[6] = {};         // LAA unicast Ethernet MAC
};

// Loads <root>/private/var/db/idroid/device-identity, generating and atomically persisting
// a fresh clean-room identity if absent (only when <root>/private/var exists). Also
// generates a fresh per-boot kern.bootsessionuuid. Call once at startup before the first
// fork. Sets *created = true if a brand-new identity file was written on this call.
void init(bool* created = nullptr);

// Resets in-process cached state (for host unit tests that switch path::set_root).
void reset_for_test();

// True when a per-installation identity was loaded or created by init().
bool active();

const Data& get();
const char* serial();
const char* mlb();
const char* uuid_str();
const uint8_t* uuid_bytes();
uint64_t ecid();
const uint8_t* mac_wifi();
const uint8_t* mac_bt();
const uint8_t* mac_eth();

// Per-boot random RFC 4122 v4 UUID for kern.bootsessionuuid.
const char* boot_session_uuid();

// Pure parsing / formatting helpers exposed for host unit tests.
bool parse(const char* text, size_t len, Data* out);
bool format(const Data& id, char* out, size_t cap);
bool generate(Data* out);

}  // namespace idroid::device_id
