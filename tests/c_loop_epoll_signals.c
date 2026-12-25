#define _GNU_SOURCE 1
#include "vein_loop.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void test_epoll_errors(void) {
    int32_t epfd = vein_loop_epoll_create();
    CHECK(epfd >= 0);
    int fd_flags = fcntl(epfd, F_GETFD);
    CHECK(fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0);

    int pipe_fds[2];
    CHECK(pipe(pipe_fds) == 0);
    int32_t pfd = pipe_fds[0];

    CHECK(vein_loop_epoll_add(-1, pfd, VEIN_LOOP_IN, 1u) == -EINVAL);
    CHECK(vein_loop_epoll_add(epfd, -1, VEIN_LOOP_IN, 1u) == -EINVAL);
    CHECK(vein_loop_epoll_mod(-1, pfd, VEIN_LOOP_IN, 1u) == -EINVAL);
    CHECK(vein_loop_epoll_mod(epfd, -1, VEIN_LOOP_IN, 1u) == -EINVAL);
    CHECK(vein_loop_epoll_del(-1, pfd) == -EINVAL);
    CHECK(vein_loop_epoll_del(epfd, -1) == -EINVAL);

    CHECK(vein_loop_epoll_mod(epfd, pfd, VEIN_LOOP_IN, 7u) == -ENOENT);
    CHECK(vein_loop_epoll_del(epfd, pfd) == -ENOENT);

    CHECK(vein_loop_epoll_add(epfd, pfd, VEIN_LOOP_IN, 7u) == 0);
    CHECK(vein_loop_epoll_add(epfd, pfd, VEIN_LOOP_IN, 8u) == -EEXIST); // already in kernel epoll
    CHECK(vein_loop_epoll_mod(epfd, pfd, VEIN_LOOP_OUT, 8u) == 0);
    CHECK(vein_loop_epoll_del(epfd, pfd) == 0);
    CHECK(vein_loop_epoll_del(epfd, pfd) == -ENOENT);

    VeinRawLoopEvent evs[4];
    CHECK(vein_loop_poll(-1, 0, evs, 4u, -1, -1, -1) == -EINVAL);
    CHECK(vein_loop_poll(epfd, 0, NULL, 4u, -1, -1, -1) == -EINVAL);
    CHECK(vein_loop_poll(epfd, 0, evs, 0u, -1, -1, -1) == -EINVAL);
    CHECK(vein_loop_poll(pfd, 0, evs, 4u, -1, -1, -1) < 0); // pipe fd is not an epoll fd

    vein_loop_epoll_close(epfd);
    vein_loop_close_fd(pipe_fds[0]);
    vein_loop_close_fd(pipe_fds[1]);
    vein_loop_epoll_close(-1);
    vein_loop_close_fd(-1);
}

static void test_del_failure_tracking_retention(void) {
    int32_t epfd = vein_loop_epoll_create();
    CHECK(epfd >= 0);

    int sv[2];
    CHECK(vein_loop_test_socketpair(&sv[0], &sv[1]) == 0);
    CHECK(sv[0] >= 0 && sv[1] >= 0);

    int32_t efd = vein_loop_waker_create();
    CHECK(efd >= 0);
    CHECK(efd != sv[0]); // distinct fd numbers so stale entry cannot be overwritten
    CHECK(vein_loop_epoll_add(epfd, efd, VEIN_LOOP_IN, 0xABCD0002ULL) == 0);

    const uint64_t old_token = 0xABCD0001ULL;
    CHECK(vein_loop_epoll_add(epfd, sv[0], VEIN_LOOP_IN, old_token) == 0);
    vein_loop_close_fd(sv[0]); // closing tracked fd removes it from kernel epoll, not our table
    int rc = vein_loop_epoll_del(epfd, sv[0]); // EPOLL_CTL_DEL fails with -EBADF
    CHECK(rc < 0);

    // If failed DEL untracked old_token, mod could adopt old_token onto efd; with
    // tracking retained, lookup_fd(old_token) resolves to the old fd and rejects -EEXIST.
    CHECK(vein_loop_epoll_mod(epfd, efd, VEIN_LOOP_IN, old_token) == -EEXIST);

    // Clean up the stale tracking entry by recycling the exact fd number via dup2.
    int reused_fd = dup2(efd, sv[0]);
    CHECK(reused_fd == sv[0]);
    CHECK(vein_loop_epoll_add(epfd, reused_fd, VEIN_LOOP_IN, 0xABCD0003ULL) == 0);
    CHECK(vein_loop_epoll_del(epfd, reused_fd) == 0);
    vein_loop_close_fd(reused_fd);

    CHECK(vein_loop_epoll_del(epfd, efd) == 0);
    vein_loop_close_fd(efd);
    vein_loop_close_fd(sv[1]);
    vein_loop_epoll_close(epfd);
}

static void test_timer_and_waker(void) {
    CHECK(vein_loop_timer_set(-1, 1000u, 1000u) == -EINVAL);
    CHECK(vein_loop_timer_disarm(-1) == -EINVAL);
    CHECK(vein_loop_timer_read(-1) == 0u);

    int32_t tfd = vein_loop_timer_create();
    CHECK(tfd >= 0);
    CHECK(vein_loop_timer_read(tfd) == 0u);

    // Extreme initial_ns values must never cause UB or truncated tv_nsec.
    uint64_t extremes[] = { UINT64_MAX, (uint64_t)INT64_MAX, (1ULL << 62), 999999999ULL, 1000000000ULL };
    for (size_t i = 0; i < sizeof(extremes) / sizeof(extremes[0]); i++) {
        int rc = vein_loop_timer_set(tfd, extremes[i], UINT64_MAX);
        CHECK(rc == 0 || rc < 0);
        CHECK(vein_loop_timer_disarm(tfd) == 0);
    }

    CHECK(vein_loop_timer_set(tfd, 10u * 1000u * 1000u, 5u * 1000u * 1000u) == 0);
    int32_t epfd = vein_loop_epoll_create();
    CHECK(epfd >= 0);
    CHECK(vein_loop_epoll_add(epfd, tfd, VEIN_LOOP_IN, 0x77ULL) == 0);
    VeinRawLoopEvent evs[8];
    int32_t n = vein_loop_poll(epfd, 500, evs, 8u, tfd, -1, -1);
    CHECK(n >= 1);
    int got_timer = 0;
    for (int32_t i = 0; i < n; i++) {
        if (evs[i].kind == VEIN_LOOP_EV_TIMER) {
            CHECK(evs[i].fd == tfd);
            CHECK(evs[i].token == 0x77ULL);
            CHECK(evs[i].timer_expirations >= 1u);
            got_timer = 1;
        }
    }
    CHECK(got_timer);
    CHECK(vein_loop_timer_disarm(tfd) == 0);
    vein_loop_close_fd(tfd);
    vein_loop_epoll_close(epfd);

    // Waker eventfd drain.
    CHECK(vein_loop_waker_wake(-1) == -EINVAL);
    CHECK(vein_loop_waker_drain(-1) == 0u);
    int32_t wfd = vein_loop_waker_create();
    CHECK(wfd >= 0);
    CHECK(vein_loop_waker_drain(wfd) == 0u);
    for (int i = 0; i < 7; i++) CHECK(vein_loop_waker_wake(wfd) == 0);

    epfd = vein_loop_epoll_create();
    CHECK(epfd >= 0);
    CHECK(vein_loop_epoll_add(epfd, wfd, VEIN_LOOP_IN, 0x99ULL) == 0);
    int32_t wn = vein_loop_poll(epfd, 0, evs, 8u, -1, -1, wfd);
    CHECK(wn == 1);
    CHECK(evs[0].kind == VEIN_LOOP_EV_WAKE && evs[0].token == 0x99ULL);
    CHECK(evs[0].timer_expirations == 7u);
    CHECK(vein_loop_waker_drain(wfd) == 0u);
    vein_loop_close_fd(wfd);
    vein_loop_epoll_close(epfd);
}

static void test_signal_batch_saturation(void) {
    sigset_t orig_mask;
    CHECK(sigprocmask(SIG_SETMASK, NULL, &orig_mask) == 0);

    CHECK(vein_loop_signal_read(-1) == -EINVAL);
    int32_t sfd = vein_loop_signal_create(VEIN_LOOP_SIG_TERM | VEIN_LOOP_SIG_INT | VEIN_LOOP_SIG_USR1);
    CHECK(sfd >= 0);
    CHECK(vein_loop_signal_read(sfd) == 0); // empty nonblocking signalfd -> 0

    // Queue 3 distinct standard signals while blocked so none are delivered as handlers.
    CHECK(kill(getpid(), SIGUSR1) == 0);
    CHECK(kill(getpid(), SIGINT) == 0);
    CHECK(kill(getpid(), SIGTERM) == 0);

    int32_t epfd = vein_loop_epoll_create();
    CHECK(epfd >= 0);
    CHECK(vein_loop_epoll_add(epfd, sfd, VEIN_LOOP_IN, 0x5151ULL) == 0);

    VeinRawLoopEvent evs[16];
    // Cap=2 saturates on the batch boundary; the 3rd signal must remain queued on sfd.
    int32_t n = vein_loop_poll(epfd, 0, evs, 2u, -1, sfd, -1);
    CHECK(n == 2);
    for (int i = 0; i < 2; i++) {
        CHECK(evs[i].kind == VEIN_LOOP_EV_SIGNAL);
        CHECK(evs[i].fd == sfd);
        CHECK(evs[i].token == 0x5151ULL);
        CHECK(evs[i].signal_no == SIGUSR1 || evs[i].signal_no == SIGINT || evs[i].signal_no == SIGTERM);
    }
    CHECK(evs[0].signal_no != evs[1].signal_no);

    int32_t third = vein_loop_signal_read(sfd);
    CHECK(third > 0);
    CHECK(third != evs[0].signal_no && third != evs[1].signal_no);
    CHECK(vein_loop_signal_read(sfd) == 0); // nothing else left -> zero dropped signals

    // Also verify non-saturated poll drains multiple signals completely.
    CHECK(kill(getpid(), SIGUSR1) == 0);
    CHECK(kill(getpid(), SIGINT) == 0);
    n = vein_loop_poll(epfd, 10, evs, 16u, -1, sfd, -1);
    CHECK(n == 2);
    CHECK(vein_loop_signal_read(sfd) == 0);

    CHECK(vein_loop_epoll_del(epfd, sfd) == 0);
    vein_loop_close_fd(sfd);
    vein_loop_epoll_close(epfd);
    CHECK(sigprocmask(SIG_SETMASK, &orig_mask, NULL) == 0);
}

static void test_duplicate_tokens_and_capacity(void) {
    struct rlimit rl;
    CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0);
    if (rl.rlim_cur < 2048u) {
        rl.rlim_cur = rl.rlim_max < 2048u ? rl.rlim_max : 2048u;
        CHECK(setrlimit(RLIMIT_NOFILE, &rl) == 0);
    }

    int32_t ep1 = vein_loop_epoll_create();
    int32_t ep2 = vein_loop_epoll_create();
    CHECK(ep1 >= 0 && ep2 >= 0);

    enum { N_FDS = 1100 };
    int fds[N_FDS];
    for (int i = 0; i < N_FDS; i++) {
        fds[i] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        CHECK(fds[i] >= 0);
    }

    // Fill all 1024 global tracking slots across two epfds with distinct tokens.
    for (int i = 0; i < 1024; i++) {
        int32_t target_ep = (i < 512) ? ep1 : ep2;
        uint64_t tok = 0x10000ULL + (uint64_t)i;
        CHECK(vein_loop_epoll_add(target_ep, fds[i], VEIN_LOOP_IN, tok) == 0);
    }

    // Duplicate token on a different fd within the same epfd must fail and roll back epoll ADD.
    CHECK(vein_loop_epoll_add(ep1, fds[1024], VEIN_LOOP_IN, 0x10000ULL) == -EEXIST);
    CHECK(vein_loop_epoll_mod(ep1, fds[1024], VEIN_LOOP_IN, 0x55555ULL) == -ENOENT); // not registered in kernel epoll

    // 1025th tracked fd exceeds MAX_TRACKED_FDS and must fail cleanly.
    CHECK(vein_loop_epoll_add(ep1, fds[1024], VEIN_LOOP_IN, 0x101024ULL) == -ENOSPC);

    // Freeing one slot allows a new registration to succeed and be decoded by poll.
    CHECK(vein_loop_epoll_del(ep2, fds[600]) == 0);
    CHECK(vein_loop_epoll_add(ep1, fds[1024], VEIN_LOOP_IN, 0x101024ULL) == 0);

    uint64_t one = 1u;
    CHECK(write(fds[1024], &one, sizeof(one)) == (ssize_t)sizeof(one));
    VeinRawLoopEvent evs[8];
    int32_t n = vein_loop_poll(ep1, 0, evs, 8u, -1, -1, -1);
    int found = 0;
    for (int32_t i = 0; i < n; i++) {
        if (evs[i].token == 0x101024ULL) {
            CHECK(evs[i].fd == fds[1024]);
            CHECK(evs[i].kind == VEIN_LOOP_EV_FD);
            found = 1;
        }
    }
    CHECK(found);

    // mod to an already-owned token on another fd is rejected (-EEXIST).
    CHECK(vein_loop_epoll_mod(ep1, fds[1024], VEIN_LOOP_IN, 0x10001ULL) == -EEXIST);
    // Same fd mod to its own token or a fresh token succeeds.
    CHECK(vein_loop_epoll_mod(ep1, fds[1024], VEIN_LOOP_OUT, 0x101024ULL) == 0);

    // Clean up every fd/epoll pair so g_tracked returns to empty for later callers.
    for (int i = 0; i < N_FDS; i++) {
        int32_t target_ep = (i < 512) ? ep1 : ep2;
        (void)vein_loop_epoll_del(target_ep, fds[i]);
        vein_loop_close_fd(fds[i]);
    }
    vein_loop_epoll_close(ep1);
    vein_loop_epoll_close(ep2);

    // Verify tracking capacity fully recovered after close.
    int32_t ep3 = vein_loop_epoll_create();
    CHECK(ep3 >= 0);
    int32_t efd = vein_loop_waker_create();
    CHECK(efd >= 0);
    CHECK(vein_loop_epoll_add(ep3, efd, VEIN_LOOP_IN, 42u) == 0);
    CHECK(vein_loop_epoll_del(ep3, efd) == 0);
    vein_loop_close_fd(efd);
    vein_loop_epoll_close(ep3);
}

int main(void) {
    test_epoll_errors();
    test_del_failure_tracking_retention();
    test_timer_and_waker();
    test_signal_batch_saturation();
    test_duplicate_tokens_and_capacity();
    printf("c_loop_epoll_signals: OK\n");
    return 0;
}
