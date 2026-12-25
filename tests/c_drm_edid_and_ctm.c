#define _GNU_SOURCE 1
#include "vein_drm_gbm.h"

#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint64_t pre[4];
    VeinDrmConnectorInfo info;
    uint64_t post[4];
} GuardedInfo;

static void reset_guard(GuardedInfo *g) {
    memset(g, 0, sizeof(*g));
    for (int i = 0; i < 4; i++) {
        g->pre[i] = 0xDEADBEEFCAFEBABEULL;
        g->post[i] = 0xFEEDFACEC0FFEE11ULL;
    }
}

static void check_guard(const GuardedInfo *g) {
    for (int i = 0; i < 4; i++) {
        CHECK(g->pre[i] == 0xDEADBEEFCAFEBABEULL);
        CHECK(g->post[i] == 0xFEEDFACEC0FFEE11ULL);
    }
}

static void make_base_edid(uint8_t *e, size_t cap) {
    CHECK(cap >= 128u);
    memset(e, 0, cap);
    static const uint8_t hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    memcpy(e, hdr, 8);
    // Manufacturer PNP "DEL" = (4 << 10) | (5 << 5) | 12
    uint16_t mfg = (uint16_t)((4u << 10) | (5u << 5) | 12u);
    e[8] = (uint8_t)(mfg >> 8);
    e[9] = (uint8_t)(mfg & 0xFFu);
    e[21] = 60; // 60 cm = 600 mm
    e[22] = 34; // 34 cm = 340 mm

    // Descriptor 0 (offset 54): Monitor Name (0xFC) "TestPanel"
    e[54 + 3] = 0xFC;
    e[54 + 4] = 0;
    const char model[] = "TestPanel";
    memset(e + 54 + 5, ' ', 13);
    memcpy(e + 54 + 5, model, sizeof(model)); // includes trailing NUL/terminator
    e[54 + 5 + 9] = '\n';

    // Descriptor 1 (offset 72): Serial Number (0xFF) "SN-987"
    e[72 + 3] = 0xFF;
    const char serial[] = "SN-987";
    memset(e + 72 + 5, ' ', 13);
    memcpy(e + 72 + 5, serial, sizeof(serial) - 1u);
    e[72 + 5 + (sizeof(serial) - 1u)] = '\n';
}

static void build_hdr_extension(uint8_t *e) {
    e[126] = 1u;       // one extension block
    e[128] = 0x02u;    // CTA-861 tag
    e[129] = 1u;       // revision
    e[130] = 11u;      // DTD offset: 4-byte header + 7-byte HDR block = 11
    size_t pos = 128u + 4u;
    e[pos] = (uint8_t)((7u << 5) | 6u); // extended tag 7, length 6 payload bytes
    e[pos + 1] = 0x06u;                 // HDR Static Metadata ext tag
    e[pos + 2] = 0x04u;                 // EOTF bit 2 -> PQ (ST 2084)
    e[pos + 3] = 0x00u;                 // metadata type 1
    e[pos + 4] = 160u;                  // max_cll code: 50 * 2^5 = 1600
    e[pos + 5] = 96u;                   // max_fall code: 50 * 2^3 = 400
    e[pos + 6] = 64u;                   // min luminance code
}

static void test_edid_valid_and_errors(void) {
    GuardedInfo g;
    reset_guard(&g);
    uint8_t edid[512];
    make_base_edid(edid, sizeof(edid));

    CHECK(vein_drm_parse_edid(NULL, 128u, &g.info) == -EINVAL);
    CHECK(vein_drm_parse_edid(edid, 128u, NULL) == -EINVAL);
    size_t short_lens[] = { 0u, 1u, 7u, 8u, 32u, 64u, 126u, 127u };
    for (size_t i = 0; i < sizeof(short_lens) / sizeof(short_lens[0]); i++) {
        CHECK(vein_drm_parse_edid(edid, short_lens[i], &g.info) == -EINVAL);
    }
    check_guard(&g);

    uint8_t badhdr[128];
    make_base_edid(badhdr, sizeof(badhdr));
    badhdr[0] = 0x01;
    CHECK(vein_drm_parse_edid(badhdr, sizeof(badhdr), &g.info) == -EINVAL);
    memset(badhdr, 0xFF, sizeof(badhdr));
    CHECK(vein_drm_parse_edid(badhdr, sizeof(badhdr), &g.info) == -EINVAL);

    reset_guard(&g);
    CHECK(vein_drm_parse_edid(edid, 128u, &g.info) == 0);
    CHECK(strcmp((const char *)g.info.make, "DEL") == 0);
    CHECK(strcmp((const char *)g.info.model, "TestPanel") == 0);
    CHECK(strcmp((const char *)g.info.serial, "SN-987") == 0);
    CHECK(g.info.physical_w_mm == 600u);
    CHECK(g.info.physical_h_mm == 340u);
    CHECK(g.info.has_hdr_metadata == 0u);
    check_guard(&g);
}

static void test_edid_cta_hdr_and_bad_offsets(void) {
    GuardedInfo g;
    reset_guard(&g);
    uint8_t edid[512];
    make_base_edid(edid, sizeof(edid));
    build_hdr_extension(edid);

    CHECK(vein_drm_parse_edid(edid, 256u, &g.info) == 0);
    CHECK(g.info.has_hdr_metadata == 1u);
    CHECK(g.info.hdr_max_cll == 1600u);
    CHECK(g.info.hdr_max_fall == 400u);
    CHECK(g.info.hdr_min_luma_0001 > 0u);
    check_guard(&g);

    // Claims more extension blocks than buffer length -> extra blocks skipped safely.
    reset_guard(&g);
    edid[126] = 7u;
    CHECK(vein_drm_parse_edid(edid, 256u, &g.info) == 0);
    CHECK(g.info.has_hdr_metadata == 1u);
    check_guard(&g);

    // Truncated extension block (len=128 with ext_count=1) -> never OOB.
    reset_guard(&g);
    edid[126] = 1u;
    CHECK(vein_drm_parse_edid(edid, 128u, &g.info) == 0);
    CHECK(g.info.has_hdr_metadata == 0u);
    CHECK(g.info.hdr_max_cll == 0u); // caller zeroed info; parser must not set it on skipped block
    check_guard(&g);

    // Invalid DTD offsets (0, 1, 4, 128, 255) are skipped cleanly.
    uint8_t bad_dtds[] = { 0u, 1u, 4u, 128u, 255u };
    for (size_t i = 0; i < sizeof(bad_dtds) / sizeof(bad_dtds[0]); i++) {
        reset_guard(&g);
        build_hdr_extension(edid);
        edid[130] = bad_dtds[i];
        CHECK(vein_drm_parse_edid(edid, 256u, &g.info) == 0);
        CHECK(g.info.has_hdr_metadata == 0u);
        check_guard(&g);
    }

    // Overlong data block length relative to DTD offset breaks cleanly.
    reset_guard(&g);
    build_hdr_extension(edid);
    edid[130] = 5u; // DTD end = base + 5, pos = base + 4 -> block cannot fit
    CHECK(vein_drm_parse_edid(edid, 256u, &g.info) == 0);
    CHECK(g.info.has_hdr_metadata == 0u);
    check_guard(&g);

    // Non-CTA extension block tag is ignored.
    reset_guard(&g);
    build_hdr_extension(edid);
    edid[128] = 0x70u;
    CHECK(vein_drm_parse_edid(edid, 256u, &g.info) == 0);
    CHECK(g.info.has_hdr_metadata == 0u);
    check_guard(&g);

    // EOTF without PQ bit does not flag HDR static metadata.
    reset_guard(&g);
    build_hdr_extension(edid);
    edid[128 + 4 + 2] = 0x01u; // only traditional gamma SDR
    CHECK(vein_drm_parse_edid(edid, 256u, &g.info) == 0);
    CHECK(g.info.has_hdr_metadata == 0u);
    check_guard(&g);
}

static uint64_t xorshift64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void test_edid_fuzz(void) {
    uint8_t buf[1024];
    uint64_t rng = 0x123456789abcdef0ULL;
    for (int iter = 0; iter < 10000; iter++) {
        size_t len = (size_t)(xorshift64(&rng) % sizeof(buf));
        for (size_t j = 0; j < len; j++) buf[j] = (uint8_t)(xorshift64(&rng) & 0xFFu);
        if (len >= 128u && (iter & 1) == 0) {
            static const uint8_t hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
            memcpy(buf, hdr, 8);
            buf[126] = (uint8_t)(xorshift64(&rng) % 12u);
        }
        GuardedInfo g;
        reset_guard(&g);
        int32_t rc = vein_drm_parse_edid(buf, len, &g.info);
        if (len < 128u) CHECK(rc == -EINVAL);
        else CHECK(rc == 0 || rc == -EINVAL);
        check_guard(&g);
    }

    // Structured fuzz: valid header + random CTA-861 HDR blocks at random lengths.
    uint8_t tmpl[512];
    make_base_edid(tmpl, sizeof(tmpl));
    for (int iter = 0; iter < 4000; iter++) {
        memcpy(buf, tmpl, sizeof(tmpl));
        for (int k = 0; k < 16; k++) {
            size_t off = (size_t)(xorshift64(&rng) % sizeof(buf));
            buf[off] = (uint8_t)(xorshift64(&rng) & 0xFFu);
        }
        buf[126] = (uint8_t)(xorshift64(&rng) % 4u);
        size_t len = (size_t)(xorshift64(&rng) % (sizeof(buf) + 1u));
        GuardedInfo g;
        reset_guard(&g);
        int32_t rc = vein_drm_parse_edid(buf, len, &g.info);
        CHECK(rc == 0 || rc == -EINVAL);
        check_guard(&g);
    }
}

static void test_drm_and_gbm_invalid_handles_and_ctm(void) {
    VeinDrmConnectorInfo conns[4];
    VeinDrmMode modes[4];
    VeinDrmCrtcInfo crtcs[4];
    VeinDrmPlaneInfo planes[4];
    VeinDrmFlipEvent flip;
    uint32_t obj_ids[2] = { 1u, 2u };
    uint32_t lessee = 0;
    int64_t matrix[9] = {
        INT64_MIN, -1, 0,
        1, INT64_MIN, INT64_MAX,
        INT64_MIN, 0, -1
    };
    uint16_t lut[6] = { 0, 1, 2, 3, 4, 5 };

    uint64_t bad_drm_ids[] = { 0u, 9u, 1000u, 0x100000000ULL /* bad gen */, UINT64_MAX };
    for (size_t i = 0; i < sizeof(bad_drm_ids) / sizeof(bad_drm_ids[0]); i++) {
        uint64_t id = bad_drm_ids[i];
        CHECK(vein_drm_get_fd(id) == -1);
        CHECK(vein_drm_snapshot_state(id) == -EINVAL);
        CHECK(vein_drm_restore_state(id) == -EINVAL);
        CHECK(vein_drm_enum_connectors(id, conns, 4u) == -EINVAL);
        CHECK(vein_drm_get_connector_modes(id, 1u, modes, 4u) == -EINVAL);
        CHECK(vein_drm_enum_crtcs(id, crtcs, 4u) == -EINVAL);
        CHECK(vein_drm_enum_planes(id, planes, 4u) == -EINVAL);
        CHECK(vein_drm_set_vrr(id, 1u, 1u) == -EINVAL);
        CHECK(vein_drm_set_hdr_metadata(id, 1u, VEIN_DRM_COLORSPACE_BT2020RGB, NULL) == -EINVAL);
        CHECK(vein_drm_set_gamma_lut(id, 1u, lut, 2u) == -EINVAL);
        CHECK(vein_drm_set_ctm(id, 1u, matrix) == -EINVAL);
        CHECK(vein_drm_atomic_modeset_commit(id, 1u, 1u, 1u, 1u, 0u, 1u, 1u, 0u) < 0);
        CHECK(vein_drm_handle_events(id) == -EINVAL);
        CHECK(vein_drm_pop_flip_event(id, &flip) == -1);
        CHECK(vein_drm_pop_flip_event(id, NULL) == -1);
        CHECK(vein_drm_create_lease(id, obj_ids, 2u, &lessee) == -EINVAL);
        CHECK(vein_drm_revoke_lease(id, 1u) == -EINVAL);
        CHECK(vein_drm_drop_master_safe(id) == -EINVAL);
        vein_drm_close(id);
    }

    uint64_t bad_gbm_ids[] = { 0u, 9u, 500u, 0x100000000ULL, UINT64_MAX };
    for (size_t i = 0; i < sizeof(bad_gbm_ids) / sizeof(bad_gbm_ids[0]); i++) {
        VeinGbmExport exp;
        memset(&exp, 0, sizeof(exp));
        CHECK(vein_gbm_bo_create(bad_gbm_ids[i], 64u, 64u, GBM_FORMAT_ARGB8888, NULL, 0u, 0u, &exp) == 0u);
        vein_gbm_bo_destroy(bad_gbm_ids[i], 1u);
        vein_gbm_destroy_device(bad_gbm_ids[i]);
    }
    CHECK(vein_drm_open_fd(-1) == 0u);
    CHECK(vein_gbm_create_device(-1) == 0u);

    // Non-KMS fd open/close/reopen: verifies stale drm_id rejection with generation tags.
    int fd1 = open("/dev/null", O_RDWR | O_CLOEXEC);
    CHECK(fd1 >= 0);
    uint64_t drm1 = vein_drm_open_fd(fd1);
    CHECK(drm1 != 0u);
    CHECK(vein_drm_get_fd(drm1) == fd1);

    // NULL/invalid arg guards on live ctx.
    CHECK(vein_drm_enum_connectors(drm1, NULL, 4u) == -EINVAL);
    CHECK(vein_drm_enum_connectors(drm1, conns, 0u) == -EINVAL);
    CHECK(vein_drm_get_connector_modes(drm1, 1u, NULL, 4u) == -EINVAL);
    CHECK(vein_drm_enum_crtcs(drm1, NULL, 4u) == -EINVAL);
    CHECK(vein_drm_enum_planes(drm1, NULL, 4u) == -EINVAL);
    CHECK(vein_drm_set_ctm(drm1, 1u, NULL) == -EINVAL);
    CHECK(vein_drm_set_gamma_lut(drm1, 1u, NULL, 1u) == -EINVAL);

    // INT64_MIN CTM entries on non-KMS fd must fail cleanly without UBSan traps.
    CHECK(vein_drm_set_ctm(drm1, 1u, matrix) < 0);
    int64_t pos_ctm[9] = { INT64_MAX, -INT64_MAX, 0, 1, -1, INT64_MIN, -2, 2, 0 };
    CHECK(vein_drm_set_ctm(drm1, 1u, pos_ctm) < 0);

    vein_drm_close(drm1);
    CHECK(vein_drm_get_fd(drm1) == -1);
    close(fd1);

    int fd2 = open("/dev/null", O_RDWR | O_CLOEXEC);
    CHECK(fd2 >= 0);
    uint64_t drm2 = vein_drm_open_fd(fd2);
    CHECK(drm2 != 0u && drm2 != drm1); // generation-tagged handle differs on slot reuse
    CHECK(vein_drm_get_fd(drm1) == -1);
    vein_drm_close(drm1); // closing stale handle must not disturb live drm2
    CHECK(vein_drm_get_fd(drm2) == fd2);
    vein_drm_close(drm2);
    close(fd2);
}

int main(void) {
    test_edid_valid_and_errors();
    test_edid_cta_hdr_and_bad_offsets();
    test_edid_fuzz();
    test_drm_and_gbm_invalid_handles_and_ctm();
    printf("c_drm_edid_and_ctm: OK\n");
    return 0;
}
