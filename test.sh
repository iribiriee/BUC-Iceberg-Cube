#!/bin/bash
# test.sh - checks buc against the lecture example and against brute, once in
# memory and once with so few rows allowed in memory that it must use the disk.
# Usage: bash test.sh [number of random tests, default 200]
# Run it after compiling gen, brute, buc and printview.

export LC_ALL=C                 # makes sort behave the same on every machine
tests=${1:-200}
dir=$(mktemp -d)                # a temporary folder for all the test files
trap 'rm -rf "$dir"' EXIT       # delete it when the script ends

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

    rm -rf "$dir/buc" "$dir/disk" "$dir/brute"
    ./gen $D $N "$dir/fact" $t "${cards[@]}" || exit 1
    ./buc "$dir/fact" $minsup "$dir/buc" > /dev/null || exit 1
    ./buc "$dir/fact" $minsup "$dir/disk" 100 $maxRows > /dev/null || exit 1
    ./brute "$dir/fact" $minsup "$dir/brute" > /dev/null || exit 1

    if ! diff <(ls "$dir/buc") <(ls "$dir/brute") ||
       ! diff <(show_buc "$dir/buc") <(show_brute "$dir/brute"); then
        echo "FAILED: ./gen $D $N fact $t ${cards[*]}   with minsup $minsup"
        exit 1
    fi
    if ! diff <(ls "$dir/disk") <(ls "$dir/brute") ||
       ! diff <(show_buc "$dir/disk") <(show_brute "$dir/brute"); then
        echo "FAILED from disk: ./gen $D $N fact $t ${cards[*]}   with minsup $minsup, maxRows $maxRows"
        exit 1
    fi
done
echo "random tests: $tests of $tests ok, in memory and from disk"
