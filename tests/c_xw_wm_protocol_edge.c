// Standalone ASan/UBSan protocol-edge harness for
// pkg/vein/c/vein_xwayland.c.
//
// Build (from repo root):
//   clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
//     -Ipkg/vein/c $(pkg-config --cflags xcb xcb-icccm xcb-ewmh xcb-xfixes xcb-composite) \
//     tests/c_xw_wm_protocol_edge.c pkg/vein/c/vein_xwayland.c \
//     $(pkg-config --libs xcb xcb-icccm xcb-ewmh xcb-xfixes xcb-composite) -o xw && ./xw
//
// The X11 WM tests use a tiny in-process mock X server (fork + socketpair)
// implementing just enough of the setup handshake and request/reply surface
// to exercise the libxcb bridge without an external X server.

#define _POSIX_C_SOURCE 200809L

#include "vein_xwayland.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xcb/xproto.h>

static int g_fail = 0;

static void check_impl(int cond, const char *expr, int line) {
    if (!cond) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        g_fail = 1;
    }
}

#define CHECK(cond) check_impl((cond) ? 1 : 0, #cond, __LINE__)

// --- minimal mock X11 server ------------------------------------------------

static int read_full(int fd, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const uint8_t *buf, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, buf + sent, n - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int build_setup(uint8_t *buf, size_t cap) {
    if (cap < 160) return -1;
    memset(buf, 0, cap);
    uint8_t *h = buf;
    uint8_t *b = buf + 8;
    size_t o = 0;

    put32(b + o, 1u); o += 4;             // release number
    put32(b + o, 0x00400000u); o += 4;    // resource-id base
    put32(b + o, 0x001fffffu); o += 4;    // resource-id mask
    put32(b + o, 0u); o += 4;             // motion buffer size
    put16(b + o, 4u); o += 2;             // vendor length
    put16(b + o, 65535u); o += 2;         // max request length
    b[o++] = 1;                           // screens
    b[o++] = 1;                           // pixmap formats
    b[o++] = 0;                           // image byte order (LSB)
    b[o++] = 0;                           // bitmap bit order (LSB)
    b[o++] = 32;                          // scanline unit
    b[o++] = 32;                          // scanline pad
    b[o++] = 8;                           // min keycode
    b[o++] = 255;                         // max keycode
    o += 4;                               // unused
    memcpy(b + o, "vein", 4); o += 4;     // vendor
    b[o++] = 24; b[o++] = 32; b[o++] = 32; o += 5; // pixmap format

    // One 1280x720 screen with a 24-bit TrueColor root visual.
    put32(b + o, 0x12340001u); o += 4;    // root
    put32(b + o, 0x12340020u); o += 4;    // default colormap
    put32(b + o, 0x00ffffffu); o += 4;    // white pixel
    put32(b + o, 0u); o += 4;             // black pixel
    put32(b + o, 0u); o += 4;             // current input masks
    put16(b + o, 1280u); o += 2;
    put16(b + o, 720u); o += 2;
    put16(b + o, 338u); o += 2;
    put16(b + o, 190u); o += 2;
    put16(b + o, 1u); o += 2;
    put16(b + o, 1u); o += 2;
    put32(b + o, 0x12340021u); o += 4;    // root visual
    b[o++] = 0;                           // backing stores
    b[o++] = 0;                           // save unders
    b[o++] = 24;                          // root depth
    b[o++] = 1;                           // allowed depths
    b[o++] = 24; b[o++] = 0;              // depth, pad
    put16(b + o, 1u); o += 2;             // visuals
    o += 4;                               // pad
    put32(b + o, 0x12340021u); o += 4;    // visual id
    b[o++] = 4;                           // class TrueColor
    b[o++] = 8;                           // bits per rgb
    put16(b + o, 256u); o += 2;           // colormap entries
    put32(b + o, 0x00ff0000u); o += 4;
    put32(b + o, 0x0000ff00u); o += 4;
    put32(b + o, 0x000000ffu); o += 4;
    o += 4;                               // pad

    h[0] = 1;
    h[1] = 0;
    put16(h + 2, 11);
    put16(h + 4, 0);
    // Fixed setup body is 32 bytes; length counts variable data units.
    put16(h + 6, (uint16_t)((o - 32u) / 4u));
    return (int)(8 + o);
}

static void server_loop(int fd) {
    uint8_t hs[12];
    if (read_full(fd, hs, sizeof(hs)) != 0) return;
    uint16_t nlen = (uint16_t)(hs[6] | ((uint16_t)hs[7] << 8));
    uint16_t dlen = (uint16_t)(hs[8] | ((uint16_t)hs[9] << 8));
    size_t extra = (size_t)((nlen + 3u) & ~3u) + (size_t)((dlen + 3u) & ~3u);
    while (extra > 0) {
        uint8_t tmp[64];
        size_t n = extra > sizeof(tmp) ? sizeof(tmp) : extra;
        if (read_full(fd, tmp, n) != 0) return;
        extra -= n;
    }

    uint8_t setup[192];
    int slen = build_setup(setup, sizeof(setup));
    if (slen < 0 || write_full(fd, setup, (size_t)slen) != 0) return;

    uint32_t seq = 1;
    uint32_t next_atom = 100;
    for (;;) {
        uint8_t hdr[4];
        if (read_full(fd, hdr, sizeof(hdr)) != 0) break;
        uint8_t op = hdr[0];
        uint16_t ulen = (uint16_t)(hdr[2] | ((uint16_t)hdr[3] << 8));
        size_t total = (size_t)ulen * 4u;
        size_t body = total > 4u ? total - 4u : 0u;
        if (body > 0) {
            uint8_t payload[512];
            size_t rem = body;
            while (rem > 0) {
                size_t n = rem > sizeof(payload) ? sizeof(payload) : rem;
                if (read_full(fd, payload, n) != 0) return;
                rem -= n;
            }
        }

        uint32_t s = seq++;
        if (op == 16u) { // InternAtom
            uint8_t rep[32];
            memset(rep, 0, sizeof(rep));
            rep[0] = 1;
            put16(rep + 2, (uint16_t)(s & 0xffffu));
            put32(rep + 8, next_atom++);
            if (write_full(fd, rep, sizeof(rep)) != 0) break;
        } else if (op == 20u) { // GetProperty (empty reply)
            uint8_t rep[32];
            memset(rep, 0, sizeof(rep));
            rep[0] = 1;
            put16(rep + 2, (uint16_t)(s & 0xffffu));
            if (write_full(fd, rep, sizeof(rep)) != 0) break;
        } else if (op == 23u) { // GetSelectionOwner
            uint8_t rep[32];
            memset(rep, 0, sizeof(rep));
            rep[0] = 1;
            put16(rep + 2, (uint16_t)(s & 0xffffu));
            if (write_full(fd, rep, sizeof(rep)) != 0) break;
        } else if (op == 31u) { // GrabKeyboard success
            uint8_t rep[32];
            memset(rep, 0, sizeof(rep));
            rep[0] = 1;
            rep[1] = 0;
            put16(rep + 2, (uint16_t)(s & 0xffffu));
            if (write_full(fd, rep, sizeof(rep)) != 0) break;
        } else if (op == 98u) { // QueryExtension: not present
            uint8_t rep[32];
            memset(rep, 0, sizeof(rep));
            rep[0] = 1;
            put16(rep + 2, (uint16_t)(s & 0xffffu));
            rep[8] = 0;
            if (write_full(fd, rep, sizeof(rep)) != 0) break;
        }
        // All other requests used by the harness are reply-less and ignored.
    }
}

// --- process lifecycle helpers ---------------------------------------------

static void test_socketpair(void) {
    int32_t f0 = -1, f1 = -1;
    CHECK(vein_xw_socketpair(NULL, &f1) == -1);
    CHECK(vein_xw_socketpair(&f0, NULL) == -1);
    CHECK(vein_xw_socketpair(NULL, NULL) == -1);
    CHECK(vein_xw_socketpair(&f0, &f1) == 0);
    CHECK(f0 >= 0);
    CHECK(f1 >= 0);
    if (f0 >= 0 && f1 >= 0) {
        int fdfl0 = fcntl(f0, F_GETFD);
        int fdfl1 = fcntl(f1, F_GETFD);
        CHECK(fdfl0 >= 0 && (fdfl0 & FD_CLOEXEC) != 0);
        CHECK(fdfl1 >= 0 && (fdfl1 & FD_CLOEXEC) != 0);
        uint8_t b = 0x5a;
        CHECK(write(f0, &b, 1) == 1);
        uint8_t out = 0;
        CHECK(read(f1, &out, 1) == 1);
        CHECK(out == 0x5a);
    }
    vein_xw_close_fd(f0);
    vein_xw_close_fd(f1);
}

static void test_pipe(void) {
    int32_t rfd = -1, wfd = -1;
    CHECK(vein_xw_pipe(NULL, &wfd) == -1);
    CHECK(vein_xw_pipe(&rfd, NULL) == -1);
    CHECK(vein_xw_pipe(&rfd, &wfd) == 0);
    CHECK(rfd >= 0);
    CHECK(wfd >= 0);
    if (rfd >= 0 && wfd >= 0) {
        int rdfd = fcntl(rfd, F_GETFD);
        int wdfd = fcntl(wfd, F_GETFD);
        int rfl = fcntl(rfd, F_GETFL);
        int wfl = fcntl(wfd, F_GETFL);
        CHECK(rdfd >= 0 && (rdfd & FD_CLOEXEC) != 0);
        CHECK(wdfd >= 0 && (wdfd & FD_CLOEXEC) != 0);
        CHECK(rfl >= 0 && (rfl & O_NONBLOCK) != 0);
        CHECK(wfl >= 0 && (wfl & O_NONBLOCK) == 0);

        uint8_t in = 0x33, out = 0;
        CHECK(write(wfd, &in, 1) == 1);
        CHECK(read(rfd, &out, 1) == 1);
        CHECK(out == 0x33);
        // Read end is nonblocking: empty read must report EAGAIN/EWOULDBLOCK.
        errno = 0;
        ssize_t rr = read(rfd, &out, 1);
        CHECK(rr == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));
    }
    vein_xw_close_fd(rfd);
    vein_xw_close_fd(wfd);

    vein_xw_close_fd(-1); // no-op
    int pfd[2] = { -1, -1 };
    CHECK(pipe(pfd) == 0);
    if (pfd[0] >= 0) {
        vein_xw_close_fd(pfd[0]);
        CHECK(fcntl(pfd[0], F_GETFD) == -1);
    }
    vein_xw_close_fd(pfd[1]);
}

static void test_read_display_fd(void) {
    uint8_t buf[32];

    CHECK(vein_xw_read_display_fd(-1, 10, buf, sizeof(buf)) == -1);
    CHECK(vein_xw_read_display_fd(0, 10, NULL, sizeof(buf)) == -1);
    CHECK(vein_xw_read_display_fd(0, 10, buf, 0) == -1);

    // Timeout with no data available.
    int p[2] = { -1, -1 };
    CHECK(pipe(p) == 0);
    if (p[0] >= 0 && p[1] >= 0) {
        memset(buf, 0xaa, sizeof(buf));
        CHECK(vein_xw_read_display_fd(p[0], 20, buf, sizeof(buf)) == 0);
        CHECK(vein_xw_read_display_fd(p[0], 0, buf, sizeof(buf)) == 0);
        close(p[0]);
        close(p[1]);
    }

    // Missing trailing newline (EOF-delimited partial data).
    p[0] = -1; p[1] = -1;
    CHECK(pipe(p) == 0);
    if (p[0] >= 0 && p[1] >= 0) {
        CHECK(write(p[1], "123", 3) == 3);
        close(p[1]);
        memset(buf, 0xaa, sizeof(buf));
        CHECK(vein_xw_read_display_fd(p[0], 100, buf, sizeof(buf)) == 3);
        CHECK(buf[0] == '1' && buf[1] == '2' && buf[2] == '3');
        close(p[0]);
    }

    // CR/LF stripping.
    p[0] = -1; p[1] = -1;
    CHECK(pipe(p) == 0);
    if (p[0] >= 0 && p[1] >= 0) {
        CHECK(write(p[1], "456\r\n", 5) == 5);
        close(p[1]);
        memset(buf, 0xaa, sizeof(buf));
        CHECK(vein_xw_read_display_fd(p[0], 100, buf, sizeof(buf)) == 3);
        CHECK(buf[0] == '4' && buf[1] == '5' && buf[2] == '6');
        close(p[0]);
    }

    // Embedded NUL is preserved and terminates the returned C string.
    p[0] = -1; p[1] = -1;
    CHECK(pipe(p) == 0);
    if (p[0] >= 0 && p[1] >= 0) {
        const uint8_t raw[4] = { '1', '2', 0x00, '\n' };
        CHECK(write(p[1], raw, sizeof(raw)) == (ssize_t)sizeof(raw));
        close(p[1]);
        memset(buf, 0xaa, sizeof(buf));
        CHECK(vein_xw_read_display_fd(p[0], 100, buf, sizeof(buf)) == 3);
        CHECK(buf[0] == '1' && buf[1] == '2' && buf[2] == '\0');
        close(p[0]);
    }

    // Nonblocking partial read must return available bytes without blocking.
    int32_t rfd = -1, wfd = -1;
    if (vein_xw_pipe(&rfd, &wfd) == 0) {
        CHECK(write(wfd, "7", 1) == 1);
        memset(buf, 0xaa, sizeof(buf));
        CHECK(vein_xw_read_display_fd(rfd, 100, buf, sizeof(buf)) == 1);
        CHECK(buf[0] == '7');
        CHECK(write(wfd, "8\n", 2) == 2);
        memset(buf, 0xaa, sizeof(buf));
        CHECK(vein_xw_read_display_fd(rfd, 100, buf, sizeof(buf)) == 1);
        CHECK(buf[0] == '8');
    }
    vein_xw_close_fd(rfd);
    vein_xw_close_fd(wfd);
}

static void test_waitpid_kill(void) {
    int status = 0;
    CHECK(vein_xw_waitpid(0, 0, &status) == -1);
    CHECK(vein_xw_waitpid(-1, 0, &status) == -1);
    CHECK(vein_xw_waitpid(INT32_MIN, 0, &status) == -1);
    CHECK(vein_xw_waitpid(0, 1, NULL) == -1);
    CHECK(vein_xw_waitpid(9000001, 1, &status) == -1);

    CHECK(vein_xw_kill(0, 0) == -1);
    CHECK(vein_xw_kill(-1, 0) == -1);
    CHECK(vein_xw_kill(INT32_MIN, 0) == -1);
    CHECK(vein_xw_kill(9000002, 0) == -1);

    // Valid child status collection.
    pid_t pid = fork();
    if (pid == 0) _exit(7);
    CHECK(pid > 0);
    if (pid > 0) {
        status = 0;
        CHECK(vein_xw_waitpid((int32_t)pid, 0, &status) == (int32_t)pid);
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 7);
    }

    // Valid signal delivery.
    pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    CHECK(pid > 0);
    if (pid > 0) {
        CHECK(vein_xw_kill((int32_t)pid, SIGTERM) == 0);
        status = 0;
        CHECK(vein_xw_waitpid((int32_t)pid, 0, &status) == (int32_t)pid);
        CHECK(WIFSIGNALED(status));
        CHECK(WTERMSIG(status) == SIGTERM);
    }
}

// --- libxcb WM bridge edge paths -------------------------------------------

static void test_wm_invalid_ids(void) {
    static const uint64_t bad_ids[] = {
        0u, 1u, 7u, 8u, 0x0000000100000000ull, 0xFFFFFFFFull, 0xDEADBEEF12345678ull
    };
    VeinX11Event ev;
    uint8_t buf[8];
    uint32_t u32 = 0;
    uint64_t u64 = 0;
    uint32_t atoms[4];
    int32_t x = 0, y = 0, w = 0, h = 0;
    uint32_t over = 0;

    for (size_t i = 0; i < sizeof(bad_ids) / sizeof(bad_ids[0]); i++) {
        uint64_t wm = bad_ids[i];
        CHECK(vein_xw_wm_fd(wm) == -1);
        CHECK(vein_xw_wm_root(wm) == 0u);
        CHECK(vein_xw_wm_window(wm) == 0u);
        CHECK(vein_xw_wm_atom(wm, VEIN_ATOM_CLIPBOARD) == 0u);
        CHECK(vein_xw_wm_atom(wm, VEIN_ATOM_COUNT + 10u) == 0u);
        CHECK(vein_xw_wm_poll_event(wm, &ev) == -1);
        CHECK(vein_xw_wm_poll_event(wm, NULL) == -1);
        CHECK(vein_xw_wm_flush(wm) == -1);
        CHECK(vein_xw_wm_map_window(wm, 1u) == -1);
        CHECK(vein_xw_wm_unmap_window(wm, 1u) == -1);
        CHECK(vein_xw_wm_configure_window(wm, 1u, 0, 0, 1, 1, 0u) == -1);
        CHECK(vein_xw_wm_set_focus(wm, 1u, 0u) == -1);
        CHECK(vein_xw_wm_send_delete(wm, 1u, 0u) == -1);
        CHECK(vein_xw_wm_grab_keyboard(wm, 1u, 0u) == -1);
        CHECK(vein_xw_wm_ungrab_keyboard(wm, 0u) == -1);
        CHECK(vein_xw_wm_get_property_u32(wm, 1u, VEIN_ATOM_WM_CLASS, &u32) == -1);
        CHECK(vein_xw_wm_get_property_u64(wm, 1u, VEIN_ATOM_WM_CLASS, &u64) == -1);
        CHECK(vein_xw_wm_get_property_text(wm, 1u, VEIN_ATOM_WM_CLASS, buf, sizeof(buf)) == -1);
        CHECK(vein_xw_wm_get_window_attrs(wm, 1u, &x, &y, &w, &h, &over) == -1);
        CHECK(vein_xw_wm_set_net_wm_state(wm, 1u, 0x3fu) == -1);
        CHECK(vein_xw_wm_set_xsettings(wm, NULL, 4u) == -1);
        CHECK(vein_xw_wm_set_selection_owner(wm, VEIN_ATOM_CLIPBOARD, 0u) == -1);
        CHECK(vein_xw_wm_clear_selection_owner(wm, VEIN_ATOM_CLIPBOARD, 0u) == -1);
        CHECK(vein_xw_wm_get_selection_owner(wm, VEIN_ATOM_CLIPBOARD, &u32) == -1);
        CHECK(vein_xw_wm_convert_selection(wm, VEIN_ATOM_CLIPBOARD, 1u, 2u, 0u) == -1);
        CHECK(vein_xw_wm_change_property_bytes(wm, 1u, 2u, 3u, NULL, (size_t)0x100000000ull) == -1);
        CHECK(vein_xw_wm_change_property_atoms(wm, 1u, 2u, atoms, (size_t)0x100000000ull) == -1);
        CHECK(vein_xw_wm_change_property_u32(wm, 1u, 2u, 3u, 4u) == -1);
        CHECK(vein_xw_wm_delete_property(wm, 1u, 2u) == -1);
        CHECK(vein_xw_wm_get_property_bytes(wm, 1u, 2u, 0, &u32, &u32, &u32, buf, (size_t)-1) == -1);
        CHECK(vein_xw_wm_get_property_atoms(wm, 1u, 2u, atoms, (size_t)-1) == -1);
        CHECK(vein_xw_wm_send_selection_notify(wm, 1u, 2u, 3u, 4u, 0u) == -1);
        CHECK(vein_xw_wm_select_window_events(wm, 1u, 0u) == -1);
        CHECK(vein_xw_wm_get_wm_class(wm, 1u, buf, sizeof(buf), NULL, 0) == -1);
        CHECK(vein_xw_wm_get_size_hints(wm, 1u, NULL, NULL, NULL, NULL, NULL) == -1);
        CHECK(vein_xw_wm_get_transient_for(wm, 1u, NULL) == -1);
        CHECK(vein_xw_wm_get_net_wm_state(wm, 1u, NULL) == -1);
        CHECK(vein_xw_wm_get_window_type_floating(wm, 1u) == 0);
        CHECK(vein_xw_wm_get_fullscreen_monitors(wm, 1u, NULL, NULL, NULL, NULL) == -1);
        CHECK(vein_xw_wm_set_active_window(wm, 1u) == -1);
        CHECK(vein_xw_wm_warp_pointer(wm, 1u, INT32_MAX, INT32_MIN) == -1);
        vein_xw_wm_disconnect(wm); // no-op
    }
}

static void test_wm_valid_session(void) {
    int32_t f0 = -1, f1 = -1;
    CHECK(vein_xw_socketpair(&f0, &f1) == 0);
    if (f0 < 0 || f1 < 0) return;

    pid_t child = fork();
    if (child < 0) {
        vein_xw_close_fd(f0);
        vein_xw_close_fd(f1);
        CHECK(0);
        return;
    }
    if (child == 0) {
        close(f0);
        server_loop(f1);
        close(f1);
        _exit(0);
    }
    close(f1);
    uint64_t wm = vein_xw_wm_connect(f0);
    CHECK(wm != 0u);
    if (wm == 0u) {
        kill(child, SIGTERM);
        int st = 0;
        while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
        return;
    }

    uint32_t root = vein_xw_wm_root(wm);
    uint32_t wmwin = vein_xw_wm_window(wm);
    CHECK(root != 0u);
    CHECK(wmwin != 0u);
    CHECK(vein_xw_wm_fd(wm) >= 0);
    CHECK(vein_xw_wm_atom(wm, VEIN_ATOM_CLIPBOARD) != 0u);
    CHECK(vein_xw_wm_atom(wm, VEIN_ATOM_COUNT) == 0u);
    CHECK(vein_xw_wm_atom(wm, VEIN_ATOM_COUNT + 99u) == 0u);

    // Invalid wm_id still short-circuits even with same-slot wrong generation.
    CHECK(vein_xw_wm_map_window(wm ^ (1ull << 32), 1u) == -1);

    // NULL-data and size_t->uint32 overflow truncation paths.
    uint8_t prop[4] = { 1, 2, 3, 4 };
    CHECK(vein_xw_wm_set_xsettings(wm, NULL, 0u) == -1);
    CHECK(vein_xw_wm_set_xsettings(wm, NULL, 16u) == -1);
    CHECK(vein_xw_wm_set_xsettings(wm, prop, 4u) >= 0);
    CHECK(vein_xw_wm_set_xsettings(wm, prop, (size_t)0x100000000ull) >= 0);

    CHECK(vein_xw_wm_change_property_bytes(wm, 0u, 9u, 31u, prop, 4u) == -1);
    CHECK(vein_xw_wm_change_property_bytes(wm, root, 9u, 31u, prop, 4u) >= 0);
    CHECK(vein_xw_wm_change_property_bytes(wm, root, 9u, 31u, prop, 0u) >= 0);
    CHECK(vein_xw_wm_change_property_bytes(wm, root, 9u, 31u, prop, (size_t)0x100000000ull) >= 0);
    uint32_t atomlist[2] = { 1u, 2u };
    CHECK(vein_xw_wm_change_property_atoms(wm, 0u, 9u, atomlist, 2u) == -1);
    CHECK(vein_xw_wm_change_property_atoms(wm, root, 9u, atomlist, 2u) >= 0);
    CHECK(vein_xw_wm_change_property_atoms(wm, root, 9u, atomlist, (size_t)0x100000000ull) >= 0);
    CHECK(vein_xw_wm_change_property_u32(wm, 0u, 9u, 31u, 5u) == -1);
    CHECK(vein_xw_wm_change_property_u32(wm, root, 9u, 31u, 5u) >= 0);
    CHECK(vein_xw_wm_delete_property(wm, 0u, 9u) == -1);
    CHECK(vein_xw_wm_delete_property(wm, root, 9u) >= 0);

    // Property readback exercises overflow in out_cap -> long_len math;
    // mock server replies with an empty property, so copies stay in bounds.
    uint8_t small[8];
    uint32_t ptype = 0, pfmt = 0, pafter = 0;
    memset(small, 0, sizeof(small));
    CHECK(vein_xw_wm_get_property_bytes(wm, root, 9u, 1, &ptype, &pfmt, &pafter, small, (size_t)-1) == 0);
    CHECK(vein_xw_wm_get_property_bytes(wm, root, 9u, 0, NULL, NULL, NULL, small, (size_t)-1 - 1u) == 0);
    CHECK(vein_xw_wm_get_property_bytes(wm, root, 9u, 0, NULL, NULL, NULL, NULL, 0u) == 0);
    CHECK(vein_xw_wm_get_property_bytes(wm, 0u, 9u, 0, NULL, NULL, NULL, small, 8u) == -1);
    uint32_t out_atoms[4];
    CHECK(vein_xw_wm_get_property_atoms(wm, 0u, 9u, out_atoms, 4u) == -1);
    CHECK(vein_xw_wm_get_property_atoms(wm, root, 9u, NULL, 4u) == -1);
    CHECK(vein_xw_wm_get_property_atoms(wm, root, 9u, out_atoms, 0u) == -1);
    CHECK(vein_xw_wm_get_property_atoms(wm, root, 9u, out_atoms, (size_t)0x100000000ull) == 0);

    uint32_t u32 = 123u;
    uint64_t u64 = 99u;
    uint8_t text[8];
    memset(text, 0, sizeof(text));
    CHECK(vein_xw_wm_get_property_u32(wm, root, VEIN_ATOM_WM_CLASS, NULL) == -1);
    CHECK(vein_xw_wm_get_property_u32(wm, root, VEIN_ATOM_COUNT, &u32) == -1);
    CHECK(vein_xw_wm_get_property_u32(wm, 0u, VEIN_ATOM_WM_CLASS, &u32) == -1);
    CHECK(vein_xw_wm_get_property_u32(wm, root, VEIN_ATOM_WM_CLASS, &u32) == -1); // empty reply
    CHECK(vein_xw_wm_get_property_u64(wm, root, VEIN_ATOM_WM_CLASS, NULL) == -1);
    CHECK(vein_xw_wm_get_property_u64(wm, root, VEIN_ATOM_COUNT, &u64) == -1);
    CHECK(vein_xw_wm_get_property_u64(wm, root, VEIN_ATOM_WM_CLASS, &u64) == -1);
    CHECK(vein_xw_wm_get_property_text(wm, root, VEIN_ATOM_WM_CLASS, NULL, sizeof(text)) == -1);
    CHECK(vein_xw_wm_get_property_text(wm, root, VEIN_ATOM_WM_CLASS, text, 0u) == -1);
    CHECK(vein_xw_wm_get_property_text(wm, root, VEIN_ATOM_COUNT, text, sizeof(text)) == -1);
    CHECK(vein_xw_wm_get_property_text(wm, root, VEIN_ATOM_WM_CLASS, text, sizeof(text)) == 0);

    // ICCCM / EWMH getters against an empty server reply.
    uint8_t nm[8], cls[8];
    CHECK(vein_xw_wm_get_wm_class(wm, 0u, nm, sizeof(nm), cls, sizeof(cls)) == -1);
    CHECK(vein_xw_wm_get_wm_class(wm, root, nm, sizeof(nm), cls, sizeof(cls)) == -1);
    CHECK(vein_xw_wm_get_size_hints(wm, root, NULL, NULL, NULL, NULL, NULL) == -1);
    CHECK(vein_xw_wm_get_transient_for(wm, root, NULL) == -1);
    uint32_t parent = 123u;
    CHECK(vein_xw_wm_get_transient_for(wm, root, &parent) == -1);
    CHECK(parent == 0u);
    CHECK(vein_xw_wm_get_net_wm_state(wm, root, NULL) == -1);
    uint32_t state = 0xffffu;
    CHECK(vein_xw_wm_get_net_wm_state(wm, root, &state) == 0);
    CHECK(state == 0u);
    CHECK(vein_xw_wm_get_window_type_floating(wm, root) == 0);
    CHECK(vein_xw_wm_get_fullscreen_monitors(wm, root, NULL, NULL, NULL, NULL) == -1);

    // Window management operations and validation guards.
    CHECK(vein_xw_wm_map_window(wm, root) >= 0);
    CHECK(vein_xw_wm_unmap_window(wm, root) >= 0);
    CHECK(vein_xw_wm_configure_window(wm, root, 1, 2, 0u, 0u, 0u) >= 0);
    CHECK(vein_xw_wm_configure_window(wm, root, 1, 2, 0u, 0u,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
        XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT) >= 0);
    CHECK(vein_xw_wm_set_focus(wm, root, 0u) >= 0);
    CHECK(vein_xw_wm_set_focus(wm, 0u, 0u) >= 0);
    CHECK(vein_xw_wm_send_delete(wm, 0u, 0u) == -1);
    CHECK(vein_xw_wm_send_delete(wm, root, 0u) >= 0);
    CHECK(vein_xw_wm_grab_keyboard(wm, 0u, 0u) == -1);
    CHECK(vein_xw_wm_grab_keyboard(wm, root, 0u) == 0);
    CHECK(vein_xw_wm_ungrab_keyboard(wm, 0u) >= 0);
    CHECK(vein_xw_wm_set_net_wm_state(wm, 0u, 0x3fu) == -1);
    CHECK(vein_xw_wm_set_net_wm_state(wm, root, 0x3fu) >= 0);
    CHECK(vein_xw_wm_set_selection_owner(wm, VEIN_ATOM_COUNT, 0u) == -1);
    CHECK(vein_xw_wm_set_selection_owner(wm, VEIN_ATOM_CLIPBOARD, 0u) >= 0);
    CHECK(vein_xw_wm_clear_selection_owner(wm, VEIN_ATOM_COUNT, 0u) == -1);
    CHECK(vein_xw_wm_clear_selection_owner(wm, VEIN_ATOM_CLIPBOARD, 0u) >= 0);
    uint32_t owner = 123u;
    CHECK(vein_xw_wm_get_selection_owner(wm, VEIN_ATOM_CLIPBOARD, &owner) == 0);
    CHECK(owner == 0u);
    CHECK(vein_xw_wm_get_selection_owner(wm, root, &owner) == -1);
    CHECK(vein_xw_wm_get_selection_owner(wm, VEIN_ATOM_CLIPBOARD, NULL) == -1);
    CHECK(vein_xw_wm_get_selection_owner(wm, VEIN_ATOM_COUNT, &owner) == -1);
    CHECK(vein_xw_wm_convert_selection(wm, VEIN_ATOM_COUNT, 1u, 2u, 0u) == -1);
    CHECK(vein_xw_wm_convert_selection(wm, VEIN_ATOM_CLIPBOARD, 1u, 2u, 0u) >= 0);
    CHECK(vein_xw_wm_send_selection_notify(wm, 0u, 1u, 2u, 3u, 0u) == -1);
    CHECK(vein_xw_wm_send_selection_notify(wm, root, 1u, 2u, 3u, 0u) >= 0);
    CHECK(vein_xw_wm_select_window_events(wm, 0u, 0u) == -1);
    CHECK(vein_xw_wm_select_window_events(wm, root, 0u) == -1);
    CHECK(vein_xw_wm_select_window_events(wm, wmwin, 0u) == -1);
    CHECK(vein_xw_wm_select_window_events(wm, 0x12350001u, 0u) >= 0);
    CHECK(vein_xw_wm_select_window_events(wm, 0x12350001u, 1u) >= 0);
    CHECK(vein_xw_wm_set_active_window(wm, root) >= 0);

    // warp_pointer extreme coordinates are converted to X11 int16 range.
    CHECK(vein_xw_wm_warp_pointer(wm, 0u, 0, 0) == -1);
    CHECK(vein_xw_wm_warp_pointer(wm, root, INT32_MAX, INT32_MIN) >= 0);
    CHECK(vein_xw_wm_warp_pointer(wm, root, INT32_MIN, INT32_MAX) >= 0);
    CHECK(vein_xw_wm_warp_pointer(wm, root, 65536, -32769) >= 0);

    VeinX11Event ev;
    memset(&ev, 0, sizeof(ev));
    CHECK(vein_xw_wm_poll_event(wm, NULL) == -1);
    CHECK(vein_xw_wm_poll_event(wm, &ev) >= 0);
    CHECK(vein_xw_wm_flush(wm) >= 0);

    vein_xw_wm_disconnect(wm);
    vein_xw_wm_disconnect(wm); // second disconnect is a no-op

    kill(child, SIGTERM);
    int st = 0;
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
}

int main(void) {
    printf("c_xw_wm_protocol_edge\n");

    test_socketpair();
    test_pipe();
    test_read_display_fd();
    test_waitpid_kill();
    test_wm_invalid_ids();
    test_wm_valid_session();

    if (g_fail == 0) printf("PASS\n");
    return g_fail;
}
