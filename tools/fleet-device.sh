#!/usr/bin/env bash
# An aember device for a fleet server, in QEMU: builds the OS with the board
# `fleet` (aember's services, aember-auth and the fleet agent, no apps) and
# boots it. Claim it on the server's page and install its containers there.
# Any terminal with Docker: it builds in aember's dev image.
#
#   tools/fleet-device.sh [--overlay DIR] [--headless] [--again]
#
#   --overlay DIR  the server's address, CA and key (resources/boards/README.md).
#                  Default: what aember-fleet's `tools/dev-server.sh up` wrote,
#                  ../aember-fleet/build/dev-server/overlay
#   --headless     the console in this terminal, no window
#   --again        boot the last device again with its data (still claimed,
#                  its containers installed) instead of building a new one
#
# The image is the packed one, build/package/x64-poky-linux/Release: the next
# `aember app pack` or `aember qemu build` replaces it.
set -euo pipefail

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
overlay="$repo/../aember-fleet/build/dev-server/overlay"
mode=--foreground
again=''
while [ $# -gt 0 ]; do
  case "$1" in
    --overlay) overlay="${2:?--overlay DIR}"; shift ;;
    --headless) mode=--headless ;;
    --again) again=1 ;;
    -h | --help) sed -n '2,18p' "$0"; exit 0 ;;
    *) echo "unknown option $1 (see --help)" >&2; exit 2 ;;
  esac
  shift
done

# Every pack writes qemu.json, booting doesn't: is the packed image still ours?
packed() { stat -c %Y "$repo/build/package/x64-poky-linux/Release/qemu.json"; }
stamp="$repo/build/fleet-device/packed"
if [ -n "$again" ]; then
  [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$(packed)" ] || {
    echo "the packed image is no fleet device: run it without --again" >&2
    exit 1
  }
else
  for f in auth/auth.json auth/ca.pem fleet/fleet.json; do
    [ -f "$overlay/etc/aember/$f" ] || {
      echo "$overlay/etc/aember/$f is missing: start a server first" >&2
      echo "(aember-fleet: tools/dev-server.sh up) or give --overlay" >&2
      exit 1
    }
  done
  # Only this repository is mounted in the build container.
  copy="$repo/build/fleet-device/overlay"
  rm -rf "$copy"
  mkdir -p "$copy"
  cp -R "$overlay/." "$copy/"
  AEMBER_CI_DOCKER=1 AEMBER_BUILD_JOBS="${AEMBER_BUILD_JOBS:-8}" \
    "$repo/tools/ci/run.sh" aember qemu build --board fleet \
    --overlay build/fleet-device/overlay
  packed >"$stamp"
fi
echo "Booting the device. On the server's page: Claim, then install its containers."
AEMBER_RUN_TTY=1 exec "$repo/tools/ci/run.sh" aember app launch "$mode"
