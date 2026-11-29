"""Emit direct SDK calls with literal sample arguments for the simulated-device test.

This path deliberately bypasses the production signature dispatcher, JSON conversion,
and Axent's AXDP encoder. The vendor library supplies the expected frame bytes.
"""
import json
from pathlib import Path
import sys


def literal(parameter, values, byte_inputs):
    name, kind, ctype = (parameter[k] for k in ("name", "kind", "type"))
    if kind == "length":
        return str(len(byte_inputs[parameter["derivedFrom"]]))
    if kind in ("hex", "text"):
        data = "".join("\\x%02x" % byte for byte in byte_inputs[name])
        return 'reinterpret_cast<%s>("%s")' % (ctype, data)
    value = values[name]
    if kind == "boolean":
        return "true" if value else "false"
    if kind == "enum":
        return "static_cast<sdk::%s>(%d)" % (ctype, value)
    if kind in ("integer", "decimal"):
        return "static_cast<%s>(%d)" % (ctype, int(value))
    raise ValueError("unexpected input type " + ctype)


def write_cases(apis):
    for api in apis:
        alpha = api["families"]["alpha"]["callable"]
        beta = api["families"]["beta"]["callable"]
        if not (alpha or beta):
            continue
        values = api["exampleArgs"]
        byte_inputs = {}
        for p in api["parameters"]:
            if p["kind"] == "hex":
                byte_inputs[p["name"]] = bytes.fromhex(values[p["name"]])
            if p["kind"] == "text":
                byte_inputs[p["name"]] = values[p["name"]].encode("utf-8")
        args = ", ".join(literal(p, values, byte_inputs) for p in api["parameters"])
        statement = 'record("%s", static_cast<sdk::%s&>(*device).%s(%s));' % (
            api["id"], api["owner"], api["name"], args)
        if alpha != beta:
            statement = ("if (alpha) " if alpha else "if (!alpha) ") + statement
        yield statement


if __name__ == "__main__":
    apis = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))["apis"]
    Path(sys.argv[2]).write_text("\n".join(write_cases(apis)) + "\n", encoding="utf-8")
