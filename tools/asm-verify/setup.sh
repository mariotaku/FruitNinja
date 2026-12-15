#!/usr/bin/env bash
# One-time bootstrap for the asm-verify Docker image.
#
# Builds tools/asm-verify/Dockerfile, which starts FROM
# ghcr.io/mariotaku/bada-sdk:1.1.0 (Samsung Sourcery G++ 4.4.1,
# arm-samsung-nucleuseabi-*, at /opt/codesourcery) and layers
# cmake/make/python3/rsync/git on top.
#
# Run from the project root (or anywhere -- script discovers its own dir):
#   bash tools/asm-verify/setup.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMAGE="${ASM_VERIFY_IMAGE:-fnverify-bada}"

if ! command -v docker > /dev/null; then
    echo "ERROR: docker not on PATH. Install Docker Desktop (or rancher-desktop)." >&2
    exit 1
fi

echo "Building $IMAGE from $SCRIPT_DIR/Dockerfile ..."
docker build -t "$IMAGE" "$SCRIPT_DIR"

echo
echo "Image ready. Test with:"
echo "  docker run --rm $IMAGE bash -c 'arm-samsung-nucleuseabi-g++ --version | head -1'"
echo
echo "Then drive verification via:"
echo "  bash tools/asm-verify/run.sh"
