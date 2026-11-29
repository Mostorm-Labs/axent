# Third Party Lock

This file records the source of third-party assets vendored or referenced by Axent v1.

| Path | Source | Reference | Notes |
| --- | --- | --- | --- |
| `third_party/axdp` | `https://gitee.com/auditoryworks_hamedal/axdp.git` | `main` (`c8a1068b11ecd3dcabd69fcac6ef6e0d60a55ea4`) + `develop` (`c8367094fe861bea3b368d104b53b2fb4baeeaa0`) | Upstream tree `e4fda3464f3803575ae9d5027b3b594b79af2513` is reproducible with `git merge-tree --write-tree <main-sha> <develop-sha>`. Vendoring preserves the prior selection of files and LF line endings. |
| `third_party/axtp` | `https://github.com/Mostorm-Labs/axtp.git` vendor snapshot | `codex/nearcast-touchback-axtp` (`e986dcfd80ddd3361b922541ba01357d2c457735`) | AXTP v0.18-based touchback/input stream, canvas settings, and generated contract snapshot for this development branch. |
| `third_party/axtp-cpp-runtime` | `https://github.com/Mostorm-Labs/axtp-cpp-runtime.git` | `v0.18.0.1` (`7a0e31c3c833ee0ac65d41221fc47e647cf4ae69`) | Bound to AXTP `spec/v0.18.0` (`2d10c51b27101d2873b5bf5495f39e4a7725bad4`). |
| `third_party/IXWebSocket` | `https://github.com/machinezone/IXWebSocket.git` | `2efe037c9cc96fd536774f17bdb5215161ee5087` | Axent-owned WebSocket concrete dependency. |
| `third_party/hidapi` | `https://github.com/libusb/hidapi.git` | `c3509c11174fe80ff59a47119433a7db5299af85` | Axent-owned HID concrete dependency. |
| `third_party/tea/macos/TeaSdkMacOS_1.0.0.36` | vendor binary SDK from existing local package | `TeaSdkMacOS_1.0.0.36` | TEA macOS SDK. |
