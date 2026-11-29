"""Exercise the standalone axctl and axentd binaries over a real loopback socket."""

import json
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time


def run_cli(executable, *arguments, expected_exit):
    process = subprocess.run(
        [executable, *arguments], capture_output=True, text=True, timeout=15
    )
    assert process.returncode == expected_exit, (arguments, process)
    return process


def check_error(process, delivery):
    output = json.loads(process.stdout)
    assert output["ok"] is False, output
    error = output["error"]
    assert error["code"] and isinstance(error["retryable"], bool), error
    assert error["delivery"] == delivery, error
    assert process.stderr.strip(), process
    return error


def wait_for_listener(process, log):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        output = log.read_text(encoding="utf-8", errors="replace")
        if process.poll() is not None:
            raise AssertionError(f"axentd exited during startup:\n{output}")
        ready = re.search(r"axentd listening on 127\.0\.0\.1:(\d+)", output)
        if ready:
            return f"ws://127.0.0.1:{ready.group(1)}"
        time.sleep(0.02)
    raise AssertionError(f"axentd did not publish a ready endpoint:\n{output}")


def main(daemon, cli):
    help_text = run_cli(cli, "--help", expected_exit=0).stdout
    assert "--connect" in help_text and "info" in help_text, help_text
    invalid = run_cli(cli, "info", "--json", expected_exit=2)
    check_error(invalid, "not_sent")

    # Reserve a port without listening so no unrelated service can accept this call.
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        url = f"ws://127.0.0.1:{reservation.getsockname()[1]}"
        failed = run_cli(cli, "--connect", url, "info", "endpoint/mock-primary",
                         "--json", expected_exit=3)
        check_error(failed, "not_sent")

    with tempfile.TemporaryDirectory() as directory:
        log = Path(directory) / "axentd.log"
        with log.open("w", encoding="utf-8") as daemon_output:
            process = subprocess.Popen(
                [daemon, "--foreground", "--control", "axtp-ws", "--port", "0"],
                stdout=daemon_output, stderr=subprocess.STDOUT, cwd=directory,
            )
            try:
                url = wait_for_listener(process, log)
                reply = run_cli(cli, "--connect", url, "info", "endpoint/mock-primary",
                                "--json", expected_exit=0)
                info = json.loads(reply.stdout)
                assert info["identity"]["deviceId"] == "mock-device-001", info
                assert info["product"]["model"] == "MockCam", info
                missing = run_cli(cli, "--connect", url, "info", "endpoint/absent",
                                  "--json", expected_exit=5)
                error = check_error(missing, "completed")
                assert error["code"] == "not_found" and not error["retryable"], error
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == "__main__":
    main(*sys.argv[1:])
