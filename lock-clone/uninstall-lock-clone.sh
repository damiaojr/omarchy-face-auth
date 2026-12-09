#!/usr/bin/env bash
set -euo pipefail

PLUGIN_ID="${USER:-$(id -un)}.lock"
TARGET_DIR="${HOME}/.config/omarchy/plugins/${PLUGIN_ID}"

if [[ -e "${TARGET_DIR}" || -L "${TARGET_DIR}" ]]; then
  if command -v omarchy >/dev/null 2>&1; then
    omarchy plugin remove "${PLUGIN_ID}" --yes >/dev/null 2>&1 || {
      omarchy plugin disable "${PLUGIN_ID}" >/dev/null 2>&1 || true
      rm -rf "${TARGET_DIR}"
      omarchy-shell shell rescanPlugins >/dev/null 2>&1 || true
    }
  else
    rm -rf "${TARGET_DIR}"
  fi
  echo "Removed ${PLUGIN_ID} and restored built-in omarchy.lock"
else
  echo "${PLUGIN_ID} is not installed at ${TARGET_DIR}"
fi

if command -v omarchy >/dev/null 2>&1; then
  omarchy plugin enable omarchy.lock >/dev/null 2>&1 || true
fi
