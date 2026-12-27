# StorageLens

**StorageLens** is a lightweight, native Windows 10/11 (64-bit) storage analyzer and system optimizer built with **C++20**, **Direct3D 11**, and **Dear ImGui**.

## Features
- **Full NTFS MFT Scan** *(Administrator)* & **Quick Folder Scan** — Indexes drives rapidly and visualizes disk usage.
- **Interactive Visual Treemap** — Balanced (Log) Scale view, click-to-zoom folders, and color-coded file type filtering (`Video`, `Image`, `Doc`, `Dev`, `Archive`, `Temp`, `Other`).
- **System Junk & Cache Cleaner** — Scans `%TEMP%`, `Windows\Temp`, `CrashDumps`, `D3DSCache`, `AMD\DxCache`, `Explorer` thumbnail/icon caches, and `Prefetch` with per-category toggles and a grouped treemap view.
- **Remove Bloatware & Privacy Controls** — Search/uninstall Windows apps and toggle telemetry settings (`DiagTrack`, Edge metrics, Explorer web search suggestions).
- **100% Local & Offline** — Zero telemetry, no background services, standalone static binary (no VC++ Redistributable required).

## Build from Source (Windows x64)

### Requirements
- Visual Studio 2022 (or Build Tools) with C++ Desktop Development
- CMake 3.20+
- [vcpkg](https://github.com/microsoft/vcpkg)

```powershell
vcpkg install "imgui[dx11-binding,win32-binding]:x64-windows-static"
cmake -B build-static -S . -DCMAKE_TOOLCHAIN_FILE="<path-to-vcpkg>/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static
cmake --build build-static --config Release
```

## License
[MIT License](LICENSE)
