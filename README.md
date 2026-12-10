# omarchy-face-auth

Native Windows Hello–style **active 850 nm infrared (IR) face authentication** for Linux on Microsoft Surface devices running [Omarchy](https://omarchy.org) (Arch Linux + Hyprland + Quickshell).

Built around direct Linux V4L2/Media Controller ioctls, alternating IR strobe subtraction (`lit − dark`), CPU-only ONNX Runtime inference (~380 ms end-to-end unlock on Kaby Lake), a pure-C zero-dependency PAM module, a wake-aware cloned Omarchy lock screen, and an Omarchy status bar plugin with English and Brazilian Portuguese (`pt-BR`) translations.

## Highlights

- **Active 850 nm IR `lit − dark` subtraction:** Pairs consecutive strobed and unstrobed frames from the OV7251 sensor (`V4L2_PIX_FMT_IPU3_Y10` / `ip3y`) to cancel ambient visible light and reject phone/tablet screens and static photos.
- **Fast native C++20 daemon (`omarchy-faced`):** Direct kernel ioctls (`MEDIA_IOC_G_TOPOLOGY`, `MEDIA_IOC_SETUP_LINK`, `VIDIOC_SUBDEV_S_FMT`, `VIDIOC_S_FMT`, MMAP ring buffer) + `onnxruntime-cpu` (YuNet + 5-point Umeyama alignment + SFace 128-D embeddings). Zero `v4l2loopback`, zero OpenCV, and zero Python runtime in the authentication path.
- **~380 ms CPU verification:** Empirically measured end-to-end active-IR match on Surface Laptop 1 (Intel Kaby Lake) across 2 consecutive confirmed `(lit, dark)` pairs.
- **Pure-C PAM module (`pam_omarchy_face.so`):** Links **only** `libpam` + `libc` (no C++ standard library, no ONNX Runtime inside PAM callers). Enforces mutual `SO_PEERCRED`, non-blocking 250 ms connect timeout, and `pam_faillock`-safe password fallback.
- **Cloned Omarchy lock screen (`<user>.lock`):** Windows 11 Hello–style parallel IR face unlock alongside password entry—quiet on `Super+L` (press `Enter` on an empty box to scan immediately), automatic single scan on wake/lid-open/suspend-resume, retry button only on failure/timeout, and instant abort on typing or blanking.
- **Omarchy bar plugin (`anansi.face-auth`):** Live daemon/template/lid status indicator, quick toggle, template management, and enrollment workflow (`en` + `pt-BR` i18n).

## Architecture

```mermaid
flowchart LR
    DKMS["surface-ir-ov7251 DKMS<br/>(OV7251 850nm Strobe Driver)"]
    V4L2["V4L2 / Media Controller<br/>ip3y 10-bit RAW (lit / dark)"]
    DAEMON["omarchy-faced (C++20)<br/>AE + Anti-Spoof + YuNet/SFace<br/>(onnxruntime-cpu)"]
    SOCK["AF_UNIX Socket<br/>/run/omarchy-face/faced.sock<br/>(Mutual SO_PEERCRED)"]
    PAM["pam_omarchy_face.so (Pure C11)<br/>sudo / polkit-1 / omarchy-lock-face"]
    LOCK["Cloned Lock Screen<br/>(&lt;user&gt;.lock)"]
    PLUGIN["Omarchy Bar Plugin<br/>(anansi.face-auth)"]
    CTL["omarchy-face-ctl CLI"]

    DKMS --> V4L2 --> DAEMON --> SOCK
    SOCK --> PAM
    SOCK --> CTL
    PAM --> LOCK
    CTL --> PLUGIN
```

## Hardware & Software Prerequisites

### Hardware / Kernel Driver
- Intel IPU3 + OV7251 active-IR camera with strobe output enable (`V4L2_CID_FLASH_STROBE_OE` / `0x009c090e`) — tested on **Microsoft Surface Laptop 1** (`linux-surface` kernel).
- Install the companion DKMS strobe driver first: **[damiaojr/surface-ir-ov7251](https://github.com/damiaojr/surface-ir-ov7251)**.

### Arch Linux / Omarchy Packages
```bash
sudo pacman -S --needed base-devel cmake gcc pkgconf onnxruntime-cpu v4l-utils jq curl python
# Optional (only needed to run the JS unit tests for the bar plugin & lock clone):
sudo pacman -S --needed nodejs
```

## Build & Automated Tests

```bash
# 1. Download and SHA-256 verify pinned YuNet & SFace ONNX models
./packaging/models/download-models.sh

# 2. Configure & build C++20 daemon, CLI, pure-C PAM module, and test suites (-Wall -Wextra -Werror)
cmake -B build
cmake --build build -j

# 3. Run all C/C++ unit tests (7/7 suites)
ctest --test-dir build --output-on-failure

# 4. Run bar plugin & lock clone JS unit tests
node plugin/tests/test_sanitize.mjs
node lock-clone/tests/test_face_auth_model.mjs

# 5. Validate Omarchy bar plugin manifest & QML (optional on Omarchy desktop)
omarchy plugin validate plugin
```

## Installation

All steps below are run from the repository root and follow a zero-lockout rollout order (test PAM in isolation **before** enabling `sudo`/`polkit-1`).

### 1. Download Pinned ONNX Models
```bash
./packaging/models/download-models.sh
```
Downloads `face_detection_yunet_2023mar.onnx` and `face_recognition_sface_2021dec.onnx` from `opencv/opencv_zoo` over HTTPS (TLS 1.2+) with atomic staging and strict verification against [`packaging/models/models.sha256`](packaging/models/models.sha256).

### 2. Install System Daemon, CLI, PAM Module & Hardened Systemd Unit
```bash
sudo ./packaging/scripts/install-system.sh
```
Installs:
- `/usr/bin/omarchy-faced`, `/usr/bin/omarchy-face-ctl`, `/usr/bin/omarchy-face-pam-test`
- `/usr/lib/security/pam_omarchy_face.so`
- `/usr/share/omarchy-face/models/*.onnx` (re-verified with `sha256sum -c`)
- `/etc/systemd/system/omarchy-faced.service` (enabled & restarted)
- `/usr/share/polkit-1/actions/io.github.damiaojr.omarchy-face.policy`
- `/etc/pam.d/omarchy-lock-face` and `/etc/pam.d/omarchy-face-test`

> **Note:** `install-system.sh` deliberately does **not** touch `/etc/pam.d/sudo` or `/etc/pam.d/polkit-1`.

### 3. Enroll Your Face & Verify Isolated PAM (Zero-Lockout Check)
```bash
# Check daemon, models, strobe driver, and lid state
omarchy-face-ctl status

# Enroll 3 active-IR samples (look naturally at the screen)
sudo omarchy-face-ctl enroll --user "$USER" --label front --samples 3

# Test real PAM authentication against the isolated test service
omarchy-face-pam-test omarchy-face-test "$USER"

# Confirm pam_faillock counter was not tripped
faillock --user "$USER"
```

### 4. Enable `sudo` and `polkit-1` Face Unlock
Keep a backup root shell (`sudo -i`) open in another terminal while testing PAM changes.
```bash
sudo ./packaging/scripts/pam-apply.sh
```
This idempotently inserts a marked `# BEGIN omarchy-face-auth` … `# END omarchy-face-auth` block (clamshell lid gate + `auth sufficient pam_omarchy_face.so`) at the top of `/etc/pam.d/sudo` and `/etc/pam.d/polkit-1`, saving one-time originals in `/var/lib/omarchy-face/pam-backups/`. It **never** modifies `/etc/pam.d/system-auth`.

### 5. Install Omarchy Bar Plugin (`anansi.face-auth`)
```bash
./plugin/install-plugin.sh
omarchy bar put anansi.face-auth --section right
```

### 6. Install Cloned Omarchy Lock Screen (`<user>.lock` / `anansi.lock`)
```bash
./lock-clone/install-lock-clone.sh
```
Clones the stock Omarchy lock plugin into `~/.config/omarchy/plugins/<user>.lock` (e.g. `anansi.lock`), validates it before swapping, and enables it.

> **Updating an already-loaded clone:** Because `<user>.lock` (`anansi.lock`) runs with `keepLoaded: true`, run `omarchy-restart-shell` after re-running `./lock-clone/install-lock-clone.sh` so the running `omarchy-shell` loads the updated QML/JS immediately.

**Lock screen behavior (Windows 11 Hello–style):**
- **Lid open & wake from blank / suspend resume:**
  - Opening the lid (even briefly on AC power before the 5 s blank timer fires, via `omarchy-system-lid-open` → `omarchy-shell lock wake`) or waking from screen blank immediately starts one bounded active-IR face scan via `/etc/pam.d/omarchy-lock-face`.
  - Resuming from suspend waits a **500 ms** settle delay (`RESUME_SETTLE_MS`) for IPU3/OV7251 to resume, then starts one bounded scan.
  - Transient `lid_closed: true` during lid-close sleep locking does not disable lock face auth; closed-lid scans are gated per-attempt by `/usr/bin/omarchy-hw-laptop-closed` in `/etc/pam.d/omarchy-lock-face` and by `omarchy-faced`.
- **Manual lock (`Super+L`):**
  - Stays quiet with no face button shown so locking does not immediately bounce back into the desktop while you are still facing the laptop.
  - To unlock immediately with your face before the 5 s blank timer fires, press **`Enter`** on the empty password box.
- **UI feedback & priority:**
  - **Hidden by default** on fresh manual lock / idle.
  - **Non-clickable status pill** (`"Looking for you…"` / `"Procurando você…"`) while scanning or settling after suspend resume.
  - **Immediate unlock** straight to the desktop on match.
  - **Clickable retry button** (`"Couldn’t recognize you — Try again"`, `"Face scan timed out — Try again"`, `"Face unlock unavailable — Try again"`) appears **only** if a scan fails, times out, or is unavailable (with a 4 s auto-clearing cooldown; never loops continuously).
  - **Password always wins:** Typing a password immediately aborts any active scan and hides the pill; `idleBlankTimer` is never blocked by face scanning, and blanking or suspending aborts the IR emitter immediately.

## Security Model & Anti-Spoofing

1. **Active 850 nm IR `lit − dark` subtraction:** Emissive screens (phones, tablets, laptops) radiate nearly identically in strobed and unstrobed frames, collapsing `lit / dark` toward `~1.0` and cancelling out in `lit − dark`.
2. **Four Face-ROI Anti-Spoof Gates:**
   - Active-IR reflectance ratio: `face_lit_mean / max(face_dark_mean, 1.0) >= 1.8`
   - Active-IR signal floor: `face_diff_mean >= 30.0 DN`
   - Specular highlight clipping guard: `< 25%` of face ROI pixels `>= 1020 DN`
   - Minimum face width: `>= 44 px` (calibrated for the SL1 wide-angle 640×480 lens)
3. **2-Frame Confirmation:** `VERIFY` requires matching an enrolled SFace template (`cosine >= threshold`, default `0.48`) across **2 consecutive valid `(lit, dark)` pairs**; any failed anti-spoof check or mismatch resets the streak.
4. **Privilege & IPC Isolation:**
   - Mutual `SO_PEERCRED`: `omarchy-faced` enforces `peer_uid == 0` for mutating commands (`ENROLL`, `DELETE`, `CLEAR`, `SET_ENABLED`) and `peer_uid == 0 || peer_uid == target_uid` for `STATUS`/`LIST`/`VERIFY`/`DIAGNOSE`. `pam_omarchy_face.so` verifies the daemon's `SO_PEERCRED` (`uid == 0` on the default socket) before trusting any reply.
   - `pam_omarchy_face.so` is pure C11 linked only to `libpam` and `libc`, with a strict RFC 8259 parser rejecting duplicate keys, deep nesting (`> 32`), embedded NUL bytes, trailing data, and responses `> 16 KiB`.
   - `omarchy-faced.service` runs with `ProtectSystem=strict`, `ProtectHome=yes`, `PrivateTmp=yes`, `NoNewPrivileges=yes`, empty `CapabilityBoundingSet=`, `RestrictAddressFamilies=AF_UNIX`, and `DevicePolicy=closed` allowing only `char-media` and `char-video4linux`.
   - Template storage uses strict username/ID/label validation, `0700` directories, `0600` files, and atomic `O_EXCL|O_NOFOLLOW` + `fsync` + `rename` writes.
5. **RAII Hardware Safety:** Capture teardown always stops streaming, sets `V4L2_CID_FLASH_STROBE_OE = 0`, restores `exposure = 504` and `analogue_gain = 16`, and disables the `ov7251 -> ipu3-csi2` media link on completion, error, timeout, `POLLHUP` client disconnect, or `SIGINT`/`SIGTERM`.
6. **Threat Model Honesty:** This system uses a **single 2D 850 nm active-IR camera** (not structured-light 3D depth). It strongly defeats casual digital spoofs (phone/tablet screens, printed RGB photos, dark/ambient lighting tricks), but does not provide 3D depth-map liveness against a high-fidelity physical IR-reflective 3D mask or an identical twin. Keep a strong account password and full-disk encryption as your primary security boundary.

## CLI Reference & Configuration

### `omarchy-face-ctl`
```text
Usage: omarchy-face-ctl [--socket <path>] <command> [options]

Commands:
  ping [--json]
  status [--user <u>] [--json]
  list [--user <u>] [--json]
  verify [--user <u>] [--json]
  diagnose [--user <u>] [--json]
  enroll [--user <u>] [--label <l>] [--samples <n>] [--json]
  delete <id> [--user <u>] [--json]
  clear [--user <u>] [--json]
  set-enabled <true|false> [--json]

Exit codes:
  0  Success / face matched
  1  Rejected / error
  2  Unavailable / disabled / lid closed / daemon unreachable
```

### Configuration (`/var/lib/omarchy-face/config.json`)
Created automatically with defaults on first write:
```json
{
  "enabled": true,
  "threshold": 0.48,
  "verify_timeout_ms": 3000,
  "cooldown_ms": 1500,
  "initial_exposure": 450
}
```
- `enabled`: Global enable/disable toggle (`set-enabled`).
- `threshold`: SFace cosine similarity threshold in `(0.0, 1.0)` (default `0.48`; typical real matches score `0.64–0.87`).
- `verify_timeout_ms`: Hard wall-clock deadline per `VERIFY` call (`500..30000`, default `3000`).
- `cooldown_ms`: Cooldown after a failed verification (`0..60000`, default `1500`).
- `initial_exposure`: Starting OV7251 exposure (`60..600`, default `450`, auto-calibrated toward `450..700 DN` lit p95).

## Rollback & Uninstall

Every layer can be reverted independently and idempotently:

```bash
# Revert /etc/pam.d/sudo and /etc/pam.d/polkit-1 only (restores clean PAM stacks)
sudo ./packaging/scripts/pam-remove.sh

# Revert cloned lock screen and restore built-in omarchy.lock
./lock-clone/uninstall-lock-clone.sh

# Remove Omarchy bar plugin
./plugin/uninstall-plugin.sh

# Full system uninstall (runs pam-remove.sh, stops service, removes binaries/models/unit)
sudo ./packaging/scripts/uninstall-system.sh
# Add --purge to also delete /var/lib/omarchy-face (enrolled templates & config):
sudo ./packaging/scripts/uninstall-system.sh --purge
```

## Repository Layout

```text
omarchy-face-auth/
├── CMakeLists.txt
├── LICENSE
├── README.md
├── src/
│   ├── core/          # C++20 library: json, ip3y, lid, camera, vision, store, protocol
│   ├── daemon/        # omarchy-faced (fixed worker pool, SO_PEERCRED, RAII capture)
│   ├── cli/           # omarchy-face-ctl
│   └── pam/           # Pure C11 pam_omarchy_face.c (links only libpam + libc)
├── tests/             # CTest suites (test_json/ip3y/lid/vision/store/daemon/pam) + pam_harness
├── packaging/
│   ├── models/        # download-models.sh + pinned models.sha256
│   ├── systemd/       # Hardened omarchy-faced.service
│   ├── polkit/        # io.github.damiaojr.omarchy-face.policy
│   ├── pam.d/         # omarchy-lock-face + omarchy-face-test
│   └── scripts/       # install-system.sh, pam-apply.sh, pam-remove.sh, uninstall-system.sh
├── lock-clone/        # Cloned Omarchy lock screen patcher, FaceAuthModel, i18n, tests
└── plugin/            # Omarchy bar plugin (anansi.face-auth), i18n (en/pt-BR), tests
```

## Troubleshooting

- **`strobe_unavailable` in `omarchy-face-ctl status`:** Confirm the `surface-ir-ov7251` DKMS module is built and loaded for your running kernel (`dkms status`, `v4l2-ctl --list-devices`).
- **Low match rate or lighting issues:** Run `omarchy-face-ctl diagnose --json` while seated naturally in front of the laptop. Inspect `pairs_emitted`, `final_exposure`, `lit_p95`, `lit_dark_ratio`, `linear_max_score`, and `antispoof`. Re-enrolling an additional template (`--label glasses` or `--label dim-room`) can improve consistency across lighting/eyewear.
- **Check daemon logs:** `journalctl -u omarchy-faced.service -n 50 --no-pager`.
- **Verify `pam_omarchy_face.so` linkage:** `ldd /usr/lib/security/pam_omarchy_face.so` should list only `libpam`, `libc`, and `libpam`'s transitive `libaudit`/`libcap-ng` (no `libstdc++` or `libonnxruntime`).

## License & Third-Party Models

This project is licensed under the **MIT License** — see [`LICENSE`](LICENSE).

The neural network weights (`face_detection_yunet_2023mar.onnx` and `face_recognition_sface_2021dec.onnx`) are **not** redistributed in this repository. They are downloaded directly from [`opencv/opencv_zoo`](https://github.com/opencv/opencv_zoo) by [`packaging/models/download-models.sh`](packaging/models/download-models.sh) and remain subject to their respective upstream licenses (MIT for YuNet, Apache-2.0 for SFace).
