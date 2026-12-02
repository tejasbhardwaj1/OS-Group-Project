#!/bin/bash
#
# soak.sh - run the concurrency stress test many times in a row.
# Rare races (like the login/delivery race) only show up in a small fraction
# of runs, so one passing run is weak evidence; dozens are strong evidence.
#
#   bash tests/soak.sh <stress-binary> <server-binary> <runs>
#
# Stops at the first failure and prints that run's output.

stress=${1:-build/test_stress}
server=${2:-./server}
runs=${3:-50}

i=1
while [ "$i" -le "$runs" ]; do
    if ! out=$("$stress" "$server" 2>&1); then
        echo "soak: run $i of $runs FAILED"
        echo "$out"
        exit 1
    fi
    i=$((i + 1))
done
echo "soak: $runs stress runs passed"
exit 0
