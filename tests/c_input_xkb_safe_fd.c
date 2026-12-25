// Standalone ASan/UBSan harness for vein_input.c XKB keymap fd and key-feeding APIs.
//
// Build & run inside the Nix devshell from the repo root:
//   nix develop --command bash -c '
//     OUT="${TMPDIR:-/tmp}/c_input_xkb_safe_fd" &&
//     clang -std=c11 -Wno-unused-command-line-argument -Wall -Wextra -Werror \
//       -fsanitize=address,undefined -fno-omit-frame-pointer -g \
//       $(pkg-config --cflags xkbcommon libinput libudev) -Ipkg/vein/c \
//       tests/c_input_xkb_safe_fd.c pkg/vein/c/vein_input.c \
//       $(pkg-config --libs-only-L xkbcommon libinput libudev) \
//       -lxkbcommon -linput -ludev -ldl -o "$OUT" && \
//     ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 "$OUT"'

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "vein_input.h"
#include "vein_session_udev.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// vein_input.c references these seat helpers from its libinput open/close
// callbacks. This harness never opens a libinput context, so provide link-local
// stubs and link only vein_input.c (not vein_session_udev.c).
int32_t vein_seat_open_restricted_internal(uint64_t seat_id, const char *path,
                                           int32_t *out_fd, int32_t *out_dev_id) {
    (void)seat_id;
    (void)path;
    (void)out_fd;
    (void)out_dev_id;
    return -1;
}

int32_t vein_seat_close_restricted_internal(uint64_t seat_id, int32_t dev_id) {
    (void)seat_id;
    (void)dev_id;
    return 0;
}

static unsigned int g_checks = 0;

#define CHECK(cond)                                                             \
    do {                                                                        \
        g_checks++;                                                             \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

static void pread_exact(int fd, uint8_t *out, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = pread(fd, out + off, len - off, (off_t)off);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0);
        off += (size_t)n;
    }
}

// Fetch the canonical serialized keymap (including trailing NUL) from a valid
// context so fd-loader tests use genuine keymap text rather than ad-hoc syntax.
static uint8_t *make_keymap_blob(size_t *out_len) {
    uint64_t h = vein_xkb_create_rmlvo("evdev", "pc105", "us", NULL, NULL);
    CHECK(h != 0u);
    uint64_t size = 0;
    int fd = vein_xkb_export_keymap_memfd(h, &size);
    CHECK(fd >= 0);
    CHECK(size > 2u && size <= (uint64_t)VEIN_XKB_MAX_KEYMAP_SIZE);

    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    CHECK(buf != NULL);
    pread_exact(fd, buf, (size_t)size);
    CHECK(buf[size - 1u] == '\0');

    close(fd);
    vein_xkb_destroy(h);
    *out_len = (size_t)size;
    return buf;
}

static void test_create_rmlvo_and_invalid_handles(void) {
    uint64_t us = vein_xkb_create_rmlvo("evdev", "pc105", "us", "", "");
    CHECK(us != 0u);

    VeinXkbKeyResult res;
    memset(&res, 0, sizeof(res));
    CHECK(vein_xkb_feed_key(us, 30u, 1u, &res) == 0);
    CHECK(res.keysym == (uint32_t)'a');
    CHECK(res.utf8_len == 1u && res.utf8[0] == (uint8_t)'a');
    CHECK(vein_xkb_feed_key(us, 30u, 0u, &res) == 0);

    // NULL vs empty-string fields both fall back to xkbcommon defaults.
    uint64_t def1 = vein_xkb_create_rmlvo(NULL, NULL, NULL, NULL, NULL);
    uint64_t def2 = vein_xkb_create_rmlvo("", "", "", "", "");
    CHECK(def1 != 0u && def2 != 0u && def1 != def2);
    CHECK(vein_xkb_feed_key(def1, 30u, 1u, &res) == 0);
    CHECK(vein_xkb_feed_key(def1, 30u, 0u, &res) == 0);

    // Bogus RMLVO layout must fail cleanly without handing out a slot.
    CHECK(vein_xkb_create_rmlvo(NULL, NULL, "vein-no-such-layout-deadbeef", NULL, NULL) == 0u);

    // Invalid handles are rejected before touching caller output.
    VeinXkbKeyResult sentinel;
    memset(&sentinel, 0x5A, sizeof(sentinel));
    const uint64_t bad_ids[] = { 0u, 65u, 1000000u, UINT64_MAX };
    for (size_t i = 0; i < sizeof(bad_ids) / sizeof(bad_ids[0]); i++) {
        uint64_t id = bad_ids[i];
        VeinXkbKeyResult out = sentinel;
        CHECK(vein_xkb_feed_key(id, 30u, 1u, &out) == -1);
        CHECK(memcmp(&out, &sentinel, sizeof(out)) == 0);
        uint32_t dep = 0x11111111u, lat = 0x22222222u, lock = 0x33333333u, grp = 0x44444444u;
        CHECK(vein_xkb_get_mods(id, &dep, &lat, &lock, &grp) == -1);
        CHECK(dep == 0x11111111u && lat == 0x22222222u && lock == 0x33333333u && grp == 0x44444444u);
        uint64_t out_size = 0xdeadbeefcafebabeULL;
        CHECK(vein_xkb_export_keymap_memfd(id, &out_size) == -1);
        CHECK(out_size == 0xdeadbeefcafebabeULL);
        vein_xkb_destroy(id);
        vein_xkb_destroy(id); // double destroy is a safe no-op
    }

    // NULL output pointer and optional get_mods pointers.
    CHECK(vein_xkb_feed_key(us, 30u, 1u, NULL) == -1);
    CHECK(vein_xkb_feed_key(us, 30u, 0u, &res) == 0);
    CHECK(vein_xkb_get_mods(us, NULL, NULL, NULL, NULL) == 0);
    CHECK(vein_xkb_export_keymap_memfd(us, NULL) == -1);

    // Stale handles: once destroyed, every entry point rejects the old ID.
    uint64_t stale = def2;
    vein_xkb_destroy(stale);
    vein_xkb_destroy(stale);
    CHECK(vein_xkb_feed_key(stale, 30u, 1u, &sentinel) == -1);
    CHECK(vein_xkb_get_mods(stale, NULL, NULL, NULL, NULL) == -1);
    uint64_t stale_sz = 12345u;
    CHECK(vein_xkb_export_keymap_memfd(stale, &stale_sz) == -1);
    CHECK(stale_sz == 12345u);

    vein_xkb_destroy(us);
    vein_xkb_destroy(def1);
}

static void test_fd_loader_hostile_inputs(const uint8_t *blob, size_t blob_len) {
    const uint8_t garbage[] = "this is definitely not a valid xkb keymap\n";
    size_t mid_len = blob_len / 2u;

    // Negative / closed / nonexistent fds.
    CHECK(vein_xkb_keymap_from_fd_safe(-1, blob_len) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(INT32_MIN, blob_len) == 0u);
    int closed_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(closed_fd >= 0);
    CHECK(close(closed_fd) == 0);
    CHECK(vein_xkb_keymap_from_fd_safe(closed_fd, blob_len) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(INT32_MAX, blob_len) == 0u);

    // Non-regular files (pipes, sockets, char devices, directories).
    int pipe_fds[2];
    CHECK(pipe(pipe_fds) == 0);
    CHECK(vein_xkb_keymap_from_fd_safe(pipe_fds[0], 64u) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(pipe_fds[1], 64u) == 0u);
    close(pipe_fds[0]);
    close(pipe_fds[1]);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    CHECK(vein_xkb_keymap_from_fd_safe(sv[0], 64u) == 0u);
    close(sv[0]);
    close(sv[1]);

    int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(null_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(null_fd, 64u) == 0u);
    close(null_fd);

    int dir_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dir_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(dir_fd, 64u) == 0u);
    close(dir_fd);

    // Size bounds: 0, >16 MiB, and uint64 wrap candidates never allocate/read.
    int small_fd = vein_xkb_create_test_memfd(garbage, sizeof(garbage) - 1u, sizeof(garbage) - 1u);
    CHECK(small_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(small_fd, 0u) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(small_fd, (uint64_t)VEIN_XKB_MAX_KEYMAP_SIZE + 1u) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(small_fd, UINT64_MAX) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(small_fd, UINT64_MAX - 15u) == 0u);
    // Exactly 16 MiB passes the cap check but must be rejected by st_size.
    CHECK(vein_xkb_keymap_from_fd_safe(small_fd, (uint64_t)VEIN_XKB_MAX_KEYMAP_SIZE) == 0u);
    // Exact small size matches st_size but malformed text is rejected by parser.
    CHECK(vein_xkb_keymap_from_fd_safe(small_fd, sizeof(garbage) - 1u) == 0u);
    close(small_fd);

    // Truncated memfd: st_size (truncate_size) < claimed_size must be rejected.
    int trunc_fd = vein_xkb_create_test_memfd(blob, blob_len, (uint64_t)mid_len);
    CHECK(trunc_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(trunc_fd, (uint64_t)blob_len) == 0u);
    // Claiming only the truncated prefix must also fail (incomplete syntax).
    CHECK(vein_xkb_keymap_from_fd_safe(trunc_fd, (uint64_t)mid_len) == 0u);
    // Shrinking claim to zero on a nonempty file is rejected.
    CHECK(vein_xkb_keymap_from_fd_safe(trunc_fd, 0u) == 0u);
    close(trunc_fd);

    // ftruncate-extended memfd pads trailing zeros beyond the keymap's NUL.
    uint64_t padded_len = (uint64_t)blob_len + 4096u;
    int pad_fd = vein_xkb_create_test_memfd(blob, blob_len, padded_len);
    CHECK(pad_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(pad_fd, padded_len) == 0u);
    // Claiming only the original blob length (excluding padding) is fine.
    uint64_t pad_ok = vein_xkb_keymap_from_fd_safe(pad_fd, (uint64_t)blob_len);
    CHECK(pad_ok != 0u);
    vein_xkb_destroy(pad_ok);
    close(pad_fd);

    // Degenerate empty test memfd.
    int empty_fd = vein_xkb_create_test_memfd(NULL, 0u, 0u);
    CHECK(empty_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(empty_fd, 0u) == 0u);
    CHECK(vein_xkb_keymap_from_fd_safe(empty_fd, 1u) == 0u);
    close(empty_fd);

    // Embedded NUL in the middle of the keymap text.
    uint8_t *nul_mid = (uint8_t *)malloc(blob_len);
    CHECK(nul_mid != NULL);
    memcpy(nul_mid, blob, blob_len);
    nul_mid[blob_len / 4u] = '\0';
    int mid_fd = vein_xkb_create_test_memfd(nul_mid, blob_len, (uint64_t)blob_len);
    CHECK(mid_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(mid_fd, (uint64_t)blob_len) == 0u);
    close(mid_fd);
    free(nul_mid);

    // Valid prefix + NUL + hostile trailing payload: must not silently accept
    // a truncated prefix when embedded NULs are present inside parse_len.
    uint8_t *nul_tail = (uint8_t *)malloc(blob_len + 64u);
    CHECK(nul_tail != NULL);
    memcpy(nul_tail, blob, blob_len - 1u);
    nul_tail[blob_len - 1u] = '\0';
    memset(nul_tail + blob_len, 'X', 64u);
    int tail_fd = vein_xkb_create_test_memfd(nul_tail, blob_len + 64u, (uint64_t)(blob_len + 64u));
    CHECK(tail_fd >= 0);
    CHECK(vein_xkb_keymap_from_fd_safe(tail_fd, (uint64_t)(blob_len + 64u)) == 0u);
    close(tail_fd);
    free(nul_tail);

    // Positive control: valid memfd with and without trailing NUL loads cleanly.
    int ok_fd = vein_xkb_create_test_memfd(blob, blob_len, (uint64_t)blob_len);
    CHECK(ok_fd >= 0);
    uint64_t loaded = vein_xkb_keymap_from_fd_safe(ok_fd, (uint64_t)blob_len);
    CHECK(loaded != 0u);
    VeinXkbKeyResult res;
    CHECK(vein_xkb_feed_key(loaded, 30u, 1u, &res) == 0);
    CHECK(res.keysym == (uint32_t)'a');
    vein_xkb_feed_key(loaded, 30u, 0u, &res);
    vein_xkb_destroy(loaded);
    close(ok_fd);

    int nonul_fd = vein_xkb_create_test_memfd(blob, blob_len - 1u, (uint64_t)(blob_len - 1u));
    CHECK(nonul_fd >= 0);
    uint64_t loaded_nonul = vein_xkb_keymap_from_fd_safe(nonul_fd, (uint64_t)(blob_len - 1u));
    CHECK(loaded_nonul != 0u);
    vein_xkb_destroy(loaded_nonul);
    close(nonul_fd);
}

static void test_export_keymap_memfd_seals(void) {
    uint64_t h = vein_xkb_create_rmlvo("evdev", "pc105", "us", NULL, NULL);
    CHECK(h != 0u);

    uint64_t size = 0;
    int fd = vein_xkb_export_keymap_memfd(h, &size);
    CHECK(fd >= 0);
    CHECK(size > 2u && size <= (uint64_t)INT32_MAX);

    int fd_flags = fcntl(fd, F_GETFD);
    CHECK(fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0);

    int seals = fcntl(fd, F_GET_SEALS);
    CHECK(seals >= 0);
    const int required_seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
    CHECK((seals & required_seals) == required_seals);

    struct stat st;
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_size == (off_t)size);

    // F_SEAL_WRITE blocks write() and writable shared mappings.
    errno = 0;
    ssize_t wn = write(fd, "Z", 1);
    CHECK(wn == -1 && (errno == EPERM || errno == EACCES));

    void *wmap = mmap(NULL, (size_t)size, PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(wmap == MAP_FAILED);

    // F_SEAL_GROW / F_SEAL_SHRINK block ftruncate in both directions.
    errno = 0;
    CHECK(ftruncate(fd, (off_t)(size + 4096u)) == -1 && (errno == EPERM || errno == EACCES));
    errno = 0;
    CHECK(ftruncate(fd, 1) == -1 && (errno == EPERM || errno == EACCES));

    // F_SEAL_SEAL prevents adding further seals.
    errno = 0;
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == -1 && (errno == EPERM || errno == EACCES));

    // Read-only mapping is still allowed; content ends with NUL and round-trips.
    uint8_t *map = (uint8_t *)mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    CHECK(map[size - 1u] == '\0');
    CHECK(strstr((const char *)map, "xkb_keymap") != NULL);
    CHECK(munmap(map, (size_t)size) == 0);

    // A sealed exported memfd is a regular file, so the safe loader accepts it.
    uint64_t reloaded = vein_xkb_keymap_from_fd_safe(fd, size);
    CHECK(reloaded != 0u);
    vein_xkb_destroy(reloaded);

    // Over-claiming past st_size on the exact-size sealed file must fail cleanly.
    CHECK(vein_xkb_keymap_from_fd_safe(fd, size + 1u) == 0u);

    close(fd);
    vein_xkb_destroy(h);
}

static void test_feed_key_hostile_values(void) {
    uint64_t h = vein_xkb_create_rmlvo("evdev", "pc105", "us", NULL, NULL);
    CHECK(h != 0u);

    const uint32_t keycodes[] = {
        0u, 1u, 8u, 30u, 255u, 256u, 65535u, 65536u,
        0x7fffffffu, 0x80000000u,
        UINT32_MAX - 8u, UINT32_MAX - 7u, UINT32_MAX - 1u, UINT32_MAX
    };
    const uint32_t pressed_vals[] = { 0u, 1u, 2u, UINT32_MAX };

    for (size_t i = 0; i < sizeof(keycodes) / sizeof(keycodes[0]); i++) {
        for (size_t j = 0; j < sizeof(pressed_vals) / sizeof(pressed_vals[0]); j++) {
            VeinXkbKeyResult res;
            memset(&res, 0xA5, sizeof(res));
            CHECK(vein_xkb_feed_key(h, keycodes[i], pressed_vals[j], &res) == 0);
            CHECK(res.utf8_len < (uint32_t)sizeof(res.utf8));
            CHECK(res.utf8[sizeof(res.utf8) - 1u] == 0u);
            CHECK(vein_xkb_feed_key(h, keycodes[i], 0u, &res) == 0);
        }
    }

    // Extreme codes must not leave stuck modifier state behind.
    uint32_t dep = 1u, lat = 1u, lock = 1u, grp = 1u;
    CHECK(vein_xkb_get_mods(h, &dep, &lat, &lock, &grp) == 0);
    CHECK(dep == 0u);

    vein_xkb_destroy(h);
}

static void test_slot_capacity_and_exhaustion(const uint8_t *blob, size_t blob_len) {
    int valid_fd = vein_xkb_create_test_memfd(blob, blob_len, (uint64_t)blob_len);
    CHECK(valid_fd >= 0);

    uint64_t handles[256];
    size_t count = 0;
    while (count < sizeof(handles) / sizeof(handles[0])) {
        uint64_t h = vein_xkb_create_rmlvo(NULL, NULL, "us", NULL, NULL);
        if (h == 0u) break;
        handles[count++] = h;
    }
    // Table is bounded (expected VEIN_MAX_XKB_STATES = 64), never unbounded.
    CHECK(count > 0u && count < sizeof(handles) / sizeof(handles[0]));
    CHECK(vein_xkb_create_rmlvo(NULL, NULL, "us", NULL, NULL) == 0u);

    // from_fd_safe must also fail cleanly (and free parsed keymap/context)
    // when all keymap slots are occupied.
    CHECK(vein_xkb_keymap_from_fd_safe(valid_fd, (uint64_t)blob_len) == 0u);

    for (size_t i = 0; i < count; i++) {
        vein_xkb_destroy(handles[i]);
    }

    // Freed slots are usable again after full teardown.
    uint64_t recycled = vein_xkb_create_rmlvo(NULL, NULL, "us", NULL, NULL);
    CHECK(recycled != 0u);
    vein_xkb_destroy(recycled);

    close(valid_fd);
}

int main(void) {
    size_t blob_len = 0;
    uint8_t *blob = make_keymap_blob(&blob_len);

    test_create_rmlvo_and_invalid_handles();
    test_fd_loader_hostile_inputs(blob, blob_len);
    test_export_keymap_memfd_seals();
    test_feed_key_hostile_values();
    test_slot_capacity_and_exhaustion(blob, blob_len);

    free(blob);
    printf("ok: c_input_xkb_safe_fd (%u checks passed)\n", g_checks);
    return 0;
}
