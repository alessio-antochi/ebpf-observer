#!/bin/bash
# Count the syscalls of the processes that end before the observer attaches.
# strace starts the process itself, so it sees all its syscalls.
# Usage:  tools/strace-short.sh      (after bazel build //..., no root needed)
# Output: results/strace/<workload>-<ipc>-<role>.txt
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/results/strace
mkdir -p "$out"

trap 'kill $(jobs -p) 2>/dev/null || true' EXIT

# trace <workload> <variant directory> <binary prefix> <ipc>
trace() {
	local bin=$root/bazel-bin/$1/$3

	# The programs open their input files relative to this directory.
	cd "$root/$1/$2"
	strace -c -o "$out/$1-$4-producer.txt" "$bin-producer" >/dev/null &
	sleep 0.5
	strace -c -o "$out/$1-$4-consumer.txt" "$bin-consumer" >/dev/null
	wait
}

trace market-data shm md-shm shm
trace market-data unix-sock md-unix unix
trace market-data net-sock md-net net
trace io-intensive net-sock io-net net
# The observer already measures this one.
rm "$out/io-intensive-net-consumer.txt"
