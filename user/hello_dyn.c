// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include <stdio.h>

int main(int argc, char** argv) {
    printf("  [EL0 dyn] Dynamic linked C binary OK: argc=%d argv0=%s\n", argc,
           (argc > 0 && argv[0] != NULL) ? argv[0] : "(null)");
    fflush(stdout);
    return 0;
}