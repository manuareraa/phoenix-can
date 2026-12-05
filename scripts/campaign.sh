#!/usr/bin/env bash
# Random crash-point campaign: ROUNDS random (point, every-n) pairs, from a logged seed, each run
# through scripts/crashpoints.sh with short traffic both ways. Re-run a campaign with SEED=<n>.
# Usage (on the Linux build host, with VM_IP set): [SEED=n] [ROUNDS=n] scripts/campaign.sh [harness args]
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SEED="${SEED:-$(date +%s)}"; ROUNDS="${ROUNDS:-20}"
PTS=(rx_after_pop rx_after_count rx_before_commit rx_after_commit tx_after_fill tx_after_journal tx_after_send)
RANDOM=$SEED; P=""
for ((i = 0; i < ROUNDS; i++)); do P="$P ${PTS[RANDOM % ${#PTS[@]}]}:$((2 + RANDOM % 400))"; done
echo "campaign seed=$SEED rounds=$ROUNDS points:$P"
POINTS="$P" bash "$ROOT/scripts/crashpoints.sh" "${@:--n 2000 -r 1000 -k 0}"
