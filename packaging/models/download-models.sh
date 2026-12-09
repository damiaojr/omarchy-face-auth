#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SHA256_FILE="${SCRIPT_DIR}/models.sha256"
DEST_DIR="${1:-${REPO_ROOT}/models}"

mkdir -p "${DEST_DIR}"

TMP_FILES=()
cleanup() {
  if (( ${#TMP_FILES[@]} > 0 )); then
    rm -f "${TMP_FILES[@]}"
  fi
}
trap cleanup EXIT INT TERM

declare -A MODEL_URLS=(
  ["face_detection_yunet_2023mar.onnx"]="https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx"
  ["face_recognition_sface_2021dec.onnx"]="https://github.com/opencv/opencv_zoo/raw/main/models/face_recognition_sface/face_recognition_sface_2021dec.onnx"
)

expected_sha256() {
  local filename="$1"
  awk -v f="${filename}" '$2 == f { print $1 }' "${SHA256_FILE}"
}

download_and_verify() {
  local filename="$1"
  local url="${MODEL_URLS[${filename}]}"
  local expected
  expected="$(expected_sha256 "${filename}")"
  if [[ -z "${expected}" ]]; then
    echo "ERROR: No pinned SHA-256 entry found for ${filename} in ${SHA256_FILE}" >&2
    return 1
  fi

  local target="${DEST_DIR}/${filename}"
  if [[ -f "${target}" ]]; then
    local existing_hash
    existing_hash="$(sha256sum "${target}" | awk '{print $1}')"
    if [[ "${existing_hash}" == "${expected}" ]]; then
      echo "OK (cached): ${target} (${existing_hash})"
      return 0
    fi
    echo "WARNING: Existing ${target} has mismatched SHA-256 (${existing_hash}), re-downloading..." >&2
  fi

  local tmp
  tmp="$(mktemp "${DEST_DIR}/.${filename}.tmp.XXXXXX")"
  TMP_FILES+=("${tmp}")

  echo "Downloading ${filename} from ${url}..."
  curl -fL \
    --proto '=https' \
    --tlsv1.2 \
    --retry 3 \
    --retry-delay 2 \
    --connect-timeout 15 \
    --max-time 180 \
    --output "${tmp}" \
    "${url}"

  local actual
  actual="$(sha256sum "${tmp}" | awk '{print $1}')"
  local size
  size="$(stat -c '%s' "${tmp}")"

  if [[ "${actual}" != "${expected}" ]]; then
    echo "ERROR: SHA-256 mismatch for ${filename}!" >&2
    echo "  URL:      ${url}" >&2
    echo "  Size:     ${size} bytes" >&2
    echo "  Expected: ${expected}" >&2
    echo "  Actual:   ${actual}" >&2
    return 1
  fi

  chmod 0644 "${tmp}"
  mv -f "${tmp}" "${target}"
  echo "OK: ${target} (${size} bytes, sha256=${actual})"
}

for model in face_detection_yunet_2023mar.onnx face_recognition_sface_2021dec.onnx; do
  download_and_verify "${model}"
done

(cd "${DEST_DIR}" && sha256sum -c "${SHA256_FILE}")
