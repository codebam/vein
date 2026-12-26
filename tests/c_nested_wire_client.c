// Standalone ASan/UBSan/LSan wire harness for vein_nested.c against an in-process
// vein_wl_core Wayland socket (WAYLAND_DISPLAY). Exercises v5 wl_pointer events
// (axis_source / axis_stop / axis_discrete), duplicate compositor/shm globals,
// removed seat capabilities, and overflowed present_shm dimensions.
//
// Each scenario runs in its own forked child so that one sanitizer abort does not
// prevent the remaining scenarios from running. Children exit normally (exit())
// so LeakSanitizer runs at process teardown. Parent aggregates child statuses.

#define _GNU_SOURCE
#include "vein_abi.h"
#include "vein_wl_protocols.gen.h"
#include "vein_nested.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_CAP_NONE      0x0u
#define SEAT_CAP_POINTER   0x1u
#define SEAT_CAP_KEYBOARD  0x2u

#define CMD_QUEUE_CAP 128u
#define CMD_POST_EVENT   1u
#define CMD_DESTROY_GLOBAL 2u
#define CMD_CONFIGURE    3u

#define CHILD_TIMEOUT_SEC 20

typedef struct {
    uint64_t seq;
    uint32_t kind;
    uint64_t obj_id;
    uint32_t opcode;
    uint32_t arg_count;
    VeinWlArg args[VEIN_MAX_ARGS];
    uint32_t global_id;
    int32_t w;
    int32_t h;
} SrvCmd;

typedef struct {
    uint64_t disp_id;
    atomic_int stop;
    atomic_uint_fast64_t done_seq;
    uint64_t next_seq;
    pthread_mutex_t mu;
    SrvCmd cmds[CMD_QUEUE_CAP];
    uint32_t cmd_head;
    uint32_t cmd_count;

    // Written/read on server thread (exposed via atomics for main thread reads).
    atomic_uint_fast64_t client_id;
    atomic_uint next_serial;
    atomic_uint_fast64_t seat_obj;
    atomic_uint_fast64_t surface_obj;
    atomic_uint_fast64_t xdg_surf_obj;
    atomic_uint_fast64_t xdg_top_obj;
    atomic_uint_fast64_t pointer_obj;
    atomic_uint_fast64_t keyboard_obj;
    atomic_uint_fast64_t kbsi_inh_obj;
    atomic_uint_fast64_t last_buffer_obj;
    atomic_uint_fast64_t released_buffers;
    atomic_int configured;
} Srv;

static void sleep_ms(int ms) {
    if (ms > 0) (void)poll(NULL, 0, ms);
}

static int wait_atomic_seq(Srv *s, uint64_t seq) {
    for (int i = 0; i < 3000; i++) {
        if (atomic_load(&s->done_seq) >= seq) return 0;
        sleep_ms(1);
    }
    return -1;
}

static uint64_t srv_submit(Srv *s, const SrvCmd *cmd) {
    uint64_t seq = 0;
    pthread_mutex_lock(&s->mu);
    if (s->cmd_count < CMD_QUEUE_CAP) {
        seq = ++s->next_seq;
        SrvCmd *dst = &s->cmds[(s->cmd_head + s->cmd_count) % CMD_QUEUE_CAP];
        *dst = *cmd;
        dst->seq = seq;
        s->cmd_count++;
    }
    pthread_mutex_unlock(&s->mu);
    return seq;
}

static int srv_post(Srv *s, uint64_t obj_id, uint32_t opcode,
                    const VeinWlArg *args, uint32_t arg_count) {
    if (arg_count > VEIN_MAX_ARGS) return -1;
    SrvCmd c;
    memset(&c, 0, sizeof(c));
    c.kind = CMD_POST_EVENT;
    c.obj_id = obj_id;
    c.opcode = opcode;
    c.arg_count = arg_count;
    if (args && arg_count > 0) memcpy(c.args, args, arg_count * sizeof(VeinWlArg));
    uint64_t seq = srv_submit(s, &c);
    return seq != 0 ? wait_atomic_seq(s, seq) : -1;
}

static int srv_configure(Srv *s, int32_t w, int32_t h) {
    SrvCmd c;
    memset(&c, 0, sizeof(c));
    c.kind = CMD_CONFIGURE;
    c.w = w;
    c.h = h;
    uint64_t seq = srv_submit(s, &c);
    return seq != 0 ? wait_atomic_seq(s, seq) : -1;
}

static int srv_destroy_global(Srv *s, uint32_t global_id) {
    SrvCmd c;
    memset(&c, 0, sizeof(c));
    c.kind = CMD_DESTROY_GLOBAL;
    c.global_id = global_id;
    uint64_t seq = srv_submit(s, &c);
    return seq != 0 ? wait_atomic_seq(s, seq) : -1;
}

static VeinWlArg arg_u(uint32_t v) {
    VeinWlArg a;
    memset(&a, 0, sizeof(a));
    a.kind = VEIN_ARG_UINT;
    a.u = v;
    return a;
}

static VeinWlArg arg_i(int32_t v) {
    VeinWlArg a;
    memset(&a, 0, sizeof(a));
    a.kind = VEIN_ARG_INT;
    a.i = v;
    return a;
}

static VeinWlArg arg_fixed(int32_t raw) {
    VeinWlArg a;
    memset(&a, 0, sizeof(a));
    a.kind = VEIN_ARG_FIXED;
    a.fixed_raw = raw;
    return a;
}

static VeinWlArg arg_obj(uint64_t oid) {
    VeinWlArg a;
    memset(&a, 0, sizeof(a));
    a.kind = VEIN_ARG_OBJ;
    a.obj_id = oid;
    return a;
}

static VeinWlArg arg_arr(uint32_t len) {
    VeinWlArg a;
    memset(&a, 0, sizeof(a));
    a.kind = VEIN_ARG_ARRAY;
    a.len = len;
    return a;
}

static void post_toplevel_configure(Srv *s, int32_t w, int32_t h) {
    uint64_t top = atomic_load(&s->xdg_top_obj);
    uint64_t xsurf = atomic_load(&s->xdg_surf_obj);
    uint32_t serial = atomic_fetch_add(&s->next_serial, 1u) + 1000u;
    uint32_t st[1] = { 0u };
    if (top != 0) {
        VeinWlArg ta[3] = { arg_i(w), arg_i(h), arg_arr(4u) };
        (void)vein_wl_post_event(top, 0u /* configure */, ta, 3u, (const uint8_t *)st, 4u);
    }
    if (xsurf != 0) {
        VeinWlArg sa[1] = { arg_u(serial) };
        (void)vein_wl_post_event(xsurf, 0u /* configure */, sa, 1u, NULL, 0u);
    }
    atomic_store(&s->configured, 1);
}

static void drain_server_events(Srv *s) {
    uint8_t payload[65536];
    VeinWlEvent ev;
    while (vein_wl_pop_event(s->disp_id, &ev, payload, sizeof(payload)) > 0) {
        for (uint32_t i = 0; i < ev.arg_count && i < VEIN_MAX_ARGS; i++) {
            if (ev.args[i].kind == VEIN_ARG_FD && ev.args[i].fd >= 0) {
                close(ev.args[i].fd);
                ev.args[i].fd = -1;
            }
        }
        if (ev.kind == VEIN_WL_EV_CLIENT_CONNECT) {
            atomic_store(&s->client_id, (uint64_t)ev.client_id);
        } else if (ev.kind == VEIN_WL_EV_GLOBAL_BIND) {
            atomic_store(&s->client_id, (uint64_t)ev.client_id);
            if (ev.iface_idx == VEIN_IFACE_wl_seat) {
                atomic_store(&s->seat_obj, (uint64_t)ev.obj_id);
            }
        } else if (ev.kind == VEIN_WL_EV_REQUEST) {
            if (ev.iface_idx == VEIN_IFACE_wl_compositor && ev.opcode == 0u) {
                atomic_store(&s->surface_obj, (uint64_t)ev.new_obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_xdg_wm_base && ev.opcode == 2u) {
                atomic_store(&s->xdg_surf_obj, (uint64_t)ev.new_obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_xdg_surface && ev.opcode == 1u) {
                atomic_store(&s->xdg_top_obj, (uint64_t)ev.new_obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_wl_seat && ev.opcode == 0u) {
                atomic_store(&s->pointer_obj, (uint64_t)ev.new_obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_wl_seat && ev.opcode == 1u) {
                atomic_store(&s->keyboard_obj, (uint64_t)ev.new_obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_zwp_keyboard_shortcuts_inhibit_manager_v1 && ev.opcode == 1u) {
                atomic_store(&s->kbsi_inh_obj, (uint64_t)ev.new_obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_wl_surface && ev.opcode == 1u) {
                atomic_store(&s->last_buffer_obj, (uint64_t)ev.args[0].obj_id);
            } else if (ev.iface_idx == VEIN_IFACE_wl_surface && ev.opcode == 6u) {
                if (!atomic_load(&s->configured)) {
                    post_toplevel_configure(s, 0, 0);
                }
                uint64_t buf = atomic_load(&s->last_buffer_obj);
                if (buf != 0) {
                    (void)vein_wl_post_event(buf, 0u /* release */, NULL, 0u, NULL, 0u);
                    atomic_store(&s->last_buffer_obj, 0u);
                    atomic_fetch_add(&s->released_buffers, 1u);
                }
            }
        }
    }
}

static void *server_thread_main(void *arg) {
    Srv *s = (Srv *)arg;
    while (!atomic_load(&s->stop)) {
        // Execute queued commands from main thread on the server thread.
        for (;;) {
            pthread_mutex_lock(&s->mu);
            if (s->cmd_count == 0) {
                pthread_mutex_unlock(&s->mu);
                break;
            }
            SrvCmd c = s->cmds[s->cmd_head];
            s->cmd_head = (s->cmd_head + 1u) % CMD_QUEUE_CAP;
            s->cmd_count--;
            pthread_mutex_unlock(&s->mu);

            if (c.kind == CMD_POST_EVENT) {
                (void)vein_wl_post_event(c.obj_id, c.opcode, c.args, c.arg_count, NULL, 0u);
            } else if (c.kind == CMD_DESTROY_GLOBAL) {
                vein_wl_global_destroy(s->disp_id, c.global_id);
            } else if (c.kind == CMD_CONFIGURE) {
                post_toplevel_configure(s, c.w, c.h);
            }
            atomic_store(&s->done_seq, c.seq);
        }

        (void)vein_wl_dispatch_once(s->disp_id, 5);
        drain_server_events(s);
        vein_wl_flush_clients(s->disp_id);
    }
    // One final flush pass to process client disconnect / destroy traffic.
    for (int i = 0; i < 5; i++) {
        (void)vein_wl_dispatch_once(s->disp_id, 2);
        drain_server_events(s);
    }
    return NULL;
}

typedef struct {
    Srv srv;
    pthread_t thread;
    uint64_t disp;
    char sock_name[256];
    char runtime_dir[512];
} TestCtx;

static int ctx_start(TestCtx *t, const char *base_dir, const char *name) {
    memset(t, 0, sizeof(*t));
    atomic_init(&t->srv.stop, 0);
    atomic_init(&t->srv.done_seq, 0);
    atomic_init(&t->srv.client_id, 0);
    atomic_init(&t->srv.next_serial, 1000u);
    atomic_init(&t->srv.seat_obj, 0);
    atomic_init(&t->srv.surface_obj, 0);
    atomic_init(&t->srv.xdg_surf_obj, 0);
    atomic_init(&t->srv.xdg_top_obj, 0);
    atomic_init(&t->srv.pointer_obj, 0);
    atomic_init(&t->srv.keyboard_obj, 0);
    atomic_init(&t->srv.kbsi_inh_obj, 0);
    atomic_init(&t->srv.last_buffer_obj, 0);
    atomic_init(&t->srv.released_buffers, 0);
    atomic_init(&t->srv.configured, 0);
    if (pthread_mutex_init(&t->srv.mu, NULL) != 0) return -1;
    snprintf(t->runtime_dir, sizeof(t->runtime_dir), "%s/%s", base_dir, name);
    if (mkdir(t->runtime_dir, 0700) != 0 && errno != EEXIST) return -2;
    if (chmod(t->runtime_dir, 0700) != 0) return -3;
    if (setenv("XDG_RUNTIME_DIR", t->runtime_dir, 1) != 0) return -4;

    t->disp = vein_wl_display_create();
    if (t->disp == 0) return -5;
    uint8_t sname[256];
    memset(sname, 0, sizeof(sname));
    if (vein_wl_display_add_socket_auto(t->disp, sname, sizeof(sname)) <= 0) return -6;
    snprintf(t->sock_name, sizeof(t->sock_name), "%s", (const char *)sname);
    if (setenv("WAYLAND_DISPLAY", t->sock_name, 1) != 0) return -7;
    if (vein_wl_shm_init(t->disp) != 0) return -8;

    return 0;
}

static void cleanup_runtime_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char p[1024];
            snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
            unlink(p);
        }
        closedir(d);
    }
    rmdir(dir);
}

// Scenario 1: v5 pointer axis_source/axis_stop/axis_discrete + removed seat caps.
static int scenario_pointer_v5(const char *base_dir) {
    TestCtx t;
    if (ctx_start(&t, base_dir, "ptr_v5") != 0) { fprintf(stderr, "ctx_start failed\n"); return 10; }

    uint32_t g_comp = vein_wl_global_create(t.disp, VEIN_IFACE_wl_compositor, 4u, 0, 0);
    uint32_t g_wm = vein_wl_global_create(t.disp, VEIN_IFACE_xdg_wm_base, 4u, 0, 0);
    uint32_t g_seat = vein_wl_global_create(t.disp, VEIN_IFACE_wl_seat, 5u, 0, 0);
    uint32_t g_kbsi = vein_wl_global_create(t.disp, VEIN_IFACE_zwp_keyboard_shortcuts_inhibit_manager_v1, 1u, 0, 0);
    if (!g_comp || !g_wm || !g_seat || !g_kbsi) return 11;

    t.srv.disp_id = t.disp;
    if (pthread_create(&t.thread, NULL, server_thread_main, &t.srv) != 0) return 12;

    uint64_t h = vein_nested_create("vein-nested-harness", 1280, 720, 1);
    int rc = 0;
    if (h == 0) { fprintf(stderr, "vein_nested_create returned 0\n"); rc = 20; goto done; }

    if (vein_nested_get_fd(h) < 0) { fprintf(stderr, "invalid client fd\n"); rc = 21; goto done; }

    // Allow initial keyboard/pointer/inhibitor creation to settle.
    for (int i = 0; i < 50; i++) {
        (void)vein_nested_dispatch(h, 20);
        if (atomic_load(&t.srv.pointer_obj) != 0 && atomic_load(&t.srv.keyboard_obj) != 0) break;
    }
    uint64_t ptr_obj = atomic_load(&t.srv.pointer_obj);
    uint64_t kb_obj = atomic_load(&t.srv.keyboard_obj);
    uint64_t surf_obj = atomic_load(&t.srv.surface_obj);
    if (!ptr_obj || !kb_obj || !surf_obj) {
        fprintf(stderr, "missing seat child objects ptr=%llu kb=%llu surf=%llu\n",
                (unsigned long long)ptr_obj, (unsigned long long)kb_obj, (unsigned long long)surf_obj);
        rc = 22; goto done;
    }

    uint64_t kbsi_inh = atomic_load(&t.srv.kbsi_inh_obj);
    if (kbsi_inh != 0) {
        if (srv_post(&t.srv, kbsi_inh, 0u /* active */, NULL, 0u) != 0) { rc = 23; goto done; }
        for (int i = 0; i < 20 && !vein_nested_shortcuts_inhibited(h); i++) (void)vein_nested_dispatch(h, 20);
        if (vein_nested_shortcuts_inhibited(h) != 1) { fprintf(stderr, "expected shortcuts inhibited\n"); rc = 24; goto done; }
    }

    // Resize configure roundtrip.
    if (srv_configure(&t.srv, 1024, 768) != 0) { rc = 25; goto done; }
    for (int i = 0; i < 20; i++) (void)vein_nested_dispatch(h, 20);

    // Ordered pointer stream with v5 axis_source(6) / axis_discrete(8) / axis_stop(7) interleaved.
    uint64_t ser = 100u;
    VeinWlArg a_enter[4] = { arg_u((uint32_t)ser++), arg_obj(surf_obj), arg_fixed(10 * 256), arg_fixed(20 * 256) };
    VeinWlArg a_motion[3] = { arg_u(1001u), arg_fixed(15 * 256), arg_fixed(25 * 256) };
    VeinWlArg a_axis[3] = { arg_u(1002u), arg_u(0u), arg_fixed(256) }; // 1.0
    VeinWlArg a_src[1] = { arg_u(1u) }; // wheel/finger source
    VeinWlArg a_disc[2] = { arg_u(0u), arg_i(2) };
    VeinWlArg a_stop[2] = { arg_u(1003u), arg_u(0u) };
    VeinWlArg a_btn1[4] = { arg_u((uint32_t)ser++), arg_u(1004u), arg_u(0x110u), arg_u(1u) };
    VeinWlArg a_btn0[4] = { arg_u((uint32_t)ser++), arg_u(1005u), arg_u(0x110u), arg_u(0u) };
    VeinWlArg a_leave[2] = { arg_u((uint32_t)ser++), arg_obj(surf_obj) };

    if (srv_post(&t.srv, ptr_obj, 0u, a_enter, 4u) != 0 ||
        srv_post(&t.srv, ptr_obj, 2u, a_motion, 3u) != 0 ||
        srv_post(&t.srv, ptr_obj, 4u, a_axis, 3u) != 0 ||
        srv_post(&t.srv, ptr_obj, 6u /* axis_source */, a_src, 1u) != 0 ||
        srv_post(&t.srv, ptr_obj, 8u /* axis_discrete */, a_disc, 2u) != 0 ||
        srv_post(&t.srv, ptr_obj, 7u /* axis_stop */, a_stop, 2u) != 0 ||
        srv_post(&t.srv, ptr_obj, 3u, a_btn1, 4u) != 0 ||
        srv_post(&t.srv, ptr_obj, 3u, a_btn0, 4u) != 0 ||
        srv_post(&t.srv, ptr_obj, 5u /* frame */, NULL, 0u) != 0 ||
        srv_post(&t.srv, ptr_obj, 1u, a_leave, 2u) != 0) {
        rc = 26; goto done;
    }

    // Pump client dispatch until events arrive (or timeout).
    for (int i = 0; i < 40; i++) (void)vein_nested_dispatch(h, 25);

    VeinNestedEvent events[64];
    int ne = 0;
    VeinNestedEvent ev;
    while (vein_nested_pop_event(h, &ev) == 1) {
        if (ne < 64) events[ne] = ev;
        ne++;
    }
    int have_resize = 0, have_enter = 0, have_motion = 0, have_axis = 0, have_frame = 0, have_leave = 0;
    int buttons = 0;
    for (int i = 0; i < ne && i < 64; i++) {
        uint32_t k = events[i].kind;
        if (k > VEIN_NESTED_EV_FRAME) {
            fprintf(stderr, "bogus event kind %u after v5 pointer events\n", k);
            rc = 27; goto done;
        }
        if (k == VEIN_NESTED_EV_RESIZE && events[i].width == 1024 && events[i].height == 768) have_resize = 1;
        if (k == VEIN_NESTED_EV_POINTER_ENTER) {
            have_enter = 1;
            if (events[i].x < 9.99 || events[i].x > 10.01 || events[i].y < 19.99 || events[i].y > 20.01) {
                fprintf(stderr, "bad enter coords %f,%f\n", events[i].x, events[i].y);
                rc = 28; goto done;
            }
        }
        if (k == VEIN_NESTED_EV_POINTER_MOTION) have_motion = 1;
        if (k == VEIN_NESTED_EV_POINTER_AXIS) {
            have_axis = 1;
            if (events[i].value < 0.99 || events[i].value > 1.01) {
                fprintf(stderr, "bad axis value %f\n", events[i].value);
                rc = 29; goto done;
            }
        }
        if (k == VEIN_NESTED_EV_POINTER_BUTTON) buttons++;
        if (k == VEIN_NESTED_EV_FRAME) have_frame = 1;
        if (k == VEIN_NESTED_EV_POINTER_LEAVE) have_leave = 1;
    }
    if (!have_resize || !have_enter || !have_motion || !have_axis || !have_frame || !have_leave || buttons != 2) {
        fprintf(stderr, "missing expected events: n=%d resize=%d enter=%d motion=%d axis=%d btn=%d frame=%d leave=%d\n",
                ne, have_resize, have_enter, have_motion, have_axis, buttons, have_frame, have_leave);
        rc = 30; goto done;
    }

    // Removed seat capabilities: keyboard-only -> none -> pointer-only -> all, with global_remove of seat.
    uint64_t seat_obj = atomic_load(&t.srv.seat_obj);
    if (seat_obj == 0) { fprintf(stderr, "no server seat_obj recorded\n"); rc = 31; goto done; }

    const uint32_t caps_seq[4] = { SEAT_CAP_KEYBOARD, TEST_CAP_NONE, SEAT_CAP_POINTER, SEAT_CAP_POINTER | SEAT_CAP_KEYBOARD };
    for (int ci = 0; ci < 4; ci++) {
        VeinWlArg ca[1] = { arg_u(caps_seq[ci]) };
        if (srv_post(&t.srv, seat_obj, 0u /* capabilities */, ca, 1u) != 0) { rc = 32; goto done; }
        for (int i = 0; i < 10; i++) (void)vein_nested_dispatch(h, 20);
        if (vein_nested_get_fd(h) < 0) { fprintf(stderr, "fd invalid after caps change\n"); rc = 33; goto done; }
    }

    // Exercise global removal (wl_registry.global_remove) for seat global.
    if (srv_destroy_global(&t.srv, g_seat) != 0) { rc = 34; goto done; }
    for (int i = 0; i < 10; i++) (void)vein_nested_dispatch(h, 20);

    // After capabilities churn, pointer/keyboard proxies on client must still be safe to dispatch on.
    uint64_t ptr2 = atomic_load(&t.srv.pointer_obj);
    if (ptr2 != 0) {
        VeinWlArg m2[3] = { arg_u(2000u), arg_fixed(30 * 256), arg_fixed(40 * 256) };
        if (srv_post(&t.srv, ptr2, 2u, m2, 3u) != 0) { rc = 35; goto done; }
        for (int i = 0; i < 10; i++) (void)vein_nested_dispatch(h, 20);
    }

done:
    if (h != 0) vein_nested_destroy(h);
    atomic_store(&t.srv.stop, 1);
    if (t.thread) pthread_join(t.thread, NULL);
    vein_wl_display_destroy(t.disp);
    t.disp = 0;
    cleanup_runtime_dir(t.runtime_dir);
    return rc;
}

// Scenario 2: duplicate compositor/shm globals + proxy hygiene under LSan.
static int scenario_duplicate_globals(const char *base_dir) {
    TestCtx t;
    if (ctx_start(&t, base_dir, "dup_globals") != 0) return 40;

    // Two explicit wl_compositor globals and two explicit wl_shm globals.
    // (Do NOT rely solely on native shm: we deliberately advertise duplicate shm.)
    uint32_t c1 = vein_wl_global_create(t.disp, VEIN_IFACE_wl_compositor, 4u, 0, 0);
    uint32_t c2 = vein_wl_global_create(t.disp, VEIN_IFACE_wl_compositor, 4u, 0, 0);
    uint32_t s1 = vein_wl_global_create(t.disp, VEIN_IFACE_wl_shm, 1u, 0, 0);
    uint32_t s2 = vein_wl_global_create(t.disp, VEIN_IFACE_wl_shm, 1u, 0, 0);
    uint32_t wm = vein_wl_global_create(t.disp, VEIN_IFACE_xdg_wm_base, 4u, 0, 0);
    if (!c1 || !c2 || !s1 || !s2 || !wm) return 41;

    t.srv.disp_id = t.disp;
    if (pthread_create(&t.thread, NULL, server_thread_main, &t.srv) != 0) return 42;

    int rc = 0;
    uint64_t h = vein_nested_create("dup-globals", 640, 480, 0);
    if (h == 0) { fprintf(stderr, "vein_nested_create failed with duplicate globals\n"); rc = 43; goto done; }

    vein_nested_set_title(h, "dup-globals-updated");
    for (int i = 0; i < 20; i++) (void)vein_nested_dispatch(h, 20);

    // Remove one compositor global and re-present after global_remove churn.
    if (srv_destroy_global(&t.srv, c1) != 0) { rc = 44; goto done; }
    for (int i = 0; i < 10; i++) (void)vein_nested_dispatch(h, 20);

    // Present a tiny valid 4x4 frame to exercise shm pool/buffer proxy lifecycle.
    uint8_t px[4 * 4 * 4];
    for (size_t i = 0; i < sizeof(px); i++) px[i] = (uint8_t)(i & 0xFFu);
    int32_t pr = vein_nested_present_shm(h, px, 4, 4, 16);
    if (pr != 0) { fprintf(stderr, "present_shm 4x4 returned %d on generic shm\n", pr); rc = 45; goto done; }
    uint64_t rel_target = atomic_load(&t.srv.released_buffers) + 1u;
    for (int i = 0; i < 50; i++) {
        (void)vein_nested_dispatch(h, 20);
        if (atomic_load(&t.srv.released_buffers) >= rel_target) {
            // Ensure the wl_buffer.release event is dispatched and proxy freed.
            for (int k = 0; k < 10; k++) (void)vein_nested_dispatch(h, 20);
            break;
        }
    }

done:
    if (h != 0) vein_nested_destroy(h);
    atomic_store(&t.srv.stop, 1);
    if (t.thread) pthread_join(t.thread, NULL);
    vein_wl_display_destroy(t.disp);
    t.disp = 0;
    cleanup_runtime_dir(t.runtime_dir);
    return rc;
}

// Scenario 3: overflowed present_shm dimensions + handle hygiene under UBSan/ASan.
static int scenario_present_shm_overflow(const char *base_dir) {
    TestCtx t;
    if (ctx_start(&t, base_dir, "shm_overflow") != 0) return 50;

    uint32_t c1 = vein_wl_global_create(t.disp, VEIN_IFACE_wl_compositor, 4u, 0, 0);
    uint32_t wm = vein_wl_global_create(t.disp, VEIN_IFACE_xdg_wm_base, 4u, 0, 0);
    if (!c1 || !wm) return 51;

    t.srv.disp_id = t.disp;
    if (pthread_create(&t.thread, NULL, server_thread_main, &t.srv) != 0) return 52;

    int rc = 0;
    uint64_t h = vein_nested_create("shm-overflow", 320, 240, 0);
    if (h == 0) { fprintf(stderr, "vein_nested_create failed in overflow scenario\n"); rc = 53; goto done; }

    uint8_t px[64 * 64 * 4];
    memset(px, 0xAB, sizeof(px));

    // Baseline valid present + buffer release roundtrip.
    if (vein_nested_present_shm(h, px, 4, 4, 16) != 0) {
        fprintf(stderr, "valid 4x4 present_shm failed\n");
        rc = 54; goto done;
    }
    uint64_t rel_target = atomic_load(&t.srv.released_buffers) + 1u;
    for (int i = 0; i < 50; i++) {
        (void)vein_nested_dispatch(h, 20);
        if (atomic_load(&t.srv.released_buffers) >= rel_target) {
            for (int k = 0; k < 10; k++) (void)vein_nested_dispatch(h, 20);
            break;
        }
    }

    // Invalid dimensions that must be rejected with -1 without side effects.
    struct { int32_t w, h, stride; int want; } cases[] = {
        { 0, 4, 0, -1 },
        { 4, 0, 16, -1 },
        { -4, 4, 16, -1 },
        { 4, -4, 16, -1 },
        { 4, 4, 15, -1 }, // stride < width*4
        { INT32_MAX, INT32_MAX, INT32_MAX, -1 },      // width*4 overflows int32
        { 0x40000000, 2, 16, -1 },                    // width*4 == 0 on wrap
        { 0x40000001, 4, 4, -1 },                     // width*4 wraps to small positive
        { 1073741824, 1073741824, 1073741823, -1 },
        { 65536, 65536, 262144, -1 },                 // large (int32_t)size pool truncation
    };
    size_t ncases = sizeof(cases) / sizeof(cases[0]);
    for (size_t i = 0; i < ncases; i++) {
        fprintf(stderr, "[overflow] case %zu w=%d h=%d stride=%d\n", i, cases[i].w, cases[i].h, cases[i].stride);
        fflush(stderr);
        int32_t r = vein_nested_present_shm(h, px, cases[i].w, cases[i].h, cases[i].stride);
        if (r != cases[i].want) {
            fprintf(stderr, "present_shm(w=%d,h=%d,stride=%d) returned %d, expected %d\n",
                    cases[i].w, cases[i].h, cases[i].stride, r, cases[i].want);
            rc = 55; goto done;
        }
    }
    if (vein_nested_present_shm(h, NULL, 4, 4, 16) != -1 ||
        vein_nested_present_shm(0, px, 4, 4, 16) != -1) {
        fprintf(stderr, "NULL rgba or handle=0 not rejected\n");
        rc = 56; goto done;
    }

    // Stale handle after destroy must fail cleanly (generation check).
    uint64_t dead_h = h;
    vein_nested_destroy(h);
    h = 0;
    if (vein_nested_present_shm(dead_h, px, 4, 4, 16) != -1 ||
        vein_nested_dispatch(dead_h, 0) != -1 || vein_nested_get_fd(dead_h) >= 0) {
        fprintf(stderr, "destroyed handle not rejected\n");
        rc = 57; goto done;
    }

done:
    if (h != 0) vein_nested_destroy(h);
    atomic_store(&t.srv.stop, 1);
    if (t.thread) pthread_join(t.thread, NULL);
    vein_wl_display_destroy(t.disp);
    t.disp = 0;
    cleanup_runtime_dir(t.runtime_dir);
    return rc;
}

typedef struct {
    const char *name;
    int (*fn)(const char *base_dir);
} Scenario;

static const Scenario k_scenarios[] = {
    { "pointer_v5", scenario_pointer_v5 },
    { "duplicate_globals", scenario_duplicate_globals },
    { "present_shm_overflow", scenario_present_shm_overflow },
};

static int run_child_timed(const char *name, int (*fn)(const char *), const char *base_dir) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        alarm(CHILD_TIMEOUT_SEC);
        int rc = fn(base_dir);
        fflush(NULL);
        exit(rc);
    }

    int status = 0;
    pid_t w = -1;
    for (int i = 0; i < (CHILD_TIMEOUT_SEC + 5) * 20; i++) {
        w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        sleep_ms(50);
    }
    if (w != pid) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        printf("[FAIL] %-24s timed out / hung child\n", name);
        fflush(stdout);
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("[PASS] %-24s\n", name);
        fflush(stdout);
        return 0;
    }
    if (WIFSIGNALED(status)) {
        printf("[FAIL] %-24s killed by signal %d\n", name, WTERMSIG(status));
    } else {
        printf("[FAIL] %-24s exit status %d\n", name, WEXITSTATUS(status));
    }
    fflush(stdout);
    return 1;
}

int main(int argc, char **argv) {
    char base_dir[] = "/tmp/vein-nested-wire-XXXXXX";
    if (!mkdtemp(base_dir)) { perror("mkdtemp"); return 2; }
    if (chmod(base_dir, 0700) != 0) { perror("chmod"); return 2; }

    int failures = 0;
    const size_t n = sizeof(k_scenarios) / sizeof(k_scenarios[0]);
    if (argc > 1) {
        int found = 0;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(argv[1], k_scenarios[i].name) == 0) {
                found = 1;
                failures = run_child_timed(k_scenarios[i].name, k_scenarios[i].fn, base_dir);
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "unknown scenario '%s' (expected pointer_v5, duplicate_globals, or present_shm_overflow)\n", argv[1]);
            failures = 2;
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            failures += run_child_timed(k_scenarios[i].name, k_scenarios[i].fn, base_dir);
        }
    }

    // Remove leftover per-scenario runtime directories if any child crashed before cleanup.
    DIR *d = opendir(base_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char sub[1024];
            snprintf(sub, sizeof(sub), "%s/%s", base_dir, de->d_name);
            cleanup_runtime_dir(sub);
        }
        closedir(d);
    }
    rmdir(base_dir);

    printf("summary: %d/%zu scenarios failed\n", failures, n);
    return failures ? 1 : 0;
}
