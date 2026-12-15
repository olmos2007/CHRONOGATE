#!/bin/sh
# Run on target, passing the path to a NEW directory and the executable.
set -eu
dir=${1:?new output directory required}
exe=${2:-./build/twin_source}
mkdir "$dir"
for case_name in nominal loss coordinated paired_bias n1_bias dropout all_bias loss_and_n1 omit inventory_fault
do
    "$exe" --case "$case_name" --fast > "$dir/$case_name.csv" 2> "$dir/$case_name.log"
done
"$exe" --case loss --fast --no-inventory > "$dir/no_inventory.csv" 2> "$dir/no_inventory.log"
"$exe" --case nominal --seconds 1 > "$dir/paced.csv" 2> "$dir/paced.log"
if "$exe" --case invalid > /dev/null 2> "$dir/bad_args.log"; then
    echo "unexpected success on invalid input" >&2
    exit 1
fi
