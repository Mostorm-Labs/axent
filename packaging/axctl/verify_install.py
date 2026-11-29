"""Install the AxentControl component and replay its examples using only staged assets."""

import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def by_id(lines):
    results = {}
    for line in lines.splitlines():
        value = json.loads(line)
        assert value["id"] not in results, value["id"]
        results[value["id"]] = value
    return results


def verify(cmake, build, config):
    with tempfile.TemporaryDirectory(prefix="axent-control-") as directory:
        work = Path(directory)
        prefix = work / "installed package"
        install = [cmake, "--install", build, "--prefix", str(prefix), "--component", "AxentControl"]
        if config:
            install.extend(["--config", config])
        subprocess.run(install, cwd=work, check=True, timeout=60)
        share = prefix / "share" / "axctl"
        manifest = read_json(share / "manifest.json")
        assert manifest["deviceRoutingVersion"] == 1
        assert manifest["axentVersion"] and manifest["cliSchemaVersion"] == 1
        assert manifest["runtime"]["version"] and manifest["axtpSpec"]["tag"]
        revision = manifest["runtime"]["commit"]
        assert revision is None or re.fullmatch(r"[0-9a-f]{40,64}", revision)
        assert re.fullmatch(r"[0-9a-f]{64}", manifest["runtime"]["generatedManifestSha256"])
        assert re.fullmatch(r"[0-9a-f]{40}", manifest["axtpSpec"]["commit"])
        for filename in ("method_registry.generated.json", "schema.generated.json", "error_code.generated.json"):
            contents = (share / filename).read_bytes()
            assert json.loads(contents) and hashlib.sha256(contents).hexdigest() == manifest["sha256"][filename]
        assert read_json(share / "axctl-session-v1.schema.json")["$defs"]["request"]
        assert (share / "AXCTL_AGENT_GUIDE.md").stat().st_size > 0

        suffix = ".exe" if os.name == "nt" else ""
        bin_dir = prefix / "bin"
        daemon, cli = (bin_dir / (name + suffix) for name in ("axentd", "axctl"))
        env = os.environ.copy()
        for key in ("DYLD_LIBRARY_PATH", "DYLD_FRAMEWORK_PATH", "LD_LIBRARY_PATH", "AXENT_DISCOVERY_CONFIG"):
            env.pop(key, None)
        env["PATH"] = str(bin_dir)
        if os.name == "nt":
            env["PATH"] += os.pathsep + str(Path(os.environ["SystemRoot"]) / "System32")
        log_path = work / "daemon.log"
        with log_path.open("w", encoding="utf-8") as log:
            process = subprocess.Popen(
                [str(daemon), "--control", "axtp-ws", "--foreground", "--port", "0",
                 "--config", str(share / "axent.toml")],
                cwd=work, env=env, stdout=log, stderr=subprocess.STDOUT,
            )
            try:
                deadline = time.monotonic() + 10
                while True:
                    text = log_path.read_text(encoding="utf-8", errors="replace")
                    match = re.search(r"axentd listening on (127\.0\.0\.1:\d+)", text)
                    if match:
                        break
                    assert process.poll() is None and time.monotonic() < deadline, text
                    time.sleep(0.02)
                args = [str(cli), "--connect", "ws://" + match.group(1)]
                devices = json.loads(subprocess.check_output(args + ["devices", "--json"],
                                                             cwd=work, env=env, timeout=10))
                targets = {device["endpointId"] for device in devices["devices"]}
                examples = share / "examples"
                requests = (examples / "mock.requests.jsonl").read_text(encoding="utf-8")
                expected = by_id((examples / "mock.expected.jsonl").read_text(encoding="utf-8"))
                sample = by_id(requests)
                assert len(expected) == 2 and sample.keys() == expected.keys()
                assert all(value["ok"] for value in expected.values())
                assert all(value["target"] in targets for value in sample.values())
                replay = subprocess.run(args + ["session", "--jsonl"], input=requests, text=True,
                                        cwd=work, env=env, capture_output=True, timeout=10, check=True)
                assert by_id(replay.stdout) == expected, replay
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    verify(*sys.argv[1:])
