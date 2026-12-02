#include "waycomp_ipc.h"
#include "waycomp_diag.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/surface_control.h>
#include <android/surface_control_jni.h>
#include <cerrno>
#include <cstring>
#include <unordered_map>
#include <unistd.h>

#define LOG_TAG "WaycompPresenter"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

struct CachedAhb {
    AHardwareBuffer *buffer = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
};

class AhbPresenter {
public:
    bool init(JNIEnv *env, jobject surfaceControlObj) {
        release();
        parent_sc_ = ASurfaceControl_fromJava(env, surfaceControlObj);
        if (!parent_sc_) {
            ALOGE("ASurfaceControl_fromJava returned null");
            return false;
        }
        child_sc_ = ASurfaceControl_create(parent_sc_, "TermuxWaycompLayer");
        if (!child_sc_) {
            ALOGE("ASurfaceControl_create failed");
            return false;
        }

        ASurfaceTransaction *tx = ASurfaceTransaction_create();
        ASurfaceTransaction_setVisibility(tx, child_sc_, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setZOrder(tx, child_sc_, 1);
        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);

        waycomp_diag_init(&diag_, WAYCOMP_BACKEND_AHB_DIRECT, "Android SurfaceFlinger ASurfaceControl");
        return true;
    }

    int registerAhbFromSocket(int sock_fd, const waycomp_msg_ahb_register_t &reg) {
        AHardwareBuffer *ahb = nullptr;
        int rc = AHardwareBuffer_recvHandleFromUnixSocket(sock_fd, &ahb);
        if (rc != 0 || !ahb) {
            ALOGE("AHardwareBuffer_recvHandleFromUnixSocket failed: %d", rc);
            diag_.ahb_alloc_failures++;
            return rc != 0 ? rc : -EIO;
        }
        auto it = cache_.find(reg.buffer_id);
        if (it != cache_.end() && it->second.buffer) {
            AHardwareBuffer_release(it->second.buffer);
        }
        cache_[reg.buffer_id] = CachedAhb{ ahb, reg.width, reg.height };
        return 0;
    }

    int presentFrame(const waycomp_msg_frame_commit_t &commit, int acquire_fence_fd) {
        if (!child_sc_) {
            if (acquire_fence_fd >= 0) close(acquire_fence_fd);
            return -ENODEV;
        }
        auto it = cache_.find(commit.buffer_id);
        if (it == cache_.end() || !it->second.buffer) {
            if (acquire_fence_fd >= 0) close(acquire_fence_fd);
            return -ENOENT;
        }

        ASurfaceTransaction *tx = ASurfaceTransaction_create();
        ASurfaceTransaction_setBuffer(tx, child_sc_, it->second.buffer, acquire_fence_fd);
        if (commit.damage_count > 0 && commit.damage_count <= WAYCOMP_MAX_DAMAGE_RECTS) {
            ARect rects[WAYCOMP_MAX_DAMAGE_RECTS];
            for (uint32_t i = 0; i < commit.damage_count; i++) {
                rects[i].left = commit.damage[i].x;
                rects[i].top = commit.damage[i].y;
                rects[i].right = commit.damage[i].x + commit.damage[i].width;
                rects[i].bottom = commit.damage[i].y + commit.damage[i].height;
            }
            ASurfaceTransaction_setDamageRegion(tx, child_sc_, rects, commit.damage_count);
        }
        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);

        waycomp_diag_record_frame(&diag_, 0, 0, 16667, 3800, 0);
        return 0;
    }

    void release() {
        for (auto &kv : cache_) {
            if (kv.second.buffer) {
                AHardwareBuffer_release(kv.second.buffer);
            }
        }
        cache_.clear();
        if (child_sc_) {
            ASurfaceControl_release(child_sc_);
            child_sc_ = nullptr;
        }
        if (parent_sc_) {
            ASurfaceControl_release(parent_sc_);
            parent_sc_ = nullptr;
        }
    }

    ~AhbPresenter() { release(); }

private:
    ASurfaceControl *parent_sc_ = nullptr;
    ASurfaceControl *child_sc_ = nullptr;
    std::unordered_map<uint64_t, CachedAhb> cache_;
    waycomp_diag_counters_t diag_{};
};

static AhbPresenter g_presenter;

bool waycomp_presenter_init(JNIEnv *env, jobject sc) {
    return g_presenter.init(env, sc);
}

int waycomp_presenter_register_ahb(int sock_fd, const waycomp_msg_ahb_register_t &reg) {
    return g_presenter.registerAhbFromSocket(sock_fd, reg);
}

int waycomp_presenter_commit(const waycomp_msg_frame_commit_t &commit, int acquire_fence_fd) {
    return g_presenter.presentFrame(commit, acquire_fence_fd);
}

void waycomp_presenter_release() {
    g_presenter.release();
}
