#define _GNU_SOURCE 1
#include "vein_session_udev.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void test_socketpair_and_fd_io(void) {
    int32_t a = -1, b = -1;
    CHECK(vein_seat_socketpair_unix(NULL, &b) == -EINVAL);
    CHECK(vein_seat_socketpair_unix(&a, NULL) == -EINVAL);
    CHECK(vein_seat_socketpair_unix(&a, &b) == 0);
    CHECK(a >= 0 && b >= 0 && a != b);

    for (int i = 0; i < 2; i++) {
        int fd = i == 0 ? a : b;
        int fl = fcntl(fd, F_GETFL);
        int fdfl = fcntl(fd, F_GETFD);
        CHECK(fl >= 0 && (fl & O_NONBLOCK) != 0);
        CHECK(fdfl >= 0 && (fdfl & FD_CLOEXEC) != 0);
    }

    uint8_t buf[4096];
    // Empty nonblocking read -> EAGAIN -> 0.
    CHECK(vein_seat_fd_read(a, buf, sizeof(buf)) == 0);
    // Invalid arguments.
    CHECK(vein_seat_fd_read(-1, buf, sizeof(buf)) == -EINVAL);
    CHECK(vein_seat_fd_read(a, NULL, 16) == -EINVAL);
    CHECK(vein_seat_fd_write(-1, buf, 1) == -EINVAL);
    CHECK(vein_seat_fd_write(a, NULL, 1) == -EINVAL);
    // Zero-length calls never crash and leave descriptors usable.
    int32_t zr = vein_seat_fd_read(a, NULL, 0);
    CHECK(zr <= 0); // Linux recv(len=0) yields 0 which fd_read maps to -EPIPE (or 0)
    int32_t zw = vein_seat_fd_write(b, NULL, 0);
    CHECK(zw >= 0);
    vein_seat_fd_close(-1);

    const uint8_t msg[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02 };
    CHECK(vein_seat_fd_write(b, msg, sizeof(msg)) == (int32_t)sizeof(msg));
    uint8_t rbuf[16] = {0};
    CHECK(vein_seat_fd_read(a, rbuf, sizeof(rbuf)) == (int32_t)sizeof(msg));
    CHECK(memcmp(rbuf, msg, sizeof(msg)) == 0);
    CHECK(vein_seat_fd_read(a, buf, sizeof(buf)) == 0); // EAGAIN again after drain

    // Write saturation: fill socket until EAGAIN (reported as 0), then verify peer drains.
    int sndbuf = 8192;
    CHECK(setsockopt(b, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) == 0);
    size_t total_written = 0;
    int hit_eagain = 0;
    uint8_t block[2048];
    memset(block, 0x5A, sizeof(block));
    for (int i = 0; i < 2000; i++) {
        int32_t wn = vein_seat_fd_write(b, block, sizeof(block));
        if (wn == 0) {
            hit_eagain = 1;
            break;
        }
        CHECK(wn == (int32_t)sizeof(block));
        total_written += (size_t)wn;
    }
    CHECK(hit_eagain && total_written > 0);
    size_t total_read = 0;
    for (int i = 0; i < 2000 && total_read < total_written; i++) {
        int32_t rn = vein_seat_fd_read(a, buf, sizeof(buf));
        if (rn <= 0) continue;
        total_read += (size_t)rn;
    }
    CHECK(total_read == total_written);

    // Peer EOF yields -EPIPE on read.
    CHECK(vein_seat_fd_write(b, msg, 3) == 3);
    vein_seat_fd_close(b);
    b = -1;
    CHECK(vein_seat_fd_read(a, buf, sizeof(buf)) == 3); // buffered bytes read first
    CHECK(vein_seat_fd_read(a, buf, sizeof(buf)) == -EPIPE); // then EOF
    vein_seat_fd_close(a);

    // Write after peer close -> -EPIPE via MSG_NOSIGNAL (no SIGPIPE process death).
    CHECK(vein_seat_socketpair_unix(&a, &b) == 0);
    vein_seat_fd_close(b);
    b = -1;
    int got_epipe = 0;
    for (int i = 0; i < 4; i++) {
        int32_t wn = vein_seat_fd_write(a, msg, sizeof(msg));
        if (wn == -EPIPE) { got_epipe = 1; break; }
    }
    CHECK(got_epipe);
    CHECK(vein_seat_fd_read(a, buf, sizeof(buf)) == -EPIPE);
    vein_seat_fd_close(a);
}

static void check_invalid_seat_id(uint64_t sid) {
    VeinSeatEvent ev;
    uint8_t name[64];
    int32_t outfd = -1;
    CHECK(vein_seat_get_fd(sid) == -1);
    CHECK(vein_seat_dispatch(sid, 0) == -1);
    CHECK(vein_seat_switch_session(sid, 1) == -1);
    CHECK(vein_seat_pop_event(sid, &ev) == -1);
    CHECK(vein_seat_pop_event(sid, NULL) == -1);
    CHECK(vein_seat_name(sid, name, sizeof(name)) == -1);
    CHECK(vein_seat_name(sid, NULL, 0) == -1);
    CHECK(vein_seat_is_active(sid) == 0);
    CHECK(vein_seat_open_device(sid, "/dev/null", &outfd) == -EINVAL);
    CHECK(vein_seat_open_device(sid, NULL, &outfd) == -EINVAL);
    CHECK(vein_seat_open_device(sid, "/dev/null", NULL) == -EINVAL);
    CHECK(vein_seat_close_device(sid, 0) == -EINVAL);
    CHECK(vein_seat_open_restricted_internal(sid, "/dev/null", &outfd, NULL) == -EINVAL);
    CHECK(vein_seat_close_restricted_internal(sid, 0) == -EINVAL);
    vein_seat_close(sid); // must be a safe no-op
}

static void test_seat_handles_and_stale_reopen(void) {
    check_invalid_seat_id(0);
    check_invalid_seat_id(17);
    check_invalid_seat_id(999999);
    check_invalid_seat_id(UINT64_MAX);

    uint64_t s1 = vein_seat_open(); // 0 when seatd/logind unavailable in test environment
    if (s1 != 0) {
        CHECK(vein_seat_pop_event(s1, NULL) == -1);
        CHECK(vein_seat_name(s1, NULL, 0) == -1);
        VeinSeatEvent ev;
        CHECK(vein_seat_pop_event(s1, &ev) >= 0);
        vein_seat_close(s1);
        // Stale seat_id immediately after close is rejected.
        CHECK(vein_seat_get_fd(s1) == -1);
        CHECK(vein_seat_dispatch(s1, 0) == -1);
        CHECK(vein_seat_switch_session(s1, 0) == -1);
        CHECK(vein_seat_pop_event(s1, &ev) == -1);
        CHECK(vein_seat_is_active(s1) == 0);

        uint64_t s2 = vein_seat_open();
        if (s2 != 0 && s2 != s1) {
            // Generation-tagged handles: old handle stays invalid after reopen.
            CHECK(vein_seat_get_fd(s1) == -1);
            CHECK(vein_seat_pop_event(s1, &ev) == -1);
            CHECK(vein_seat_switch_session(s1, 0) == -1);
        }
        if (s2 != 0) vein_seat_close(s2);
        vein_seat_close(s1); // repeated close is safe
    } else {
        // Without a seat backend, repeated open/close cycles must not allocate or crash.
        for (int i = 0; i < 32; i++) {
            uint64_t s = vein_seat_open();
            if (s != 0) vein_seat_close(s);
            else CHECK(vein_seat_get_fd(1) == -1);
        }
    }
}

static void test_udev_enum_and_monitors(void) {
    VeinUdevDevice devs[16];
    memset(devs, 0xFF, sizeof(devs));
    // Zero/NULL output combinations are safe and return 0 without touching memory.
    CHECK(vein_udev_enum_drm(NULL, 0) == 0);
    CHECK(vein_udev_enum_drm(NULL, 8) == 0);
    CHECK(vein_udev_enum_drm(devs, 0) == 0);
    CHECK(vein_udev_enum_input(NULL, 0) == 0);
    CHECK(vein_udev_enum_input(NULL, 8) == 0);
    CHECK(vein_udev_enum_input(devs, 0) == 0);
    CHECK(devs[0].kind == 0xFFFFFFFFu); // untouched

    int32_t n = vein_udev_enum_drm(devs, 16);
    CHECK(n >= 0 && n <= 16);
    for (int32_t i = 0; i < n; i++) {
        CHECK(devs[i].kind == VEIN_UDEV_DEV_DRM);
        CHECK(memchr(devs[i].devnode, '\0', sizeof(devs[i].devnode)) != NULL);
        CHECK(memchr(devs[i].sysname, '\0', sizeof(devs[i].sysname)) != NULL);
        CHECK(memchr(devs[i].syspath, '\0', sizeof(devs[i].syspath)) != NULL);
    }

    memset(devs, 0, sizeof(devs));
    n = vein_udev_enum_input(devs, 16);
    CHECK(n >= 0 && n <= 16);
    for (int32_t i = 0; i < n; i++) {
        CHECK(devs[i].kind == VEIN_UDEV_DEV_INPUT);
        CHECK(memchr(devs[i].sysname, '\0', sizeof(devs[i].sysname)) != NULL);
    }

    VeinUdevEvent ev;
    uint64_t bad_mons[] = { 0u, 17u, 999999u, UINT64_MAX };
    for (size_t i = 0; i < sizeof(bad_mons) / sizeof(bad_mons[0]); i++) {
        CHECK(vein_udev_monitor_get_fd(bad_mons[i]) == -1);
        CHECK(vein_udev_monitor_pop_event(bad_mons[i], &ev) == -1);
        CHECK(vein_udev_monitor_pop_event(bad_mons[i], NULL) == -1);
        vein_udev_monitor_close(bad_mons[i]);
    }

    uint64_t mon1 = vein_udev_monitor_open("drm");
    CHECK(mon1 != 0);
    CHECK(mon1 <= 16u);
    int32_t mfd1 = vein_udev_monitor_get_fd(mon1);
    CHECK(mfd1 >= 0);
    CHECK(vein_udev_monitor_pop_event(mon1, NULL) == -1);
    (void)vein_udev_monitor_pop_event(mon1, &ev);

    // Saturation of udev monitor slots (VEIN_MAX_UDEV_MONS = 16): 16 open, 17th returns 0.
    uint64_t mons[15];
    int mcount = 0;
    for (int i = 0; i < 15; i++) {
        uint64_t m = vein_udev_monitor_open(NULL); // NULL subsystem also allowed
        if (m == 0) break;
        mons[mcount++] = m;
    }
    if (mcount == 15) CHECK(vein_udev_monitor_open("drm") == 0u);

    for (int i = 0; i < mcount; i++) vein_udev_monitor_close(mons[i]);

    vein_udev_monitor_close(mon1);
    // Stale closed monitor handle is rejected before reopen.
    CHECK(vein_udev_monitor_get_fd(mon1) == -1);
    CHECK(vein_udev_monitor_pop_event(mon1, &ev) == -1);

    uint64_t mon2 = vein_udev_monitor_open("drm");
    CHECK(mon2 != 0);
    if (mon2 != mon1) {
        // Generation-tagged handles: reopening the same slot must not revive mon1.
        CHECK(vein_udev_monitor_get_fd(mon1) == -1);
        CHECK(vein_udev_monitor_pop_event(mon1, &ev) == -1);
        CHECK(vein_udev_monitor_get_fd(mon2) >= 0);
    }
    vein_udev_monitor_close(mon1); // stale close must not free/close mon2
    CHECK(vein_udev_monitor_get_fd(mon2) >= 0 || mon2 == mon1);
    if (mon2 != mon1) CHECK(vein_udev_monitor_get_fd(mon2) >= 0);
    vein_udev_monitor_close(mon2);
    CHECK(vein_udev_monitor_get_fd(mon2) == -1);
}

int main(void) {
    test_socketpair_and_fd_io();
    test_seat_handles_and_stale_reopen();
    test_udev_enum_and_monitors();
    printf("c_session_udev_sockets: OK\n");
    return 0;
}
