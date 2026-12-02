# termux-waycomp

Universal, hardware-accelerated Wayland compatibility infrastructure for non-root Android and Termux `proot-distro` Linux environments.

## Repository Layout
- `docs/` — Principal systems architecture (`ARCHITECTURE.md`), `PROTOCOL_MATRIX.md`, `COMPOSITOR_MATRIX.md`, `GRAPHICS_BUFFER_STRATEGY.md`, `HYPRLAND_GUIDE.md`, and `INSTALL.md`.
- `termux-waycomp/` — Native Termux C11 infrastructure (`termux-waycompd`, `termux-waycomp` CLI, `waycomp_core` IPC/DRM/damage/diagnostics/surface/dmabuf modules, `proot-distro` launcher, Termux package recipe, C11 + TSan/ASan/UBSan tests).
- `android/` — `Termux:Waycomp` Android application (Java + NDK C++20 `ASurfaceControl` / `ASurfaceTransaction` / `AHardwareBuffer` / Vulkan fallback presenter).
- `src/` & `server.ts` — Interactive Architecture, Graphics Simulator, Protocol/Compositor Matrix, and Native Source/Probe Workbench.

## License
- `termux-waycomp/` core C11 infrastructure: **MIT**
- `android/` Android host application: **Apache-2.0**
