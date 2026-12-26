#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LIB_PATH="$SCRIPT_DIR/libopenmw_dlss_fsr.so"

if [[ ! -f "$LIB_PATH" ]]; then
    echo "Error: $LIB_PATH not found. Run build_linux.sh first." >&2
    exit 1
fi

export LD_PRELOAD="${LIB_PATH}${LD_PRELOAD:+:$LD_PRELOAD}"
exec openmw "$@"
