// Standalone ASan/UBSan bounds harness for pkg/vein/c/vein_gles.c.
//
// Build (from repo root):
//   clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
//     -Ipkg/vein/c $(pkg-config --cflags egl glesv2 libdrm) \
//     tests/c_gles_surfaceless_bounds.c pkg/vein/c/vein_gles.c \
//     $(pkg-config --libs egl glesv2 libdrm) -o gles && ./gles
//
// The harness exits 0 after skipping GPU-only assertions when headless
// surfaceless EGL (EGL_MESA_platform_surfaceless) is unavailable.

#include "vein_gles.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// vein_gles.c also carries a GBM entry point that references libgbm even
// though the harness only exercises the surfaceless path. The card's
// standalone link line omits -lgbm, so provide weak fallbacks for the two
// GBM symbols; libgbm's strong definitions can still interpose when linked.
struct gbm_device;
__attribute__((weak)) struct gbm_device *gbm_create_device(int fd);
__attribute__((weak)) void gbm_device_destroy(struct gbm_device *gbm);
__attribute__((weak)) struct gbm_device *gbm_create_device(int fd) {
    (void)fd;
    return NULL;
}
__attribute__((weak)) void gbm_device_destroy(struct gbm_device *gbm) {
    (void)gbm;
}

static int g_fail = 0;

static void check_impl(int cond, const char *expr, int line) {
    if (!cond) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        g_fail = 1;
    }
}

#define CHECK(cond) check_impl((cond) ? 1 : 0, #cond, __LINE__)

static void test_invalid_handles(void) {
    uint8_t px[16];
    memset(px, 0x33, sizeof(px));
    uint32_t fourcc = DRM_FORMAT_ARGB8888;

    CHECK(vein_gles_make_current(0u) == -1);
    CHECK(vein_gles_is_gles3(0u) == 0);
    CHECK(vein_gles_background_effects_available(0u) == 0);

    CHECK(vein_gles_create_fbo(0u, 8, 8, fourcc) == 0u);
    CHECK(vein_gles_create_fbo(0u, -1, 8, fourcc) == 0u);
    CHECK(vein_gles_bind_fbo(0u, 1u, 8, 8) == -1);
    CHECK(vein_gles_upload_shm(0u, px, 2, 2, 8, fourcc) == 0u);
    CHECK(vein_gles_import_dmabuf(0u, NULL) == 0u);
    CHECK(vein_gles_read_pixels(0u, 0u, 0, 0, 2, 2, px, sizeof(px)) == -1);
    CHECK(vein_gles_export_dmabuf(0u, 1u, NULL, NULL, NULL, NULL) == -1);

    CHECK(vein_gles_draw_solid(0u, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1.0f, 8, 8) == -1);
    CHECK(vein_gles_draw_texture(0u, 1u, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1.0f, 0u, 0u, 8, 8) == -1);
    CHECK(vein_gles_blur_region(0u, 1u, 0, 0, 1, 1, 0, 0, 0, 0, 1.0f, 1.0f, 8, 8) == -1);

    vein_gles_destroy_fbo(0u, 1u);
    vein_gles_destroy_texture(0u, 1u);
    vein_gles_clear(0u, 0.0f, 0.0f, 0.0f, 1.0f);
    vein_gles_set_scissor(0u, 0, 0, 4, 4, 8);
    vein_gles_disable_scissor(0u);
    vein_gles_destroy(0u);
}

static void test_uploads(uint64_t ctx) {
    uint8_t shm[16 * 4];
    memset(shm, 0x80, sizeof(shm));

    CHECK(vein_gles_upload_shm(ctx, NULL, 4, 4, 16, DRM_FORMAT_ARGB8888) == 0u);
    CHECK(vein_gles_upload_shm(ctx, shm, 0, 4, 16, DRM_FORMAT_ARGB8888) == 0u);
    CHECK(vein_gles_upload_shm(ctx, shm, 4, 0, 16, DRM_FORMAT_ARGB8888) == 0u);
    // Stride narrower than width*4 is rejected.
    CHECK(vein_gles_upload_shm(ctx, shm, 4, 4, 15, DRM_FORMAT_ARGB8888) == 0u);
    CHECK(vein_gles_upload_shm(ctx, shm, 4, 4, 0, DRM_FORMAT_ARGB8888) == 0u);
    // Huge width with a narrow stride still trips the width*4 guard without wrap.
    CHECK(vein_gles_upload_shm(ctx, shm, 0xFFFFFFFFu, 4, 16, DRM_FORMAT_ARGB8888) == 0u);
    // Unknown / planar YUV fourccs are rejected by the fourcc matrix.
    CHECK(vein_gles_upload_shm(ctx, shm, 4, 4, 16, 0xdeadbeefu) == 0u);
    CHECK(vein_gles_upload_shm(ctx, shm, 4, 4, 16, DRM_FORMAT_NV12) == 0u);

    // Width*4 wrap and height-extreme requests must be rejected without
    // touching the pixel buffer. Use an unmapped fourcc so the internal
    // loop returns on row 0 if the allocation itself is overcommitted.
    CHECK(vein_gles_upload_shm(ctx, shm, 0x40000000u, 1u, 0u, 0xdeadbeefu) == 0u);
    CHECK(vein_gles_upload_shm(ctx, shm, 1u, 0xFFFFFFFFu, 4u, 0xdeadbeefu) == 0u);

    static const uint32_t fourccs[] = {
        DRM_FORMAT_ARGB8888,
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_XBGR8888,
        DRM_FORMAT_ABGR8888,
    };
    for (size_t i = 0; i < sizeof(fourccs) / sizeof(fourccs[0]); i++) {
        uint64_t tex = vein_gles_upload_shm(ctx, shm, 4, 4, 16, fourccs[i]);
        CHECK(tex != 0u);
        if (tex != 0u) vein_gles_destroy_texture(ctx, tex);
    }
}

static void test_import_dmabuf(uint64_t ctx) {
    VeinGlesDmabuf d;
    memset(&d, 0, sizeof(d));
    d.width = 4;
    d.height = 4;
    d.fourcc = DRM_FORMAT_ARGB8888;
    d.num_planes = 1;
    d.fds[0] = -1;
    d.strides[0] = 16;
    d.modifiers[0] = DRM_FORMAT_MOD_LINEAR;

    CHECK(vein_gles_import_dmabuf(ctx, NULL) == 0u);
    CHECK(vein_gles_import_dmabuf(ctx, &d) == 0u); // negative fd

    d.num_planes = 0;
    CHECK(vein_gles_import_dmabuf(ctx, &d) == 0u);
    d.num_planes = VEIN_GLES_MAX_PLANES + 1u;
    CHECK(vein_gles_import_dmabuf(ctx, &d) == 0u);
    d.num_planes = 1;
    d.width = 0;
    CHECK(vein_gles_import_dmabuf(ctx, &d) == 0u);
    d.width = 4;
    d.height = 0;
    CHECK(vein_gles_import_dmabuf(ctx, &d) == 0u);

    d.height = 4;
    d.fourcc = DRM_FORMAT_NV12;
    d.num_planes = 2;
    d.fds[0] = -1;
    d.fds[1] = -1;
    d.strides[1] = 4;
    CHECK(vein_gles_import_dmabuf(ctx, &d) == 0u);
}

static void test_read_pixels_and_draw(uint64_t ctx, uint64_t fbo) {
    uint8_t rgba[8 * 8 * 4];
    memset(rgba, 0xa5, sizeof(rgba));

    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 8, 8, NULL, sizeof(rgba)) == -1);
    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 0, 8, rgba, sizeof(rgba)) == -1);
    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 8, -1, rgba, sizeof(rgba)) == -1);
    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 8, 8, rgba, sizeof(rgba) - 1u) == -1);
    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 0x7FFFFFFF, 0x7FFFFFFF, rgba, sizeof(rgba)) == -1);
    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 0x40000000, 0x40000000, rgba, sizeof(rgba)) == -1);
    CHECK(vein_gles_read_pixels(ctx, 0xdeadbeefULL, 0, 0, 8, 8, rgba, sizeof(rgba)) == -1);

    CHECK(vein_gles_make_current(ctx) == 0);
    CHECK(vein_gles_bind_fbo(ctx, fbo, 8, 8) == 0);
    vein_gles_clear(ctx, 0.0f, 0.0f, 0.0f, 1.0f);
    CHECK(vein_gles_draw_solid(ctx, 0.0f, 0.0f, 8.0f, 8.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                               0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 8, 8) == 0);
    memset(rgba, 0, sizeof(rgba));
    CHECK(vein_gles_read_pixels(ctx, fbo, 0, 0, 8, 8, rgba, sizeof(rgba)) == (int32_t)sizeof(rgba));
    CHECK(rgba[0] > 200u);
    CHECK(rgba[1] < 40u);
    CHECK(rgba[2] < 40u);
    CHECK(rgba[3] > 200u);
}

static void test_export_error_paths(uint64_t ctx, uint64_t fbo) {
    int32_t fd = -1;
    uint32_t stride = 0;
    uint32_t fourcc = 0;
    uint64_t modifier = 0;

    CHECK(vein_gles_export_dmabuf(ctx, fbo, NULL, &stride, &fourcc, &modifier) == -1);
    CHECK(vein_gles_export_dmabuf(ctx, fbo, &fd, NULL, &fourcc, &modifier) == -1);
    CHECK(vein_gles_export_dmabuf(ctx, fbo, &fd, &stride, NULL, &modifier) == -1);
    CHECK(vein_gles_export_dmabuf(ctx, fbo, &fd, &stride, &fourcc, NULL) == -1);
    CHECK(vein_gles_export_dmabuf(ctx, 0xdeadbeefULL, &fd, &stride, &fourcc, &modifier) == -1);
    CHECK(vein_gles_export_dmabuf(0u, fbo, &fd, &stride, &fourcc, &modifier) == -1);

    int32_t rc = vein_gles_export_dmabuf(ctx, fbo, &fd, &stride, &fourcc, &modifier);
    CHECK(rc == 0 || rc == -1);
    if (rc == 0) {
        CHECK(fd >= 0);
        CHECK(stride >= 8u * 4u);
        CHECK(fourcc != 0u);
        if (fd >= 0) close(fd);
    }
}

int main(void) {
    printf("c_gles_surfaceless_bounds\n");
    test_invalid_handles();

    uint64_t ctx = vein_gles_create_surfaceless();
    if (ctx == 0u) {
        printf("SKIP: surfaceless EGL unavailable (exit 0)\n");
        return g_fail;
    }

    CHECK(vein_gles_is_gles3(ctx) == 1);
    CHECK(vein_gles_make_current(ctx) == 0);
    CHECK(vein_gles_make_current(0u) == -1);
    uint64_t bad_ctx = (((ctx >> 32) + 0x100u) << 32) | (ctx & 0xFFFFFFFFu);
    CHECK(vein_gles_make_current(bad_ctx) == -1);

    // FBO lifecycle including handle reuse/invalidation.
    uint64_t fbo = vein_gles_create_fbo(ctx, 8, 8, DRM_FORMAT_ARGB8888);
    CHECK(fbo != 0u);
    CHECK(vein_gles_create_fbo(ctx, 0, 8, DRM_FORMAT_ARGB8888) == 0u);
    CHECK(vein_gles_create_fbo(ctx, 8, -4, DRM_FORMAT_ARGB8888) == 0u);
    CHECK(vein_gles_bind_fbo(ctx, fbo, 8, 8) == 0);
    CHECK(vein_gles_bind_fbo(ctx, 0xdeadbeefULL, 8, 8) == -1);

    test_uploads(ctx);
    test_import_dmabuf(ctx);
    test_read_pixels_and_draw(ctx, fbo);
    test_export_error_paths(ctx, fbo);

    // Destroy and re-create reuses the slot with a bumped generation; the
    // stale handle must be rejected.
    vein_gles_destroy_fbo(ctx, fbo);
    CHECK(vein_gles_bind_fbo(ctx, fbo, 8, 8) == -1);
    uint64_t fbo2 = vein_gles_create_fbo(ctx, 8, 8, DRM_FORMAT_ARGB8888);
    CHECK(fbo2 != 0u);
    CHECK(vein_gles_bind_fbo(ctx, fbo, 8, 8) == -1);
    CHECK(vein_gles_bind_fbo(ctx, fbo2, 8, 8) == 0);

    // Dual-context isolation: make_current must actually switch the active
    // EGL context between independent FBOs.
    uint64_t ctx2 = vein_gles_create_surfaceless();
    if (ctx2 == 0u) {
        printf("NOTE: second surfaceless context unavailable; skipping dual-context draw\n");
    } else {
        uint64_t f1 = vein_gles_create_fbo(ctx, 8, 8, DRM_FORMAT_ARGB8888);
        uint64_t f2 = vein_gles_create_fbo(ctx2, 8, 8, DRM_FORMAT_ARGB8888);
        CHECK(f1 != 0u);
        CHECK(f2 != 0u);
        if (f1 != 0u && f2 != 0u) {
            uint8_t out[8 * 8 * 4];
            CHECK(vein_gles_make_current(ctx) == 0);
            CHECK(vein_gles_bind_fbo(ctx, f1, 8, 8) == 0);
            vein_gles_clear(ctx, 1.0f, 0.0f, 0.0f, 1.0f);

            CHECK(vein_gles_make_current(ctx2) == 0);
            CHECK(vein_gles_bind_fbo(ctx2, f2, 8, 8) == 0);
            vein_gles_clear(ctx2, 0.0f, 0.0f, 1.0f, 1.0f);

            CHECK(vein_gles_make_current(ctx) == 0);
            memset(out, 0, sizeof(out));
            CHECK(vein_gles_read_pixels(ctx, f1, 0, 0, 8, 8, out, sizeof(out)) == (int32_t)sizeof(out));
            CHECK(out[0] > 200u && out[2] < 40u);

            CHECK(vein_gles_make_current(ctx2) == 0);
            memset(out, 0, sizeof(out));
            CHECK(vein_gles_read_pixels(ctx2, f2, 0, 0, 8, 8, out, sizeof(out)) == (int32_t)sizeof(out));
            CHECK(out[2] > 200u && out[0] < 40u);
        }
        if (f1 != 0u) vein_gles_destroy_fbo(ctx, f1);
        if (f2 != 0u) vein_gles_destroy_fbo(ctx2, f2);
        vein_gles_destroy(ctx2);
    }

    vein_gles_destroy_fbo(ctx, fbo2);
    vein_gles_destroy(ctx);

    if (g_fail == 0) printf("PASS\n");
    return g_fail;
}
