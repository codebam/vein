#define _GNU_SOURCE
#include "vein_abi.h"
#include "vein_wl_protocols.gen.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#define MAX_DISPLAYS 16u
#define MAX_CLIENTS  1024u
#define MAX_OBJS     65536u
#define MAX_GLOBALS  512u
#define MAX_PAYLOAD  (64u * 1024u)

typedef struct {
    VeinWlEvent ev;
    uint8_t *payload;
    uint32_t payload_len;
} QueuedWlEvent;

#define MAX_DISPATCH_TL_SNAPS 64u
#define MAX_OUTPUT_DESCS      16u
#define MAX_COLOR_CREATORS    128u
#define MAX_COLOR_DESCS       512u
#define VEIN_MAX_DMABUF_FORMATS 512u
#define VEIN_COLOR_SYNC_RING  256u

typedef struct {
    uint64_t obj_id;
    uint32_t sync_id;
} VeinColorSyncEntry;

static VeinColorSyncEntry g_color_sync_ring[VEIN_COLOR_SYNC_RING];
static uint32_t g_color_sync_head = 0u;

static void color_record_sync_id(uint64_t obj_id, uint32_t sync_id) {
    if (obj_id == 0u || sync_id == 0u) return;
    g_color_sync_ring[g_color_sync_head % VEIN_COLOR_SYNC_RING].obj_id = obj_id;
    g_color_sync_ring[g_color_sync_head % VEIN_COLOR_SYNC_RING].sync_id = sync_id;
    g_color_sync_head++;
}

#define VEIN_COLOR_ID_SDR     1u
#define VEIN_COLOR_ID_HDR     2u
#define VEIN_COLOR_KIND_PARAM 0u
#define VEIN_COLOR_KIND_SCRGB 1u
#define VEIN_COLOR_KIND_BT2100 2u
#define VEIN_COLOR_KIND_OUT_HDR 3u
#define VEIN_COLOR_KIND_OUT_SDR 4u

typedef struct {
    uint64_t obj_id;
    uint32_t tf_named;
    uint32_t primaries_named;
    uint32_t min_lum_0001;
    uint32_t max_lum;
    uint32_t ref_white;
    uint8_t  has_tf;
    uint8_t  has_primaries;
    uint8_t  has_luminances;
    uint8_t  in_use;
} VeinColorCreatorSlot;

typedef struct {
    uint64_t obj_id;
    uint32_t identity;
    uint32_t primaries_named;
    uint32_t tf_named;
    uint32_t min_lum_0001;
    uint32_t max_lum;
    uint32_t ref_white;
    uint8_t  kind;
    uint8_t  ready;
    uint8_t  has_stated_luminances;
    uint8_t  in_use;
} VeinColorDescSlot;

typedef struct {
    uint64_t output_id;
    int32_t  x;
    int32_t  y;
    int32_t  w;
    int32_t  h;
    int32_t  refresh_mhz;
    int32_t  phys_w_mm;
    int32_t  phys_h_mm;
    int32_t  scale;
    char     name[64];
    char     desc[128];
    uint8_t  in_use;
    uint8_t  is_hdr;
} VeinOutputDesc;

typedef struct {
    uint64_t win_id;
    char     app_id[256];
    char     title[256];
    uint8_t  in_use;
} ToplevelSnap;

typedef struct {
    struct wl_display *wl;
    struct wl_event_loop *loop;
    struct wl_listener client_created_listener;
    uint32_t gen;
    uint8_t  in_use;
    uint8_t  destroying;
    // Event ring
    QueuedWlEvent *queue;
    uint32_t q_head;
    uint32_t q_tail;
    uint32_t q_cap;
    uint32_t q_count;
    int32_t  out_w;
    int32_t  out_h;
    int32_t  out_refresh_mhz;
    int32_t  dmabuf_table_fd;
    uint32_t dmabuf_table_size;
    uint64_t dmabuf_main_dev;
    uint32_t dmabuf_num_formats;
    uint16_t dmabuf_linear_indices[VEIN_MAX_DMABUF_FORMATS];
    uint32_t dmabuf_linear_count;
    VeinOutputDesc outputs[MAX_OUTPUT_DESCS];
    ToplevelSnap snaps[MAX_DISPATCH_TL_SNAPS];
    uint32_t color_next_id;
    VeinColorCreatorSlot color_creators[MAX_COLOR_CREATORS];
    VeinColorDescSlot color_descs[MAX_COLOR_DESCS];
} DispSlot;

typedef struct {
    struct wl_client *wl;
    struct wl_listener destroy_listener;
    uint32_t disp_idx;
    uint32_t gen;
    uint32_t cap_mask;
    uint8_t  in_use;
    int32_t  pid;
    uint32_t uid;
    uint32_t gid;
} ClientSlot;

typedef struct {
    struct wl_resource *wl;
    struct wl_listener destroy_listener;
    uint64_t client_id;
    uint32_t disp_idx;
    uint32_t iface_idx;
    uint32_t gen;
    uint8_t  in_use;
    uint8_t  suppress_destroy_ev;
    uint64_t window_id;
    uint64_t output_id;
    uint64_t color_target_id;
    uint32_t color_sync_id;
    uint8_t  color_output_valid;
    uint32_t tl_state_mask;
} ObjSlot;

typedef struct {
    struct wl_global *wl;
    uint32_t disp_idx;
    uint32_t iface_idx;
    uint32_t version;
    uint32_t required_caps;
    uint32_t forbidden_caps;
    uint64_t output_id;
    uint8_t  in_use;
} GlobalSlot;

static DispSlot   g_disps[MAX_DISPLAYS];
static ClientSlot g_clients[MAX_CLIENTS];
static ObjSlot    g_objs[MAX_OBJS];
static GlobalSlot g_globals[MAX_GLOBALS];
static uint32_t   g_obj_alloc_cursor = 0u;

static uint64_t make_handle(uint32_t gen, uint32_t idx) {
    return ((uint64_t)gen << 32) | (uint64_t)idx;
}

static uint32_t handle_idx(uint64_t h) { return (uint32_t)(h & 0xFFFFFFFFu); }
static uint32_t handle_gen(uint64_t h) { return (uint32_t)(h >> 32); }

static DispSlot *get_disp(uint64_t h) {
    uint32_t idx = handle_idx(h);
    uint32_t gen = handle_gen(h);
    if (h == 0 || idx >= MAX_DISPLAYS || !g_disps[idx].in_use || g_disps[idx].gen != gen) return NULL;
    return &g_disps[idx];
}

static ClientSlot *get_client(uint64_t h) {
    uint32_t idx = handle_idx(h);
    uint32_t gen = handle_gen(h);
    if (h == 0 || idx >= MAX_CLIENTS || !g_clients[idx].in_use || g_clients[idx].gen != gen) return NULL;
    return &g_clients[idx];
}

static ObjSlot *get_obj(uint64_t h) {
    uint32_t idx = handle_idx(h);
    uint32_t gen = handle_gen(h);
    if (h == 0 || idx >= MAX_OBJS || !g_objs[idx].in_use || g_objs[idx].gen != gen) return NULL;
    return &g_objs[idx];
}

static const VeinOutputDesc *find_output_desc(const DispSlot *d, uint64_t output_id) {
    if (!d || output_id == 0u) return NULL;
    for (uint32_t i = 0; i < MAX_OUTPUT_DESCS; i++) {
        if (d->outputs[i].in_use && d->outputs[i].output_id == output_id) {
            return &d->outputs[i];
        }
    }
    return NULL;
}

static int push_event(DispSlot *d, const VeinWlEvent *ev, const uint8_t *payload, uint32_t payload_len) {
    if (!d || !ev) return -EINVAL;
    if (d->q_count == d->q_cap) {
        uint32_t new_cap = d->q_cap ? d->q_cap * 2u : 256u;
        QueuedWlEvent *nq = (QueuedWlEvent *)calloc(new_cap, sizeof(QueuedWlEvent));
        if (!nq) return -ENOMEM;
        for (uint32_t i = 0; i < d->q_count; i++) {
            uint32_t src = (d->q_head + i) % d->q_cap;
            nq[i] = d->queue[src];
        }
        free(d->queue);
        d->queue = nq;
        d->q_head = 0;
        d->q_tail = d->q_count;
        d->q_cap = new_cap;
    }
    uint8_t *p_copy = NULL;
    if (payload_len > 0) {
        if (!payload) return -ENOMEM;
        p_copy = malloc(payload_len);
        if (!p_copy) return -ENOMEM;
        memcpy(p_copy, payload, payload_len);
    }
    d->queue[d->q_tail].ev = *ev;
    d->queue[d->q_tail].payload = p_copy;
    d->queue[d->q_tail].payload_len = p_copy ? payload_len : 0u;
    d->q_tail = (d->q_tail + 1u) % d->q_cap;
    d->q_count++;
    return 0;
}

static void set_cloexec_fd(int fd) {
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

static void close_event_fds(const VeinWlEvent *ev) {
    if (!ev) return;
    uint32_t n = ev->arg_count <= VEIN_MAX_ARGS ? ev->arg_count : VEIN_MAX_ARGS;
    for (uint32_t i = 0; i < n; i++) {
        if (ev->args[i].kind == VEIN_ARG_FD && ev->args[i].fd >= 0) {
            close(ev->args[i].fd);
        }
    }
}

static uint64_t alloc_client_slot(uint32_t disp_idx, struct wl_client *wl, uint32_t cap_mask);

static ClientSlot *find_or_register_client(uint32_t disp_idx, struct wl_client *wl) {
    for (uint32_t i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].in_use && g_clients[i].wl == wl) return &g_clients[i];
    }
    uint64_t ch = alloc_client_slot(disp_idx, wl, VEIN_CLIENT_CAP_DEFAULT);
    return get_client(ch);
}

static void on_client_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    ClientSlot *cs = wl_container_of(listener, cs, destroy_listener);
    uint64_t cid = make_handle(cs->gen, (uint32_t)(cs - g_clients));
    if (cs->disp_idx < MAX_DISPLAYS && g_disps[cs->disp_idx].in_use && !g_disps[cs->disp_idx].destroying) {
        VeinWlEvent ev = {0};
        ev.kind = VEIN_WL_EV_CLIENT_DISCONNECT;
        ev.client_id = cid;
        push_event(&g_disps[cs->disp_idx], &ev, NULL, 0);
    }
    cs->wl = NULL;
    cs->in_use = 0;
    cs->gen++;
}

static uint64_t alloc_client_slot(uint32_t disp_idx, struct wl_client *wl, uint32_t cap_mask) {
    for (uint32_t i = 0; i < MAX_CLIENTS; i++) {
        if (!g_clients[i].in_use) {
            g_clients[i].in_use = 1;
            if (g_clients[i].gen == 0) g_clients[i].gen = 1;
            g_clients[i].wl = wl;
            g_clients[i].disp_idx = disp_idx;
            g_clients[i].cap_mask = cap_mask;
            pid_t pid = -1;
            uid_t uid = 0;
            gid_t gid = 0;
            wl_client_get_credentials(wl, &pid, &uid, &gid);
            g_clients[i].pid = (int32_t)pid;
            g_clients[i].uid = (uint32_t)uid;
            g_clients[i].gid = (uint32_t)gid;
            g_clients[i].destroy_listener.notify = on_client_destroy;
            wl_client_add_destroy_listener(wl, &g_clients[i].destroy_listener);
            uint64_t cid = make_handle(g_clients[i].gen, i);
            VeinWlEvent ev = {0};
            ev.kind = VEIN_WL_EV_CLIENT_CONNECT;
            ev.client_id = cid;
            push_event(&g_disps[disp_idx], &ev, NULL, 0);
            return cid;
        }
    }
    return 0;
}

static void on_client_created(struct wl_listener *listener, void *data) {
    DispSlot *d = wl_container_of(listener, d, client_created_listener);
    struct wl_client *client = (struct wl_client *)data;
    uint32_t disp_idx = (uint32_t)(d - g_disps);
    find_or_register_client(disp_idx, client);
}

static void color_cleanup_obj(DispSlot *d, uint64_t oid) {
    if (!d || oid == 0u) return;
    for (uint32_t i = 0; i < MAX_COLOR_CREATORS; i++) {
        if (d->color_creators[i].in_use && d->color_creators[i].obj_id == oid) {
            d->color_creators[i].in_use = 0u;
            d->color_creators[i].obj_id = 0u;
        }
    }
    for (uint32_t i = 0; i < MAX_COLOR_DESCS; i++) {
        if (d->color_descs[i].in_use && d->color_descs[i].obj_id == oid) {
            d->color_descs[i].in_use = 0u;
            d->color_descs[i].obj_id = 0u;
        }
    }
}

static uint32_t color_alloc_id(DispSlot *d) {
    if (d->color_next_id < 3u) d->color_next_id = 3u;
    uint32_t id = d->color_next_id;
    d->color_next_id = (id >= 0xfffffffeu) ? 3u : (id + 1u);
    return id;
}

static uint8_t color_output_is_hdr(const DispSlot *d, uint64_t output_id) {
    if (!d) return 0u;
    if (output_id != 0u) {
        const VeinOutputDesc *od = find_output_desc(d, output_id);
        return od ? od->is_hdr : 0u;
    }
    for (uint32_t i = 0; i < MAX_OUTPUT_DESCS; i++) {
        if (d->outputs[i].in_use && d->outputs[i].is_hdr) return 1u;
    }
    return 0u;
}

static int color_tf_supported(uint32_t tf, uint32_t ver) {
    if (tf == 5u || tf == 2u || tf == 3u || tf == 11u || tf == 13u) return 1;
    if (ver >= 2u) return tf == 14u;
    return (tf == 9u || tf == 10u);
}

static int color_primaries_supported(uint32_t p) {
    return (p == 1u || p == 6u || p == 9u || p == 10u);
}

static void color_primaries_ppm(uint32_t prim, int32_t out[8]) {
    if (prim == 6u) { // BT.2020
        int32_t v[8] = { 708000, 292000, 170000, 797000, 131000, 46000, 312700, 329000 };
        memcpy(out, v, sizeof(v));
    } else if (prim == 9u) { // Display P3
        int32_t v[8] = { 680000, 320000, 265000, 690000, 150000, 60000, 312700, 329000 };
        memcpy(out, v, sizeof(v));
    } else if (prim == 10u) { // Adobe RGB
        int32_t v[8] = { 640000, 330000, 210000, 710000, 150000, 60000, 312700, 329000 };
        memcpy(out, v, sizeof(v));
    } else { // sRGB / BT.709
        int32_t v[8] = { 640000, 330000, 300000, 600000, 150000, 60000, 312700, 329000 };
        memcpy(out, v, sizeof(v));
    }
}

static VeinColorDescSlot *color_alloc_desc(DispSlot *d, uint64_t obj_id) {
    int free_idx = -1;
    for (uint32_t i = 0; i < MAX_COLOR_DESCS; i++) {
        if (d->color_descs[i].in_use && d->color_descs[i].obj_id == obj_id) {
            return &d->color_descs[i];
        }
        if (!d->color_descs[i].in_use && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx < 0) free_idx = 0;
    memset(&d->color_descs[free_idx], 0, sizeof(VeinColorDescSlot));
    d->color_descs[free_idx].in_use = 1u;
    d->color_descs[free_idx].obj_id = obj_id;
    return &d->color_descs[free_idx];
}

static VeinColorDescSlot *color_find_desc(DispSlot *d, uint64_t obj_id) {
    for (uint32_t i = 0; i < MAX_COLOR_DESCS; i++) {
        if (d->color_descs[i].in_use && d->color_descs[i].obj_id == obj_id) {
            return &d->color_descs[i];
        }
    }
    return NULL;
}

static VeinColorCreatorSlot *color_find_creator(DispSlot *d, uint64_t obj_id) {
    for (uint32_t i = 0; i < MAX_COLOR_CREATORS; i++) {
        if (d->color_creators[i].in_use && d->color_creators[i].obj_id == obj_id) {
            return &d->color_creators[i];
        }
    }
    return NULL;
}

static void color_emit_ready(struct wl_resource *res, uint32_t identity) {
    if (!res) return;
    if (wl_resource_get_version(res) >= 2) {
        wl_resource_post_event(res, 2u, 0u, identity); // ready2(hi, lo)
    } else {
        wl_resource_post_event(res, 1u, identity); // ready(id)
    }
}

static void color_emit_output_desc(DispSlot *d, uint64_t desc_oid, uint8_t is_hdr) {
    ObjSlot *dos = get_obj(desc_oid);
    if (!dos || !dos->wl) return;
    uint32_t id = is_hdr ? VEIN_COLOR_ID_HDR : VEIN_COLOR_ID_SDR;
    VeinColorDescSlot *slot = color_alloc_desc(d, desc_oid);
    slot->identity = id;
    slot->ready = 1u;
    slot->has_stated_luminances = 0u;
    slot->min_lum_0001 = 2000u;
    if (is_hdr) {
        slot->kind = VEIN_COLOR_KIND_OUT_HDR;
        slot->primaries_named = 6u;  // BT.2020
        slot->tf_named = 11u;        // ST2084_PQ
        slot->max_lum = 1000u;
        slot->ref_white = 203u;
    } else {
        slot->kind = VEIN_COLOR_KIND_OUT_SDR;
        slot->primaries_named = 1u;  // sRGB
        slot->tf_named = (wl_resource_get_version(dos->wl) >= 2) ? 14u : 9u;
        slot->max_lum = 80u;
        slot->ref_white = 80u;
    }
    dos->color_sync_id = id;
    color_record_sync_id(desc_oid, id);
    color_emit_ready(dos->wl, id);
}

// Synchronously emit wp_color_manager_v1 ready/failed/info replies inside
// vein_wl_dispatcher BEFORE libwayland's synchronous wl_display.sync can
// overtake them during wl_display_roundtrip().
// Returns 1 if the request was completely handled in C (error or info-only)
// and should NOT be forwarded to Blood.
static int color_sync_dispatch(DispSlot *d, ObjSlot *os, struct wl_resource *res,
                               uint32_t iface_idx, uint32_t opcode, const VeinWlEvent *ev) {
    if (iface_idx == VEIN_IFACE_wp_color_manager_v1) {
        if (opcode == 1u && ev->new_obj_id != 0u) { // get_output(id, output)
            ObjSlot *co = get_obj(ev->new_obj_id);
            ObjSlot *wl_out = (ev->arg_count >= 2u) ? get_obj(ev->args[1].obj_id) : NULL;
            if (co) {
                if (wl_out && wl_out->iface_idx == VEIN_IFACE_wl_output) {
                    co->output_id = wl_out->output_id;
                    co->color_output_valid = (wl_out->output_id == 0u || find_output_desc(d, wl_out->output_id) != NULL) ? 1u : 0u;
                } else {
                    co->output_id = 0u;
                    co->color_output_valid = 0u;
                }
            }
            return 0;
        }
        if (opcode == 3u && ev->new_obj_id != 0u) { // get_surface_feedback(id, surface)
            ObjSlot *fb = get_obj(ev->new_obj_id);
            if (fb && ev->arg_count >= 2u) {
                fb->color_target_id = ev->args[1].obj_id;
            }
            return 0;
        }
        if (opcode == 4u) { // create_icc_creator -> unsupported_feature
            wl_resource_post_error(res, 0u, "icc_v2_v4 is unsupported");
            return 1;
        }
        if (opcode == 5u && ev->new_obj_id != 0u) { // create_parametric_creator(obj)
            int free_idx = -1;
            for (uint32_t i = 0; i < MAX_COLOR_CREATORS; i++) {
                if (!d->color_creators[i].in_use) { free_idx = (int)i; break; }
            }
            if (free_idx >= 0) {
                VeinColorCreatorSlot *cr = &d->color_creators[free_idx];
                memset(cr, 0, sizeof(*cr));
                cr->in_use = 1u;
                cr->obj_id = ev->new_obj_id;
                cr->min_lum_0001 = 2000u;
                cr->max_lum = 1000u;
                cr->ref_white = 203u;
            }
            return 0;
        }
        if ((opcode == 6u || opcode == 8u) && ev->new_obj_id != 0u) { // create_windows_scrgb / bt2100
            ObjSlot *dos = get_obj(ev->new_obj_id);
            if (dos && dos->wl) {
                uint32_t id = color_alloc_id(d);
                VeinColorDescSlot *slot = color_alloc_desc(d, ev->new_obj_id);
                slot->identity = id;
                slot->ready = 1u;
                slot->has_stated_luminances = 0u;
                slot->min_lum_0001 = 2000u;
                slot->max_lum = 1000u;
                slot->ref_white = 203u;
                if (opcode == 6u) {
                    slot->kind = VEIN_COLOR_KIND_SCRGB;
                    slot->primaries_named = 1u;
                    slot->tf_named = 5u;
                } else {
                    slot->kind = VEIN_COLOR_KIND_BT2100;
                    slot->primaries_named = 6u;
                    slot->tf_named = 11u;
                }
                dos->color_sync_id = id;
                color_record_sync_id(ev->new_obj_id, id);
                color_emit_ready(dos->wl, id);
            }
            return 0;
        }
        if (opcode == 7u && ev->new_obj_id != 0u) { // get_image_description(id, ref)
            ObjSlot *dos = get_obj(ev->new_obj_id);
            if (dos && dos->wl) {
                VeinColorDescSlot *slot = color_alloc_desc(d, ev->new_obj_id);
                slot->kind = VEIN_COLOR_KIND_PARAM;
                slot->ready = 0u;
                dos->color_sync_id = 0xFFFFFFFFu;
                color_record_sync_id(ev->new_obj_id, 0xFFFFFFFFu);
                wl_resource_post_event(dos->wl, 0u, 1u, "this compositor creates no image description references");
            }
            return 0;
        }
        return 0;
    }

    if (iface_idx == VEIN_IFACE_wp_image_description_creator_params_v1) {
        // Unsupported features: set_tf_power(2), set_primaries(4),
        // set_mastering_display_primaries(6), set_mastering_luminance(7)
        if (opcode == 2u || opcode == 4u || opcode == 6u || opcode == 7u) {
            wl_resource_post_error(res, 2u, "unsupported parametric creator feature");
            return 1;
        }
        if (opcode == 8u || opcode == 9u) { // set_max_cll / set_max_fall (no-op allowed)
            return 0;
        }
        VeinColorCreatorSlot *cr = color_find_creator(d, ev->obj_id);
        if (!cr) return 0;
        if (opcode == 1u) { // set_tf_named(tf)
            if (cr->has_tf) {
                wl_resource_post_error(res, 1u, "tf already set");
                return 1;
            }
            uint32_t tf = ev->args[0].u;
            if (!color_tf_supported(tf, ev->version)) {
                wl_resource_post_error(res, 3u, "unsupported transfer function");
                return 1;
            }
            cr->tf_named = tf;
            cr->has_tf = 1u;
            return 0;
        }
        if (opcode == 3u) { // set_primaries_named(prim)
            if (cr->has_primaries) {
                wl_resource_post_error(res, 1u, "primaries already set");
                return 1;
            }
            uint32_t prim = ev->args[0].u;
            if (!color_primaries_supported(prim)) {
                wl_resource_post_error(res, 4u, "unsupported primaries");
                return 1;
            }
            cr->primaries_named = prim;
            cr->has_primaries = 1u;
            return 0;
        }
        if (opcode == 5u) { // set_luminances(min, max, ref)
            if (cr->has_luminances) {
                wl_resource_post_error(res, 1u, "luminances already set");
                return 1;
            }
            uint32_t min_l = ev->args[0].u;
            uint32_t max_l = ev->args[1].u;
            uint32_t ref_w = ev->args[2].u;
            double min_cd = (double)min_l / 10000.0;
            if (!((double)max_l > min_cd && (double)ref_w > min_cd)) {
                wl_resource_post_error(res, 5u, "invalid luminance range");
                return 1;
            }
            cr->min_lum_0001 = min_l;
            cr->max_lum = max_l;
            cr->ref_white = ref_w;
            cr->has_luminances = 1u;
            return 0;
        }
        if (opcode == 0u && ev->new_obj_id != 0u) { // create(image_description)
            if (!cr->has_tf || !cr->has_primaries) {
                wl_resource_post_error(res, 0u, "missing tf or primaries");
                cr->in_use = 0u;
                return 1;
            }
            ObjSlot *dos = get_obj(ev->new_obj_id);
            if (dos && dos->wl) {
                uint32_t id = color_alloc_id(d);
                VeinColorDescSlot *slot = color_alloc_desc(d, ev->new_obj_id);
                slot->kind = VEIN_COLOR_KIND_PARAM;
                slot->identity = id;
                slot->primaries_named = cr->primaries_named;
                slot->tf_named = cr->tf_named;
                slot->min_lum_0001 = cr->min_lum_0001;
                slot->max_lum = cr->has_luminances ? cr->max_lum
                    : (cr->tf_named == 11u ? 10000u : (cr->tf_named == 13u ? 1000u : cr->ref_white));
                slot->ref_white = cr->ref_white;
                slot->ready = 1u;
                slot->has_stated_luminances = cr->has_luminances;
                dos->color_sync_id = id;
                color_record_sync_id(ev->new_obj_id, id);
                color_emit_ready(dos->wl, id);
            }
            cr->in_use = 0u;
            return 0;
        }
        return 0;
    }

    if (iface_idx == VEIN_IFACE_wp_color_management_output_v1 && opcode == 1u && ev->new_obj_id != 0u) {
        ObjSlot *dos = get_obj(ev->new_obj_id);
        int alive = os->color_output_valid && (os->output_id == 0u || find_output_desc(d, os->output_id) != NULL);
        if (!alive) {
            if (dos && dos->wl) {
                VeinColorDescSlot *slot = color_alloc_desc(d, ev->new_obj_id);
                slot->kind = VEIN_COLOR_KIND_PARAM;
                slot->ready = 0u;
                dos->color_sync_id = 0xFFFFFFFFu;
                color_record_sync_id(ev->new_obj_id, 0xFFFFFFFFu);
                wl_resource_post_event(dos->wl, 0u, 3u, "the output no longer exists"); // CAUSE_NO_OUTPUT = 3
            }
            return 0;
        }
        uint8_t is_hdr = color_output_is_hdr(d, os->output_id);
        color_emit_output_desc(d, ev->new_obj_id, is_hdr);
        return 0;
    }

    if (iface_idx == VEIN_IFACE_wp_color_management_surface_feedback_v1 && (opcode == 1u || opcode == 2u) && ev->new_obj_id != 0u) {
        ObjSlot *surf_os = get_obj(os->color_target_id);
        if (!surf_os || !surf_os->wl) {
            wl_resource_post_error(res, 0u, "surface feedback object is inert"); // ERROR_INERT = 0
            return 1;
        }
        uint8_t is_hdr = color_output_is_hdr(d, surf_os->output_id);
        color_emit_output_desc(d, ev->new_obj_id, is_hdr);
        return 0;
    }

    if (iface_idx == VEIN_IFACE_wp_image_description_v1 && opcode == 1u && ev->new_obj_id != 0u) { // get_information
        VeinColorDescSlot *desc = color_find_desc(d, ev->obj_id);
        if (!desc) return 0;
        if (!desc->ready) {
            wl_resource_post_error(res, 0u, "image description not ready"); // ERROR_NOT_READY = 0
            return 1;
        }
        if (desc->kind == VEIN_COLOR_KIND_SCRGB || desc->kind == VEIN_COLOR_KIND_BT2100) {
            wl_resource_post_error(res, 1u, "no information for Windows image description"); // ERROR_NO_INFORMATION = 1
            return 1;
        }
        ObjSlot *ios = get_obj(ev->new_obj_id);
        if (ios && ios->wl) {
            int32_t p[8];
            color_primaries_ppm(desc->primaries_named, p);
            wl_resource_post_event(ios->wl, 3u, desc->primaries_named); // primaries_named
            wl_resource_post_event(ios->wl, 2u, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]); // primaries
            wl_resource_post_event(ios->wl, 5u, desc->tf_named); // tf_named
            int is_pq = (desc->kind == VEIN_COLOR_KIND_OUT_HDR || desc->tf_named == 11u);
            int is_hlg = (desc->tf_named == 13u);
            uint32_t enc_max = is_pq ? 10000u : (desc->has_stated_luminances ? desc->max_lum : (is_hlg ? 1000u : desc->ref_white));
            uint32_t tgt_max = is_pq ? 1000u : (desc->has_stated_luminances ? desc->max_lum : (is_hlg ? 1000u : desc->ref_white));
            wl_resource_post_event(ios->wl, 6u, desc->min_lum_0001, enc_max, desc->ref_white); // luminances
            wl_resource_post_event(ios->wl, 7u, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]); // target_primaries
            wl_resource_post_event(ios->wl, 8u, desc->min_lum_0001, tgt_max); // target_luminance
            wl_resource_post_event(ios->wl, 0u); // done
            wl_resource_destroy(ios->wl);
        }
        return 1;
    }

    return 0;
}

static void on_obj_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    ObjSlot *os = wl_container_of(listener, os, destroy_listener);
    uint64_t oid = make_handle(os->gen, (uint32_t)(os - g_objs));
    if (os->disp_idx < MAX_DISPLAYS && g_disps[os->disp_idx].in_use) {
        color_cleanup_obj(&g_disps[os->disp_idx], oid);
    }
    if (!os->suppress_destroy_ev && os->disp_idx < MAX_DISPLAYS && g_disps[os->disp_idx].in_use && !g_disps[os->disp_idx].destroying) {
        VeinWlEvent ev = {0};
        ev.kind = VEIN_WL_EV_OBJ_DESTROY;
        ev.iface_idx = os->iface_idx;
        ev.client_id = os->client_id;
        ev.obj_id = oid;
        push_event(&g_disps[os->disp_idx], &ev, NULL, 0);
    }
    os->wl = NULL;
    os->in_use = 0;
    os->suppress_destroy_ev = 0;
    os->window_id = 0;
    os->output_id = 0;
    os->color_target_id = 0;
    os->color_sync_id = 0;
    os->color_output_valid = 0;
    os->tl_state_mask = 0;
    os->gen++;
}

static int vein_wl_dispatcher(const void *impl, void *target, uint32_t opcode,
                              const struct wl_message *message, union wl_argument *args);

static uint64_t alloc_obj_slot(uint32_t disp_idx, uint64_t client_id, uint32_t iface_idx, struct wl_resource *res) {
    uint32_t start = g_obj_alloc_cursor;
    for (uint32_t step = 0; step < MAX_OBJS; step++) {
        uint32_t i = (start + step) % MAX_OBJS;
        if (!g_objs[i].in_use) {
            g_obj_alloc_cursor = (i + 1u) % MAX_OBJS;
            g_objs[i].in_use = 1;
            if (g_objs[i].gen == 0) g_objs[i].gen = 1;
            g_objs[i].wl = res;
            g_objs[i].disp_idx = disp_idx;
            g_objs[i].client_id = client_id;
            g_objs[i].iface_idx = iface_idx;
            g_objs[i].suppress_destroy_ev = 0;
            g_objs[i].window_id = 0;
            g_objs[i].output_id = 0;
            g_objs[i].color_target_id = 0;
            g_objs[i].color_sync_id = 0;
            g_objs[i].color_output_valid = 0;
            g_objs[i].tl_state_mask = 0;
            g_objs[i].destroy_listener.notify = on_obj_destroy;
            wl_resource_add_destroy_listener(res, &g_objs[i].destroy_listener);
            uint64_t oid = make_handle(g_objs[i].gen, i);
            wl_resource_set_dispatcher(res, vein_wl_dispatcher, &g_objs[i], (void *)(uintptr_t)oid, NULL);
            return oid;
        }
    }
    return 0;
}

static uint64_t lookup_obj_for_resource(uint32_t disp_idx, struct wl_resource *res) {
    if (!res) return 0;
    struct wl_listener *l = wl_resource_get_destroy_listener(res, on_obj_destroy);
    if (l) {
        ObjSlot *os = wl_container_of(l, os, destroy_listener);
        if (os->in_use && os->wl == res) {
            return make_handle(os->gen, (uint32_t)(os - g_objs));
        }
    }
    // Adopt externally created resources (e.g. libwayland-server wl_shm_buffer wl_buffer)
    // without overwriting their dispatcher or user_data!
    struct wl_client *wl_cli = wl_resource_get_client(res);
    ClientSlot *cs = find_or_register_client(disp_idx, wl_cli);
    if (!cs) return 0;
    uint64_t client_id = make_handle(cs->gen, (uint32_t)(cs - g_clients));
    int32_t found = vein_wl_find_iface(wl_resource_get_class(res));
    uint32_t iface_idx = found >= 0 ? (uint32_t)found : 0u;
    for (uint32_t i = 0; i < MAX_OBJS; i++) {
        if (!g_objs[i].in_use) {
            g_objs[i].in_use = 1;
            if (g_objs[i].gen == 0) g_objs[i].gen = 1;
            g_objs[i].wl = res;
            g_objs[i].disp_idx = disp_idx;
            g_objs[i].client_id = client_id;
            g_objs[i].iface_idx = iface_idx;
            g_objs[i].suppress_destroy_ev = 0;
            g_objs[i].window_id = 0;
            g_objs[i].output_id = 0;
            g_objs[i].color_target_id = 0;
            g_objs[i].color_sync_id = 0;
            g_objs[i].color_output_valid = 0;
            g_objs[i].tl_state_mask = 0;
            g_objs[i].destroy_listener.notify = on_obj_destroy;
            wl_resource_add_destroy_listener(res, &g_objs[i].destroy_listener);
            return make_handle(g_objs[i].gen, i);
        }
    }
    return 0;
}

static void parse_sig_args(uint32_t disp_idx, const char *sig, const union wl_argument *wl_args, VeinWlEvent *ev,
                           uint8_t *payload, uint32_t *payload_len, size_t payload_cap) {
    const char *p = sig;
    while (*p >= '0' && *p <= '9') p++;
    uint32_t wi = 0;
    uint32_t ai = 0;
    while (*p && ai < VEIN_MAX_ARGS) {
        int allow_null = 0;
        if (*p == '?') { allow_null = 1; p++; }
        (void)allow_null;
        VeinWlArg *a = &ev->args[ai];
        switch (*p) {
            case 'i':
                a->kind = VEIN_ARG_INT;
                a->i = wl_args[wi].i;
                break;
            case 'u':
                a->kind = VEIN_ARG_UINT;
                a->u = wl_args[wi].u;
                break;
            case 'f':
                a->kind = VEIN_ARG_FIXED;
                a->fixed_raw = wl_args[wi].f;
                break;
            case 's': {
                a->kind = VEIN_ARG_STR;
                const char *s = wl_args[wi].s;
                if (s) {
                    size_t sl = strlen(s);
                    if (*payload_len + sl <= payload_cap) {
                        a->offset = *payload_len;
                        a->len = (uint32_t)sl;
                        memcpy(payload + *payload_len, s, sl);
                        *payload_len += (uint32_t)sl;
                    }
                } else {
                    a->offset = 0;
                    a->len = 0;
                }
                break;
            }
            case 'o':
                a->kind = VEIN_ARG_OBJ;
                a->obj_id = lookup_obj_for_resource(disp_idx, (struct wl_resource *)wl_args[wi].o);
                break;
            case 'n':
                a->kind = VEIN_ARG_NEW_ID;
                a->u = wl_args[wi].n;
                break;
            case 'a': {
                a->kind = VEIN_ARG_ARRAY;
                struct wl_array *arr = wl_args[wi].a;
                if (arr && arr->size > 0 && (*payload_len + arr->size <= payload_cap)) {
                    a->offset = *payload_len;
                    a->len = (uint32_t)arr->size;
                    memcpy(payload + *payload_len, arr->data, arr->size);
                    *payload_len += (uint32_t)arr->size;
                }
                break;
            }
            case 'h':
                a->kind = VEIN_ARG_FD;
                a->fd = wl_args[wi].h;
                set_cloexec_fd(a->fd);
                break;
            default:
                break;
        }
        wi++;
        ai++;
        p++;
    }
    ev->arg_count = ai;
}

static int vein_wl_dispatcher(const void *impl, void *target, uint32_t opcode,
                              const struct wl_message *message, union wl_argument *args) {
    (void)impl;
    struct wl_resource *res = (struct wl_resource *)target;
    struct wl_listener *dl = res ? wl_resource_get_destroy_listener(res, on_obj_destroy) : NULL;
    if (!dl) return 0;
    ObjSlot *os = wl_container_of(dl, os, destroy_listener);
    if (!os->in_use || os->wl != res) return 0;
    uint64_t oid = make_handle(os->gen, (uint32_t)(os - g_objs));

    uint32_t disp_idx = os->disp_idx;
    if (disp_idx >= MAX_DISPLAYS || !g_disps[disp_idx].in_use) return 0;
    DispSlot *d = &g_disps[disp_idx];

    uint32_t iface_idx = os->iface_idx;
    if (iface_idx >= VEIN_WL_IFACE_COUNT) return 0;
    const VeinWlIfaceDesc *desc = &vein_wl_ifaces[iface_idx];
    if (opcode >= desc->req_count) return 0;
    const VeinWlReqMeta *meta = &desc->reqs[opcode];

    VeinWlEvent ev = {0};
    ev.kind = VEIN_WL_EV_REQUEST;
    ev.iface_idx = iface_idx;
    ev.opcode = opcode;
    ev.version = (uint32_t)wl_resource_get_version(res);
    ev.client_id = os->client_id;
    ev.obj_id = oid;

    uint8_t *payload = (uint8_t *)malloc(MAX_PAYLOAD);
    uint32_t payload_len = 0;
    if (!payload) {
        wl_client_post_no_memory(wl_resource_get_client(res));
        return 0;
    }
    parse_sig_args(disp_idx, message->signature, args, &ev, payload, &payload_len, MAX_PAYLOAD);

    // Immediate new_id creation inside dispatcher so batched client requests resolve!
    if (meta->new_id_arg_index >= 0 && (uint32_t)meta->new_id_arg_index < ev.arg_count) {
        int32_t child_iface = meta->new_id_iface_idx;
        if (child_iface >= 0 && (uint32_t)child_iface < VEIN_WL_IFACE_COUNT) {
            uint32_t new_wl_id = ev.args[meta->new_id_arg_index].u;
            struct wl_client *client = wl_resource_get_client(res);
            uint32_t ver = (uint32_t)wl_resource_get_version(res);
            if (ver > vein_wl_ifaces[child_iface].max_version) {
                ver = vein_wl_ifaces[child_iface].max_version;
            }
            struct wl_resource *child_res = wl_resource_create(client, vein_wl_ifaces[child_iface].iface, (int)ver, new_wl_id);
            if (!child_res) {
                close_event_fds(&ev);
                free(payload);
                wl_client_post_no_memory(client);
                return 0;
            }
            uint64_t child_oid = alloc_obj_slot(disp_idx, os->client_id, (uint32_t)child_iface, child_res);
            if (child_oid == 0u) {
                wl_resource_destroy(child_res);
                close_event_fds(&ev);
                free(payload);
                wl_client_post_no_memory(client);
                return 0;
            }
            ev.new_obj_id = child_oid;
            ev.args[meta->new_id_arg_index].obj_id = child_oid;
        }
    }

    int color_handled = color_sync_dispatch(d, os, res, iface_idx, opcode, &ev);
    if (!color_handled) {
        push_event(d, &ev, payload, payload_len);
    }
    free(payload);
    if (color_handled) {
        if (meta->is_destructor && iface_idx != VEIN_IFACE_ext_session_lock_v1) {
            wl_resource_destroy(res);
        }
        return 0;
    }

    // Emit zwlr_foreign_toplevel_handle_v1 state + done synchronously so a
    // client's pipelined `set_fullscreen` + `wl_display.sync` always observes
    // the new state before its roundtrip returns.
    // Emit synchronous replies for pipelined requests that Xwayland & clients wait on via roundtrip.
    if (iface_idx == VEIN_IFACE_zxdg_output_manager_v1 && opcode == 1u && ev.new_obj_id != 0u) {
        ObjSlot *xos = get_obj(ev.new_obj_id);
        if (xos && xos->wl) {
            ObjSlot *wl_out = ev.arg_count >= 2u ? get_obj(ev.args[1].obj_id) : NULL;
            const VeinOutputDesc *od = (wl_out && wl_out->output_id != 0u)
                ? find_output_desc(d, wl_out->output_id) : NULL;
            uint32_t xover = (uint32_t)wl_resource_get_version(xos->wl);
            if (od) {
                xos->output_id = wl_out->output_id;
                int32_t ow = od->w > 0 ? od->w : (d->out_w > 0 ? d->out_w : 1920);
                int32_t oh = od->h > 0 ? od->h : (d->out_h > 0 ? d->out_h : 1080);
                const char *oname = od->name[0] ? od->name : "OUTPUT";
                const char *odesc = od->desc[0] ? od->desc : oname;
                wl_resource_post_event(xos->wl, 0u, od->x, od->y); // logical_position
                wl_resource_post_event(xos->wl, 1u, ow, oh);       // logical_size
                if (xover >= 2u) {
                    wl_resource_post_event(xos->wl, 3u, oname);    // name
                    wl_resource_post_event(xos->wl, 4u, odesc);    // description
                }
                if (xover < 3u) {
                    wl_resource_post_event(xos->wl, 2u);           // done (deprecated in v3+)
                } else if (wl_out && wl_out->wl && wl_resource_get_version(wl_out->wl) >= 2) {
                    wl_resource_post_event(wl_out->wl, 2u);        // wl_output.done commits xdg_output in v3+
                }
            } else {
                int32_t ow = d->out_w > 0 ? d->out_w : 1920;
                int32_t oh = d->out_h > 0 ? d->out_h : 1080;
                wl_resource_post_event(xos->wl, 0u, 0, 0);        // logical_position
                wl_resource_post_event(xos->wl, 1u, ow, oh);      // logical_size
                if (xover >= 2u) {
                    wl_resource_post_event(xos->wl, 3u, "HEADLESS-1");      // name
                    wl_resource_post_event(xos->wl, 4u, "Headless Output"); // description
                }
                if (xover < 3u) {
                    wl_resource_post_event(xos->wl, 2u);          // done
                } else if (wl_out && wl_out->wl && wl_resource_get_version(wl_out->wl) >= 2) {
                    wl_resource_post_event(wl_out->wl, 2u);       // wl_output.done
                }
            }
        }
    }

    // Emit synchronous zwp_linux_dmabuf_feedback_v1 events on get_default_feedback /
    // get_surface_feedback so clients pipelining with wl_display.sync (Mesa Vulkan WSI,
    // Chromium/Electron) always receive format_table + tranches + done before roundtrip returns.
    if (iface_idx == VEIN_IFACE_zwp_linux_dmabuf_v1 && (opcode == 2u || opcode == 3u) && ev.new_obj_id != 0u) {
        if (d->dmabuf_table_fd >= 0 && d->dmabuf_main_dev != 0u && d->dmabuf_num_formats > 0u) {
            ObjSlot *fos = get_obj(ev.new_obj_id);
            if (fos && fos->wl) {
                uint32_t nfmt = d->dmabuf_num_formats;
                if (nfmt > VEIN_MAX_DMABUF_FORMATS) nfmt = VEIN_MAX_DMABUF_FORMATS;
                uint16_t all_idx[VEIN_MAX_DMABUF_FORMATS];
                for (uint32_t k = 0; k < nfmt; k++) all_idx[k] = (uint16_t)k;
                uint64_t dev = d->dmabuf_main_dev;
                struct wl_array dev_arr;
                dev_arr.data = &dev;
                dev_arr.size = sizeof(dev);
                dev_arr.alloc = sizeof(dev);
                struct wl_array all_arr;
                all_arr.data = all_idx;
                all_arr.size = nfmt * sizeof(uint16_t);
                all_arr.alloc = all_arr.size;
                wl_resource_post_event(fos->wl, 1u, d->dmabuf_table_fd, d->dmabuf_table_size); // format_table
                wl_resource_post_event(fos->wl, 2u, &dev_arr);                                  // main_device
                // Tranche 1: Native scanout (flags = SCANOUT = 1)
                wl_resource_post_event(fos->wl, 4u, &dev_arr);                                  // tranche_target_device
                wl_resource_post_event(fos->wl, 6u, 1u);                                        // tranche_flags
                wl_resource_post_event(fos->wl, 5u, &all_arr);                                  // tranche_formats
                wl_resource_post_event(fos->wl, 3u);                                            // tranche_done
                // Tranche 2: Native sampling (flags = 0)
                wl_resource_post_event(fos->wl, 4u, &dev_arr);
                wl_resource_post_event(fos->wl, 6u, 0u);
                wl_resource_post_event(fos->wl, 5u, &all_arr);
                wl_resource_post_event(fos->wl, 3u);
                // Tranche 3: Linear portable fallback (flags = 0)
                if (d->dmabuf_linear_count > 0u) {
                    struct wl_array lin_arr;
                    lin_arr.data = d->dmabuf_linear_indices;
                    lin_arr.size = d->dmabuf_linear_count * sizeof(uint16_t);
                    lin_arr.alloc = lin_arr.size;
                    wl_resource_post_event(fos->wl, 4u, &dev_arr);
                    wl_resource_post_event(fos->wl, 6u, 0u);
                    wl_resource_post_event(fos->wl, 5u, &lin_arr);
                    wl_resource_post_event(fos->wl, 3u);
                }
                wl_resource_post_event(fos->wl, 0u);                                            // done
            }
        }
    }

    if (iface_idx == VEIN_IFACE_zwlr_foreign_toplevel_handle_v1) {
        int state_changed = 0;
        if (opcode == 0u) { os->tl_state_mask |= (1u << 0); state_changed = 1; }      // set_maximized
        else if (opcode == 1u) { os->tl_state_mask &= ~(1u << 0); state_changed = 1; } // unset_maximized
        else if (opcode == 2u) { os->tl_state_mask |= (1u << 1); os->tl_state_mask &= ~(1u << 2); state_changed = 1; } // set_minimized (clears activated)
        else if (opcode == 3u) { os->tl_state_mask &= ~(1u << 1); state_changed = 1; } // unset_minimized
        else if (opcode == 8u) { os->tl_state_mask |= (1u << 3); state_changed = 1; }  // set_fullscreen
        else if (opcode == 9u) { os->tl_state_mask &= ~(1u << 3); state_changed = 1; } // unset_fullscreen
        if (state_changed) {
            uint32_t vals[4];
            size_t nvals = 0;
            for (uint32_t bit = 0; bit < 4; bit++) {
                if (os->tl_state_mask & (1u << bit)) vals[nvals++] = bit;
            }
            struct wl_array st_arr;
            st_arr.data = vals;
            st_arr.size = nvals * sizeof(uint32_t);
            st_arr.alloc = st_arr.size;
            wl_resource_post_event(res, 4u, &st_arr); // state
            wl_resource_post_event(res, 5u);          // done
        }
    }

    if (meta->is_destructor && iface_idx != VEIN_IFACE_ext_session_lock_v1) {
        wl_resource_destroy(res);
    }
    return 0;
}

static bool vein_global_filter(const struct wl_client *client, const struct wl_global *global, void *data) {
    (void)data;
    const struct wl_interface *iface = wl_global_get_interface(global);
    if (iface && iface->name && strcmp(iface->name, "wl_shm") == 0) {
        return true;
    }
    uintptr_t p = (uintptr_t)wl_global_get_user_data(global);
    uintptr_t base = (uintptr_t)g_globals;
    if (p < base || p >= base + sizeof(g_globals)) {
        return false;
    }
    const GlobalSlot *gs = (const GlobalSlot *)p;
    if (!gs->in_use) return false;
    uint32_t caps = VEIN_CLIENT_CAP_DEFAULT;
    for (uint32_t i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].in_use && g_clients[i].wl == client) {
            caps = g_clients[i].cap_mask;
            break;
        }
    }
    if ((caps & gs->required_caps) != gs->required_caps) return false;
    if ((caps & gs->forbidden_caps) != 0u) return false;
    return true;
}

static void on_global_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    GlobalSlot *gs = (GlobalSlot *)data;
    if (!gs || !gs->in_use) return;
    if (gs->disp_idx >= MAX_DISPLAYS || !g_disps[gs->disp_idx].in_use) return;
    ClientSlot *cs = find_or_register_client(gs->disp_idx, client);
    if (!cs) { wl_client_post_no_memory(client); return; }

    // Enforce capability filter at bind time too so blind binds are rejected
    if ((cs->cap_mask & gs->required_caps) != gs->required_caps || (cs->cap_mask & gs->forbidden_caps) != 0u) {
        wl_client_post_implementation_error(client, "unauthorized global bind: %s", vein_wl_ifaces[gs->iface_idx].iface->name);
        return;
    }

    uint32_t bound_ver = version;
    if (bound_ver > gs->version) bound_ver = gs->version;
    struct wl_resource *res = wl_resource_create(client, vein_wl_ifaces[gs->iface_idx].iface, (int)bound_ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }

    uint64_t cid = make_handle(cs->gen, (uint32_t)(cs - g_clients));
    uint64_t oid = alloc_obj_slot(gs->disp_idx, cid, gs->iface_idx, res);
    if (oid == 0u) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }

    // Emit static bind-time advertisements synchronously inside on_global_bind so
    // a client's pipelined `wl_registry.bind` + `wl_display.sync` roundtrip always
    // receives all advertisements BEFORE `wl_callback.done`.
    DispSlot *disp = &g_disps[gs->disp_idx];
    if (gs->iface_idx == VEIN_IFACE_wl_seat) {
        wl_resource_post_event(res, 0u, 7u); // capabilities: POINTER | KEYBOARD | TOUCH
        if (bound_ver >= 2u) {
            wl_resource_post_event(res, 1u, "seat0");
        }
    } else if (gs->iface_idx == VEIN_IFACE_wl_output) {
        const VeinOutputDesc *od = gs->output_id != 0u ? find_output_desc(disp, gs->output_id) : NULL;
        if (od) {
            ObjSlot *os = get_obj(oid);
            if (os) os->output_id = gs->output_id;
            int32_t ow = od->w > 0 ? od->w : (disp->out_w > 0 ? disp->out_w : 1920);
            int32_t oh = od->h > 0 ? od->h : (disp->out_h > 0 ? disp->out_h : 1080);
            int32_t oref = od->refresh_mhz > 0 ? od->refresh_mhz : (disp->out_refresh_mhz > 0 ? disp->out_refresh_mhz : 60000);
            int32_t pw = od->phys_w_mm > 0 ? od->phys_w_mm : 508;
            int32_t ph = od->phys_h_mm > 0 ? od->phys_h_mm : 286;
            int32_t oscale = od->scale > 0 ? od->scale : 1;
            const char *oname = od->name[0] ? od->name : "OUTPUT";
            const char *odesc = od->desc[0] ? od->desc : oname;
            wl_resource_post_event(res, 0u, od->x, od->y, pw, ph, 0, "Vein", oname, 0);
            wl_resource_post_event(res, 1u, 3u, ow, oh, oref);
            if (bound_ver >= 2u) wl_resource_post_event(res, 3u, oscale);
            if (bound_ver >= 4u) {
                wl_resource_post_event(res, 4u, oname);
                wl_resource_post_event(res, 5u, odesc);
            }
            if (bound_ver >= 2u) wl_resource_post_event(res, 2u);
        } else {
            if (gs->output_id != 0u) {
                ObjSlot *os = get_obj(oid);
                if (os) os->output_id = gs->output_id;
            }
            int32_t ow = disp->out_w > 0 ? disp->out_w : 1920;
            int32_t oh = disp->out_h > 0 ? disp->out_h : 1080;
            int32_t oref = disp->out_refresh_mhz > 0 ? disp->out_refresh_mhz : 60000;
            wl_resource_post_event(res, 0u, 0, 0, 508, 286, 0, "Artery", "Headless Output", 0);
            wl_resource_post_event(res, 1u, 3u, ow, oh, oref);
            if (bound_ver >= 2u) wl_resource_post_event(res, 3u, 1);
            if (bound_ver >= 4u) {
                wl_resource_post_event(res, 4u, "HEADLESS-1");
                wl_resource_post_event(res, 5u, "Headless Output");
            }
            if (bound_ver >= 2u) wl_resource_post_event(res, 2u);
        }
    } else if (gs->iface_idx == VEIN_IFACE_ext_background_effect_manager_v1) {
        wl_resource_post_event(res, 0u, 1u); // CAPABILITY_BLUR
        return;
    } else if (gs->iface_idx == VEIN_IFACE_wp_color_representation_manager_v1) {
        wl_resource_post_event(res, 0u, 0u); // PREMULTIPLIED_ELECTRICAL
        const uint32_t matrices[3] = { 2u, 4u, 6u }; // BT709, BT601, BT2020
        for (int mi = 0; mi < 3; mi++) {
            wl_resource_post_event(res, 1u, matrices[mi], 1u); // FULL
            wl_resource_post_event(res, 1u, matrices[mi], 2u); // LIMITED
        }
        wl_resource_post_event(res, 2u); // done
        return;
    } else if (gs->iface_idx == VEIN_IFACE_wp_color_manager_v1) {
        // Match Viewport color_management.rs supported intents, features, TFs, and primaries.
        // Only advertise perceptual intent — Blood's set_image_description rejects non-perceptual intents.
        wl_resource_post_event(res, 0u, 0u); // perceptual
        wl_resource_post_event(res, 1u, 1u); // parametric
        wl_resource_post_event(res, 1u, 4u); // set_luminances
        wl_resource_post_event(res, 1u, 7u); // windows_scrgb
        if (bound_ver >= 3u) {
            wl_resource_post_event(res, 1u, 8u); // windows_bt2100 (v3+)
        }
        if (bound_ver >= 2u) {
            const uint32_t tfs[6] = { 14u, 5u, 2u, 3u, 11u, 13u }; // compound_power_2_4, ext_linear, gamma22, gamma28, st2084_pq, hlg
            for (int ti = 0; ti < 6; ti++) wl_resource_post_event(res, 2u, tfs[ti]);
        } else {
            const uint32_t tfs[7] = { 9u, 10u, 5u, 2u, 3u, 11u, 13u }; // srgb, ext_srgb, ext_linear, gamma22, gamma28, st2084_pq, hlg
            for (int ti = 0; ti < 7; ti++) wl_resource_post_event(res, 2u, tfs[ti]);
        }
        const uint32_t prims[4] = { 1u, 6u, 9u, 10u }; // srgb, bt2020, display_p3, adobe_rgb
        for (int pi = 0; pi < 4; pi++) wl_resource_post_event(res, 3u, prims[pi]);
        wl_resource_post_event(res, 4u); // done
        return;
    } else if (gs->iface_idx == VEIN_IFACE_org_kde_kwin_server_decoration_manager) {
        wl_resource_post_event(res, 0u, 2u); // SERVER
        return;
    } else if (gs->iface_idx == VEIN_IFACE_xdg_toplevel_icon_manager_v1) {
        wl_resource_post_event(res, 0u, 32);
        wl_resource_post_event(res, 0u, 64);
        wl_resource_post_event(res, 1u); // done
        return;
    } else if (gs->iface_idx == VEIN_IFACE_ext_foreign_toplevel_list_v1) {
        for (uint32_t si = 0; si < MAX_DISPATCH_TL_SNAPS; si++) {
            if (!disp->snaps[si].in_use) continue;
            struct wl_resource *h = wl_resource_create(
                client, vein_wl_ifaces[VEIN_IFACE_ext_foreign_toplevel_handle_v1].iface, 1, 0);
            if (!h) continue;
            uint64_t h_oid = alloc_obj_slot(gs->disp_idx, cid, VEIN_IFACE_ext_foreign_toplevel_handle_v1, h);
            if (h_oid == 0) {
                wl_resource_destroy(h);
                continue;
            }
            ObjSlot *hos = get_obj(h_oid);
            if (hos) hos->window_id = disp->snaps[si].win_id;
            wl_resource_post_event(res, 0u, h); // toplevel
            char idbuf[64];
            snprintf(idbuf, sizeof(idbuf), "vein-tl-%llu", (unsigned long long)disp->snaps[si].win_id);
            wl_resource_post_event(h, 2u, disp->snaps[si].title);  // title
            wl_resource_post_event(h, 3u, disp->snaps[si].app_id); // app_id
            wl_resource_post_event(h, 4u, idbuf);                  // identifier
            wl_resource_post_event(h, 1u);                         // done
        }
        // Forward bind to Blood with opcode=1 indicating initial snapshots were already emitted in C.
        VeinWlEvent ev = {0};
        ev.kind = VEIN_WL_EV_GLOBAL_BIND;
        ev.iface_idx = gs->iface_idx;
        ev.opcode = 1u;
        ev.version = bound_ver;
        ev.client_id = cid;
        ev.obj_id = oid;
        ev.global_id = (uint32_t)(gs - g_globals) + 1u;
        push_event(&g_disps[gs->disp_idx], &ev, NULL, 0);
        return;
    }

    VeinWlEvent ev = {0};
    ev.kind = VEIN_WL_EV_GLOBAL_BIND;
    ev.iface_idx = gs->iface_idx;
    ev.version = bound_ver;
    ev.client_id = cid;
    ev.obj_id = oid;
    ev.global_id = (uint32_t)(gs - g_globals) + 1u;
    push_event(&g_disps[gs->disp_idx], &ev, NULL, 0);
}

uint64_t vein_wl_display_create(void) {
    for (uint32_t i = 0; i < MAX_DISPLAYS; i++) {
        if (!g_disps[i].in_use) {
            struct wl_display *wl = wl_display_create();
            if (!wl) return 0;
            g_disps[i].in_use = 1;
            if (g_disps[i].gen == 0) g_disps[i].gen = 1;
            g_disps[i].wl = wl;
            g_disps[i].loop = wl_display_get_event_loop(wl);
            g_disps[i].q_head = 0;
            g_disps[i].q_tail = 0;
            g_disps[i].q_count = 0;
            g_disps[i].dmabuf_table_fd = -1;
            g_disps[i].dmabuf_table_size = 0;
            g_disps[i].dmabuf_main_dev = 0;
            g_disps[i].dmabuf_num_formats = 0;
            g_disps[i].dmabuf_linear_count = 0;
            g_disps[i].color_next_id = 3u;
            memset(g_disps[i].color_creators, 0, sizeof(g_disps[i].color_creators));
            memset(g_disps[i].color_descs, 0, sizeof(g_disps[i].color_descs));
            g_disps[i].out_w = 0;
            g_disps[i].out_h = 0;
            g_disps[i].out_refresh_mhz = 0;
            memset(g_disps[i].snaps, 0, sizeof(g_disps[i].snaps));
            g_disps[i].client_created_listener.notify = on_client_created;
            wl_display_add_client_created_listener(wl, &g_disps[i].client_created_listener);
            wl_display_set_global_filter(wl, vein_global_filter, &g_disps[i]);
            return make_handle(g_disps[i].gen, i);
        }
    }
    return 0;
}

void vein_wl_display_destroy(uint64_t disp_id) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return;
    d->destroying = 1;
    uint32_t disp_idx = (uint32_t)(d - g_disps);
    for (uint32_t i = 0; i < MAX_OBJS; i++) {
        if (g_objs[i].in_use && g_objs[i].disp_idx == disp_idx) {
            g_objs[i].suppress_destroy_ev = 1;
        }
    }
    wl_display_destroy_clients(d->wl);
    for (uint32_t i = 0; i < MAX_GLOBALS; i++) {
        if (g_globals[i].in_use && g_globals[i].disp_idx == disp_idx) {
            if (g_globals[i].wl) {
                wl_global_destroy(g_globals[i].wl);
            }
            g_globals[i].wl = NULL;
            g_globals[i].output_id = 0;
            g_globals[i].in_use = 0;
        }
    }
    wl_display_destroy(d->wl);
    for (uint32_t i = 0; i < d->q_count; i++) {
        uint32_t idx = (d->q_head + i) % d->q_cap;
        close_event_fds(&d->queue[idx].ev);
        free(d->queue[idx].payload);
    }
    free(d->queue);
    d->queue = NULL;
    d->q_cap = 0;
    d->q_count = 0;
    if (d->dmabuf_table_fd >= 0) {
        close(d->dmabuf_table_fd);
        d->dmabuf_table_fd = -1;
    }
    d->dmabuf_table_size = 0;
    d->dmabuf_main_dev = 0;
    d->dmabuf_num_formats = 0;
    d->dmabuf_linear_count = 0;
    memset(d->outputs, 0, sizeof(d->outputs));
    d->q_head = 0;
    d->q_tail = 0;
    d->out_w = 0;
    d->out_h = 0;
    d->out_refresh_mhz = 0;
    memset(d->snaps, 0, sizeof(d->snaps));
    d->wl = NULL;
    d->loop = NULL;
    d->destroying = 0;
    d->in_use = 0;
    d->gen++;
}

int32_t vein_wl_display_add_socket(uint64_t disp_id, const char *name) {
    DispSlot *d = get_disp(disp_id);
    if (!d || !name) return -1;
    return wl_display_add_socket(d->wl, name);
}

int32_t vein_wl_display_add_socket_auto(uint64_t disp_id, uint8_t *out_buf, size_t out_cap) {
    DispSlot *d = get_disp(disp_id);
    if (!d || !out_buf || out_cap == 0) return -1;
    const char *s = wl_display_add_socket_auto(d->wl);
    if (!s) return -1;
    size_t len = strlen(s);
    if (len >= out_cap) return -1;
    memcpy(out_buf, s, len + 1);
    return (int32_t)len;
}

int32_t vein_wl_display_get_fd(uint64_t disp_id) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return -1;
    return wl_event_loop_get_fd(d->loop);
}

uint64_t vein_wl_client_create_fd(uint64_t disp_id, int32_t fd, uint32_t cap_mask) {
    DispSlot *d = get_disp(disp_id);
    if (!d || fd < 0) return 0;
    set_cloexec_fd(fd);
    uint32_t disp_idx = (uint32_t)(d - g_disps);
    struct wl_client *wl = wl_client_create(d->wl, fd);
    if (!wl) return 0;
    ClientSlot *cs = find_or_register_client(disp_idx, wl);
    if (!cs) {
        wl_client_destroy(wl);
        return 0;
    }
    cs->cap_mask = cap_mask;
    return make_handle(cs->gen, (uint32_t)(cs - g_clients));
}

void vein_wl_client_set_caps(uint64_t client_id, uint32_t cap_mask) {
    ClientSlot *cs = get_client(client_id);
    if (cs) cs->cap_mask = cap_mask;
}

int32_t vein_wl_client_get_creds(uint64_t client_id, VeinClientCreds *out_creds) {
    ClientSlot *cs = get_client(client_id);
    if (!cs || !out_creds) return -1;
    out_creds->cap_mask = cs->cap_mask;
    out_creds->pid = cs->pid;
    out_creds->uid = cs->uid;
    out_creds->gid = cs->gid;
    return 0;
}

void vein_wl_client_destroy(uint64_t client_id) {
    ClientSlot *cs = get_client(client_id);
    if (cs && cs->wl) wl_client_destroy(cs->wl);
}

uint32_t vein_wl_global_create(uint64_t disp_id, uint32_t iface_idx, uint32_t version, uint32_t required_caps, uint32_t forbidden_caps) {
    DispSlot *d = get_disp(disp_id);
    if (!d || iface_idx >= VEIN_WL_IFACE_COUNT) return 0;
    uint32_t disp_idx = (uint32_t)(d - g_disps);
    uint32_t ver = version;
    if (ver > vein_wl_ifaces[iface_idx].max_version) ver = vein_wl_ifaces[iface_idx].max_version;
    for (uint32_t i = 0; i < MAX_GLOBALS; i++) {
        if (!g_globals[i].in_use) {
            g_globals[i].in_use = 1;
            g_globals[i].disp_idx = disp_idx;
            g_globals[i].iface_idx = iface_idx;
            g_globals[i].version = ver;
            g_globals[i].required_caps = required_caps;
            g_globals[i].forbidden_caps = forbidden_caps;
            g_globals[i].output_id = 0u;
            g_globals[i].wl = wl_global_create(d->wl, vein_wl_ifaces[iface_idx].iface, (int)ver, &g_globals[i], on_global_bind);
            if (!g_globals[i].wl) {
                g_globals[i].in_use = 0;
                return 0;
            }
            return i + 1u;
        }
    }
    return 0;
}

void vein_wl_global_destroy(uint64_t disp_id, uint32_t global_id) {
    DispSlot *d = get_disp(disp_id);
    if (!d || global_id == 0 || global_id > MAX_GLOBALS) return;
    GlobalSlot *gs = &g_globals[global_id - 1u];
    if (gs->in_use && gs->disp_idx == (uint32_t)(d - g_disps)) {
        if (gs->wl) wl_global_destroy(gs->wl);
        gs->wl = NULL;
        gs->output_id = 0u;
        gs->in_use = 0;
    }
}

void vein_wl_set_default_output(uint64_t disp_id, int32_t width, int32_t height, int32_t refresh_mhz) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return;
    d->out_w = width;
    d->out_h = height;
    d->out_refresh_mhz = refresh_mhz;
}

void vein_wl_set_dmabuf_feedback(uint64_t disp_id, int32_t table_fd, uint32_t table_size,
                                 uint64_t main_dev, uint32_t num_formats,
                                 const uint16_t *linear_indices, uint32_t linear_count) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return;
    if (d->dmabuf_table_fd >= 0) {
        close(d->dmabuf_table_fd);
        d->dmabuf_table_fd = -1;
    }
    if (table_fd >= 0 && table_size > 0u && main_dev != 0u && num_formats > 0u) {
        d->dmabuf_table_fd = dup(table_fd);
        d->dmabuf_table_size = table_size;
        d->dmabuf_main_dev = main_dev;
        d->dmabuf_num_formats = num_formats > VEIN_MAX_DMABUF_FORMATS ? VEIN_MAX_DMABUF_FORMATS : num_formats;
        uint32_t lc = linear_count > VEIN_MAX_DMABUF_FORMATS ? VEIN_MAX_DMABUF_FORMATS : linear_count;
        if (linear_indices && lc > 0u) {
            memcpy(d->dmabuf_linear_indices, linear_indices, lc * sizeof(uint16_t));
            d->dmabuf_linear_count = lc;
        } else {
            d->dmabuf_linear_count = 0u;
        }
    } else {
        d->dmabuf_table_size = 0u;
        d->dmabuf_main_dev = 0u;
        d->dmabuf_num_formats = 0u;
        d->dmabuf_linear_count = 0u;
    }
}

uint64_t vein_wl_add_output_global(uint64_t disp_id, uint64_t output_id,
                                   int32_t x, int32_t y, int32_t w, int32_t h,
                                   int32_t refresh_mhz, int32_t phys_w_mm, int32_t phys_h_mm,
                                   const char *name, const char *desc) {
    DispSlot *d = get_disp(disp_id);
    if (!d || output_id == 0u) return 0u;
    uint32_t disp_idx = (uint32_t)(d - g_disps);

    int desc_idx = -1;
    int existed = 0;
    for (uint32_t i = 0; i < MAX_OUTPUT_DESCS; i++) {
        if (d->outputs[i].in_use && d->outputs[i].output_id == output_id) {
            desc_idx = (int)i;
            existed = 1;
            break;
        }
        if (!d->outputs[i].in_use && desc_idx < 0) {
            desc_idx = (int)i;
        }
    }
    if (desc_idx < 0) return 0u;

    VeinOutputDesc *od = &d->outputs[desc_idx];
    od->output_id = output_id;
    od->x = x;
    od->y = y;
    od->w = w;
    od->h = h;
    od->refresh_mhz = refresh_mhz;
    od->phys_w_mm = phys_w_mm;
    od->phys_h_mm = phys_h_mm;
    if (!existed) {
        od->scale = 1;
        od->is_hdr = 0u;
    } else if (od->scale <= 0) {
        od->scale = 1;
    }
    snprintf(od->name, sizeof(od->name), "%s", name ? name : "");
    snprintf(od->desc, sizeof(od->desc), "%s", desc ? desc : (name ? name : ""));
    od->in_use = 1;

    for (uint32_t i = 0; i < MAX_GLOBALS; i++) {
        if (g_globals[i].in_use && g_globals[i].disp_idx == disp_idx
            && g_globals[i].iface_idx == VEIN_IFACE_wl_output
            && g_globals[i].output_id == output_id) {
            return (uint64_t)(i + 1u);
        }
    }

    uint32_t ver = vein_wl_ifaces[VEIN_IFACE_wl_output].max_version;
    for (uint32_t i = 0; i < MAX_GLOBALS; i++) {
        if (!g_globals[i].in_use) {
            g_globals[i].in_use = 1;
            g_globals[i].disp_idx = disp_idx;
            g_globals[i].iface_idx = VEIN_IFACE_wl_output;
            g_globals[i].version = ver;
            g_globals[i].required_caps = 0u;
            g_globals[i].forbidden_caps = 0u;
            g_globals[i].output_id = output_id;
            g_globals[i].wl = wl_global_create(
                d->wl, vein_wl_ifaces[VEIN_IFACE_wl_output].iface, (int)ver, &g_globals[i], on_global_bind);
            if (!g_globals[i].wl) {
                g_globals[i].in_use = 0;
                g_globals[i].output_id = 0u;
                if (!existed) {
                    od->in_use = 0;
                    od->output_id = 0u;
                }
                return 0u;
            }
            return (uint64_t)(i + 1u);
        }
    }
    if (!existed) {
        od->in_use = 0;
        od->output_id = 0u;
    }
    return 0u;
}

void vein_wl_set_output_scale(uint64_t disp_id, uint64_t output_id, int32_t scale) {
    DispSlot *d = get_disp(disp_id);
    if (!d || output_id == 0u) return;
    int32_t clamped = scale > 0 ? scale : 1;
    for (uint32_t i = 0; i < MAX_OUTPUT_DESCS; i++) {
        if (d->outputs[i].in_use && d->outputs[i].output_id == output_id) {
            d->outputs[i].scale = clamped;
            return;
        }
    }
}

void vein_wl_set_output_hdr(uint64_t disp_id, uint64_t output_id, uint32_t enabled) {
    DispSlot *d = get_disp(disp_id);
    if (!d || output_id == 0u) return;
    for (uint32_t i = 0; i < MAX_OUTPUT_DESCS; i++) {
        if (d->outputs[i].in_use && d->outputs[i].output_id == output_id) {
            d->outputs[i].is_hdr = enabled ? 1u : 0u;
            return;
        }
    }
}

void vein_wl_set_surface_output(uint64_t surf_obj_id, uint64_t output_id) {
    ObjSlot *os = get_obj(surf_obj_id);
    if (os) os->output_id = output_id;
}

uint32_t vein_wl_obj_color_id(uint64_t obj_id) {
    if (obj_id == 0u) return 0u;
    ObjSlot *os = get_obj(obj_id);
    if (os && os->color_sync_id != 0u) return os->color_sync_id;
    for (uint32_t i = 0; i < VEIN_COLOR_SYNC_RING; i++) {
        uint32_t idx = (g_color_sync_head - 1u - i) % VEIN_COLOR_SYNC_RING;
        if (g_color_sync_ring[idx].obj_id == obj_id) {
            return g_color_sync_ring[idx].sync_id;
        }
    }
    return 0u;
}

uint64_t vein_wl_obj_output_id(uint64_t obj_id) {
    ObjSlot *os = get_obj(obj_id);
    return os ? os->output_id : 0u;
}

void vein_wl_upsert_toplevel_snap(uint64_t disp_id, uint64_t win_id, const char *app_id, const char *title) {
    DispSlot *d = get_disp(disp_id);
    if (!d || win_id == 0) return;
    int free_idx = -1;
    for (uint32_t i = 0; i < MAX_DISPATCH_TL_SNAPS; i++) {
        if (d->snaps[i].in_use && d->snaps[i].win_id == win_id) {
            snprintf(d->snaps[i].app_id, sizeof(d->snaps[i].app_id), "%s", app_id ? app_id : "");
            snprintf(d->snaps[i].title, sizeof(d->snaps[i].title), "%s", title ? title : "");
            return;
        }
        if (!d->snaps[i].in_use && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx >= 0) {
        d->snaps[free_idx].in_use = 1;
        d->snaps[free_idx].win_id = win_id;
        snprintf(d->snaps[free_idx].app_id, sizeof(d->snaps[free_idx].app_id), "%s", app_id ? app_id : "");
        snprintf(d->snaps[free_idx].title, sizeof(d->snaps[free_idx].title), "%s", title ? title : "");
    }
}

void vein_wl_remove_toplevel_snap(uint64_t disp_id, uint64_t win_id) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return;
    for (uint32_t i = 0; i < MAX_DISPATCH_TL_SNAPS; i++) {
        if (d->snaps[i].in_use && d->snaps[i].win_id == win_id) {
            d->snaps[i].in_use = 0;
            d->snaps[i].win_id = 0;
        }
    }
}

uint64_t vein_wl_obj_window_id(uint64_t obj_id) {
    ObjSlot *os = get_obj(obj_id);
    return os ? os->window_id : 0u;
}

int32_t vein_wl_dispatch_once(uint64_t disp_id, int32_t timeout_ms) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return -1;
    int rc = wl_event_loop_dispatch(d->loop, timeout_ms);
    wl_display_flush_clients(d->wl);
    return rc;
}

void vein_wl_flush_clients(uint64_t disp_id) {
    DispSlot *d = get_disp(disp_id);
    if (d) wl_display_flush_clients(d->wl);
}

uint32_t vein_wl_event_count(uint64_t disp_id) {
    DispSlot *d = get_disp(disp_id);
    return d ? d->q_count : 0u;
}

int32_t vein_wl_pop_event(uint64_t disp_id, VeinWlEvent *out_ev, uint8_t *payload_buf, size_t payload_cap) {
    DispSlot *d = get_disp(disp_id);
    if (!d || !out_ev || d->q_count == 0) return 0;
    uint32_t idx = d->q_head;
    uint32_t plen = d->queue[idx].payload_len;
    if (plen > 0 && (!d->queue[idx].payload || !payload_buf || (size_t)plen > payload_cap)) {
        return -ENOSPC;
    }
    *out_ev = d->queue[idx].ev;
    if (plen > 0) {
        memcpy(payload_buf, d->queue[idx].payload, plen);
    }
    free(d->queue[idx].payload);
    d->queue[idx].payload = NULL;
    d->queue[idx].payload_len = 0;
    d->q_head = (d->q_head + 1u) % d->q_cap;
    d->q_count--;
    return 1;
}

uint64_t vein_wl_resource_create_server(uint64_t client_id, uint32_t iface_idx, uint32_t version) {
    ClientSlot *cs = get_client(client_id);
    if (!cs || !cs->wl || iface_idx >= VEIN_WL_IFACE_COUNT) return 0;
    uint32_t ver = version;
    if (ver > vein_wl_ifaces[iface_idx].max_version) ver = vein_wl_ifaces[iface_idx].max_version;
    struct wl_resource *res = wl_resource_create(cs->wl, vein_wl_ifaces[iface_idx].iface, (int)ver, 0);
    if (!res) return 0;
    return alloc_obj_slot(cs->disp_idx, client_id, iface_idx, res);
}

void vein_wl_resource_destroy(uint64_t obj_id) {
    ObjSlot *os = get_obj(obj_id);
    if (os && os->wl) wl_resource_destroy(os->wl);
}

static bool arg_in_payload(const VeinWlArg *a, const uint8_t *payload, size_t payload_len) {
    if (!payload) return false;
    if ((size_t)a->offset > payload_len) return false;
    if ((size_t)a->len > payload_len - (size_t)a->offset) return false;
    return true;
}

int32_t vein_wl_post_event(uint64_t obj_id, uint32_t opcode, const VeinWlArg *args, uint32_t arg_count,
                           const uint8_t *payload, size_t payload_len) {
    ObjSlot *os = get_obj(obj_id);
    if (!os || !os->wl) return -1;
    if (arg_count > VEIN_MAX_ARGS) return -1;
    if (arg_count > 0 && !args) return -1;
    if (os->iface_idx >= VEIN_WL_IFACE_COUNT) return -1;
    if (opcode >= vein_wl_ifaces[os->iface_idx].event_count) return -1;
    // Inspect the event signature once:
    // 1. Never emit an event whose protocol `since` version exceeds the client's
    //    bound resource version (prevents libwayland-client wl_abort).
    // 2. Track which argument slots are nullable (`?o`, `?s`) so passing a stale
    //    or destroyed object ID for a non-nullable `o` (e.g. wl_pointer.leave /
    //    wl_keyboard.leave after wl_surface.destroy) is skipped cleanly instead of
    //    failing marshalling and disconnecting the client!
    uint8_t arg_nullable[VEIN_MAX_ARGS] = {0};
    if (os->iface_idx < VEIN_WL_IFACE_COUNT) {
        const struct wl_interface *iface = vein_wl_ifaces[os->iface_idx].iface;
        if (iface && opcode < (uint32_t)iface->event_count) {
            const char *sig = iface->events[opcode].signature;
            if (sig) {
                const char *p = sig;
                if (*p >= '0' && *p <= '9') {
                    int min_ver = atoi(p);
                    int res_ver = wl_resource_get_version(os->wl);
                    if (min_ver > 1 && res_ver < min_ver) {
                        return 0;
                    }
                    while (*p >= '0' && *p <= '9') p++;
                }
                uint32_t ai = 0;
                while (*p && ai < VEIN_MAX_ARGS) {
                    uint8_t is_null = 0;
                    if (*p == '?') {
                        is_null = 1;
                        p++;
                        if (!*p) break;
                    }
                    arg_nullable[ai++] = is_null;
                    p++;
                }
            }
        }
    }
    union wl_argument wl_args[VEIN_MAX_ARGS];
    char *str_temps[VEIN_MAX_ARGS] = {0};
    struct wl_array arr_temps[VEIN_MAX_ARGS] = {0};

    for (uint32_t i = 0; i < arg_count; i++) {
        switch (args[i].kind) {
            case VEIN_ARG_INT: wl_args[i].i = args[i].i; break;
            case VEIN_ARG_UINT: wl_args[i].u = args[i].u; break;
            case VEIN_ARG_FIXED: wl_args[i].f = args[i].fixed_raw; break;
            case VEIN_ARG_STR: {
                if (args[i].len == 0 && args[i].u == 1u) {
                    if (!arg_nullable[i]) {
                        wl_args[i].s = "";
                    } else {
                        wl_args[i].s = NULL; // explicit nullable string
                    }
                } else if (arg_in_payload(&args[i], payload, payload_len)) {
                    str_temps[i] = malloc((size_t)args[i].len + 1u);
                    if (!str_temps[i]) {
                        for (uint32_t j = 0; j < i; j++) free(str_temps[j]);
                        return -1;
                    }
                    memcpy(str_temps[i], payload + args[i].offset, args[i].len);
                    str_temps[i][args[i].len] = '\0';
                    wl_args[i].s = str_temps[i];
                } else {
                    wl_args[i].s = "";
                }
                break;
            }
            case VEIN_ARG_OBJ:
            case VEIN_ARG_NEW_ID: {
                ObjSlot *target = get_obj(args[i].obj_id);
                if (target && target->wl && target->client_id == os->client_id) {
                    wl_args[i].o = (struct wl_object *)target->wl;
                } else if (arg_nullable[i]) {
                    wl_args[i].o = NULL;
                } else {
                    for (uint32_t j = 0; j < i; j++) free(str_temps[j]);
                    return 0;
                }
                break;
            }
            case VEIN_ARG_ARRAY: {
                arr_temps[i].size = args[i].len;
                arr_temps[i].alloc = args[i].len;
                arr_temps[i].data = arg_in_payload(&args[i], payload, payload_len)
                    ? (void *)(payload + args[i].offset) : NULL;
                wl_args[i].a = &arr_temps[i];
                break;
            }
            case VEIN_ARG_FD:
                wl_args[i].h = args[i].fd;
                break;
            default:
                wl_args[i].u = 0;
                break;
        }
    }

    wl_resource_post_event_array(os->wl, opcode, wl_args);
    for (uint32_t i = 0; i < arg_count; i++) free(str_temps[i]);
    return 0;
}

void vein_wl_post_error(uint64_t obj_id, uint32_t code, const char *msg) {
    ObjSlot *os = get_obj(obj_id);
    if (os && os->wl) {
        const char *iname = (os->iface_idx < VEIN_WL_IFACE_COUNT && vein_wl_ifaces[os->iface_idx].iface)
            ? vein_wl_ifaces[os->iface_idx].iface->name : "unknown";
        fprintf(stderr, "vein: wl_error iface=%s code=%u msg=%s\n", iname, code, msg ? msg : "protocol error");
        wl_resource_post_error(os->wl, code, "%s", msg ? msg : "protocol error");
    }
}

void vein_wl_post_no_memory(uint64_t client_id) {
    ClientSlot *cs = get_client(client_id);
    if (cs && cs->wl) wl_client_post_no_memory(cs->wl);
}

uint32_t vein_wl_obj_version(uint64_t obj_id) {
    ObjSlot *os = get_obj(obj_id);
    return (os && os->wl) ? (uint32_t)wl_resource_get_version(os->wl) : 0u;
}

uint32_t vein_wl_obj_iface(uint64_t obj_id) {
    ObjSlot *os = get_obj(obj_id);
    return os ? os->iface_idx : 0xFFFFFFFFu;
}

uint64_t vein_wl_obj_client(uint64_t obj_id) {
    ObjSlot *os = get_obj(obj_id);
    return os ? os->client_id : 0u;
}

// SHM support using libwayland-server wl_shm_buffer + SIGBUS guard
// SIGBUS disposition is process-global: serialize guarded sections under a
// mutex with a refcount so concurrent threads never clobber old_sa.
static pthread_mutex_t g_shm_sigbus_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int g_shm_sigbus_users = 0;
static struct sigaction g_shm_sigbus_old_sa;
static _Thread_local sigjmp_buf g_shm_jmp;
static _Thread_local volatile sig_atomic_t g_shm_active = 0;

static void vein_shm_sigbus_handler(int sig, siginfo_t *info, void *ctx) {
    if (g_shm_active) {
        g_shm_active = 0;
        siglongjmp(g_shm_jmp, 1);
    }
    // Fault outside our guarded section: chain to previous disposition.
    if (g_shm_sigbus_old_sa.sa_handler != SIG_DFL &&
        g_shm_sigbus_old_sa.sa_handler != SIG_IGN &&
        g_shm_sigbus_old_sa.sa_handler != NULL) {
        if (g_shm_sigbus_old_sa.sa_flags & SA_SIGINFO) {
            if (g_shm_sigbus_old_sa.sa_sigaction)
                g_shm_sigbus_old_sa.sa_sigaction(sig, info, ctx);
        } else {
            g_shm_sigbus_old_sa.sa_handler(sig);
        }
        return;
    }
    // Default disposition: restore SIG_DFL and re-raise unblocked so a
    // synchronous fault cannot loop forever by returning to the faulting insn.
    struct sigaction dfl = {0};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(SIGBUS, &dfl, NULL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(sig);
    _exit(128 + sig);
}

static int vein_shm_sigbus_guard_enter(void) {
    pthread_mutex_lock(&g_shm_sigbus_mutex);
    if (g_shm_sigbus_users == 0) {
        struct sigaction sa = {0};
        sa.sa_sigaction = vein_shm_sigbus_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGBUS, &sa, &g_shm_sigbus_old_sa) != 0) {
            pthread_mutex_unlock(&g_shm_sigbus_mutex);
            return -1;
        }
    }
    g_shm_sigbus_users++;
    return 0;
}

static void vein_shm_sigbus_guard_leave(void) {
    g_shm_active = 0;
    if (g_shm_sigbus_users > 0) {
        g_shm_sigbus_users--;
        if (g_shm_sigbus_users == 0) {
            sigaction(SIGBUS, &g_shm_sigbus_old_sa, NULL);
        }
    }
    pthread_mutex_unlock(&g_shm_sigbus_mutex);
}

int32_t vein_wl_shm_init(uint64_t disp_id) {
    DispSlot *d = get_disp(disp_id);
    if (!d) return -1;
    return wl_display_init_shm(d->wl);
}

int32_t vein_wl_shm_copy_buffer(uint64_t buffer_obj_id, uint8_t *dst, size_t dst_cap, VeinShmCopyMeta *out_meta) {
    ObjSlot *os = get_obj(buffer_obj_id);
    if (!os || !os->wl || !dst || !out_meta) return -1;
    struct wl_shm_buffer *shm = wl_shm_buffer_get(os->wl);
    if (!shm) return -2; // not an shm buffer

    int32_t w = wl_shm_buffer_get_width(shm);
    int32_t h = wl_shm_buffer_get_height(shm);
    int32_t stride = wl_shm_buffer_get_stride(shm);
    uint32_t fmt = wl_shm_buffer_get_format(shm);
    if (w <= 0 || h <= 0 || stride <= 0) return -3;
    uint64_t total = (uint64_t)stride * (uint64_t)h;
    if (total > dst_cap || total > UINT32_MAX) return -4;

    out_meta->width = (uint32_t)w;
    out_meta->height = (uint32_t)h;
    out_meta->stride = (uint32_t)stride;
    out_meta->format = fmt;
    out_meta->offset = 0;
    out_meta->data_len = (uint32_t)total;

    wl_shm_buffer_begin_access(shm);
    void *data = wl_shm_buffer_get_data(shm);
    if (!data) {
        wl_shm_buffer_end_access(shm);
        return -5;
    }

    if (vein_shm_sigbus_guard_enter() != 0) {
        wl_shm_buffer_end_access(shm);
        return -7;
    }

    int faulted = 0;
    g_shm_active = 1;
    if (sigsetjmp(g_shm_jmp, 1) == 0) {
        memcpy(dst, data, (size_t)total);
    } else {
        faulted = 1;
    }
    vein_shm_sigbus_guard_leave();
    wl_shm_buffer_end_access(shm);
    return faulted ? -6 : 0;
}

int32_t vein_wl_shm_write_buffer(uint64_t buffer_obj_id, const uint8_t *src, size_t src_len,
                                 uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                 int32_t reg_x, int32_t reg_y) {
    ObjSlot *os = get_obj(buffer_obj_id);
    if (!os || !os->wl || !src) return -1;
    struct wl_shm_buffer *shm = wl_shm_buffer_get(os->wl);
    if (!shm) return -2;

    int32_t w = wl_shm_buffer_get_width(shm);
    int32_t h = wl_shm_buffer_get_height(shm);
    int32_t stride = wl_shm_buffer_get_stride(shm);
    uint32_t fmt = wl_shm_buffer_get_format(shm);
    if (w <= 0 || h <= 0 || stride <= 0) return -3;
    if ((uint64_t)w * 4u > (uint64_t)stride) return -3;
    int is_argb = (fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888);
    int is_abgr = (fmt == WL_SHM_FORMAT_ABGR8888 || fmt == WL_SHM_FORMAT_XBGR8888);
    if (!is_argb && !is_abgr) return -4;
    int is_opaque = (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_XBGR8888);

    wl_shm_buffer_begin_access(shm);
    uint8_t *data = (uint8_t *)wl_shm_buffer_get_data(shm);
    if (!data) {
        wl_shm_buffer_end_access(shm);
        return -5;
    }

    if (vein_shm_sigbus_guard_enter() != 0) {
        wl_shm_buffer_end_access(shm);
        return -7;
    }

    int faulted = 0;
    g_shm_active = 1;
    if (sigsetjmp(g_shm_jmp, 1) == 0) {
        for (int32_t row = 0; row < h; row++) {
            uint8_t *dst_row = data + (size_t)row * (size_t)stride;
            int64_t sy = (int64_t)reg_y + (int64_t)row;
            if (sy < 0 || sy >= (int64_t)src_h) {
                memset(dst_row, 0, (size_t)w * 4u);
                continue;
            }
            uint64_t row_off = (uint64_t)sy * (uint64_t)src_stride;
            for (int32_t col = 0; col < w; col++) {
                int64_t sx = (int64_t)reg_x + (int64_t)col;
                uint8_t *dp = dst_row + (size_t)col * 4u;
                if (sx < 0 || sx >= (int64_t)src_w) {
                    dp[0] = 0; dp[1] = 0; dp[2] = 0; dp[3] = 0xffu;
                } else {
                    uint64_t col_off = (uint64_t)sx * 4u;
                    uint64_t src_limit = (uint64_t)src_len;
                    if (row_off <= src_limit && col_off <= src_limit - row_off) {
                        size_t soff = (size_t)(row_off + col_off);
                        if (src_len - soff >= 4u) {
                            if (is_abgr) {
                                dp[0] = src[soff + 2];
                                dp[1] = src[soff + 1];
                                dp[2] = src[soff + 0];
                                dp[3] = is_opaque ? 0xffu : src[soff + 3];
                            } else {
                                dp[0] = src[soff + 0];
                                dp[1] = src[soff + 1];
                                dp[2] = src[soff + 2];
                                dp[3] = is_opaque ? 0xffu : src[soff + 3];
                            }
                            continue;
                        }
                    }
                    dp[0] = 0; dp[1] = 0; dp[2] = 0; dp[3] = 0xffu;
                }
            }
        }
    } else {
        faulted = 1;
    }
    vein_shm_sigbus_guard_leave();
    wl_shm_buffer_end_access(shm);
    return faulted ? -6 : 0;
}

uint32_t vein_wl_shm_buffer_size(uint64_t buffer_obj_id) {
    ObjSlot *os = get_obj(buffer_obj_id);
    if (!os || !os->wl) return 0u;
    struct wl_shm_buffer *sb = wl_shm_buffer_get(os->wl);
    if (!sb) return 0u;
    int32_t w = wl_shm_buffer_get_width(sb);
    int32_t h = wl_shm_buffer_get_height(sb);
    int32_t stride = wl_shm_buffer_get_stride(sb);
    if (w <= 0 || h <= 0 || stride <= 0) return 0u;
    uint64_t total = (uint64_t)h * (uint64_t)stride;
    if (total == 0u || total > 0xFFFFFFFFu) return 0u;
    return (uint32_t)total;
}

int32_t vein_wl_create_memfd_with_bytes(const uint8_t *data, size_t len) {
    if (len > 0u && !data) return -1;
    int fd = -1;
#ifdef MFD_CLOEXEC
    fd = memfd_create("vein-tbl", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        char tmpl[] = "/tmp/vein-tbl-XXXXXX";
        fd = mkstemp(tmpl);
        if (fd < 0) return -1;
        unlink(tmpl);
        set_cloexec_fd(fd);
    }
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    return (int32_t)fd;
}

void vein_wl_close_fd(int32_t fd) {
    if (fd >= 0) close(fd);
}
