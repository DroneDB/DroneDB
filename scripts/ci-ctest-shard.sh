#!/bin/bash
# Runs one shard of the unit tests of a build tree (ctest -L unit), for a CI job per shard.
#
#   scripts/ci-ctest-shard.sh <build-dir> <shard> <shards> [ctest options...]
#
# <shard> is 0 to <shards> - 1. ctest numbers the tests of a build tree in a fixed order, and
# "-I <shard + 1>,,<shards>" takes every <shards>-th number from there: the shards of one build
# are disjoint and together hold every test, so each test runs in exactly one of them, and the
# long suites, which are runs of neighbouring numbers, are spread over the shards. Every shard
# has to use the same build (same sources and options): a different number of tests changes the
# numbers.
#
# The shard prints how many of the unit tests it runs, and fails when that is none (a ctest with
# no test to run exits 0, so a shard that lost its tests would pass), or when ctest finds none
# to run at the end (--no-tests=error).
set -euo pipefail

if [ "$#" -lt 3 ]; then
    echo "usage: $0 <build-dir> <shard> <shards> [ctest options...]" >&2
    exit 2
fi

build_dir=$1
shard=$2
shards=$3
shift 3

if ! [[ "$shard" =~ ^[0-9]+$ && "$shards" =~ ^[1-9][0-9]*$ ]] || [ "$shard" -ge "$shards" ]; then
    echo "error: shard '$shard' of '$shards' shards: the shard is 0 to shards - 1" >&2
    exit 2
fi

cd "$build_dir"

# "Total Tests: N" is the last line of ctest -N
count() { ctest -N "$@" | sed -n 's/^Total Tests: //p'; }

range="$((shard + 1)),,$shards"
all=$(count -L unit)
mine=$(count -L unit -I "$range")
echo "shard $shard of $shards: $mine of the $all unit tests (ctest -L unit -I $range)"

if [ -z "$mine" ] || [ "$mine" -eq 0 ]; then
    echo "error: shard $shard of $shards runs no unit test" >&2
    exit 1
fi

# --schedule-random: as the unit test step of the Linux job. Each test is a process with a
# folder of its own under the temp folder (tests/testarea.h), so tests, and shards on one
# machine, do not share files.
exec ctest -L unit -I "$range" -j "${CTEST_JOBS:-$(nproc)}" --output-on-failure --schedule-random --no-tests=error "$@"
