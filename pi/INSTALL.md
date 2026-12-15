# Pi-Side Shutdown Daemon — Installation Guide

> **Status: Preparation Only — Do NOT deploy yet.**
> Install this on TrackMate's Raspberry Pi 5 only after the Aideepen ESP32-S3 board arrives and passes the bench tests in [`../docs/BENCH_TEST_PLAN.md`](../docs/BENCH_TEST_PLAN.md).

## Why a Small Host-Side `systemd` Service?

TrackMate's existing ROS 2 HTTP bridge (`trackmate_api` on port `8090`) runs **inside the `MentorPi` Docker container** as user `ubuntu`.

- Extending `trackmate_api` directly to halt the Pi would require punching through container isolation (mounting the host D-Bus/systemd socket, giving Docker SSH keys to the host, or running privileged).
- Running a tiny, zero-dependency Python stdlib daemon (`trackmate-power-daemon` on port `8091`) directly on the Raspberry Pi 5 host avoids container privilege escalation, keeps `sudoers` scoped to **one exact command** (`/usr/sbin/shutdown -h now`), and remains reachable even if Docker or ROS 2 hangs.

## Prerequisites on TrackMate Pi 5

- User `pi` is in the `docker` group (already true on MentorPi Pi 5 host) so `docker exec -u ubuntu MentorPi /home/ubuntu/.stop_ros.sh` runs without `sudo`.
- `/usr/sbin/shutdown` exists (verify with `which shutdown`; adjust `sudoers.trackmate-poweroff` and `DEFAULT_SHUTDOWN_CMD` if your distro uses `/sbin/shutdown` without a `/usr/sbin` symlink).

## Install Steps (When Ready)

1. **Install the daemon script**:
   ```bash
   sudo install -m 0755 -o root -g root pi/trackmate_power_daemon.py /usr/local/bin/trackmate_power_daemon.py
   ```

2. **Provision the token outside Git** (reuse TrackMate's existing API token or generate a dedicated one):
   ```bash
   sudo install -d -m 0750 -o pi -g pi /etc/trackmate
   # Option A — copy existing token inside MentorPi without printing it:
   docker exec -u ubuntu MentorPi cat /home/ubuntu/.trackmate_api_token | sudo tee /etc/trackmate/power_token >/dev/null
   sudo chown pi:pi /etc/trackmate/power_token
   sudo chmod 0600 /etc/trackmate/power_token
   ```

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
