#include "GpuInfo.h"

#include <dlfcn.h>

#include <QVariantMap>

#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

GpuInfo::GpuInfo(QObject *parent) : QObject(parent) {
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        m_error = tr("Vulkan is not installed (libvulkan.so.1 not found).");
        return;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    auto create = gipa ? reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance")) : nullptr;
    if (!create) {
        m_error = tr("The Vulkan loader is unusable.");
        dlclose(lib);
        return;
    }
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "uc2-launcher";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (create(&ci, nullptr, &inst) != VK_SUCCESS) {
        m_error = tr("No Vulkan driver could be started.");
        dlclose(lib);
        return;
    }
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    uint32_t n = 0;
    if (enumerate && props && enumerate(inst, &n, nullptr) == VK_SUCCESS && n) {
        std::vector<VkPhysicalDevice> devs(n);
        enumerate(inst, &n, devs.data());
        for (VkPhysicalDevice d : devs) {
            VkPhysicalDeviceProperties p{};
            props(d, &p);
            QString type;
            switch (p.deviceType) {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: type = "discrete"; break;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: type = "integrated"; break;
                case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: type = "virtual"; break;
                case VK_PHYSICAL_DEVICE_TYPE_CPU: type = "cpu"; break;
                default: type = "other";
            }
            const VkSampleCountFlags s =
                p.limits.framebufferColorSampleCounts & p.limits.framebufferDepthSampleCounts;
            int msaa = 1;
            for (int c : {16, 8, 4, 2})
                if (s & VkSampleCountFlags(c)) {
                    msaa = c;
                    break;
                }
            QVariantMap g;
            g["name"] = QString::fromUtf8(p.deviceName);
            g["type"] = type;
            g["apiVersion"] = QString("%1.%2.%3")
                                  .arg(VK_API_VERSION_MAJOR(p.apiVersion))
                                  .arg(VK_API_VERSION_MINOR(p.apiVersion))
                                  .arg(VK_API_VERSION_PATCH(p.apiVersion));
            g["maxMsaa"] = msaa;
            g["vulkan11"] = p.apiVersion >= VK_API_VERSION_1_1;
            m_gpus << g;
        }
    }
    if (m_gpus.isEmpty()) m_error = tr("No Vulkan GPU was found.");
    if (destroy) destroy(inst, nullptr);
    dlclose(lib);
}
