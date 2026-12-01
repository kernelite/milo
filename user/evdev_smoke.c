// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* AArch64 Linux O_NONBLOCK is 04000; use <fcntl.h> O_NONBLOCK when available. */
#ifndef O_NONBLOCK
#define O_NONBLOCK 04000
#endif

static int g_failures = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "[FAIL] %s (errno=%d: %s)\n", (msg), errno, strerror(errno));          \
            g_failures++;                                                                          \
        } else {                                                                                   \
            printf("[PASS] %s\n", (msg));                                                          \
        }                                                                                          \
    } while (0)

static void test_device(const char* path) {
    printf("\n=== Testing %s ===\n", path);

    int fd = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(fd >= 0, "open() with O_RDONLY | O_NONBLOCK succeeds");
    if (fd < 0) {
        return;
    }

    /* 1. Poll on empty queue should not hang and should report no POLLIN yet */
    struct pollfd pfd = {
        .fd = fd,
        .events = POLLIN,
        .revents = 0,
    };
    int prc = poll(&pfd, 1, 0);
    CHECK(prc >= 0, "poll() with 0ms timeout returns non-negative");
    if (prc == 0) {
        CHECK((pfd.revents & POLLIN) == 0, "poll() reports no POLLIN when queue is empty");
    } else {
        printf("  info: poll() reported revents=0x%x (events already queued)\n",
               (unsigned)pfd.revents);
    }

    /* 2. Short read (< sizeof(struct input_event) = 24 bytes) should fail with EINVAL */
    uint8_t short_buf[8];
    errno = 0;
    ssize_t short_rc = read(fd, short_buf, sizeof(short_buf));
    CHECK(short_rc == -1 && errno == EINVAL,
          "read() with count < sizeof(struct input_event) returns -1 / EINVAL");

    /* 3. Query EV_VERSION */
    int version = 0;
    errno = 0;
    int irc = ioctl(fd, EVIOCGVERSION, &version);
    CHECK(irc == 0, "ioctl(EVIOCGVERSION) succeeds");
    printf("  EV_VERSION = 0x%x (kernel=0x%x)\n", (unsigned)version, (unsigned)EV_VERSION);

    /* 4. Query device IDs */
    struct input_id dev_id;
    memset(&dev_id, 0, sizeof(dev_id));
    errno = 0;
    irc = ioctl(fd, EVIOCGID, &dev_id);
    CHECK(irc == 0, "ioctl(EVIOCGID) succeeds");
    printf("  id: bustype=0x%04x vendor=0x%04x product=0x%04x version=0x%04x\n", dev_id.bustype,
           dev_id.vendor, dev_id.product, dev_id.version);

    /* 5. Query device name */
    char name[128];
    memset(name, 0, sizeof(name));
    errno = 0;
    int name_rc = ioctl(fd, EVIOCGNAME(sizeof(name)), name);
    CHECK(name_rc > 0, "ioctl(EVIOCGNAME) returns positive byte count");
    name[sizeof(name) - 1] = '\0';
    printf("  name: '%s' (rc=%d)\n", name, name_rc);

    /* 6. Query supported event type bitmap (ev_type = 0) */
    uint8_t ev_bits[16];
    memset(ev_bits, 0, sizeof(ev_bits));
    errno = 0;
    int bit_rc = ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits);
    CHECK(bit_rc > 0, "ioctl(EVIOCGBIT(0)) returns positive byte count");
    printf("  ev_bits[0..3] = 0x%02x 0x%02x 0x%02x 0x%02x (rc=%d)\n", ev_bits[0], ev_bits[1],
           ev_bits[2], ev_bits[3], bit_rc);

    /* 7. Query ABS_X / ABS_Y if EV_ABS bit is set */
    int has_abs = (ev_bits[EV_ABS / 8] & (uint8_t)(1U << (EV_ABS % 8))) != 0;
    if (has_abs) {
        struct input_absinfo abs_x;
        memset(&abs_x, 0, sizeof(abs_x));
        irc = ioctl(fd, EVIOCGABS(ABS_X), &abs_x);
        CHECK(irc == 0, "ioctl(EVIOCGABS(ABS_X)) succeeds");
        printf("  ABS_X: val=%d min=%d max=%d fuzz=%d flat=%d res=%d\n", abs_x.value, abs_x.minimum,
               abs_x.maximum, abs_x.fuzz, abs_x.flat, abs_x.resolution);
    } else {
        printf("  EV_ABS not advertised on %s; skipping EVIOCGABS(ABS_X)\n", path);
    }

    /* 8. Drain any available events or confirm EAGAIN on empty non-blocking read */
    struct input_event ev_batch[4];
    errno = 0;
    ssize_t rrc = read(fd, ev_batch, sizeof(ev_batch));
    if (rrc < 0) {
        CHECK(errno == EAGAIN || errno == EWOULDBLOCK,
              "empty non-blocking read() fails with EAGAIN");
    } else {
        CHECK((size_t)rrc % sizeof(struct input_event) == 0,
              "read() returns an exact multiple of sizeof(struct input_event)");
        size_t count = (size_t)rrc / sizeof(struct input_event);
        printf("  read %zu event(s) (%zd bytes):\n", count, rrc);
        for (size_t i = 0; i < count; i++) {
            printf("    [%zu] type=%u code=%u value=%d (t=%lld.%06lld)\n", i,
                   (unsigned)ev_batch[i].type, (unsigned)ev_batch[i].code, ev_batch[i].value,
                   (long long)ev_batch[i].input_event_sec, (long long)ev_batch[i].input_event_usec);
        }
    }

    CHECK(close(fd) == 0, "close() succeeds");
}

int main(void) {
    printf("sizeof(struct input_event) = %zu\n", sizeof(struct input_event));
    test_device("/dev/input/event0");
    test_device("/dev/input/event1");

    printf("\nSummary: %d failure(s)\n", g_failures);
    return (g_failures == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}