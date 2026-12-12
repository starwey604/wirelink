# Wirelink Documentation

[简体中文文档总览 (Simplified Chinese)](README.md) · [Main README](../README.md)

Start with the [English quick start](../README-en.md). Detailed engineering documentation is available in [Simplified Chinese](README.md).

## Compatibility

- **Source:** Starting at 1.0.0, `find_package(Wirelink 1.0.0 CONFIG REQUIRED)` accepts that release or newer 1.x releases (`SameMajorVersion`). WLC must match the major. Generated headers, manifests and `wlc inspect` also require a minimum Wirelink minor, initially 0.
- **Binaries:** Wirelink targets static embedding. Rebuild the application, generated C and SDK together when upgrading. Swapping shared libraries across minor versions has no binary ABI guarantee.
- **Wire:** The [wire format](wire-format.md) stays stable across 1.x. Peers still need compatible schemas, codecs and framing. Use `wlc validate new.wl --previous old.wl` to check schema evolution.

## Engineering guides

- [文档总览 (`README.md`)](README.md)
- [二进制线协议规范 (`wire-format.md`)](wire-format.md)
- [传输层移植指南 (`porting-adapters.md`)](porting-adapters.md)
- [开发与验证指南 (`development.md`)](development.md)
