#!/usr/bin/env python3
"""Host-side authenticated shutdown daemon for TrackMate (Raspberry Pi 5).

Why a tiny host-side daemon instead of running shutdown inside trackmate_api:
  - trackmate_api (:8090) runs inside the MentorPi Docker container as `ubuntu`
    and should NOT hold host root/systemd privileges or SSH keys.
  - This daemon runs directly on the Pi 5 host as an unprivileged user (`pi`)
    with a sudoers rule scoped strictly to `/usr/sbin/shutdown -h now`.
  - It stays reachable even if Docker or ROS 2 crashes/hangs.

Endpoints:
  GET  /api/power/health    -> liveness check (unauthenticated, read-only)
  POST /api/power/shutdown  -> Bearer-authenticated graceful ROS stop + OS halt

Stdlib only (zero pip dependencies). Fail-closed when no token is configured.
"""

from __future__ import annotations

import argparse
import hmac
import json
import logging
import os
import subprocess
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

DEFAULT_BIND = '0.0.0.0'
DEFAULT_PORT = 8091
DEFAULT_BRIDGE_URL = 'http://127.0.0.1:8090'
DEFAULT_TOKEN_FILE = '/etc/trackmate/power_token'
DEFAULT_BRIDGE_TOKEN_FILE = '/etc/trackmate/bridge_token'
DEFAULT_CONTAINER = 'MentorPi'
DEFAULT_SHUTDOWN_CMD = ('sudo', '-n', '/usr/sbin/shutdown', '-h', 'now')
MAX_BODY_BYTES = 16384

# Self-safe ROS 2 teardown executed inside the MentorPi container as `ubuntu`.
# Avoids calling `/home/ubuntu/.stop_ros.sh` directly because the stock Hiwonder
# image shipped a self-killing `ps aux | grep ros | kill -9` one-liner that can
# reappear if the container is ever recreated.
SELF_SAFE_ROS_STOP_PY = (
    'import glob, os, signal, time\n'
    'me = {1, os.getpid(), os.getppid()}\n'
    'pids = []\n'
    'for p in os.listdir("/proc"):\n'
    '    if not p.isdigit() or int(p) in me:\n'
    '        continue\n'
    '    try:\n'
    '        c = open(f"/proc/{p}/cmdline", "rb").read().decode("utf-8", "ignore")\n'
    '    except OSError:\n'
    '        continue\n'
    '    if any(k in c for k in ("/opt/ros/", "/home/ubuntu/ros2_ws/", "/home/ubuntu/third_party_ros2/"))'
    ' and "ros2-daemon" not in c and "/ros_robot_controller/button" not in c:\n'
    '        pids.append(int(p))\n'
    'for sig, delay in ((signal.SIGTERM, 2.0), (signal.SIGKILL, 0.5)):\n'
    '    alive = [p for p in pids if os.path.exists(f"/proc/{p}")]\n'
    '    for p in alive:\n'
    '        try:\n'
    '            os.kill(p, sig)\n'
    '        except OSError:\n'
    '            pass\n'
    '    if alive:\n'
    '        time.sleep(delay)\n'
    'for f in glob.glob("/dev/shm/fastrtps_*"):\n'
    '    try:\n'
    '        os.remove(f)\n'
    '    except OSError:\n'
    '        pass\n'
)

log = logging.getLogger('trackmate-power-daemon')


def load_token(token_file: str, env_token: str = '') -> str:
    """Load Bearer token from env or 0600 file outside Git. Never log its value."""
    if env_token.strip():
        return env_token.strip()
    if token_file and os.path.isfile(token_file):
        try:
            with open(token_file, 'r', encoding='utf-8') as f:
                return f.read().strip()
        except OSError as exc:
            log.error('Unable to read token file %s: %s', token_file, exc)
    return ''


_DIRECT_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def _http_json(
    method: str,
    url: str,
    token: str = '',
    timeout: float = 2.0,
) -> tuple[int, dict[str, Any]]:
    headers = {'Accept': 'application/json'}
    data = None
    if method == 'POST':
        headers['Content-Type'] = 'application/json'
        data = b'{}'
        if token:
            headers['Authorization'] = f'Bearer {token}'
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with _DIRECT_OPENER.open(req, timeout=timeout) as resp:
            raw = resp.read().decode('utf-8', 'ignore')
            return resp.status, json.loads(raw) if raw else {}
    except urllib.error.HTTPError as exc:
        return exc.code, {}
    except Exception:
        return 0, {}


class ShutdownCoordinator:
    """Coordinates motor standstill, clean ROS teardown, and host halt."""

    def __init__(
        self,
        *,
        token: str,
        bridge_token: str = '',
        bridge_url: str = DEFAULT_BRIDGE_URL,
        container_name: str = DEFAULT_CONTAINER,
        shutdown_cmd: tuple[str, ...] = DEFAULT_SHUTDOWN_CMD,
        dry_run: bool = False,
        standstill_timeout_s: float = 5.0,
        ros_settle_s: float = 2.0,
        reply_grace_s: float = 0.5,
    ) -> None:
        self.token = token
        # Dedicated bridge token for POST /api/stop (falls back to daemon token if unset).
        self.bridge_token = bridge_token or token
        self.bridge_url = bridge_url.rstrip('/')
        self.container_name = container_name
        self.shutdown_cmd = shutdown_cmd
        self.dry_run = dry_run
        self.standstill_timeout_s = standstill_timeout_s
        self.ros_settle_s = ros_settle_s
        self.reply_grace_s = reply_grace_s

        self._started_at = time.monotonic()
        self._lock = threading.Lock()
        self._shutting_down = False
        self._last_actions: list[str] = []

    @property
    def shutting_down(self) -> bool:
        with self._lock:
            return self._shutting_down

    @property
    def uptime_s(self) -> float:
        return round(time.monotonic() - self._started_at, 1)

    @property
    def last_actions(self) -> list[str]:
        with self._lock:
            return list(self._last_actions)

    def verify_token(self, presented: str) -> bool:
        # Fail closed: never allow unauthenticated shutdown.
        if not self.token:
            return False
        if not presented:
            return False
        return hmac.compare_digest(presented.strip(), self.token)

    def request_shutdown(self, reason: str = 'api') -> tuple[bool, str]:
        with self._lock:
            if self._shutting_down:
                return True, 'Shutdown already in progress'
            self._shutting_down = True
            self._last_actions = [f'accepted:{reason}']

        worker = threading.Thread(
            target=self._shutdown_worker,
            args=(reason,),
            daemon=True,
            name='trackmate-shutdown-worker',
        )
        worker.start()
        msg = (
            'Dry-run shutdown sequence started'
            if self.dry_run
            else 'Stopping ROS stack and shutting down host'
        )
        return True, msg

    def _record(self, action: str) -> None:
        with self._lock:
            self._last_actions.append(action)

    def _ensure_motors_stopped(self) -> None:
        status_code, status = _http_json('GET', f'{self.bridge_url}/api/status', timeout=1.5)
        if status_code != 200:
            self._record('bridge_unreachable_skip_stop')
            return

        moving = bool(status.get('moving')) or status.get('nav_state') in (
            'navigating',
            'recovering',
        )
        if not moving:
            self._record('bridge_already_idle')
            return

        log.warning('TrackMate reported moving before shutdown; sending /api/stop')
        self._record('bridge_stop_sent')
        _http_json('POST', f'{self.bridge_url}/api/stop', token=self.bridge_token, timeout=2.0)

        deadline = time.monotonic() + self.standstill_timeout_s
        while time.monotonic() < deadline:
            time.sleep(0.4)
            code, st = _http_json('GET', f'{self.bridge_url}/api/status', timeout=1.5)
            if code != 200 or not st.get('moving'):
                self._record('bridge_standstill_confirmed')
                return
        self._record('bridge_standstill_timeout')

    def _stop_ros_stack(self) -> None:
        cmd = [
            'docker',
            'exec',
            '-u',
            'ubuntu',
            self.container_name,
            'python3',
            '-c',
            SELF_SAFE_ROS_STOP_PY,
        ]
        if self.dry_run:
            log.info(
                '[DRY-RUN] Would run self-safe Python ROS teardown in container %s',
                self.container_name,
            )
            self._record('dry_run_stop_ros')
            return
        try:
            res = subprocess.run(cmd, timeout=15, check=False, capture_output=True)
            log.info('ROS teardown exited with code %s', res.returncode)
            self._record(f'stop_ros_rc_{res.returncode}')
        except Exception as exc:
            log.warning('ROS teardown failed (continuing to OS shutdown): %s', exc)
            self._record('stop_ros_error')

        if self.ros_settle_s > 0:
            time.sleep(self.ros_settle_s)

    def _halt_host(self) -> None:
        if self.dry_run:
            log.info('[DRY-RUN] Would run: %s', ' '.join(self.shutdown_cmd))
            self._record('dry_run_shutdown')
            return
        try:
            log.warning('Executing host shutdown: %s', ' '.join(self.shutdown_cmd))
            res = subprocess.run(
                list(self.shutdown_cmd),
                timeout=10,
                check=False,
                capture_output=True,
                text=True,
            )
            self._record(f'shutdown_rc_{res.returncode}')
            if res.returncode != 0:
                log.error('Host shutdown failed (rc=%d): %s', res.returncode, res.stderr.strip())
                with self._lock:
                    self._shutting_down = False
        except Exception as exc:
            log.error('Host shutdown exception: %s', exc)
            self._record('shutdown_error')
            with self._lock:
                self._shutting_down = False

    def _shutdown_worker(self, reason: str) -> None:
        log.info('Shutdown sequence started (reason=%s, dry_run=%s)', reason, self.dry_run)
        if self.reply_grace_s > 0:
            time.sleep(self.reply_grace_s)
        self._ensure_motors_stopped()
        self._stop_ros_stack()
        self._halt_host()


def make_handler(coordinator: ShutdownCoordinator) -> type[BaseHTTPRequestHandler]:
    class PowerDaemonHandler(BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args: Any) -> None:
            log.info('%s - %s', self.address_string(), fmt % args)

        def _send_json(self, code: int, payload: dict[str, Any]) -> None:
            body = json.dumps(payload).encode('utf-8')
            self.send_response(code)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _extract_token(self) -> str:
            auth = self.headers.get('Authorization', '')
            if auth.lower().startswith('bearer '):
                return auth[7:].strip()
            return self.headers.get('X-TrackMate-Token', '').strip()

        def do_GET(self) -> None:  # noqa: N802
            path = self.path.split('?', 1)[0]
            if path == '/api/power/health':
                self._send_json(
                    200,
                    {
                        'ok': True,
                        'service': 'trackmate-power-daemon',
                        'shutting_down': coordinator.shutting_down,
                        'dry_run': coordinator.dry_run,
                        'auth_configured': bool(coordinator.token),
                        'uptime_s': coordinator.uptime_s,
                    },
                )
                return
            self._send_json(404, {'ok': False, 'error': 'Not found'})

        def do_POST(self) -> None:  # noqa: N802
            path = self.path.split('?', 1)[0]
            if path != '/api/power/shutdown':
                self._send_json(404, {'ok': False, 'error': 'Not found'})
                return

            if not coordinator.token:
                self._send_json(
                    503,
                    {'ok': False, 'error': 'Power daemon token not configured (fail-closed)'},
                )
                return

            if not coordinator.verify_token(self._extract_token()):
                self._send_json(401, {'ok': False, 'error': 'Unauthorized'})
                return

            # Parse optional JSON body safely with strict length bounds.
            raw_len = self.headers.get('Content-Length', '0')
            try:
                content_len = int(raw_len)
            except ValueError:
                self._send_json(400, {'ok': False, 'error': 'Invalid Content-Length'})
                return
            if content_len < 0 or content_len > MAX_BODY_BYTES:
                self._send_json(400, {'ok': False, 'error': 'Body size out of bounds'})
                return

            reason = 'api'
            if content_len > 0:
                raw_body = self.rfile.read(content_len)
                try:
                    parsed = json.loads(raw_body.decode('utf-8'))
                    if isinstance(parsed, dict) and isinstance(parsed.get('reason'), str):
                        reason = parsed['reason'][:64]
                except Exception:
                    self._send_json(400, {'ok': False, 'error': 'Malformed JSON body'})
                    return

            ok, message = coordinator.request_shutdown(reason=reason)
            self._send_json(200 if ok else 500, {'ok': ok, 'message': message})

    return PowerDaemonHandler


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description='TrackMate Pi host shutdown daemon')
    p.add_argument('--bind', default=os.environ.get('TRACKMATE_POWER_BIND', DEFAULT_BIND))
    p.add_argument(
        '--port',
        type=int,
        default=int(os.environ.get('TRACKMATE_POWER_PORT', str(DEFAULT_PORT))),
    )
    p.add_argument(
        '--bridge-url',
        default=os.environ.get('TRACKMATE_BRIDGE_URL', DEFAULT_BRIDGE_URL),
    )
    p.add_argument(
        '--token-file',
        default=os.environ.get('TRACKMATE_POWER_TOKEN_FILE', DEFAULT_TOKEN_FILE),
    )
    p.add_argument(
        '--bridge-token-file',
        default=os.environ.get('TRACKMATE_BRIDGE_TOKEN_FILE', DEFAULT_BRIDGE_TOKEN_FILE),
    )
    p.add_argument(
        '--container',
        default=os.environ.get('TRACKMATE_DOCKER_CONTAINER', DEFAULT_CONTAINER),
    )
    p.add_argument(
        '--dry-run',
        action='store_true',
        default=os.environ.get('TRACKMATE_POWER_DRY_RUN', '').lower() in ('1', 'true', 'yes'),
        help='Log ROS stop and shutdown commands without executing them (for bench testing).',
    )
    return p.parse_args()


def main() -> None:
    logging.basicConfig(
        level=logging.INFO,
        format='%(asctime)s %(levelname)s %(name)s: %(message)s',
    )
    args = parse_args()
    token = load_token(args.token_file, os.environ.get('TRACKMATE_POWER_TOKEN', ''))
    bridge_token = load_token(
        args.bridge_token_file, os.environ.get('TRACKMATE_BRIDGE_TOKEN', '')
    )
    if not token:
        log.warning(
            'No token loaded from %s or TRACKMATE_POWER_TOKEN; POST /api/power/shutdown will reject all requests (fail-closed).',
            args.token_file,
        )

    coordinator = ShutdownCoordinator(
        token=token,
        bridge_token=bridge_token,
        bridge_url=args.bridge_url,
        container_name=args.container,
        dry_run=args.dry_run,
    )
    server = ThreadingHTTPServer((args.bind, args.port), make_handler(coordinator))
    log.info(
        'Listening on http://%s:%d (dry_run=%s, auth_configured=%s)',
        args.bind,
        args.port,
        args.dry_run,
        bool(token),
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == '__main__':
    main()
