#!/usr/bin/env bash
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: pam-apply.sh must be run as root." >&2
  exit 1
fi

PAM_MODULE="/usr/lib/security/pam_omarchy_face.so"
BACKUP_DIR="/var/lib/omarchy-face/pam-backups"
BEGIN_MARK="# BEGIN omarchy-face-auth"
END_MARK="# END omarchy-face-auth"

if [[ ! -f "${PAM_MODULE}" ]]; then
  echo "ERROR: ${PAM_MODULE} is not installed. Run install-system.sh first." >&2
  exit 1
fi

TMP_FILES=()
cleanup() {
  if (( ${#TMP_FILES[@]} > 0 )); then
    rm -f "${TMP_FILES[@]}"
  fi
}
trap cleanup EXIT INT TERM

install -d -m0700 /var/lib/omarchy-face
install -d -m0700 "${BACKUP_DIR}"

apply_pam_block() {
  local target="$1"
  local name="$2"

  if [[ ! -f "${target}" ]]; then
    echo "ERROR: Target PAM file does not exist: ${target}" >&2
    return 1
  fi

  if grep -Fqx "${BEGIN_MARK}" "${target}"; then
    echo "OK (already applied): ${target}"
    return 0
  fi

  # One-time original backup before our first modification.
  if [[ ! -f "${BACKUP_DIR}/${name}.orig" && ! -f "${BACKUP_DIR}/${name}.created" ]]; then
    install -m0600 "${target}" "${BACKUP_DIR}/${name}.orig"
  fi

  local tmp
  tmp="$(mktemp "${target}.omarchy-face.XXXXXX")"
  TMP_FILES+=("${tmp}")

  local first_line
  first_line="$(head -n 1 "${target}" || true)"

  {
    if [[ "${first_line}" == "#%PAM-1.0"* ]]; then
      printf '%s\n' "${first_line}"
    else
      printf '#%%PAM-1.0\n'
    fi
    printf '%s\n' "${BEGIN_MARK}"
    printf 'auth      [success=1 default=ignore] pam_exec.so quiet /usr/bin/omarchy-hw-laptop-closed\n'
    printf 'auth      sufficient                 pam_omarchy_face.so\n'
    printf '%s\n' "${END_MARK}"
    if [[ "${first_line}" == "#%PAM-1.0"* ]]; then
      tail -n +2 "${target}"
    else
      cat "${target}"
    fi
  } > "${tmp}"

  chown 0:0 "${tmp}"
  chmod 0644 "${tmp}"
  mv -f "${tmp}" "${target}"
  echo "Applied omarchy-face-auth PAM block to ${target}"
}

# 1. /etc/pam.d/sudo (never modifies /etc/pam.d/system-auth)
apply_pam_block /etc/pam.d/sudo sudo

# 2. /etc/pam.d/polkit-1
if [[ ! -f /etc/pam.d/polkit-1 ]]; then
  tmp_pk="$(mktemp /etc/pam.d/polkit-1.omarchy-face.XXXXXX)"
  TMP_FILES+=("${tmp_pk}")
  if [[ -f /usr/lib/pam.d/polkit-1 ]]; then
    cp /usr/lib/pam.d/polkit-1 "${tmp_pk}"
  else
    cat > "${tmp_pk}" <<'EOF'
#%PAM-1.0

auth       include      system-auth
account    include      system-auth
password   include      system-auth
session    include      system-auth
EOF
  fi
  chown 0:0 "${tmp_pk}"
  chmod 0644 "${tmp_pk}"
  mv -f "${tmp_pk}" /etc/pam.d/polkit-1
  : > "${BACKUP_DIR}/polkit-1.created"
  chmod 0600 "${BACKUP_DIR}/polkit-1.created"
fi

apply_pam_block /etc/pam.d/polkit-1 polkit-1
echo "PAM integration applied cleanly."
