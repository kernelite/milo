<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# Security Policy

## Supported Versions

| Version / Branch | Supported |
| :--- | :--- |
| `main` | Yes |
| Older commits / tags | No |

## Reporting a Vulnerability

**Please do not report security vulnerabilities through public GitHub issues, discussions, or pull requests.**

All security reports are handled directly on GitHub via **Private Vulnerability Reporting**:

1. Navigate to the repository's **Security** tab and click **Report a vulnerability** (or open `https://github.com/kernelite/milo/security/advisories/new`).
2. Fill in the advisory form with the details below to open a private, encrypted thread with the maintainers.

### What to Include
- Description of the vulnerability and security impact (e.g., EL0-to-EL1 privilege escalation, `copy_from_user` / `copy_to_user` boundary bypass, MMU W^X violation, kernel heap/PFA corruption, or denial of service)
- Affected files, subsystems, or commit SHA
- Minimal proof-of-concept (EL0 assembly/C snippet, host test case, or QEMU command)
- Suggested remediation or patch (if available)

### Disclosure & Response Process
- **Acknowledgment:** Within 48 hours via the private GitHub Security Advisory thread.
- **Triage & Remediation:** Maintainers will validate the issue and collaborate with you on a fix in a temporary private fork attached to the advisory.
- **Coordinated Disclosure:** Once patched on `main`, the advisory will be published with credit to the reporter (unless anonymity is requested).