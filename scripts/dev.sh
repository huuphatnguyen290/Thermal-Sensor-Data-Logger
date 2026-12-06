#!/usr/bin/env bash
# Run a command inside the ThermoLog host build container.
#
#   ./scripts/dev.sh cmake --preset debug
#   ./scripts/dev.sh ctest --preset unit
#
# The repository is mounted at /src; build trees live under /src/build so they
# persist between invocations (and are ignored by git).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${THERMOLOG_DEV_IMAGE:-thermolog-dev:latest}"

if ! docker image inspect "${IMAGE}" >/dev/null 2>&1; then
    docker build -t "${IMAGE}" -f "${REPO_ROOT}/docker/dev.Dockerfile" "${REPO_ROOT}/docker"
fi

TTY_FLAGS=()
if [ -t 0 ] && [ -t 1 ]; then
    TTY_FLAGS=(-it)
fi

# MSYS_NO_PATHCONV stops Git Bash on Windows from rewriting /src.
MSYS_NO_PATHCONV=1 exec docker run --rm "${TTY_FLAGS[@]}" \
    -v "${REPO_ROOT}:/src" \
    -w /src \
    "${IMAGE}" "$@"
