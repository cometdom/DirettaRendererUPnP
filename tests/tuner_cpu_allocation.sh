#!/usr/bin/env bash
# CPU allocation of diretta-renderer-tuner.sh against a fake sysfs, for the
# formats thread_siblings_list takes. Needs no root and changes nothing.
#
#   tests/tuner_cpu_allocation.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TUNER="$ROOT/diretta-renderer-tuner.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/cpu0/topology"

# Load only the functions under test: running the script itself would apply it.
for fn in calculate_cpu_allocation compact_cpu_list expand_cpu_list; do
    eval "$(awk "/^$fn\\(\\) \\{/,/^\\}/" "$TUNER" | sed "s|/sys/devices/system/cpu|$TMP|g")"
done

failures=0
check() { # siblings total physical expected_housekeeping expected_renderer
    printf '%s\n' "$1" > "$TMP/cpu0/topology/thread_siblings_list"
    SMT_ENABLED=true TOTAL_CPUS=$2 PHYSICAL_CORES=$3
    HOUSEKEEPING_CPUS="" RENDERER_CPUS=""
    calculate_cpu_allocation > /dev/null
    if [[ "$HOUSEKEEPING_CPUS" == "$4" && "$RENDERER_CPUS" == "$5" ]]; then
        echo "ok    siblings=$1 -> housekeeping=$4 renderer=$5"
    else
        echo "FAIL  siblings=$1 -> housekeeping=$HOUSEKEEPING_CPUS renderer=$RENDERER_CPUS (expected $4 / $5)"
        failures=$((failures + 1))
    fi
}

check "0,8"   16 8 "0,8"     "1-7,9-15"
check "0-1"   16 8 "0,1"     "2-15"
check "0,16"  32 16 "0,16"   "1-15,17-31"
check "0-3"   16 4 "0,1,2,3" "4-15"

exit $((failures > 0))
