"""Default local activation, shared instances and explicit service/remote selection."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def run(cli, env, *args, expected=0):
    result = subprocess.run([cli, *args], env=env, capture_output=True, text=True, timeout=12)
    assert result.returncode == expected, (args, result)
    return json.loads(result.stdout)


def wait_closed(port):
    deadline = time.monotonic() + 8
    # A probe can count as activity. Give the idle grace a chance to expire first.
    time.sleep(2)
    while time.monotonic() < deadline:
        with socket.socket() as sock:
            sock.settimeout(0.2)
            if sock.connect_ex(("127.0.0.1", port)) != 0:
                return
        time.sleep(1.5)
    raise AssertionError(f"on-demand daemon still listening on {port}")


def main(daemon, cli):
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        tool = Path(shutil.copy2(cli, work / cli.name))
        launches = work / "starts"
        sibling = work / daemon.name
        if os.name == "posix":
            sibling.write_text("#!/bin/sh\nprintf 'start\\n' >> " + shlex.quote(str(launches)) +
                               "\nexec " + shlex.quote(str(daemon)) + ' "$@"\n')
            sibling.chmod(0o755)
        else:
            shutil.copy2(daemon, sibling)
        port = free_port()
        env = dict(os.environ, AXENT_LOCAL_PORT=str(port), AXENT_DAEMON_IDLE_MS="1200")
        info = ("info", "endpoint/mock-primary", "--json")
        with ThreadPoolExecutor(6) as pool:
            replies = list(pool.map(lambda _: run(tool, env, *info), range(6)))
        assert all(reply["identity"]["deviceId"] == "mock-device-001" for reply in replies)
        if launches.exists() or os.name == "posix":
            assert launches.read_text().splitlines() == ["start"], "duplicate daemon spawn"
        same = run(tool, env, "service", "start", expected=5)
        assert same["error"]["code"] == "endpoint_in_use", same
        assert run(tool, env, *info)["product"]["model"] == "MockCam"
        wait_closed(port)
        run(tool, env, "--connect", f"ws://127.0.0.1:{port}", *info, expected=3)
        if os.name == "posix":
            assert launches.read_text().splitlines() == ["start"], "explicit connect launched a daemon"
        # An already-running service profile can be used even if the client
        # package has no adjacent executable. No system service is installed by this test.
        sibling.unlink()
        service = subprocess.Popen([daemon, "--control", "axtp-ws", "--system-service",
                                    "--port", str(port)], stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL, text=True)
        try:
            assert "listening on" in service.stdout.readline()
            run(tool, env, "service", "start")
            assert run(tool, env, *info)["product"]["model"] == "MockCam"
            time.sleep(1.4)
            assert service.poll() is None
        finally:
            service.terminate()
            service.wait(timeout=6)


if __name__ == "__main__":
    main(*(Path(value).resolve() for value in sys.argv[1:]))
