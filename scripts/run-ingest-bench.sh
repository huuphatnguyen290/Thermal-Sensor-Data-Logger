#!/usr/bin/env bash
# SQLite ingestion throughput and commit latency (host measurement).
#
#   ./scripts/run-ingest-bench.sh
#
# Builds the release preset in the dev container and writes
# benchmarks/results/ingestion_sqlite.json. The database lives in the
# container's /tmp (the WSL2/Linux filesystem), not on the bind-mounted
# repository, whose fsync behaviour would dominate the result.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SHA="$(git -C "${REPO_ROOT}" rev-parse --short HEAD 2>/dev/null || echo unknown)"
if [ -n "$(git -C "${REPO_ROOT}" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    SHA="${SHA}-dirty"
fi
OUT="benchmarks/results/ingestion_sqlite.json"

"${REPO_ROOT}/scripts/dev.sh" bash -c "
    set -e
    cmake --preset release >/dev/null
    cmake --build --preset release --target thermolog-ingest-bench >/dev/null
    mkdir -p benchmarks/results
    ./build/release/benchmarks/thermolog-ingest-bench --dir /tmp/thermolog-ingest-bench \
        --git-sha '${SHA}' --build-type release --output '${OUT}'
"
echo "results: ${OUT}"
