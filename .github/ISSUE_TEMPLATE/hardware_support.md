---
name: New device / adapter support
about: Request or document support for a new MacroSilicon USB monitor or dongle
title: "[Device]: "
labels: enhancement
assignees: ''
---

## Device Details
- **Product type / model:** (e.g., dual-screen laptop extender, 7" USB LCD, USB-to-VGA/HDMI dongle)
- **Physical video output:** (HDMI / VGA / internal panel / CVBS)
- **USB speed (`lsusb -t`):** (480M High-Speed or 5000M SuperSpeed)

## Diagnostic Output
Output of `lsusb -v -d 345f:` (or `534d:`):
```text
```

Output of `dmesg | grep -iE 'usb|msdisp|chip id'`:
```text
```
