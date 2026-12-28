# Sourced by tests.sh; same steps as the gitlab.com lane.
# First attempts carry an "i/N" counter; --repeat until-pass retries do not.
re='^ *([0-9]+/[0-9]+ )?Test +#[0-9]+: ([^ ]+) [ .]*(\*\*\*)?(.*[^ ]) +[0-9.]+ sec$'
declare -A first final; order=()
while IFS= read -r line; do
  if [[ $line =~ $re ]]; then
    name=${BASH_REMATCH[2]}
    if [[ -n ${BASH_REMATCH[1]} ]]; then first[$name]=${BASH_REMATCH[4]}; order+=("$name"); fi
    final[$name]=${BASH_REMATCH[4]}
  fi
done <"$CTEST_LOG"
tsv=${CTEST_LOG%.log}-first-attempt-failures.tsv
printf 'test\tfirst_attempt\tfinal\n' >"$tsv"
for name in "${order[@]}"; do
  if [[ ${first[$name]} != Passed ]]; then printf '%s\t%s\t%s\n' "$name" "${first[$name]}" "${final[$name]}" >>"$tsv"; fi
done
echo "first-attempt failures ($tsv):"; cat "$tsv"
registered=$(grep -oE '^Total Tests: [0-9]+' "${CTEST_LOG%.log}-registered.txt" | grep -oE '[0-9]+$' || true)
echo "registered ${registered:-unknown}, run ${#order[@]}, ctest exit $CTEST_RC"
if [[ -z $registered || $registered -eq 0 || ${#order[@]} -ne $registered ]]; then echo "not every registered test ran"; exit 1; fi
if [[ $CTEST_RC != 0 ]]; then echo "ctest failed"; exit 1; fi
grep -q '100% tests passed' "$CTEST_LOG"
