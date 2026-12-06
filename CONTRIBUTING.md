# Contributing to `ms91xx-linux-drm`

Thank you for helping improve Linux support for MacroSilicon MS9132 / MS9133 /
MS9135 / MS912C USB displays! This repository is maintained by
**IMPORTADORA HELLBAM S.A.** together with open-source contributors.

## Key Guidelines for Pull Requests

1. **Preserve backward kernel compatibility (`LINUX_VERSION_CODE`):**
   * Whenever adapting to an upstream Linux kernel API change, guard the new
     code path with `#if KERNEL_VERSION(X, Y, Z) <= LINUX_VERSION_CODE` (or the
     relevant distro backport check) so older LTS kernels continue to build.
2. **Keep the build warning-clean:**
   * Note that Linux `kbuild` cannot build out-of-tree modules from a directory
     path containing spaces. Test in a space-free directory (`make`) or via DKMS
     (`sudo ./dkms-install.sh`).
3. **Run the user-space regression tests:**
   * Pure C logic tests live in `tests/` and require only a standard C compiler
     (no kernel headers or USB hardware needed):
     ```sh
     python3 tests/test_damage_bounds.py
     python3 tests/test_multi_device_params.py
     ```
   * When fixing bounds, protocol framing, or parameter parsing bugs, adding a
     focused regression test under `tests/` is strongly encouraged.
4. **Do not unload `usbdisp_drm` in place during testing:**
   * As noted in `README.md`, the upstream vendor teardown path in
     `usbdisp_drm` has a known `device_del` use-after-free on `rmmod`. Test new
     builds across a clean reboot when changing `usbdisp_drm`.
5. **Hardware & protocol debugging:**
   * Each bound USB video interface exposes `hal_dev`, `frame`, `buf`,
     `port_type`, `custom_mode`, `read_xdata`, and `write_xdata` under
     `/sys/bus/usb/drivers/msdisp_usb/<bus>-<port>:1.3/`. See
     [docs/MS912C-VGA.md](docs/MS912C-VGA.md) for live `xdata` register
     inspection examples.

## What to Include in a Bug Report or PR

* Distro and exact kernel version (`uname -r`)
* Desktop / compositor (e.g., GNOME Mutter Wayland, KDE KWin, Hyprland, X11, or `fbcon`)
* Host GPU driver (`i915`, `xe`, `amdgpu`, `nouveau`, `nvidia`, etc.)
* USB IDs (`lsusb | grep -E '345f|534d'`) and chip info (`cat /sys/bus/usb/drivers/msdisp_usb/*/hal_dev`)
* Relevant `dmesg` / `journalctl -k` lines

## License

By submitting a contribution to this repository, you agree that your
contribution is licensed under the **GNU General Public License v2.0 (GPL-2.0)**,
matching the license of the project (see [LICENSE](LICENSE)).
