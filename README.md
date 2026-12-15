# TrackMate Remote Power Switch (ESP32-S3 + Pi 5 Shutdown Daemon)

Remote power-on and graceful power-off controller for **[TrackMate](https://github.com/jkmind-set/trackmate-ros2)** — enabling away-from-home wake and clean OS shutdown over Cloud MQTT (TLS) without router port forwarding.

> **Status: Pre-Hardware Scaffolding & Design Only**
> The Aideepen ESP32-S3 relay board and SM-2P pigtails are on order and have **not** arrived yet. No GPIO pins are hardcoded, nothing has been deployed to TrackMate, and existing repos (`trackmate-ros2`, `rasp-display`, `trackmate-app`) have **not** been modified.

---

> [!CAUTION]
> **UNVERIFIED TERMINAL LABELS & PINOUT — DO NOT WIRE BEFORE INSPECTING THE PHYSICAL BOARD!**
>
> The Aideepen listing does **not** specify the relay control GPIO, active polarity, ADC pinout, or exact screw-terminal silkscreen labels. Before connecting a 2S LiPo battery:
> 1. **Photograph both sides (front & back)** of the board in clear light.
> 2. **Confirm every silkscreen label** (`VIN+`/`GND` polarity, `COM`/`NO`/`NC` relay terminals) and verify dry-contact isolation & `COM ↔ NC` continuity with a multimeter (power OFF).
> 3. **Confirm the relay driver GPIO** from silkscreen or PCB trace, update `kRelayGpio` in [`firmware/include/hardware_config.h`](firmware/include/hardware_config.h) (currently `-1` sentinel so unverified pins are never driven), and complete [`docs/BENCH_TEST_PLAN.md`](docs/BENCH_TEST_PLAN.md) with **no TrackMate load first**.

---

## Wiring Concept

Inline on TrackMate's **7.4 V 5000 mAh 2S LiPo** battery line using plug-in **SM-2P pigtails** (no cutting factory wires), a **10 A inline fuse** upstream, and common negative (`−`). The Aideepen board powers itself directly from `5–60 V` upstream of the relay so the ESP32 stays awake while TrackMate is off; the onboard 10 A relay switches **only the positive (`+`) line** to TrackMate (`COM` → `NO`).

*(Note: The spare TPS5450 buck converter is **not** used in this build — the Aideepen board's onboard `5–60 V` regulator powers the ESP32 directly from the 2S pack.)*

```text
  [1. BATTERY]          [2. FUSE]             [3. AIDEEPEN ESP32-S3]                 [5. TRACKMATE]
  7.4V 5000mAh          14AWG + 10A           (DC 5-60V in · USB-C)                  Controller + Pi 5
  2S LiPo (SM-2P)                             ┌────────────────────────┐             (SM-2P socket)
       │                                      │  ESP32-S3 (always on)  │   Wi-Fi/TLS
       ├──(+)──────[ 10A FUSE ]───┬──────────▶│ VIN+                   │   MQTT 8883    ┌──────────┐
       │                          │           │                        │ ─ ─ ─ ─ ─ ─ ─ ▶│  Cloud   │
       │                          └──────────▶│ COM ──[ 10A RELAY ]── NO ───(switched +)─▶ (+)      │
       │                                      │ GND                    │                │          │
       │                                      └──▲─────────────────────┘                │          │
       └──(−)────────────────────────────────────┴────────(common negative, never cut)──▶ (−)      │
                                                                                        └──────────┘
       [4. SM-2P PIGTAILS]: plug-in harness between battery, fuse/relay, and TrackMate socket.
```

```mermaid
flowchart LR
    B["2S LiPo 7.4V 5000mAh (SM-2P)"] -->|"Positive (+)"| F["10A Inline Fuse (14AWG)"]
    F -->|"Always-on (+)"| VIN["Aideepen VIN+ (ESP32-S3)"]
    F -->|"Relay feed (+)"| COM["Relay COM (10A SRD)"]
    COM -->|"Switched (+)"| NO["Relay NO"]
    NO -->|"SM-2P (+)"| TM["TrackMate Controller + Pi 5"]
    B -.->|"Common Negative (−)"| GND["Aideepen GND + TrackMate (−)"]
    VIN -.->|"Wi-Fi + MQTT TLS :8883"| Cloud["HiveMQ / EMQX Cloud"]
    Cloud -.->|"4G/5G / Wi-Fi"| Phone["Phone / Future App"]
    VIN -->|"LAN HTTP :8090 / :8091"| TM
```

### Optional Voltage Divider (Only If Board Breaks Out an ADC1 Pin)

If physical inspection confirms an exposed **ADC1** pin (`GPIO1`–`GPIO10`; never ADC2 `GPIO11`–`GPIO20` because ADC2 conflicts with Wi-Fi):

```text
  Vpack (+ upstream of relay, after 10A fuse)
        │
     [100 kΩ]   1% metal film
        │
        ├──────▶ ESP32-S3 ADC1 pin (kBatteryAdcGpio)
        │  └─── [100 nF ceramic cap] ──▶ GND (optional noise filter)
     [33 kΩ]    1% metal film
        │
       GND
```

- Divider ratio: `(100k + 33k) / 33k = 4.0303×`
- Full 2S (`8.40 V`) → `2.084 V` at ADC1 pin (safely inside ESP32-S3 `11 dB` attenuation range)
- Static divider drain: `~63 µA` (negligible)

---

## Repository Layout

```text
trackmate-power-switch/
├── README.md
├── .gitignore
├── docs/
│   └── BENCH_TEST_PLAN.md              # Step-by-step bench tests (no TrackMate load first)
├── firmware/
│   ├── platformio.ini                  # PlatformIO / Arduino-ESP32 config
│   ├── include/
│   │   ├── hardware_config.h           # Single TODO relay GPIO, ADC1 divider, thresholds, timings
│   │   └── secrets.h.example           # Template (copy to gitignored secrets.h)
│   └── src/
│       └── main.cpp                    # Boot-first NVS restore, TLS MQTT, shutdown FSM, OTA gate
└── pi/
    ├── trackmate_power_daemon.py       # Stdlib-only host shutdown HTTP daemon (:8091)
    ├── trackmate-power-daemon.service  # Hardened systemd unit
    ├── sudoers.trackmate-poweroff      # Scoped to exact `/usr/sbin/shutdown -h now`
    ├── power-daemon.env.example        # Environment template
    ├── INSTALL.md                      # Pi install & dry-run verification steps
    └── tests/
        └── test_power_daemon.py        # Unit tests (auth, fail-closed, motor stop, dry-run)
```

---

## Design Choices & Reasoning

### 1. Firmware Framework: Arduino-ESP32 on PlatformIO (vs Raw ESP-IDF)

- **Chosen:** **Arduino-ESP32 via PlatformIO** (`platform = espressif32`, `framework = arduino`).
- **Why:**
  - Arduino-ESP32 runs directly on top of ESP-IDF, so `Preferences` uses true wear-leveled **ESP-IDF NVS** flash, `analogReadMilliVolts()` uses Espressif's factory eFuse **ADC1 calibration**, and `esp_wifi_set_ps()` is directly callable for Wi-Fi modem-sleep power savings.
  - Keeps TLS MQTT (`WiFiClientSecure` + `PubSubClient`), JSON (`ArduinoJson`), LAN HTTP (`HTTPClient`), and gated `ArduinoOTA` in one readable, auditable C++ file (~520 lines) with deterministic PlatformIO dependency pinning.
- **Trade-off:** Raw ESP-IDF offers finer control over deep/light sleep and native `esp_https_ota` A/B rollback partitions. If bench Test 8 shows standby draw is too high even with `WIFI_PS_MAX_MODEM`, we can migrate to ESP-IDF without changing the MQTT or Pi API contract.

### 2. Pi-Side Shutdown Endpoint: Dedicated Small Host `systemd` Service (vs Extending `trackmate_api`)

- **Chosen:** **Dedicated host-side Python stdlib `systemd` service** (`pi/trackmate_power_daemon.py` on port `8091`), **not** directly inside `trackmate_api`.
- **Why:**
  1. **Docker boundary:** `trackmate_api` (`:8090`) runs inside the `MentorPi` Docker container as `ubuntu`. Giving a Docker container host `shutdown` capability requires mounting host D-Bus/systemd sockets or storing host SSH keys inside Docker — unnecessary privilege expansion.
  2. **Strict least privilege & user alignment:** Runs directly on the Pi 5 host as `User=pi` (`pi/trackmate-power-daemon.service`), matching the single-line `pi ALL=(root) NOPASSWD: /usr/sbin/shutdown -h now` rule in `pi/sudoers.trackmate-poweroff`. Container user `ubuntu` is used **only** inside `docker exec -u ubuntu MentorPi python3 -c ...` (invoked by `pi` via the `docker` group with no `sudo`).
  3. **Immune to factory `.stop_ros.sh` regressions:** The daemon runs a built-in self-safe Python ROS teardown inside `MentorPi` (skipping PID 1, itself, `ros2-daemon`, and `/ros_robot_controller/button`) rather than relying on `/home/ubuntu/.stop_ros.sh` — so it stays safe even if the `MentorPi` container is ever recreated from Hiwonder's stock image.
  4. **Fault isolation:** Even if ROS 2 or Docker freezes, the host power daemon on `:8091` remains alive so the ESP32 can still gracefully halt the OS instead of hard-cutting power.
  5. **Zero churn on existing repos:** Requires zero edits to `trackmate-ros2` during preparation.

### 3. Safety Invariants Built Into Firmware & Pi Daemon

- **Boot-first NVS restore:** `restoreRelayFromNvsImmediate()` runs as line 1 of `setup()`, before `Serial` and before Wi-Fi. First boot / erased flash defaults relay **OPEN**.
- **Never cut while motors are driving:** Before opening the relay (even on `hard_off`, unless `bypass_motor_check: true` is explicitly passed), the ESP32 polls `:8090/api/status`, sends authenticated `POST /api/stop` if `moving` / `navigating` / `recovering`, and waits up to 10 s for standstill (aborting if still moving). The Pi daemon repeats this check locally as defense-in-depth.
- **Graceful shutdown + Wi-Fi-loss guard + two-stage low-battery protection:** Requests `POST :8091/api/power/shutdown` (dedicated `TRACKMATE_POWER_TOKEN`), waits for both `:8090` and `:8091` heartbeats to stop — **only counting heartbeat loss while Wi-Fi is connected**, after a `15 s` minimum wait and `2` consecutive unreachable polls (so an ESP32 Wi-Fi drop never looks like a halted Pi) — then waits an extra **6 s** (`kPiHaltSettleMs`) for Pi 5 ext4 sync/halt before opening the relay.
  - **Idempotent / monotonic shutdown FSM:** Duplicate `off` commands during an active shutdown never reset the timer or clear `gShutdownIsLowBattery`.
  - **Normal `off` timeout (60 s):** Safe abort (`shutdown_timeout`, keeps relay closed to protect ext4; requires explicit `hard_off` override).
  - **Low-battery emergency timeout (2-stage):** At `60 s`, publishes `low_battery_shutdown_escalated` and retries `POST /api/power/shutdown`; if the Pi is still alive at **`180 s` (3 min)**, executes `low_battery_emergency_cut` and opens the relay to protect the 2S LiPo pack from irreversible deep discharge.
- **OTA strictly gated & password-protected:** `ArduinoOTA` requires a non-empty, non-placeholder `OTA_PASSWORD` from gitignored `secrets.h` (`ArduinoOTA.setPassword(OTA_PASSWORD)`) AND is disabled (`ArduinoOTA.end()`) whenever the relay is closed or transitioning — an OTA reboot can never hard-cut a running Pi.
- **Low-battery protection:** Configurable warn (`20%`) and graceful shutdown (`15%`) thresholds with `30 s` debounce (ignores motor inrush voltage sag), suppressed while `charging == true`, and ignores `battery_stale: true`. Supports ADC1, Bridge, or Auto modes.

### 4. Security & Trust Boundary

- **Cloud MQTT broker is the command trust boundary:** TLS (`:8883` with verified Root CA PEM) + broker username/password authenticate the connection. The `"confirm": "FORCE_CUT"` field on `hard_off` is an **accidental-trigger guard**, not a separate authentication factor. Anyone with publish access to `trackmate/power/cmd` on your broker can send `on`, `off`, or `hard_off` — keep the HiveMQ/EMQX cluster private to your account, use separate broker credentials with topic ACLs per device, and keep `secrets.h` out of Git.
- **LAN HTTP shutdown (`:8091`) is fail-closed with a dedicated token:** `trackmate_power_daemon.py` uses its own `/etc/trackmate/power_token` (`TRACKMATE_POWER_TOKEN`), separate from the ROS bridge token (`TRACKMATE_API_TOKEN`) to limit blast radius if one leaks. Rejects all `POST /api/power/shutdown` calls with `503` if unconfigured and `401` on token mismatch (`hmac.compare_digest`).
- **LAN OTA (`ArduinoOTA`) is double-gated:** Requires both relay **OPEN** and a real `OTA_PASSWORD` (refuses to start if left blank or at `REPLACE_WITH_OTA_PASSWORD`).

---

## MQTT Topic Contract (TLS Port `8883`)

| Topic | Direction | Retained | Payload |
|---|---|---|---|
| `trackmate/power/availability` | ESP32 → Broker | Yes | `"online"` (on connect) / `"offline"` (LWT) |
| `trackmate/power/state` | ESP32 → Broker | Yes | JSON: `relay`, `fsm_state`, `battery_v`, `battery_mv`, `battery_pct`, `battery_source`, `charging`, `low_battery_warn`, `pi_reachable`, `pi_moving`, `ota_allowed`, `relay_gpio_configured`, `uptime_s`, `last_seen_epoch` |
| `trackmate/power/cmd` | Client → ESP32 | No | `{"cmd":"on"}`, `{"cmd":"off"}`, `{"cmd":"hard_off","confirm":"FORCE_CUT"}`, `{"cmd":"cancel"}`, `{"cmd":"status"}` |
| `trackmate/power/event` | ESP32 → Broker | No | Non-retained JSON alerts (`low_battery_warn`, `low_battery_shutdown`, `shutdown_started`, `shutdown_complete`, `shutdown_timeout`, `ota_blocked_relay_closed`, etc.) |

---

## Assumptions List (Aideepen ESP32-S3 Board — Must Verify on Arrival)

Every hardware assumption made while scaffolding this repo is consolidated here:

| # | Assumption | Where Referenced | How to Verify When Board Arrives |
|---|---|---|---|
| 1 | **Relay control GPIO is unknown** (sentinel `-1` used so no wrong pin is driven) | `firmware/include/hardware_config.h` (`kRelayGpio`) | Photograph both sides; read silkscreen or trace relay transistor/optocoupler to ESP32-S3 pin. |
| 2 | **Relay drive polarity assumed active-HIGH** (`kRelayActiveHigh = true`) | `firmware/include/hardware_config.h` | Bench Test 1 (USB-C only, multimeter continuity across `COM ↔ NO`). Flip to `false` if inverted. |
| 3 | **Relay terminals are isolated dry contacts (`COM`, `NO`, `NC`)** not internally tied to `VIN+` | Wiring concept & `docs/BENCH_TEST_PLAN.md` | Multimeter continuity check (power OFF): verify `COM`/`NO`/`NC` are open to both `VIN+` and `GND`. |
| 4 | **Board's onboard `5–60 V` buck regulator runs reliably down to `6.6–6.9 V`** (low 2S LiPo) and handles brief motor-inrush voltage dips without browning out the ESP32 | Wiring concept & `hardware_config.h` | Bench PSU sweep from `8.4 V` down to `6.5 V` while Wi-Fi + relay are active; watch for brownout resets on Serial. |
| 5 | **Relay is non-latching** (re-energizing on reboot will cause a brief open glitch of tens of ms) | `firmware/src/main.cpp` (`restoreRelayFromNvsImmediate`) | Measure dropout duration on reset during Bench Test 2; confirm whether Pi 5 survives or if bulk cap/watchdog policy is needed. |
| 6 | **USB-C uses ESP32-S3 native USB CDC** (`ARDUINO_USB_MODE=1`, `ARDUINO_USB_CDC_ON_BOOT=1`) | `firmware/platformio.ini` | Plug into PC via USB-C; check `lsusb` / Device Manager (if CH340/CP2102 UART chip is present, set `ARDUINO_USB_CDC_ON_BOOT=0`). |
| 7 | **ESP32-S3 module flash/PSRAM matches `esp32-s3-devkitc-1`** | `firmware/platformio.ini` | Read exact ESP32-S3 module part number on metal shield (e.g., `WROOM-1-N16R8` vs `N8` vs `N4`) and run `esptool flash_id`. |
| 8 | **ADC1 pin breakout is unknown** (`kBatteryAdcGpio = -1` disabled by default) | `firmware/include/hardware_config.h` | Inspect board headers for any broken-out `GPIO1`–`GPIO10` (ADC1). Never use ADC2 (`GPIO11`–`GPIO20`) with Wi-Fi. |
| 9 | **Status LED GPIO is unknown** (`kStatusLedGpio = -1` disabled by default) | `firmware/include/hardware_config.h` | Inspect silkscreen/traces for user-controllable LED GPIO (separate from power/relay indicator LEDs). |
| 10 | **Relay 10 A contact rating & PCB traces handle TrackMate's 3–5 A running draw + startup inrush** at 7.4 V DC | Wiring concept | Inspect relay part number (e.g., SRD-05VDC-SL-C: 10 A @ 28 V DC) and check PCB trace width/solder reinforcement between screw terminals and relay pins. |
| 11 | **Standby current draw at 7.4 V is unknown** (depends on onboard 5–60 V buck quiescent current + power LEDs + ESP32 Wi-Fi sleep) | `docs/BENCH_TEST_PLAN.md` Test 8 | Measure real mA in series on `VIN+` at `7.4 V` with relay OPEN before leaving battery connected overnight. |

---

## Proposed Future Changes to Existing Repos (Not Modified Yet)

Once hardware bench tests pass, here are the minimal, clean integrations proposed for the three existing repos:

1. **`trackmate-ros2` (optional convenience proxy)**:
   - Keep `trackmate-power-daemon` (`:8091`) on the Pi host as the primary shutdown endpoint (so the ESP32 doesn't depend on Docker).
   - Optionally add `POST /api/system/poweroff` to `trackmate_api.py` (Bearer-authed) that forwards to `http://127.0.0.1:8091/api/power/shutdown` (or let `trackmate-app` talk to MQTT directly for both ON and OFF!).
2. **`trackmate-app` (Android remote power ON/OFF)**:
   - Add a **Power** control tucked inside **Settings** (with confirmation dialog) that publishes `{"cmd":"on"}` / `{"cmd":"off"}` to `trackmate/power/cmd` over TLS MQTT (`mqtt_client` package) and displays retained `trackmate/power/state` + `availability` even when TrackMate is powered OFF and you are off-LAN.
   - Store MQTT credentials in Android Keystore via `flutter_secure_storage` alongside the existing API token.
3. **`rasp-display` (optional)**:
   - No changes required — `rasp-display` already detects TrackMate going offline and transitions back to Photo Frame mode within ~10 s. Optionally subscribe to `trackmate/power/state` later to show standby battery % while TrackMate is powered off.

---

## Open Decisions (Revisit After Board Arrives & Bench Tests Complete)

1. **Voltage source (`kAdcOnly` vs `kBridgeOnly` vs `kAuto`)**: Depends on whether the Aideepen board breaks out an ADC1 pin (`GPIO1`–`GPIO10`). If no ADC1 pin is exposed, `kBridgeOnly` works with zero soldering (monitors battery while TrackMate is ON, though standby drain while OFF won't be metered).
2. **Standby power budget (`WIFI_PS_MIN_MODEM` vs `WIFI_PS_MAX_MODEM` vs deep-sleep polling)**: Decide based on Test 8's measured mA and days-to-flat calculation (and whether any always-on board power LEDs should be desoldered).
3. **Cloud MQTT broker choice**: HiveMQ Cloud Free (up to 100 devices, 10 GB/mo, TLS 8883) vs EMQX Cloud Serverless — both work with `secrets.h` out of the box; pick one and paste its Root CA PEM.
4. **Low-battery hard-cut timer (`kLowBatteryHardCutTimeoutMs = 180000`)**: Currently escalates a stuck low-battery shutdown at `60 s` and hard-cuts at `3 minutes` to protect the 2S LiPo pack (normal user `off` still safe-aborts at `60 s`). Confirm whether `3 minutes` feels right after testing Pi 5 shutdown time on the bench.
5. **ESP32 reboot glitch mitigation**: If Bench Test 2 shows the non-latching relay opens long enough on an ESP32 reset to brown-out the Pi 5, decide whether to accept that (rare event) or add hold-up capacitance / hardware keep-alive later.
6. **Charging while relay is OPEN**: Verify on TrackMate whether the battery charger port connects upstream of TrackMate's SM-2P battery socket (on the battery pack / BMS side) or on TrackMate's controller board — if on the controller board, the relay must be CLOSED to charge through the board's barrel jack!

---

## Running Pi Daemon Tests Locally

```bash
python3 -m unittest discover -s pi/tests -v
```
