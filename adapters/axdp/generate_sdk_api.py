"""Generate the Workbench index and checked, typed calls into the pinned SDK.

Run with --check in CI. Unrecognized source patterns fail the audit; adding an
SDK declaration requires regenerating and reviewing both checked-in outputs.
"""
import argparse
import json
from pathlib import Path
import re
import sys

DIR = Path(__file__).resolve().parent
ROOT = DIR.parents[1]
SDK = ROOT / "third_party/axdp"
DEFS = (SDK / "include/axdp_defines.h").read_text(encoding="utf-8-sig")
EX = (SDK / "include/axdp_api_ex.h").read_text(encoding="utf-8")
WIRE = (SDK / "src/protocol_defines.h").read_text(encoding="utf-8-sig")
OWNERS = {"DeviceAccessor": "axdp_api.h", "DeviceAccessorEx": "axdp_api_ex.h"}


def strip_comments(text):
    return re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", lambda m: "\n" * m[0].count("\n"), text)


def ref(path, lineno):
    return f"{path.relative_to(ROOT).as_posix()}:{lineno}"


def parameters(text):
    result = []
    for arg in filter(None, text.strip().split(",")):
        decl = arg.split("=")[0].strip()
        m = re.fullmatch(r"(.+?)(\w+)$", decl)
        if not m:
            raise ValueError("Unrecognized declaration: " + decl)
        ctype = re.sub(r"\s*\*\s*", "*", m[1].strip())
        result.append((ctype, m[2]))
    return result


def enum_values(typename):
    enum = re.search(r"\benum (?:class )?" + typename + r"\s*:[^{]+\{([^}]+)}",
                     strip_comments(DEFS + "\n" + EX))
    if not enum:
        return []
    return [{"name": n, "value": int(v, 0)} for n, v in re.findall(r"(\w+)\s*=\s*(-?0x[\dA-Fa-f]+|-?\d+)", enum[1])]


def implementation_index():
    index = {}
    for filename in ("device_accessor_impl.cpp", "message_send_handler.cpp", "message_send_handler_ex.cpp",
                     "human_interface_handler.cpp", "axdp_api.cpp"):
        path = SDK / "src" / filename
        src = strip_comments(path.read_text(encoding="utf-8-sig"))
        for m in re.finditer(r"\b(DeviceAccessorImpl|DeviceAccessor|AlphaDeviceAccessor|BetaDeviceAccessor)::(\w+)\s*\(([^(){};]*)\)\s*\{", src):
            if m[1] == m[2]:
                continue
            begin, depth = m.end(), 1
            for end in range(begin, len(src)):
                depth += (src[end] == "{") - (src[end] == "}")
                if not depth:
                    break
            types = tuple(t for t, _ in parameters(m[3]))
            index[m[1], m[2], types] = (ref(path, 1 + src.count("\n", 0, m.start())), src[begin:end])
    return index


# Reviewed cases whose public signatures alone do not describe sending behavior.
EXCLUSIONS = {
    "Create": "创建并打开 SDK 设备句柄，生命周期由 Host 管理。",
    "setQueueMode": "改变 SDK 消息队列模式，属于 Host 会话配置。",
    "registerCbDelegate": "注册进程内 C++ 回调对象。",
    "unregisterCbDelegate": "注销进程内 C++ 回调对象。",
    "startFirmwareUpgrade": "固件升级包含文件或缓冲区读取、多步传输及进度回调。",
    "syncGetConfigJson": "SDK 内部等待回调并返回缓存引用，单次交换可使用 getConfigJson。",
    "syncGetDeviceInfo": "SDK 内部等待回调并返回列表引用，单次交换可使用 getDeviceInfo。",
    "setFbfParam": "从本地文件读取数据，随后按设备回调分段传输。",
    "setMuted": "使用人机接口专用 HID Output Report 并修改本地 LED 状态。",
    "setOffHook": "使用人机接口专用 HID Output Report 并修改本地摘机状态。",
    "setRtspStreamUrl": "当前 SDK 打包的是 url 指针变量的地址，不能正确发送调用者的字符串。",
    "setAlgAuthContent": "当前 SDK 打包的是 auth_content 指针变量的地址，不能正确发送调用者的缓冲区。",
    "reboot": "SDK 注明部分设备重启没有回包，需按设备重新枚举完成。",
}
NOTES = {
    "testKey": "SDK 将 CommandResult 编码为 1，其他枚举值编码为 0。",
    "testLed": "SDK 将 CommandResult 编码为 1，其他枚举值编码为 0。",
    "getEncryptedInfo": "SDK 声明 state，但该版本封包时未写入此参数。",
    "getTestResult": "SDK 声明 test_index，但该版本封包时未写入此参数。",
    "setMacAddress": "SDK 从整数中取 6 个 MAC 地址字节。请输入十进制字符串。",
    "setManualFocusPosition": "SDK 使用 32 位整数编码位置；头文件形参名为 port 并注明范围 1024–65535。",
    "startAudioRecord": "该接口只发送录音控制指令。音频数据报告和录音文件需要独立接收流程。",
    "stopAudioRecord": "仅发送停止录音控制指令，工作台不会接收或保存录音。",
    "audioInputDetect": "控制输入检测开关。设备后续的检测事件独立于这次交换。",
    "audioBeamReport": "控制波束报告开关。设备后续的波束事件独立于这次交换。",
    "setIPAddress": "SDK 原样复制 ip_addr 的四个内存字节，请按该设备要求提供网络地址值。",
    "setNetmask": "SDK 原样复制 netmask 的四个内存字节。",
    "setGateway": "SDK 原样复制 gateway 的四个内存字节。",
}
BOUNDS = {
    ("setSpeakerTrackDelay", "second"): (1, 5),
    ("setViscaUdpPort", "port"): (1024, 65535),
    ("setManualFocusPosition", "port"): (1024, 65535),
    ("setDereverationAlgParam", "val"): (0, 100),
    ("setUsbSpeedMode", "val"): (0, 255),  # SDK narrows these to one byte.
    ("setMuteLightEnhancement", "val"): (0, 255),
    ("setMacAddress", "mac_addr"): (0, (1 << 48) - 1),
    ("startAudioRecord", "mic_mask"): (0, 15),  # mic0..3 per DeviceAccessorEx
}


def parameter_specs(name, params):
    specs = []
    for typ, key in params:
        spec = {"name": key, "type": typ}
        if key in ("len", "idx_len", "length", "bytes", "size") and specs and "*" in specs[-1]["type"]:
            spec.update(kind="length", derivedFrom=specs[-1]["name"], note="使用前一参数的实际字节数（UTF-8 或解码后的字节串）。")
        elif opts := enum_values(typ):
            spec.update(kind="enum", options=opts)
        elif typ == "bool":
            spec["kind"] = "boolean"
        elif typ in ("const char*", "const uint8_t*"):
            is_hex = typ == "const uint8_t*" or key in ("hwid", "sn", "auth_content", "lic_content", "buffer")
            limit = 16384
            if key in ("sn", "hwid"):
                limit = 64  # MAX_HARDWARE_ID_LENGTH, MAX_SERIAL_NUMBER_LENGTH
            if key in ("sub_idx", "sub_index"):
                limit = 32
            if name == "setConfigJsonSubIndex" and key == "cfg":
                limit -= 38  # sizeof(SubindexHeader)
            if name in EXCLUSIONS or name == "getDeviceUniqueId":
                # Dedicated workflows / SDK stubs have no Workbench transfer limit.
                spec.update(kind="hex" if is_hex else "text")
            else:
                spec.update(kind="hex" if is_hex else "text", maxBytes=limit)
                if limit == 16384:
                    spec["note"] = "调试通道的单帧载荷上限为 16384 字节。"
                elif key in ("hwid", "sn"):
                    spec["note"] = "SDK 本地固定缓冲区最多容纳 64 字节标识数据。"
                elif key in ("sub_idx", "sub_index"):
                    spec["note"] = "SDK 子索引字段最多 32 字节。"
                else:
                    spec["note"] = "单帧载荷需预留 38 字节 SDK 子索引头。"
        elif m := re.fullmatch(r"(u?)int(8|16|32|64)_t", typ):
            unsigned = bool(m[1])
            bits = int(m[2])
            minval = 0 if unsigned else -(1 << (bits - 1))
            maxval = (1 << (bits - (not unsigned))) - 1
            lo, hi = BOUNDS.get((name, key), (minval, maxval))
            spec.update(kind="decimal" if bits == 64 else "integer", minimum=lo, maximum=hi)
        elif typ in ("int", "long"):
            if typ == "long":
                spec.update(kind="opaque", note="平台原生文件描述符")
            else:
                spec.update(kind="integer", minimum=-(1 << 31), maximum=(1 << 31) - 1)
        elif typ in ("EventCallbackDelegate*", "const wchar_t*"):
            spec["kind"] = "opaque"
        else:
            raise ValueError(f"Unreviewed parameter {name}: {typ} {key}")
        specs.append(spec)
    return specs


def example(spec):
    kind = spec["kind"]
    if kind == "text":
        return "{}" if spec["name"] == "cfg" else "test"
    if kind == "hex":
        return "0102"
    if kind == "boolean":
        return True
    if kind == "enum":
        return spec["options"][0]["value"]
    if kind == "decimal":
        return "73588229205"
    if spec["name"] == "dst":
        return 2  # Typical AXDP device address, distinct from the host address 1.
    if spec["name"] == "test_result":
        return 2
    return max(1, spec.get("minimum", 1))


def family_entry(impl, name, types, family):
    key = (family.title() + "DeviceAccessor", name, types)
    fallback = ("DeviceAccessor" if name == "Create" else "DeviceAccessorImpl", name, types)
    if key not in impl and fallback not in impl:
        raise ValueError("No implementation for " + str(key))
    at, body = impl.get(key) or impl[fallback]
    result = {"source": at, "callable": False}
    if name in EXCLUSIONS:
        result["reason"] = EXCLUSIONS[name]
    elif name.startswith(("setUpgrade", "setUpdatePacket")):
        result["reason"] = "仅配置 SDK 固件升级会话状态。"
    elif re.fullmatch(r"\s*return (0|-1);\s*", body):
        result["reason"] = "此 SDK 实现直接返回常量，未发送设备命令。"
    else:
        commands = re.findall(r"MessageBuilder::pack\(\s*(?:axdp::)?UniCmd::(\w+)", body)
        if len(commands) != 1 or body.count("return send(msg);") != 1:
            raise ValueError(f"Unreviewed request path: {at} {name}: {body[:180]}")
        symbol = commands[0]
        encoded = re.search(r"\b" + symbol + r"\s*=\s*(0[xX][0-9a-fA-F]+)", WIRE)
        if not encoded:
            raise ValueError("No wire enumeration for " + symbol)
        result.update(callable=True, reason="SDK 单次组帧", command=int(encoded[1], 16) & 0xffff,
                      commandSymbol=symbol)
    return result


def inventory():
    impl = implementation_index()
    rows = []
    for owner, filename in OWNERS.items():
        path = SDK / "include" / filename
        src = path.read_text(encoding="utf-8")
        start = src.index("class AXDP_API " + owner + " ")
        for m in re.finditer(r"^\s*(?:static|virtual)\s+([^\n(;]+?)\(([^)]*)\)", src[start:], re.M):
            method = re.search(r"(\w+)$", m[1])
            if not method or method[1] == owner:
                continue
            name = method[1]
            params = parameters(m[2])
            types = tuple(t for t, _ in params)
            shape = parameter_specs(name, params)
            families = {f: family_entry(impl, name, types, f) for f in ("alpha", "beta")}
            pos = src.index(m[1], start + m.start())
            row = {"id": f"{owner}.{name}({','.join(types)})", "name": name, "owner": owner,
                   "signature": f"{m[1].strip()}({m[2].strip()})", "parameters": shape,
                   "families": families, "declaration": ref(path, src.count("\n", 0, pos) + 1)}
            if name in NOTES:
                row["note"] = NOTES[name]
            if name == "Create" and any(p["name"] == "file_desc" for p in shape):
                row["note"] = "仅在 Android 构建下声明的工厂重载。"
            if name == "startAudioRecord" and owner == "DeviceAccessor":
                row["note"] += " 单位为秒，头文件注释举例 600 秒，调用时需要显式传入。"
            if name == "startAudioRecord" and owner == "DeviceAccessorEx":
                row["note"] += " mic_mask 为 mic0 至 mic3 的位掩码。"
            if any(f["callable"] for f in families.values()):
                row["exampleArgs"] = {p["name"]: example(p) for p in shape if p["kind"] != "length"}
            rows.append(row)
    return rows


def commands(rows):
    # Keep symbols distinct even when different family masks encode the same
    # 16-bit request. The SDK's MessageBuilder::removeMask uses the low word.
    text = strip_comments(WIRE)
    mask_scope = re.search(r"enum class ProtocolType[^{}]*\{([^}]*)}", text)[1]
    masks = {int(value, 0): name.lower() for name, value in
             re.findall(r"(\w+)\s*=\s*(0[xX][0-9a-fA-F]+)", mask_scope)}
    scope = re.search(r"enum class UniCmd[^{}]*\{([^}]*)}", text)
    impl = implementation_index()
    references = {}
    impl_symbols = re.compile(r"\bUniCmd::(\w+)\b")
    for row in rows:
        name = row["name"]
        types = tuple(p["type"] for p in row["parameters"])
        for owner in ("AlphaDeviceAccessor", "BetaDeviceAccessor", "DeviceAccessorImpl", "DeviceAccessor"):
            definition = impl.get((owner, name, types))
            if definition:
                for symbol in set(impl_symbols.findall(definition[1])):
                    references.setdefault(symbol, set()).add(row["id"])
    result = []
    values = {}
    previous = -1
    for entry in re.finditer(r"([^,]+)(?:,|$)", scope[1]):
        token = entry[1].strip()
        if not token:
            continue
        m = re.fullmatch(r"(\w+)(?:\s*=\s*(?:UniCmd::)?(\w+))?", token)
        if not m:
            raise ValueError("Unreviewed UniCmd declaration: " + token)
        name, initializer = m.groups()
        if not initializer:
            value = previous + 1
        elif initializer in values:
            value = values[initializer]
        else:
            value = int(initializer, 0)
        values[name] = previous = value
        line = text.count("\n", 0, scope.start(1) + entry.start() + entry[0].index(name)) + 1
        row = {"name": name, "value": value, "family": masks[value & ~0xffff],
               "command": value & 0xffff, "declaration": ref(SDK / "src/protocol_defines.h", line),
               "apiIds": sorted(references.get(name, ()))}
        if name == "CommonAudioRecordData":
            row["note"] = "录音数据为设备主动上报。枚举真实值为 0xBFFE5，SDK 在接收时使用 Common 掩码换算设备消息；不能将其低 16 位当作录音读取请求。"
        elif "Upgrade" in name:
            row["note"] = "SDK 内部固件传输阶段，需结合升级状态与分片流程。"
        elif name in ("CommonSetFbfParamsData", "CommonSetFbfParamsStop"):
            row["note"] = "SDK 内部 FBF 文件分片传输阶段。"
        result.append(row)
    return result


def argument_expr(p):
    key, typ, kind = p["name"], p["type"], p["kind"]
    field = f'args.at("{key}"), "{key}"'
    if kind == "integer":
        return f'static_cast<{typ}>(sdk_inputs::integer({field}, {p["minimum"]}LL, {p["maximum"]}LL))'
    if kind == "boolean":
        return f'sdk_inputs::boolean({field})'
    if kind == "decimal":
        return f'sdk_inputs::decimal({field}, {p["maximum"]}ULL)'
    if kind == "enum":
        choices = ", ".join(str(x["value"]) for x in p["options"])
        return f'static_cast<sdk::{typ}>(sdk_inputs::enumeration({field}, {{{choices}}}))'
    if kind == "length":
        return f'static_cast<{typ}>(value_{p["derivedFrom"]}.size())'
    if typ == "const uint8_t*":
        return f'reinterpret_cast<const uint8_t*>(value_{key}.data())'
    return f'value_{key}.data()'


def dispatch(rows):
    out = ["// Generated by generate_sdk_api.py. The pinned SDK owns command and payload encoding."]
    for row in rows:
        families = [family for family, data in row["families"].items() if data["callable"]]
        if not families:
            continue
        check = f'api == "{row["id"]}"'
        if len(families) == 1:
            check += " && " + ("alpha" if families[0] == "alpha" else "!alpha")
        out.append(f'    if ({check}) {{')
        inputs = [p for p in row["parameters"] if p["kind"] != "length"]
        names = ", ".join(f'"{p["name"]}"' for p in inputs)
        out.append(f'        sdk_inputs::fields(args, {{{names}}});')
        for p in inputs:
            if p["kind"] in ("text", "hex"):
                helper = "text" if p["kind"] == "text" else "bytes"
                key = p["name"]
                out.append(f'        const auto& value_{key} = sdk_inputs::{helper}(args.at("{key}"), "{key}", {p["maxBytes"]});')
        args = [argument_expr(p) for p in row["parameters"]]
        call = f'static_cast<sdk::{row["owner"]}&>(engine).{row["name"]}'
        if args:
            out.append(f'        return {call}(\n            ' + ',\n            '.join(args) + ');')
        else:
            out.append(f'        return {call}();')
        out.append('    }')
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="compare the checked-in generated artifacts")
    args = parser.parse_args()
    rows = inventory()
    result = {
        "api_catalog.json": json.dumps({"apis": rows, "commands": commands(rows)}, indent=2, ensure_ascii=False) + "\n",
        "sdk_api_calls.inc": dispatch(rows),
    }
    for name, content in result.items():
        path = DIR / name
        if args.check:
            if not path.exists() or path.read_text(encoding="utf-8") != content:
                sys.exit(f"Stale {name}: run {Path(__file__).relative_to(ROOT)}")
        else:
            with path.open("w", encoding="utf-8", newline="\n") as output:
                output.write(content)


if __name__ == "__main__":
    main()
