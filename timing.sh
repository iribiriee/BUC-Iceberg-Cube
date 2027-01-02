#!/bin/bash
# timing.sh - times buc_in_memory and buc_out_memory.
#
# Usage: bash timing.sh          the real run
#        bash timing.sh quick    20 times fewer rows, once each, only to see that it works
# Run "make" first, close other programs, and keep a laptop plugged in.
#
# Experiments 1 to 4 change one thing at a time, as in the paper:
#   1 rows   2 dimensions   3 cardinality   4 minsup
# Experiments 5 and 6 time one optimization of buc_in_memory each:
#   5 the 1/4 rule (paper, 5.3)   6 the early stop in CountingSort (our own idea)
#
# When not changed: 1000000 rows, 8 dimensions of 100 values, minsup 10.
# buc_out_memory may use 16 MB, so that it works from disk.
# No views are written (outdir is -), as in the paper.
# Each line runs 3 times, in turns. The results go to timing_results/base.csv,
# with the time of each run in seconds.

million=1000000
repeats=3
memoryMB=16
if [ "$1" = quick ]; then
    million=50000
    repeats=1
    memoryMB=6
fi
dir=$(mktemp -d)                # a temporary folder for the tables and programs
trap 'rm -rf "$dir"' EXIT       # delete it when the script ends
mkdir -p timing_results
csv=timing_results/base.csv
echo "experiment,rows,dimensions,cardinality,minsup,program,run,read,cube,used_disk" > $csv

# Experiments 5 and 6 need programs that differ in one line. changed makes a copy
# of buc_in_memory.cpp with the text $2 replaced by $3, and compiles it as $1.
changed() {
    code=$(< buc_in_memory.cpp)
    new=${code/"$2"/"$3"}
    if [ "$code" = "$new" ]; then
        echo "Error: buc_in_memory.cpp does not contain: $2"
        exit 1
    fi
    echo "$new" > "$dir/$1.cpp"
    g++ -std=c++17 -O2 -o "$dir/$1" "$dir/$1.cpp" || exit 1
}
rule='n < (uint32_t)card[d] / 4'
changed always_counting   "$rule" 'false'
changed always_comparison "$rule" 'true'
changed rule_1            "$rule" 'n < (uint32_t)card[d]'
changed rule_16           "$rule" 'n < (uint32_t)card[d] / 16'
changed no_early_stop 'largest < minsup' 'false'
cp buc_in_memory buc_out_memory "$dir" || exit 1

# measure experiment rows dimensions cardinality minsup program program ...
measure() {
    experiment=$1; rows=$2; D=$3; card=$4; minsup=$5
    shift 5                     # now $@ is only the programs
    ./gen $D $rows "$dir/fact" 42 $card || exit 1
    echo "experiment $experiment: $rows rows, $D dimensions, cardinality $card, minsup $minsup"
    for ((run = 1; run <= repeats; run++)); do
        for program in "$@"; do
            limit=""
            if [ $program = buc_out_memory ]; then
                limit=$memoryMB
            fi
            "$dir/$program" "$dir/fact" $minsup - $limit > "$dir/log" || exit 1
            read=$(sed -n 's/^read \(.*\) s, cube .*/\1/p' "$dir/log")
            cube=$(sed -n 's/^read .*, cube \(.*\) s$/\1/p' "$dir/log")
            disk=no
            if grep -q "did not fit" "$dir/log"; then
                disk=yes
            fi
            echo "$experiment,$rows,$D,$card,$minsup,$program,$run,$read,$cube,$disk" >> $csv
            echo "   $program: read $read s, cube $cube s"
        done
    done
}

both="buc_in_memory buc_out_memory"
for rows in $((million / 2)) $million $((2 * million)) $((4 * million)); do
    measure 1 $rows 8 100 10 $both
done
for D in 4 6 8 10 12; do
    measure 2 $million $D 100 10 $both
done
for card in 10 100 1000 10000; do
    measure 3 $million 8 $card 10 $both
done
for minsup in 1 10 100 1000; do
    measure 4 $million 8 100 $minsup $both
done
for card in 100 1000 10000; do
    for minsup in 1 10; do
        measure 5 $million 8 $card $minsup buc_in_memory always_counting always_comparison rule_1 rule_16
    done
done
for card in 10 100 1000; do
    measure 6 $million 8 $card 10 buc_in_memory no_early_stop
done
echo "The results are in $csv"
