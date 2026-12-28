#!/bin/bash
# compare_views.sh - checks that two output folders of buc have the same records, in any
# order. With several threads diff is not enough, because the order changes.
# Usage: bash compare_views.sh folder1 folder2

export LC_ALL=C                 # makes sort behave the same on every machine
if [ ! -d "$1" ] || [ ! -d "$2" ]; then
    echo "Give two folders that exist: bash compare_views.sh folder1 folder2"
    exit 1
fi
if ! diff <(ls "$1") <(ls "$2"); then
    echo "DIFFERENT: the folders do not have the same views"
    exit 1
fi
for f in "$1"/*; do
    view=$(basename "$f")
    if ! cmp -s <(./printview "$f" | sort) <(./printview "$2/$view" | sort); then
        echo "DIFFERENT: view $view"
        exit 1
    fi
done
echo "same"
