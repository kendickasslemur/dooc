#include "waycomp_ipc.h"

#include <jni.h>
#include <mutex>
#include <unistd.h>

bool waycomp_presenter_init(JNIEnv *env, jobject sc);
int waycomp_presenter_register_ahb(int sock_fd, const waycomp_msg_ahb_register_t &reg);
int waycomp_presenter_commit(const waycomp_msg_frame_commit_t &commit, int acquire_fence_fd);
void waycomp_presenter_release();

static std::mutex g_ipc_mu;
static int g_client_fd = -1;
static uint64_t g_seq = 1;

static void send_ipc_packet(waycomp_msg_type_t type, const void *payload, uint32_t size) {
    std::lock_guard<std::mutex> lock(g_ipc_mu);
    if (g_client_fd < 0) return;
    waycomp_ipc_header_t hdr{};
    hdr.magic = WAYCOMP_IPC_MAGIC;
    hdr.version = WAYCOMP_IPC_VERSION;
    hdr.type = static_cast<uint16_t>(type);
    hdr.payload_size = size;
    hdr.fd_count = 0;
    hdr.seq = g_seq++;
    waycomp_ipc_send_msg(g_client_fd, &hdr, payload, nullptr, 0);
}

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeInitSurfaceControl(
        JNIEnv *env, jobject /*thiz*/, jobject surfaceControl) {
    return waycomp_presenter_init(env, surfaceControl) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeDestroySurfaceControl(
        JNIEnv * /*env*/, jobject /*thiz*/) {
    waycomp_presenter_release();
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeSendOutputConfig(
        JNIEnv * /*env*/, jobject /*thiz*/,
        jint widthPx, jint heightPx, jint physWmm, jint physHmm,
        jint refreshMhz, jint scale120, jint transform) {
    waycomp_msg_output_config_t cfg{};
    cfg.width_px = static_cast<uint32_t>(widthPx);
    cfg.height_px = static_cast<uint32_t>(heightPx);
    cfg.physical_width_mm = static_cast<uint32_t>(physWmm);
    cfg.physical_height_mm = static_cast<uint32_t>(physHmm);
    cfg.refresh_mhz = static_cast<uint32_t>(refreshMhz);
    cfg.scale_120 = static_cast<uint32_t>(scale120);
    cfg.transform = static_cast<uint32_t>(transform);
    send_ipc_packet(WAYCOMP_MSG_OUTPUT_CONFIG, &cfg, sizeof(cfg));
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeSendTouchEvent(
        JNIEnv * /*env*/, jobject /*thiz*/,
        jint timeMs, jint op, jint slotId, jdouble x, jdouble y, jfloat pressure) {
    waycomp_msg_input_touch_t ev{};
    ev.time_ms = static_cast<uint32_t>(timeMs);
    ev.op = static_cast<uint32_t>(op);
    ev.slot_id = slotId;
    ev.x = x;
    ev.y = y;
    ev.pressure = pressure;
    send_ipc_packet(WAYCOMP_MSG_INPUT_TOUCH, &ev, sizeof(ev));
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeSendPointerEvent(
        JNIEnv * /*env*/, jobject /*thiz*/,
        jint timeMs, jint op, jdouble xOrDx, jdouble yOrDy, jint buttonOrAxis, jint state) {
    waycomp_msg_input_pointer_t ev{};
    ev.time_ms = static_cast<uint32_t>(timeMs);
    ev.op = static_cast<uint32_t>(op);
    ev.x_or_dx = xOrDx;
    ev.y_or_dy = yOrDy;
    ev.button_or_axis = static_cast<uint32_t>(buttonOrAxis);
    ev.state = static_cast<uint32_t>(state);
    send_ipc_packet(WAYCOMP_MSG_INPUT_POINTER, &ev, sizeof(ev));
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeSendKeyEvent(
        JNIEnv * /*env*/, jobject /*thiz*/,
        jint timeMs, jint evdevKeycode, jint state, jint modifiers) {
    waycomp_msg_input_key_t ev{};
    ev.time_ms = static_cast<uint32_t>(timeMs);
    ev.evdev_keycode = static_cast<uint32_t>(evdevKeycode);
    ev.state = static_cast<uint32_t>(state);
    ev.modifiers = static_cast<uint32_t>(modifiers);
    send_ipc_packet(WAYCOMP_MSG_INPUT_KEY, &ev, sizeof(ev));
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompSurfaceView_nativeSendVsyncTick(
        JNIEnv * /*env*/, jobject /*thiz*/,
        jlong vsyncTimeNs, jlong periodNs, jlong frameSeq) {
    waycomp_msg_vsync_tick_t tick{};
    tick.vsync_time_ns = static_cast<uint64_t>(vsyncTimeNs);
    tick.period_ns = static_cast<uint64_t>(periodNs);
    tick.frame_seq = static_cast<uint64_t>(frameSeq);
    send_ipc_packet(WAYCOMP_MSG_VSYNC_TICK, &tick, sizeof(tick));
}

JNIEXPORT void JNICALL
Java_com_termux_waycomp_WaycompService_nativeAttachIpcFd(
        JNIEnv * /*env*/, jobject /*thiz*/, jint sockFd) {
    {
        std::lock_guard<std::mutex> lock(g_ipc_mu);
        if (g_client_fd >= 0) close(g_client_fd);
        g_client_fd = sockFd;
    }

    waycomp_ipc_header_t hdr{};
    uint8_t payload[WAYCOMP_MAX_PAYLOAD_BYTES];
    int fds[WAYCOMP_MAX_FDS_PER_MSG];
    size_t fd_count = 0;

    while (waycomp_ipc_recv_msg(sockFd, &hdr, payload, sizeof(payload),
                                fds, WAYCOMP_MAX_FDS_PER_MSG, &fd_count) == 0) {
        if (hdr.type == WAYCOMP_MSG_AHB_REGISTER &&
            hdr.payload_size == sizeof(waycomp_msg_ahb_register_t)) {
            waycomp_msg_ahb_register_t reg{};
            std::memcpy(&reg, payload, sizeof(reg));
            waycomp_presenter_register_ahb(sockFd, reg);
            for (size_t i = 0; i < fd_count; i++) close(fds[i]);
        } else if (hdr.type == WAYCOMP_MSG_FRAME_COMMIT &&
                   hdr.payload_size == sizeof(waycomp_msg_frame_commit_t)) {
            waycomp_msg_frame_commit_t commit{};
            std::memcpy(&commit, payload, sizeof(commit));
            int fence_fd = (fd_count > 0) ? fds[0] : -1;
            waycomp_presenter_commit(commit, fence_fd);
            for (size_t i = 1; i < fd_count; i++) close(fds[i]);
        } else {
            for (size_t i = 0; i < fd_count; i++) close(fds[i]);
        }
    }
}

} /* extern "C" */
