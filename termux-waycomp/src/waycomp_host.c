#define _GNU_SOURCE
#include "waycomp_damage.h"
#include "waycomp_diag.h"
#include "waycomp_drm_virt.h"
#include "waycomp_ipc.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(__has_include)
#if __has_include(<wayland-server.h>)
#define WAYCOMP_HAS_WAYLAND_SERVER 1
#include <wayland-server.h>
#endif
#endif

/*
 * waycomp_host.c — Termux Native Parent Wayland Server (`termux-waycompd`)
 *
 * Exposes a parent Wayland socket ($XDG_RUNTIME_DIR/wayland-host-0) for
 * nested compositors (Labwc, Sway, SwayFX, MangoWC, Wayfire, Hyprland)
 * running inside proot-distro.
 *
 * Separate socket boundary:
 *   - Parent Host Socket: wayland-host-0 (owned by termux-waycompd)
 *   - Nested Compositor Client Socket: wayland-1 (owned by Sway/Labwc/Hyprland)
 */

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static int create_unix_server(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -ENAMETOOLONG;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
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

static void handle_ctl_client(int client_fd, const waycomp_diag_counters_t *diag) {
    waycomp_ipc_header_t hdr;
    if (waycomp_ipc_recv_msg(client_fd, &hdr, NULL, 0, NULL, 0, NULL) == 0 &&
        hdr.type == WAYCOMP_MSG_STATS_QUERY) {
        char json[2048];
        int len = waycomp_diag_format_json(diag, json, sizeof(json));
        if (len > 0) {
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

int main(void) {
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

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
            return 2;
        }
        waycomp_diag_init(&diag, WAYCOMP_BACKEND_SW_EXPLICIT, "explicit-sw-fallback");
    }

    char ctl_path[512];
    snprintf(ctl_path, sizeof(ctl_path), "%s/waycomp-ctl.sock", runtime_dir);
    int ctl_fd = create_unix_server(ctl_path);
    if (ctl_fd < 0) {
        fprintf(stderr, "[termux-waycompd] Failed to bind control socket %s: %s\n",
                ctl_path, strerror(-ctl_fd));
        return 1;
    }

    char pid_path[512];
    snprintf(pid_path, sizeof(pid_path), "%s/termux-waycompd.pid", runtime_dir);
    FILE *pf = fopen(pid_path, "w");
    if (pf) {
        fprintf(pf, "%d\n", getpid());
        fclose(pf);
    }

#ifdef WAYCOMP_HAS_WAYLAND_SERVER
    struct wl_display *display = wl_display_create();
    if (!display) {
        fprintf(stderr, "[termux-waycompd] wl_display_create failed.\n");
        close(ctl_fd);
        return 1;
    }
    const char *wl_sock = getenv("WAYCOMP_PARENT_DISPLAY");
    if (!wl_sock || !wl_sock[0]) wl_sock = "wayland-host-0";
    if (wl_display_add_socket(display, wl_sock) != 0) {
        fprintf(stderr, "[termux-waycompd] Failed to bind Wayland socket %s\n", wl_sock);
        wl_display_destroy(display);
        close(ctl_fd);
        return 1;
    }
    wl_display_init_shm(display);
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

    unlink(pid_path);
    unlink(ctl_path);
    close(ctl_fd);
    return 0;
}
