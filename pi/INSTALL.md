# Pi-Side Shutdown Daemon — Installation Guide

> **Status: Preparation Only — Do NOT deploy yet.**
> Install this on TrackMate's Raspberry Pi 5 only after the Aideepen ESP32-S3 board arrives and passes the bench tests in [`../docs/BENCH_TEST_PLAN.md`](../docs/BENCH_TEST_PLAN.md).

## Why a Small Host-Side `systemd` Service?

TrackMate's existing ROS 2 HTTP bridge (`trackmate_api` on port `8090`) runs **inside the `MentorPi` Docker container** as user `ubuntu`.

- Extending `trackmate_api` directly to halt the Pi would require punching through container isolation (mounting the host D-Bus/systemd socket, giving Docker SSH keys to the host, or running privileged).
- Running a tiny, zero-dependency Python stdlib daemon (`trackmate-power-daemon` on port `8091`) directly on the Raspberry Pi 5 host avoids container privilege escalation, keeps `sudoers` scoped to **one exact command** (`/usr/sbin/shutdown -h now`), and remains reachable even if Docker or ROS 2 hangs.

## User Alignment & Prerequisites on TrackMate Pi 5

- **Daemon user vs container user**:
  - The daemon runs **on the Pi 5 host** as `User=pi` (`trackmate-power-daemon.service`), matching the exact `pi ALL=(root) NOPASSWD: /usr/sbin/shutdown -h now` rule in `sudoers.trackmate-poweroff` (and matching `trackmate-house-nav.service`).
  - `ubuntu` exists **only inside the `MentorPi` Docker container** and is used solely via `docker exec -u ubuntu MentorPi python3 -c ...` for the built-in self-safe ROS teardown (it does **not** depend on `/home/ubuntu/.stop_ros.sh`, avoiding any risk of reverting to Hiwonder's factory self-killing `grep ros` script if the container is ever rebuilt).
- Verify before installing:
  ```bash
  id pi                # confirm `pi` is in the `docker` group
  which shutdown       # confirm `/usr/sbin/shutdown` (update sudoers + daemon if `/sbin/shutdown`)
  ```

## Install Steps (When Ready)

1. **Install the daemon script**:
   ```bash
   sudo install -m 0755 -o root -g root pi/trackmate_power_daemon.py /usr/local/bin/trackmate_power_daemon.py
   ```

2. **Provision a dedicated power token outside Git** (kept separate from the ROS bridge token to limit blast radius if one leaks):
   ```bash
   sudo install -d -m 0750 -o pi -g pi /etc/trackmate
   # Generate a dedicated 48-char hex token for POST /api/power/shutdown:
   openssl rand -hex 24 | sudo tee /etc/trackmate/power_token >/dev/null
   # Optional: mirror the bridge token so local /api/stop defense-in-depth can auth to :8090:
   docker exec -u ubuntu MentorPi cat /home/ubuntu/.trackmate_api_token | sudo tee /etc/trackmate/bridge_token >/dev/null
   sudo chown pi:pi /etc/trackmate/power_token /etc/trackmate/bridge_token
   sudo chmod 0600 /etc/trackmate/power_token /etc/trackmate/bridge_token
   ```
   *(Paste the generated `/etc/trackmate/power_token` into `TRACKMATE_POWER_TOKEN` in your local gitignored `firmware/include/secrets.h`, and keep `TRACKMATE_API_TOKEN` set to the bridge token.)*

3. **Install the environment file**:
   ```bash
   sudo install -m 0600 -o pi -g pi pi/power-daemon.env.example /etc/trackmate/power-daemon.env
   ```
   *(For your first live test with the ESP32 on the bench, set `TRACKMATE_POWER_DRY_RUN=1` in `/etc/trackmate/power-daemon.env`!)*

4. **Validate and install the scoped `sudoers` entry**:
   ```bash
   sudo visudo -cf pi/sudoers.trackmate-poweroff
   sudo install -m 0440 -o root -g root pi/sudoers.trackmate-poweroff /etc/sudoers.d/trackmate-poweroff
   # Confirm sudoers grants ONLY /usr/sbin/shutdown -h now:
   sudo -l -U pi
   ```

5. **Install and start the `systemd` service**:
   ```bash
   sudo install -m 0644 -o root -g root pi/trackmate-power-daemon.service /etc/systemd/system/trackmate-power-daemon.service
   sudo systemctl daemon-reload
   sudo systemctl enable --now trackmate-power-daemon.service
   systemctl status trackmate-power-daemon.service --no-pager
   ```

## Verification Checklist (Dry-Run First!)

```bash
# 1. Health endpoint (read-only)
curl -sS http://127.0.0.1:8091/api/power/health

# 2. Unauthenticated POST must fail with 401
curl -i -X POST http://127.0.0.1:8091/api/power/shutdown

# 3. Authenticated POST with TRACKMATE_POWER_DRY_RUN=1 must return 200 and log dry-run steps
TOKEN=$(cat /etc/trackmate/power_token)
curl -i -X POST -H "Authorization: Bearer ${TOKEN}" http://127.0.0.1:8091/api/power/shutdown
journalctl -u trackmate-power-daemon.service -n 20 --no-pager
```

Once verified, set `TRACKMATE_POWER_DRY_RUN=0` in `/etc/trackmate/power-daemon.env` and restart `trackmate-power-daemon.service`.
