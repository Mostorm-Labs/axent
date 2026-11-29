"""Exercise zero-client polling and deployment config through the shipped daemon."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def wait_log(process, path, marker):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if path.exists() and marker in path.read_text(encoding="utf-8"):
            return
        assert process.poll() is None, (marker, process.communicate())
        time.sleep(0.02)
    raise AssertionError(f"Missing {marker!r} in {path}")


def run(daemon):
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        catalog = work / "devices.csv"
        config = work / "discovery.toml"
        config.write_text('[discovery]\nscan_interval_ms = 25\n'
                          '[discovery.axdp]\ndevices_csv = "devices.csv"\n', encoding="utf-8")
        command = [daemon, "--control", "axtp-ws", "--port", "0", "--log", "--log-dir", str(work)]
        for log_name, mode_args in [("background", []), ("system-service", ["--system-service"])]:
            # Launch from another directory. The initial scan must report a bad
            # catalog, then detect its replacement even before any client connects.
            catalog.write_text("wrong,columns\n1,2\n", encoding="utf-8")
            log = work / (log_name + ".log")
            process = subprocess.Popen(command + mode_args + ["--config", str(config), "--log-file", log_name],
                                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                wait_log(process, log, "adapter discovery failed")
                catalog.write_text("vendorId,productId\n8137,33387\n", encoding="utf-8")
                wait_log(process, log, "adapter discovery recovered")
                assert process.poll() is None
            finally:
                if process.poll() is None:
                    process.terminate()
                process.communicate(timeout=5)

        # Detached processes inherit this path, including when their cwd changes.
        env = dict(os.environ, AXENT_DISCOVERY_CONFIG=str(config))
        catalog.unlink()
        finished = subprocess.run(command + ["--on-demand", "--idle-timeout-ms", "175",
                                             "--log-file", "on-demand"], env=env,
                                  capture_output=True, text=True, timeout=5)
        assert finished.returncode == 0, finished
        assert "adapter discovery failed" in (work / "on-demand.log").read_text(encoding="utf-8")
        config.write_text("[discovery]\nscan_interval_ms = -1\n", encoding="utf-8")
        invalid = subprocess.run(command + ["--config", str(config)], capture_output=True, text=True, timeout=3)
        assert invalid.returncode == 1 and "scan_interval_ms" in invalid.stderr, invalid


if __name__ == "__main__":
    run(sys.argv[1])
