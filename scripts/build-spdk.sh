#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=../config/spdk-version.env
source "$repo_dir/config/spdk-version.env"
spdk_dir=${1:-"$repo_dir/.deps/spdk"}

if [[ $(uname -s) != Linux ]]; then
    echo "SPDK image integration requires Linux (Ubuntu is the initial target)." >&2
    exit 1
fi
if [[ $# -gt 1 || $spdk_dir == *[[:space:]]* ]]; then
    echo "Usage: bash scripts/build-spdk.sh [SPDK_DIRECTORY_WITHOUT_SPACES]" >&2
    exit 2
fi
for tool in git make cc c++ pkg-config python3 meson ninja nasm; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Missing build tool: $tool. Install Ubuntu prerequisites separately; see docs/development.md." >&2
        exit 1
    fi
done

if [[ ! -e $spdk_dir ]]; then
    mkdir -p -- "$(dirname -- "$spdk_dir")"
    git clone --branch "$SPDK_VERSION" --depth 1 -- "$SPDK_REPOSITORY" "$spdk_dir"
fi
if [[ ! -d $spdk_dir/.git ]] ||
   [[ $(git -C "$spdk_dir" rev-parse HEAD) != "$SPDK_COMMIT" ]]; then
    echo "Refusing unexpected SPDK checkout; required commit: $SPDK_COMMIT" >&2
    exit 1
fi
if [[ -n $(git -C "$spdk_dir" status --porcelain --untracked-files=no) ]]; then
    echo "Refusing tracked modifications in the SPDK checkout." >&2
    exit 1
fi
git -C "$spdk_dir" submodule update --init --recursive --depth 1
(
    cd -- "$spdk_dir"
    ./configure --disable-tests --disable-unit-tests --disable-examples --disable-apps \
        --without-vhost --without-virtio --without-rdma --without-fsdev \
        --without-aio-fsdev --without-isal-crypto --without-crypto --without-uring \
        --without-vfio-user --without-nvme-cuse --without-vmd
    make -j "${JOBS:-2}"
)
printf 'Pinned SPDK built. Next: make spdk SPDK_DIR=%q\n' "$(cd -- "$spdk_dir" && pwd)"
# Deliberately no install, package manager, setup.sh, hugepage or PCI binding step.
