<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

## Commitizen Summary
<!-- Format PR title as: <type>(<scope>): <imperative summary>
     Types: feat | fix | refactor | perf | test | build | ci | docs | style | chore | revert
     Scopes: arch | boot | core | ddk | drivers | fs | hal | ipc | loader | mm | process | runtime | shell | syscalls | time | uapi | user | tests | build -->

- **Type:** `feat` / `fix` / `refactor` / `perf` / `test` / `build` / `docs` / `chore`
- **Scope:** `<subsystem>`
- **Related Issues:** Closes #<!-- issue/subissue --> | Part of #<!-- parent epic -->

## What Changed
<!-- Concise explanation of the implementation and architectural rationale. -->
- 
- 

## Breaking Changes
<!-- Describe any ABI, DDK, HAL, or build-target breaking changes and include `BREAKING CHANGE:` in the commit footer. Otherwise leave as None. -->
None

## Verification & Quality Gates
- [ ] `make all` builds cleanly under `aarch64-linux-gnu-g++` (`-std=c++20 -Werror`)
- [ ] `make quality` passes `format-check`, `lint-report` (`clang-tidy`), and `test-host`
- [ ] `make test-host` passes Snitch unit tests under ASan/UBSan with zero PFA/heap leaks
- [ ] Verified in QEMU (`make run`) where applicable

## Checklist
- [ ] PR title and commits follow Conventional Commits / Commitizen specification
- [ ] Changes adhere to freestanding C++20 rules (no exceptions, RTTI, or banned headers)
- [ ] Changes stay strictly within the scope of the linked issue/sub-issue