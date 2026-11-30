#!/usr/bin/env bash
# Runs build/graphbench in several fresh processes and condenses the results:
# median of launch medians, min of launch minima and launch spread ((max-min of launch medians) / median).
# Usage: bench/graphbench.sh [launches] [graphbench args...]   e.g. bench/graphbench.sh 3 --entries 8388608
set -euo pipefail

launches=${1:-3}
shift || true
bin=${GRAPHBENCH:-build/graphbench}
cpu=${GRAPHBENCH_CPU:-6}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

for ((i = 0; i < launches; ++i)); do
    taskset -c "$cpu" "$bin" "$@" > "$tmp/run$i.txt"
done

head -2 "$tmp/run0.txt"
grep -h '^checksum' "$tmp"/run*.txt | sort | uniq -c | awk -v n="$launches" '$1 != n { bad = 1 } END { if (bad) print "WARNING: checksums differ between launches" }'
printf '%-28s %12s %12s %8s   (microseconds, %d launches)\n' metric median min spread "$launches"
awk '
    /^checksum|^layout|^foci|^metric|^thp/ { next }
    {
        name = $1; for (i = 2; i <= NF - 2; ++i) name = name " " $i
        if (!(name in seen)) { seen[name] = 1; order[++count] = name }
        meds[name] = meds[name] " " $(NF - 1)
        if (!(name in mins) || $NF < mins[name]) mins[name] = $NF
    }
    END {
        for (k = 1; k <= count; ++k) {
            name = order[k]
            n = split(substr(meds[name], 2), v, " ")
            for (i = 1; i <= n; ++i) for (j = i + 1; j <= n; ++j) if (v[j] < v[i]) { t = v[i]; v[i] = v[j]; v[j] = t }
            med = v[int((n + 1) / 2)]
            spread = med > 0 ? (v[n] - v[1]) / med * 100 : 0
            printf "%-28s %12.2f %12.2f %7.1f%%\n", name, med, mins[name], spread
        }
    }' "$tmp"/run*.txt
