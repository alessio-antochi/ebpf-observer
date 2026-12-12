#!/bin/bash
# Build everything, run all the workloads with the observer and draw the plots.
# Usage:  ./run-all.sh
# Output: results/ (overwritten; the files used in REPORT.md are in
#         report-results/)
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")" && pwd)
cd "$root"

bazel build //...
# run.sh starts the observer in background, so ask for the password here.
[ "$(id -u)" -eq 0 ] || sudo -v

failed=0

for workload in market-data cpu-intensive io-intensive; do
	for ipc in shm unix net; do
		for role in consumer producer; do
			out="results/$workload-$ipc-$role.json"
			printf '\n=== %s / %s / %s ===\n' "$workload" "$ipc" "$role"

			if ! ./run.sh "$workload" "$ipc" "$role"; then
				printf 'Run failed for %s\n' "$out" >&2
				failed=1
			elif [[ ! -s "$out" ]]; then
				printf 'No samples captured in %s\n' "$out" >&2
				failed=1
			fi
		done
	done
done

tools/strace-short.sh || failed=1
python3 tools/plot_results.py || failed=1

exit "$failed"
