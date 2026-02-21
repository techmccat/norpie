#!/bin/bash
# This script can be used to patch a NOR dump
# before installing the BadWDSD modchip to a bricked console
set -euo pipefail

if (( $# != 2 )); then
  echo "Usage: $0 path/to/dump.bin path/to/qcfw/folder"
  exit 1
fi

DUMP_TO_PATCH="$1.wdsd-patched"
QCFW_PATH="$2"

cp -v "$1" "$DUMP_TO_PATCH"
echo "Will patch $DUMP_TO_PATCH"

FILES=("Stagex.bin" "Stagex_aux.bin" "CoreOS.bin" "CoreOS.bin")
OFFSETS=("0x31000" "0xF21000" "0x0C0000" "0x7C0000")

for idx in $(seq 0 3); do
  FPATH="$QCFW_PATH/${FILES[idx]}"
  OFF=${OFFSETS[idx]}
  OFF_DEC=$(($OFF))
  echo "Writing $FPATH at offset $OFF ($OFF_DEC)"
  dd ibs=1 obs=1 conv=notrunc status=progress seek=$OFF_DEC if="$FPATH" of="$DUMP_TO_PATCH"
done
