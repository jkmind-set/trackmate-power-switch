// ============================================================================
// TrackMate Remote Power Switch — ESP32-S3 Firmware Skeleton
//
// Board target: Aideepen ESP32-S3 single-channel 10A relay module (DC 5–60V in)
// Framework:    Arduino-ESP32 (PlatformIO)
//
// IMPORTANT:
//   - Relay GPIO and ADC1 GPIO are NOT hardcoded (see hardware_config.h).
//   - Copy include/secrets.h.example -> include/secrets.h before building.
//   - Verify pinout & polarity on the bench with NO TrackMate load first!
// ============================================================================

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_wifi.h>
#include <time.h>

#include "hardware_config.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Missing firmware/include/secrets.h — copy secrets.h.example and fill in local credentials."
#endif

// ----------------------------------------------------------------------------
// Types & State
// ----------------------------------------------------------------------------

enum class PowerState : uint8_t {
  kRelayOpen = 0,          // TrackMate OFF; OTA permitted
  kRelayClosed = 1,        // TrackMate ON; OTA strictly disabled
  kStoppingMotors = 2,     // Pre-shutdown: wait for TrackMate standstill
  kWaitingPiShutdown = 3,  // Shutdown sent; waiting for Pi heartbeat to drop
  kSettlingPiHalt = 4,     // Heartbeat stopped; waiting 6s for ext4 sync/halt
};

struct BridgeSnapshot {
  bool bridgeReachable = false;
  bool powerDaemonReachable = false;
  bool moving = false;
  bool charging = false;
  bool batteryStale = true;
  int batteryMv = -1;
  int batteryPct = -1;
  String navState = "unknown";
  uint32_t updatedAtMs = 0;
};

struct BatteryReading {
  bool valid = false;
  int mv = -1;
  int pct = -1;
  bool charging = false;
  const char* source = "none";
};

// ----------------------------------------------------------------------------
// Globals
// ----------------------------------------------------------------------------

static Preferences gPrefs;
static WiFiClientSecure gTlsClient;
static PubSubClient gMqtt(gTlsClient);

static bool gRelayClosed = false;
static PowerState gFsmState = PowerState::kRelayOpen;
static bool gOtaActive = false;
static bool gNtpConfigured = false;
static bool gPendingHardOff = false;
static bool gShutdownIsLowBattery = false;
static bool gLowBattEscalatedSent = false;
static uint8_t gConsecutivePiDownPolls = 0;
static bool gLowBattWarnSent = false;
static bool gLowBattShutdownTriggered = false;

static uint32_t gFsmEnteredAtMs = 0;
static uint32_t gLastBridgePollMs = 0;
static uint32_t gLastMqttStatePubMs = 0;
static uint32_t gLastWifiRetryMs = 0;
static uint32_t gLastMqttRetryMs = 0;
static uint32_t gLowBattSinceMs = 0;

static BridgeSnapshot gPi;
static BatteryReading gBattery;

static String gTopicState;
static String gTopicCmd;
static String gTopicAvailability;
static String gTopicEvent;

// ----------------------------------------------------------------------------
// Helpers: Relay & NVS Persistence
// ----------------------------------------------------------------------------

static const char* fsmStateName(PowerState s) {
  switch (s) {
    case PowerState::kRelayOpen:
      return "relay_open";
    case PowerState::kRelayClosed:
      return "relay_closed";
    case PowerState::kStoppingMotors:
      return "stopping_motors";
    case PowerState::kWaitingPiShutdown:
      return "waiting_pi_shutdown";
    case PowerState::kSettlingPiHalt:
      return "settling_pi_halt";
    default:
      return "unknown";
  }
}

static bool isRelayGpioConfigured() {
  return kRelayGpio >= 0;
}

static void driveRelayHardware(bool closed) {
  if (!isRelayGpioConfigured()) {
    return;
  }
  const uint8_t level = (closed == kRelayActiveHigh) ? HIGH : LOW;
  digitalWrite(kRelayGpio, level);
}

static void driveStatusLed(bool on) {
  if (kStatusLedGpio < 0) return;
  digitalWrite(kStatusLedGpio, (on == kStatusLedActiveHigh) ? HIGH : LOW);
}

// Restores relay state from NVS as the VERY FIRST action on boot (before Wi-Fi).
// First boot / missing NVS key safely defaults to OPEN (false).
static void restoreRelayFromNvsImmediate() {
  gPrefs.begin("pwr", false);
  const bool savedClosed = gPrefs.getBool("relay_on", false);
  gRelayClosed = savedClosed;
  gFsmState = savedClosed ? PowerState::kRelayClosed : PowerState::kRelayOpen;

  if (isRelayGpioConfigured()) {
    // Write output latch BEFORE setting OUTPUT mode to avoid a spurious glitch.
    driveRelayHardware(savedClosed);
    pinMode(kRelayGpio, OUTPUT);
    driveRelayHardware(savedClosed);
  }
  if (kStatusLedGpio >= 0) {
    driveStatusLed(savedClosed);
    pinMode(kStatusLedGpio, OUTPUT);
  }
}

static void stopOtaIfRunning();
static void startOtaIfAllowed();
static void publishEvent(const char* eventName, const char* detail = nullptr);
static void publishState();

static void setRelayState(bool closed, const char* reason) {
  if (!isRelayGpioConfigured()) {
    Serial.printf("[RELAY] REFUSED (%s): kRelayGpio is -1 (unverified)\n", reason);
    publishEvent("relay_gpio_unconfigured", reason);
    return;
  }

  // Strictly disable OTA BEFORE closing the relay so an OTA reboot can never
  // hard-cut a running Raspberry Pi.
  if (closed) {
    stopOtaIfRunning();
  }

  gRelayClosed = closed;
  gPrefs.putBool("relay_on", closed);
  driveRelayHardware(closed);
  driveStatusLed(closed);

  gFsmState = closed ? PowerState::kRelayClosed : PowerState::kRelayOpen;
  gFsmEnteredAtMs = millis();
  gPendingHardOff = false;
  gShutdownIsLowBattery = false;
  gLowBattEscalatedSent = false;
  gConsecutivePiDownPolls = 0;

  if (!closed) {
    gLowBattShutdownTriggered = false;
    gLowBattSinceMs = 0;
    startOtaIfAllowed();
  }

  Serial.printf("[RELAY] -> %s (%s)\n", closed ? "CLOSED (ON)" : "OPEN (OFF)", reason);
  publishState();
}

// ----------------------------------------------------------------------------
// OTA (Strictly Gated: ONLY Permitted While Relay Is OPEN)
// ----------------------------------------------------------------------------

static bool isOtaAllowed() {
  return !gRelayClosed && gFsmState == PowerState::kRelayOpen;
}

static void stopOtaIfRunning() {
  if (!gOtaActive) return;
  ArduinoOTA.end();
  gOtaActive = false;
  Serial.println("[OTA] Disabled (relay closed or transition active)");
}

static void startOtaIfAllowed() {
  if (!isOtaAllowed() || WiFi.status() != WL_CONNECTED) {
    stopOtaIfRunning();
    return;
  }
  if (gOtaActive) return;

  const String otaPass = OTA_PASSWORD;
  if (otaPass.isEmpty() || otaPass == "REPLACE_WITH_OTA_PASSWORD") {
    Serial.println("[OTA] Disabled: set a non-placeholder OTA_PASSWORD in secrets.h");
    return;
  }

  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    if (!isOtaAllowed()) {
      Serial.println("[OTA] ABORTED: relay is not OPEN!");
      publishEvent("ota_blocked_relay_closed", "OTA refused while TrackMate powered");
      // End OTA immediately; ESP32 will reject further packets.
      ArduinoOTA.end();
      gOtaActive = false;
      return;
    }
    Serial.println("[OTA] Update starting (relay confirmed OPEN)");
    publishEvent("ota_started", nullptr);
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("[OTA] Update complete, rebooting...");
  });
  ArduinoOTA.onError([](ota_error_t err) {
    Serial.printf("[OTA] Error[%u]\n", static_cast<unsigned>(err));
  });
  ArduinoOTA.begin();
  gOtaActive = true;
  Serial.println("[OTA] Ready (relay is OPEN)");
}

// ----------------------------------------------------------------------------
// Battery Reading (Dual Source: ADC1 Divider OR Bridge Polling)
// ----------------------------------------------------------------------------

static int batteryMvToPct(int mv) {
  if (mv <= 0) return 0;
  const float pct = (static_cast<float>(mv - kBatteryMinMv) /
                     static_cast<float>(kBatteryMaxMv - kBatteryMinMv)) *
                    100.0f;
  if (pct <= 0.0f) return 0;
  if (pct >= 100.0f) return 100;
  return static_cast<int>(pct + 0.5f);
}

static bool readBatteryAdc(BatteryReading& out) {
  if (kBatteryAdcGpio < 0) return false;

  // ESP32-S3 ADC1 pins are GPIO1..GPIO10. Guard against accidental ADC2 use.
  if (kBatteryAdcGpio < 1 || kBatteryAdcGpio > 10) {
    return false;
  }

  uint32_t sumPinMv = 0;
  for (uint8_t i = 0; i < kAdcOversampleCount; ++i) {
    sumPinMv += analogReadMilliVolts(kBatteryAdcGpio);
  }
  const float pinMv = static_cast<float>(sumPinMv) / kAdcOversampleCount;
  const float dividerRatio =
      (kAdcResistorTopOhms + kAdcResistorBottomOhms) / kAdcResistorBottomOhms;
  const float packMv = (pinMv * dividerRatio * kAdcCalScale) + kAdcCalOffsetMv;

  if (packMv < 3000.0f || packMv > 12000.0f) {
    // Out of plausible 2S LiPo range (floating pin or disconnected divider).
    return false;
  }

  out.valid = true;
  out.mv = static_cast<int>(packMv + 0.5f);
  out.pct = batteryMvToPct(out.mv);
  // ADC alone does not detect charger; inherit bridge charging flag if Pi is up.
  out.charging = gPi.bridgeReachable && gPi.charging;
  out.source = "adc1";
  return true;
}

static bool readBatteryFromBridge(BatteryReading& out) {
  if (!gPi.bridgeReachable || gPi.batteryStale || gPi.batteryMv <= 0 ||
      gPi.batteryPct < 0) {
    return false;
  }
  out.valid = true;
  out.mv = gPi.batteryMv;
  out.pct = gPi.batteryPct;
  out.charging = gPi.charging;
  out.source = "bridge";
  return true;
}

static void updateBatteryReading() {
  BatteryReading next;
  if (kBatterySourceMode == BatterySourceMode::kAdcOnly) {
    readBatteryAdc(next);
  } else if (kBatterySourceMode == BatterySourceMode::kBridgeOnly) {
    readBatteryFromBridge(next);
  } else {
    // kAuto: prefer ADC1 when wired/calibrated; fall back to bridge telemetry.
    if (!readBatteryAdc(next)) {
      readBatteryFromBridge(next);
    }
  }
  gBattery = next;
}

// ----------------------------------------------------------------------------
// TrackMate LAN HTTP Clients (Bridge :8090 & Host Power Daemon :8091)
// ----------------------------------------------------------------------------

static String makeUrl(uint16_t port, const char* path) {
  String url = "http://";
  url += TRACKMATE_HOST;
  url += ":";
  url += String(port);
  url += path;
  return url;
}

static bool pollTrackMateBridge() {
  if (WiFi.status() != WL_CONNECTED) {
    gPi.bridgeReachable = false;
    return false;
  }

  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  if (!http.begin(makeUrl(TRACKMATE_BRIDGE_PORT, "/api/status"))) {
    gPi.bridgeReachable = false;
    return false;
  }

  const int code = http.GET();
  if (code != 200) {
    http.end();
    gPi.bridgeReachable = false;
    return false;
  }

  const String payload = http.getString();
  http.end();

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    gPi.bridgeReachable = false;
    return false;
  }

  gPi.bridgeReachable = true;
  gPi.moving = doc["moving"] | false;
  gPi.charging = doc["charging"] | false;
  gPi.batteryStale = doc["battery_stale"] | true;
  gPi.batteryMv = doc["battery_mv"].is<int>() ? doc["battery_mv"].as<int>() : -1;
  gPi.batteryPct = doc["battery_pct"].is<int>() ? doc["battery_pct"].as<int>() : -1;
  gPi.navState = doc["nav_state"] | "unknown";
  gPi.updatedAtMs = millis();
  return true;
}

static bool pollPowerDaemonHealth() {
  if (WiFi.status() != WL_CONNECTED) {
    gPi.powerDaemonReachable = false;
    return false;
  }

  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  if (!http.begin(makeUrl(TRACKMATE_POWER_DAEMON_PORT, "/api/power/health"))) {
    gPi.powerDaemonReachable = false;
    return false;
  }
  const int code = http.GET();
  http.end();
  gPi.powerDaemonReachable = (code == 200);
  return gPi.powerDaemonReachable;
}

static bool postAuthenticated(
    uint16_t port,
    const char* path,
    const char* bearerToken,
    int* outCode = nullptr) {
  if (WiFi.status() != WL_CONNECTED) return false;

  HTTPClient http;
  http.setTimeout(kHttpTimeoutMs);
  if (!http.begin(makeUrl(port, path))) return false;

  http.addHeader("Authorization", String("Bearer ") + bearerToken);
  http.addHeader("Content-Type", "application/json");
  const int code = http.POST("{}");
  http.end();
  if (outCode) *outCode = code;
  return code >= 200 && code < 300;
}

static bool sendBridgeStop() {
  int code = 0;
  const bool ok =
      postAuthenticated(TRACKMATE_BRIDGE_PORT, "/api/stop", TRACKMATE_API_TOKEN, &code);
  Serial.printf("[BRIDGE] POST /api/stop -> HTTP %d\n", code);
  return ok;
}

static bool requestPiHostShutdown() {
  int code = 0;
  const bool ok = postAuthenticated(
      TRACKMATE_POWER_DAEMON_PORT, "/api/power/shutdown", TRACKMATE_POWER_TOKEN, &code);
  Serial.printf("[PI] POST /api/power/shutdown -> HTTP %d\n", code);
  return ok;
}

static bool isTrackMateDriving() {
  if (!gPi.bridgeReachable) return false;
  return gPi.moving || gPi.navState == "navigating" || gPi.navState == "recovering";
}

// ----------------------------------------------------------------------------
// Graceful Shutdown & Safety State Machine
// ----------------------------------------------------------------------------

static void beginGracefulShutdown(
    const char* reason,
    bool hardCutAfterStop = false,
    bool isLowBattery = false) {
  if (!gRelayClosed) {
    Serial.println("[FSM] Shutdown requested but relay is already OPEN");
    publishState();
    return;
  }

  // If a shutdown is already in progress, NEVER reset the timer or clear the
  // low-battery pack-saver flag! Only an explicit hard_off can escalate out
  // of waiting/settling.
  if (gFsmState == PowerState::kStoppingMotors ||
      gFsmState == PowerState::kWaitingPiShutdown ||
      gFsmState == PowerState::kSettlingPiHalt) {
    gShutdownIsLowBattery = gShutdownIsLowBattery || isLowBattery;
    if (!hardCutAfterStop) {
      Serial.printf(
          "[FSM] Shutdown already in progress (%s, low_batt=%d) — ignoring duplicate '%s'\n",
          fsmStateName(gFsmState), gShutdownIsLowBattery ? 1 : 0, reason);
      publishState();
      return;
    }
    if (gFsmState == PowerState::kStoppingMotors) {
      gPendingHardOff = true;
      Serial.println("[FSM] Escalated in-progress standstill wait to hard_off");
      publishState();
      return;
    }
    // Explicit hard_off while already waiting/settling: verify standstill first.
    gPendingHardOff = true;
    pollTrackMateBridge();
    if (isTrackMateDriving()) {
      sendBridgeStop();
      gFsmState = PowerState::kStoppingMotors;
      gFsmEnteredAtMs = millis();
      publishState();
      return;
    }
    setRelayState(false, "hard_off_during_shutdown");
    publishEvent("shutdown_complete", "hard_off");
    return;
  }

  gPendingHardOff = hardCutAfterStop;
  gShutdownIsLowBattery = isLowBattery;
  gLowBattEscalatedSent = false;
  gConsecutivePiDownPolls = 0;
  publishEvent("shutdown_started", reason);

  // Always check bridge nav state first — NEVER open relay while motors drive.
  pollTrackMateBridge();
  if (isTrackMateDriving()) {
    Serial.println("[FSM] TrackMate is driving! Sending /api/stop and waiting for standstill...");
    sendBridgeStop();
    gFsmState = PowerState::kStoppingMotors;
    gFsmEnteredAtMs = millis();
    publishState();
    return;
  }

  if (hardCutAfterStop) {
    setRelayState(false, "hard_off_after_standstill");
    publishEvent("shutdown_complete", "hard_off");
    return;
  }

  // Request clean OS shutdown from host power daemon (:8091).
  if (!requestPiHostShutdown()) {
    // If Wi-Fi is UP and both Pi endpoints are already unreachable, the Pi is
    // already powered off — wait briefly in settle phase before opening relay.
    pollPowerDaemonHealth();
    if (WiFi.status() == WL_CONNECTED &&
        !gPi.bridgeReachable && !gPi.powerDaemonReachable) {
      Serial.println("[FSM] Pi already unreachable — entering halt settle");
      gFsmState = PowerState::kSettlingPiHalt;
      gFsmEnteredAtMs = millis();
      publishState();
      return;
    }
    if (isLowBattery) {
      Serial.println(
          "[FSM] Low-battery shutdown POST failed — entering wait/retry with 180s emergency cutoff");
      publishEvent("shutdown_rejected", "Low-battery: retrying shutdown; 180s hard-cut armed");
      gFsmState = PowerState::kWaitingPiShutdown;
      gFsmEnteredAtMs = millis();
      publishState();
      return;
    }
    Serial.println("[FSM] Shutdown POST rejected/failed — keeping relay CLOSED");
    publishEvent("shutdown_rejected", "Check Pi power daemon & Bearer token");
    return;
  }

  gFsmState = PowerState::kWaitingPiShutdown;
  gFsmEnteredAtMs = millis();
  publishState();
}

static void stepShutdownFsm() {
  const uint32_t now = millis();
  const uint32_t elapsed = now - gFsmEnteredAtMs;

  if (gFsmState == PowerState::kStoppingMotors) {
    if (!isTrackMateDriving()) {
      Serial.println("[FSM] Standstill confirmed.");
      if (gPendingHardOff) {
        setRelayState(false, "hard_off_after_standstill");
        publishEvent("shutdown_complete", "hard_off");
      } else if (requestPiHostShutdown() || gShutdownIsLowBattery) {
        gFsmState = PowerState::kWaitingPiShutdown;
        gFsmEnteredAtMs = now;
        publishState();
      } else {
        gFsmState = PowerState::kRelayClosed;
        publishEvent("shutdown_rejected", "Standstill reached but Pi shutdown POST failed");
        publishState();
      }
      return;
    }

    if (elapsed >= kMotorStopTimeoutMs) {
      Serial.println("[FSM] Motors still reported moving at timeout — aborting shutdown!");
      gFsmState = PowerState::kRelayClosed;
      gPendingHardOff = false;
      publishEvent("shutdown_aborted_moving", "Motors did not reach standstill within 10s");
      publishState();
      return;
    }

    // Re-send E-STOP periodically while waiting for standstill.
    sendBridgeStop();
    return;
  }

  if (gFsmState == PowerState::kWaitingPiShutdown) {
    const bool wifiUp = (WiFi.status() == WL_CONNECTED);
    const bool anyAlive = gPi.bridgeReachable || gPi.powerDaemonReachable;

    // Only accept heartbeat loss as "Pi halted" when Wi-Fi is UP (otherwise a
    // Wi-Fi drop on the ESP32 looks indistinguishable from a halted Pi), AND
    // after kMinPiShutdownWaitMs with consecutive unreachable polls.
    if (wifiUp && !anyAlive) {
      if (elapsed >= kMinPiShutdownWaitMs) {
        if (gConsecutivePiDownPolls < 255) gConsecutivePiDownPolls++;
        if (gConsecutivePiDownPolls >= kPiDownConsecutivePolls) {
          Serial.println(
              "[FSM] Pi heartbeat confirmed stopped (Wi-Fi up) — entering halt settle");
          gFsmState = PowerState::kSettlingPiHalt;
          gFsmEnteredAtMs = now;
          publishState();
          return;
        }
      }
    } else {
      gConsecutivePiDownPolls = 0;
      if (!wifiUp) {
        Serial.println("[FSM] Wi-Fi down during shutdown wait — holding relay until link recovers");
      }
    }

    if (elapsed >= kPiShutdownTimeoutMs) {
      if (gShutdownIsLowBattery) {
        if (!gLowBattEscalatedSent) {
          gLowBattEscalatedSent = true;
          Serial.println(
              "[FSM] Low-battery shutdown still waiting at 60s — retrying POST; will hard-cut at 180s to protect pack");
          publishEvent(
              "low_battery_shutdown_escalated",
              "Pi still alive at 60s; will emergency hard-cut at 180s to protect 2S pack");
          requestPiHostShutdown();
        }
        if (elapsed >= kLowBatteryHardCutTimeoutMs) {
          if (isTrackMateDriving()) {
            sendBridgeStop();
            delay(300);
          }
          Serial.println("[FSM] Low-battery 180s emergency cutoff — opening relay to save 2S pack!");
          publishEvent("low_battery_emergency_cut", "Opened relay at 180s to prevent pack over-discharge");
          setRelayState(false, "low_battery_emergency_cut");
        }
      } else if (kAbortOnShutdownTimeout) {
        Serial.println("[FSM] Pi shutdown timed out (60s) — keeping relay CLOSED (safe abort)");
        gFsmState = PowerState::kRelayClosed;
        publishEvent("shutdown_timeout", "Pi still alive at 60s; use explicit hard_off if needed");
        publishState();
      } else {
        setRelayState(false, "shutdown_timeout_forced");
        publishEvent("shutdown_timeout_cut", "Opened relay after 60s timeout");
      }
    }
    return;
  }

  if (gFsmState == PowerState::kSettlingPiHalt) {
    // If Wi-Fi is up and the Pi responds again during settle, abort settle!
    if (WiFi.status() == WL_CONNECTED &&
        (gPi.bridgeReachable || gPi.powerDaemonReachable)) {
      Serial.println("[FSM] Pi responded again during settle — returning to wait");
      gConsecutivePiDownPolls = 0;
      gFsmState = PowerState::kWaitingPiShutdown;
      publishState();
      return;
    }
    if (elapsed >= kPiHaltSettleMs) {
      setRelayState(false, "graceful_shutdown_complete");
      publishEvent("shutdown_complete", "graceful");
    }
  }
}

// ----------------------------------------------------------------------------
// Low-Battery Protection
// ----------------------------------------------------------------------------

static void evaluateLowBattery() {
  if (!gBattery.valid || gBattery.charging) {
    gLowBattSinceMs = 0;
    if (gBattery.valid && gBattery.pct > kLowBatteryWarnPct + 3) {
      gLowBattWarnSent = false;
    }
    return;
  }

  const uint32_t now = millis();

  if (gBattery.pct <= kLowBatteryWarnPct && !gLowBattWarnSent) {
    gLowBattWarnSent = true;
    char msg[64];
    snprintf(msg, sizeof(msg), "Battery %d%% (%.2fV via %s)",
             gBattery.pct, gBattery.mv / 1000.0f, gBattery.source);
    publishEvent("low_battery_warn", msg);
    publishState();
  }

  if (gBattery.pct <= kLowBatteryShutdownPct) {
    if (gLowBattSinceMs == 0) {
      gLowBattSinceMs = now;
    }
    if ((now - gLowBattSinceMs) >= kLowBatteryDebounceMs &&
        !gLowBattShutdownTriggered) {
      gLowBattShutdownTriggered = true;
      if (gRelayClosed && gFsmState == PowerState::kRelayClosed) {
        Serial.printf("[BATT] Sustained <= %d%% (%d%%) — starting graceful shutdown!\n",
                      kLowBatteryShutdownPct, gBattery.pct);
        publishEvent("low_battery_shutdown", "Sustained below shutdown threshold");
        beginGracefulShutdown("low_battery", false, true);
      } else if (!gRelayClosed) {
        publishEvent("low_battery_standby", "Pack critically low while TrackMate is OFF");
      }
    }
  } else {
    gLowBattSinceMs = 0;
  }
}

// ----------------------------------------------------------------------------
// Cloud MQTT over TLS (State, Commands, Last Will)
// ----------------------------------------------------------------------------

static void publishEvent(const char* eventName, const char* detail) {
  if (!gMqtt.connected()) return;
  JsonDocument doc;
  doc["event"] = eventName;
  if (detail != nullptr) doc["detail"] = detail;
  doc["relay"] = gRelayClosed ? "on" : "off";
  doc["fsm_state"] = fsmStateName(gFsmState);
  doc["uptime_s"] = millis() / 1000;
  time_t epoch = time(nullptr);
  if (epoch > 1700000000) doc["ts"] = static_cast<long>(epoch);

  char buf[384];
  const size_t n = serializeJson(doc, buf, sizeof(buf));
  gMqtt.publish(gTopicEvent.c_str(), reinterpret_cast<const uint8_t*>(buf), n, false);
}

static void publishState() {
  if (!gMqtt.connected()) return;

  JsonDocument doc;
  doc["relay"] = gRelayClosed ? "on" : "off";
  doc["fsm_state"] = fsmStateName(gFsmState);
  doc["relay_gpio_configured"] = isRelayGpioConfigured();
  doc["ota_allowed"] = isOtaAllowed();
  doc["pi_reachable"] = gPi.bridgeReachable || gPi.powerDaemonReachable;
  doc["pi_bridge_reachable"] = gPi.bridgeReachable;
  doc["pi_moving"] = gPi.moving;
  doc["pi_nav_state"] = gPi.navState;

  if (gBattery.valid) {
    doc["battery_mv"] = gBattery.mv;
    doc["battery_v"] = serialized(String(gBattery.mv / 1000.0f, 2));
    doc["battery_pct"] = gBattery.pct;
    doc["battery_source"] = gBattery.source;
    doc["charging"] = gBattery.charging;
    doc["low_battery_warn"] = (gBattery.pct <= kLowBatteryWarnPct && !gBattery.charging);
  } else {
    doc["battery_mv"] = nullptr;
    doc["battery_v"] = nullptr;
    doc["battery_pct"] = nullptr;
    doc["battery_source"] = "none";
    doc["charging"] = false;
    doc["low_battery_warn"] = false;
  }

  doc["uptime_s"] = millis() / 1000;
  time_t epoch = time(nullptr);
  if (epoch > 1700000000) {
    doc["last_seen_epoch"] = static_cast<long>(epoch);
  } else {
    doc["last_seen_epoch"] = nullptr;
  }

  char buf[640];
  const size_t n = serializeJson(doc, buf, sizeof(buf));
  // Retained = true so phone/app immediately sees latest state on connect.
  gMqtt.publish(gTopicState.c_str(), reinterpret_cast<const uint8_t*>(buf), n, true);
  gLastMqttStatePubMs = millis();
}

static void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  String raw;
  raw.reserve(length + 1);
  for (unsigned int i = 0; i < length; ++i) {
    raw += static_cast<char>(payload[i]);
  }
  raw.trim();
  Serial.printf("[MQTT] RX %s: %s\n", topic, raw.c_str());

  String cmd;
  String confirm;
  bool bypassMotorCheck = false;

  JsonDocument doc;
  if (deserializeJson(doc, raw) == DeserializationError::Ok && doc["cmd"].is<const char*>()) {
    cmd = doc["cmd"].as<const char*>();
    confirm = doc["confirm"] | "";
    bypassMotorCheck = doc["bypass_motor_check"] | false;
  } else {
    // Allow simple plaintext "on" / "off" / "status" for quick testing.
    cmd = raw;
  }
  cmd.toLowerCase();

  if (cmd == "on") {
    if (gFsmState == PowerState::kRelayOpen) {
      setRelayState(true, "mqtt_cmd_on");
    } else {
      publishState();
    }
  } else if (cmd == "off") {
    beginGracefulShutdown("mqtt_cmd_off", false);
  } else if (cmd == "hard_off") {
    if (confirm != "FORCE_CUT") {
      Serial.println("[MQTT] hard_off rejected (missing confirm=FORCE_CUT)");
      publishEvent("hard_off_rejected", "Send {\"cmd\":\"hard_off\",\"confirm\":\"FORCE_CUT\"}");
      return;
    }
    if (bypassMotorCheck) {
      setRelayState(false, "mqtt_hard_off_bypass");
      publishEvent("shutdown_complete", "hard_off_bypass");
    } else {
      beginGracefulShutdown("mqtt_hard_off", true);
    }
  } else if (cmd == "cancel") {
    if (gFsmState == PowerState::kStoppingMotors) {
      gFsmState = PowerState::kRelayClosed;
      gPendingHardOff = false;
      publishEvent("shutdown_cancelled", "Cancelled before OS shutdown");
      publishState();
    }
  } else if (cmd == "status") {
    publishState();
  } else {
    publishEvent("unknown_cmd", cmd.c_str());
  }
}

static void ensureWifiConnected() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!gNtpConfigured) {
      configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      gNtpConfigured = true;
    }
    if (isOtaAllowed() && !gOtaActive) {
      startOtaIfAllowed();
    }
    return;
  }

  const uint32_t now = millis();
  if (now - gLastWifiRetryMs < 10000) return;
  gLastWifiRetryMs = now;

  Serial.printf("[WIFI] Connecting to %s...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  if (kEnableWifiModemSleep) {
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  }
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

static void ensureMqttConnected() {
  if (WiFi.status() != WL_CONNECTED || gMqtt.connected()) return;

  const uint32_t now = millis();
  if (now - gLastMqttRetryMs < 5000) return;
  gLastMqttRetryMs = now;

  Serial.printf("[MQTT] Connecting TLS %s:%d...\n", MQTT_HOST, MQTT_PORT);
  // Last Will: broker publishes retained "offline" if ESP32 drops unexpectedly.
  const bool ok = gMqtt.connect(
      MQTT_CLIENT_ID,
      MQTT_USERNAME,
      MQTT_PASSWORD,
      gTopicAvailability.c_str(),
      1,      // willQoS
      true,   // willRetain
      "offline");

  if (ok) {
    Serial.println("[MQTT] Connected (TLS verified)");
    gMqtt.publish(gTopicAvailability.c_str(), "online", true);
    gMqtt.subscribe(gTopicCmd.c_str(), 1);
    if (!isRelayGpioConfigured()) {
      publishEvent("relay_gpio_unconfigured", "Set kRelayGpio in hardware_config.h");
    }
    publishState();
  } else {
    Serial.printf("[MQTT] Connect failed, rc=%d\n", gMqtt.state());
  }
}

// ----------------------------------------------------------------------------
// Arduino Entrypoints
// ----------------------------------------------------------------------------

void setup() {
  // 1. FIRST ACTION ON BOOT — BEFORE Serial, BEFORE Wi-Fi!
  // Restores persisted relay state from NVS (defaults to OPEN on first boot).
  restoreRelayFromNvsImmediate();

  Serial.begin(115200);
  delay(150);
  Serial.println("\n=== TrackMate ESP32-S3 Remote Power Switch ===");
  Serial.printf("[BOOT] Restored relay=%s (kRelayGpio=%d)\n",
                gRelayClosed ? "CLOSED" : "OPEN", kRelayGpio);

  if (kBatteryAdcGpio >= 1 && kBatteryAdcGpio <= 10) {
    analogReadResolution(12);
    analogSetPinAttenuation(kBatteryAdcGpio, ADC_11db);
  }

  // Build MQTT topic strings from prefix.
  const String prefix = MQTT_TOPIC_PREFIX;
  gTopicState = prefix + "/state";
  gTopicCmd = prefix + "/cmd";
  gTopicAvailability = prefix + "/availability";
  gTopicEvent = prefix + "/event";

  // Configure TLS root CA verification (no setInsecure!).
  gTlsClient.setCACert(kMqttRootCaPem);
  gMqtt.setServer(MQTT_HOST, MQTT_PORT);
  gMqtt.setKeepAlive(kMqttKeepaliveSec);
  gMqtt.setCallback(onMqttMessage);

  // Kick off Wi-Fi asynchronously (never blocks relay restoration).
  WiFi.mode(WIFI_STA);
  if (kEnableWifiModemSleep) {
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  }
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  gLastWifiRetryMs = millis();
}

void loop() {
  ensureWifiConnected();
  ensureMqttConnected();
  gMqtt.loop();

  if (gOtaActive && isOtaAllowed()) {
    ArduinoOTA.handle();
  } else if (gOtaActive) {
    stopOtaIfRunning();
  }

  const uint32_t now = millis();
  if (now - gLastBridgePollMs >= kBridgePollIntervalMs) {
    gLastBridgePollMs = now;

    if (gRelayClosed) {
      pollTrackMateBridge();
      pollPowerDaemonHealth();
    } else {
      gPi.bridgeReachable = false;
      gPi.powerDaemonReachable = false;
      gPi.moving = false;
    }

    updateBatteryReading();
    evaluateLowBattery();

    if (gFsmState == PowerState::kStoppingMotors ||
        gFsmState == PowerState::kWaitingPiShutdown ||
        gFsmState == PowerState::kSettlingPiHalt) {
      stepShutdownFsm();
    }
  }

  if (gMqtt.connected() &&
      (now - gLastMqttStatePubMs >= kMqttStatePublishIntervalMs)) {
    publishState();
  }
}
