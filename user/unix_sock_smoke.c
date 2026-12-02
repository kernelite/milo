// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 04000
#endif

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 02000000
#endif

static int test_core_syscalls(void) {
    const char* sock_path = "/tmp/shell_unix_core.sock";
    unlink(sock_path);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 3) {
        perror("unix_sock_smoke: socket(listen)");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1U);

    if (bind(listen_fd, (const struct sockaddr*)&addr, sizeof(addr)) != 0) {
        perror("unix_sock_smoke: bind");
        close(listen_fd);
        return 1;
    }

    if (listen(listen_fd, 4) != 0) {
        perror("unix_sock_smoke: listen");
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    int cli_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (cli_fd < 3) {
        perror("unix_sock_smoke: socket(cli)");
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    if (connect(cli_fd, (const struct sockaddr*)&addr, sizeof(addr)) != 0) {
        perror("unix_sock_smoke: connect");
        close(cli_fd);
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    struct sockaddr_un peer_addr;
    socklen_t peer_len = sizeof(peer_addr);
    memset(&peer_addr, 0, sizeof(peer_addr));
    int acc_fd = accept4(listen_fd, (struct sockaddr*)&peer_addr, &peer_len, SOCK_CLOEXEC);
    if (acc_fd < 3) {
        perror("unix_sock_smoke: accept4");
        close(cli_fd);
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    static const char kMsg[] = "milo-el0-unix-smoke";
    const size_t msg_len = sizeof(kMsg) - 1U;
    ssize_t sent = sendto(cli_fd, kMsg, msg_len, MSG_NOSIGNAL, NULL, 0);
    if (sent != (ssize_t)msg_len) {
        perror("unix_sock_smoke: sendto");
        close(acc_fd);
        close(cli_fd);
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    char rx[64];
    memset(rx, 0, sizeof(rx));
    ssize_t recvd = recvfrom(acc_fd, rx, sizeof(rx), 0, NULL, NULL);
    if (recvd != (ssize_t)msg_len || memcmp(rx, kMsg, msg_len) != 0) {
        fprintf(stderr, "unix_sock_smoke: recvfrom mismatch (recvd=%zd)\n", recvd);
        close(acc_fd);
        close(cli_fd);
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    shutdown(acc_fd, SHUT_RDWR);
    close(acc_fd);
    close(cli_fd);
    close(listen_fd);
    unlink(sock_path);

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        perror("unix_sock_smoke: socketpair");
        return 1;
    }
    close(sv[0]);
    close(sv[1]);
    return 0;
}

static int test_fork_exec_echo(void) {
    const char* echo_path = "/tmp/shell_unix_echo.sock";
    unlink(echo_path);

    pid_t srv_pid = fork();
    if (srv_pid < 0) {
        perror("unix_sock_smoke: fork(server)");
        return 1;
    }
    if (srv_pid == 0) {
        char* const srv_argv[] = {"/bin/unix_echo_server", (char*)echo_path, NULL};
        execv("/bin/unix_echo_server", srv_argv);
        _exit(91);
    }

    pid_t cli_pid = fork();
    if (cli_pid < 0) {
        perror("unix_sock_smoke: fork(client)");
        int st = 0;
        waitpid(srv_pid, &st, 0);
        unlink(echo_path);
        return 1;
    }
    if (cli_pid == 0) {
        char* const cli_argv[] = {"/bin/unix_echo_client", (char*)echo_path, "milo-el0-unix-echo",
                                  NULL};
        execv("/bin/unix_echo_client", cli_argv);
        _exit(92);
    }

    int fail = 0;
    for (int i = 0; i < 2; ++i) {
        int wstatus = 0;
        if (waitpid(-1, &wstatus, 0) < 0) {
            perror("unix_sock_smoke: waitpid");
            fail = 1;
            continue;
        }
        if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
            fprintf(stderr, "unix_sock_smoke: child exited abnormally (wstatus=0x%x)\n", wstatus);
            fail = 1;
        }
    }

    unlink(echo_path);
    return fail;
}

int main(void) {
    if (test_core_syscalls() != 0) {
        return 1;
    }
    if (test_fork_exec_echo() != 0) {
        return 1;
    }
    return 0;
}
