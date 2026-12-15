// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of level 7's join profile rules (WifiProfile.h), which the kext's sysctl and the tablet's sm8750-wifi-join both
// apply: what a usable profile is, and that a wipe leaves nothing behind. The profiles here are made up for the test: no
// network of anyone's.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. profile_host.cpp -o /tmp/profile_host && /tmp/profile_host
#include "WifiProfile.h"
#include <cstdio>
#include <cstring>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static sm8750_wifi_profile base(uint8_t security)
{
  sm8750_wifi_profile p;
  std::memset(&p, 0, sizeof p);
  p.magic = SM8750_WIFI_PROFILE_MAGIC;
  p.version = SM8750_WIFI_PROFILE_VERSION;
  p.security = security;
  std::memcpy(p.ssid, "test-network", 12);
  p.ssid_len = 12;
  if (security == Sm8750WifiSecWpa2Psk || security == Sm8750WifiSecSae) {
    std::memcpy(p.psk, "correct horse", 13);
    p.psk_len = 13;
  }
  return p;
}

int main()
{
  sm8750_wifi_profile p = base(Sm8750WifiSecWpa2Psk);
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  p = base(Sm8750WifiSecOpen);
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  // the structure itself
  CHECK(sm8750_wifi_profile_problem(nullptr, sizeof p));
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p - 1));
  p.magic = 0;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  p = base(Sm8750WifiSecOpen);
  p.version = 2;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  // the name
  p = base(Sm8750WifiSecOpen);
  p.ssid_len = 0;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  p.ssid_len = 33;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  p.ssid_len = 32;
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  // the passphrase: none for an open network; 8 to 63 printable, or 64 hex, for WPA2-PSK
  p = base(Sm8750WifiSecOpen);
  p.psk_len = 8;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  p = base(Sm8750WifiSecWpa2Psk);
  p.psk_len = 7;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  p.psk_len = 0;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  std::memset(p.psk, 'a', 63);
  p.psk_len = 63;
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  p.psk[10] = 0x07;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  std::memset(p.psk, 'F', 64);
  p.psk_len = 64;
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  p.psk[63] = 'g';
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  p = base(7);
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  // the addresses
  p = base(Sm8750WifiSecOpen);
  p.flags = Sm8750WifiProfileBssid;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));   // all zeros
  p.bssid[0] = 0x01;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));   // a group address
  p.bssid[0] = 0x02;
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  p.flags |= Sm8750WifiProfileMac;
  p.mac[0] = 0x00;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));   // a station address that is not locally administered
  p.mac[0] = 0x02;
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  p.flags |= 1u << 5;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p));
  // the wipe
  p = base(Sm8750WifiSecWpa2Psk);
  sm8750_wifi_profile_wipe(&p);
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&p);
  bool clean = true;
  for (unsigned i = 0; i < sizeof p; ++i) clean = clean && !bytes[i];
  CHECK(clean);
  CHECK(std::strcmp(sm8750_wifi_security_name(Sm8750WifiSecWpa2Psk), "WPA2-PSK") == 0);
  CHECK(std::strcmp(sm8750_wifi_security_name(Sm8750WifiSecSae), "WPA3-SAE") == 0);
  CHECK(std::strcmp(sm8750_wifi_security_name(Sm8750WifiSecWpa2Enterprise), "WPA2-Enterprise") == 0);
  CHECK(std::strcmp(sm8750_wifi_security_name(Sm8750WifiSecWpa2EnterpriseSha256), "WPA2-Enterprise-SHA256") == 0);
  CHECK(sm8750_wifi_security_is_enterprise(Sm8750WifiSecWpa2Enterprise));
  CHECK(sm8750_wifi_security_is_enterprise(Sm8750WifiSecWpa2EnterpriseSha256));
  CHECK(!sm8750_wifi_security_is_enterprise(Sm8750WifiSecWpa2Psk));
  // Enterprise profiles carry no PSK (macOS eapolclient supplies MSK after association)
  const uint8_t entSecs[] = {Sm8750WifiSecWpa2Enterprise, Sm8750WifiSecWpa2EnterpriseSha256};
  for (uint8_t sec : entSecs) {
    p = base(sec);
    CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
    p.psk_len = 8;
    std::memset(p.psk, 'a', 8);
    CHECK(sm8750_wifi_profile_problem(&p, sizeof p) != nullptr);
  }
  // WPA3-SAE: 8..64 non-control bytes; 64-hex raw PSK reserved for WPA2
  p = base(Sm8750WifiSecSae);
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  std::memset(p.psk, 'z', 64);
  p.psk_len = 64;
  CHECK(!sm8750_wifi_profile_problem(&p, sizeof p));
  std::memset(p.psk, 'A', 64);
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p) != nullptr);
  p.psk[0] = 0x1f;
  p.psk_len = 12;
  CHECK(sm8750_wifi_profile_problem(&p, sizeof p) != nullptr);
  // the file's text (sm8750_wifi_profile_parse, shared by the helper and the kext)
  {
    const char text[] = "# the owner's network\r\nssid=my home\r\nsecurity=wpa2-psk\r\npsk=correct horse\r\n\r\n"
                        "bssid=3c:52:a1:10:20:30\n";
    sm8750_wifi_profile q;
    CHECK(sm8750_wifi_profile_parse(reinterpret_cast<const uint8_t *>(text), sizeof text - 1, &q) == nullptr);
    CHECK(q.ssid_len == 7 && std::memcmp(q.ssid, "my home", 7) == 0 && q.security == Sm8750WifiSecWpa2Psk);
    CHECK(q.psk_len == 13 && (q.flags & Sm8750WifiProfileBssid) && q.bssid[0] == 0x3c && q.bssid[5] == 0x30);
    const char open[] = "ssid=cafe\nsecurity=open\n";
    CHECK(sm8750_wifi_profile_parse(reinterpret_cast<const uint8_t *>(open), sizeof open - 1, &q) == nullptr);
    CHECK(q.security == Sm8750WifiSecOpen && q.psk_len == 0 && q.ssid_len == 4);
    const char sae[] = "ssid=wpa3\nsecurity=wpa3-sae\npsk=sae passphrase\n";
    CHECK(sm8750_wifi_profile_parse(reinterpret_cast<const uint8_t *>(sae), sizeof sae - 1, &q) == nullptr);
    CHECK(q.security == Sm8750WifiSecSae && q.psk_len == 14 && q.ssid_len == 4);
    // a file still being written: no final newline (a passphrase cut short would pass every other rule)
    const char half[] = "ssid=cafe\nsecurity=wpa2-psk\npsk=correct hor";
    CHECK(sm8750_wifi_profile_parse(reinterpret_cast<const uint8_t *>(half), sizeof half - 1, &q) != nullptr);
    const char nonl[] = "ssid=cafe\nsecurity=open";
    CHECK(sm8750_wifi_profile_parse(reinterpret_cast<const uint8_t *>(nonl), sizeof nonl - 1, &q) != nullptr);
    sm8750_wifi_profile_stamp s1 = {7, 99, 1, 2, 3, 4}, s2 = s1;
    CHECK(sm8750_wifi_profile_stamp_same(&s1, &s2));
    s2.ctime_nsec = 5;   // a chmod
    CHECK(!sm8750_wifi_profile_stamp_same(&s1, &s2));
    const char *bad[] = {"ssid=x\nsecurity=wep\n", "ssid=x\n", "ssid=x\nsecurity=open\ncolour=blue\n",
                         "ssid=x\nsecurity=wpa2-psk\npsk=short\n", "ssid=x\nsecurity=open\nmac=02:00:00:00:00\n",
                         "ssid=012345678901234567890123456789012\nsecurity=open\n"};
    for (const char *b : bad)
      CHECK(sm8750_wifi_profile_parse(reinterpret_cast<const uint8_t *>(b), uint32_t(std::strlen(b)), &q) != nullptr);
  }
  std::printf(failures ? "profile_host: %d check(s) failed\n" : "profile_host: all passed\n", failures);
  return failures ? 1 : 0;
}
