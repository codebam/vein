#define _GNU_SOURCE 1
#include "vein_abi.h"
#include "vein_wl_protocols.gen.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern int32_t vein_test_socketpair_client_run(uint64_t disp_id, uint32_t cap_mask);

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static int send_wire_msg(int fd, uint32_t obj, uint16_t opcode, const uint32_t *words, uint16_t word_count) {
    uint16_t size = (uint16_t)(8u + word_count * 4u);
    uint32_t buf[64];
    CHECK(word_count < 62u);
    buf[0] = obj;
    buf[1] = ((uint32_t)size << 16) | (uint32_t)opcode;
    for (uint16_t i = 0; i < word_count; i++) buf[2 + i] = words[i];
    ssize_t w = send(fd, buf, size, MSG_NOSIGNAL);
    return w == (ssize_t)size ? 0 : -1;
}

static uint32_t pack_wire_str(uint32_t *dst, const char *s) {
    uint32_t len = (uint32_t)strlen(s) + 1u;
    uint32_t words = (len + 3u) / 4u;
    dst[0] = len;
    memset(dst + 1, 0, words * 4u);
    memcpy(dst + 1, s, len);
    return 1u + words;
}

static uint32_t create_named_global(uint64_t d, const char *name, uint32_t ver, uint32_t req_caps, uint32_t forb_caps) {
    int32_t idx = vein_wl_find_iface(name);
    CHECK(idx >= 0);
    return vein_wl_global_create(d, (uint32_t)idx, ver, req_caps, forb_caps);
}

static void test_display_lifecycle_and_slot_exhaustion(void) {
    VeinWlEvent ev;
    uint8_t buf[128];
    CHECK(vein_wl_display_get_fd(0) == -1);
    CHECK(vein_wl_display_get_fd(UINT64_MAX) == -1);
    CHECK(vein_wl_display_add_socket(0, "wayland-99") < 0);
    CHECK(vein_wl_display_add_socket(0, NULL) < 0);
    CHECK(vein_wl_display_add_socket_auto(0, buf, sizeof(buf)) < 0);
    CHECK(vein_wl_dispatch_once(0, 0) < 0);
    CHECK(vein_wl_event_count(0) == 0u);
    CHECK(vein_wl_pop_event(0, &ev, buf, sizeof(buf)) == 0);
    vein_wl_display_destroy(0);

    uint64_t ids[16];
    for (int i = 0; i < 16; i++) {
        ids[i] = vein_wl_display_create();
        CHECK(ids[i] != 0);
        CHECK(vein_wl_display_get_fd(ids[i]) >= 0);
        if (i > 0) CHECK(ids[i] != ids[i - 1]);
    }
    CHECK(vein_wl_display_create() == 0u); // exceeds MAX_DISPLAYS=16

    uint64_t stale = ids[0];
    vein_wl_display_destroy(ids[0]);
    vein_wl_display_destroy(stale); // double destroy is a safe no-op
    CHECK(vein_wl_display_get_fd(stale) == -1);
    CHECK(vein_wl_event_count(stale) == 0u);
    uint64_t reused = vein_wl_display_create();
    CHECK(reused != 0 && reused != stale);
    CHECK(vein_wl_display_get_fd(stale) == -1);
    vein_wl_display_destroy(reused);

    for (int i = 1; i < 16; i++) vein_wl_display_destroy(ids[i]);

    // Socket auto-add against an isolated XDG_RUNTIME_DIR.
    const char *orig_xrd = getenv("XDG_RUNTIME_DIR");
    char *saved_xrd = orig_xrd ? strdup(orig_xrd) : NULL;
    char tmpdir[] = "/tmp/vein-wl-test-XXXXXX";
    char *mk = mkdtemp(tmpdir);
    CHECK(mk != NULL);
    CHECK(chmod(tmpdir, 0700) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", tmpdir, 1) == 0);

    uint64_t d = vein_wl_display_create();
    CHECK(d != 0);
    CHECK(vein_wl_display_add_socket_auto(d, NULL, 16) < 0);
    CHECK(vein_wl_display_add_socket_auto(d, buf, 0) < 0);
    int32_t slen = vein_wl_display_add_socket_auto(d, buf, sizeof(buf));
    CHECK(slen > 0);
    CHECK((size_t)slen < sizeof(buf) && buf[slen] == '\0');
    CHECK(vein_wl_display_add_socket(d, "wayland-fixed-test") == 0);
    vein_wl_display_destroy(d);

    char sockpath[512];
    int n1 = snprintf(sockpath, sizeof(sockpath), "%s/%s", tmpdir, (const char *)buf);
    CHECK(n1 > 0 && (size_t)n1 < sizeof(sockpath));
    (void)unlink(sockpath);
    int n2 = snprintf(sockpath, sizeof(sockpath), "%s/wayland-fixed-test", tmpdir);
    CHECK(n2 > 0 && (size_t)n2 < sizeof(sockpath));
    (void)unlink(sockpath);
    (void)rmdir(tmpdir);

    if (saved_xrd) {
        CHECK(setenv("XDG_RUNTIME_DIR", saved_xrd, 1) == 0);
        free(saved_xrd);
    } else {
        CHECK(unsetenv("XDG_RUNTIME_DIR") == 0);
    }
}

static void test_global_and_client_lifecycle(void) {
    uint64_t d = vein_wl_display_create();
    CHECK(d != 0);
    CHECK(vein_wl_global_create(d, VEIN_WL_IFACE_COUNT, 1, 0, 0) == 0u);

    uint32_t g_comp = vein_wl_global_create(d, VEIN_IFACE_wl_compositor, 4, 0, 0);
    uint32_t g_wm = vein_wl_global_create(d, VEIN_IFACE_xdg_wm_base, 3, 0, 0);
    uint32_t g_xw = create_named_global(d, "xwayland_shell_v1", 1, VEIN_CLIENT_CAP_XWAYLAND, 0);
    CHECK(g_comp != 0u && g_wm != 0u && g_xw != 0u);

    vein_wl_global_destroy(d, 0);
    vein_wl_global_destroy(d, 513);
    vein_wl_global_destroy(d, g_xw);
    CHECK(vein_wl_global_create(d, VEIN_IFACE_xdg_wm_base, 1, 0, 0) != 0u);

    // Real socketpair client roundtrips for default and XWayland capability masks.
    CHECK(vein_test_socketpair_client_run(d, VEIN_CLIENT_CAP_DEFAULT) == 0);
    CHECK(vein_test_socketpair_client_run(d, VEIN_CLIENT_CAP_XWAYLAND) == 0);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    CHECK(vein_wl_client_create_fd(0, sv[0], 0) == 0);
    CHECK(vein_wl_client_create_fd(d, -1, 0) == 0);
    uint64_t cid = vein_wl_client_create_fd(d, sv[0], VEIN_CLIENT_CAP_DEFAULT);
    CHECK(cid != 0);
    VeinClientCreds creds;
    CHECK(vein_wl_client_get_creds(cid, &creds) == 0);
    CHECK(creds.cap_mask == VEIN_CLIENT_CAP_DEFAULT);
    CHECK(creds.pid == (int32_t)getpid());
    CHECK(vein_wl_client_get_creds(cid, NULL) == -1);
    CHECK(vein_wl_client_get_creds(0, &creds) == -1);
    vein_wl_client_set_caps(cid, VEIN_CLIENT_CAP_XWAYLAND);
    CHECK(vein_wl_client_get_creds(cid, &creds) == 0 && creds.cap_mask == VEIN_CLIENT_CAP_XWAYLAND);
    vein_wl_client_destroy(cid);
    vein_wl_client_destroy(cid);
    CHECK(vein_wl_client_get_creds(cid, &creds) == -1);
    close(sv[1]);

    // MAX_CLIENTS (1024) exhaustion: 1024 slots fill, 1025th client rejected cleanly.
    uint64_t clients[1024];
    int peer_fds[1024];
    int created = 0;
    for (int i = 0; i < 1024; i++) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) break;
        uint64_t c = vein_wl_client_create_fd(d, pair[0], VEIN_CLIENT_CAP_DEFAULT);
        peer_fds[i] = pair[1];
        if (c == 0) {
            close(pair[1]);
            peer_fds[i] = -1;
            break;
        }
        clients[created++] = c;
    }
    CHECK(created == 1024);
    int ofd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ofd) == 0);
    uint64_t overflow_cid = vein_wl_client_create_fd(d, ofd[0], VEIN_CLIENT_CAP_DEFAULT);
    CHECK(overflow_cid == 0u);
    close(ofd[1]);
    for (int i = 0; i < created; i++) {
        vein_wl_client_destroy(clients[i]);
        close(peer_fds[i]);
    }

    vein_wl_display_destroy(d);

    // MAX_GLOBALS (512) saturation on a fresh display with an otherwise empty global table.
    uint64_t dg = vein_wl_display_create();
    CHECK(dg != 0);
    uint32_t gids[512];
    for (int i = 0; i < 512; i++) {
        gids[i] = vein_wl_global_create(dg, VEIN_IFACE_wl_output, 2, 0, 0);
        CHECK(gids[i] != 0u);
    }
    CHECK(vein_wl_global_create(dg, VEIN_IFACE_wl_output, 2, 0, 0) == 0u);
    for (int i = 0; i < 512; i++) vein_wl_global_destroy(dg, gids[i]);
    vein_wl_display_destroy(dg);
}

static uint32_t count_foreign_toplevels(uint64_t disp, uint32_t list_global_name) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    uint64_t cid = vein_wl_client_create_fd(disp, sv[0], VEIN_CLIENT_CAP_DEFAULT);
    CHECK(cid != 0);

    // This fresh connection must first get its own wl_registry at object 2.
    uint32_t gr[1] = { 2u };
    CHECK(send_wire_msg(sv[1], 1u, 1u, gr, 1u) == 0); // wl_display.get_registry(2)
    CHECK(vein_wl_dispatch_once(disp, 50) >= 0);
    vein_wl_flush_clients(disp);
    uint8_t drain[4096];
    while (recv(sv[1], drain, sizeof(drain), MSG_DONTWAIT) > 0) { }

    // wl_registry@2.bind(name, "ext_foreign_toplevel_list_v1", ver=1, new_id=3)
    uint32_t bbuf[32];
    uint32_t bi = 0;
    bbuf[bi++] = list_global_name;
    bi += pack_wire_str(bbuf + bi, "ext_foreign_toplevel_list_v1");
    bbuf[bi++] = 1u;
    bbuf[bi++] = 3u;
    CHECK(send_wire_msg(sv[1], 2u, 0u, bbuf, (uint16_t)bi) == 0);
    CHECK(vein_wl_dispatch_once(disp, 50) >= 0);
    vein_wl_flush_clients(disp);

    uint8_t rbuf[4096];
    uint32_t count = 0;
    ssize_t rn;
    while ((rn = recv(sv[1], rbuf, sizeof(rbuf), MSG_DONTWAIT)) > 0) {
        size_t pos = 0;
        while (pos + 8u <= (size_t)rn) {
            uint32_t obj = 0, word = 0;
            memcpy(&obj, rbuf + pos, 4);
            memcpy(&word, rbuf + pos + 4, 4);
            uint16_t op = (uint16_t)(word & 0xFFFFu);
            uint16_t sz = (uint16_t)(word >> 16);
            if (sz < 8u || pos + sz > (size_t)rn) break;
            if (obj == 3u && op == 0u) count++; // ext_foreign_toplevel_list_v1.toplevel
            pos += sz;
        }
    }

    close(sv[1]);
    vein_wl_client_destroy(cid);
    vein_wl_dispatch_once(disp, 10);
    return count;
}

static uint32_t find_single_global_name(uint64_t disp) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    uint64_t cid = vein_wl_client_create_fd(disp, sv[0], VEIN_CLIENT_CAP_DEFAULT);
    CHECK(cid != 0);
    uint32_t w[1] = { 2u };
    CHECK(send_wire_msg(sv[1], 1u, 1u, w, 1u) == 0); // wl_display.get_registry(2)
    CHECK(vein_wl_dispatch_once(disp, 50) >= 0);
    vein_wl_flush_clients(disp);

    uint8_t rbuf[4096];
    uint32_t gname = 0;
    ssize_t rn = recv(sv[1], rbuf, sizeof(rbuf), MSG_DONTWAIT);
    CHECK(rn > 0);
    size_t pos = 0;
    while (pos + 8u <= (size_t)rn) {
        uint32_t obj = 0, word = 0;
        memcpy(&obj, rbuf + pos, 4);
        memcpy(&word, rbuf + pos + 4, 4);
        uint16_t op = (uint16_t)(word & 0xFFFFu);
        uint16_t sz = (uint16_t)(word >> 16);
        if (sz < 8u || pos + sz > (size_t)rn) break;
        if (obj == 2u && op == 0u) {
            uint32_t n = 0;
            memcpy(&n, rbuf + pos + 8, 4);
            gname = n;
        }
        pos += sz;
    }
    close(sv[1]);
    vein_wl_client_destroy(cid);
    vein_wl_dispatch_once(disp, 10);
    return gname;
}

static void test_snap_clearing_across_slot_reuse(void) {
    uint64_t d1 = vein_wl_display_create();
    CHECK(d1 != 0);
    uint32_t slot_idx = (uint32_t)(d1 & 0xFFFFFFFFu);

    vein_wl_upsert_toplevel_snap(d1, 0, "ignored", "Ignored");
    vein_wl_upsert_toplevel_snap(d1, 101, "app.one", "Title One");
    vein_wl_upsert_toplevel_snap(d1, 102, NULL, NULL);
    vein_wl_upsert_toplevel_snap(d1, 102, "app.two", "Title Two Updated");
    vein_wl_set_default_output(d1, 2560, 1440, 144000);
    vein_wl_remove_toplevel_snap(d1, 9999u); // absent win_id no-op

    uint32_t g_list1 = create_named_global(d1, "ext_foreign_toplevel_list_v1", 1, 0, 0);
    CHECK(g_list1 != 0u);
    uint32_t gn1 = find_single_global_name(d1);
    CHECK(gn1 != 0u);
    CHECK(count_foreign_toplevels(d1, gn1) == 2u);

    vein_wl_display_destroy(d1);

    uint64_t d2 = vein_wl_display_create();
    CHECK(d2 != 0 && d2 != d1);
    CHECK((uint32_t)(d2 & 0xFFFFFFFFu) == slot_idx); // slot 0 reused with new generation
    uint32_t g_list2 = create_named_global(d2, "ext_foreign_toplevel_list_v1", 1, 0, 0);
    CHECK(g_list2 != 0u);
    uint32_t gn2 = find_single_global_name(d2);
    CHECK(gn2 != 0u);
    CHECK(count_foreign_toplevels(d2, gn2) == 0u); // prior display's snaps cleared

    vein_wl_remove_toplevel_snap(d2, 101);
    vein_wl_display_destroy(d2);
}

static void test_post_event_and_enospc_pop(void) {
    uint64_t d = vein_wl_display_create();
    CHECK(d != 0);
    CHECK(vein_wl_global_create(d, VEIN_IFACE_wl_compositor, 4, 0, 0) != 0u);
    CHECK(vein_wl_global_create(d, VEIN_IFACE_xdg_wm_base, 3, 0, 0) != 0u);

    // Queue a string-bearing request (xdg_toplevel.set_title) via real client roundtrip.
    CHECK(vein_test_socketpair_client_run(d, VEIN_CLIENT_CAP_DEFAULT) == 0);
    int found_payload = 0;
    uint8_t tiny[4];
    uint8_t full[65536];
    uint32_t guard = 0;
    while (vein_wl_event_count(d) > 0 && guard++ < 256u) {
        uint32_t before = vein_wl_event_count(d);
        VeinWlEvent ev;
        int32_t rc = vein_wl_pop_event(d, &ev, tiny, sizeof(tiny));
        if (rc == -ENOSPC) {
            CHECK(vein_wl_event_count(d) == before); // -ENOSPC must not consume event
            VeinWlEvent ev2;
            CHECK(vein_wl_pop_event(d, &ev2, NULL, 0) == -ENOSPC);
            CHECK(vein_wl_event_count(d) == before);
            memset(full, 0, sizeof(full));
            CHECK(vein_wl_pop_event(d, &ev, full, sizeof(full)) == 1);
            CHECK(ev.kind == VEIN_WL_EV_REQUEST);
            CHECK(ev.arg_count >= 1u);
            for (uint32_t ai = 0; ai < ev.arg_count; ai++) {
                if (ev.args[ai].kind == VEIN_ARG_STR && ev.args[ai].len == 10u) {
                    CHECK(memcmp(full + ev.args[ai].offset, "hello vein", 10) == 0);
                    found_payload = 1;
                }
            }
            CHECK(found_payload);
            break;
        }
        CHECK(rc == 1 || rc == 0);
        if (rc == 0) break;
    }
    CHECK(found_payload);

    // Server resource for post_event validation and delivery.
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    uint64_t cid = vein_wl_client_create_fd(d, sv[0], VEIN_CLIENT_CAP_DEFAULT);
    CHECK(cid != 0);
    uint64_t cb_obj = vein_wl_resource_create_server(cid, VEIN_IFACE_wl_callback, 1);
    CHECK(cb_obj != 0u);
    CHECK(vein_wl_obj_version(cb_obj) == 1u);
    CHECK(vein_wl_obj_iface(cb_obj) == VEIN_IFACE_wl_callback);
    CHECK(vein_wl_obj_client(cb_obj) == cid);
    CHECK(vein_wl_obj_window_id(cb_obj) == 0u);
    CHECK(vein_wl_obj_window_id(0u) == 0u);
    CHECK(vein_wl_obj_version(0u) == 0u);

    VeinWlArg uarg = {0};
    uarg.kind = VEIN_ARG_UINT;
    uarg.u = 0x1234abcdU;

    CHECK(vein_wl_post_event(0, 0, &uarg, 1, NULL, 0) < 0);
    CHECK(vein_wl_post_event(0xFFFFFFFFu, 0, &uarg, 1, NULL, 0) < 0);
    CHECK(vein_wl_post_event(cb_obj, 0, NULL, 1, NULL, 0) < 0); // NULL args with arg_count=1
    CHECK(vein_wl_post_event(cb_obj, 9999u, &uarg, 1, NULL, 0) < 0); // bad opcode
    CHECK(vein_wl_post_event(cb_obj, vein_wl_ifaces[VEIN_IFACE_wl_callback].event_count, &uarg, 1, NULL, 0) < 0);
    CHECK(vein_wl_post_event(cb_obj, 0, &uarg, VEIN_MAX_ARGS + 1u, NULL, 0) < 0); // overflow arg_count

    // Valid post delivers wl_callback.done(0x1234abcd) over the wire.
    CHECK(vein_wl_post_event(cb_obj, 0, &uarg, 1, NULL, 0) == 0);
    vein_wl_flush_clients(d);
    uint8_t wire[64];
    ssize_t rn = recv(sv[1], wire, sizeof(wire), MSG_DONTWAIT);
    CHECK(rn == 12);
    uint32_t word1 = 0, word2 = 0;
    memcpy(&word1, wire + 4, 4);
    memcpy(&word2, wire + 8, 4);
    CHECK((word1 >> 16) == 12u && (word1 & 0xFFFFu) == 0u);
    CHECK(word2 == 0x1234abcdU);

    // Overflow-safe string payload bounds on wl_data_offer.offer ("s").
    uint64_t offer = vein_wl_resource_create_server(cid, VEIN_IFACE_wl_data_offer, 1);
    CHECK(offer != 0u);
    VeinWlArg sarg = {0};
    sarg.kind = VEIN_ARG_STR;
    sarg.offset = 0xFFFFFF00u;
    sarg.len = 0x200u;
    uint8_t spay[8] = "abcdefg";
    (void)vein_wl_post_event(offer, 0, &sarg, 1, spay, sizeof(spay)); // never reads out of bounds
    sarg.offset = 1u;
    sarg.len = 3u;
    CHECK(vein_wl_post_event(offer, 0, &sarg, 1, spay, sizeof(spay)) == 0);
    vein_wl_flush_clients(d);

    vein_wl_resource_destroy(offer);
    CHECK(vein_wl_post_event(offer, 0, &sarg, 1, spay, sizeof(spay)) < 0);
    vein_wl_resource_destroy(cb_obj);
    CHECK(vein_wl_obj_iface(cb_obj) == 0xFFFFFFFFu);
    vein_wl_client_destroy(cid);
    close(sv[1]);
    vein_wl_display_destroy(d);
}

int main(void) {
    test_display_lifecycle_and_slot_exhaustion();
    test_global_and_client_lifecycle();
    test_snap_clearing_across_slot_reuse();
    test_post_event_and_enospc_pop();
    printf("c_wl_core_dispatch: OK\n");
    return 0;
}
