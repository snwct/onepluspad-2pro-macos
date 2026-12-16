#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

CC_BIN="${CC:-cc}"
CXX_BIN="${CXX:-c++}"
WARN="-Wall -Wextra -Werror"
SAN="${SAN_FLAGS--fsanitize=address,undefined -fno-sanitize-recover=all}"
FLAGS="$WARN $SAN"

python3 drivers/soc/display/dpu/board-header.py boards/erhai/board.toml "$OUT/ErhaiDpuBoard.h"

if [ -f "drivers/soc/display/tests/board-limits.py" ]; then
  python3 drivers/soc/display/tests/board-limits.py "$OUT/ErhaiDpuBoard.h"
fi

$CXX_BIN -std=c++20 -O1 $FLAGS -I"drivers/soc/display/NativeGopDisplay" \
  drivers/soc/display/tests/density.cpp -o "$OUT/density"
"$OUT/density"

$CXX_BIN -std=c++20 -O1 $FLAGS -I"$OUT" -I"drivers/soc/display/Sm8750Dpu" \
  drivers/soc/display/tests/scaling.cpp -o "$OUT/scaling"
"$OUT/scaling"

$CXX_BIN -std=c++20 -O1 $FLAGS -I"$OUT" -I"drivers/soc/display/Sm8750Dpu" \
  drivers/soc/display/tests/scanout-state.cpp -o "$OUT/scanout-state"
"$OUT/scanout-state"

mkdir -p "$OUT/host-contract/IOKit/pwr_mgt" "$OUT/host-contract/libkern/c++" "$OUT/host-contract/pexpert"
cat > "$OUT/host-contract/Sm8750HostFixture.h" << 'EOF'
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <string>

using IOReturn = int;
using kern_return_t = int;
using UInt32 = uint32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNotReady = -1, kIOPMAckImplied = 0;
constexpr unsigned kIOPMPowerStateVersion1 = 1, kIOPMPowerOn = 2, kIOPMDeviceUsable = 0x8000;
struct IOPMPowerState { unsigned long version, capabilityFlags, outputPowerCharacter, inputPowerRequirement, staticPower, unbudgetedPower, powerToAttain, timeToAttain, settleUpTime, timeToLower, settleDownTime, powerDomainBudget; };
struct OSObject {
  virtual ~OSObject() = default;
  virtual void retain() { ++refs; }
  virtual void release() { if (--refs == 0) delete this; }
  int refs = 1;
};
struct OSBoolean final : OSObject {
  bool v;
  explicit OSBoolean(bool val) : v(val) {}
  bool isTrue() const { return v; }
  void release() override {}
};
inline OSBoolean gTrueBool{true}, gFalseBool{false};
#define kOSBooleanTrue (&gTrueBool)
#define kOSBooleanFalse (&gFalseBool)
struct OSString final : OSObject {
  std::string s;
  explicit OSString(const char *c) : s(c ? c : "") {}
  static OSString *withCString(const char *c) { return new OSString(c); }
  bool isEqualTo(const char *c) const { return c && s == c; }
};
template <class T> T *OSDynamicCast(const OSObject *) { return nullptr; }
template <> inline OSBoolean *OSDynamicCast<OSBoolean>(const OSObject *o) {
  return (o == kOSBooleanTrue || o == kOSBooleanFalse) ? const_cast<OSBoolean *>(static_cast<const OSBoolean *>(o)) : nullptr;
}
template <> inline OSString *OSDynamicCast<OSString>(const OSObject *o) {
  return (o && o != kOSBooleanTrue && o != kOSBooleanFalse) ? const_cast<OSString *>(static_cast<const OSString *>(o)) : nullptr;
}
struct IOService : OSObject {
  std::map<std::string, OSObject *> props;
  ~IOService() override { for (auto &kv : props) kv.second->release(); }
  void setProperty(const char *k, OSObject *v) {
    auto it = props.find(k);
    if (it != props.end()) it->second->release();
    if (v) { v->retain(); props[k] = v; } else props.erase(k);
  }
  OSObject *getProperty(const char *k) const { auto it = props.find(k); return it == props.end() ? nullptr : it->second; }
  void PMinit() {}
  IOService *getProvider() { return nullptr; }
  void PMRegisterDevice(IOService *, IOService *) {}
  IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return 0; }
  void changePowerStateTo(unsigned long) {}
  IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return 0; }
  static IOService *getPlatform() { static IOService p; return &p; }
  static IOService *getPMRootDomain() { return nullptr; }
  static void *serviceMatching(const char *) { return nullptr; }
  static IOService *copyMatchingService(void *) { return nullptr; }
};
#define OSDynamicCast(cls, obj) OSDynamicCast<cls>(static_cast<const OSObject *>(obj))
inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
EOF
for h in IOKit/IOService.h IOKit/IOPlatformExpert.h IOKit/pwr_mgt/RootDomain.h libkern/c++/OSString.h libkern/c++/OSBoolean.h pexpert/pexpert.h; do
  echo '#include "Sm8750HostFixture.h"' > "$OUT/host-contract/$h"
done
$CXX_BIN -std=c++20 -O1 $FLAGS -I"$OUT/host-contract" -I"$OUT" -I"drivers/common/include" -I"drivers/soc/display/Sm8750Dpu" \
  drivers/soc/display/tests/display-scanout.cpp -o "$OUT/display-scanout"
"$OUT/display-scanout"

if [ -f "drivers/soc/display/tests/sleep-scanout.cpp" ]; then
  $CXX_BIN -std=c++20 -O1 $FLAGS -Idrivers/soc/display/dpu \
    drivers/soc/display/tests/sleep-scanout.cpp -o "$OUT/sleep-scanout"
  "$OUT/sleep-scanout"
fi

$CXX_BIN -std=c++20 -O1 $FLAGS -I"$OUT" -I"drivers/soc/display/Sm8750Dpu" \
  drivers/soc/display/tests/cold-link.cpp -o "$OUT/cold-link"
"$OUT/cold-link"

$CXX_BIN -std=c++20 -O1 $FLAGS -I"$OUT" -I"drivers/soc/display/Sm8750Dpu" \
  drivers/soc/display/tests/cold-path.cpp -o "$OUT/cold-path"
"$OUT/cold-path"

if [ -f "drivers/soc/display/tests/scale-policy.cpp" ]; then
  $CXX_BIN -std=c++20 -O1 $FLAGS -I"drivers/soc/display/NativeGopDisplay" \
    drivers/soc/display/tests/scale-policy.cpp -o "$OUT/scale-policy"
  "$OUT/scale-policy"
fi

if [ -f "drivers/soc/display/tests/flip-boot-back.cpp" ]; then
  $CXX_BIN -std=c++20 -O1 $FLAGS -I"drivers/soc/display/NativeGopDisplay" \
    drivers/soc/display/tests/flip-boot-back.cpp -o "$OUT/flip-boot-back"
  "$OUT/flip-boot-back"
fi

$CXX_BIN -std=c++20 -O1 -pthread $FLAGS -Idrivers/soc/display \
  drivers/soc/display/tests/swap-timeline.cpp -o "$OUT/swap-timeline"
"$OUT/swap-timeline"

$CXX_BIN -std=c++20 -O1 $FLAGS -Idrivers/soc/gpu -I"drivers/soc/display/NativeGopDisplay" \
  drivers/soc/display/tests/display-hold.cpp -o "$OUT/display-hold"
"$OUT/display-hold"

$CXX_BIN -std=c++20 -O1 $FLAGS -I"drivers/soc/display/Sm8750Dpu" \
  "drivers/soc/display/Sm8750Dpu/tests/dpu_clean_host.cpp" -o "$OUT/dpu_clean_host"
"$OUT/dpu_clean_host"

$CXX_BIN -std=c++20 -O2 $FLAGS -I"$OUT" -I"drivers/soc/display/Sm8750Dpu" \
  "drivers/soc/display/Sm8750Dpu/tests/dpu_flip_host.cpp" -o "$OUT/dpu_flip_host"
ASAN_OPTIONS=detect_leaks=0 "$OUT/dpu_flip_host"

$CXX_BIN -std=c++20 -O1 $FLAGS -I"$OUT" -I"drivers/soc/display/Sm8750Dpu" \
  "drivers/soc/display/Sm8750Dpu/tests/dpu_refresh_host.cpp" -o "$OUT/dpu_refresh_host"
"$OUT/dpu_refresh_host"

$CXX_BIN -std=c++20 -O2 $FLAGS -I"drivers/soc/display/NativeGopDisplay" \
  "drivers/soc/display/NativeGopDisplay/tests/gop_host.cpp" -o "$OUT/gop_host"
"$OUT/gop_host"
