"""The deployable daemon reads device mappings relative to its TOML file."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


def run(daemon, cli):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        groups = root / "bindings.json"
        toml = root / "axent.toml"
        toml.write_text('[routing]\ndevices_file = "bindings.json"\n', encoding="utf-8")
        endpoint = "endpoint/meeting-room"
        row = {"endpointId": endpoint, "bindings": [
            {"adapter": "mock", "deviceId": "mock-device-001"},
            {"adapter": "axdp", "deviceId": "unplugged-unit"}
        ], "preferredAdapters": {"device.getInfo": "mock"}}
        groups.write_text(json.dumps({"devices": [row]}), encoding="utf-8")
        args = [daemon, "--config", str(toml), "--control", "axtp-ws", "--port", "0"]
        process = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            ready = process.stdout.readline()
            assert "listening on " in ready, (ready, process.stderr.read())
            url = "ws://" + ready.split()[-1]
            def query(*args):
                return json.loads(subprocess.check_output([cli, "--connect", url, *args, "--json"], timeout=6))
            devices = query("devices")["devices"]
            assert len(devices) == 1 and devices[0]["endpointId"] == endpoint, devices
            assert {d["adapter"]: d["online"] for d in devices[0]["bindings"]} == {"mock": True, "axdp": False}
            assert query("info", endpoint)["identity"]["deviceId"] == "mock-device-001"
            assert query("info", "endpoint/mock-primary")["identity"]["deviceId"] == "mock-device-001"
            assert query("methods", endpoint, "--adapter", "mock")["adapter"] == "mock"
        finally:
            process.terminate()
            process.communicate(timeout=6)
        groups.write_text(json.dumps({"devices": [row, row]}), encoding="utf-8")
        invalid = subprocess.run(args, capture_output=True, text=True, timeout=4)
        assert invalid.returncode != 0 and "listening on" not in invalid.stdout, invalid


if __name__ == "__main__":
    run(*sys.argv[1:])
