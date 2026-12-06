#!/usr/bin/env bash
# Accelerated outage benchmarks (simulation, not hardware).
#
#   ./scripts/run-endurance-bench.sh            # replay ladder, then 24 h endurance
#   ./scripts/run-endurance-bench.sh ladder     # only the replay ladder (~6 min)
#   ./scripts/run-endurance-bench.sh endurance  # only the 24 h endurance run (~25 min)
#
# Runs mosquitto, thermolog-ingest and one accelerated virtual device in the
# dev container, interrupts them on the scenario's schedule and writes
# benchmarks/results/{replay_ladder,endurance_24h}.json. Logs and databases
# stay in the container's /tmp.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SHA="$(git -C "${REPO_ROOT}" rev-parse --short HEAD 2>/dev/null || echo unknown)"
if [ -n "$(git -C "${REPO_ROOT}" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    SHA="${SHA}-dirty"
fi
WHICH="${1:-all}"

"${REPO_ROOT}/scripts/dev.sh" bash -c "
    set -e
    cmake --preset release >/dev/null
    cmake --build --preset release >/dev/null
    run() {
        rm -rf /tmp/thermolog-\$1
        python3 benchmarks/endurance/outage_harness.py --scenario benchmarks/endurance/\$2.json \
            --workdir /tmp/thermolog-\$1 --git-sha '${SHA}' --output benchmarks/results/\$1.json
    }
    status=0
    if [ '${WHICH}' != endurance ]; then run replay_ladder replay_ladder || status=1; fi
    if [ '${WHICH}' != ladder ]; then run endurance_24h endurance_24h || status=1; fi
    exit \$status
"
