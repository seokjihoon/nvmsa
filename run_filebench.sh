#!/bin/bash
set -e

MNT=/mnt/f2fs
RESULT_DIR=./filebench_results
RUNTIME=60

WORKLOAD_DIR=~/filebench/workloads

mkdir -p ${RESULT_DIR}

run_workload() {
    WL=$1
    SRC=${WORKLOAD_DIR}/${WL}.f
    SCRIPT=${RESULT_DIR}/${WL}_custom.f
    OUT=${RESULT_DIR}/${WL}.log

    if [ ! -f "${SRC}" ]; then
        echo "[ERROR] workload not found: ${SRC}"
        exit 1
    fi

    cp ${SRC} ${SCRIPT}

    sed -i "s|^set \$dir=.*|set \$dir=${MNT}|g" ${SCRIPT}
    sed -i "s|^set \$runtime=.*|set \$runtime=${RUNTIME}|g" ${SCRIPT}

    sync
    echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null

    echo "======================================"
    echo " Running ${WL}"
    echo " Script: ${SCRIPT}"
    echo "======================================"

    sudo filebench -f ${SCRIPT} | tee ${OUT}
}

run_workload fileserver
run_workload webserver
run_workload varmail

echo "Done. Logs saved in ${RESULT_DIR}"
