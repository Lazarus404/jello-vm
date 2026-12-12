#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${ROOT}/build"

for table in unicode_norm unicode_precis; do
  python3 "${ROOT}/vm/tools/gen_${table}.py" > "${BUILD_DIR}/${table}.h"
  cmp -s "${BUILD_DIR}/${table}.h" "${ROOT}/vm/std/${table}.h" || {
    echo "vm/std/${table}.h differs from vm/tools/gen_${table}.py's output; regenerate it" >&2
    exit 1
  }
done

"${ROOT}/build.sh"

(cd "${BUILD_DIR}" && ctest --output-on-failure "$@")
