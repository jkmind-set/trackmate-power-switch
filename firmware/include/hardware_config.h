#pragma once

#include <stdint.h>

// ============================================================================
// TrackMate Remote Power Switch — Hardware & Policy Configuration
//
// WARNING: Parts have NOT arrived yet. Do NOT guess pin numbers!
// Before flashing to the Aideepen ESP32-S3 relay board:
//   1. Photograph BOTH sides of the board clearly.
//   2. Confirm the relay driver GPIO and polarity from the silkscreen / trace.
//   3. Confirm whether any ADC1-capable GPIO is broken out on a header.
//   4. Update the TODO constants below and verify on the bench with NO load.
// ============================================================================

// --- Relay Hardware (MUST VERIFY FROM PHYSICAL BOARD) -----------------------

// TODO(hardware): Confirm relay control GPIO from Aideepen board silkscreen /
// PCB trace inspection when the board arrives.
// Sentinel `-1` prevents driving any unverified GPIO pin by accident.
constexpr int kRelayGpio = -1;

// TODO(hardware): Confirm whether driving the relay GPIO HIGH or LOW energizes
// the onboard SRD-type 10A relay coil (verify on bench via USB-C click test).
constexpr bool kRelayActiveHigh = true;

// TODO(hardware): Optional onboard status LED GPIO (-1 if none / unverified).
constexpr int kStatusLedGpio = -1;
constexpr bool kStatusLedActiveHigh = true;

// --- Battery Voltage Source Selection ---------------------------------------

enum class BatterySourceMode : uint8_t {
  // Poll TrackMate's ROS 2 bridge (/api/status) over LAN.
  // Works with zero extra wiring on the Aideepen board, but only reports pack
  // voltage while TrackMate is powered ON.
  kBridgeOnly = 0,

  // Read pack voltage directly via external resistor divider into an ADC1 pin.
  // Works even while TrackMate is powered OFF (requires an exposed ADC1 pin).
  kAdcOnly = 1,

  // Prefer ADC1 when kBatteryAdcGpio >= 0; fall back to bridge polling when
  // TrackMate is online.
  kAuto = 2,
};

// Configurable voltage source flag.
// Defaults to kAuto so it uses the bridge now and seamlessly switches to ADC1
// once kBatteryAdcGpio is confirmed and wired.
constexpr BatterySourceMode kBatterySourceMode = BatterySourceMode::kAuto;

// --- Optional ADC1 Resistor Divider (100k / 33k) ----------------------------

// TODO(hardware): Confirm whether the Aideepen ESP32-S3 board breaks out an
// ADC1-capable pin (ESP32-S3 ADC1 = GPIO1..GPIO10).
// NEVER use ADC2 (GPIO11..GPIO20) — ADC2 conflicts with Wi-Fi on ESP32-S3!
// Sentinel `-1` disables ADC reading cleanly.
constexpr int kBatteryAdcGpio = -1;

// Resistor divider: Vpack(+) --[100k]--+--[33k]-- GND
//                                      |
//                                   ADC1 pin (+ optional 100nF cap to GND)
// Ratio = (100k + 33k) / 33k = 4.0303x
// At 8.40V (full 2S) -> 2.084V at pin (safely inside ESP32-S3 11dB ADC range).
// Static divider drain = 8.4V / 133k = ~63 uA (negligible).
constexpr float kAdcResistorTopOhms = 100000.0f;
constexpr float kAdcResistorBottomOhms = 33000.0f;

// TODO(bench): Calibrate these two constants against a trusted multimeter at
// ~7.0V and ~8.4V during bench test #8 to compensate for resistor tolerance.
constexpr float kAdcCalScale = 1.000f;
constexpr float kAdcCalOffsetMv = 0.0f;
constexpr uint8_t kAdcOversampleCount = 16;

// --- 2S LiPo Curve & Low-Battery Protection ---------------------------------

// Matches trackmate_api.py linear 2S curve (6.90V = 0%, 8.40V = 100%).
constexpr int kBatteryMinMv = 6900;
constexpr int kBatteryMaxMv = 8400;

// Configurable low-battery thresholds (percent).
constexpr int kLowBatteryWarnPct = 20;
constexpr int kLowBatteryShutdownPct = 15;

// Require sustained low-battery reading before shutting down so brief motor
// inrush voltage sags do not cause false shutdowns.
constexpr uint32_t kLowBatteryDebounceMs = 30000;

// --- Safety & Timing Constants ----------------------------------------------

// How often to poll TrackMate bridge/power daemon while relay is closed.
constexpr uint32_t kBridgePollIntervalMs = 2000;

// How often to publish retained MQTT state telemetry.
constexpr uint32_t kMqttStatePublishIntervalMs = 15000;

// Max wait for TrackMate motors to reach standstill after POST /api/stop.
constexpr uint32_t kMotorStopTimeoutMs = 10000;

// Max wait for Pi heartbeat to drop after requesting graceful shutdown.
constexpr uint32_t kPiShutdownTimeoutMs = 60000;

// Minimum elapsed time after requesting Pi shutdown before heartbeat loss can
// count as "Pi halted" (guards against transient Wi-Fi/container blips).
constexpr uint32_t kMinPiShutdownWaitMs = 15000;

// Require consecutive unreachable polls (while Wi-Fi is CONNECTED) before
// transitioning from kWaitingPiShutdown -> kSettlingPiHalt.
constexpr uint8_t kPiDownConsecutivePolls = 2;

// Extra settle delay AFTER Pi HTTP endpoints stop answering so the Pi 5 kernel
// finishes syncing filesystems and halting before the relay cuts battery power.
constexpr uint32_t kPiHaltSettleMs = 6000;

// If true, a normal user-requested shutdown that times out at 60s keeps relay
// CLOSED and alerts over MQTT (safest for filesystem integrity; user can issue
// explicit hard_off override).
constexpr bool kAbortOnShutdownTimeout = true;

// Second-stage pack protection: if a LOW-BATTERY shutdown is still stuck after
// 60s, escalate and hard-cut the relay at 3 minutes (180s) to save the 2S LiPo
// pack from irreversible over-discharge. (A damaged/flat 2S pack is worse than
// an unclean ext4 shutdown.)
constexpr uint32_t kLowBatteryHardCutTimeoutMs = 180000;

// HTTP client timeouts on local LAN.
constexpr uint16_t kHttpTimeoutMs = 2000;

// MQTT keepalive (seconds) — controls how fast Last Will fires if ESP32 drops.
constexpr uint16_t kMqttKeepaliveSec = 20;

// Enable Wi-Fi modem sleep when idle to reduce standby battery draw.
constexpr bool kEnableWifiModemSleep = true;
