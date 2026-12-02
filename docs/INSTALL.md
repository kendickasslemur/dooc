# termux-waycomp — Installation & Usage Guide

## 1. Prerequisites
- Android 10 (API Level 29) or newer (`arm64-v8a`, tested target: Xiaomi Redmi K20 Pro / SM8150 / Adreno 640).
- Termux (F-Droid / GitHub release) + `proot-distro` (no root, no KVM required).
- Inside your `proot-distro` (e.g., Arch Linux ARM): Mesa Turnip (`vulkan-freedreno` / KGSL build), `mesa` (Zink), and your desired compositor (`labwc`, `sway`, `swayfx`, `wayfire`, `mangowm`, or `hyprland`).

## 2. Building on Termux
```bash
pkg install cmake ninja clang wayland wayland-protocols libxkbcommon vulkan-headers vulkan-loader-android
cmake -S termux-waycomp -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix "$PREFIX"
```

## 3. Running
1. Verify hardware capability first:
   ```bash
   termux-waycomp doctor
   ```
2. Open the **Termux:Waycomp** Android app, then start the Termux parent daemon:
   ```bash
   termux-waycomp start
   termux-waycomp status
   ```
3. Launch a compositor inside `proot-distro`:
   ```bash
   termux-waycomp launch archlinux labwc
   # Or: sway, swayfx, wayfire, mangowm, Hyprland
   ```
4. Inspect logs or stop:
   ```bash
   termux-waycomp logs
   termux-waycomp stop
   ```
