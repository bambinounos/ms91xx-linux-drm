## Summary
Briefly describe the problem and what this PR changes.

## Kernel Compatibility & Safety Checklist
- [ ] Kernel version-specific API changes are guarded with `LINUX_VERSION_CODE` so older kernels continue to build.
- [ ] Module builds cleanly without new warnings (`make` in a space-free path or DKMS).
- [ ] User-space regression tests pass (`python3 tests/test_damage_bounds.py` and `python3 tests/test_multi_device_params.py`).

## Testing Performed
- **Distro & Kernel (`uname -r`):**
- **Hardware tested (`lsusb` VID:PID / chip ID):**
- **Compositor / Session (Wayland / X11 / fbcon):**
