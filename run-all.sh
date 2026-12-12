#!/bin/bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")" && pwd)
cd "$root"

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

exit "$failed"
