/*
 * Standalone ASan/UBSan regression harness for vein SHM buffer helpers:
 *   vein_wl_shm_copy_buffer / vein_wl_shm_write_buffer
 *
 * Exercises real libwayland-server wl_shm buffers backed by memfds:
 *   1. NULL dst / invalid handle / undersized dst_cap guards and bounds.
 *   2. Non-4bpp format (RGB565, C8) and narrow-stride rejection without SHM writes.
 *   3. Extreme reg_x/reg_y (INT32_MIN/INT32_MAX) overflow and huge src_stride offsets.
 *   4. Real memfd truncation SIGBUS recovery (-6), handler restoration and chaining.
 *   5. Multi-threaded concurrent SHM reads (valid + faulting truncated buffers).
 *
 * Note: libwayland-server's default wl_display_init_shm rejects non-ARGB/XRGB pool
 * formats at create_buffer time, so format/stride getter overrides via ELF --wrap
 * inject RGB565/C8 formats and narrow strides on real wl_shm_buffer resources.
 * Build & run inside `nix develop` (vein_wl_protocols.gen.c has pre-existing const
 * qualifier warnings, so compile it without -Werror):
 *
 *   B=$(mktemp -d)
 *   clang -std=gnu11 -Wall -Wextra -O1 -g -pthread \
 *     -fsanitize=address,undefined -fno-omit-frame-pointer \
 *     $(pkg-config --cflags wayland-server) -Ipkg/vein/c \
 *     -Wno-incompatible-pointer-types-discards-qualifiers \
 *     -c pkg/vein/c/vein_wl_protocols.gen.c -o "$B/vein_gen.o"
 *   clang -std=gnu11 -Wall -Wextra -Werror -O1 -g -pthread \
 *     -fsanitize=address,undefined -fno-omit-frame-pointer \
 *     $(pkg-config --cflags wayland-server) -Ipkg/vein/c \
 *     tests/c_wl_shm_sigbus.c pkg/vein/c/vein_wl_core.c "$B/vein_gen.o" \
 *     -Wl,--gc-sections -Wl,--wrap=wl_shm_buffer_get_format \
 *     -Wl,--wrap=wl_shm_buffer_get_stride \
 *     $(pkg-config --libs wayland-server) -lpthread -o "$B/c_wl_shm_sigbus"
 *   "$B/c_wl_shm_sigbus"
 */
#define _GNU_SOURCE
#include "vein_abi.h"
#include "vein_wl_protocols.gen.h"

#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#define WL_OPCODE_SURFACE_ATTACH 1u

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        g_checks++;                                                             \
        if (!(cond)) {                                                          \
            g_failures++;                                                       \
            fprintf(stderr, "FAIL [%s:%d]: ", __func__, __LINE__);              \
            fprintf(stderr, __VA_ARGS__);                                       \
            fprintf(stderr, "\n");                                              \
        }                                                                       \
    } while (0)

/* ELF --wrap overrides for injecting formats/strides libwayland rejects on wire. */
static int g_wrap_fmt_on = 0;
static uint32_t g_wrap_fmt = 0;
static int g_wrap_stride_on = 0;
static int32_t g_wrap_stride = 0;

uint32_t __real_wl_shm_buffer_get_format(const struct wl_shm_buffer *buffer);
int32_t __real_wl_shm_buffer_get_stride(const struct wl_shm_buffer *buffer);

uint32_t __wrap_wl_shm_buffer_get_format(const struct wl_shm_buffer *buffer) {
    if (g_wrap_fmt_on) return g_wrap_fmt;
    return __real_wl_shm_buffer_get_format(buffer);
}

int32_t __wrap_wl_shm_buffer_get_stride(const struct wl_shm_buffer *buffer) {
    if (g_wrap_stride_on) return g_wrap_stride;
    return __real_wl_shm_buffer_get_stride(buffer);
}

typedef struct {
    uint64_t disp_id;
    uint64_t client_id;
    uint64_t compositor_global;
    int server_fd;
    int client_fd;
    uint32_t next_client_obj_id; /* client-allocated ids start right above 5 */
    uint32_t compositor_id;      /* client-side object id of wl_compositor */
    uint32_t shm_id;             /* client-side object id of wl_shm */
} ShmFixture;

typedef struct {
    uint64_t buffer_obj_id;
    int memfd;
    uint32_t pool_size;
} ShmBuf;

static uint32_t rd_u32(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

static size_t wr_u32(uint8_t *dst, size_t off, uint32_t v) {
    memcpy(dst + off, &v, 4);
    return off + 4;
}

static size_t wr_str(uint8_t *dst, size_t off, const char *s) {
    size_t slen = strlen(s) + 1u;
    off = wr_u32(dst, off, (uint32_t)slen);
    memcpy(dst + off, s, slen);
    off += slen;
    while ((off & 3u) != 0) dst[off++] = 0;
    return off;
}

static int send_packet(int fd, const uint8_t *buf, size_t len, int pass_fd) {
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char cmsg_space[CMSG_SPACE(sizeof(int))];
    memset(cmsg_space, 0, sizeof(cmsg_space));
    if (pass_fd >= 0) {
        msg.msg_control = cmsg_space;
        msg.msg_controllen = sizeof(cmsg_space);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
    }
    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    return n == (ssize_t)len ? 0 : -1;
}

static int send_words(int fd, uint32_t obj, uint32_t opcode,
                      const uint32_t *words, size_t nwords, int pass_fd) {
    uint8_t buf[256];
    size_t len = 8u + nwords * 4u;
    if (len > sizeof(buf)) return -1;
    size_t off = wr_u32(buf, 0, obj);
    off = wr_u32(buf, off, ((uint32_t)len << 16) | (opcode & 0xFFFFu));
    for (size_t i = 0; i < nwords; i++) off = wr_u32(buf, off, words[i]);
    return send_packet(fd, buf, off, pass_fd);
}

static int send_bind(int fd, uint32_t registry_id, uint32_t global_name,
                     const char *iface, uint32_t version, uint32_t new_id) {
    uint8_t buf[256];
    size_t off = wr_u32(buf, 0, registry_id);
    off += 4u; /* size/opcode placeholder */
    off = wr_u32(buf, off, global_name);
    off = wr_str(buf, off, iface);
    off = wr_u32(buf, off, version);
    off = wr_u32(buf, off, new_id);
    wr_u32(buf, 4, ((uint32_t)off << 16) | 0u);
    return send_packet(fd, buf, off, -1);
}

static int fixture_init(ShmFixture *fx) {
    memset(fx, 0, sizeof(*fx));
    fx->server_fd = -1;
    fx->client_fd = -1;
    fx->disp_id = vein_wl_display_create();
    if (!fx->disp_id) return -1;
    fx->compositor_global = vein_wl_global_create(
        fx->disp_id, VEIN_IFACE_wl_compositor, 4u, 0u, 0u);
    if (!fx->compositor_global) return -2;
    if (vein_wl_shm_init(fx->disp_id) != 0) return -3;

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -4;
    fx->client_id = vein_wl_client_create_fd(fx->disp_id, sv[0], VEIN_CLIENT_CAP_DEFAULT);
    if (!fx->client_id) {
        close(sv[0]);
        close(sv[1]);
        return -5;
    }
    fx->server_fd = sv[0];
    fx->client_fd = sv[1];

    /* get_registry(new_id=2) + sync(new_id=3) */
    if (send_words(fx->client_fd, 1u, 1u, (const uint32_t[]){2u}, 1, -1) != 0) return -6;
    if (send_words(fx->client_fd, 1u, 0u, (const uint32_t[]){3u}, 1, -1) != 0) return -7;
    if (vein_wl_dispatch_once(fx->disp_id, 50) < 0) return -8;

    uint8_t rbuf[4096];
    ssize_t rn = recv(fx->client_fd, rbuf, sizeof(rbuf), MSG_DONTWAIT);
    if (rn <= 0) return -9;
    uint32_t shm_name = 0, comp_name = 0;
    for (size_t pos = 0; pos + 8u <= (size_t)rn;) {
        uint32_t sender = rd_u32(rbuf + pos);
        uint32_t hdr = rd_u32(rbuf + pos + 4u);
        uint32_t sz = hdr >> 16;
        uint32_t op = hdr & 0xFFFFu;
        if (sz < 8u || pos + sz > (size_t)rn) return -10;
        if (sender == 2u && op == 0u && sz >= 20u) {
            uint32_t gname = rd_u32(rbuf + pos + 8u);
            uint32_t slen = rd_u32(rbuf + pos + 12u);
            if (slen == 0 || pos + 16u + slen > pos + sz) return -11;
            const char *iface = (const char *)(rbuf + pos + 16u);
            if (strcmp(iface, "wl_shm") == 0) shm_name = gname;
            if (strcmp(iface, "wl_compositor") == 0) comp_name = gname;
        }
        pos += sz;
    }
    if (!shm_name || !comp_name) return -12;

    /* Sequential client object ids from 4 upward keep libwayland's id map happy. */
    if (send_bind(fx->client_fd, 2u, comp_name, "wl_compositor", 4u, 4u) != 0) return -13;
    if (vein_wl_dispatch_once(fx->disp_id, 50) < 0) return -14;
    if (send_bind(fx->client_fd, 2u, shm_name, "wl_shm", 1u, 5u) != 0) return -15;
    if (vein_wl_dispatch_once(fx->disp_id, 50) < 0) return -16;

    fx->compositor_id = 4u;
    fx->shm_id = 5u;
    fx->next_client_obj_id = 6u;
    /* Drain server events (wl_shm.format etc.) and vein-side events. */
    uint8_t scratch[4096];
    while (recv(fx->client_fd, scratch, sizeof(scratch), MSG_DONTWAIT) > 0) {}
    VeinWlEvent ev;
    uint8_t payload[64];
    while (vein_wl_pop_event(fx->disp_id, &ev, payload, sizeof(payload))) {}
    return 0;
}

static void fixture_destroy(ShmFixture *fx) {
    if (fx->client_fd >= 0) close(fx->client_fd);
    if (fx->disp_id) vein_wl_display_destroy(fx->disp_id);
    fx->client_fd = -1;
    fx->disp_id = 0;
}

static int make_memfd(size_t size, uint8_t fill_byte) {
    int fd = memfd_create("vein-shm-test", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }
    if (size > 0) {
        uint8_t *buf = (uint8_t *)malloc(size);
        if (!buf) {
            close(fd);
            return -1;
        }
        memset(buf, fill_byte, size);
        size_t written = 0;
        while (written < size) {
            ssize_t w = pwrite(fd, buf + written, size - written, (off_t)written);
            if (w <= 0) {
                free(buf);
                close(fd);
                return -1;
            }
            written += (size_t)w;
        }
        free(buf);
    }
    return fd;
}

/* Create a real wl_shm_buffer over wire and return vein's buffer_obj_id handle. */
static ShmBuf make_shm_buffer(ShmFixture *fx, uint32_t width, uint32_t height,
                              uint32_t stride, uint32_t format, uint8_t fill_byte) {
    ShmBuf out = {0, -1, 0};
    uint64_t total = (uint64_t)stride * (uint64_t)height;
    if (total == 0 || total > 16u * 1024u * 1024u) return out;
    uint32_t pool_size = (uint32_t)total;
    int mfd = make_memfd(pool_size, fill_byte);
    if (mfd < 0) return out;

    uint32_t pool_id = fx->next_client_obj_id++;
    uint32_t buf_id = fx->next_client_obj_id++;
    uint32_t surf_id = fx->next_client_obj_id++;

    if (send_words(fx->client_fd, fx->shm_id, 0u,
                   (const uint32_t[]){pool_id, pool_size}, 2, mfd) != 0) {
        close(mfd);
        return out;
    }
    if (send_words(fx->client_fd, pool_id, 0u,
                   (const uint32_t[]){buf_id, 0u, width, height, stride, format}, 6, -1) != 0) {
        close(mfd);
        return out;
    }
    if (send_words(fx->client_fd, fx->compositor_id, 0u,
                   (const uint32_t[]){surf_id}, 1, -1) != 0) {
        close(mfd);
        return out;
    }
    if (send_words(fx->client_fd, surf_id, WL_OPCODE_SURFACE_ATTACH,
                   (const uint32_t[]){buf_id, 0u, 0u}, 3, -1) != 0) {
        close(mfd);
        return out;
    }

    uint64_t obj_id = 0;
    VeinWlEvent ev;
    uint8_t payload[4096];
    for (int round = 0; round < 10 && !obj_id; round++) {
        vein_wl_dispatch_once(fx->disp_id, 50);
        while (vein_wl_pop_event(fx->disp_id, &ev, payload, sizeof(payload))) {
            if (ev.kind == VEIN_WL_EV_REQUEST &&
                ev.iface_idx == VEIN_IFACE_wl_surface &&
                ev.opcode == WL_OPCODE_SURFACE_ATTACH &&
                ev.arg_count > 0 && ev.args[0].obj_id != 0) {
                obj_id = ev.args[0].obj_id;
            }
        }
    }
    if (!obj_id) {
        close(mfd);
        return out;
    }
    out.buffer_obj_id = obj_id;
    out.memfd = mfd;
    out.pool_size = pool_size;
    return out;
}

static int read_memfd_bytes(int fd, uint8_t *dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t r = pread(fd, dst + got, len - got, (off_t)got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int bytes_all(const uint8_t *p, size_t n, uint8_t val) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != val) return 0;
    }
    return 1;
}

static void test_null_dst_and_bounds(ShmFixture *fx) {
    ShmBuf b = make_shm_buffer(fx, 16u, 16u, 64u, 0u, 0x3Cu);
    CHECK(b.buffer_obj_id != 0 && b.memfd >= 0, "setup valid ARGB8888 buffer failed");
    if (!b.buffer_obj_id) return;

    size_t cap = 4096;
    uint8_t *dst = (uint8_t *)malloc(cap);
    CHECK(dst != NULL, "malloc dst");
    if (!dst) {
        close(b.memfd);
        return;
    }
    memset(dst, 0xAA, cap);
    VeinShmCopyMeta meta;
    memset(&meta, 0xAA, sizeof(meta));

    /* NULL dst must be rejected before touching out_meta or dst. */
    int32_t rc = vein_wl_shm_copy_buffer(b.buffer_obj_id, NULL, b.pool_size, &meta);
    CHECK(rc == -1, "NULL dst expected -1, got %d", rc);
    CHECK(bytes_all((const uint8_t *)&meta, sizeof(meta), 0xAA),
          "NULL dst must not write out_meta");
    CHECK(bytes_all(dst, cap, 0xAA), "NULL dst modified dst buffer");

    /* NULL out_meta, stale/invalid handles, and undersized dst_cap. */
    CHECK(vein_wl_shm_copy_buffer(b.buffer_obj_id, dst, b.pool_size, NULL) == -1,
          "NULL out_meta expected -1");
    CHECK(vein_wl_shm_copy_buffer(0u, dst, b.pool_size, &meta) == -1,
          "zero buffer_obj_id expected -1");
    CHECK(vein_wl_shm_copy_buffer(0xDEADBEEFu, dst, b.pool_size, &meta) == -1,
          "unknown buffer_obj_id expected -1");
    CHECK(bytes_all(dst, cap, 0xAA), "rejected calls must not touch dst");

    memset(&meta, 0, sizeof(meta));
    rc = vein_wl_shm_copy_buffer(b.buffer_obj_id, dst, b.pool_size - 1u, &meta);
    CHECK(rc == -4, "dst_cap < stride*h expected -4, got %d", rc);
    CHECK(bytes_all(dst, cap, 0xAA), "dst_cap < total must not write dst");

    /* Valid copy: exact bounds and metadata. */
    rc = vein_wl_shm_copy_buffer(b.buffer_obj_id, dst, b.pool_size, &meta);
    CHECK(rc == 0, "valid copy expected 0, got %d", rc);
    CHECK(meta.width == 16u && meta.height == 16u && meta.stride == 64u &&
          meta.format == 0u && meta.offset == 0 && meta.data_len == 1024u,
          "unexpected metadata w=%u h=%u stride=%u fmt=%u off=%d len=%u",
          meta.width, meta.height, meta.stride, meta.format, meta.offset, meta.data_len);
    CHECK(bytes_all(dst, b.pool_size, 0x3Cu), "copied pixel data mismatch");
    CHECK(bytes_all(dst + b.pool_size, cap - b.pool_size, 0xAA),
          "copy wrote past data_len into canary tail");

    free(dst);
    close(b.memfd);
}

static void test_format_and_stride_rejection(ShmFixture *fx) {
    const uint32_t bad_fmts[] = { WL_SHM_FORMAT_RGB565, WL_SHM_FORMAT_C8 };
    const char *fmt_names[] = { "RGB565", "C8" };
    size_t snap_len = 1024;
    uint8_t *after = (uint8_t *)malloc(snap_len);
    uint8_t *src = (uint8_t *)malloc(4096);
    CHECK(after && src, "alloc scratch buffers");
    if (!after || !src) {
        free(after); free(src);
        return;
    }
    memset(src, 0x77, 4096);

    ShmBuf b = make_shm_buffer(fx, 16u, 16u, 64u, 0u, 0x5Au);
    CHECK(b.buffer_obj_id != 0, "setup buffer for format/stride tests failed");
    if (b.buffer_obj_id) {
        for (size_t i = 0; i < sizeof(bad_fmts) / sizeof(bad_fmts[0]); i++) {
            g_wrap_fmt = bad_fmts[i];
            g_wrap_fmt_on = 1;
            int32_t rc = vein_wl_shm_write_buffer(b.buffer_obj_id, src, 4096u,
                                                 16u, 16u, 64u, 0, 0);
            g_wrap_fmt_on = 0;
            CHECK(rc == -3, "non-4bpp %s write_buffer expected -3, got %d",
                  fmt_names[i], rc);
            CHECK(read_memfd_bytes(b.memfd, after, snap_len) == 0 &&
                  bytes_all(after, snap_len, 0x5Au),
                  "non-4bpp %s rejection modified SHM bytes", fmt_names[i]);
        }

        const int32_t bad_strides[] = { 16, 32, 63, 1 };
        for (size_t i = 0; i < sizeof(bad_strides) / sizeof(bad_strides[0]); i++) {
            g_wrap_stride = bad_strides[i];
            g_wrap_stride_on = 1;
            int32_t rc = vein_wl_shm_write_buffer(b.buffer_obj_id, src, 4096u,
                                                 16u, 16u, 64u, 0, 0);
            g_wrap_stride_on = 0;
            CHECK(rc == -3, "narrow stride %d expected -3, got %d", bad_strides[i], rc);
            CHECK(read_memfd_bytes(b.memfd, after, snap_len) == 0 &&
                  bytes_all(after, snap_len, 0x5Au),
                  "narrow stride %d rejection modified SHM bytes", bad_strides[i]);
        }
        close(b.memfd);
    }

    /* Positive control: padded stride (80 >= 16*4) succeeds and preserves padding. */
    ShmBuf pad = make_shm_buffer(fx, 16u, 16u, 80u, 0u, 0x5Au);
    CHECK(pad.buffer_obj_id != 0, "setup padded-stride buffer failed");
    if (pad.buffer_obj_id) {
        int32_t rc = vein_wl_shm_write_buffer(pad.buffer_obj_id, src, 4096u,
                                             16u, 16u, 64u, 0, 0);
        CHECK(rc == 0, "padded stride 80 write_buffer expected 0, got %d", rc);
        uint8_t *pool_img = (uint8_t *)malloc(pad.pool_size);
        CHECK(pool_img != NULL, "malloc pool_img");
        if (pool_img && read_memfd_bytes(pad.memfd, pool_img, pad.pool_size) == 0) {
            int ok = 1;
            for (int r = 0; r < 16; r++) {
                const uint8_t *row = pool_img + (size_t)r * 80u;
                for (int c = 0; c < 64; c++) if (row[c] != 0x77u) ok = 0;
                for (int c = 64; c < 80; c++) if (row[c] != 0x5Au) ok = 0;
            }
            CHECK(ok, "padded stride row pixels/padding mismatch");
        }
        free(pool_img);
        close(pad.memfd);
    }
    free(after); free(src);
}

static void check_row_padding_canary(const char *label, const uint8_t *img,
                                     int h, int row_bytes, int stride,
                                     uint8_t canary) {
    int ok = 1;
    for (int r = 0; r < h; r++) {
        const uint8_t *row = img + (size_t)r * (size_t)stride;
        for (int i = row_bytes; i < stride; i++) {
            if (row[i] != canary) ok = 0;
        }
    }
    CHECK(ok, "%s: row padding overwritten", label);
}

static void fill_memfd_solid(int fd, size_t len, uint8_t val) {
    uint8_t *tmp = (uint8_t *)malloc(len);
    CHECK(tmp != NULL, "fill_memfd_solid malloc");
    if (!tmp) return;
    memset(tmp, val, len);
    size_t off = 0;
    while (off < len) {
        ssize_t w = pwrite(fd, tmp + off, len - off, (off_t)off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    free(tmp);
}

static void test_coordinate_overflow(ShmFixture *fx) {
    const int w = 8, h = 8, stride = 48, row_bytes = 32;
    ShmBuf b = make_shm_buffer(fx, (uint32_t)w, (uint32_t)h, (uint32_t)stride, 0u, 0xABu);
    CHECK(b.buffer_obj_id != 0, "setup overflow test buffer failed");
    if (!b.buffer_obj_id) return;

    uint8_t src[64];
    for (size_t i = 0; i < sizeof(src); i++) src[i] = (uint8_t)(i + 1u);
    uint8_t *img = (uint8_t *)malloc(b.pool_size);
    CHECK(img != NULL, "malloc img");
    if (!img) { close(b.memfd); return; }

    struct {
        const char *name;
        int32_t rx, ry;
    } cases[] = {
        { "INT32_MAX/0", INT32_MAX, 0 },
        { "0/INT32_MAX", 0, INT32_MAX },
        { "INT32_MIN/INT32_MIN", INT32_MIN, INT32_MIN },
        { "INT32_MIN+2/0", INT32_MIN + 2, 0 },
        { "INT32_MAX-2/INT32_MAX-2", INT32_MAX - 2, INT32_MAX - 2 },
        { "INT32_MAX/INT32_MIN", INT32_MAX, INT32_MIN },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        fill_memfd_solid(b.memfd, b.pool_size, 0xABu);
        int32_t rc = vein_wl_shm_write_buffer(b.buffer_obj_id, src, sizeof(src),
                                             4u, 4u, 16u, cases[c].rx, cases[c].ry);
        CHECK(rc == 0, "write_buffer %s expected 0, got %d", cases[c].name, rc);
        int read_ok = (read_memfd_bytes(b.memfd, img, b.pool_size) == 0);
        CHECK(read_ok, "pread after %s failed", cases[c].name);
        if (!read_ok) continue;
        check_row_padding_canary(cases[c].name, img, h, row_bytes, stride, 0xABu);

        /* Verify every pixel's exact color per the documented bounds rules. */
        int pixels_ok = 1;
        for (int r = 0; r < h; r++) {
            const uint8_t *row = img + (size_t)r * (size_t)stride;
            int64_t sy = (int64_t)cases[c].ry + (int64_t)r;
            for (int col = 0; col < w; col++) {
                int64_t sx = (int64_t)cases[c].rx + (int64_t)col;
                uint8_t exp[4];
                if (sy < 0 || sy >= 4) {
                    exp[0] = exp[1] = exp[2] = exp[3] = 0u;
                } else if (sx < 0 || sx >= 4) {
                    exp[0] = 0u; exp[1] = 0u; exp[2] = 0u; exp[3] = 0xFFu;
                } else {
                    size_t soff = (size_t)sy * 16u + (size_t)sx * 4u;
                    memcpy(exp, src + soff, 4);
                }
                if (memcmp(row + (size_t)col * 4u, exp, 4) != 0) pixels_ok = 0;
            }
        }
        CHECK(pixels_ok, "%s pixel values mismatch expected out-of-bounds fill",
              cases[c].name);
    }

    /* Huge src_stride: row_off overflows src_len for rows >= 1 without wrapping. */
    fill_memfd_solid(b.memfd, b.pool_size, 0xABu);
    int32_t rc = vein_wl_shm_write_buffer(b.buffer_obj_id, src, sizeof(src),
                                         16u, 16u, UINT32_MAX, 0, 0);
    CHECK(rc == 0, "huge src_stride expected 0, got %d", rc);
    if (read_memfd_bytes(b.memfd, img, b.pool_size) == 0) {
        check_row_padding_canary("huge src_stride", img, h, row_bytes, stride, 0xABu);
        int ok = 1;
        for (int r = 0; r < h; r++) {
            const uint8_t *row = img + (size_t)r * (size_t)stride;
            for (int col = 0; col < w; col++) {
                uint8_t exp[4];
                if (r == 0) {
                    memcpy(exp, src + (size_t)col * 4u, 4);
                } else {
                    exp[0] = 0u; exp[1] = 0u; exp[2] = 0u; exp[3] = 0xFFu;
                }
                if (memcmp(row + (size_t)col * 4u, exp, 4) != 0) ok = 0;
            }
        }
        CHECK(ok, "huge src_stride row 0 / OOB rows mismatch");
    }

    /* Truncated src_len (< 4 bytes at soff) yields border pixels without OOB reads. */
    rc = vein_wl_shm_write_buffer(b.buffer_obj_id, src, 3u, 16u, 16u, 64u, 0, 0);
    CHECK(rc == 0, "short src_len expected 0, got %d", rc);
    if (read_memfd_bytes(b.memfd, img, b.pool_size) == 0) {
        int ok = 1;
        for (int r = 0; r < h; r++) {
            const uint8_t *row = img + (size_t)r * (size_t)stride;
            for (int col = 0; col < w; col++) {
                const uint8_t *p = row + (size_t)col * 4u;
                if (!(p[0] == 0u && p[1] == 0u && p[2] == 0u && p[3] == 0xFFu)) ok = 0;
            }
        }
        CHECK(ok, "short src_len should fill border pixels {0,0,0,0xff}");
    }

    free(img);
    close(b.memfd);
}

static _Atomic int g_outer_sigbus_hits = 0;
static void outer_sigbus_handler(int sig, siginfo_t *info, void *ctx) {
    (void)sig; (void)info; (void)ctx;
    atomic_fetch_add_explicit(&g_outer_sigbus_hits, 1, memory_order_relaxed);
}

static int sigbus_same_handler(const struct sigaction *a, const struct sigaction *b) {
    if (a->sa_handler != b->sa_handler) return 0;
    if ((a->sa_flags & SA_SIGINFO) != (b->sa_flags & SA_SIGINFO)) return 0;
    return 1;
}

static void test_truncation_sigbus_recovery(ShmFixture *fx) {
    struct sigaction prev_sa, test_sa, check_sa;
    memset(&test_sa, 0, sizeof(test_sa));
    test_sa.sa_sigaction = outer_sigbus_handler;
    test_sa.sa_flags = SA_SIGINFO;
    sigemptyset(&test_sa.sa_mask);
    CHECK(sigaction(SIGBUS, &test_sa, &prev_sa) == 0, "install custom SIGBUS handler");

    /* 1. copy_buffer on fully truncated memfd recovers with -6 and restores handler. */
    ShmBuf bc = make_shm_buffer(fx, 16u, 16u, 64u, 0u, 0x11u);
    CHECK(bc.buffer_obj_id != 0, "setup copy SIGBUS buffer");
    if (bc.buffer_obj_id) {
        uint8_t *dst = (uint8_t *)malloc(4096);
        VeinShmCopyMeta meta;
        CHECK(dst != NULL, "malloc copy dst");
        if (dst) {
            int32_t rc_ok = vein_wl_shm_copy_buffer(bc.buffer_obj_id, dst, 1024u, &meta);
            CHECK(rc_ok == 0, "pre-truncate copy expected 0, got %d", rc_ok);
            CHECK(ftruncate(bc.memfd, 0) == 0, "ftruncate memfd to 0");
            atomic_store(&g_outer_sigbus_hits, 0);
            int32_t rc = vein_wl_shm_copy_buffer(bc.buffer_obj_id, dst, 1024u, &meta);
            CHECK(rc == -6, "truncated memfd copy expected -6 (SIGBUS caught), got %d", rc);
            CHECK(atomic_load(&g_outer_sigbus_hits) == 0,
                  "guarded SIGBUS leaked to outer handler");
            CHECK(sigaction(SIGBUS, NULL, &check_sa) == 0 &&
                  sigbus_same_handler(&test_sa, &check_sa),
                  "SIGBUS disposition not restored after fault recovery");
            /* Fault outside guarded section must chain to our outer handler once. */
            raise(SIGBUS);
            CHECK(atomic_load(&g_outer_sigbus_hits) == 1,
                  "post-recovery SIGBUS did not chain cleanly (count=%d)",
                  atomic_load(&g_outer_sigbus_hits));
            free(dst);
        }
        close(bc.memfd);
    }

    /* 2. Partial truncation (buffer spans 4 pages, memfd cut to 1 page). */
    ShmBuf bp = make_shm_buffer(fx, 64u, 64u, 256u, 0u, 0x22u);
    CHECK(bp.buffer_obj_id != 0 && bp.pool_size == 16384u, "setup partial trunc buffer");
    if (bp.buffer_obj_id) {
        uint8_t *dst = (uint8_t *)malloc(bp.pool_size);
        VeinShmCopyMeta meta;
        CHECK(dst != NULL, "malloc partial dst");
        if (dst) {
            CHECK(ftruncate(bp.memfd, 4096) == 0, "partial ftruncate to 4096");
            atomic_store(&g_outer_sigbus_hits, 0);
            int32_t rc = vein_wl_shm_copy_buffer(bp.buffer_obj_id, dst, bp.pool_size, &meta);
            CHECK(rc == -6, "partially truncated copy expected -6, got %d", rc);
            CHECK(atomic_load(&g_outer_sigbus_hits) == 0,
                  "partial trunc SIGBUS leaked to outer handler");
            free(dst);
        }
        close(bp.memfd);
    }

    /* 3. write_buffer on truncated memfd recovers with -6 and restores handler. */
    ShmBuf bw = make_shm_buffer(fx, 16u, 16u, 64u, 0u, 0x33u);
    CHECK(bw.buffer_obj_id != 0, "setup write SIGBUS buffer");
    if (bw.buffer_obj_id) {
        uint8_t *src = (uint8_t *)calloc(1, 1024);
        CHECK(src != NULL, "calloc write src");
        if (src) {
            CHECK(ftruncate(bw.memfd, 0) == 0, "ftruncate write memfd to 0");
            atomic_store(&g_outer_sigbus_hits, 0);
            int32_t rc = vein_wl_shm_write_buffer(bw.buffer_obj_id, src, 1024u,
                                                 16u, 16u, 64u, 0, 0);
            CHECK(rc == -6, "truncated memfd write expected -6, got %d", rc);
            CHECK(atomic_load(&g_outer_sigbus_hits) == 0,
                  "write SIGBUS leaked to outer handler");
            CHECK(sigaction(SIGBUS, NULL, &check_sa) == 0 &&
                  sigbus_same_handler(&test_sa, &check_sa),
                  "SIGBUS disposition not restored after write fault");
            free(src);
        }
        close(bw.memfd);
    }

    CHECK(sigaction(SIGBUS, &prev_sa, NULL) == 0, "restore original SIGBUS handler");
}

typedef struct {
    uint64_t buf_ids[2];
    uint8_t expected_fill[2];
    int read_truncated;
    int errors;
} ReaderArg;

static void *reader_thread_main(void *arg) {
    ReaderArg *ra = (ReaderArg *)arg;
    const size_t cap = 16384;
    uint8_t *dst = (uint8_t *)malloc(cap);
    if (!dst) {
        ra->errors++;
        return NULL;
    }
    memset(dst, 0, cap);
    for (int iter = 0; iter < 200; iter++) {
        uint64_t id = ra->buf_ids[iter & 1];
        uint8_t want = ra->expected_fill[iter & 1];
        VeinShmCopyMeta meta;
        memset(&meta, 0, sizeof(meta));
        memset(dst, 0, 4096);
        int32_t rc = vein_wl_shm_copy_buffer(id, dst, cap, &meta);
        if (ra->read_truncated) {
            if (rc != -6) ra->errors++;
        } else {
            if (rc != 0 || meta.data_len != 4096u ||
                !bytes_all(dst, 4096, want) ||
                !bytes_all(dst + 4096, 64, 0x00)) {
                ra->errors++;
            }
        }
    }
    free(dst);
    return NULL;
}

static void test_concurrent_shm_reads(ShmFixture *fx) {
    struct sigaction prev_sa, test_sa, check_sa;
    memset(&test_sa, 0, sizeof(test_sa));
    test_sa.sa_sigaction = outer_sigbus_handler;
    test_sa.sa_flags = SA_SIGINFO;
    sigemptyset(&test_sa.sa_mask);
    CHECK(sigaction(SIGBUS, &test_sa, &prev_sa) == 0, "install concurrency SIGBUS handler");

    ShmBuf valid_a = make_shm_buffer(fx, 32u, 32u, 128u, 0u, 0x21u);
    ShmBuf valid_b = make_shm_buffer(fx, 32u, 32u, 128u, 0u, 0x42u);
    ShmBuf trunc_a = make_shm_buffer(fx, 32u, 32u, 128u, 0u, 0x51u);
    ShmBuf trunc_b = make_shm_buffer(fx, 32u, 32u, 128u, 0u, 0x52u);
    CHECK(valid_a.buffer_obj_id && valid_b.buffer_obj_id &&
          trunc_a.buffer_obj_id && trunc_b.buffer_obj_id,
          "setup concurrent SHM buffers failed");
    CHECK(ftruncate(trunc_a.memfd, 0) == 0 && ftruncate(trunc_b.memfd, 0) == 0,
          "truncate concurrent memfds");

    if (valid_a.buffer_obj_id && valid_b.buffer_obj_id &&
        trunc_a.buffer_obj_id && trunc_b.buffer_obj_id) {
        enum { NTHREADS = 8 };
        pthread_t threads[NTHREADS];
        ReaderArg args[NTHREADS];
        atomic_store(&g_outer_sigbus_hits, 0);

        for (int t = 0; t < NTHREADS; t++) {
            memset(&args[t], 0, sizeof(args[t]));
            int is_trunc = (t % 2) == 1;
            args[t].read_truncated = is_trunc;
            if (is_trunc) {
                args[t].buf_ids[0] = trunc_a.buffer_obj_id;
                args[t].buf_ids[1] = trunc_b.buffer_obj_id;
            } else {
                args[t].buf_ids[0] = valid_a.buffer_obj_id;
                args[t].buf_ids[1] = valid_b.buffer_obj_id;
                args[t].expected_fill[0] = 0x21u;
                args[t].expected_fill[1] = 0x42u;
            }
            int pc = pthread_create(&threads[t], NULL, reader_thread_main, &args[t]);
            CHECK(pc == 0, "pthread_create %d failed rc=%d", t, pc);
        }
        for (int t = 0; t < NTHREADS; t++) {
            int pc = pthread_join(threads[t], NULL);
            CHECK(pc == 0, "pthread_join %d failed rc=%d", t, pc);
            CHECK(args[t].errors == 0,
                  "reader thread %d had %d copy errors", t, args[t].errors);
        }
        CHECK(atomic_load(&g_outer_sigbus_hits) == 0,
              "concurrent guarded faults leaked to outer SIGBUS handler (%d)",
              atomic_load(&g_outer_sigbus_hits));
        CHECK(sigaction(SIGBUS, NULL, &check_sa) == 0 &&
              sigbus_same_handler(&test_sa, &check_sa),
              "SIGBUS disposition corrupted by concurrent reads");
        raise(SIGBUS);
        CHECK(atomic_load(&g_outer_sigbus_hits) == 1,
              "post-concurrency SIGBUS failed to chain to previous handler");
    }

    close(valid_a.memfd);
    close(valid_b.memfd);
    close(trunc_a.memfd);
    close(trunc_b.memfd);
    CHECK(sigaction(SIGBUS, &prev_sa, NULL) == 0, "restore original SIGBUS after threads");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    /* Watchdog: infinite SIGBUS fault loops or deadlocks abort with non-zero status. */
    alarm(90);

    ShmFixture fx;
    int frc = fixture_init(&fx);
    if (frc != 0) {
        fprintf(stderr, "fixture_init failed: %d\n", frc);
        fixture_destroy(&fx);
        return 2;
    }

    test_null_dst_and_bounds(&fx);
    printf("[done] NULL dst and copy bounds guards\n");
    test_format_and_stride_rejection(&fx);
    printf("[done] non-4bpp and narrow-stride rejection\n");
    test_coordinate_overflow(&fx);
    printf("[done] extreme reg_x/reg_y and src offset bounds\n");
    test_truncation_sigbus_recovery(&fx);
    printf("[done] real memfd truncation SIGBUS recovery\n");
    test_concurrent_shm_reads(&fx);
    printf("[done] multi-threaded concurrent SHM reads\n");

    fixture_destroy(&fx);
    printf("c_wl_shm_sigbus: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
