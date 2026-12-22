#!/bin/bash
STRESS_SEC="${1:-60}"
MODULE_FILE="${2:-sbpipe.ko}"
EXTRA_ARG="${3:-}"
MOD_NAME="sbpipe"
CAPACITY=4096

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: please run as root (sudo ./run_tests.sh ...)"
    exit 1
fi

echo "=========================================="
echo "sbpipe automated test run"
echo "Date     : $(date)"
echo "Kernel   : $(uname -a)"
echo "CPUs     : $(nproc)"
if [ -r /proc/config.gz ]; then
    echo "Debug    : $(zcat /proc/config.gz | grep -E '^CONFIG_(SMP|LOCKDEP|PROVE_LOCKING|DEBUG_ATOMIC_SLEEP|DEBUG_MUTEXES|DEBUG_SPINLOCK)=' | tr '\n' ' ')"
fi
echo "Module   : ${MODULE_FILE}"
echo "Stress   : ${STRESS_SEC}s"
echo "=========================================="

if [ "$(nproc)" -lt 2 ]; then
    echo "[WARN] nproc=$(nproc) < 2! Spec forbids testing on a single-CPU VM."
fi

# Go module cu neu dang nap
if lsmod | grep -q "^${MOD_NAME}\b"; then
    rmmod "${MOD_NAME}" || { echo "ERROR: could not remove existing ${MOD_NAME}"; exit 1; }
fi

DMESG_START=$(dmesg | wc -l)

echo "[STEP] Loading module ${MODULE_FILE}..."
insmod "./${MODULE_FILE}" capacity="${CAPACITY}" || { echo "[FAIL] insmod failed"; exit 1; }
sleep 0.3

FAIL=0

# Kiem tra /dev/sbpipe0 va /dev/sbpipe1 da duoc tao
if [ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ]; then
    echo "[PASS] INIT: /dev/sbpipe0 and /dev/sbpipe1 created"
else
    echo "[FAIL] INIT: /dev/sbpipe0 or /dev/sbpipe1 missing"
    FAIL=1
fi

# Chay chuong trinh test C
./test_sbpipe --stress-sec "${STRESS_SEC}" --capacity "${CAPACITY}" ${EXTRA_ARG}
TEST_RC=$?
if [ "${TEST_RC}" -ne 0 ]; then
    FAIL=1
fi

# TC13: rmmod bi tu choi khi dang mo, go sach sau khi dong
if [ -z "${EXTRA_ARG}" ]; then
    echo "[STEP] TC13: testing rmmod while device is open..."
    sleep 2 < /dev/sbpipe0 &
    HOLDER_PID=$!
    sleep 0.2
    if rmmod "${MOD_NAME}" 2>/dev/null; then
        echo "[FAIL] TC13: rmmod succeeded while /dev/sbpipe0 was still open!"
        FAIL=1
        insmod "./${MODULE_FILE}" capacity="${CAPACITY}" || true
    else
        echo "[PASS] TC13a: rmmod refused while /dev/sbpipe0 is open"
    fi
    wait "${HOLDER_PID}" 2>/dev/null || true
fi

echo "[STEP] Unloading module ${MOD_NAME}..."
if rmmod "${MOD_NAME}"; then
    sleep 0.2
    if [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ]; then
        echo "[PASS] TC13b: rmmod unloaded cleanly and removed device nodes"
    else
        echo "[FAIL] TC13b: device nodes still exist after rmmod!"
        FAIL=1
    fi
else
    echo "[FAIL] TC13b: rmmod failed after all descriptors closed"
    FAIL=1
fi

# TC15: Kiem tra dmesg khong co oops, BUG, WARNING, lockdep
echo "=========================================="
echo "[STEP] TC15: Checking dmesg lines added during test..."
DMESG_NEW=$(dmesg | tail -n +"$((DMESG_START + 1))")
echo "${DMESG_NEW}"
echo "------------------------------------------"

BAD_PATTERNS="Oops|BUG:|WARNING:|Call Trace|sleeping function called from invalid context|possible circular locking|possible recursive locking|inconsistent lock state|INFO: suspicious RCU"
if echo "${DMESG_NEW}" | grep -E -q "${BAD_PATTERNS}"; then
    echo "[FAIL] TC15: dmesg contains kernel error/warning!"
    FAIL=1
else
    echo "[PASS] TC15: dmesg is clean (no oops, BUG, or WARNING)"
fi

echo "=========================================="
if [ "${FAIL}" -eq 0 ]; then
    echo "OVERALL RESULT: PASS (exit 0)"
    exit 0
else
    echo "OVERALL RESULT: FAIL (exit 1)"
    exit 1
fi
