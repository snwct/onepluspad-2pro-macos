// SPDX-License-Identifier: BSD-2-Clause-Patent
// ConvenientPower CPS8601 inductive pen charger register map, IRQ/EPT bitfields,
// hardware timings, and ASK packet codecs.
// Hardware reference:
//   - linux-sm8750 drivers/power/supply/cps8601.c (lines 46-159, 268-344, 430-457, 837-1035)
//   - stock OPD2413 ColorOS 17 oplus_wireless_pen.ko (cps_comm_reg, cps_tx_reg,
//     cps_wls_chrg_probe, cps_wls_irq_handler, cps_get_cali_status)
#pragma once
#include <stdint.h>

namespace erhaipencharger {

// Normal-mode 16-bit big-endian register addresses; multi-byte values are little-endian
// transferred one byte per I2C transaction (cps8601.c:46-66,430-457; stock cps_comm_reg/cps_tx_reg).
constexpr uint16_t kRegChipId = 0x0000u;     // 2B R, expect 0x8601 (cps8601.c:46,68)
constexpr uint16_t kRegFwVer = 0x0002u;      // 2B R, MTP firmware version (cps8601.c:47)
constexpr uint16_t kRegIrqClear = 0x0005u;   // 2B W, write 0xffff before reading status (cps8601.c:48,907)
constexpr uint16_t kRegIrqStatus = 0x0007u;  // 2B R, active IRQ flags (cps8601.c:49)
constexpr uint16_t kRegIrqAck = 0x0009u;     // 2B W, write back status to ack (cps8601.c:50,913)
constexpr uint16_t kRegCtrl = 0x000bu;       // 1B RW, command bits (cps8601.c:51)
constexpr uint16_t kRegPingCnt = 0x0010u;    // 1B R (cps8601.c:52)
constexpr uint16_t kRegPingWidth = 0x0011u;  // 2B R (cps8601.c:53)
constexpr uint16_t kRegOcpTh = 0x0028u;      // 2B W, OCP threshold (cps8601.c:54)
constexpr uint16_t kRegOvpTh = 0x002au;      // 2B W, OVP threshold (cps8601.c:56)
constexpr uint16_t kRegLvpTh = 0x002cu;      // 2B W, LVP threshold (cps8601.c:55)
constexpr uint16_t kRegFodTh = 0x002fu;      // 2B W, FOD threshold (cps8601.c:57)
constexpr uint16_t kRegTxVoltage = 0x0034u;  // 2B R, mV (cps8601.c:58)
constexpr uint16_t kRegTxCurrent = 0x0038u;  // 2B R, mA (cps8601.c:59)
constexpr uint16_t kRegEptCode = 0x003eu;    // 2B R LE (stock cps_tx_reg[41] len=2; cps8601.c:60,159)
constexpr uint16_t kRegRxFrame = 0x0040u;    // 11x 1B R ASK FIFO 0x0040..0x004a (cps8601.c:66,870-874)
constexpr uint16_t kRegCaliTimes = 0x005au;  // 1B R, read-only factory MTP calibration count (stock cps_tx_reg[24])

constexpr uint16_t kChipId = 0x8601u;        // cps8601.c:68
constexpr uint16_t kIrqClearAll = 0xffffu;   // cps8601.c:48,907
constexpr unsigned kRxFrameBytes = 11u;      // cps8601.c:66,870

// CTRL (0x000b) bits: bit 5 clears EPT latch on detach (stock cps_wls_irq_handler);
// bits 1 and 3 latch the MCU off until a full rail cycle and must never be written (cps8601.c:332-335).
constexpr uint8_t kCtrlLatchOffMask = 0x0au;
constexpr uint8_t kCtrlClearEpt = 0x20u;

// IRQ_STATUS (0x0007) bits (cps8601.c:149-156).
constexpr uint16_t kIrqTxWakeup = 1u << 0;
constexpr uint16_t kIrqPingOk = 1u << 1;
constexpr uint16_t kIrqRxFrame = 1u << 5;
constexpr uint16_t kIrqChgState = 1u << 6;
constexpr uint16_t kIrqRxAttach = 1u << 9;
constexpr uint16_t kIrqRxDetach = 1u << 10;
constexpr uint16_t kIrqQCali = 1u << 12;
constexpr uint16_t kIrqMislocated = 1u << 13;

// EPT_CODE (0x003e, 16-bit LE) masks (stock cps_wls_irq_handler; cps8601.c:159).
constexpr uint16_t kEptFaultMask = 0x0ec0u;  // OCP/OVP/FOD/OTP fault bits -> inhibit charging
constexpr uint16_t kEptLvpBit = 0x0100u;     // LVP under-voltage bit -> retry hboost

// Hardware timings and retry budgets (every value from linux-sm8750 cps8601.c and stock oplus_wireless_pen.ko).
// cps8601.c:131,304-314: sleep asserted 20 ms ahead of sw_en (20/20 I2C ACK vs 14/20 behind).
constexpr uint32_t kWakeLeadMs = 20u;
// cps8601.c:132,316: stock TX_WAKEUP_WAIT_MS after sw_en rises.
constexpr uint32_t kWakeWaitMs = 2500u;
// cps8601.c:321-327: stock cps_wls_hardware_reset() sw_en low/high pulse duration.
constexpr uint32_t kHwResetPulseMs = 50u;
// cps8601.c:130,980-985: stock cps_wls_chipid_check() 5 attempts, 100 ms apart.
constexpr unsigned kIdRetries = 5u;
constexpr uint32_t kIdRetryMs = 100u;
// cps8601.c:276 (512 ms ACK wait); stock set_boost_work_func (60 rounds, 500 ms refusal delay;
// stock wireless_pen_send_hboost_volt_req waits 625 jiffies = 2500 ms per request).
constexpr unsigned kHboostMaxRounds = 60u;
constexpr uint32_t kHboostTimeoutMs = 512u;
constexpr uint32_t kHboostRetryMs = 500u;
// cps8601.c:1028-1034: up to 3 bring-up retries spaced 15 s apart on early ADSP/I2C failure.
constexpr unsigned kInitMaxRetries = 3u;
constexpr uint32_t kInitRetryMs = 15000u;
// stock oplus_wireless_pen.ko cps_wls_chrg_probe: default tx,enable_expired_time = 120 minutes.
constexpr uint64_t kMaxChargeMs = 120ULL * 60ULL * 1000ULL;

// ASK packet headers (cps8601.c:842-884; stock cps_wls_irq_handler).
constexpr uint8_t kAskHdrMac = 0x48u;
constexpr uint8_t kAskCmdMacCheck = 0xc1u;
constexpr uint8_t kAskCmdMacHi = 0xb6u;
constexpr uint8_t kAskCmdMacLo = 0xb7u;
constexpr uint8_t kAskHdrSoc = 0x28u;
constexpr uint8_t kAskCmdSocStop = 0x17u;
constexpr uint64_t kInvalidBleMac = 0xffffffffffffULL;

enum class AskKind : uint8_t {
    Unknown = 0,
    MacCheck = 1,
    MacAddr = 2,
    SocStop = 3,
};

struct AskFrame {
    AskKind kind;
    uint32_t macCheck;   // 24-bit LE checksum when kind == MacCheck
    uint64_t macAddr;    // 48-bit unpacked BLE address when kind == MacAddr
    uint8_t soc;         // reported battery percentage when kind == SocStop
};

// Decodes an 11-byte ASK packet read from 0x0040..0x004a (cps8601.c:837-885; stock cps_wls_irq_handler).
inline AskFrame decodeAskFrame(const uint8_t frame[kRxFrameBytes])
{
    AskFrame out = {};
    if (frame[0] == kAskHdrSoc && frame[1] == kAskCmdSocStop) {
        out.kind = AskKind::SocStop;
        out.soc = frame[2];
        return out;
    }
    if (frame[0] != kAskHdrMac) return out;
    if (frame[1] == kAskCmdMacCheck) {
        out.kind = AskKind::MacCheck;
        out.macCheck = uint32_t(frame[2]) | (uint32_t(frame[3]) << 8) | (uint32_t(frame[4]) << 16);
        return out;
    }
    if (frame[1] == kAskCmdMacHi && frame[5] == kAskHdrMac && frame[6] == kAskCmdMacLo) {
        uint64_t addr = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const uint8_t a = frame[2 + i], b = frame[7 + i];
            addr |= uint64_t(uint8_t((a << 4) | (b >> 4))) << (8 * i);
            addr |= uint64_t(uint8_t((b << 4) | (a >> 4))) << (24 + 8 * i);
        }
        out.kind = AskKind::MacAddr;
        out.macAddr = addr;
    }
    return out;
}

// Verifies 48-bit BLE MAC against 24-bit XOR checksum (cps8601.c:857-858; stock cps_ble_mac_valid).
constexpr bool validateBleMac(uint64_t addr, uint32_t check)
{
    return addr != 0 && addr != kInvalidBleMac && (((addr >> 24) ^ addr) & 0xffffffu) == (check & 0xffffffu);
}

// Formats a 48-bit MAC as uppercase "XX:XX:XX:XX:XX:XX" (buf must be at least 18 bytes).
inline void formatBleMac(uint64_t addr, char out[18])
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned i = 0; i < 6; ++i) {
        const uint8_t byte = uint8_t(addr >> (40u - i * 8u));
        out[i * 3 + 0] = kHex[byte >> 4];
        out[i * 3 + 1] = kHex[byte & 0x0fu];
        out[i * 3 + 2] = i < 5 ? ':' : '\0';
    }
}

}  // namespace erhaipencharger
