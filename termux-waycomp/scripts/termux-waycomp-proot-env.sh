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

# Per-compositor validated rendering & backend presets:
# - Labwc, Sway, MangoWC: native Vulkan renderer on Turnip (or GLES2 via Zink)
# - SwayFX, Wayfire, Hyprland: GLES2/EGL required (Zink over Turnip)
case "${COMPOSITOR}" in
    swayfx|wayfire)
        WLR_RENDERER_DEFAULT="gles2"
        ;;
    Hyprland|hyprland)
        WLR_RENDERER_DEFAULT="gles2"
        export AQ_BACKEND="wayland"
        export AQ_NO_MODIFIERS="${AQ_NO_MODIFIERS:-1}"
        export HYPRLAND_NO_SD_NOTIFY=1
        ;;
    labwc|sway|mangowm|mango)
        WLR_RENDERER_DEFAULT="vulkan"
        ;;
    *)
        echo "[termux-waycomp] Warning: unknown compositor '${COMPOSITOR}', defaulting to WLR_RENDERER=vulkan." >&2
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
        AQ_BACKEND="${AQ_BACKEND:-wayland}" \
        AQ_NO_MODIFIERS="${AQ_NO_MODIFIERS:-1}" \
        HYPRLAND_NO_SD_NOTIFY=1 \
        MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-kgsl}" \
        GALLIUM_DRIVER="${GALLIUM_DRIVER:-zink}" \
        TU_DEBUG="${TU_DEBUG:-noconform}" \
        "${COMPOSITOR}"
