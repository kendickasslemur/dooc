#define _GNU_SOURCE
#include "waycomp_drm_virt.h"
#include "waycomp_diag.h"
#include "waycomp_ipc.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static const char *get_runtime_dir(void) {
    const char *env = getenv("XDG_RUNTIME_DIR");
    if (env && env[0]) return env;
    return "/data/data/com.termux/files/usr/tmp";
}

static void get_pidfile_path(char *buf, size_t sz) {
    snprintf(buf, sz, "%s/termux-waycompd.pid", get_runtime_dir());
}

static void get_logfile_path(char *buf, size_t sz) {
    snprintf(buf, sz, "%s/termux-waycompd.log", get_runtime_dir());
}

static void get_ctl_sock_path(char *buf, size_t sz) {
    snprintf(buf, sz, "%s/waycomp-ctl.sock", get_runtime_dir());
}

static int read_daemon_pid(void) {
    char path[512];
    get_pidfile_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int pid = -1;
    if (fscanf(f, "%d", &pid) != 1) pid = -1;
    fclose(f);
    if (pid > 0 && kill(pid, 0) == 0) {
        return pid;
    }
    return -1;
}

static int cmd_doctor(void) {
    waycomp_drm_caps_t caps;
    waycomp_drm_probe_caps(&caps);

    printf("termux-waycomp doctor — Host Capability Report\n");
    printf("------------------------------------------------------------\n");
    printf("  proot container detected   : %s\n", caps.proot_detected ? "yes" : "no");
    printf("  /dev/kgsl-3d0 (Adreno GPU) : %s\n", caps.kgsl_node_accessible ? "accessible (rw)" : "unavailable");
    printf("  /dev/dri/renderD128        : %s\n", caps.drm_render_node_accessible ? "accessible (rw)" : "restricted/absent");
    printf("  DRM KMS Master             : %s (expected on Android)\n", caps.drm_kms_master_available ? "yes" : "no");
    printf("  memfd_create               : %s\n", caps.memfd_available ? "supported" : "unavailable");
    printf("  /dev/ashmem                : %s\n", caps.ashmem_accessible ? "accessible" : "unavailable");
    printf("  AHardwareBuffer NDK ABI    : %s\n", caps.ahb_export_supported ? "supported" : "non-android host build");
    printf("  DMA-BUF import path        : %s\n", caps.dmabuf_import_supported ? "available" : "unavailable");
    printf("  Active GPU candidate       : %s\n", caps.gpu_driver_name);
    printf("  XDG_RUNTIME_DIR            : %s\n", get_runtime_dir());
    printf("  Supported DRM formats      : %zu (LINEAR)\n", caps.format_count);

    if (!caps.kgsl_node_accessible && !caps.drm_render_node_accessible) {
        fprintf(stderr,
                "\n[WARN] No hardware GPU node (/dev/kgsl-3d0 or /dev/dri/renderD128) is writable.\n"
                "       Hardware acceleration requires /dev/kgsl-3d0 + Turnip.\n"
                "       Software rendering will NOT be enabled silently.\n");
        return 1;
    }
    return 0;
}

static int cmd_status(void) {
    int pid = read_daemon_pid();
    if (pid <= 0) {
        printf("status: stopped\n");
        return 3;
    }
    printf("status: running (pid=%d)\n", pid);

    char sock_path[512];
    get_ctl_sock_path(sock_path, sizeof(sock_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return 0;
    }
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        waycomp_ipc_header_t req = {
            .magic = WAYCOMP_IPC_MAGIC,
            .version = WAYCOMP_IPC_VERSION,
            .type = WAYCOMP_MSG_STATS_QUERY,
            .payload_size = 0,
            .fd_count = 0,
            .seq = 1
        };
        if (waycomp_ipc_send_msg(fd, &req, NULL, NULL, 0) == 0) {
            waycomp_ipc_header_t rep;
            char json_buf[2048];
            if (waycomp_ipc_recv_msg(fd, &rep, json_buf, sizeof(json_buf) - 1, NULL, 0, NULL) == 0 &&
                rep.type == WAYCOMP_MSG_STATS_REPLY) {
                json_buf[rep.payload_size] = '\0';
                printf("telemetry: %s\n", json_buf);
            }
        }
    }
    close(fd);
    return 0;
}

static int cmd_stop(void) {
    int pid = read_daemon_pid();
    if (pid <= 0) {
        printf("termux-waycompd is not running.\n");
        return 0;
    }
    if (kill(pid, SIGTERM) != 0) {
        perror("kill");
        return 1;
    }
    printf("Sent SIGTERM to termux-waycompd (pid=%d).\n", pid);
    return 0;
}

static int cmd_logs(void) {
    char log_path[512];
    get_logfile_path(log_path, sizeof(log_path));
    FILE *f = fopen(log_path, "r");
    if (!f) {
        fprintf(stderr, "No log file at %s\n", log_path);
        return 1;
    }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        fwrite(buf, 1, n, stdout);
    }
    fclose(f);
    return 0;
}

static void print_usage(void) {
    printf("Usage: termux-waycomp <start|stop|status|doctor|logs>\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "doctor") == 0) return cmd_doctor();
    if (strcmp(cmd, "status") == 0) return cmd_status();
    if (strcmp(cmd, "stop") == 0) return cmd_stop();
    if (strcmp(cmd, "logs") == 0) return cmd_logs();
    if (strcmp(cmd, "start") == 0) {
        int pid = read_daemon_pid();
        if (pid > 0) {
            printf("termux-waycompd already running (pid=%d).\n", pid);
            return 0;
        }
        char runtime_dir[512];
        snprintf(runtime_dir, sizeof(runtime_dir), "%s", get_runtime_dir());
        mkdir(runtime_dir, 0700);
        execlp("termux-waycompd", "termux-waycompd", (char *)NULL);
        perror("Failed to exec termux-waycompd");
        return 127;
    }

    print_usage();
    return 1;
}
