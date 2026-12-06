# Security Policy

## Supported Versions

Security fixes (such as kernel memory safety, bounds checking, use-after-free
prevention, and privilege handling in DKMS helper scripts) are applied to the
latest release on the `master` branch.

| Version | Supported |
| --- | --- |
| Latest release (`master`) | :white_check_mark: |
| Older tags | :x: (upgrade via `sudo ./dkms-install.sh`) |

## Reporting a Vulnerability

Because this project builds kernel-space modules (`usbdisp_drm.ko` and
`usbdisp_usb.ko`), memory corruption, out-of-bounds access, or race conditions
triggered by malformed USB descriptors, EDID blocks, or DRM ioctls are treated
seriously.

* **Private disclosure:** If you discover an exploitable security vulnerability,
  please report it via [GitHub Private Vulnerability Reporting](https://github.com/bambinounos/ms91xx-linux-drm/security/advisories/new)
  or by emailing the maintainers (**IMPORTADORA HELLBAM S.A.**) at
  **news@hellbam.com** with reproduction steps and affected kernel versions.
* **Non-sensitive stability bugs:** Regular crashes, kernel oopses on resolution
  switches, or build failures can be opened directly as a standard GitHub Issue
  or Pull Request.

We aim to acknowledge reports within 5 business days and publish a patched
release promptly once verified.
