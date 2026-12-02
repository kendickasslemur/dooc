#define _GNU_SOURCE
#include "waycomp_damage.h"
#include "waycomp_diag.h"
#include "waycomp_drm_virt.h"
#include "waycomp_ipc.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void test_ipc_roundtrip_with_scm_rights(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    int pipe_fds[2];
    assert(pipe(pipe_fds) == 0);
    const char *secret = "sync_fence_payload";
    assert(write(pipe_fds[1], secret, strlen(secret)) == (ssize_t)strlen(secret));

    waycomp_msg_frame_commit_t tx = {
        .buffer_id = 42,
        .frame_seq = 1001,
        .commit_time_ns = 987654321ULL,
        .has_acquire_fence = 1,
        .damage_count = 1,
    };
    tx.damage[0] = (waycomp_rect_t){ 10, 20, 400, 300 };

    waycomp_ipc_header_t hdr = {
        .magic = WAYCOMP_IPC_MAGIC,
        .version = WAYCOMP_IPC_VERSION,
        .type = WAYCOMP_MSG_FRAME_COMMIT,
        .payload_size = (uint32_t)sizeof(tx),
        .fd_count = 1,
        .seq = 77
    };

    assert(waycomp_ipc_send_msg(sv[0], &hdr, &tx, &pipe_fds[0], 1) == 0);

    waycomp_ipc_header_t rx_hdr;
    waycomp_msg_frame_commit_t rx;
    int rx_fds[WAYCOMP_MAX_FDS_PER_MSG];
    size_t rx_fd_count = 0;

    assert(waycomp_ipc_recv_msg(sv[1], &rx_hdr, &rx, sizeof(rx),
                                rx_fds, WAYCOMP_MAX_FDS_PER_MSG, &rx_fd_count) == 0);
    assert(rx_hdr.magic == WAYCOMP_IPC_MAGIC);
    assert(rx_hdr.type == WAYCOMP_MSG_FRAME_COMMIT);
    assert(rx_hdr.seq == 77);
    assert(rx_fd_count == 1);
    assert(rx.buffer_id == 42);
    assert(rx.damage[0].width == 400);

    char buf[32] = {0};
    assert(read(rx_fds[0], buf, sizeof(buf) - 1) == (ssize_t)strlen(secret));
    assert(strcmp(buf, secret) == 0);

    close(rx_fds[0]);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    close(sv[0]);
    close(sv[1]);
}

static void test_ipc_rejects_bad_magic(void) {
    waycomp_ipc_header_t bad = {
        .magic = 0xDEADBEEFu,
        .version = WAYCOMP_IPC_VERSION,
        .type = WAYCOMP_MSG_HELLO,
        .payload_size = 0,
        .fd_count = 0,
        .seq = 1
    };
    assert(waycomp_ipc_validate_header(&bad) == -EPROTO);
}

static void test_damage_coalescing(void) {
    waycomp_damage_ring_t ring;
    waycomp_damage_init(&ring, 1080, 2340);
    waycomp_damage_reset(&ring);

    /* Add 18 rects -> must coalesce into 1 bounding box after exceeding 16 */
    for (int i = 0; i < 18; i++) {
        waycomp_damage_add(&ring, i * 10, i * 20, 15, 25);
    }

    waycomp_rect_t out[WAYCOMP_MAX_DAMAGE_RECTS];
    uint32_t count = waycomp_damage_export(&ring, out, WAYCOMP_MAX_DAMAGE_RECTS);
    assert(count == 1);
    assert(out[0].x == 0);
    assert(out[0].y == 0);
    assert(out[0].width == 17 * 10 + 15);
    assert(out[0].height == 17 * 20 + 25);
}

static void test_honest_drm_caps(void) {
    waycomp_drm_caps_t caps;
    waycomp_drm_probe_caps(&caps);
    /* Must NEVER fabricate KMS master availability */
    assert(caps.drm_kms_master_available == false);
    assert(waycomp_drm_is_format_supported(&caps, WAYCOMP_DRM_FORMAT_ARGB8888, WAYCOMP_DRM_FORMAT_MOD_LINEAR));
    assert(!waycomp_drm_is_format_supported(&caps, WAYCOMP_FOURCC('B', 'A', 'D', '0'), WAYCOMP_DRM_FORMAT_MOD_LINEAR));
}

static void test_diag_counters_json(void) {
    waycomp_diag_counters_t diag;
    waycomp_diag_init(&diag, WAYCOMP_BACKEND_DMABUF_VK_AHB, "Turnip Adreno (TM) 640");
    waycomp_diag_record_frame(&diag, 0, 1, 16000, 4000, 0);
    waycomp_diag_record_frame(&diag, 0, 1, 16800, 4800, 1);

    assert(diag.total_frames == 2);
    assert(diag.dropped_frames == 1);
    assert(diag.total_cpu_copies == 0);
    assert(diag.total_gpu_copies == 2);

    char json[1024];
    int n = waycomp_diag_format_json(&diag, json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"backend\":\"DMABUF_VK_BLIT_AHB\"") != NULL);
    assert(strstr(json, "\"cpu_copies_last_frame\":0") != NULL);
}

int main(void) {
    test_ipc_roundtrip_with_scm_rights();
    test_ipc_rejects_bad_magic();
    test_damage_coalescing();
    test_honest_drm_caps();
    test_diag_counters_json();
    printf("All termux-waycomp C11 core unit tests passed.\n");
    return 0;
}
