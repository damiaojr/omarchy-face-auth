#!/usr/bin/env bash
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: install-system.sh must be run as root." >&2
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build"
MODELS_SRC="${REPO_ROOT}/models"
SHA256_FILE="${REPO_ROOT}/packaging/models/models.sha256"

# Verify required build artifacts exist before modifying system paths.
for bin in omarchy-faced omarchy-face-ctl omarchy-face-pam-test; do
  if [[ ! -x "${BUILD_DIR}/${bin}" ]]; then
    echo "ERROR: Missing built binary: ${BUILD_DIR}/${bin}" >&2
    echo "Run: cmake -B build && cmake --build build -j" >&2
    exit 1
  fi
done

if [[ ! -f "${BUILD_DIR}/pam_omarchy_face.so" ]]; then
  echo "ERROR: Missing PAM module: ${BUILD_DIR}/pam_omarchy_face.so" >&2
  exit 1
fi

# Verify pinned ONNX model checksums before installation.
if [[ ! -d "${MODELS_SRC}" ]]; then
  echo "ERROR: Models directory not found: ${MODELS_SRC}" >&2
  echo "Run: packaging/models/download-models.sh" >&2
  exit 1
fi
(cd "${MODELS_SRC}" && sha256sum -c "${SHA256_FILE}")

echo "Installing binaries to /usr/bin/..."
install -Dm0755 "${BUILD_DIR}/omarchy-faced" /usr/bin/omarchy-faced
install -Dm0755 "${BUILD_DIR}/omarchy-face-ctl" /usr/bin/omarchy-face-ctl
install -Dm0755 "${BUILD_DIR}/omarchy-face-pam-test" /usr/bin/omarchy-face-pam-test

echo "Installing PAM module to /usr/lib/security/pam_omarchy_face.so..."
install -Dm0755 "${BUILD_DIR}/pam_omarchy_face.so" /usr/lib/security/pam_omarchy_face.so

echo "Installing pinned ONNX models to /usr/share/omarchy-face/models/..."
install -d -m0755 /usr/share/omarchy-face/models
install -Dm0644 "${MODELS_SRC}/face_detection_yunet_2023mar.onnx" \
  /usr/share/omarchy-face/models/face_detection_yunet_2023mar.onnx
install -Dm0644 "${MODELS_SRC}/face_recognition_sface_2021dec.onnx" \
  /usr/share/omarchy-face/models/face_recognition_sface_2021dec.onnx
(cd /usr/share/omarchy-face/models && sha256sum -c "${SHA256_FILE}")

echo "Installing systemd unit, polkit policy, and isolated PAM configs..."
install -Dm0644 "${REPO_ROOT}/packaging/systemd/omarchy-faced.service" \
  /etc/systemd/system/omarchy-faced.service
install -Dm0644 "${REPO_ROOT}/packaging/polkit/io.github.damiaojr.omarchy-face.policy" \
  /usr/share/polkit-1/actions/io.github.damiaojr.omarchy-face.policy
install -Dm0644 "${REPO_ROOT}/packaging/pam.d/omarchy-lock-face" \
  /etc/pam.d/omarchy-lock-face
install -Dm0644 "${REPO_ROOT}/packaging/pam.d/omarchy-face-test" \
  /etc/pam.d/omarchy-face-test

echo "Reloading systemd and enabling/restarting omarchy-faced.service..."
systemctl daemon-reload
systemctl enable omarchy-faced.service
systemctl restart omarchy-faced.service

echo ""
echo "Installation complete! (Note: /etc/pam.d/sudo and /etc/pam.d/polkit-1 were NOT modified.)"
echo "Verify isolated PAM first with:"
echo "  omarchy-face-pam-test omarchy-face-test \"\$USER\""
echo "Then enable sudo/polkit-1 PAM integration via:"
echo "  ${SCRIPT_DIR}/pam-apply.sh"
