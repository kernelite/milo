#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Staged stress-testing and soak harness for Milo:
#   - Stage 1 (vm|ipc|signal|vfs|proc|all): EL0 stress_milo workloads on QEMU
#   - Stage 2 (build): Parallel `make -j<jobs>` toolchain build + EL0 proc/VFS stress
#   - Stage 3 (soak): Repeatable bash soak loop with timeout/panic detection & triage logs

set -euo pipefail

STAGE="all"
ITERATIONS=""
INNER_ITERS="32"
JOBS="$(nproc)"
TIMEOUT_SECS="90"
LOG_ROOT="build/stress-logs"
KERNEL_BIN="build/kernel.bin"
INITRD="initrds/busybox.cpio"
DISK_IMG="disk.img"

usage() {
    cat <<EOF
Usage: $0 [options]
  --stage <vm|ipc|signal|vfs|proc|all|build|soak>  Stress stage (default: all)
  --iterations <N>   Outer soak/repeat count (default: 1, or 3 for soak)
  --iters <N>        Inner iterations per stressor (default: 32)
  --jobs <J>         Parallel jobs for proc/build stages (default: nproc)
  --timeout <S>      Per-run timeout in seconds (default: 90)
  --log-dir <DIR>    Output directory for structured logs
  -h, --help         Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --stage) STAGE="$2"; shift 2 ;;
        --iterations) ITERATIONS="$2"; shift 2 ;;
        --iters) INNER_ITERS="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        --timeout) TIMEOUT_SECS="$2"; shift 2 ;;
        --log-dir) LOG_ROOT="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

if [ -z "${ITERATIONS}" ]; then
    if [ "${STAGE}" = "soak" ]; then
        ITERATIONS="3"
    else
        ITERATIONS="1"
    fi
fi

TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
RUN_DIR="${LOG_ROOT}/${TIMESTAMP}-${STAGE}"
mkdir -p "${RUN_DIR}"

GIT_SHA="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
GIT_BRANCH="$(git branch --show-current 2>/dev/null || echo unknown)"

cat > "${RUN_DIR}/metadata.txt" <<EOF
timestamp=${TIMESTAMP}
git_branch=${GIT_BRANCH}
git_sha=${GIT_SHA}
stage=${STAGE}
iterations=${ITERATIONS}
inner_iters=${INNER_ITERS}
jobs=${JOBS}
timeout_secs=${TIMEOUT_SECS}
kernel_bin=${KERNEL_BIN}
initrd=${INITRD}
command=$0 --stage ${STAGE} --iterations ${ITERATIONS} --iters ${INNER_ITERS} --jobs ${JOBS} --timeout ${TIMEOUT_SECS}
EOF

SUMMARY_LOG="${RUN_DIR}/summary.log"
: > "${SUMMARY_LOG}"

classify_failure() {
    local log_file="$1"
    local rc="$2"
    if [ "${rc}" -eq 124 ]; then
        echo "ipc-scheduler (timeout/hang after ${TIMEOUT_SECS}s)"
    elif grep -qE "Data Abort|Instruction Abort|page fault|mmap|mprotect" "${log_file}"; then
        echo "vm-paging"
    elif grep -qE "ENOSYS|ERR_ENOSYS|unimplemented syscall" "${log_file}"; then
        echo "syscall-abi"
    elif grep -qE "PANIC|Unhandled|Kernel panic" "${log_file}"; then
        echo "kernel-panic"
    elif grep -qE "fork|waitpid|execve|vfs|rename|unlink" "${log_file}"; then
        echo "vfs-lifecycle"
    else
        echo "unknown (exit=${rc})"
    fi
}

run_qemu_stress_once() {
    local stress_stage="$1"
    local iter_log="$2"
    local stress_jobs="${JOBS}"
    if [ "${stress_jobs}" -gt 8 ]; then
        stress_jobs=8
    fi

    python3 - "${KERNEL_BIN}" "${INITRD}" "${DISK_IMG}" "${stress_stage}" "${INNER_ITERS}" "${stress_jobs}" "${TIMEOUT_SECS}" "${iter_log}" <<'PYEOF'
import os, pty, select, subprocess, sys, time

kernel, initrd, disk, stage, iters, jobs, timeout_s, log_path = sys.argv[1:]
timeout_s = float(timeout_s)

cmd = [
    "qemu-system-aarch64", "-M", "virt", "-cpu", "cortex-a57", "-m", "256M",
    "-kernel", kernel, "-initrd", initrd,
    "-global", "virtio-mmio.force-legacy=false",
    "-drive", f"file={disk},format=raw,if=none,id=hd0",
    "-device", "virtio-blk-device,drive=hd0",
    "-netdev", "user,id=net0", "-device", "virtio-net-device,netdev=net0",
    "-device", "virtio-gpu-device", "-device", "virtio-keyboard-device",
    "-device", "virtio-tablet-device", "-nographic",
]

master, slave = pty.openpty()
proc = subprocess.Popen(cmd, stdin=slave, stdout=slave, stderr=slave, close_fds=True)
os.close(slave)

buf = bytearray()
sent_sh = False
sent_cmd = False
deadline = time.time() + timeout_s
timed_out = True
stress_cmd = f"/bin/stress_milo --stage {stage} --iters {iters} --jobs {jobs}\n".encode()

while time.time() < deadline:
    r, _, _ = select.select([master], [], [], 0.25)
    if r:
        try:
            chunk = os.read(master, 4096)
        except OSError:
            break
        if not chunk:
            break
        buf.extend(chunk)
        text = buf.decode("utf-8", errors="replace")
        if not sent_sh and "milo>" in text:
            os.write(master, b"sh\n")
            sent_sh = True
        elif sent_sh and not sent_cmd and ("milo-sh$" in text or "#" in text or "$" in text):
            time.sleep(0.2)
            os.write(master, stress_cmd)
            sent_cmd = True
        elif sent_cmd and "[STRESS] summary:" in text:
            # Allow trailing summary line to flush
            time.sleep(0.2)
            while True:
                r2, _, _ = select.select([master], [], [], 0.1)
                if not r2:
                    break
                try:
                    more = os.read(master, 4096)
                    if not more:
                        break
                    buf.extend(more)
                except OSError:
                    break
            timed_out = False
            break

proc.terminate()
try:
    proc.wait(timeout=3)
except subprocess.TimeoutExpired:
    proc.kill()
os.close(master)

with open(log_path, "wb") as f:
    f.write(buf)

decoded = buf.decode("utf-8", errors="replace")
if timed_out:
    sys.exit(124)
if "PANIC" in decoded or "[STRESS][FAIL]" in decoded or "failed=0" not in decoded:
    sys.exit(1)
sys.exit(0)
PYEOF
}

run_build_stress_once() {
    local iter_log="$1"
    {
        echo "[BUILD-STRESS] Running parallel build: make -j${JOBS} all"
        make -j"${JOBS}" all setup-busybox disk.img
    } > "${iter_log}" 2>&1
    local build_rc=$?
    if [ "${build_rc}" -ne 0 ]; then
        return "${build_rc}"
    fi
    local proc_log="${iter_log%.log}-proc.log"
    run_qemu_stress_once "proc" "${proc_log}"
    local qemu_rc=$?
    cat "${proc_log}" >> "${iter_log}"
    return "${qemu_rc}"
}

PASSED_ITERS=0
FAILED_ITERS=0

for iter in $(seq 1 "${ITERATIONS}"); do
    ITER_LOG="${RUN_DIR}/iter-${iter}.log"
    START_TS="$(date +%s)"
    RC=0

    case "${STAGE}" in
        vm|ipc|signal|vfs|proc|all)
            run_qemu_stress_once "${STAGE}" "${ITER_LOG}" || RC=$?
            ;;
        soak)
            run_qemu_stress_once "all" "${ITER_LOG}" || RC=$?
            ;;
        build)
            run_build_stress_once "${ITER_LOG}" || RC=$?
            ;;
        *)
            echo "Invalid stage: ${STAGE}" >&2
            exit 2
            ;;
    esac

    END_TS="$(date +%s)"
    ELAPSED="$((END_TS - START_TS))"

    if [ "${RC}" -eq 0 ]; then
        PASSED_ITERS="$((PASSED_ITERS + 1))"
        printf "[PASS] iter=%d stage=%s duration=%ds log=%s\n" \
            "${iter}" "${STAGE}" "${ELAPSED}" "${ITER_LOG}" | tee -a "${SUMMARY_LOG}"
    else
        FAILED_ITERS="$((FAILED_ITERS + 1))"
        TRIAGE="$(classify_failure "${ITER_LOG}" "${RC}")"
        printf "[FAIL] iter=%d stage=%s rc=%d duration=%ds triage=%s log=%s\n" \
            "${iter}" "${STAGE}" "${RC}" "${ELAPSED}" "${TRIAGE}" "${ITER_LOG}" | tee -a "${SUMMARY_LOG}"
    fi
done

printf "[HARNESS] stage=%s passed=%d failed=%d logs=%s\n" \
    "${STAGE}" "${PASSED_ITERS}" "${FAILED_ITERS}" "${RUN_DIR}" | tee -a "${SUMMARY_LOG}"

if [ "${FAILED_ITERS}" -ne 0 ]; then
    exit 1
fi
