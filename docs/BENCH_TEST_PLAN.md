# Bench Test Plan — TrackMate ESP32-S3 Remote Power Switch

> **Rule #0: NO TrackMate load during Tests 0–9.**
> Complete every test below on the bench using USB-C power, a current-limited bench supply (or fused 2S pack), and a harmless dummy load (LED + resistor or 5V USB load) BEFORE connecting the switch to TrackMate's controller board and Raspberry Pi 5.

---

## Test 0 — Physical & Continuity Inspection (Power OFF)

**Goal:** Eliminate every hardware unknown before applying power.

1. Photograph **both sides (top & bottom)** of the Aideepen ESP32-S3 board in bright light so all silkscreen labels, ICs, and traces are readable.
2. Confirm exact screw-terminal labels:
   - Power input terminals (`VIN+` / `GND` or `DC+` / `DC-`) — verify polarity against input diode / electrolytic capacitor stripe.
   - Relay output terminals (`COM`, `NO`, `NC`) — verify with a multimeter in continuity mode:
     - Unpowered: `COM ↔ NC` should beep (closed); `COM ↔ NO` must be open (`OL`).
     - Verify `COM` / `NO` / `NC` are **isolated** from `VIN+` and `GND` (dry contact!).
3. Trace the relay coil driver transistor/optocoupler back to its ESP32-S3 GPIO pin (or confirm from board silkscreen / vendor pinout sheet). Record `kRelayGpio`.
4. Check whether any **ADC1** pin (`GPIO1`–`GPIO10`) is broken out on a pin header (never use ADC2 `GPIO11`–`GPIO20` — conflicts with Wi-Fi).
5. Check whether USB-C connects to native ESP32-S3 USB CDC or an onboard UART chip (CH340/CP2102).

**Pass criteria:** All terminal labels confirmed, dry-contact isolation verified, `kRelayGpio` identified.

---

## Test 1 — USB-C Flash & Relay Click (No Load)

**Goal:** Verify serial console, `kRelayGpio`, and `kRelayActiveHigh` polarity.

1. Copy `firmware/include/secrets.h.example` → `firmware/include/secrets.h` and fill in local Wi-Fi + HiveMQ/EMQX TLS credentials.
2. Flash ONCE with `kRelayGpio = -1` (sentinel) and open Serial Monitor (`115200`):
   - **Pass:** Boots cleanly, logs `[RELAY] REFUSED: kRelayGpio is -1` on MQTT `on`, no unexpected clicks.
3. Set verified `kRelayGpio` in `firmware/include/hardware_config.h`, re-flash.
4. Send MQTT `{"cmd":"on"}` then `{"cmd":"off"}` (or `{"cmd":"hard_off","confirm":"FORCE_CUT","bypass_motor_check":true}` since no Pi is connected yet):
   - Listen for crisp SRD-relay click.
   - Verify with multimeter continuity across `COM ↔ NO`:
     - Relay `on` → `COM ↔ NO` closed (`< 0.5 Ω`).
     - Relay `off` → `COM ↔ NO` open (`OL`).
   - If inverted, flip `kRelayActiveHigh` and re-test.

**Pass criteria:** Relay closes on `on`, opens on `off`, continuity matches state.

---

## Test 2 — NVS Persistence & Boot-First State Restore

**Goal:** Confirm first boot defaults OPEN, and an ESP32 reboot while ON re-closes the relay **before** Wi-Fi connects.

1. **First-boot / clean-flash test:** Erase flash (`pio run -t erase`), flash firmware, boot.
   - **Pass:** Relay stays **OPEN** (`COM ↔ NO` open), Serial logs `[BOOT] Restored relay=OPEN`.
2. **Reboot-while-ON test:**
   - Send `{"cmd":"on"}` → confirm relay CLOSED.
   - Disconnect Wi-Fi AP (or block internet temporarily so Wi-Fi connect takes > 5 s) and press the ESP32 **RST/EN** button.
   - Observe relay & Serial output immediately on reset.
   - **Pass:** Relay re-closes within milliseconds of reset **before** Wi-Fi associates; Serial prints `[BOOT] Restored relay=CLOSED`.
   - *(Note: Measure/observe how long the non-latching relay clicks open during ESP32 reset! If the brief dropout could reset the Pi 5 under load, record this under Open Decisions — e.g. evaluate bulk hold-up capacitance or keep watchdog/brownout resets rare.)*

---

## Test 3 — Cloud MQTT over TLS from Off-LAN (4G/5G Cellular)

**Goal:** Prove remote control works with zero port forwarding and rejects unauthenticated clients.

1. Put your phone on **mobile data (Wi-Fi OFF)**.
2. Connect an MQTT client app (e.g., MQTTX / IoT MQTT Panel) to your HiveMQ/EMQX cluster on port `8883` over TLS using your broker credentials.
3. Subscribe to `trackmate/power/#`.
   - **Pass:** Immediately receive retained `trackmate/power/availability` = `"online"` and retained `trackmate/power/state` JSON.
4. Publish `{"cmd":"on"}` to `trackmate/power/cmd` from cellular.
   - **Pass:** Relay clicks closed within ~1 s; retained `state` updates to `"relay":"on"`, `"ota_allowed":false`.
5. Negative auth test: try connecting to broker with a wrong password or no TLS.
   - **Pass:** Broker rejects connection.

---

## Test 4 — Last Will & Testament (Offline Detection)

**Goal:** Confirm broker marks the switch offline if the ESP32 loses power or Wi-Fi unexpectedly.

1. Confirm `trackmate/power/availability` is `"online"`.
2. Abruptly unplug USB-C / power from the ESP32 (no graceful disconnect).
3. Wait `1.5 × kMqttKeepaliveSec` (~30–40 s).
   - **Pass:** Phone subscribed to `trackmate/power/availability` receives retained `"offline"`.
4. Re-power ESP32.
   - **Pass:** `availability` flips back to retained `"online"` automatically.

---

## Test 5 — OTA Gating Safety Check

**Goal:** Ensure OTA firmware updates are **impossible** while TrackMate is powered on.

1. With relay **OPEN** (`"ota_allowed": true`):
   - Trigger an ArduinoOTA upload over LAN (`pio run -t upload --upload-port trackmate-power-switch.local`).
   - **Pass:** Upload succeeds and ESP32 reboots with relay still OPEN.
2. With relay **CLOSED** (`"ota_allowed": false`):
   - Attempt the same OTA upload.
   - **Pass:** OTA port is closed / upload fails; relay remains CLOSED and uninterrupted.

---

## Test 6 — Graceful Shutdown Cycle with Dummy Load & Dry-Run Daemon

**Goal:** Verify motor-standstill check, graceful Pi shutdown, 60 s timeout abort, and `hard_off` override — without risking TrackMate's Pi 5.

**Setup:**
- Wire a harmless dummy load (e.g., 5V LED + 330 Ω resistor powered from a separate 5V rail, or multimeter on `COM ↔ NO`) across the relay output.
- Run `pi/trackmate_power_daemon.py --dry-run` on your laptop (or a test Pi) and point `TRACKMATE_HOST` in `secrets.h` to it; optionally run a tiny mock HTTP server on `:8090` returning `/api/status` (`moving: true` vs `moving: false`).

**Sub-tests:**
1. **Motor-moving guard:** Mock `/api/status` with `"moving": true`. Send `{"cmd":"off"}`.
   - **Pass:** ESP32 enters `stopping_motors`, sends authenticated `POST /api/stop`, and **does NOT** request shutdown or open relay while `moving: true`. Once mock flips `moving: false`, ESP32 proceeds to `POST /api/power/shutdown`.
2. **Motor-still-moving timeout:** Keep mock stuck at `"moving": true` for > 10 s.
   - **Pass:** ESP32 aborts shutdown (`shutdown_aborted_moving`), keeps relay CLOSED.
3. **Graceful heartbeat stop + settle:** Send `{"cmd":"off"}` while `moving: false`. After daemon logs `[DRY-RUN] Would run: sudo -n /usr/sbin/shutdown -h now`, press `Ctrl+C` to stop the mock/daemon (simulating Pi power-off).
   - **Pass:** ESP32 detects heartbeat drop, waits `kPiHaltSettleMs` (6 s), then opens relay and publishes `shutdown_complete`.
4. **60 s shutdown timeout safe abort:** Send `{"cmd":"off"}` and keep the dry-run daemon running past 60 s.
   - **Pass:** At 60 s, ESP32 publishes `shutdown_timeout` and keeps relay **CLOSED** (does not blindly hard-cut!).
5. **Explicit hard-off override:**
   - Send `{"cmd":"hard_off"}` (missing confirmation) → **Pass:** rejected (`hard_off_rejected`).
   - Send `{"cmd":"hard_off","confirm":"FORCE_CUT"}` (with `moving: false`) → **Pass:** relay opens cleanly.

---

## Test 7 — Simulated Low-Battery Protection (ADC1 & Bridge Modes)

**Goal:** Verify 20% warning, 30 s debounce, 15% graceful shutdown, and charging suppression.

### Path A — Bridge Mode (`kBridgeOnly` / `kAuto` without ADC)
1. Mock `/api/status` with `battery_pct: 19, battery_mv: 7185, battery_stale: false, charging: false`.
   - **Pass:** Publishes `low_battery_warn`, keeps relay CLOSED.
2. Drop mock to `battery_pct: 14` for **10 seconds**, then return to `25%`.
   - **Pass:** Debounce (`30 s`) prevents false shutdown!
3. Hold mock at `battery_pct: 14, charging: true` for > 40 s.
   - **Pass:** Charging suppresses shutdown!
4. Hold mock at `battery_pct: 14, charging: false` for > 35 s.
   - **Pass:** Triggers `low_battery_shutdown` and runs full graceful shutdown sequence.
5. **Two-stage low-battery emergency cutoff test:** Keep mock/dry-run daemon alive after `low_battery_shutdown` starts.
   - **Pass:** At `60 s`, publishes `low_battery_shutdown_escalated` and retries `POST /api/power/shutdown`; at `180 s` (3 min), publishes `low_battery_emergency_cut` and opens the relay to protect the 2S LiPo pack from deep discharge.
6. Mock `battery_stale: true` with `battery_pct: 10`.
   - **Pass:** Ignored completely (never shuts down on stale telemetry).

### Path B — ADC1 Divider Mode (`100k / 33k`, if board breaks out ADC1)
1. Feed the 100k/33k divider from an adjustable bench PSU (NO battery yet!).
2. Set PSU to `8.40 V` (verify with multimeter: ADC pin must read **`~2.08 V`**, well below `3.3 V`!).
3. Set PSU to `7.00 V` (pin `~1.74 V`). Compute `kAdcCalScale` and `kAdcCalOffsetMv` so ESP32 telemetry matches multimeter within `±0.03 V`.
4. Lower PSU to `7.12 V` (~15%): confirm 20% warn + 30 s debounce + graceful shutdown.

---

## Test 8 — Standby Drain Measurement & Days-to-Flat Estimate

**Goal:** Measure real idle current draw from the `7.4 V` supply while the relay is **OPEN** (TrackMate off) and calculate how long the `5000 mAh` 2S pack can safely sit on standby.

1. Power the Aideepen board through `VIN+` / `GND` at **`7.4 V`** from a bench PSU (or fused 2S pack) with a multimeter in **mA DC** series on `VIN+`.
2. Ensure relay is **OPEN**, Wi-Fi connected, MQTT idle.
3. Wait 2 minutes for initial boot spikes to settle, then record:
   - Average standby current `I_standby` (mA) at `7.4 V` with `kEnableWifiModemSleep = true` (`WIFI_PS_MIN_MODEM`).
   - Optionally also test `WIFI_PS_MAX_MODEM` and compare MQTT command latency vs mA.
   - Peak Wi-Fi TX current (mA) — confirm the 10A fuse and 14AWG wire have huge headroom.
4. Compute **implied days-to-flat** on TrackMate's `5000 mAh` 2S pack (using **80% usable capacity = `4000 mAh`** to avoid over-discharging below `6.9 V` / 20%):

   $$\text{Days to 20\% reserve} = \frac{4000\text{ mAh}}{I_{\text{standby}}\text{ (mA)} \times 24}$$

| Measured `I_standby` at 7.4 V | Usable `4000 mAh` runtime | Practical Guidance |
|---|---|---|
| `15 mA` (aggressive modem sleep + efficient buck) | **~11.1 days** | Comfortable multi-day standby |
| `30 mA` (typical ESP32-S3 + Wi-Fi modem sleep) | **~5.6 days** | Good for daily/weekend use; recharge weekly |
| `50 mA` (light/no sleep or lossy regulator) | **~3.3 days** | Unplug SM-2P for multi-day storage |
| `80 mA` (Wi-Fi active, no sleep) | **~2.1 days** | Tune `WIFI_PS_MAX_MODEM` or deep-sleep wake schedule |
| `120 mA` (relay energized / no sleep) | **~1.4 days** | Verify relay is truly OPEN (`0 mA` coil draw!) |

5. **Record your measured mA and calculated days** in `README.md` before final installation on TrackMate!
