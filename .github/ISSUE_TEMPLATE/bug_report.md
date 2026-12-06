---
name: Bug report
about: Report a build failure, kernel oops, black screen, or compositor issue
title: "[Bug]: "
labels: bug
assignees: ''
---

## Environment
- **Distribution:** (e.g., Ubuntu 24.04 / Fedora 44 / Debian 13 / Arch)
- **Kernel version (`uname -r`):**
- **Driver version (`cat /sys/module/usbdisp_drm/version`):**
- **Desktop / Compositor:** (e.g., GNOME Wayland, KDE Plasma, Hyprland, X11, tty/fbcon)
- **Host GPU driver:** (e.g., `i915`, `amdgpu`, `nvidia`, none)

## Hardware Info
Output of `lsusb | grep -E '345f|534d'`:
```text
```

Output of `cat /sys/bus/usb/drivers/msdisp_usb/*/hal_dev` (if bound):
```text
```

## Description of the Problem
What happens, and what did you expect to happen?

## Kernel Logs (`dmesg` / `journalctl -k`)
```text
```
