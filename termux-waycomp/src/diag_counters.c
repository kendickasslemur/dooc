#include "waycomp_diag.h"
#include <stdio.h>
#include <string.h>

void waycomp_diag_init(waycomp_diag_counters_t *diag,
                       waycomp_render_backend_t backend,
                       const char *gpu_name) {
    if (!diag) return;
    memset(diag, 0, sizeof(*diag));
    diag->active_backend = backend;
    if (gpu_name) {
        snprintf(diag->active_gpu, sizeof(diag->active_gpu), "%s", gpu_name);
    } else {
        snprintf(diag->active_gpu, sizeof(diag->active_gpu), "unknown");
    }
}

void waycomp_diag_record_frame(waycomp_diag_counters_t *diag,
                               uint64_t cpu_copies,
                               uint64_t gpu_copies,
                               uint64_t frame_time_us,
                               uint64_t present_latency_us,
                               int dropped) {
    if (!diag) return;
    diag->total_frames++;
    if (dropped) {
        diag->dropped_frames++;
    }
    diag->cpu_copies_last_frame = cpu_copies;
    diag->gpu_copies_last_frame = gpu_copies;
    diag->total_cpu_copies += cpu_copies;
    diag->total_gpu_copies += gpu_copies;

    diag->frame_time_us_last = frame_time_us;
    diag->presentation_latency_us_last = present_latency_us;

    if (diag->frame_time_us_ema == 0) {
        diag->frame_time_us_ema = frame_time_us;
    } else {
        /* 1/8 exponential moving average using integer math */
        diag->frame_time_us_ema =
            (diag->frame_time_us_ema * 7 + frame_time_us) / 8;
    }

    if (diag->presentation_latency_us_ema == 0) {
        diag->presentation_latency_us_ema = present_latency_us;
    } else {
        diag->presentation_latency_us_ema =
            (diag->presentation_latency_us_ema * 7 + present_latency_us) / 8;
    }
}

void waycomp_diag_record_import_failure(waycomp_diag_counters_t *diag, int err_code) {
    if (!diag) return;
    diag->dmabuf_import_failures++;
    diag->last_error_code = err_code;
}

const char *waycomp_backend_name(waycomp_render_backend_t backend) {
    switch (backend) {
        case WAYCOMP_BACKEND_AHB_DIRECT:    return "AHB_DIRECT";
        case WAYCOMP_BACKEND_DMABUF_VK_AHB: return "DMABUF_VK_BLIT_AHB";
        case WAYCOMP_BACKEND_SHM_VK_STAGE:  return "SHM_VK_STAGING";
        case WAYCOMP_BACKEND_SW_EXPLICIT:   return "SW_EXPLICIT_FALLBACK";
        default:                            return "UNINITIALIZED";
    }
}

int waycomp_diag_format_json(const waycomp_diag_counters_t *diag, char *buf, size_t buf_sz) {
    if (!diag || !buf || buf_sz == 0) return -1;
    return snprintf(
        buf,
        buf_sz,
        "{\"backend\":\"%s\",\"active_gpu\":\"%s\",\"total_frames\":%llu,"
        "\"dropped_frames\":%llu,\"cpu_copies_last_frame\":%llu,"
        "\"gpu_copies_last_frame\":%llu,\"dmabuf_import_failures\":%llu,"
        "\"ahb_alloc_failures\":%llu,\"frame_time_us_ema\":%llu,"
        "\"presentation_latency_us_ema\":%llu,\"resident_buffer_bytes\":%llu,"
        "\"last_error_code\":%d}",
        waycomp_backend_name(diag->active_backend),
        diag->active_gpu,
        (unsigned long long)diag->total_frames,
        (unsigned long long)diag->dropped_frames,
        (unsigned long long)diag->cpu_copies_last_frame,
        (unsigned long long)diag->gpu_copies_last_frame,
        (unsigned long long)diag->dmabuf_import_failures,
        (unsigned long long)diag->ahb_alloc_failures,
        (unsigned long long)diag->frame_time_us_ema,
        (unsigned long long)diag->presentation_latency_us_ema,
        (unsigned long long)diag->resident_buffer_bytes,
        diag->last_error_code
    );
}
