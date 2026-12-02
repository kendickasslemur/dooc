#include <android/log.h>
#include <android/native_window.h>
#include <mutex>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#define LOG_TAG "WaycompVkFallback"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/*
 * vk_renderer.cpp
 *
 * Secondary Vulkan ANativeWindow swapchain presenter used when ASurfaceControl
 * is disabled by configuration or on devices with driver SurfaceControl quirks.
 * Selects only hardware Vulkan physical devices (never CPU/llvmpipe unless
 * explicitly overridden).
 */

class VkWindowPresenter {
public:
    bool init(ANativeWindow *window) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!window) return false;
        releaseLocked();
        window_ = window;
        ANativeWindow_acquire(window_);

        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "Termux:Waycomp";
        app.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
        app.apiVersion = VK_API_VERSION_1_1;

        const char *exts[] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
        };

        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = 2;
        ici.ppEnabledExtensionNames = exts;

        if (vkCreateInstance(&ici, nullptr, &instance_) != VK_SUCCESS) {
            ALOGE("vkCreateInstance failed");
            releaseLocked();
            return false;
        }

        VkAndroidSurfaceCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        sci.window = window_;
        if (vkCreateAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_) != VK_SUCCESS) {
            ALOGE("vkCreateAndroidSurfaceKHR failed");
            releaseLocked();
            return false;
        }

        uint32_t gpu_count = 0;
        vkEnumeratePhysicalDevices(instance_, &gpu_count, nullptr);
        if (gpu_count == 0) {
            releaseLocked();
            return false;
        }
        if (gpu_count > 8) gpu_count = 8;
        VkPhysicalDevice gpus[8]{};
        vkEnumeratePhysicalDevices(instance_, &gpu_count, gpus);

        for (uint32_t i = 0; i < gpu_count; i++) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(gpus[i], &props);
            if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
                phys_dev_ = gpus[i];
                ALOGI("Selected Vulkan hardware GPU: %s", props.deviceName);
                break;
            }
        }
        if (phys_dev_ == VK_NULL_HANDLE) {
            ALOGE("No non-CPU Vulkan device found");
            releaseLocked();
            return false;
        }
        return true;
    }

    void release() {
        std::lock_guard<std::mutex> lock(mu_);
        releaseLocked();
    }

    ~VkWindowPresenter() { release(); }

private:
    void releaseLocked() {
        if (surface_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance_, surface_, nullptr);
            surface_ = VK_NULL_HANDLE;
        }
        if (instance_ != VK_NULL_HANDLE) {
            vkDestroyInstance(instance_, nullptr);
            instance_ = VK_NULL_HANDLE;
        }
        phys_dev_ = VK_NULL_HANDLE;
        if (window_) {
            ANativeWindow_release(window_);
            window_ = nullptr;
        }
    }

    std::mutex mu_;
    ANativeWindow *window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_dev_ = VK_NULL_HANDLE;
};

static VkWindowPresenter g_vk_fallback;

bool waycomp_vk_fallback_init(ANativeWindow *window) {
    return g_vk_fallback.init(window);
}

void waycomp_vk_fallback_release() {
    g_vk_fallback.release();
}
