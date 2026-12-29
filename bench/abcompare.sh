#!/usr/bin/env bash
# Before/after benchmark comparison: runs a baseline and a changed benchmark binary in alternating fresh
# processes (B N B N ...), pinned with taskset, and prints one row per metric:
#   base / new  median of the per-launch values
#   delta       new / base - 1
#   spread      (max - min) / median of the per-launch values, per side (the run-to-run noise)
#   z           Mann-Whitney rank statistic of new vs base launches (+: new slower). With 3 launches per
#               side, |z| = 1.96 means every launch of one side is beyond every launch of the other.
#   verdict     SLOWER / FASTER when |z| >= 1.96 and |delta| >= the threshold (-d); "-" otherwise.
#               The 3 % default sits above the shifts a rebuild alone causes (code layout, up to ~3 %).
# It also warns when a correctness line (graphbench checksums, filelistbench row counts) differs.
#
# Understands the output of graphbench, filelistbench, savedscanbench and scandirs. Pass the same binary twice to measure
# noise (an A/A run). See docs/agent-tooling.md for the recommended command per code area.
#
# Usage: bench/abcompare.sh [-n launches] [-c cpus] [-d percent] [-m regex] [-t seconds] [-o dir] BASE NEW [bench args...]
#   -n  launches per side (default 3)
#   -c  taskset CPU list (default 6; use a list such as 0-7 for multithreaded benchmarks)
#   -d  verdict threshold in percent (default 3)
#   -m  only report metrics matching this awk regex (default: all)
#   -t  timeout per launch in seconds (default 60)
#   -o  also keep every launch's raw output in this directory
set -euo pipefail

launches=3
cpus=6
threshold=3
filter=""
limit=60
keep=""
while getopts "n:c:d:m:t:o:h" opt; do
    case "$opt" in
        n) launches=$OPTARG ;;
        c) cpus=$OPTARG ;;
        d) threshold=$OPTARG ;;
        m) filter=$OPTARG ;;
        t) limit=$OPTARG ;;
        o) keep=$OPTARG ;;
        *)
            sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'
            exit 2
            ;;
    esac
done
shift $((OPTIND - 1))
if [[ $# -lt 2 ]]; then
    echo "usage: $0 [-n launches] [-c cpus] [-d percent] [-m regex] [-t seconds] [-o dir] BASE NEW [bench args...]" >&2
    exit 2
fi
base=$1
new=$2
shift 2

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
start=$EPOCHREALTIME

for ((i = 0; i < launches; ++i)); do
    for side in base new; do
        bin=$base
        [[ $side == new ]] && bin=$new
        if ! timeout "$limit" taskset -c "$cpus" "$bin" "$@" > "$tmp/$side.$i.txt"; then
            echo "error: $side launch $i failed or exceeded ${limit}s: $bin $*" >&2
            exit 1
        fi
    done
done

# Turns one launch's output into "M<TAB>metric<TAB>value" and "C<TAB>check<TAB>text" lines.
extract() {
    awk '
        function emit(name, value) { gsub(/[ \t]+$/, "", name); print "M\t" name "\t" value }
        # filelistbench: an unindented title line, then "  off|on|std::sort median X ..." lines.
        /^  (off|on|std::sort) +median / { emit(title " [" $1 "]", $3); next }
        /^  (rows|name hits) / { print "C\t" title " / " $1 "\t" $0; next }
        # filelistbench single-line results ("cancel latency ...: median X", "stale start ...: median X").
        /: median [0-9.]+/ {
            name = $0; sub(/: median .*/, "", name); gsub(/ \(full run [0-9.]+ ms\)/, "", name)
            value = $0; sub(/.*: median /, "", value); sub(/ .*/, "", value)
            emit(name, value); next
        }
        # scandirs: "scan:      101.357 ms".
        /^[a-z_]+: +[0-9.]+ ms$/ { name = $1; sub(/:$/, "", name); emit(name, $2); next }
        /^checksum/ { key = $0; sub(/ +nodes .*/, "", key); sub(/ [0-9]+$/, "", key); print "C\t" key "\t" $0; next }
        # graphbench: "metric name   median   min".
        NF >= 3 && $(NF - 1) ~ /^[0-9]+(\.[0-9]+)?$/ && $NF ~ /^[0-9]+(\.[0-9]+)?$/ {
            name = $1; for (i = 2; i <= NF - 2; ++i) name = name " " $i
            emit(name, $(NF - 1)); next
        }
        /^[^ ]/ { title = $0 }
    ' "$1"
}

for f in "$tmp"/*.txt; do
    side=${f##*/}
    side=${side%%.*}
    extract "$f" | sed "s/^/$side\t/" >> "$tmp/all.tsv"
done

if [[ -n "$keep" ]]; then
    mkdir -p "$keep"
    cp "$tmp"/*.txt "$tmp/all.tsv" "$keep/"
fi
head -2 "$tmp/base.0.txt"
awk -F'\t' '$2 == "C" { key = $3; v[key] = v[key] "|" $4 } END { for (k in v) { n = split(substr(v[k], 2), a, "|"); for (i = 2; i <= n; ++i) if (a[i] != a[1]) { print "WARNING: differs between launches: " k; break } } }' "$tmp/all.tsv"
awk -F'\t' -v filter="$filter" -v threshold="$threshold" -v n="$launches" '
    function sort(a, len,    i, j, t) { for (i = 1; i <= len; ++i) for (j = i + 1; j <= len; ++j) if (a[j] < a[i]) { t = a[i]; a[i] = a[j]; a[j] = t } }
    $2 == "M" && (filter == "" || $3 ~ filter) {
        if (!($3 in seen)) { seen[$3] = 1; order[++count] = $3 }
        vals[$1, $3] = vals[$1, $3] " " $4
    }
    END {
        width = 34
        for (k = 1; k <= count; ++k) if (length(order[k]) > width) width = length(order[k])
        printf "%-" width "s %10s %10s %8s %7s %7s %6s  %s\n", "metric (" n " launches per side)", "base", "new", "delta", "b.sprd", "n.sprd", "z", "verdict"
        for (k = 1; k <= count; ++k) {
            m = order[k]
            nb = split(substr(vals["base", m], 2), b, " "); sort(b, nb)
            nn = split(substr(vals["new", m], 2), w, " "); sort(w, nn)
            if (nb == 0 || nn == 0) continue
            mb = b[int((nb + 1) / 2)]; mn = w[int((nn + 1) / 2)]
            delta = mb > 0 ? (mn / mb - 1) * 100 : 0
            sb = mb > 0 ? (b[nb] - b[1]) / mb * 100 : 0
            sn = mn > 0 ? (w[nn] - w[1]) / mn * 100 : 0
            u = 0
            for (i = 1; i <= nn; ++i) for (j = 1; j <= nb; ++j) u += w[i] > b[j] ? 1 : (w[i] == b[j] ? 0.5 : 0)
            z = (u - nb * nn / 2) / sqrt(nb * nn * (nb + nn + 1) / 12)
            verdict = "-"
            if (z >= 1.959 && delta >= threshold) verdict = "SLOWER"
            if (z <= -1.959 && -delta >= threshold) verdict = "FASTER"
            printf "%-" width "s %10.2f %10.2f %+7.1f%% %6.1f%% %6.1f%% %+6.2f  %s\n", m, mb, mn, delta, sb, sn, z, verdict
        }
    }' "$tmp/all.tsv"
awk -v a="$start" -v b="$EPOCHREALTIME" -v n="$launches" 'BEGIN { printf "comparison wall time %.1f s (%d launches per side)\n", b - a, n }'
