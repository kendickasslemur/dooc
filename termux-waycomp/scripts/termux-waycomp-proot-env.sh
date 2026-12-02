#!/data/data/com.termux/files/usr/bin/sh
# termux-waycomp-proot-env.sh — Launch a proot-distro Wayland compositor cleanly
set -eu

DISTRO="${1:-archlinux}"
COMPOSITOR="${2:-labwc}"

RUNTIME_DIR="${XDG_RUNTIME_DIR:-/data/data/com.termux/files/usr/tmp}"
PARENT_SOCK="${RUNTIME_DIR}/wayland-host-0"

if [ ! -S "${PARENT_SOCK}" ]; then
    echo "[termux-waycomp] Parent Wayland socket not found at ${PARENT_SOCK}." >&2
    echo "Run 'termux-waycomp start' first and ensure Termux:Waycomp APK is connected." >&2
    exit 1
fi

# Determine renderer defaults based on compositor requirements:
# SwayFX and Wayfire require GLES2 (via Zink over Turnip) for SceneFX/effects.
case "${COMPOSITOR}" in
    swayfx|wayfire|Hyprland)
        WLR_RENDERER_DEFAULT="gles2"
        ;;
    *)
        WLR_RENDERER_DEFAULT="vulkan"
        ;;
esac

exec proot-distro login "${DISTRO}" \
    --bind "${RUNTIME_DIR}:/tmp/waycomp-runtime" \
    -- /usr/bin/env \
        XDG_RUNTIME_DIR=/tmp/waycomp-runtime \
        WAYLAND_DISPLAY=wayland-host-0 \
        WLR_BACKENDS=wayland \
        WLR_RENDERER="${WLR_RENDERER:-${WLR_RENDERER_DEFAULT}}" \
        AQ_BACKEND=wayland \
        HYPRLAND_NO_SD_NOTIFY=1 \
        MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-kgsl}" \
        GALLIUM_DRIVER="${GALLIUM_DRIVER:-zink}" \
        TU_DEBUG="${TU_DEBUG:-noconform}" \
        "${COMPOSITOR}"
