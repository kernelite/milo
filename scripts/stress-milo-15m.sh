#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Time-bounded, 15-minute (900s) full-subsystem microkernel stress suite for
# Milo OS. Replaces all native GCC self-build stress runs with bounded stages
# covering VM/lazy_mm, process/scheduler/IPC/SMP, VFS/block/clock, an
# out-of-tree compiler proxy (-j1/-j4), userspace/Wayland/net/device liveness,
# and a post-run leak/soak gate.

set -euo pipefail

KERNEL_BIN="${KERNEL_BIN:-build/kernel.bin}"
BUSYBOX_INITRD="${BUSYBOX_INITRD:-initrds/busybox.cpio}"
DEBIAN_BASH_INITRD="${DEBIAN_BASH_INITRD:-initrds/debian-bash.cpio}"
DEBIAN_WAYLAND_INITRD="${DEBIAN_WAYLAND_INITRD:-initrds/debian-wayland.cpio}"
DISK_IMG="${DISK_IMG:-disk.img}"
QEMU_MEM="${QEMU_MEM:-512M}"
QEMU_SMP="${QEMU_SMP:-4}"
LOG_ROOT="${LOG_ROOT:-build/stress-logs}"
INNER_ITERS="${INNER_ITERS:-128}"
LEAK_TOLERANCE_KB="${LEAK_TOLERANCE_KB:-8192}"
SCRIPT_PATH="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
SINGLE_STAGE=""
QUICK_MODE=0
SOAK_MODE=1

# Per-stage wall-clock hard caps (seconds) summing to 900s (15m).
# In default soak mode, stages loop inside the same QEMU boot until
# (budget - SOAK_MARGIN_S) has elapsed so memory/VMA/FD leaks accumulate.
BUDGET_PREREQ=60
BUDGET_VM=120
BUDGET_PROC_IPC=180
BUDGET_VFS_CLOCK=150
BUDGET_COMPILER_PROXY=180
BUDGET_LIVENESS=120
BUDGET_LEAK_GATE=150
SOAK_MARGIN_S=20

usage() {
    cat <<EOF
Usage: $0 [options]
  --quick            Use shorter inner iteration counts for fast CI/smoke runs
  --iters <N>        Inner iterations per stress_milo stage (default: 32)
  --smp <N>          QEMU vCPU count for SMP stages (default: 4)
  --mem <SIZE>       QEMU RAM size (default: 512M)
  --log-dir <DIR>    Output root for structured logs (default: build/stress-logs)
  --leak-tol-kb <N>  Allowed MemFree drop across leak gate in KiB (default: 8192)
  -h, --help         Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --quick) QUICK_MODE=1; SOAK_MODE=0; INNER_ITERS=8; shift ;;
        --soak) SOAK_MODE=1; shift ;;
        --run-stage) SINGLE_STAGE="$2"; shift 2 ;;
        --iters) INNER_ITERS="$2"; shift 2 ;;
        --smp) QEMU_SMP="$2"; shift 2 ;;
        --mem) QEMU_MEM="$2"; shift 2 ;;
        --log-dir) LOG_ROOT="$2"; shift 2 ;;
        --leak-tol-kb) LEAK_TOLERANCE_KB="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

ACCEL="tcg"
ACCEL_FLAG="-accel tcg"
if [ -r /dev/kvm ] && [ -w /dev/kvm ] && [ "$(uname -m)" = "aarch64" ]; then
    ACCEL="kvm"
    ACCEL_FLAG="-accel kvm"
fi

TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
RUN_DIR="${LOG_ROOT}/${TIMESTAMP}-15m"
mkdir -p "${RUN_DIR}"

SUMMARY_LOG="${RUN_DIR}/summary.log"
METADATA_FILE="${RUN_DIR}/metadata.txt"
: > "${SUMMARY_LOG}"

GIT_SHA="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
GIT_BRANCH="$(git branch --show-current 2>/dev/null || echo unknown)"
HOST_CPUS="$(nproc 2>/dev/null || echo unknown)"
HOST_MEM_KB="$(awk '/MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null || echo unknown)"
HOST_ARCH="$(uname -m)"
QEMU_BASE_CMD="qemu-system-aarch64 -M virt -cpu cortex-a57 ${ACCEL_FLAG} -smp ${QEMU_SMP} -m ${QEMU_MEM} -kernel ${KERNEL_BIN} -initrd ${BUSYBOX_INITRD} -global virtio-mmio.force-legacy=false -drive file=${DISK_IMG},format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 -netdev user,id=net0 -device virtio-net-device,netdev=net0 -device virtio-gpu-device -device virtio-keyboard-device -device virtio-tablet-device -nographic"

cat > "${METADATA_FILE}" <<EOF
timestamp=${TIMESTAMP}
git_branch=${GIT_BRANCH}
git_sha=${GIT_SHA}
host_arch=${HOST_ARCH}
host_cpus=${HOST_CPUS}
host_mem_kb=${HOST_MEM_KB}
accel=${ACCEL}
qemu_smp=${QEMU_SMP}
qemu_mem=${QEMU_MEM}
inner_iters=${INNER_ITERS}
quick_mode=${QUICK_MODE}
leak_tolerance_kb=${LEAK_TOLERANCE_KB}
qemu_cmd=${QEMU_BASE_CMD}
budgets_s=prereq:${BUDGET_PREREQ},vm:${BUDGET_VM},proc_ipc:${BUDGET_PROC_IPC},vfs_clock:${BUDGET_VFS_CLOCK},compiler_proxy:${BUDGET_COMPILER_PROXY},liveness:${BUDGET_LIVENESS},leak_gate:${BUDGET_LEAK_GATE}
EOF

if [ -z "${SINGLE_STAGE}" ]; then
    mkdir -p "${RUN_DIR}"
    : > "${SUMMARY_LOG}"
    echo "=== Milo 15-Minute Full-Subsystem Stress Suite (${TIMESTAMP}) ===" | tee -a "${SUMMARY_LOG}"
    echo "git=${GIT_BRANCH}@${GIT_SHA} accel=${ACCEL} host=${HOST_ARCH}/${HOST_CPUS}cpus/${HOST_MEM_KB}KiB guest=smp=${QEMU_SMP}/mem=${QEMU_MEM}" | tee -a "${SUMMARY_LOG}"
    echo "qemu_cmd=${QEMU_BASE_CMD}" | tee -a "${SUMMARY_LOG}"
    echo "" | tee -a "${SUMMARY_LOG}"
fi

TOTAL_PASS=0
TOTAL_FAIL=0
SUITE_START="$(date +%s)"

# Helper: run one bounded stage with `timeout -k 15s <budget>`
run_stage() {
    local name="$1"
    local budget="$2"
    local stage_log="${RUN_DIR}/${name}.log"
    local t0 t1 elapsed rc
    t0="$(date +%s)"
    rc=0
    local extra_args=()
    if [ "${SOAK_MODE}" -eq 0 ]; then
        extra_args+=(--quick)
    fi
    timeout -k 15s "${budget}" bash "${SCRIPT_PATH}" \
        --run-stage "${name}" \
        --iters "${INNER_ITERS}" \
        --smp "${QEMU_SMP}" \
        --mem "${QEMU_MEM}" \
        --log-dir "${LOG_ROOT}" \
        --leak-tol-kb "${LEAK_TOLERANCE_KB}" \
        "${extra_args[@]}" \
        > "${stage_log}" 2>&1 || rc=$?
    t1="$(date +%s)"
    elapsed="$((t1 - t0))"

    if [ "${rc}" -eq 0 ]; then
        TOTAL_PASS="$((TOTAL_PASS + 1))"
        printf "[PASS] stage=%s RC=%d ELAPSED=%ds BUDGET=%ds LOG=%s\n" \
            "${name}" "${rc}" "${elapsed}" "${budget}" "${stage_log}" | tee -a "${SUMMARY_LOG}"
    else
        TOTAL_FAIL="$((TOTAL_FAIL + 1))"
        printf "[FAIL] stage=%s RC=%d ELAPSED=%ds BUDGET=%ds LOG=%s\n" \
            "${name}" "${rc}" "${elapsed}" "${budget}" "${stage_log}" | tee -a "${SUMMARY_LOG}"
    fi
    return 0
}

# Helper: run commands inside Milo QEMU shell and wait for sentinel marker.
run_milo_shell_script() {
    local initrd="$1"
    local smp="$2"
    local cmds="$3"
    local sentinel="$4"
    local timeout_s="$5"
    local disk_path="${6:-${DISK_IMG}}"

    python3 - "${KERNEL_BIN}" "${initrd}" "${disk_path}" "${smp}" "${QEMU_MEM}" "${ACCEL}" "${cmds}" "${sentinel}" "${timeout_s}" <<'PYEOF'
import os, pty, select, subprocess, sys, time

kernel, initrd, disk, smp, mem, accel, cmds, sentinel, timeout_s = sys.argv[1:]
timeout_s = float(timeout_s)

cmd = [
    "qemu-system-aarch64", "-M", "virt", "-cpu", "cortex-a57",
    "-accel", accel, "-smp", smp, "-m", mem,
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
sent_cmds = False
deadline = time.time() + timeout_s
found = False

while time.time() < deadline:
    r, _, _ = select.select([master], [], [], 0.25)
    if not r:
        continue
    try:
        chunk = os.read(master, 8192)
    except OSError:
        break
    if not chunk:
        break
    buf.extend(chunk)
    text = buf.decode("utf-8", errors="replace")
    if not sent_cmds and "milo>" in text:
        for line in cmds.splitlines():
            os.write(master, (line + "\n").encode("utf-8"))
            time.sleep(0.15)
        sent_cmds = True
    elif sent_cmds and sentinel in text:
        time.sleep(0.25)
        while True:
            r2, _, _ = select.select([master], [], [], 0.1)
            if not r2:
                break
            try:
                more = os.read(master, 8192)
                if not more:
                    break
                buf.extend(more)
            except OSError:
                break
        found = True
        break

proc.terminate()
try:
    proc.wait(timeout=3)
except subprocess.TimeoutExpired:
    proc.kill()
os.close(master)

decoded = buf.decode("utf-8", errors="replace")
sys.stdout.write(decoded)
sys.stdout.flush()

if not found:
    sys.exit(124)
if "test summary (boot lazy_mm): passed=9 failed=0" not in decoded:
    sys.stderr.write("[ERROR] Missing boot lazy_mm passed=9 failed=0 gate\n")
    sys.exit(1)
if "PANIC" in decoded or "Kernel panic" in decoded:
    sys.stderr.write("[ERROR] Kernel panic detected\n")
    sys.exit(1)
if "[STRESS][FAIL]" in decoded:
    sys.stderr.write("[ERROR] stress_milo reported failure\n")
    sys.exit(1)
if "failed=0" not in decoded:
    sys.stderr.write("[ERROR] Test failure detected\n")
    sys.exit(1)
sys.exit(0)
PYEOF
}

# Stage 00: Prerequisite smoke/boot gates (boot lazy_mm + enter-debian / wayland-0 readiness)
stage_00_prereq() {
    test -f "${KERNEL_BIN}" || { echo "Missing ${KERNEL_BIN}" >&2; return 1; }
    test -f "${BUSYBOX_INITRD}" || { echo "Missing ${BUSYBOX_INITRD}" >&2; return 1; }
    test -f "${DISK_IMG}" || { echo "Missing ${DISK_IMG}" >&2; return 1; }

    echo "[PREREQ] Checking boot lazy_mm gate (passed=9 failed=0)..."
    run_milo_shell_script "${BUSYBOX_INITRD}" "1" "sh
echo PREREQ_OK" "PREREQ_OK" 45

    echo "[PREREQ] Checking enter-debian / wayland-0 readiness assets..."
    if [ -f "${DEBIAN_WAYLAND_INITRD}" ]; then
        cpio -it < "${DEBIAN_WAYLAND_INITRD}" 2>/dev/null | grep -E "enter-debian|wl_compositor|wayland-info" | sort -u || true
    elif [ -f "${DEBIAN_BASH_INITRD}" ]; then
        cpio -it < "${DEBIAN_BASH_INITRD}" 2>/dev/null | grep -E "enter-debian|wl_compositor" | sort -u || true
    else
        echo "[WARN] Neither ${DEBIAN_WAYLAND_INITRD} nor ${DEBIAN_BASH_INITRD} present"
    fi
    return 0
}

# Helper: build a shell loop snippet that runs `body` for `soak_s` seconds inside Milo.
wrap_soak_loop() {
    local soak_s="$1"
    local body="$2"
    if [ "${SOAK_MODE}" -eq 0 ] || [ "${soak_s}" -le 0 ]; then
        printf "%s\n" "${body}"
        return 0
    fi
    cat <<EOF
read UP_START _ < /proc/uptime
START_S=\${UP_START%%.*}
END_S=\$((START_S + ${soak_s}))
WAVE=0
while true; do
    WAVE=\$((WAVE + 1))
    ${body}
    read UP_NOW _ < /proc/uptime
    NOW_S=\${UP_NOW%%.*}
    if [ "\${NOW_S}" -ge "\${END_S}" ]; then
        break
    fi
done
echo WAVES=\${WAVE}
EOF
}

# Stage 01: VM & lazy_mm (2m)
stage_01_vm_lazy_mm() {
    local soak_s="$((BUDGET_VM - SOAK_MARGIN_S))"
    local loop_body cmds
    loop_body="$(wrap_soak_loop "${soak_s}" "/bin/stress_milo --stage vm --iters ${INNER_ITERS}")"
    cmds="test lazy_mm
test vma_mmap
test cow_isolation
sh
${loop_body}
echo VM_STAGE_DONE"
    run_milo_shell_script "${BUSYBOX_INITRD}" "1" "${cmds}" "VM_STAGE_DONE" "$((BUDGET_VM - 5))"
}

# Stage 02: Process, Scheduler, IPC & SMP (3m)
stage_02_proc_sched_ipc() {
    local soak_s="$((BUDGET_PROC_IPC - SOAK_MARGIN_S))"
    local loop_body cmds
    loop_body="$(wrap_soak_loop "${soak_s}" "/bin/stress_milo --stage ipc --iters ${INNER_ITERS} && /bin/stress_milo --stage signal --iters ${INNER_ITERS} && /bin/stress_milo --stage proc --iters ${INNER_ITERS} --jobs 4 && /bin/stress_milo --stage smp --iters ${INNER_ITERS} --jobs 4")"
    cmds="test cpu
sh
${loop_body}
echo PROC_IPC_STAGE_DONE"
    run_milo_shell_script "${BUSYBOX_INITRD}" "${QEMU_SMP}" "${cmds}" "PROC_IPC_STAGE_DONE" "$((BUDGET_PROC_IPC - 5))"
}

# Stage 03: VFS, Block & Clock (2.5m)
stage_03_vfs_block_clock() {
    local host_year soak_s loop_body cmds
    host_year="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    soak_s="$((BUDGET_VFS_CLOCK - SOAK_MARGIN_S))"
    echo "[CLOCK] host_utc=${host_year}"
    loop_body="$(wrap_soak_loop "${soak_s}" "/bin/stress_milo --stage vfs --iters ${INNER_ITERS} && mkdir -p /tmp/milo-vfs-churn && for i in 1 2 3 4 5 6 7 8; do echo \$i > /tmp/milo-vfs-churn/f\$i; done && ls /tmp/milo-vfs-churn | wc -l && rm -rf /tmp/milo-vfs-churn")"
    cmds="sh
echo GUEST_DATE=\$(date -u 2>/dev/null || echo unavailable)
${loop_body}
echo VFS_CLOCK_STAGE_DONE"
    run_milo_shell_script "${BUSYBOX_INITRD}" "1" "${cmds}" "VFS_CLOCK_STAGE_DONE" "$((BUDGET_VFS_CLOCK - 5))"
}

# Stage 04: Compiler Proxy — Serial (-j1) & Parallel (-j4) out-of-tree mini C build (3m)
stage_04_compiler_proxy() {
    local proxy_cc work_dir
    if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
        proxy_cc="aarch64-linux-gnu-gcc"
    elif command -v gcc >/dev/null 2>&1; then
        proxy_cc="gcc"
    else
        proxy_cc="cc"
    fi

    work_dir="$(mktemp -d "${TMPDIR:-/tmp}/milo-compiler-proxy.XXXXXX")"
    trap 'rm -rf "${work_dir}"' RETURN

    echo "[PROXY] cc=${proxy_cc} work_dir=${work_dir}"
    cat > "${work_dir}/Makefile" <<EOF
CC := ${proxy_cc}
CFLAGS := -O2 -Wall -Wextra -Werror
SRCS := mod0.c mod1.c mod2.c mod3.c mod4.c mod5.c mod6.c mod7.c main.c
OBJS := \$(SRCS:.c=.o)

all: mini_proxy

mini_proxy: \$(OBJS)
	\$(CC) \$(CFLAGS) -o \$@ \$(OBJS)

clean:
	rm -f \$(OBJS) mini_proxy
EOF

    for i in 0 1 2 3 4 5 6 7; do
        cat > "${work_dir}/mod${i}.c" <<EOF
#include <stdint.h>
uint64_t mod${i}_fn(uint64_t x) {
    uint64_t acc = x + ${i}ULL;
    for (int k = 0; k < 64; ++k) {
        acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL + (uint64_t)k;
    }
    return acc;
}
EOF
    done

    cat > "${work_dir}/main.c" <<'EOF'
#include <stdint.h>
#include <stdio.h>
extern uint64_t mod0_fn(uint64_t);
extern uint64_t mod1_fn(uint64_t);
extern uint64_t mod2_fn(uint64_t);
extern uint64_t mod3_fn(uint64_t);
extern uint64_t mod4_fn(uint64_t);
extern uint64_t mod5_fn(uint64_t);
extern uint64_t mod6_fn(uint64_t);
extern uint64_t mod7_fn(uint64_t);
int main(void) {
    uint64_t v = 1;
    v = mod0_fn(v) ^ mod1_fn(v) ^ mod2_fn(v) ^ mod3_fn(v)
      ^ mod4_fn(v) ^ mod5_fn(v) ^ mod6_fn(v) ^ mod7_fn(v);
    printf("mini_proxy=0x%llx\n", (unsigned long long)v);
    return 0;
}
EOF

    local deadline waves=0
    deadline="$(( $(date +%s) + BUDGET_COMPILER_PROXY - SOAK_MARGIN_S ))"
    while true; do
        waves="$((waves + 1))"
        make -C "${work_dir}" -j1 clean >/dev/null
        make -C "${work_dir}" -j1 all >/dev/null
        test -x "${work_dir}/mini_proxy"
        make -C "${work_dir}" -j4 clean >/dev/null
        make -C "${work_dir}" -j4 all >/dev/null
        test -x "${work_dir}/mini_proxy"
        if [ "${SOAK_MODE}" -eq 0 ] || [ "$(date +%s)" -ge "${deadline}" ]; then
            break
        fi
    done
    echo "WAVES=${waves}"
    echo "[PROXY] Built mini_proxy cleanly at -j1 and -j4 (${waves} waves)"
}

# Stage 05: Userspace/IPC & Wayland/Net/Device Liveness (2m)
stage_05_liveness() {
    local deadline waves=0
    deadline="$(( $(date +%s) + BUDGET_LIVENESS - SOAK_MARGIN_S ))"
    while true; do
        waves="$((waves + 1))"
        python3 scripts/verify_qemu_microkernel.py --stage debian-bash &&
            python3 scripts/verify_qemu_microkernel.py --stage ext4 &&
            python3 scripts/verify_qemu_microkernel.py --stage smp
        if [ "${SOAK_MODE}" -eq 0 ] || [ "$(date +%s)" -ge "${deadline}" ]; then
            break
        fi
    done
    echo "WAVES=${waves}"
}

# Stage 06: Post-Run Leak & Soak Gate (2.5m)
stage_06_leak_gate() {
    local soak_s="$((BUDGET_LEAK_GATE - SOAK_MARGIN_S))"
    local loop_body cmds
    loop_body="$(wrap_soak_loop "${soak_s}" "/bin/stress_milo --stage all --iters ${INNER_ITERS} --jobs 4")"
    cmds="sh
echo PRE_MEM_BEGIN
cat /proc/meminfo 2>/dev/null || true
echo PRE_MEM_END
echo PRE_FDCOUNT=\$(ls /proc/self/fd 2>/dev/null | wc -l)
${loop_body}
echo POST_MEM_BEGIN
cat /proc/meminfo 2>/dev/null || true
echo POST_MEM_END
echo POST_FDCOUNT=\$(ls /proc/self/fd 2>/dev/null | wc -l)
echo LEAK_GATE_DONE"
    run_milo_shell_script "${BUSYBOX_INITRD}" "${QEMU_SMP}" "${cmds}" "LEAK_GATE_DONE" "$((BUDGET_LEAK_GATE - 5))"
}

if [ -n "${SINGLE_STAGE}" ]; then
    case "${SINGLE_STAGE}" in
        00-prereq) stage_00_prereq ;;
        01-vm-lazy-mm) stage_01_vm_lazy_mm ;;
        02-proc-sched-ipc) stage_02_proc_sched_ipc ;;
        03-vfs-block-clock) stage_03_vfs_block_clock ;;
        04-compiler-proxy) stage_04_compiler_proxy ;;
        05-userspace-liveness) stage_05_liveness ;;
        06-leak-soak-gate) stage_06_leak_gate ;;
        *) echo "Unknown stage: ${SINGLE_STAGE}" >&2; exit 2 ;;
    esac
    exit $?
fi

cat > "${METADATA_FILE}" <<EOF
timestamp=${TIMESTAMP}
git_branch=${GIT_BRANCH}
git_sha=${GIT_SHA}
host_arch=${HOST_ARCH}
host_cpus=${HOST_CPUS}
host_mem_kb=${HOST_MEM_KB}
accel=${ACCEL}
qemu_smp=${QEMU_SMP}
qemu_mem=${QEMU_MEM}
inner_iters=${INNER_ITERS}
quick_mode=${QUICK_MODE}
leak_tolerance_kb=${LEAK_TOLERANCE_KB}
qemu_cmd=${QEMU_BASE_CMD}
budgets_s=prereq:${BUDGET_PREREQ},vm:${BUDGET_VM},proc_ipc:${BUDGET_PROC_IPC},vfs_clock:${BUDGET_VFS_CLOCK},compiler_proxy:${BUDGET_COMPILER_PROXY},liveness:${BUDGET_LIVENESS},leak_gate:${BUDGET_LEAK_GATE}
EOF

run_stage "00-prereq" "${BUDGET_PREREQ}"
run_stage "01-vm-lazy-mm" "${BUDGET_VM}"
run_stage "02-proc-sched-ipc" "${BUDGET_PROC_IPC}"
run_stage "03-vfs-block-clock" "${BUDGET_VFS_CLOCK}"
run_stage "04-compiler-proxy" "${BUDGET_COMPILER_PROXY}"
run_stage "05-userspace-liveness" "${BUDGET_LIVENESS}"
run_stage "06-leak-soak-gate" "${BUDGET_LEAK_GATE}"

# Parse pre/post resource deltas and global panic/abort/prof counters
LEAK_LOG="${RUN_DIR}/06-leak-soak-gate.log"
PRE_MEMFREE="$(awk '/^PRE_MEM_BEGIN/{f=1;next} /^PRE_MEM_END/{f=0} f && /^MemFree:/{print $2}' "${LEAK_LOG}" 2>/dev/null | tr -d '\r' | tail -n1)"
POST_MEMFREE="$(awk '/^POST_MEM_BEGIN/{f=1;next} /^POST_MEM_END/{f=0} f && /^MemFree:/{print $2}' "${LEAK_LOG}" 2>/dev/null | tr -d '\r' | tail -n1)"
PRE_FDCOUNT="$({ grep -oE 'PRE_FDCOUNT=[0-9]+' "${LEAK_LOG}" 2>/dev/null || true; } | tail -n1 | cut -d= -f2)"
POST_FDCOUNT="$({ grep -oE 'POST_FDCOUNT=[0-9]+' "${LEAK_LOG}" 2>/dev/null || true; } | tail -n1 | cut -d= -f2)"
PRE_MEMFREE="${PRE_MEMFREE:-0}"
POST_MEMFREE="${POST_MEMFREE:-0}"
PRE_FDCOUNT="${PRE_FDCOUNT:-0}"
POST_FDCOUNT="${POST_FDCOUNT:-0}"
MEM_DELTA_KB="$((POST_MEMFREE - PRE_MEMFREE))"
FD_DELTA="$((POST_FDCOUNT - PRE_FDCOUNT))"

PANIC_COUNT="$({ grep -rhE 'PANIC|Kernel panic' "${RUN_DIR}"/*.log 2>/dev/null || true; } | wc -l | tr -d '[:space:]')"
ABORT_COUNT="$({ grep -rhE 'Data Abort|Instruction Abort|Terminating faulting EL0' "${RUN_DIR}"/*.log 2>/dev/null || true; } | wc -l | tr -d '[:space:]')"
PROF_COUNT="$({ grep -rhF '[INFO][prof]' "${RUN_DIR}"/*.log 2>/dev/null || true; } | wc -l | tr -d '[:space:]')"
CLOCK_SKEW_COUNT="$({ grep -rhiF 'Clock skew' "${RUN_DIR}"/*.log 2>/dev/null || true; } | wc -l | tr -d '[:space:]')"

LEAK_STATUS="PASS"
if [ "${MEM_DELTA_KB}" -lt "-${LEAK_TOLERANCE_KB}" ]; then
    LEAK_STATUS="FAIL"
    TOTAL_FAIL="$((TOTAL_FAIL + 1))"
fi
if [ "${PANIC_COUNT}" -ne 0 ]; then
    TOTAL_FAIL="$((TOTAL_FAIL + 1))"
fi

SUITE_END="$(date +%s)"
SUITE_ELAPSED="$((SUITE_END - SUITE_START))"

cat >> "${SUMMARY_LOG}" <<EOF

=== Resource Delta & Diagnostic Summary ===
| Metric | Pre | Post | Delta | Status |
| :--- | ---: | ---: | ---: | :--- |
| MemFree (KiB) | ${PRE_MEMFREE} | ${POST_MEMFREE} | ${MEM_DELTA_KB} | ${LEAK_STATUS} (tol=-${LEAK_TOLERANCE_KB} KiB) |
| Open FDs (self) | ${PRE_FDCOUNT} | ${POST_FDCOUNT} | ${FD_DELTA} | INFO |

Counters across all stage logs:
- panic_count=${PANIC_COUNT}
- abort_count=${ABORT_COUNT}
- prof_count=${PROF_COUNT}
- clock_skew_warnings=${CLOCK_SKEW_COUNT}

[STRESS-15M] passed=${TOTAL_PASS} failed=${TOTAL_FAIL} elapsed=${SUITE_ELAPSED}s logs=${RUN_DIR}
EOF

cat "${SUMMARY_LOG}" | tail -n 16

if [ "${TOTAL_FAIL}" -ne 0 ]; then
    exit 1
fi
exit 0
