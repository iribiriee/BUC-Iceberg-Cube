#!/bin/bash
# test.sh - checks that buc_in_memory and buc_out_memory give correct results.
#
# Usage: bash test.sh [number of random tests, default 200]
# Run "make" first.
#
#   Test 1: the example of the lecture, whose answer we know.
#   Test 2: many small random tables. The answer comes from brute, which computes
#           every view in the simplest way.
#   Test 3: larger tables, where buc_out_memory gets a real memory limit.
#
# buc_out_memory runs in two ways: "fits" is without a limit, so that it works in
# memory, and "disk" is with so few rows allowed in memory that it uses the disk.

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

# Stops with a message if the views in folder $1 are not the lines of file $2.
check() {
    if ! diff <(show_buc "$1") "$2" > "$dir/differences"; then
        head "$dir/differences"
        echo "FAILED: $(basename "$1"), $3"
        exit 1
    fi
}

# Stops with a message if the last run of buc_out_memory did not use the disk.
check_used_disk() {
    if ! grep -q "did not fit" "$dir/log"; then
        echo "FAILED: buc_out_memory did not use the disk, $1"
        exit 1
    fi
}

# Test 1: the lecture example has 8 rows
sort lecture_expected.txt > "$dir/expected"
./buc_in_memory lecture.txt 2 "$dir/in_memory" > /dev/null || exit 1
check "$dir/in_memory" "$dir/expected" "lecture example"
./buc_out_memory lecture.txt 2 "$dir/fits" > /dev/null || exit 1
check "$dir/fits" "$dir/expected" "lecture example"
for maxRows in 1 2 3 7; do
    ./buc_out_memory lecture.txt 2 "$dir/disk" 100 $maxRows > "$dir/log" || exit 1
    check_used_disk "lecture example, maxRows $maxRows"
    check "$dir/disk" "$dir/expected" "lecture example, maxRows $maxRows"
done
echo "test 1, lecture example: ok"

# Test 2: 1-6 dimensions, 1-300 rows, minsup 1-5
RANDOM=1                        # fixed start, so every run has the same tests
for ((t = 1; t <= tests; t++)); do
    D=$((RANDOM % 6 + 1))
    N=$((RANDOM % 300 + 1))
    minsup=$((RANDOM % 5 + 1))
    skews=(0 0 1 2.5)
    skew=${skews[RANDOM % 4]}           # half of the tables have skew
    sizes=(1 2 3 5 10 50 500 10000)
    cards=()
    for ((d = 0; d < D; d++)); do
        cards+=(${sizes[RANDOM % 8]})
    done
    # From 1 row up to the whole table. Small values split again and again.
    limits=(1 2 3 10 $((N / 10 + 1)) $((N / 3 + 1)) $((N / 2 + 1)) $N)
    maxRows=${limits[RANDOM % 8]}

    rm -rf "$dir/brute" "$dir/in_memory" "$dir/fits" "$dir/disk"
    ./gen -z $skew $D $N "$dir/fact" $t "${cards[@]}" || exit 1
    ./brute "$dir/fact" $minsup "$dir/brute" > /dev/null || exit 1
    ./buc_in_memory "$dir/fact" $minsup "$dir/in_memory" > /dev/null || exit 1
    ./buc_out_memory "$dir/fact" $minsup "$dir/fits" > /dev/null || exit 1
    ./buc_out_memory "$dir/fact" $minsup "$dir/disk" 100 $maxRows > /dev/null || exit 1

    show_brute "$dir/brute" > "$dir/expected"
    for out in in_memory fits disk; do
        check "$dir/$out" "$dir/expected" \
            "./gen -z $skew $D $N fact $t ${cards[*]}   with minsup $minsup, maxRows $maxRows"
    done
done
echo "test 2, random tables: $tests of $tests ok"

# Test 3: 6 dimensions, 120000 rows. They need 2.7 MB, and 7 MB is the limit for
# everything, buffers included, so buc_out_memory must use the disk.
for skew in 0 2; do
    for minsup in 1 10; do
        what="larger table, skew $skew, minsup $minsup"
        rm -rf "$dir/brute" "$dir/in_memory" "$dir/disk"
        ./gen -z $skew 6 120000 "$dir/fact" 1 50 2 10 300 5 1000 || exit 1
        ./brute "$dir/fact" $minsup "$dir/brute" > /dev/null || exit 1
        ./buc_in_memory "$dir/fact" $minsup "$dir/in_memory" > /dev/null || exit 1
        ./buc_out_memory "$dir/fact" $minsup "$dir/disk" 7 > "$dir/log" || exit 1
        check_used_disk "$what"
        show_brute "$dir/brute" > "$dir/expected"
        check "$dir/in_memory" "$dir/expected" "$what"
        check "$dir/disk" "$dir/expected" "$what"
    done
done
echo "test 3, larger tables: 4 of 4 ok"

if ls -d buc_tmp_* > /dev/null 2>&1; then
    echo "FAILED: buc_out_memory left temporary files behind"
    exit 1
fi
echo "all tests ok"
