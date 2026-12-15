import json
import threading
import time
import unittest
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import trackmate_power_daemon as daemon


class _FakeBridgeState:
    def __init__(self, moving: bool = False) -> None:
        self.moving = moving
        self.stop_called = False
        self.last_stop_auth = ''


def _start_fake_bridge(state: _FakeBridgeState) -> tuple[ThreadingHTTPServer, str]:
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            return

        def do_GET(self):
            if self.path == '/api/status':
                body = json.dumps({'online': True, 'moving': state.moving, 'nav_state': 'navigating' if state.moving else 'idle'}).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_response(404)
            self.end_headers()

        def do_POST(self):
            if self.path == '/api/stop':
                state.stop_called = True
                state.last_stop_auth = self.headers.get('Authorization', '')
                state.moving = False
                body = json.dumps({'ok': True, 'message': 'E-STOP'}).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_response(404)
            self.end_headers()

    srv = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv, f'http://127.0.0.1:{port}'


class PowerDaemonTests(unittest.TestCase):
    def _start_daemon(self, coord: daemon.ShutdownCoordinator) -> tuple[ThreadingHTTPServer, str]:
        srv = ThreadingHTTPServer(('127.0.0.1', 0), daemon.make_handler(coord))
        port = srv.server_address[1]
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        return srv, f'http://127.0.0.1:{port}'

    _opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def _req(self, method: str, url: str, headers: dict | None = None, body: bytes | None = None):
        req = urllib.request.Request(url, data=body, headers=headers or {}, method=method)
        try:
            with self._opener.open(req, timeout=3) as resp:
                return resp.status, json.loads(resp.read().decode())
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode()
            return exc.code, json.loads(raw) if raw else {}

    def test_fail_closed_when_token_empty(self):
        coord = daemon.ShutdownCoordinator(token='', dry_run=True)
        srv, base = self._start_daemon(coord)
        try:
            code, health = self._req('GET', f'{base}/api/power/health')
            self.assertEqual(code, 200)
            self.assertFalse(health['auth_configured'])

            code, resp = self._req('POST', f'{base}/api/power/shutdown', body=b'{}')
            self.assertEqual(code, 503)
            self.assertFalse(resp['ok'])
        finally:
            srv.shutdown()
            srv.server_close()

    def test_rejects_missing_or_wrong_token(self):
        coord = daemon.ShutdownCoordinator(token='test-secret-token', dry_run=True)
        srv, base = self._start_daemon(coord)
        try:
            code, _ = self._req('POST', f'{base}/api/power/shutdown', body=b'{}')
            self.assertEqual(code, 401)

            code, _ = self._req(
                'POST',
                f'{base}/api/power/shutdown',
                headers={'Authorization': 'Bearer wrong-token'},
                body=b'{}',
            )
            self.assertEqual(code, 401)
            self.assertFalse(coord.shutting_down)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_stops_moving_robot_then_runs_dry_run_sequence(self):
        bridge_state = _FakeBridgeState(moving=True)
        bridge_srv, bridge_url = _start_fake_bridge(bridge_state)
        coord = daemon.ShutdownCoordinator(
            token='dedicated-power-token',
            bridge_token='separate-bridge-token',
            bridge_url=bridge_url,
            dry_run=True,
            reply_grace_s=0.05,
            ros_settle_s=0.0,
        )
        srv, base = self._start_daemon(coord)
        try:
            # Bridge token must NOT be accepted by the power daemon
            code, _ = self._req(
                'POST',
                f'{base}/api/power/shutdown',
                headers={'Authorization': 'Bearer separate-bridge-token'},
                body=b'{}',
            )
            self.assertEqual(code, 401)

            code, resp = self._req(
                'POST',
                f'{base}/api/power/shutdown',
                headers={'Authorization': 'Bearer dedicated-power-token'},
                body=json.dumps({'reason': 'unit_test'}).encode(),
            )
            self.assertEqual(code, 200)
            self.assertTrue(resp['ok'])

            # Wait briefly for background shutdown worker to finish dry-run steps
            deadline = time.monotonic() + 3.0
            while 'dry_run_shutdown' not in coord.last_actions and time.monotonic() < deadline:
                time.sleep(0.05)

            self.assertTrue(bridge_state.stop_called)
            self.assertEqual(bridge_state.last_stop_auth, 'Bearer separate-bridge-token')
            self.assertIn('bridge_stop_sent', coord.last_actions)
            self.assertIn('bridge_standstill_confirmed', coord.last_actions)
            self.assertIn('dry_run_stop_ros', coord.last_actions)
            self.assertIn('dry_run_shutdown', coord.last_actions)
        finally:
            srv.shutdown()
            srv.server_close()
            bridge_srv.shutdown()
            bridge_srv.server_close()

    def test_inline_ros_teardown_script_is_valid_python(self):
        compile(daemon.SELF_SAFE_ROS_STOP_PY, '<self_safe_ros_stop>', 'exec')
        self.assertIn('os.getpid()', daemon.SELF_SAFE_ROS_STOP_PY)
        self.assertIn('/ros_robot_controller/button', daemon.SELF_SAFE_ROS_STOP_PY)


if __name__ == '__main__':
    unittest.main()
