#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PLUGIN_ID="${USER:-$(id -un)}.lock"
PLUGINS_DIR="${HOME}/.config/omarchy/plugins"
TARGET_DIR="${PLUGINS_DIR}/${PLUGIN_ID}"
STOCK_DIR="/usr/share/omarchy/shell/plugins/lock"

if [[ ! -d "${STOCK_DIR}" ]]; then
  echo "error: stock Omarchy lock plugin not found at ${STOCK_DIR}" >&2
  exit 1
fi

mkdir -p "${PLUGINS_DIR}"

WAS_ENABLED=0
if command -v omarchy-plugin-list >/dev/null 2>&1; then
  if omarchy-plugin-list --json 2>/dev/null | jq -e --arg id "${PLUGIN_ID}" 'any(.[]; .id == $id and .enabled == true)' >/dev/null 2>&1; then
    WAS_ENABLED=1
  fi
fi

MOVED_BACKUP=0
SWAPPED=0
BACKUP_DIR=""
STAGE_DIR="$(mktemp -d "${PLUGINS_DIR}/.${PLUGIN_ID}.stage.XXXXXX")"
chmod 755 "${STAGE_DIR}"

rollback() {
  local rc=$?
  if [[ -n "${STAGE_DIR:-}" && -d "${STAGE_DIR}" ]]; then
    rm -rf "${STAGE_DIR}"
  fi
  if (( rc != 0 )); then
    echo "Installation failed; rolling back." >&2
    local restored_clone=0
    if (( MOVED_BACKUP )) && [[ -n "${BACKUP_DIR:-}" && -d "${BACKUP_DIR}" ]]; then
      rm -rf "${TARGET_DIR}"
      mv "${BACKUP_DIR}" "${TARGET_DIR}"
      restored_clone=1
    elif (( SWAPPED )); then
      rm -rf "${TARGET_DIR}"
    fi
    omarchy-shell shell rescanPlugins >/dev/null 2>&1 || true
    if (( restored_clone )) && (( WAS_ENABLED )); then
      if ! omarchy plugin enable "${PLUGIN_ID}" >/dev/null 2>&1; then
        omarchy plugin enable omarchy.lock >/dev/null 2>&1 || true
      fi
    elif (( ! restored_clone )); then
      omarchy plugin enable omarchy.lock >/dev/null 2>&1 || true
    fi
  fi
  exit "$rc"
}
trap rollback EXIT

# Build patched clone inside STAGE_DIR first so the live lock screen is never broken.
cp -aL "${STOCK_DIR}/." "${STAGE_DIR}/"
jq \
  --arg id "${PLUGIN_ID}" \
  --arg name "My Lock Screen" \
  --arg sourceId "omarchy.lock" '
    .id = $id |
    .name = $name |
    .omarchy = ((if (.omarchy | type) == "object" then .omarchy else {} end) + { clonedFrom: $sourceId }) |
    del(.omarchy.clonePaths)
  ' "${STAGE_DIR}/manifest.json" > "${STAGE_DIR}/manifest.json.tmp"
mv "${STAGE_DIR}/manifest.json.tmp" "${STAGE_DIR}/manifest.json"

python3 "${SCRIPT_DIR}/apply-lock-patch.py" "${STAGE_DIR}"

# Validate BEFORE touching the active lock plugin!
omarchy plugin validate "${STAGE_DIR}"

# Back up any existing clone before swapping into place.
if [[ -e "${TARGET_DIR}" || -L "${TARGET_DIR}" ]]; then
  BACKUP_DIR="$(mktemp -d "${PLUGINS_DIR}/.${PLUGIN_ID}.backup.XXXXXX")"
  rm -rf "${BACKUP_DIR}"
  MOVED_BACKUP=1
  mv "${TARGET_DIR}" "${BACKUP_DIR}"
fi

mv "${STAGE_DIR}" "${TARGET_DIR}"
STAGE_DIR=""
SWAPPED=1

omarchy plugin validate "${TARGET_DIR}"

omarchy-shell shell rescanPlugins >/dev/null
discovered=0
for (( attempt = 0; attempt < 40; attempt++ )); do
  if omarchy-plugin-list --json | jq -e --arg id "${PLUGIN_ID}" 'any(.[]; .id == $id)' >/dev/null; then
    discovered=1
    break
  fi
  sleep 0.05
done
if (( ! discovered )); then
  echo "error: cloned lock plugin '${PLUGIN_ID}' was not discovered by omarchy-shell" >&2
  exit 1
fi

if (( WAS_ENABLED )); then
  locked_now="$(omarchy-shell lock isLocked 2>/dev/null || echo false)"
  if [[ "${locked_now}" != "true" ]]; then
    # keepLoaded: true services need a disable/enable cycle while unlocked to reload files.
    omarchy plugin disable "${PLUGIN_ID}" >/dev/null
    omarchy plugin enable "${PLUGIN_ID}" >/dev/null
  else
    echo "Notice: session is currently locked; reload ${PLUGIN_ID} after unlocking:" >&2
    echo "  omarchy plugin disable ${PLUGIN_ID} && omarchy plugin enable ${PLUGIN_ID}" >&2
  fi
else
  omarchy plugin enable "${PLUGIN_ID}" >/dev/null
fi

if [[ -n "${BACKUP_DIR:-}" && -d "${BACKUP_DIR}" ]]; then
  rm -rf "${BACKUP_DIR}"
  BACKUP_DIR=""
  MOVED_BACKUP=0
fi

echo "Installed, validated, and enabled ${PLUGIN_ID} at ${TARGET_DIR}"
