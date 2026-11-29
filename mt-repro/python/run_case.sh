#!/bin/bash
# usage: run_case.sh MODE NTHREADS NPER REPS [PYTHON_GIL=0/1] [EXTRA_ENV]
MODE=$1; NTH=$2; NPER=$3; REPS=$4; GIL=$5
export PYTHON_GIL=$GIL
LOG=/tmp/pt/logs/${MODE}_t${NTH}_gil${GIL}.log
source "${MT_ENV:-/scratch/gpetrucc/root314/env_tests.sh}" >/dev/null 2>&1
cd /tmp/pt
for i in $(seq 1 $REPS); do
    out=$(timeout 300 python3 micro_rdf.py $MODE $NTH $NPER 1 2>&1)
    rc=$?
    if [ $rc -eq 0 ] && echo "$out" | grep -q "RESULT: PASS"; then
        echo "run $i: PASS"
    else
        echo "run $i: FAIL (exit=$rc)"
        echo "$out" >> $LOG
    fi
done
