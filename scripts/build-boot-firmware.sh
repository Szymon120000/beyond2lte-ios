#!/usr/bin/env bash
# Rebuild an external, disposable beyond2lte firmware tree with the XNU app.
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${WORKSPACE:?Set WORKSPACE to the disposable prepared Mu-Silicium tree}"
# B2L_ENABLE_SD=1 adds the microSD driver and the 9820 board library to the
# firmware; B2L_ENABLE_SD=probe builds the read-only probe variant instead.
# B2L_ENABLE_SD_UHS=1 lets the driver switch a UHS-I card to 1.8 V and SDR104
# (fallback SDR50, then high speed); without it the card stays in high speed.
if [[ "${B2L_ENABLE_SD:-0}" != 0 ]]; then
  sd_options=()
  if [[ "$B2L_ENABLE_SD" == probe ]]; then sd_options+=(--probe-only); fi
  if [[ "${B2L_ENABLE_SD_UHS:-0}" == 1 ]]; then sd_options+=(--uhs); fi
  "${PYTHON_COMMAND:-python3}" "$repo_root/scripts/import-sd-firmware.py" \
    --mu "$WORKSPACE" ${sd_options[@]+"${sd_options[@]}"}
fi
"$repo_root/scripts/build-efi.sh"
loader="$WORKSPACE/Build/B2LXnu/RELEASE_CLANGPDB/AARCH64/XnuLoader.efi"
touch_options=()
if [[ "${B2L_ENABLE_TOUCH:-0}" == 1 ]]; then touch_options+=(--enable-touch); fi
"${PYTHON_COMMAND:-python3}" "$repo_root/scripts/prepare-boot-firmware.py" \
  --mu "$WORKSPACE" --loader "$loader" \
  --loader-guid 92742D9E-1A4F-42F8-9DC9-53895297B2F4 ${touch_options[@]+"${touch_options[@]}"}
export PACKAGES_PATH="$WORKSPACE/Platforms/Samsung:$WORKSPACE/Common/Mu:$WORKSPACE/Common/Mu_OEM_Sample:$WORKSPACE/Silicon/Samsung:$WORKSPACE/Silicon/Silicium${PACKAGES_PATH:+:$PACKAGES_PATH}"
# DSC build-time ACPI declarations remain external. Their firmware-volume
# inclusion is disabled by the XNU profile; XNU uses an Apple device tree.
export PACKAGES_PATH="$PACKAGES_PATH:$WORKSPACE/Silicium-ACPI:$WORKSPACE/Silicium-ACPI/Platforms/Samsung:$WORKSPACE/Silicium-ACPI/SoCs/Samsung"
export DSC_PATH=beyond2ltePkg/beyond2lte.dsc
exec "$repo_root/scripts/build-efi.sh" \
  -D FD_BASE=0xC9000000 -D FD_SIZE=0x400000 -D FD_BLOCKS=0x400 \
  -D ENABLE_SECUREBOOT=0 -D DEVICE_MODEL=0 "$@"
