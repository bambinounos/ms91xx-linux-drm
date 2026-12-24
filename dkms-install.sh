#!/bin/bash
set -e

if [ "$EUID" -ne 0 ]; then
    echo "Error: This script must be run as root or with sudo:"
    echo "  sudo ./dkms-install.sh"
    exit 1
fi

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERSION=$(grep -m1 '^PACKAGE_VERSION=' "$DIR/dkms.conf" | cut -d'"' -f2)
SRC_DIR="/usr/src/msdisp-$VERSION"
KVER="${1:-$(uname -r)}"

echo "=== Installing msdisp driver version $VERSION for kernel $KVER ==="

# 1. Clean up any obsolete/stale versions of msdisp in DKMS
for v in $(dkms status msdisp 2>/dev/null | sed -nE 's/^msdisp[,/] ?([^,: ]+).*/\1/p' | sort -u); do
    echo "Purging previous msdisp version $v from DKMS..."
    dkms remove "msdisp/$v" --all 2>/dev/null || true
    if [ "$v" != "$VERSION" ]; then
        rm -rf "/usr/src/msdisp-$v"
    fi
done

# 2. Remove any orphaned/manual .ko files in /lib/modules/$KVER that could shadow DKMS
if [ -d "/lib/modules/$KVER" ]; then
    while IFS= read -r -d '' stale_ko; do
        echo "Removing stale module file: $stale_ko"
        rm -f "$stale_ko"
    done < <(find "/lib/modules/$KVER" \( -name "usbdisp_drm.ko*" -o -name "usbdisp_usb.ko*" \) -print0 2>/dev/null)
fi

# 3. Sync source tree to /usr/src/msdisp-<version>
echo "Copying source tree to $SRC_DIR..."
mkdir -p "$SRC_DIR"
rsync -a --delete --exclude .git --exclude "*.o" --exclude "*.ko" --exclude "*.mod*" --exclude "*.cmd" --exclude ".*.cmd" --exclude "Module.symvers" --exclude "modules.order" "$DIR/" "$SRC_DIR/"

# 4. Add and install into DKMS
echo "Registering msdisp/$VERSION in DKMS..."
dkms add "msdisp/$VERSION"

echo "Building and signing msdisp/$VERSION for $KVER..."
dkms install "msdisp/$VERSION" -k "$KVER" --force
depmod -a "$KVER"

DISK_PATH=$(modinfo -k "$KVER" -n usbdisp_drm 2>/dev/null || echo "unknown")
DISK_VER=$(modinfo -k "$KVER" -F version usbdisp_drm 2>/dev/null || echo "unknown")
echo "Resolved on-disk module: $DISK_PATH (version: $DISK_VER)"

# 5. Rebuild initramfs so early boot (Dracut / initramfs-tools / hibernate resume)
# never loads a cached older usbdisp_drm.ko from /boot/initrd.img-$KVER
if command -v update-initramfs >/dev/null 2>&1; then
    echo "Updating initramfs for kernel $KVER (update-initramfs)..."
    update-initramfs -u -k "$KVER" || echo "Warning: update-initramfs returned non-zero, continuing..."
elif command -v dracut >/dev/null 2>&1; then
    echo "Updating initramfs for kernel $KVER (dracut)..."
    dracut -f --kver "$KVER" || echo "Warning: dracut returned non-zero, continuing..."
elif command -v mkinitcpio >/dev/null 2>&1; then
    echo "Updating initramfs (mkinitcpio)..."
    mkinitcpio -P || echo "Warning: mkinitcpio returned non-zero, continuing..."
fi

# 6. Load kernel modules if not yet loaded; if already active in RAM, do NOT
# unbind msdisp_plat or force modprobe -r (which kills active Wayland monitors
# and can trigger the vendor teardown use-after-free while pinned by DRM/fbdev).
if [ ! -d /sys/module/usbdisp_drm ]; then
    echo "Loading msdisp kernel modules..."
    modprobe usbdisp_drm 2>/dev/null || true
    modprobe usbdisp_usb 2>/dev/null || true
    LOADED_VER=$(cat /sys/module/usbdisp_drm/version 2>/dev/null || echo "not loaded")
    if [ "$LOADED_VER" = "$VERSION" ]; then
        echo "=== msdisp $VERSION successfully loaded into running kernel! ==="
    else
        echo "=== msdisp $VERSION installed for kernel $KVER (module will auto-load when the USB display is plugged in, or after reboot). ==="
    fi
else
    LOADED_VER=$(cat /sys/module/usbdisp_drm/version 2>/dev/null || echo "loaded")
    echo ""
    echo "================================================================================"
    echo "INSTALLED TO DISK & INITRAMFS — REBOOT WHEN CONVENIENT TO ACTIVATE NEW BUILD"
    echo "  Active in RAM right now  : usbdisp_drm v$LOADED_VER (kept running undisturbed)"
    echo "  Installed on disk/initrd : usbdisp_drm v$DISK_VER ($DISK_PATH)"
    echo "  Live unload is skipped to keep active displays alive and avoid vendor DRM"
    echo "  teardown UAF while pinned by Wayland/fbdev. Run 'sudo reboot' when ready."
    echo "--------------------------------------------------------------------------------"
    echo "INSTALADO EN DISCO E INITRAMFS — REINICIE CUANDO DESEE ACTIVAR LA NUEVA COMPILACIÓN"
    echo "  Activo en RAM ahora      : usbdisp_drm v$LOADED_VER (pantallas activas sin corte)"
    echo "  Instalado en disco/initrd: usbdisp_drm v$DISK_VER"
    echo "  Ejecute 'sudo reboot' cuando le sea cómodo para cargar el nuevo módulo."
    echo "================================================================================"
fi
