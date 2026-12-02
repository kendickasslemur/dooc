#define _GNU_SOURCE
#include "waycomp_damage.h"
#include "waycomp_diag.h"
#include "waycomp_dmabuf.h"
#include "waycomp_drm_virt.h"
#include "waycomp_ipc.h"
#include "waycomp_vk_bridge.h"
#include "waycomp_wl.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(WAYCOMP_HAS_WAYLAND_SERVER)
#include <wayland-server.h>
#include <wayland-server-protocol.h>
#elif defined(__has_include)
#if __has_include(<wayland-server.h>) && __has_include(<wayland-server-protocol.h>)
#define WAYCOMP_HAS_WAYLAND_SERVER 1
#include <wayland-server.h>
#include <wayland-server-protocol.h>
#endif
#endif

#ifdef WAYCOMP_HAS_WAYLAND_SERVER
#ifdef WAYCOMP_HAS_XDG_SHELL
#include "xdg-shell-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_LINUX_DMABUF
#include "linux-dmabuf-unstable-v1-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_EXPLICIT_SYNC
#include "linux-explicit-synchronization-unstable-v1-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_PRESENTATION
#include "presentation-time-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_VIEWPORTER
#include "viewporter-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_FRACTIONAL_SCALE
#include "fractional-scale-v1-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_RELATIVE_POINTER
#include "relative-pointer-unstable-v1-server-protocol.h"
#endif
#ifdef WAYCOMP_HAS_POINTER_CONSTRAINTS
#include "pointer-constraints-unstable-v1-server-protocol.h"
#endif
#endif

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static int install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Interrupt blocking poll/accept on SIGINT/SIGTERM */
    if (sigaction(SIGINT, &sa, NULL) != 0) return -errno;
    if (sigaction(SIGTERM, &sa, NULL) != 0) return -errno;

    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigaction(SIGPIPE, &ign, NULL);
    return 0;
}

static int create_unix_server(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path)) {
        close(fd);
        return -ENAMETOOLONG;
    }
    memcpy(addr.sun_path, path, plen + 1);
    unlink(path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    if (listen(fd, 8) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    return fd;
}

static int connect_android_ipc_socket(void) {
    const char *override_sock = getenv("WAYCOMP_ANDROID_SOCKET");
    const char *name = (override_sock && override_sock[0]) ? override_sock : "termux-waycomp-host";

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    socklen_t addrlen = 0;

    if (name[0] == '/') {
        size_t len = strlen(name);
        if (len >= sizeof(addr.sun_path)) {
            close(fd);
            return -ENAMETOOLONG;
        }
        memcpy(addr.sun_path, name, len + 1);
        addrlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1);
    } else {
        /* Linux/Android abstract AF_UNIX namespace: leading NUL + non-terminated name */
        size_t len = strlen(name);
        if (len + 1 > sizeof(addr.sun_path)) {
            close(fd);
            return -ENAMETOOLONG;
        }
        addr.sun_path[0] = '\0';
        memcpy(addr.sun_path + 1, name, len);
        addrlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len);
    }

    if (connect(fd, (struct sockaddr *)&addr, addrlen) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    return fd;
}

static void handle_ctl_client(int client_fd, waycomp_diag_counters_t *diag) {
    waycomp_ipc_header_t hdr;
    if (waycomp_ipc_recv_msg(client_fd, &hdr, NULL, 0, NULL, 0, NULL) == 0 &&
        hdr.type == WAYCOMP_MSG_STATS_QUERY) {
        char json[2048];
        int len = waycomp_diag_format_json(diag, json, sizeof(json));
        if (len > 0 && (size_t)len < sizeof(json)) {
            waycomp_ipc_header_t rep = {
                .magic = WAYCOMP_IPC_MAGIC,
                .version = WAYCOMP_IPC_VERSION,
                .type = WAYCOMP_MSG_STATS_REPLY,
                .payload_size = (uint32_t)len,
                .fd_count = 0,
                .seq = hdr.seq
            };
            waycomp_ipc_send_msg(client_fd, &rep, json, NULL, 0);
        }
    }
    close(client_fd);
}

#ifdef WAYCOMP_HAS_WAYLAND_SERVER

typedef struct wc_tracked_res {
    struct wl_list link;
    struct wl_resource *res;
} wc_tracked_res_t;

typedef struct wc_dmabuf_buffer {
    struct waycomp_wl_host *host;
    struct wl_resource *res;
    waycomp_dmabuf_params_t params;
} wc_dmabuf_buffer_t;

typedef struct wc_dmabuf_params_obj {
    struct waycomp_wl_host *host;
    waycomp_dmabuf_params_t params;
    bool used;
} wc_dmabuf_params_obj_t;

typedef struct waycomp_wl_host {
    struct wl_display *display;
    struct wl_event_loop *loop;
    struct wl_event_source *android_evt;
    int android_fd;
    waycomp_drm_caps_t caps;
    waycomp_vk_bridge_t *vk_bridge;
    waycomp_wl_surface_t *root_surface;
    waycomp_diag_counters_t *diag;

    uint32_t width_px;
    uint32_t height_px;
    uint32_t physical_w_mm;
    uint32_t physical_h_mm;
    int32_t refresh_mhz;
    uint32_t scale_120;
    uint32_t transform;
    uint32_t input_serial;
    int dummy_keymap_fd;

    struct wl_resource *root_surface_res;
    struct wl_resource *pending_dmabuf_buf_res;
    struct wl_resource *xdg_surf_res;
    struct wl_resource *xdg_toplevel_res;
    struct wl_resource *pending_release_res;

    struct wl_list output_resources;
    struct wl_list pointer_resources;
    struct wl_list keyboard_resources;
    struct wl_list touch_resources;
    struct wl_list rel_pointer_resources;
    struct wl_list frac_scale_resources;
    struct wl_list frame_callbacks;
    struct wl_list presentation_feedbacks;

    char clipboard_utf8[WAYCOMP_MAX_PAYLOAD_BYTES + 1];
    size_t clipboard_len;
} waycomp_wl_host_t;

static void tracked_res_destroy(struct wl_resource *res) {
    wc_tracked_res_t *node = (wc_tracked_res_t *)wl_resource_get_user_data(res);
    if (!node) return;
    wl_list_remove(&node->link);
    free(node);
}

static wc_tracked_res_t *track_resource(struct wl_list *list, struct wl_resource *res) {
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (!node) return NULL;
    node->res = res;
    wl_list_insert(list, &node->link);
    wl_resource_set_implementation(res, NULL, node, tracked_res_destroy);
    return node;
}

static void tracked_res_with_iface_destroy(struct wl_resource *res) {
    wc_tracked_res_t *node = (wc_tracked_res_t *)wl_resource_get_user_data(res);
    if (!node) return;
    wl_list_remove(&node->link);
    free(node);
}

static void free_tracked_list(struct wl_list *list) {
    wc_tracked_res_t *node, *tmp;
    wl_list_for_each_safe(node, tmp, list, link) {
        wl_resource_set_user_data(node->res, NULL);
        wl_list_remove(&node->link);
        free(node);
    }
}

static uint32_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static void flush_frame_callbacks(waycomp_wl_host_t *host, uint32_t ms) {
    wc_tracked_res_t *node, *tmp;
    wl_list_for_each_safe(node, tmp, &host->frame_callbacks, link) {
        struct wl_resource *cb = node->res;
        wl_list_remove(&node->link);
        wl_resource_set_user_data(cb, NULL);
        free(node);
        wl_callback_send_done(cb, ms);
        wl_resource_destroy(cb);
    }
}

static void wc_dmabuf_buffer_destroy(struct wl_resource *res) {
    wc_dmabuf_buffer_t *buf = (wc_dmabuf_buffer_t *)wl_resource_get_user_data(res);
    if (!buf) return;
    if (buf->host && buf->host->pending_dmabuf_buf_res == res) {
        buf->host->pending_dmabuf_buf_res = NULL;
    }
    waycomp_dmabuf_close_planes(&buf->params);
    free(buf);
}

static void wc_wl_buffer_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_buffer_interface k_wc_dmabuf_buffer_iface = {
    .destroy = wc_wl_buffer_destroy_req,
};

static void wc_root_surface_destroy_cb(struct wl_resource *res) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->root_surface_res == res) {
        host->root_surface_res = NULL;
    }
}

static void wc_surf_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_surf_attach(struct wl_client *client, struct wl_resource *res,
                           struct wl_resource *buf_res, int32_t sx, int32_t sy) {
    (void)client; (void)sx; (void)sy;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (!host || !host->root_surface) return;
    host->pending_dmabuf_buf_res = NULL;

    if (!buf_res) {
        waycomp_surface_attach_pending(host->root_surface, false, -1, 0, 0, 0, 0, 0);
        return;
    }
    struct wl_shm_buffer *shm = wl_shm_buffer_get(buf_res);
    if (shm) {
        uint32_t w = (uint32_t)wl_shm_buffer_get_width(shm);
        uint32_t h = (uint32_t)wl_shm_buffer_get_height(shm);
        uint32_t stride = (uint32_t)wl_shm_buffer_get_stride(shm);
        uint32_t fmt = wl_shm_buffer_get_format(shm);
        waycomp_surface_attach_pending(
            host->root_surface, false, -1, w, h, stride,
            fmt == WL_SHM_FORMAT_ARGB8888 ? WAYCOMP_DRM_FORMAT_ARGB8888 : WAYCOMP_DRM_FORMAT_XRGB8888,
            WAYCOMP_DRM_FORMAT_MOD_LINEAR);
        wl_buffer_send_release(buf_res);
        return;
    }

    if (wl_resource_instance_of(buf_res, &wl_buffer_interface, &k_wc_dmabuf_buffer_iface)) {
        wc_dmabuf_buffer_t *db = (wc_dmabuf_buffer_t *)wl_resource_get_user_data(buf_res);
        if (db && db->params.num_planes > 0) {
            host->pending_dmabuf_buf_res = buf_res;
            waycomp_surface_attach_pending(
                host->root_surface, true, -1,
                db->params.width, db->params.height,
                db->params.planes[0].stride,
                db->params.drm_fourcc,
                db->params.planes[0].modifier);
        }
    }
}

static void wc_surf_damage(struct wl_client *client, struct wl_resource *res,
                           int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->root_surface) {
        pthread_mutex_lock(&host->root_surface->lock);
        waycomp_damage_add(&host->root_surface->pending.damage, x, y, w, h);
        pthread_mutex_unlock(&host->root_surface->lock);
    }
}

static void wc_surf_frame(struct wl_client *client, struct wl_resource *res, uint32_t cb_id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, cb_id);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!host || host->android_fd < 0) {
        /* If Android host isn't attached yet, avoid deadlocking client render loop */
        wl_callback_send_done(cb, monotonic_ms());
        wl_resource_destroy(cb);
        return;
    }
    if (!track_resource(&host->frame_callbacks, cb)) {
        wl_callback_send_done(cb, monotonic_ms());
        wl_resource_destroy(cb);
    }
}

static void wc_surf_noop_region(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *region) {
    (void)client; (void)res; (void)region;
}

static void wc_surf_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (!host || !host->root_surface) return;

    struct wl_resource *dmabuf_res = host->pending_dmabuf_buf_res;
    host->pending_dmabuf_buf_res = NULL;

    int acquire_fence_fd = -1;
    pthread_mutex_lock(&host->root_surface->lock);
    acquire_fence_fd = host->root_surface->pending.acquire_fence_fd;
    host->root_surface->pending.acquire_fence_fd = -1;
    pthread_mutex_unlock(&host->root_surface->lock);

    waycomp_surface_commit(host->root_surface);

    if (dmabuf_res && host->vk_bridge) {
        wc_dmabuf_buffer_t *db = (wc_dmabuf_buffer_t *)wl_resource_get_user_data(dmabuf_res);
        if (db) {
            (void)waycomp_vk_bridge_submit_dmabuf(
                host->vk_bridge, &db->params, acquire_fence_fd, &host->root_surface->current.damage);
            acquire_fence_fd = -1;
        }
        wl_buffer_send_release(dmabuf_res);
    } else {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        waycomp_diag_record_frame(host->diag, 0, 0, 16667, 4100, 0);
    }
}

static void wc_surf_set_transform(struct wl_client *client, struct wl_resource *res, int32_t tr) {
    (void)client; (void)res; (void)tr;
}

static void wc_surf_set_scale(struct wl_client *client, struct wl_resource *res, int32_t scale) {
    (void)client; (void)res; (void)scale;
}

static const struct wl_surface_interface k_wc_surface_iface = {
    .destroy = wc_surf_destroy,
    .attach = wc_surf_attach,
    .damage = wc_surf_damage,
    .frame = wc_surf_frame,
    .set_opaque_region = wc_surf_noop_region,
    .set_input_region = wc_surf_noop_region,
    .commit = wc_surf_commit,
    .set_buffer_transform = wc_surf_set_transform,
    .set_buffer_scale = wc_surf_set_scale,
    .damage_buffer = wc_surf_damage,
};

static void wc_region_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_region_rect(struct wl_client *client, struct wl_resource *res,
                           int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)res; (void)x; (void)y; (void)w; (void)h;
}

static const struct wl_region_interface k_wc_region_iface = {
    .destroy = wc_region_destroy,
    .add = wc_region_rect,
    .subtract = wc_region_rect,
};

static void wc_comp_create_surface(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    uint32_t ver = wl_resource_get_version(res);
    struct wl_resource *sres = wl_resource_create(client, &wl_surface_interface, ver, id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    if (host) host->root_surface_res = sres;
    wl_resource_set_implementation(sres, &k_wc_surface_iface, host, wc_root_surface_destroy_cb);
}

static void wc_comp_create_region(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    uint32_t ver = wl_resource_get_version(res);
    struct wl_resource *rres = wl_resource_create(client, &wl_region_interface, ver, id);
    if (!rres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(rres, &k_wc_region_iface, NULL, NULL);
}

static const struct wl_compositor_interface k_wc_compositor_iface = {
    .create_surface = wc_comp_create_surface,
    .create_region = wc_comp_create_region,
};

static void bind_compositor(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    uint32_t bound_ver = ver < 4 ? ver : 4;
    struct wl_resource *res = wl_resource_create(client, &wl_compositor_interface, bound_ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_compositor_iface, data, NULL);
}

static void send_output_state(struct wl_resource *res, const waycomp_wl_host_t *host) {
    uint32_t ver = wl_resource_get_version(res);
    wl_output_send_geometry(
        res, 0, 0,
        (int32_t)(host->physical_w_mm > 0 ? host->physical_w_mm : 68),
        (int32_t)(host->physical_h_mm > 0 ? host->physical_h_mm : 148),
        WL_OUTPUT_SUBPIXEL_UNKNOWN,
        "Termux", "Waycomp-Android",
        (int32_t)host->transform);
    wl_output_send_mode(
        res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        (int32_t)host->width_px, (int32_t)host->height_px, host->refresh_mhz);
    if (ver >= 2) {
        int32_t int_scale = (int32_t)((host->scale_120 + 60) / 120);
        if (int_scale < 1) int_scale = 1;
        wl_output_send_scale(res, int_scale);
        wl_output_send_done(res);
    }
}

static void bind_output(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)data;
    uint32_t bound_ver = ver < 3 ? ver : 3;
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, bound_ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (node) {
        node->res = res;
        wl_list_insert(&host->output_resources, &node->link);
        wl_resource_set_implementation(res, NULL, node, tracked_res_with_iface_destroy);
    }
    send_output_state(res, host);
}

static void wc_ptr_set_cursor(struct wl_client *client, struct wl_resource *res,
                              uint32_t serial, struct wl_resource *surface,
                              int32_t hx, int32_t hy) {
    (void)client; (void)res; (void)serial; (void)surface; (void)hx; (void)hy;
}

static void wc_ptr_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_pointer_interface k_wc_pointer_iface = {
    .set_cursor = wc_ptr_set_cursor,
    .release = wc_ptr_release,
};

static void wc_kbd_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_keyboard_interface k_wc_keyboard_iface = {
    .release = wc_kbd_release,
};

static void wc_touch_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_touch_interface k_wc_touch_iface = {
    .release = wc_touch_release,
};

static void wc_seat_get_ptr(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *pres = wl_resource_create(
        client, &wl_pointer_interface, wl_resource_get_version(res), id);
    if (!pres) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (node && host) {
        node->res = pres;
        wl_list_insert(&host->pointer_resources, &node->link);
        wl_resource_set_implementation(pres, &k_wc_pointer_iface, node, tracked_res_with_iface_destroy);
        if (host->root_surface_res) {
            wl_pointer_send_enter(pres, ++host->input_serial, host->root_surface_res, 0, 0);
            if (wl_resource_get_version(pres) >= 5) {
                wl_pointer_send_frame(pres);
            }
        }
    } else {
        free(node);
        wl_resource_set_implementation(pres, &k_wc_pointer_iface, NULL, NULL);
    }
}

static void wc_seat_get_kbd(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *kres = wl_resource_create(
        client, &wl_keyboard_interface, wl_resource_get_version(res), id);
    if (!kres) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (node && host) {
        node->res = kres;
        wl_list_insert(&host->keyboard_resources, &node->link);
        wl_resource_set_implementation(kres, &k_wc_keyboard_iface, node, tracked_res_with_iface_destroy);
        if (host->dummy_keymap_fd >= 0) {
            wl_keyboard_send_keymap(
                kres, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, host->dummy_keymap_fd, 0);
        }
        if (wl_resource_get_version(kres) >= 4) {
            wl_keyboard_send_repeat_info(kres, 25, 400);
        }
        if (host->root_surface_res) {
            struct wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(kres, ++host->input_serial, host->root_surface_res, &keys);
            wl_array_release(&keys);
        }
    } else {
        free(node);
        wl_resource_set_implementation(kres, &k_wc_keyboard_iface, NULL, NULL);
    }
}

static void wc_seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *tres = wl_resource_create(
        client, &wl_touch_interface, wl_resource_get_version(res), id);
    if (!tres) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (node && host) {
        node->res = tres;
        wl_list_insert(&host->touch_resources, &node->link);
        wl_resource_set_implementation(tres, &k_wc_touch_iface, node, tracked_res_with_iface_destroy);
    } else {
        free(node);
        wl_resource_set_implementation(tres, &k_wc_touch_iface, NULL, NULL);
    }
}

static void wc_seat_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_seat_interface k_wc_seat_iface = {
    .get_pointer = wc_seat_get_ptr,
    .get_keyboard = wc_seat_get_kbd,
    .get_touch = wc_seat_get_touch,
    .release = wc_seat_release,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    uint32_t bound_ver = ver < 5 ? ver : 5;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, bound_ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_seat_iface, data, NULL);
    wl_seat_send_capabilities(
        res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_TOUCH);
    if (bound_ver >= 2) {
        wl_seat_send_name(res, "seat0");
    }
}

#ifdef WAYCOMP_HAS_XDG_SHELL
static void wc_xdg_send_configure(waycomp_wl_host_t *host) {
    if (!host || !host->xdg_surf_res || !host->xdg_toplevel_res || !host->root_surface) return;
    struct wl_array states;
    wl_array_init(&states);
    uint32_t *st1 = (uint32_t *)wl_array_add(&states, sizeof(uint32_t));
    if (st1) *st1 = XDG_TOPLEVEL_STATE_FULLSCREEN;
    uint32_t *st2 = (uint32_t *)wl_array_add(&states, sizeof(uint32_t));
    if (st2) *st2 = XDG_TOPLEVEL_STATE_ACTIVATED;

    pthread_mutex_lock(&host->root_surface->lock);
    uint32_t serial = ++host->root_surface->last_configure_serial;
    pthread_mutex_unlock(&host->root_surface->lock);

    xdg_toplevel_send_configure(
        host->xdg_toplevel_res, (int32_t)host->width_px, (int32_t)host->height_px, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(host->xdg_surf_res, serial);
}

static void wc_xdg_toplevel_destroy_cb(struct wl_resource *res) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->xdg_toplevel_res == res) host->xdg_toplevel_res = NULL;
}

static void wc_xdg_surf_destroy_cb(struct wl_resource *res) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->xdg_surf_res == res) host->xdg_surf_res = NULL;
}

static void wc_xdg_noop_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_xdg_tl_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) {
    (void)c; (void)r; (void)p;
}
static void wc_xdg_tl_set_str(struct wl_client *c, struct wl_resource *r, const char *s) {
    (void)c; (void)r; (void)s;
}
static void wc_xdg_tl_show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                                uint32_t ser, int32_t x, int32_t y) {
    (void)c; (void)r; (void)s; (void)ser; (void)x; (void)y;
}
static void wc_xdg_tl_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) {
    (void)c; (void)r; (void)s; (void)ser;
}
static void wc_xdg_tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                             uint32_t ser, uint32_t edges) {
    (void)c; (void)r; (void)s; (void)ser; (void)edges;
}
static void wc_xdg_tl_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c; (void)r; (void)w; (void)h;
}
static void wc_xdg_tl_noop(struct wl_client *c, struct wl_resource *r) {
    (void)c; (void)r;
}
static void wc_xdg_tl_set_fs(struct wl_client *c, struct wl_resource *r, struct wl_resource *out) {
    (void)c; (void)r; (void)out;
}

static const struct xdg_toplevel_interface k_wc_xdg_toplevel_iface = {
    .destroy = wc_xdg_noop_destroy,
    .set_parent = wc_xdg_tl_set_parent,
    .set_title = wc_xdg_tl_set_str,
    .set_app_id = wc_xdg_tl_set_str,
    .show_window_menu = wc_xdg_tl_show_menu,
    .move = wc_xdg_tl_move,
    .resize = wc_xdg_tl_resize,
    .set_max_size = wc_xdg_tl_size,
    .set_min_size = wc_xdg_tl_size,
    .set_maximized = wc_xdg_tl_noop,
    .unset_maximized = wc_xdg_tl_noop,
    .set_fullscreen = wc_xdg_tl_set_fs,
    .unset_fullscreen = wc_xdg_tl_noop,
    .set_minimized = wc_xdg_tl_noop,
};

static void wc_xdg_surf_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *tl = wl_resource_create(
        client, &xdg_toplevel_interface, wl_resource_get_version(res), id);
    if (!tl) {
        wl_client_post_no_memory(client);
        return;
    }
    if (host) host->xdg_toplevel_res = tl;
    wl_resource_set_implementation(tl, &k_wc_xdg_toplevel_iface, host, wc_xdg_toplevel_destroy_cb);
    wc_xdg_send_configure(host);
}

static void wc_xdg_surf_get_popup(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, struct wl_resource *parent, struct wl_resource *pos) {
    (void)res; (void)parent; (void)pos;
    wl_resource_post_error(res, XDG_WM_BASE_ERROR_ROLE, "popups not supported on host root");
    (void)client; (void)id;
}

static void wc_xdg_surf_set_geom(struct wl_client *client, struct wl_resource *res,
                                 int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)res; (void)x; (void)y; (void)w; (void)h;
}

static void wc_xdg_surf_ack_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->root_surface) {
        (void)waycomp_surface_ack_configure(host->root_surface, serial);
    }
}

static const struct xdg_surface_interface k_wc_xdg_surface_iface = {
    .destroy = wc_xdg_noop_destroy,
    .get_toplevel = wc_xdg_surf_get_toplevel,
    .get_popup = wc_xdg_surf_get_popup,
    .set_window_geometry = wc_xdg_surf_set_geom,
    .ack_configure = wc_xdg_surf_ack_configure,
};

static void wc_xdg_pos_set_two(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b) {
    (void)c; (void)r; (void)a; (void)b;
}
static void wc_xdg_pos_set_rect(struct wl_client *c, struct wl_resource *r,
                                int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void wc_xdg_pos_set_u32(struct wl_client *c, struct wl_resource *r, uint32_t v) {
    (void)c; (void)r; (void)v;
}

static const struct xdg_positioner_interface k_wc_xdg_pos_iface = {
    .destroy = wc_xdg_noop_destroy,
    .set_size = wc_xdg_pos_set_two,
    .set_anchor_rect = wc_xdg_pos_set_rect,
    .set_anchor = wc_xdg_pos_set_u32,
    .set_gravity = wc_xdg_pos_set_u32,
    .set_constraint_adjustment = wc_xdg_pos_set_u32,
    .set_offset = wc_xdg_pos_set_two,
    .set_reactive = wc_xdg_tl_noop,
    .set_parent_size = wc_xdg_pos_set_two,
    .set_parent_configure = wc_xdg_pos_set_u32,
};

static void wc_xdg_wm_create_pos(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *pres = wl_resource_create(
        client, &xdg_positioner_interface, wl_resource_get_version(res), id);
    if (!pres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(pres, &k_wc_xdg_pos_iface, NULL, NULL);
}

static void wc_xdg_wm_get_surf(struct wl_client *client, struct wl_resource *res,
                               uint32_t id, struct wl_resource *surface) {
    (void)surface;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *xres = wl_resource_create(
        client, &xdg_surface_interface, wl_resource_get_version(res), id);
    if (!xres) {
        wl_client_post_no_memory(client);
        return;
    }
    if (host) host->xdg_surf_res = xres;
    wl_resource_set_implementation(xres, &k_wc_xdg_surface_iface, host, wc_xdg_surf_destroy_cb);
}

static void wc_xdg_wm_pong(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client; (void)res; (void)serial;
}

static const struct xdg_wm_base_interface k_wc_xdg_wm_base_iface = {
    .destroy = wc_xdg_noop_destroy,
    .create_positioner = wc_xdg_wm_create_pos,
    .get_xdg_surface = wc_xdg_wm_get_surf,
    .pong = wc_xdg_wm_pong,
};

static void bind_xdg_wm_base(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    uint32_t bound_ver = ver < 3 ? ver : 3;
    struct wl_resource *res = wl_resource_create(client, &xdg_wm_base_interface, bound_ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_xdg_wm_base_iface, data, NULL);
}
#endif /* WAYCOMP_HAS_XDG_SHELL */

#ifdef WAYCOMP_HAS_LINUX_DMABUF
static void wc_dmabuf_params_destroy_cb(struct wl_resource *res) {
    wc_dmabuf_params_obj_t *obj = (wc_dmabuf_params_obj_t *)wl_resource_get_user_data(res);
    if (!obj) return;
    waycomp_dmabuf_close_planes(&obj->params);
    free(obj);
}

static void wc_dmabuf_params_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_dmabuf_params_add(struct wl_client *client, struct wl_resource *res,
                                 int32_t fd, uint32_t plane_idx, uint32_t offset,
                                 uint32_t stride, uint32_t mod_hi, uint32_t mod_lo) {
    (void)client;
    wc_dmabuf_params_obj_t *obj = (wc_dmabuf_params_obj_t *)wl_resource_get_user_data(res);
    if (!obj || obj->used || plane_idx >= WAYCOMP_DMABUF_MAX_PLANES) {
        if (fd >= 0) close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX, "invalid plane index");
        return;
    }
    if (obj->params.planes[plane_idx].fd >= 0) {
        if (fd >= 0) close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "plane already set");
        return;
    }
    obj->params.planes[plane_idx].fd = fd;
    obj->params.planes[plane_idx].offset = offset;
    obj->params.planes[plane_idx].stride = stride;
    obj->params.planes[plane_idx].modifier = ((uint64_t)mod_hi << 32) | (uint64_t)mod_lo;
    if (plane_idx + 1 > obj->params.num_planes) {
        obj->params.num_planes = plane_idx + 1;
    }
}

static struct wl_resource *create_dmabuf_wl_buffer(struct wl_client *client,
                                                   struct wl_resource *params_res,
                                                   uint32_t buffer_id,
                                                   int32_t width,
                                                   int32_t height,
                                                   uint32_t format,
                                                   uint32_t flags,
                                                   bool immediate) {
    wc_dmabuf_params_obj_t *obj = (wc_dmabuf_params_obj_t *)wl_resource_get_user_data(params_res);
    if (!obj || obj->used || !obj->host) {
        wl_resource_post_error(params_res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params reused");
        return NULL;
    }
    obj->used = true;
    if (width <= 0 || height <= 0) {
        if (immediate) {
            wl_resource_post_error(params_res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS, "invalid dims");
        } else {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        }
        return NULL;
    }

    obj->params.width = (uint32_t)width;
    obj->params.height = (uint32_t)height;
    obj->params.drm_fourcc = format;
    obj->params.flags = flags;

    if (waycomp_dmabuf_validate_params(&obj->host->caps, &obj->params) != 0) {
        waycomp_dmabuf_close_planes(&obj->params);
        if (immediate) {
            wl_resource_post_error(params_res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT, "unsupported dmabuf");
        } else {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        }
        return NULL;
    }

    wc_dmabuf_buffer_t *buf = calloc(1, sizeof(*buf));
    if (!buf) {
        wl_client_post_no_memory(client);
        return NULL;
    }
    buf->host = obj->host;
    buf->params = obj->params;
    for (uint32_t i = 0; i < WAYCOMP_DMABUF_MAX_PLANES; i++) {
        obj->params.planes[i].fd = -1;
    }

    struct wl_resource *bres = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
    if (!bres) {
        waycomp_dmabuf_close_planes(&buf->params);
        free(buf);
        wl_client_post_no_memory(client);
        return NULL;
    }
    buf->res = bres;
    wl_resource_set_implementation(bres, &k_wc_dmabuf_buffer_iface, buf, wc_dmabuf_buffer_destroy);
    return bres;
}

static void wc_dmabuf_params_create(struct wl_client *client, struct wl_resource *res,
                                    int32_t width, int32_t height, uint32_t format, uint32_t flags) {
    struct wl_resource *bres = create_dmabuf_wl_buffer(client, res, 0, width, height, format, flags, false);
    if (bres) {
        zwp_linux_buffer_params_v1_send_created(res, bres);
    }
}

static void wc_dmabuf_params_create_immed(struct wl_client *client, struct wl_resource *res,
                                          uint32_t buffer_id, int32_t width, int32_t height,
                                          uint32_t format, uint32_t flags) {
    (void)create_dmabuf_wl_buffer(client, res, buffer_id, width, height, format, flags, true);
}

static const struct zwp_linux_buffer_params_v1_interface k_wc_dmabuf_params_iface = {
    .destroy = wc_dmabuf_params_destroy,
    .add = wc_dmabuf_params_add,
    .create = wc_dmabuf_params_create,
    .create_immed = wc_dmabuf_params_create_immed,
};

static void wc_dmabuf_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_dmabuf_create_params(struct wl_client *client, struct wl_resource *res, uint32_t params_id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *pres = wl_resource_create(
        client, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(res), params_id);
    if (!pres) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_dmabuf_params_obj_t *obj = calloc(1, sizeof(*obj));
    if (!obj) {
        wl_resource_destroy(pres);
        wl_client_post_no_memory(client);
        return;
    }
    obj->host = host;
    for (uint32_t i = 0; i < WAYCOMP_DMABUF_MAX_PLANES; i++) {
        obj->params.planes[i].fd = -1;
    }
    wl_resource_set_implementation(pres, &k_wc_dmabuf_params_iface, obj, wc_dmabuf_params_destroy_cb);
}

static const struct zwp_linux_dmabuf_v1_interface k_wc_linux_dmabuf_iface = {
    .destroy = wc_dmabuf_destroy,
    .create_params = wc_dmabuf_create_params,
};

static void bind_linux_dmabuf(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)data;
    uint32_t bound_ver = ver < 3 ? ver : 3;
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, bound_ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_linux_dmabuf_iface, host, NULL);
    for (size_t i = 0; i < host->caps.format_count; i++) {
        uint32_t f = host->caps.formats[i].drm_fourcc;
        uint64_t m = host->caps.formats[i].modifier;
        zwp_linux_dmabuf_v1_send_format(res, f);
        if (bound_ver >= 3) {
            zwp_linux_dmabuf_v1_send_modifier(
                res, f, (uint32_t)(m >> 32), (uint32_t)(m & 0xFFFFFFFFu));
        }
    }
}
#endif /* WAYCOMP_HAS_LINUX_DMABUF */

#ifdef WAYCOMP_HAS_EXPLICIT_SYNC
static void wc_sync_surf_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_sync_surf_set_acquire_fence(struct wl_client *client, struct wl_resource *res, int32_t fd) {
    (void)client;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->root_surface) {
        waycomp_surface_set_acquire_fence(host->root_surface, fd);
    } else if (fd >= 0) {
        close(fd);
    }
}

static void wc_sync_release_destroy_cb(struct wl_resource *res) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (host && host->pending_release_res == res) host->pending_release_res = NULL;
}

static void wc_sync_surf_get_release(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *rres = wl_resource_create(client, &zwp_linux_buffer_release_v1_interface, 1, id);
    if (!rres) {
        wl_client_post_no_memory(client);
        return;
    }
    if (host && host->pending_release_res) {
        zwp_linux_buffer_release_v1_send_immediate_release(host->pending_release_res);
        wl_resource_destroy(host->pending_release_res);
        host->pending_release_res = NULL;
    }
    if (host) {
        host->pending_release_res = rres;
        wl_resource_set_implementation(rres, NULL, host, wc_sync_release_destroy_cb);
    }
}

static const struct zwp_linux_surface_synchronization_v1_interface k_wc_surface_sync_iface = {
    .destroy = wc_sync_surf_destroy,
    .set_acquire_fence = wc_sync_surf_set_acquire_fence,
    .get_release = wc_sync_surf_get_release,
};

static void wc_explicit_sync_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_explicit_sync_get_sync(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id, struct wl_resource *surface) {
    (void)surface;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *sres = wl_resource_create(
        client, &zwp_linux_surface_synchronization_v1_interface, wl_resource_get_version(res), id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(sres, &k_wc_surface_sync_iface, host, NULL);
}

static const struct zwp_linux_explicit_synchronization_v1_interface k_wc_explicit_sync_iface = {
    .destroy = wc_explicit_sync_destroy,
    .get_synchronization = wc_explicit_sync_get_sync,
};

static void bind_explicit_sync(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    struct wl_resource *res = wl_resource_create(
        client, &zwp_linux_explicit_synchronization_v1_interface, ver < 2 ? ver : 2, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_explicit_sync_iface, data, NULL);
}
#endif /* WAYCOMP_HAS_EXPLICIT_SYNC */

#ifdef WAYCOMP_HAS_PRESENTATION
static void wc_pres_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_pres_feedback(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *surface, uint32_t callback) {
    (void)surface;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *fres = wl_resource_create(client, &wp_presentation_feedback_interface, 1, callback);
    if (!fres) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!host || !track_resource(&host->presentation_feedbacks, fres)) {
        wl_resource_destroy(fres);
    }
}

static const struct wp_presentation_interface k_wc_presentation_iface = {
    .destroy = wc_pres_destroy,
    .feedback = wc_pres_feedback,
};

static void bind_presentation(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &wp_presentation_interface, 1, id);
    (void)ver;
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_presentation_iface, data, NULL);
    wp_presentation_send_clock_id(res, CLOCK_MONOTONIC);
}
#endif /* WAYCOMP_HAS_PRESENTATION */

#ifdef WAYCOMP_HAS_VIEWPORTER
static void wc_vp_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static void wc_vp_set_source(struct wl_client *c, struct wl_resource *r,
                             wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void wc_vp_set_dest(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c; (void)r; (void)w; (void)h;
}
static const struct wp_viewport_interface k_wc_viewport_iface = {
    .destroy = wc_vp_destroy,
    .set_source = wc_vp_set_source,
    .set_destination = wc_vp_set_dest,
};
static void wc_vpm_get(struct wl_client *client, struct wl_resource *res,
                       uint32_t id, struct wl_resource *surface) {
    (void)surface;
    struct wl_resource *vres = wl_resource_create(
        client, &wp_viewport_interface, wl_resource_get_version(res), id);
    if (!vres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(vres, &k_wc_viewport_iface, NULL, NULL);
}
static const struct wp_viewporter_interface k_wc_viewporter_iface = {
    .destroy = wc_vp_destroy,
    .get_viewport = wc_vpm_get,
};
static void bind_viewporter(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    (void)ver;
    struct wl_resource *res = wl_resource_create(client, &wp_viewporter_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_viewporter_iface, data, NULL);
}
#endif /* WAYCOMP_HAS_VIEWPORTER */

#ifdef WAYCOMP_HAS_FRACTIONAL_SCALE
static void wc_fs_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static const struct wp_fractional_scale_v1_interface k_wc_frac_scale_iface = {
    .destroy = wc_fs_destroy,
};
static void wc_fsm_get(struct wl_client *client, struct wl_resource *res,
                       uint32_t id, struct wl_resource *surface) {
    (void)surface;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *fres = wl_resource_create(client, &wp_fractional_scale_v1_interface, 1, id);
    if (!fres) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (node && host) {
        node->res = fres;
        wl_list_insert(&host->frac_scale_resources, &node->link);
        wl_resource_set_implementation(fres, &k_wc_frac_scale_iface, node, tracked_res_with_iface_destroy);
        wp_fractional_scale_v1_send_preferred_scale(fres, host->scale_120);
    } else {
        free(node);
        wl_resource_set_implementation(fres, &k_wc_frac_scale_iface, NULL, NULL);
    }
}
static const struct wp_fractional_scale_manager_v1_interface k_wc_frac_mgr_iface = {
    .destroy = wc_fs_destroy,
    .get_fractional_scale = wc_fsm_get,
};
static void bind_fractional_scale(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    (void)ver;
    struct wl_resource *res = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_frac_mgr_iface, data, NULL);
}
#endif /* WAYCOMP_HAS_FRACTIONAL_SCALE */

#ifdef WAYCOMP_HAS_RELATIVE_POINTER
static void wc_rp_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static const struct zwp_relative_pointer_v1_interface k_wc_rel_ptr_iface = {
    .destroy = wc_rp_destroy,
};
static void wc_rpm_get(struct wl_client *client, struct wl_resource *res,
                       uint32_t id, struct wl_resource *pointer) {
    (void)pointer;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    struct wl_resource *rres = wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
    if (!rres) {
        wl_client_post_no_memory(client);
        return;
    }
    wc_tracked_res_t *node = calloc(1, sizeof(*node));
    if (node && host) {
        node->res = rres;
        wl_list_insert(&host->rel_pointer_resources, &node->link);
        wl_resource_set_implementation(rres, &k_wc_rel_ptr_iface, node, tracked_res_with_iface_destroy);
    } else {
        free(node);
        wl_resource_set_implementation(rres, &k_wc_rel_ptr_iface, NULL, NULL);
    }
}
static const struct zwp_relative_pointer_manager_v1_interface k_wc_rel_ptr_mgr_iface = {
    .destroy = wc_rp_destroy,
    .get_relative_pointer = wc_rpm_get,
};
static void bind_relative_pointer(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    (void)ver;
    struct wl_resource *res = wl_resource_create(client, &zwp_relative_pointer_manager_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_rel_ptr_mgr_iface, data, NULL);
}
#endif /* WAYCOMP_HAS_RELATIVE_POINTER */

#ifdef WAYCOMP_HAS_POINTER_CONSTRAINTS
static void wc_pc_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static void wc_pc_set_hint(struct wl_client *c, struct wl_resource *r, wl_fixed_t x, wl_fixed_t y) {
    (void)c; (void)r; (void)x; (void)y;
}
static void wc_pc_set_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
    (void)c; (void)r; (void)reg;
}
static const struct zwp_locked_pointer_v1_interface k_wc_locked_ptr_iface = {
    .destroy = wc_pc_destroy,
    .set_cursor_position_hint = wc_pc_set_hint,
    .set_region = wc_pc_set_region,
};
static const struct zwp_confined_pointer_v1_interface k_wc_confined_ptr_iface = {
    .destroy = wc_pc_destroy,
    .set_region = wc_pc_set_region,
};
static void wc_pc_lock(struct wl_client *client, struct wl_resource *res, uint32_t id,
                       struct wl_resource *surface, struct wl_resource *pointer,
                       struct wl_resource *region, uint32_t lifetime) {
    (void)surface; (void)pointer; (void)region; (void)lifetime;
    struct wl_resource *lres = wl_resource_create(client, &zwp_locked_pointer_v1_interface, 1, id);
    if (!lres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(lres, &k_wc_locked_ptr_iface, NULL, NULL);
    zwp_locked_pointer_v1_send_locked(lres);
}
static void wc_pc_confine(struct wl_client *client, struct wl_resource *res, uint32_t id,
                          struct wl_resource *surface, struct wl_resource *pointer,
                          struct wl_resource *region, uint32_t lifetime) {
    (void)surface; (void)pointer; (void)region; (void)lifetime;
    struct wl_resource *cres = wl_resource_create(client, &zwp_confined_pointer_v1_interface, 1, id);
    if (!cres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cres, &k_wc_confined_ptr_iface, NULL, NULL);
    zwp_confined_pointer_v1_send_confined(cres);
}
static const struct zwp_pointer_constraints_v1_interface k_wc_ptr_constraints_iface = {
    .destroy = wc_pc_destroy,
    .lock_pointer = wc_pc_lock,
    .confine_pointer = wc_pc_confine,
};
static void bind_pointer_constraints(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    (void)ver;
    struct wl_resource *res = wl_resource_create(client, &zwp_pointer_constraints_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &k_wc_ptr_constraints_iface, data, NULL);
}
#endif /* WAYCOMP_HAS_POINTER_CONSTRAINTS */

static void dispatch_android_message(waycomp_wl_host_t *host,
                                     const waycomp_ipc_header_t *hdr,
                                     const uint8_t *payload,
                                     const int *fds,
                                     size_t fd_count) {
    if (hdr->type == WAYCOMP_MSG_OUTPUT_CONFIG &&
        hdr->payload_size == sizeof(waycomp_msg_output_config_t)) {
        waycomp_msg_output_config_t cfg;
        memcpy(&cfg, payload, sizeof(cfg));
        if (cfg.width_px > 0 && cfg.height_px > 0) {
            host->width_px = cfg.width_px;
            host->height_px = cfg.height_px;
            host->physical_w_mm = cfg.physical_width_mm;
            host->physical_h_mm = cfg.physical_height_mm;
            host->refresh_mhz = cfg.refresh_mhz > 0 ? (int32_t)cfg.refresh_mhz : 60000;
            host->scale_120 = cfg.scale_120 > 0 ? cfg.scale_120 : 120;
            host->transform = cfg.transform;

            wc_tracked_res_t *node;
            wl_list_for_each(node, &host->output_resources, link) {
                send_output_state(node->res, host);
            }
#ifdef WAYCOMP_HAS_FRACTIONAL_SCALE
            wl_list_for_each(node, &host->frac_scale_resources, link) {
                wp_fractional_scale_v1_send_preferred_scale(node->res, host->scale_120);
            }
#endif
#ifdef WAYCOMP_HAS_XDG_SHELL
            wc_xdg_send_configure(host);
#endif
        }
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    } else if (hdr->type == WAYCOMP_MSG_FRAME_RELEASE &&
               hdr->payload_size == sizeof(waycomp_msg_frame_release_t)) {
        waycomp_msg_frame_release_t rel;
        memcpy(&rel, payload, sizeof(rel));
        int fence_fd = (fd_count > 0) ? fds[0] : -1;
        for (size_t i = 1; i < fd_count; i++) close(fds[i]);

#ifdef WAYCOMP_HAS_EXPLICIT_SYNC
        if (host->pending_release_res) {
            if (fence_fd >= 0) {
                zwp_linux_buffer_release_v1_send_fenced_release(host->pending_release_res, fence_fd);
            } else {
                zwp_linux_buffer_release_v1_send_immediate_release(host->pending_release_res);
            }
            wl_resource_destroy(host->pending_release_res);
            host->pending_release_res = NULL;
        }
#endif
#ifdef WAYCOMP_HAS_PRESENTATION
        uint64_t pres_ns = rel.present_time_ns;
        uint64_t sec = pres_ns / 1000000000ULL;
        uint32_t nsec = (uint32_t)(pres_ns % 1000000000ULL);
        uint32_t refresh_ns = host->refresh_mhz > 0 ? (uint32_t)(1000000000000ULL / (uint64_t)host->refresh_mhz) : 16666667u;
        wc_tracked_res_t *node, *tmp;
        wl_list_for_each_safe(node, tmp, &host->presentation_feedbacks, link) {
            struct wl_resource *fres = node->res;
            wl_list_remove(&node->link);
            wl_resource_set_user_data(fres, NULL);
            free(node);
            wp_presentation_feedback_send_presented(
                fres,
                (uint32_t)(sec >> 32),
                (uint32_t)(sec & 0xFFFFFFFFu),
                nsec,
                refresh_ns,
                (uint32_t)(rel.frame_seq >> 32),
                (uint32_t)(rel.frame_seq & 0xFFFFFFFFu),
                WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
            wl_resource_destroy(fres);
        }
#endif
        if (host->vk_bridge) {
            (void)waycomp_vk_bridge_release_buffer(host->vk_bridge, rel.buffer_id, fence_fd);
        } else if (fence_fd >= 0) {
            close(fence_fd);
        }
    } else if (hdr->type == WAYCOMP_MSG_VSYNC_TICK &&
               hdr->payload_size == sizeof(waycomp_msg_vsync_tick_t)) {
        waycomp_msg_vsync_tick_t tick;
        memcpy(&tick, payload, sizeof(tick));
        flush_frame_callbacks(host, (uint32_t)(tick.vsync_time_ns / 1000000ULL));
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    } else if (hdr->type == WAYCOMP_MSG_INPUT_KEY &&
               hdr->payload_size == sizeof(waycomp_msg_input_key_t)) {
        waycomp_msg_input_key_t ev;
        memcpy(&ev, payload, sizeof(ev));
        uint32_t serial = ++host->input_serial;
        wc_tracked_res_t *node;
        wl_list_for_each(node, &host->keyboard_resources, link) {
            wl_keyboard_send_key(node->res, serial, ev.time_ms, ev.evdev_keycode, ev.state);
        }
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    } else if (hdr->type == WAYCOMP_MSG_INPUT_POINTER &&
               hdr->payload_size == sizeof(waycomp_msg_input_pointer_t)) {
        waycomp_msg_input_pointer_t ev;
        memcpy(&ev, payload, sizeof(ev));
        wc_tracked_res_t *node;
        if (ev.op == WAYCOMP_PTR_MOTION) {
            wl_list_for_each(node, &host->pointer_resources, link) {
                wl_pointer_send_motion(node->res, ev.time_ms,
                                       wl_fixed_from_double(ev.x_or_dx),
                                       wl_fixed_from_double(ev.y_or_dy));
                if (wl_resource_get_version(node->res) >= 5) wl_pointer_send_frame(node->res);
            }
        } else if (ev.op == WAYCOMP_PTR_BUTTON) {
            uint32_t serial = ++host->input_serial;
            wl_list_for_each(node, &host->pointer_resources, link) {
                wl_pointer_send_button(node->res, serial, ev.time_ms, ev.button_or_axis, ev.state);
                if (wl_resource_get_version(node->res) >= 5) wl_pointer_send_frame(node->res);
            }
        } else if (ev.op == WAYCOMP_PTR_AXIS) {
            double val = (ev.button_or_axis == 0) ? ev.y_or_dy : ev.x_or_dx;
            wl_list_for_each(node, &host->pointer_resources, link) {
                wl_pointer_send_axis(node->res, ev.time_ms, ev.button_or_axis, wl_fixed_from_double(val));
                if (wl_resource_get_version(node->res) >= 5) wl_pointer_send_frame(node->res);
            }
        } else if (ev.op == WAYCOMP_PTR_RELATIVE) {
#ifdef WAYCOMP_HAS_RELATIVE_POINTER
            uint64_t us = (uint64_t)ev.time_ms * 1000ULL;
            wl_fixed_t dx = wl_fixed_from_double(ev.x_or_dx);
            wl_fixed_t dy = wl_fixed_from_double(ev.y_or_dy);
            wl_list_for_each(node, &host->rel_pointer_resources, link) {
                zwp_relative_pointer_v1_send_relative_motion(
                    node->res, (uint32_t)(us >> 32), (uint32_t)(us & 0xFFFFFFFFu), dx, dy, dx, dy);
            }
#endif
        }
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    } else if (hdr->type == WAYCOMP_MSG_INPUT_TOUCH &&
               hdr->payload_size == sizeof(waycomp_msg_input_touch_t)) {
        waycomp_msg_input_touch_t ev;
        memcpy(&ev, payload, sizeof(ev));
        wc_tracked_res_t *node;
        if (ev.op == WAYCOMP_TOUCH_DOWN && host->root_surface_res) {
            uint32_t serial = ++host->input_serial;
            wl_list_for_each(node, &host->touch_resources, link) {
                wl_touch_send_down(node->res, serial, ev.time_ms, host->root_surface_res,
                                   ev.slot_id, wl_fixed_from_double(ev.x), wl_fixed_from_double(ev.y));
            }
        } else if (ev.op == WAYCOMP_TOUCH_UP) {
            uint32_t serial = ++host->input_serial;
            wl_list_for_each(node, &host->touch_resources, link) {
                wl_touch_send_up(node->res, serial, ev.time_ms, ev.slot_id);
            }
        } else if (ev.op == WAYCOMP_TOUCH_MOTION) {
            wl_list_for_each(node, &host->touch_resources, link) {
                wl_touch_send_motion(node->res, ev.time_ms, ev.slot_id,
                                     wl_fixed_from_double(ev.x), wl_fixed_from_double(ev.y));
            }
        } else if (ev.op == WAYCOMP_TOUCH_FRAME) {
            wl_list_for_each(node, &host->touch_resources, link) {
                wl_touch_send_frame(node->res);
            }
        } else if (ev.op == WAYCOMP_TOUCH_CANCEL) {
            wl_list_for_each(node, &host->touch_resources, link) {
                wl_touch_send_cancel(node->res);
            }
        }
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    } else if (hdr->type == WAYCOMP_MSG_CLIPBOARD_SET) {
        size_t copy_len = hdr->payload_size < WAYCOMP_MAX_PAYLOAD_BYTES
                              ? hdr->payload_size
                              : WAYCOMP_MAX_PAYLOAD_BYTES;
        if (copy_len > 0) memcpy(host->clipboard_utf8, payload, copy_len);
        host->clipboard_utf8[copy_len] = '\0';
        host->clipboard_len = copy_len;
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    } else {
        for (size_t i = 0; i < fd_count; i++) close(fds[i]);
    }
}

static int on_android_fd_event(int fd, uint32_t mask, void *data) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)data;
    if (!host) return 0;

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        if (host->android_evt) {
            wl_event_source_remove(host->android_evt);
            host->android_evt = NULL;
        }
        if (host->vk_bridge) {
            waycomp_vk_bridge_set_ipc_fd(host->vk_bridge, -1);
        }
        close(fd);
        host->android_fd = -1;
        flush_frame_callbacks(host, monotonic_ms());
        return 0;
    }

    if (mask & WL_EVENT_READABLE) {
        waycomp_ipc_header_t hdr;
        uint8_t payload[WAYCOMP_MAX_PAYLOAD_BYTES];
        int fds[WAYCOMP_MAX_FDS_PER_MSG];
        size_t fd_count = 0;
        if (waycomp_ipc_recv_msg(fd, &hdr, payload, sizeof(payload),
                                 fds, WAYCOMP_MAX_FDS_PER_MSG, &fd_count) == 0) {
            dispatch_android_message(host, &hdr, payload, fds, fd_count);
        } else {
            if (host->android_evt) {
                wl_event_source_remove(host->android_evt);
                host->android_evt = NULL;
            }
            if (host->vk_bridge) {
                waycomp_vk_bridge_set_ipc_fd(host->vk_bridge, -1);
            }
            close(fd);
            host->android_fd = -1;
            flush_frame_callbacks(host, monotonic_ms());
        }
    }
    return 0;
}

static void maybe_connect_android_host(waycomp_wl_host_t *host) {
    if (!host || host->android_fd >= 0 || !host->loop) return;
    int fd = connect_android_ipc_socket();
    if (fd < 0) return;

    host->android_fd = fd;
    if (host->vk_bridge) {
        waycomp_vk_bridge_set_ipc_fd(host->vk_bridge, fd);
        const char hello[] = "termux-waycompd";
        waycomp_vk_bridge_send_packet(
            host->vk_bridge, WAYCOMP_MSG_HELLO, hello, (uint32_t)strlen(hello), NULL, 0);
    }
    host->android_evt = wl_event_loop_add_fd(
        host->loop, fd, WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
        on_android_fd_event, host);
    fprintf(stderr, "[termux-waycompd] Connected to Termux:Waycomp Android host socket.\n");
}

#endif /* WAYCOMP_HAS_WAYLAND_SERVER */

int main(void) {
    install_signal_handlers();

    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (!runtime_dir || !runtime_dir[0]) {
        runtime_dir = "/data/data/com.termux/files/usr/tmp";
    }

    waycomp_drm_caps_t caps;
    waycomp_drm_probe_caps(&caps);

    waycomp_diag_counters_t diag;
    waycomp_diag_init(
        &diag,
        caps.dmabuf_import_supported ? WAYCOMP_BACKEND_DMABUF_VK_AHB : WAYCOMP_BACKEND_UNINITIALIZED,
        caps.gpu_driver_name
    );

    if (!caps.kgsl_node_accessible && !caps.drm_render_node_accessible) {
        const char *allow_sw = getenv("WAYCOMP_ALLOW_SW_RENDER");
        if (!allow_sw || strcmp(allow_sw, "1") != 0) {
            fprintf(stderr,
                    "[termux-waycompd] FATAL: No hardware GPU node (/dev/kgsl-3d0 or /dev/dri/renderD128).\n"
                    "Refusing silent llvmpipe fallback. Set WAYCOMP_ALLOW_SW_RENDER=1 to override explicitly.\n");
            waycomp_diag_destroy(&diag);
            return 2;
        }
        waycomp_diag_set_backend(&diag, WAYCOMP_BACKEND_SW_EXPLICIT, "explicit-sw-fallback");
    }

    char ctl_path[512];
    int n_ctl = snprintf(ctl_path, sizeof(ctl_path), "%s/waycomp-ctl.sock", runtime_dir);
    if (n_ctl < 0 || (size_t)n_ctl >= sizeof(ctl_path)) {
        fprintf(stderr, "[termux-waycompd] XDG_RUNTIME_DIR path too long.\n");
        waycomp_diag_destroy(&diag);
        return 1;
    }

    char pid_path[512];
    int n_pid = snprintf(pid_path, sizeof(pid_path), "%s/termux-waycompd.pid", runtime_dir);
    if (n_pid < 0 || (size_t)n_pid >= sizeof(pid_path)) {
        fprintf(stderr, "[termux-waycompd] PID path too long.\n");
        waycomp_diag_destroy(&diag);
        return 1;
    }

    int ctl_fd = create_unix_server(ctl_path);
    if (ctl_fd < 0) {
        fprintf(stderr, "[termux-waycompd] Failed to bind control socket %s: %s\n",
                ctl_path, strerror(-ctl_fd));
        waycomp_diag_destroy(&diag);
        return 1;
    }

    int pfd_raw = open(pid_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (pfd_raw >= 0) {
        FILE *pf = fdopen(pfd_raw, "w");
        if (pf) {
            fprintf(pf, "%d\n", getpid());
            fclose(pf);
        } else {
            close(pfd_raw);
        }
    }

    waycomp_vk_bridge_t vk_bridge;
    if (waycomp_vk_bridge_init(&vk_bridge, -1, &diag) != 0) {
        fprintf(stderr, "[termux-waycompd] Failed to initialize Vulkan AHB bridge.\n");
        unlink(pid_path);
        unlink(ctl_path);
        close(ctl_fd);
        waycomp_diag_destroy(&diag);
        return 2;
    }

    waycomp_wl_surface_t root_surface;
    waycomp_surface_init(&root_surface, 1, 1080, 2340);

#ifdef WAYCOMP_HAS_WAYLAND_SERVER
    struct wl_display *display = wl_display_create();
    if (!display) {
        fprintf(stderr, "[termux-waycompd] wl_display_create failed.\n");
        waycomp_surface_destroy(&root_surface);
        waycomp_vk_bridge_destroy(&vk_bridge);
        unlink(pid_path);
        unlink(ctl_path);
        close(ctl_fd);
        waycomp_diag_destroy(&diag);
        return 1;
    }
    const char *wl_sock = getenv("WAYCOMP_PARENT_DISPLAY");
    if (!wl_sock || !wl_sock[0]) wl_sock = "wayland-host-0";
    if (wl_display_add_socket(display, wl_sock) != 0) {
        fprintf(stderr, "[termux-waycompd] Failed to bind Wayland socket %s\n", wl_sock);
        wl_display_destroy(display);
        waycomp_surface_destroy(&root_surface);
        waycomp_vk_bridge_destroy(&vk_bridge);
        unlink(pid_path);
        unlink(ctl_path);
        close(ctl_fd);
        waycomp_diag_destroy(&diag);
        return 1;
    }
    wl_display_init_shm(display);

    waycomp_wl_host_t wl_host;
    memset(&wl_host, 0, sizeof(wl_host));
    wl_host.display = display;
    wl_host.loop = wl_display_get_event_loop(display);
    wl_host.android_fd = -1;
    wl_host.caps = caps;
    wl_host.vk_bridge = &vk_bridge;
    wl_host.root_surface = &root_surface;
    wl_host.diag = &diag;
    wl_host.width_px = 1080;
    wl_host.height_px = 2340;
    wl_host.physical_w_mm = 68;
    wl_host.physical_h_mm = 148;
    wl_host.refresh_mhz = 60000;
    wl_host.scale_120 = 240;
    wl_host.dummy_keymap_fd = -1;
#ifdef SYS_memfd_create
    wl_host.dummy_keymap_fd = (int)syscall(SYS_memfd_create, "wc_no_keymap", 0);
#endif
    if (wl_host.dummy_keymap_fd < 0) {
        wl_host.dummy_keymap_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    }

    wl_list_init(&wl_host.output_resources);
    wl_list_init(&wl_host.pointer_resources);
    wl_list_init(&wl_host.keyboard_resources);
    wl_list_init(&wl_host.touch_resources);
    wl_list_init(&wl_host.rel_pointer_resources);
    wl_list_init(&wl_host.frac_scale_resources);
    wl_list_init(&wl_host.frame_callbacks);
    wl_list_init(&wl_host.presentation_feedbacks);

    wl_global_create(display, &wl_compositor_interface, 4, &wl_host, bind_compositor);
    wl_global_create(display, &wl_output_interface, 3, &wl_host, bind_output);
    wl_global_create(display, &wl_seat_interface, 5, &wl_host, bind_seat);
#ifdef WAYCOMP_HAS_XDG_SHELL
    wl_global_create(display, &xdg_wm_base_interface, 3, &wl_host, bind_xdg_wm_base);
#endif
#ifdef WAYCOMP_HAS_LINUX_DMABUF
    wl_global_create(display, &zwp_linux_dmabuf_v1_interface, 3, &wl_host, bind_linux_dmabuf);
#endif
#ifdef WAYCOMP_HAS_EXPLICIT_SYNC
    wl_global_create(display, &zwp_linux_explicit_synchronization_v1_interface, 2, &wl_host, bind_explicit_sync);
#endif
#ifdef WAYCOMP_HAS_PRESENTATION
    wl_global_create(display, &wp_presentation_interface, 1, &wl_host, bind_presentation);
#endif
#ifdef WAYCOMP_HAS_VIEWPORTER
    wl_global_create(display, &wp_viewporter_interface, 1, &wl_host, bind_viewporter);
#endif
#ifdef WAYCOMP_HAS_FRACTIONAL_SCALE
    wl_global_create(display, &wp_fractional_scale_manager_v1_interface, 1, &wl_host, bind_fractional_scale);
#endif
#ifdef WAYCOMP_HAS_RELATIVE_POINTER
    wl_global_create(display, &zwp_relative_pointer_manager_v1_interface, 1, &wl_host, bind_relative_pointer);
#endif
#ifdef WAYCOMP_HAS_POINTER_CONSTRAINTS
    wl_global_create(display, &zwp_pointer_constraints_v1_interface, 1, &wl_host, bind_pointer_constraints);
#endif

    maybe_connect_android_host(&wl_host);
    uint64_t ticks = 0;

    fprintf(stderr, "[termux-waycompd] Listening on Wayland=%s, ctl=%s, gpu=%s\n",
            wl_sock, ctl_path, diag.active_gpu);

    while (g_running) {
        wl_display_flush_clients(display);
        wl_event_loop_dispatch(wl_host.loop, 16);

        if ((++ticks % 60) == 0 && wl_host.android_fd < 0) {
            maybe_connect_android_host(&wl_host);
        }

        struct pollfd pfd = { .fd = ctl_fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            int cfd = accept4(ctl_fd, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) handle_ctl_client(cfd, &diag);
        }
    }

    if (wl_host.android_evt) wl_event_source_remove(wl_host.android_evt);
    if (wl_host.android_fd >= 0) close(wl_host.android_fd);
    if (wl_host.dummy_keymap_fd >= 0) close(wl_host.dummy_keymap_fd);
    wl_display_destroy(display);
    free_tracked_list(&wl_host.output_resources);
    free_tracked_list(&wl_host.pointer_resources);
    free_tracked_list(&wl_host.keyboard_resources);
    free_tracked_list(&wl_host.touch_resources);
    free_tracked_list(&wl_host.rel_pointer_resources);
    free_tracked_list(&wl_host.frac_scale_resources);
    free_tracked_list(&wl_host.frame_callbacks);
    free_tracked_list(&wl_host.presentation_feedbacks);
#else
    (void)connect_android_ipc_socket;
    fprintf(stderr,
            "[termux-waycompd] Built without wayland-server headers; running control-plane loop only.\n");
    while (g_running) {
        struct pollfd pfd = { .fd = ctl_fd, .events = POLLIN };
        if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN)) {
            int cfd = accept4(ctl_fd, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) handle_ctl_client(cfd, &diag);
        }
    }
#endif

    waycomp_surface_destroy(&root_surface);
    waycomp_vk_bridge_destroy(&vk_bridge);
    unlink(pid_path);
    unlink(ctl_path);
    close(ctl_fd);
    waycomp_diag_destroy(&diag);
    return 0;
}
