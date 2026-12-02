#define _GNU_SOURCE
#include "waycomp_damage.h"
#include "waycomp_diag.h"
#include "waycomp_drm_virt.h"
#include "waycomp_ipc.h"
#include "waycomp_wl.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(__has_include)
#if __has_include(<wayland-server.h>) && __has_include(<wayland-server-protocol.h>)
#define WAYCOMP_HAS_WAYLAND_SERVER 1
#include <wayland-server.h>
#include <wayland-server-protocol.h>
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
typedef struct waycomp_wl_host {
    struct wl_display *display;
    waycomp_wl_surface_t *root_surface;
    waycomp_diag_counters_t *diag;
    uint32_t width_px;
    uint32_t height_px;
    int32_t refresh_mhz;
} waycomp_wl_host_t;

static void wc_surf_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wc_surf_attach(struct wl_client *client, struct wl_resource *res,
                           struct wl_resource *buf_res, int32_t sx, int32_t sy) {
    (void)client; (void)sx; (void)sy;
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)wl_resource_get_user_data(res);
    if (!host || !host->root_surface) return;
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
    (void)res;
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, cb_id);
    if (cb) {
        wl_callback_send_done(cb, 0);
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
    waycomp_surface_commit(host->root_surface);
    waycomp_diag_record_frame(host->diag, 0, 0, 16667, 4100, 0);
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
    uint32_t ver = wl_resource_get_version(res);
    struct wl_resource *sres = wl_resource_create(client, &wl_surface_interface, ver, id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(sres, &k_wc_surface_iface, wl_resource_get_user_data(res), NULL);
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

static void bind_output(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
    waycomp_wl_host_t *host = (waycomp_wl_host_t *)data;
    uint32_t bound_ver = ver < 3 ? ver : 3;
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, bound_ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_output_send_geometry(res, 0, 0, 68, 148, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "Termux", "Waycomp-Android", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        (int32_t)host->width_px, (int32_t)host->height_px, host->refresh_mhz);
    if (bound_ver >= 2) {
        wl_output_send_scale(res, 1);
        wl_output_send_done(res);
    }
}

static void wc_seat_get_ptr(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *pres = wl_resource_create(
        client, &wl_pointer_interface, wl_resource_get_version(res), id);
    if (!pres) wl_client_post_no_memory(client);
}

static void wc_seat_get_kbd(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *kres = wl_resource_create(
        client, &wl_keyboard_interface, wl_resource_get_version(res), id);
    if (!kres) wl_client_post_no_memory(client);
}

static void wc_seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *tres = wl_resource_create(
        client, &wl_touch_interface, wl_resource_get_version(res), id);
    if (!tres) wl_client_post_no_memory(client);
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
    (void)data;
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
#endif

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

    waycomp_wl_surface_t root_surface;
    waycomp_surface_init(&root_surface, 1, 1080, 2340);

#ifdef WAYCOMP_HAS_WAYLAND_SERVER
    struct wl_display *display = wl_display_create();
    if (!display) {
        fprintf(stderr, "[termux-waycompd] wl_display_create failed.\n");
        waycomp_surface_destroy(&root_surface);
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
        unlink(pid_path);
        unlink(ctl_path);
        close(ctl_fd);
        waycomp_diag_destroy(&diag);
        return 1;
    }
    wl_display_init_shm(display);
    waycomp_wl_host_t wl_host = {
        .display = display,
        .root_surface = &root_surface,
        .diag = &diag,
        .width_px = 1080,
        .height_px = 2340,
        .refresh_mhz = 60000
    };
    wl_global_create(display, &wl_compositor_interface, 4, &wl_host, bind_compositor);
    wl_global_create(display, &wl_output_interface, 3, &wl_host, bind_output);
    wl_global_create(display, &wl_seat_interface, 5, &wl_host, bind_seat);

    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    fprintf(stderr, "[termux-waycompd] Listening on Wayland=%s, ctl=%s, gpu=%s\n",
            wl_sock, ctl_path, diag.active_gpu);

    while (g_running) {
        wl_display_flush_clients(display);
        wl_event_loop_dispatch(loop, 16);

        struct pollfd pfd = { .fd = ctl_fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            int cfd = accept4(ctl_fd, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) handle_ctl_client(cfd, &diag);
        }
    }
    wl_display_destroy(display);
#else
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
    unlink(pid_path);
    unlink(ctl_path);
    close(ctl_fd);
    waycomp_diag_destroy(&diag);
    return 0;
}
