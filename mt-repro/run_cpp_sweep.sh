#!/bin/bash
source /scratch/gpetrucc/root314/env_tests.sh
cd "$(dirname "$0")"
REPS=${1:-2}
for cfg in "distinct 2 10" "distinct 4 10" "distinct 8 10" "sameexpr 2 10" "sameexpr 8 10" "declare 4 10" "vary 4 10" "nojit 8 10" "getvalue 8 10"; do
    for opts in "" "warm" "tsafe" "warm tsafe"; do
        pass=0; fail=0
        for r in $(seq 1 $REPS); do
            out=$(timeout 180 ./mt_rdf_define $cfg $opts 2>&1)
            rc=$?
            if [ $rc -eq 0 ] && echo "$out" | grep -q "RESULT: PASS"; then
                pass=$((pass+1))
            else
                fail=$((fail+1))
                echo "$out" | tail -3 > /scratch/gpetrucc/root314/tests/fail_${cfg// /_}_${opts// /_}.log
            fi
        done
        printf "%-22s %-10s pass=%d fail=%d\n" "$cfg" "${opts:-cold-noTsafe}" $pass $fail
    done
done
