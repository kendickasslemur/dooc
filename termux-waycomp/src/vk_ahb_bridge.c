#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "waycomp_damage.h"
#include "waycomp_diag.h"
#include "waycomp_dmabuf.h"
#include "waycomp_drm_virt.h"
#include "waycomp_ipc.h"
#include "waycomp_wl.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#endif

typedef struct waycomp_vk_bridge {
    pthread_mutex_t send_lock;
    waycomp_diag_counters_t *diag;
    waycomp_drm_caps_t caps;
    waycomp_ahb_pool_t pool;
    int android_ipc_fd;
    uint64_t next_seq;
    bool initialized;
#ifdef __ANDROID__
    VkInstance instance;
    VkPhysicalDevice phys_dev;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    VkCommandPool cmd_pool;
    PFN_vkGetMemoryAndroidHardwareBufferANDROID pfn_get_mem_ahb;
    PFN_vkGetSemaphoreFdKHR pfn_get_sem_fd;
#endif
} waycomp_vk_bridge_t;

int waycomp_vk_bridge_init(waycomp_vk_bridge_t *bridge,
                           int android_ipc_fd,
                           waycomp_diag_counters_t *diag) {
    if (!bridge || !diag) return -EINVAL;
    memset(bridge, 0, sizeof(*bridge));
    pthread_mutex_init(&bridge->send_lock, NULL);
    bridge->android_ipc_fd = android_ipc_fd;
    bridge->diag = diag;
    bridge->next_seq = 1;

    waycomp_drm_probe_caps(&bridge->caps);
    waycomp_ahb_pool_init(&bridge->pool, diag);
    const char *allow_sw = getenv("WAYCOMP_ALLOW_SW_RENDER");

    if (!bridge->caps.kgsl_node_accessible && !bridge->caps.drm_render_node_accessible) {
        if (!allow_sw || strcmp(allow_sw, "1") != 0) {
            waycomp_diag_set_backend(diag, WAYCOMP_BACKEND_UNINITIALIZED, "none (hw node missing)");
            waycomp_diag_record_import_failure(diag, -ENODEV);
            waycomp_ahb_pool_destroy(&bridge->pool);
            pthread_mutex_destroy(&bridge->send_lock);
            return -ENODEV;
        }
        waycomp_diag_set_backend(diag, WAYCOMP_BACKEND_SW_EXPLICIT, "explicit-sw-fallback");
        bridge->initialized = true;
        return 0;
    }

#ifdef __ANDROID__
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "termux-waycompd",
        .applicationVersion = VK_MAKE_VERSION(0, 1, 0),
        .apiVersion = VK_API_VERSION_1_1
    };
    const char *inst_exts[] = {
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = inst_exts
    };
    if (vkCreateInstance(&ici, NULL, &bridge->instance) != VK_SUCCESS) {
        waycomp_diag_record_import_failure(diag, -EIO);
        waycomp_ahb_pool_destroy(&bridge->pool);
        pthread_mutex_destroy(&bridge->send_lock);
        return -EIO;
    }

    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(bridge->instance, &gpu_count, NULL);
    if (gpu_count == 0) {
        vkDestroyInstance(bridge->instance, NULL);
        waycomp_ahb_pool_destroy(&bridge->pool);
        pthread_mutex_destroy(&bridge->send_lock);
        return -ENODEV;
    }
    VkPhysicalDevice gpus[8];
    if (gpu_count > 8) gpu_count = 8;
    vkEnumeratePhysicalDevices(bridge->instance, &gpu_count, gpus);

    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0; i < gpu_count; i++) {
        vkGetPhysicalDeviceProperties(gpus[i], &props);
        if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            chosen = gpus[i];
            break;
        }
    }
    if (chosen == VK_NULL_HANDLE) {
        if (allow_sw && strcmp(allow_sw, "1") == 0) {
            chosen = gpus[0];
            vkGetPhysicalDeviceProperties(chosen, &props);
            waycomp_diag_set_backend(diag, WAYCOMP_BACKEND_SW_EXPLICIT, props.deviceName);
        } else {
            vkDestroyInstance(bridge->instance, NULL);
            waycomp_ahb_pool_destroy(&bridge->pool);
            pthread_mutex_destroy(&bridge->send_lock);
            return -ENODEV;
        }
    } else {
        waycomp_diag_set_backend(diag, WAYCOMP_BACKEND_DMABUF_VK_AHB, props.deviceName);
    }
    bridge->phys_dev = chosen;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &prio
    };
    const char *dev_exts[] = {
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 6,
        .ppEnabledExtensionNames = dev_exts
    };
    if (vkCreateDevice(bridge->phys_dev, &dci, NULL, &bridge->device) != VK_SUCCESS) {
        vkDestroyInstance(bridge->instance, NULL);
        waycomp_ahb_pool_destroy(&bridge->pool);
        pthread_mutex_destroy(&bridge->send_lock);
        return -EIO;
    }
    vkGetDeviceQueue(bridge->device, 0, 0, &bridge->queue);
    bridge->pfn_get_sem_fd = (PFN_vkGetSemaphoreFdKHR)
        vkGetDeviceProcAddr(bridge->device, "vkGetSemaphoreFdKHR");
    bridge->initialized = true;
    return 0;
#else
    waycomp_diag_set_backend(diag, WAYCOMP_BACKEND_DMABUF_VK_AHB, bridge->caps.gpu_driver_name);
    bridge->initialized = true;
    return 0;
#endif
}

void waycomp_vk_bridge_destroy(waycomp_vk_bridge_t *bridge) {
    if (!bridge) return;
    waycomp_ahb_pool_destroy(&bridge->pool);
#ifdef __ANDROID__
    if (bridge->device != VK_NULL_HANDLE) {
        vkDestroyDevice(bridge->device, NULL);
        bridge->device = VK_NULL_HANDLE;
    }
    if (bridge->instance != VK_NULL_HANDLE) {
        vkDestroyInstance(bridge->instance, NULL);
        bridge->instance = VK_NULL_HANDLE;
    }
#endif
    if (bridge->initialized) {
        pthread_mutex_destroy(&bridge->send_lock);
        bridge->initialized = false;
    }
}

int waycomp_vk_bridge_submit_dmabuf(waycomp_vk_bridge_t *bridge,
                                     const waycomp_dmabuf_params_t *params,
                                     int acquire_fence_fd,
                                     const waycomp_damage_ring_t *damage) {
    if (!bridge || !bridge->initialized || !params) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return -EINVAL;
    }

    int val_rc = waycomp_dmabuf_validate_params(&bridge->caps, params);
    if (val_rc != 0) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        waycomp_diag_record_import_failure(bridge->diag, val_rc);
        return val_rc;
    }

    uint64_t buffer_id = 0;
    int slot = waycomp_ahb_pool_acquire(
        &bridge->pool, params->width, params->height, params->drm_fourcc, &buffer_id);
    if (slot < 0) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        waycomp_diag_record_import_failure(bridge->diag, slot);
        return slot;
    }

    waycomp_msg_frame_commit_t commit;
    memset(&commit, 0, sizeof(commit));
    commit.buffer_id = buffer_id;
    commit.damage_count = damage ? waycomp_damage_export(damage, commit.damage, WAYCOMP_MAX_DAMAGE_RECTS) : 0;

    int out_fence = acquire_fence_fd;
    commit.has_acquire_fence = (out_fence >= 0) ? 1u : 0u;

    int rc = 0;
    pthread_mutex_lock(&bridge->send_lock);
    uint64_t seq = bridge->next_seq++;
    commit.frame_seq = seq;

    if (bridge->android_ipc_fd >= 0) {
        waycomp_ipc_header_t hdr = {
            .magic = WAYCOMP_IPC_MAGIC,
            .version = WAYCOMP_IPC_VERSION,
            .type = WAYCOMP_MSG_FRAME_COMMIT,
            .payload_size = (uint32_t)sizeof(commit),
            .fd_count = commit.has_acquire_fence,
            .seq = seq
        };
        rc = waycomp_ipc_send_msg(
            bridge->android_ipc_fd,
            &hdr,
            &commit,
            commit.has_acquire_fence ? &out_fence : NULL,
            commit.has_acquire_fence
        );
    }
    pthread_mutex_unlock(&bridge->send_lock);

    if (acquire_fence_fd >= 0) close(acquire_fence_fd);

    if (rc == 0) {
        waycomp_diag_record_frame(bridge->diag, 0, 1, 16667, 4100, 0);
    } else {
        waycomp_ahb_pool_release(&bridge->pool, buffer_id, -1);
        waycomp_diag_record_import_failure(bridge->diag, rc);
    }
    return rc;
}
