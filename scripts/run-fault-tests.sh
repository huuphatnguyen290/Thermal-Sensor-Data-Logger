#!/usr/bin/env bash
# Seeded drift-detection benchmark (accelerated simulation).
#
#   ./scripts/run-fault-tests.sh                      # 20 acceptance runs
#   ./scripts/run-fault-tests.sh --runs 20 --seed-set calibration
#
# Builds the release preset in the dev container, runs thermolog-fault-bench
# and writes benchmarks/results/fault_detection_<seed-set>.json.
# Exit status is non-zero if any run failed its expected behaviour.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUNS=20
SEED_SET=acceptance
CONFIG=configs/fault_detection.example.json
while [ $# -gt 0 ]; do
    case "$1" in
        --runs) RUNS="$2"; shift 2 ;;
        --seed-set) SEED_SET="$2"; shift 2 ;;
        --config) CONFIG="$2"; shift 2 ;;
        *) echo "usage: $0 [--runs N] [--seed-set calibration|acceptance|holdout] [--config FILE]" >&2; exit 2 ;;
    esac
done

SHA="$(git -C "${REPO_ROOT}" rev-parse --short HEAD 2>/dev/null || echo unknown)"
if [ -n "$(git -C "${REPO_ROOT}" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    SHA="${SHA}-dirty"
fi
OUT="benchmarks/results/fault_detection_${SEED_SET}.json"

"${REPO_ROOT}/scripts/dev.sh" bash -c "
    set -e
    cmake --preset release >/dev/null
    cmake --build --preset release --target thermolog-fault-bench >/dev/null
    mkdir -p benchmarks/results
    ./build/release/benchmarks/thermolog-fault-bench --runs '${RUNS}' --seed-set '${SEED_SET}' \
        --config '${CONFIG}' --git-sha '${SHA}' --output '${OUT}'
"
echo "results: ${OUT}"
