#!/usr/bin/env bash
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: uninstall-system.sh must be run as root." >&2
  exit 1
fi

PURGE=0
for arg in "$@"; do
  case "${arg}" in
    --purge) PURGE=1 ;;
    *)
      echo "Usage: $0 [--purge]" >&2
      exit 1
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# 1. Remove PAM hooks from sudo/polkit-1 cleanly first.
if [[ ! -f "${SCRIPT_DIR}/pam-remove.sh" ]]; then
  echo "ERROR: Missing rollback script: ${SCRIPT_DIR}/pam-remove.sh" >&2
  exit 1
fi
bash "${SCRIPT_DIR}/pam-remove.sh"

# 2. Stop and disable systemd service.
if systemctl list-unit-files omarchy-faced.service >/dev/null 2>&1; then
  systemctl disable --now omarchy-faced.service || true
fi

# 3. Remove installed unit, polkit policy, binaries, PAM module, PAM configs, and models.
rm -f /etc/systemd/system/omarchy-faced.service
systemctl daemon-reload || true

rm -f /usr/share/polkit-1/actions/io.github.damiaojr.omarchy-face.policy
rm -f /usr/bin/omarchy-faced
rm -f /usr/bin/omarchy-face-ctl
rm -f /usr/bin/omarchy-face-pam-test
rm -f /usr/lib/security/pam_omarchy_face.so
rm -f /etc/pam.d/omarchy-lock-face
rm -f /etc/pam.d/omarchy-face-test
rm -rf /usr/share/omarchy-face

if [[ "${PURGE}" -eq 1 ]]; then
  rm -rf /var/lib/omarchy-face
  echo "Purged /var/lib/omarchy-face."
else
  echo "Preserved /var/lib/omarchy-face (re-run with --purge to delete enrolled templates and config)."
fi

echo "Uninstall complete."
