#!/bin/bash
# test.sh - checks buc against the lecture example and against brute, once in
# memory and once with so few rows allowed in memory that it must use the disk.
# Each check runs also with a second build of buc.cpp, in which the threads share
# even the smallest work. The normal buc would do such small tables in one thread.
# It also runs with "-c always", because with so few rows the normal buc would not
# try to collapse duplicates.
# Usage: bash test.sh [number of random tests, default 200]
# Run it after compiling gen, brute, buc and printview.

export LC_ALL=C                 # makes sort behave the same on every machine
tests=${1:-200}
dir=$(mktemp -d)                # a temporary folder for all the test files
trap 'rm -rf "$dir"' EXIT       # delete it when the script ends

g++ -std=c++17 -O2 -DMIN_SHARED_WORK=0 -pthread -o "$dir/buc_share" buc.cpp || exit 1

# Prints all the binary views in folder $1 as lines like "AB:2 2 3 56", sorted.
show_buc() {
    for f in "$1"/*; do
        ./printview "$f" | sed "s/^/$(basename "$f"):/"
    done | sort
}

# The same for brute's text views.
show_brute() {
    (cd "$1" && grep -H . *) | sort
}

# 1. The lecture example
./buc lecture.txt 2 "$dir/lecture" > /dev/null || exit 1
if ! diff <(show_buc "$dir/lecture") <(sort lecture_expected.txt); then
    echo "FAILED: lecture example"
    exit 1
fi
for maxRows in 1 2 3; do
    ./buc lecture.txt 2 "$dir/lecture_disk" 100 $maxRows > /dev/null || exit 1
    if ! diff <(show_buc "$dir/lecture_disk") <(sort lecture_expected.txt); then
        echo "FAILED: lecture example from disk, maxRows $maxRows"
        exit 1
    fi
done
echo "lecture example: ok"

# 2. Random tables: 1-6 dimensions, 1-300 rows, minsup 1-5
RANDOM=1                        # fixed start, so every run has the same tests
for ((t = 1; t <= tests; t++)); do
    D=$((RANDOM % 6 + 1))
    N=$((RANDOM % 300 + 1))
    minsup=$((RANDOM % 5 + 1))
    sizes=(1 2 3 5 10 50 500 10000)
    cards=()
    for ((d = 0; d < D; d++)); do
        cards+=(${sizes[RANDOM % 8]})
    done

    # From 1 row up to the whole table. Small values split again and again.
    limits=(1 2 3 10 $((N / 10 + 1)) $((N / 3 + 1)) $((N / 2 + 1)) $N)
    maxRows=${limits[RANDOM % 8]}

    threads=$((RANDOM % 7 + 2))         # 2 to 8
    skews=(0 0 1 2.5)
    skew=${skews[RANDOM % 4]}           # half of the tables have skew

    rm -rf "$dir"/out_* "$dir/brute"
    ./gen -z $skew $D $N "$dir/fact" $t "${cards[@]}" || exit 1
    ./brute "$dir/fact" $minsup "$dir/brute" > /dev/null || exit 1
    ./buc "$dir/fact" $minsup "$dir/out_memory" > /dev/null || exit 1
    ./buc "$dir/fact" $minsup "$dir/out_disk" 100 $maxRows > /dev/null || exit 1
    "$dir/buc_share" -t $threads "$dir/fact" $minsup "$dir/out_share_memory" > /dev/null || exit 1
    "$dir/buc_share" -t $threads "$dir/fact" $minsup "$dir/out_share_disk" 100 $maxRows > /dev/null || exit 1
    ./buc -t 1 -c always "$dir/fact" $minsup "$dir/out_collapse_memory" > /dev/null || exit 1
    ./buc -t 1 -c always "$dir/fact" $minsup "$dir/out_collapse_disk" 100 $maxRows > /dev/null || exit 1
    "$dir/buc_share" -c always -t $threads "$dir/fact" $minsup "$dir/out_share_collapse_memory" > /dev/null || exit 1
    "$dir/buc_share" -c always -t $threads "$dir/fact" $minsup "$dir/out_share_collapse_disk" 100 $maxRows > /dev/null || exit 1

    show_brute "$dir/brute" > "$dir/expected"
    for out in "$dir"/out_*; do
        if ! diff <(ls "$out") <(ls "$dir/brute") ||
           ! diff <(show_buc "$out") "$dir/expected"; then
            echo "FAILED: $(basename "$out"): ./gen -z $skew $D $N fact $t ${cards[*]}   with minsup $minsup, maxRows $maxRows, $threads threads"
            exit 1
        fi
    done
done
echo "random tests: $tests of $tests ok, in memory and from disk"

# 3. Larger tables, so that the threads really work at the same time. Half of them
#    have skew, so that the normal "-c auto" really collapses duplicates.
for ((t = 1; t <= 10; t++)); do
    skew=$((t % 2 * 2))             # 2 or 0
    rm -rf "$dir"/out_* "$dir/brute"
    ./gen -z $skew 6 20000 "$dir/fact" $t 50 2 10 300 5 1000 || exit 1
    ./brute "$dir/fact" $t "$dir/brute" > /dev/null || exit 1
    show_brute "$dir/brute" > "$dir/expected"
    for when in never auto always; do
        "$dir/buc_share" -c $when -t 8 "$dir/fact" $t "$dir/out_memory_$when" > "$dir/log" || exit 1
        "$dir/buc_share" -c $when -t 8 "$dir/fact" $t "$dir/out_disk_$when" 100 3000 > "$dir/log_disk" || exit 1
        if grep -q "idle thread 0 times" "$dir/log"; then
            echo "FAILED: the threads did not share any work"
            exit 1
        fi
        if [ $skew != 0 ] && grep -q "collapsed 0 times" "$dir/log" "$dir/log_disk"; then
            echo "FAILED: no duplicates were collapsed"
            exit 1
        fi
    done
    for out in "$dir"/out_*; do
        if ! diff -q <(show_buc "$out") "$dir/expected"; then
            echo "FAILED: $(basename "$out"), larger table $t"
            exit 1
        fi
    done
done
echo "larger tables with 8 threads: 10 of 10 ok"
