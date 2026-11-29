"""Exercise the native sidecar as a subprocess. No Python packages are required."""

import json
import os
from pathlib import Path
import queue
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time


def startup_failures(helper):
    def failure(args, code, **environment):
        response = subprocess.run([helper, *args], input="", capture_output=True, text=True, timeout=10,
                                  env={**os.environ, **environment})
        assert response.returncode != 0 and response.stdout.strip(), (args, response)
        row = json.loads(response.stdout)
        assert row["ready"] is False and row["error"]["code"] == code, row
        assert row["error"]["delivery"] == "not_sent" and row["error"]["message"], row

    failure([], "invalid_argument")
    failure(["--local", "--daemon", "relative-daemon"], "invalid_argument")
    failure(["--connect", "https://invalid"], "invalid_argument")
    failure(["--local", "--connect", "ws://127.0.0.1"], "invalid_argument")
    missing = str(Path(helper).resolve().with_name("missing-workbench-test-daemon"))
    for setting, value in [("AXENT_LOCAL_PORT", "65536"), ("AXENT_LOCAL_PORT", "+12"),
                           ("AXENT_DAEMON_IDLE_MS", ""), ("AXENT_DAEMON_IDLE_MS", "2147483648")]:
        failure(["--local", "--daemon", missing], "invalid_argument", **{setting: value})
    with socket.socket() as unused:
        unused.bind(("127.0.0.1", 0))
        failure(["--connect", f"ws://127.0.0.1:{unused.getsockname()[1]}"], "connection_failed")


def dialog(helper, url, daemon):
    with subprocess.Popen([helper, "--connect", url], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, encoding="utf-8",
                          env={**os.environ, "AXENT_LOCAL_PORT": "bad", "AXENT_DAEMON_IDLE_MS": "0"}) as child:
        try:
            lines = queue.Queue()
            def read():
                for line in child.stdout:
                    lines.put(json.loads(line))
            reader = threading.Thread(target=read, daemon=True)
            reader.start()
            assert lines.get(timeout=10) == {"ready": True}
            target = "endpoint/mock-primary"
            def send(*items):
                for item in items:
                    child.stdin.write(json.dumps(item) + "\n")
                child.stdin.flush()
                replies = [lines.get(timeout=10) for _ in items]
                return {row["id"]: row for row in replies}

            replies = send({"id":1, "op":"devices"},
                           {"id":2, "op":"methods", "target":target, "adapter":"mock"},
                           {"id":3, "op":"describe", "method":"device.getInfo", "target":target},
                           {"id":4, "op":"call", "method":"device.getInfo", "target":target, "params":{}, "timeoutMs":3000})
            assert all(r["ok"] for r in replies.values()), replies
            assert any(d["endpointId"] == target for d in replies[1]["result"]["devices"])
            assert any(m["name"] == "device.getInfo" for m in replies[2]["result"]["methods"])
            assert replies[3]["result"]["name"] == "device.getInfo"
            assert replies[4]["result"]["product"]["model"] == "MockCam"
            bad = send({"id":5, "op":"call", "target":target, "method":"device.getInfo", "params":[]},
                       {"id":6, "op":"devices", "timeoutMs":60001},
                       {"id":7, "op":"call", "target":"not-a-device", "method":"device.getInfo"})
            assert bad[5]["error"]["code"] == bad[6]["error"]["code"] == "invalid_argument", bad
            assert bad[5]["error"]["delivery"] == "not_sent"
            assert bad[7]["error"]["code"] == "not_found" and "retryable" in bad[7]["error"], bad
            if hasattr(signal, "SIGSTOP"):
                # Pause only this test's mock daemon. The helper can submit to
                # its existing socket but cannot receive device confirmations.
                daemon.send_signal(signal.SIGSTOP)
                try:
                    for request_id in range(100, 109):
                        child.stdin.write(json.dumps({"id": request_id, "op": "call", "method": "device.getInfo",
                                                      "target": target, "timeoutMs": 60000}) + "\n")
                    child.stdin.flush()
                    busy = lines.get(timeout=5)
                    assert busy["error"]["code"] == "busy" and busy["error"]["delivery"] == "not_sent", busy
                    child.stdin.close()
                    assert child.wait(4) == 0
                    closed = [lines.get(timeout=1) for _ in range(8)]
                    assert {r["id"] for r in [busy, *closed]} == set(range(100, 109))
                    assert any(r["error"]["delivery"] == "unknown" for r in closed), closed
                    assert all(not r["error"]["retryable"] for r in closed if r["error"]["delivery"] == "unknown")
                finally:
                    daemon.send_signal(signal.SIGCONT)
            else:
                child.stdin.close()
                assert child.wait(4) == 0
        finally:
            if child.poll() is None:
                child.kill()


def local_activation(helper, daemon):
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    env = {**os.environ, "AXENT_LOCAL_PORT": str(port), "AXENT_DAEMON_IDLE_MS": "400"}
    with tempfile.TemporaryDirectory() as directory:
        with subprocess.Popen([helper, "--local", "--daemon", str(Path(daemon).resolve())],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                              cwd=directory, env=env) as child:
            try:
                rows = queue.Queue()
                def read():
                    for line in child.stdout:
                        rows.put(json.loads(line))
                threading.Thread(target=read, daemon=True).start()
                ready = rows.get(timeout=10)
                assert ready["ready"] and ready["hostInfo"]["mode"] == "on_demand", ready
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    pass
                child.stdin.write(json.dumps({"id": 1, "op": "call", "target": "endpoint/mock-primary",
                                              "method": "device.getInfo"}) + "\n")
                child.stdin.flush()
                response = rows.get(timeout=5)
                assert response["result"]["product"]["model"] == "MockCam", response
                child.stdin.close()
                assert child.wait(timeout=4) == 0
            finally:
                if child.poll() is None:
                    child.kill()
        # Each probe might reset the idle clock. Leave enough space between
        # probes for the daemon to observe its configured 400 ms grace.
        for _ in range(6):
            time.sleep(1)
            with socket.socket() as probe:
                probe.settimeout(0.25)
                if probe.connect_ex(("127.0.0.1", port)) != 0:
                    return
        raise AssertionError(f"on-demand mock daemon ignored AXENT_DAEMON_IDLE_MS on port {port}")


def mock_daemon(helper, daemon):
    with tempfile.TemporaryDirectory() as directory:
        log = Path(directory) / "axentd.log"
        with log.open("w", encoding="utf-8") as output:
            child = subprocess.Popen([daemon, "--control", "axtp-ws", "--port", "0"], cwd=directory,
                                     stdout=output, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline and child.poll() is None:
                    match = re.search(r"axentd listening on 127\.0\.0\.1:(\d+)", log.read_text(encoding="utf-8"))
                    if match:
                        dialog(helper, f"ws://127.0.0.1:{match[1]}", child)
                        return
                    time.sleep(0.02)
                raise AssertionError(log.read_text(encoding="utf-8"))
            finally:
                child.terminate()
                try:
                    child.wait(5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()


if __name__ == "__main__":
    if len(sys.argv) == 2:
        startup_failures(sys.argv[1])
    else:
        mock_daemon(sys.argv[1], sys.argv[2])
        local_activation(sys.argv[1], sys.argv[2])
