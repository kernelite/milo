<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

## name: issue-triage-and-refinement
description: Triage and refine raw problem descriptions into structured \[EPIC\], \[ISSUE\], and \[SUBISSUE #n\] work items for the milo AArch64 freestanding C++20 kernel repository.

# Issue Triage & Refinement Skill

Use this workflow when triaging or refining raw problem statements, bug reports, or engineering tasks for the **milo** AArch64 microkernel codebase into structured work items aligned with `.github/ISSUE_TEMPLATE/01_epic.yml`, `02_issue.yml`, `03_subissue.yml`, and `.github/PULL_REQUEST_TEMPLATE.md`.

## 1. Hierarchy Levels & Visual Markers

Always prefix titles with the exact hierarchy badge and maintain parent/child relationships:

* **Epic (`[EPIC] <Title>`)**: Multi-stage subsystem bring-up, cross-cutting architectural refactor, or multi-PR initiative spanning multiple stages or subsystems. Lists ordered child `[ISSUE]` or `[SUBISSUE #n]` stages and dependencies; has no parent. Aligns with `.github/ISSUE_TEMPLATE/01_epic.yml` (`labels: ["epic"]`).

* **Issue (`[ISSUE] <Title>`)**: Standalone feature, bug fix, refactor, or scoped deliverable with a single cohesive objective. May link a `Parent Epic` (`#<id>`) and may split into ordered `[SUBISSUE #1..#k]` when oversized. Aligns with `.github/ISSUE_TEMPLATE/02_issue.yml` (`labels: ["enhancement"]`).

* **Subissue (`[SUBISSUE #n] <Title>`)**: Atomic, single-PR slice (`#1`, `#2`, ...) with isolated deliverables and explicit prerequisite ordering. Links a required `Parent Issue / Epic` (`#<id>`) and optional `Prerequisite Sub-Issue` (`#<id>` or `#(n-1)`). Aligns with `.github/ISSUE_TEMPLATE/03_subissue.yml` (`labels: ["subissue"]`).

## 2. Deterministic Split Verdict Rule (`/refine-original`)

Before listing subissues, state an **unambiguous binary verdict** (**SPLIT** or **DO NOT SPLIT**) and concise rationale:

* Choose **SPLIT** if **any** of the following apply:

  * The change crosses distinct subsystems or architectural layers (for example `kernel/uapi/` ABI structs + `kernel/mm/` or `kernel/fs/` + `kernel/syscalls/` + `tests/host/` and `kernel/shell/tests/`).

  * It introduces new structures, contracts, or interfaces that downstream steps build upon (order subissues foundation-first: types/UAPI/HAL/VFS/MM contracts, then core logic/syscalls, then tests and integration).

  * Keeping everything in one PR would mix unrelated failure modes, leave half-wired states, or make review/verification unmanageable.

* Choose **DO NOT SPLIT** only if **all** of the following apply:

  * The change is contained within a single subsystem/layer or a tightly coupled pair (such as a driver/helper and its direct unit test).

  * The full deliverable can land safely and atomically in one PR with no intermediate broken states.

  * No sequential sub-steps with distinct prerequisites are needed.

When splitting, emit ordered `[SUBISSUE #1]`, `[SUBISSUE #2]`, ... with clear scope boundaries and dependencies.

## 3. Required Sections & Single-Subissue Scoping (`/refine-sub #n`)

Every refined specification must include:

1. **Title** with `[EPIC]`, `[ISSUE]`, or `[SUBISSUE #n]` prefix.

2. **Problem / Objective Statement** describing the current gap or defect and target outcome.

3. **Scope & Technical Touchpoints** listing `In Scope`, exact repository paths/symbols grounded in provided context, and `Out of Scope`.

4. **Prerequisites / Dependencies** citing parent `[EPIC]`/`[ISSUE]`, prior `[SUBISSUE #k]`, or blocking items (or `None`).

5. **Acceptance Criteria** combining functional behavior checks with repository verification gates.

6. **Edge Cases & Failure Modes** covering boundary inputs, negative errno/error handling, refcount/PFA/heap cleanup, and IRQ/MMU/concurrency invariants.

When running `/refine-sub #n`:

* Scope the specification strictly to subissue `#n`. Do not write full specs for `#(n+1)` or unrelated subissues.

* Reference prior subissues only as prerequisites/dependencies, and flag any unuploaded files or missing context needed to execute `#n` (up to 10 paths).

## 4. Repository Invariants & Verification Gates

Ground every touchpoint, symbol, and criterion in actual repository files and constraints:

* **Freestanding AArch64 C++20**: Target `-std=c++20 -ffreestanding -fno-exceptions -fno-rtti` (plus `-fno-use-cxa-atexit`, `-fno-threadsafe-statics`, `-Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference` on `aarch64-linux-gnu-g++` and `-DHOST_TEST` with ASan/UBSan on host `g++` per `Makefile`). Do not assume hosted exceptions or RTTI.

* **Style & ABI Invariants**: Use `final` classes, `private` `m_*` fields, RAII guards/handles (`Kernel::Sync::IrqGuard`, `Kernel::FS::RefPtr<T>`, move-only wrappers), and `extern "C"` standard-layout/trivial UAPI structs in `kernel/uapi/` validated by `static_assert`.

* **Grounding Rule**: Only cite file paths, classes, functions, enums, or constants present in uploaded context or build manifests (`Makefile`, `kernel/kernel.mk`, `arch/aarch64-linux-gnu/arch.mk`). Never guess unuploaded file contents or invent APIs.

* **Verification Gates**:

  * `make all` (builds AArch64 kernel and initrd)

  * `make test-host` (runs Snitch host unit tests under ASan/UBSan + gcovr reports)

  * `make quality` (`format-check`, `license-check`, `lint-report` via `scripts/generate_quality_report.py`, and `test-host`)

  * `make commit` (runs `quality` and sets `MILO_MAKE_COMMIT=1` for `.githooks/pre-commit`)

## 5. Worked Example (`/refine-original`)

```
### Split Verdict: SPLIT
**Rationale:** Adding `O_CLOEXEC` / `FD_CLOEXEC` enforcement across file descriptors, sockets, and `execve` spans UAPI/FD flags (`kernel/uapi/fs.hpp`, `kernel/process/FdTable.hpp`, `kernel/process/FileDescriptor.hpp`), syscall entry points (`kernel/syscalls/FileSyscalls.cpp`, `kernel/syscalls/SocketSyscalls.cpp`, `kernel/syscalls/ProcessSyscalls.cpp`), and host/shell tests (`tests/host/`, `kernel/shell/tests/`). Splitting into ordered subissues keeps each PR atomic and independently verifiable.

---

### [ISSUE] Enforce FD_CLOEXEC Across File, Socket, and Execve Paths

#### Problem / Objective Statement
File descriptors can carry `FD_FLAG_CLOEXEC` (`Kernel::Process::FD_FLAG_CLOEXEC`), and `FdTable::close_cloexec()` exists, but `openat` (`O_CLOEXEC`) and `execve` descriptor teardown paths need consistent handling and regression tests across regular files, pipes, and `AF_UNIX` sockets.

#### Scope & Technical Touchpoints
* **In Scope:**
  * `kernel/uapi/fs.hpp` (`O_CLOEXEC`, `F_DUPFD_CLOEXEC`, `FD_CLOEXEC_BIT`)
  * `kernel/process/FileDescriptor.hpp` & `kernel/process/FdTable.cpp` (`FD_FLAG_CLOEXEC`, `dup_slot`, `close_cloexec`)
  * `kernel/syscalls/FileSyscalls.cpp` (`sys_openat`, `sys_dup3`, `sys_fcntl`) & `kernel/syscalls/SocketSyscalls.cpp` (`sys_socket`, `sys_socketpair`, `sys_accept4`)
  * `kernel/syscalls/ProcessSyscalls.cpp` (`sys_execve` calling `proc->fds().close_cloexec()`)
  * `tests/host/socket_syscall_test.cpp` and `kernel/shell/tests/`
* **Out of Scope:**
  * Modifying `.github/ISSUE_TEMPLATE/*.yml` or `.githooks/pre-commit`
  * Implementing non-`AF_UNIX` socket families or unrelated syscalls

#### Prerequisites / Dependencies
* **Parent Epic:** None
* **Blocked By / Dependencies:** None

#### Proposed Subissues
1. `[SUBISSUE #1] Verify and Harden FD_CLOEXEC Flag Propagation in FdTable and Syscalls` (Deps: None)
2. `[SUBISSUE #2] Verify Close-on-Exec Teardown During sys_execve Without Leaking Shared Files` (Deps: `[SUBISSUE #1]`)
3. `[SUBISSUE #3] Add Host and Kernel Shell Regression Tests for CLOEXEC Lifecycle` (Deps: `[SUBISSUE #2]`)

#### Acceptance Criteria
- [ ] `FD_CLOEXEC` / `O_CLOEXEC` / `SOCK_CLOEXEC` propagate accurately on open, dup, accept4, and `fcntl(F_GETFD/F_SETFD)`.
- [ ] `sys_execve` closes descriptors marked `FD_FLAG_CLOEXEC` while preserving non-cloexec descriptors and underlying `File`/`Inode` reference counts.
- [ ] `make all` and `make quality` (`format-check`, `license-check`, `lint-report`, `test-host`) pass with zero warnings or ASan/UBSan/PFA leaks.

#### Edge Cases & Failure Modes
* Duplicating a `CLOEXEC` descriptor via `dup` or `dup3` without `O_CLOEXEC` must clear `FD_FLAG_CLOEXEC` on the new slot while keeping the source slot intact.
* Closing a `CLOEXEC` pipe or `AF_UNIX` socket during `execve` when another process or FD still holds a reference must decrement refcounts cleanly without premature teardown or leaks.
* Invalid or out-of-range `fcntl` commands or flags must return negated errno (`-EINVAL` / `-EBADF`) without mutating descriptor state.

---

### [SUBISSUE #1] Verify and Harden FD_CLOEXEC Flag Propagation in FdTable and Syscalls

#### Problem / Objective Statement
Ensure `FD_FLAG_CLOEXEC` is consistently set, queried, cleared on non-cloexec `dup`/`dup3`, and preserved on `fcntl(F_DUPFD_CLOEXEC)` across `FdTable`, `FileSyscalls.cpp`, and `SocketSyscalls.cpp`.

#### Scope & Technical Touchpoints
* **In Scope:**
  * `kernel/process/FileDescriptor.hpp`
  * `kernel/process/FdTable.cpp` & `kernel/process/FdTable.hpp`
  * `kernel/syscalls/FileSyscalls.cpp` (`sys_openat`, `sys_dup`, `sys_dup3`, `sys_fcntl`)
  * `kernel/syscalls/SocketSyscalls.cpp` (`sys_socket`, `sys_socketpair`, `sys_accept4`)
* **Out of Scope:**
  * `sys_execve` changes (`[SUBISSUE #2]`) and new test suites (`[SUBISSUE #3]`)

#### Prerequisites / Dependencies
* **Parent Issue:** `[ISSUE] Enforce FD_CLOEXEC Across File, Socket, and Execve Paths`
* **Prerequisite Sub-Issue:** None

#### Acceptance Criteria
- [ ] `F_GETFD` returns `FD_CLOEXEC_BIT` (`1`) when set and `0` when clear; `F_SETFD` updates only `FD_FLAG_CLOEXEC`.
- [ ] `dup` and `dup3` (without `O_CLOEXEC`) clear `FD_FLAG_CLOEXEC` on the destination descriptor; `F_DUPFD_CLOEXEC` sets it.
- [ ] `make all` and `make quality` pass cleanly.

#### Edge Cases & Failure Modes
* `dup3(oldfd, newfd, flags)` when `oldfd == newfd` or `flags` has unsupported bits must return `-EINVAL` (`ERR_EINVAL`) without modifying `oldfd`.
* `sys_openat` with `O_CLOEXEC` on a failed open must not leak an allocated FD slot or `Kernel::FS::File`.
* `sys_accept4` with `SOCK_CLOEXEC` must set `FD_FLAG_CLOEXEC` on the accepted socket FD without altering the listening socket FD.

```