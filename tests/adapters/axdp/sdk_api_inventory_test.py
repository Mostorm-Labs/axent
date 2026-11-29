"""Verify the independently generated SDK inventory and overload-sensitive details."""
import json
from pathlib import Path
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[3]
ADAPTER = ROOT / "adapters/axdp"


class InventoryTest(unittest.TestCase):
    def test_command_symbols_and_wire_collisions(self):
        commands = json.loads((ADAPTER / "api_catalog.json").read_text(encoding="utf-8"))["commands"]
        header = (ROOT / "third_party/axdp/src/protocol_defines.h").read_text(encoding="utf-8-sig")
        group = header.split("enum class UniCmd : int {", 1)[1].split("};", 1)[0]
        expected = {name: int(value, 16) for name, value in re.findall(
            r"^\s*(\w+)\s*=\s*(0[xX][0-9a-fA-F]+)\s*,", group, re.MULTILINE)}
        self.assertEqual({r["name"]: r["value"] for r in commands}, expected)
        self.assertEqual(len(commands), len(expected))
        by_name = {r["name"]: r for r in commands}
        self.assertEqual((by_name["AlphaUpgradeInfo"]["command"], by_name["BetaDeviceReset"]["command"]), (1, 1))
        self.assertEqual((by_name["AlphaUpgradeInfo"]["family"], by_name["BetaDeviceReset"]["family"]), ("alpha", "beta"))
        self.assertEqual(by_name["CommonAudioRecordData"]["value"], 0xBFFE5)
        self.assertEqual(by_name["CommonSetTailWiFiSSID"]["command"], 0xFF36)
        self.assertEqual(by_name["CommonSetUsbVid"]["apiIds"], [])
        self.assertIn("DeviceAccessor.getDeviceInfo()", by_name["BetaDeviceInfo"]["apiIds"])
        self.assertIn("DeviceAccessor.setRtspStreamUrl(const char*,size_t)", by_name["CommonSetRTSPStreamURL"]["apiIds"])
        for row in commands:
            self.assertEqual(row["command"], row["value"] & 0xFFFF)

    def test_all_declarations(self):
        rows = json.loads((ADAPTER / "api_catalog.json").read_text(encoding="utf-8"))["apis"]
        self.assertEqual(len({r["id"] for r in rows}), len(rows))
        for owner, filename in [("DeviceAccessor", "axdp_api.h"), ("DeviceAccessorEx", "axdp_api_ex.h")]:
            header = (ROOT / "third_party/axdp/include" / filename).read_text(encoding="utf-8").split("class AXDP_API " + owner + " ", 1)[1]
            declared = re.findall(r"(?:virtual|static)\s+[^\n(]*?\b(\w+)\s*\((?!const DeviceAccessor)", header)
            self.assertCountEqual([r["name"] for r in rows if r["owner"] == owner], [n for n in declared if n != owner])
        by_id = {r["id"]: r for r in rows}
        self.assertEqual(by_id["DeviceAccessor.startAudioRecord(uint16_t)"]["families"]["beta"]["command"], 0x63)
        self.assertEqual(by_id["DeviceAccessorEx.startAudioRecord(uint32_t)"]["families"]["beta"]["command"], 0x25)
        self.assertFalse(by_id["DeviceAccessor.resetDevice()"]["families"]["alpha"]["callable"])
        self.assertTrue(by_id["DeviceAccessor.resetDevice()"]["families"]["beta"]["callable"])
        for name in ("setRtspStreamUrl", "setAlgAuthContent", "setMuted", "getDeviceUniqueId"):
            row = next(r for r in rows if r["name"] == name)
            self.assertFalse(row["families"]["beta"]["callable"])
        subprocess.run([sys.executable, str(ADAPTER / "generate_sdk_api.py"), "--check"], check=True)


if __name__ == "__main__":
    unittest.main()
