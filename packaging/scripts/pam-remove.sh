#!/usr/bin/env bash
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: pam-remove.sh must be run as root." >&2
  exit 1
fi

BACKUP_DIR="/var/lib/omarchy-face/pam-backups"
BEGIN_MARK="# BEGIN omarchy-face-auth"
END_MARK="# END omarchy-face-auth"

TMP_FILES=()
cleanup() {
  if (( ${#TMP_FILES[@]} > 0 )); then
    rm -f "${TMP_FILES[@]}"
  fi
}
trap cleanup EXIT INT TERM

strip_pam_block() {
  local target="$1"
  local name="$2"

  if [[ ! -f "${target}" ]]; then
    return 0
  fi

  local begin_count end_count
  begin_count="$(grep -Fcx "${BEGIN_MARK}" "${target}" || true)"
  end_count="$(grep -Fcx "${END_MARK}" "${target}" || true)"

  if [[ "${begin_count}" -eq 0 && "${end_count}" -eq 0 ]]; then
    echo "OK (not present): ${target}"
    return 0
  fi

  if [[ "${begin_count}" -ne 1 || "${end_count}" -ne 1 ]]; then
    echo "ERROR: Malformed omarchy-face-auth markers in ${target} (BEGIN=${begin_count}, END=${end_count})." >&2
    echo "Refusing to modify ${target}; inspect or restore from ${BACKUP_DIR}/${name}.orig." >&2
    return 1
  fi

  local begin_line end_line
  begin_line="$(grep -Fnx "${BEGIN_MARK}" "${target}" | cut -d: -f1)"
  end_line="$(grep -Fnx "${END_MARK}" "${target}" | cut -d: -f1)"
  if (( begin_line >= end_line )); then
    echo "ERROR: Invalid marker order in ${target} (BEGIN line ${begin_line} >= END line ${end_line})." >&2
    echo "Refusing to modify ${target}; inspect or restore from ${BACKUP_DIR}/${name}.orig." >&2
    return 1
  fi

  local tmp
  tmp="$(mktemp "${target}.omarchy-face.XXXXXX")"
  TMP_FILES+=("${tmp}")

  awk -v b="${BEGIN_MARK}" -v e="${END_MARK}" '
    $0 == b { skip = 1; next }
    $0 == e { skip = 0; next }
    !skip { print }
  ' "${target}" > "${tmp}"

  if [[ ! -s "${tmp}" ]] || ! grep -Eq '^[[:space:]]*-?auth[[:space:]]' "${tmp}"; then
    echo "ERROR: Stripping markers from ${target} yielded an empty file or removed all auth rules." >&2
    echo "Refusing to modify ${target}; inspect or restore from ${BACKUP_DIR}/${name}.orig." >&2
    return 1
  fi

  chown 0:0 "${tmp}"
  chmod 0644 "${tmp}"
  mv -f "${tmp}" "${target}"
  echo "Removed omarchy-face-auth PAM block from ${target}"
}

strip_pam_block /etc/pam.d/sudo sudo
strip_pam_block /etc/pam.d/polkit-1 polkit-1

# If /etc/pam.d/polkit-1 was created by pam-apply.sh and now matches vendor default, remove it.
if [[ -f /etc/pam.d/polkit-1 && -f "${BACKUP_DIR}/polkit-1.created" ]]; then
  if [[ -f /usr/lib/pam.d/polkit-1 ]] && cmp -s /etc/pam.d/polkit-1 /usr/lib/pam.d/polkit-1; then
    rm -f /etc/pam.d/polkit-1 "${BACKUP_DIR}/polkit-1.created"
    echo "Removed generated /etc/pam.d/polkit-1 (restored vendor /usr/lib/pam.d/polkit-1 fallback)"
  fi
fi

echo "PAM rollback complete."
