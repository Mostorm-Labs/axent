"""Exercise discovery, calls and an interactive JSONL session against the mock daemon."""

import json
from pathlib import Path
from queue import Queue
import subprocess
import sys
import tempfile
import threading

from device_info_e2e import run_cli, wait_for_listener


def row(identifier, **changes):
    request = {"id": identifier, "target": "endpoint/mock-primary",
               "method": "device.getInfo", "params": {}}
    request.update(changes)
    return json.dumps(request) + "\n"


def test_cli(cli, url, work):
    target = "endpoint/mock-primary"
    def invoke(*args):
        return json.loads(run_cli(cli, "--connect", url, *args, "--json", expected_exit=0).stdout)

    devices = invoke("devices")["devices"]
    assert any(device["endpointId"] == target for device in devices)
    methods = invoke("methods", target)["methods"]
    assert any(method["name"] == "device.getInfo" for method in methods)
    assert invoke("describe", "device.getInfo", "--target", target)["name"] == "device.getInfo"
    assert invoke("methods", target, "--adapter", "mock")["adapter"] == "mock"
    assert invoke("describe", "device.getInfo", "--adapter", "mock")["adapter"] == "mock"
    assert invoke("info", target, "--adapter", "mock") == invoke("info", target)
    params = work / "params.json"
    params.write_text("{}", encoding="utf-8")
    assert invoke("call", target, "device.getInfo", "--params-file", str(params)) == invoke("info", target)
    assert invoke("call", target, "device.getInfo", "--adapter", "mock") == invoke("info", target)
    for command in (["devices", "--adapter", "mock"], ["info", target, "--adapter", ""],
                    ["session", "--jsonl", "--adapter", "mock"]):
        run_cli(cli, "--connect", url, *command, expected_exit=2)
    params.write_text("[]", encoding="utf-8")
    failed = run_cli(cli, "--connect", url, "call", target, "device.getInfo",
                     "--params-file", str(params), expected_exit=2)
    assert json.loads(failed.stdout)["error"]["delivery"] == "not_sent"
    run_cli(cli, "--connect", url, "devices", "--timeout-ms", "60001", expected_exit=2)

    args = [cli, "--connect", url, "session", "--jsonl"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as process:
        try:
            process.stdin.write(row("first"))
            process.stdin.flush()
            # The first response must arrive without EOF or a subsequent input line.
            first_line = Queue()
            reader = threading.Thread(target=lambda: first_line.put(process.stdout.readline()), daemon=True)
            reader.start()
            first = json.loads(first_line.get(timeout=10))
            reader.join()
            assert first["id"] == "first" and first["result"]["product"]["model"] == "MockCam"
            lines = [row(str(i), timeoutMs=5000) for i in range(100)]
            lines.extend([row("picked", adapter="mock"), row("bad", timeoutMs=0),
                          row("wrong", extra=True), row("empty", adapter=""), row("typed", adapter=1)])
            stdout, stderr = process.communicate("".join(lines), timeout=15)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        assert process.returncode == 0, stderr
        output = [json.loads(line) for line in stdout.splitlines()]
        assert len(output) == 105
        replies = {r["id"]: r for r in output}
        assert all(replies[str(i)]["ok"] for i in range(100))
        assert replies["picked"]["result"] == first["result"]
        for name in ("bad", "wrong", "empty", "typed"):
            assert replies[name]["error"]["code"] == "invalid_argument"
            assert replies[name]["error"]["delivery"] == "not_sent"

    for invalid in (row("seen"), '{}\n', 'not-json\n', '{"id":"a","id":"b"}\n'):
        result = subprocess.run(args, input=row("seen") + invalid + row("ignored"),
                                capture_output=True, text=True, timeout=10)
        assert result.returncode == 2 and "2" in result.stderr, result
        assert json.loads(result.stdout)["id"] == "seen"  # only the already-admitted request


def main(daemon, cli):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        log = work / "axentd.log"
        with log.open("w", encoding="utf-8") as output:
            process = subprocess.Popen([daemon, "--control", "axtp-ws", "--port", "0"],
                                       cwd=work, stdout=output, stderr=subprocess.STDOUT)
            try:
                test_cli(cli, wait_for_listener(process, log), work)
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    main(*sys.argv[1:])
