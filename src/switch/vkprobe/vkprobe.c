// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-vkprobe: Vulkan capability probe on NXVK (ROADMAP M1). Creates a Vulkan instance on the statically linked NXVK ICD,
// enumerates the physical device, reports the four capabilities the renderer plan relies on (dynamic rendering,
// synchronization2, push descriptors, sampler anisotropy), opens a device with them, then waits for PLUS and exits to
// hbmenu. Output goes to the console and to sdmc:/switch/ngb-vkprobe.log, one "VK_CAP <name>=<ok|missing> (<detail>)"
// line per capability and "VK_CAPS all_ok=<0|1>", the format of ngb::present::format_vk_caps (ADR 0024).
// CI only compiles and links this file (.github/workflows/nxvk.yml, job vkprobe-nro); results come from a console run by the founder.
// No game code or data.
#define VK_NO_PROTOTYPES
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <vulkan/vulkan.h>

// NXVK has no Vulkan loader on Horizon: the ICD is linked in and this is its entry point (nxvk.pc forces it in with -u).
extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char* name);

static FILE* g_log;

static void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    if (g_log) {
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    consoleUpdate(NULL);
}

#define LOAD(inst, fn) PFN_vk##fn fn = (PFN_vk##fn)vk_icdGetInstanceProcAddr((inst), "vk" #fn)

static bool has_ext(const VkExtensionProperties* exts, uint32_t n, const char* name) {
    for (uint32_t i = 0; i < n; ++i)
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    return false;
}

static void cap(const char* name, bool ok, const char* detail) {
    say("VK_CAP %s=%s (%s)", name, ok ? "ok" : "missing", detail);
}

// Runs the probe; returns true when all four capabilities are usable and a device with them opened.
static bool probe(void) {
    // NVK reports no usable device on non-conformant hardware (the Tegra X1 is one) unless this is set; NXVK's
    // switch/README.md ("Calling") sets it in every app. Kept if the environment already has it.
    setenv("NVK_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
    LOAD(VK_NULL_HANDLE, CreateInstance);
    LOAD(VK_NULL_HANDLE, EnumerateInstanceVersion);
    if (!CreateInstance) {
        say("VK_INSTANCE_FAIL reason=no-vkCreateInstance");
        return false;
    }
    uint32_t loader_version = VK_API_VERSION_1_0;
    if (EnumerateInstanceVersion) EnumerateInstanceVersion(&loader_version);
    say("VK_INSTANCE_VERSION %u.%u.%u", VK_API_VERSION_MAJOR(loader_version), VK_API_VERSION_MINOR(loader_version),
        VK_API_VERSION_PATCH(loader_version));

    const VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ngb-vkprobe",
        .applicationVersion = 1,
        .pEngineName = "ngb-switch",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_3,
    };
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = CreateInstance(&ici, NULL, &inst);
    say("vkCreateInstance -> %d", (int)r);
    if (r != VK_SUCCESS) return false;

    bool all_ok = false;
    VkExtensionProperties* exts = NULL;
    LOAD(inst, DestroyInstance);
    LOAD(inst, EnumeratePhysicalDevices);
    LOAD(inst, GetPhysicalDeviceProperties);
    LOAD(inst, GetPhysicalDeviceFeatures2);
    LOAD(inst, EnumerateDeviceExtensionProperties);
    LOAD(inst, GetPhysicalDeviceQueueFamilyProperties);
    LOAD(inst, CreateDevice);
    LOAD(inst, GetDeviceProcAddr);
    if (!EnumeratePhysicalDevices || !GetPhysicalDeviceProperties || !GetPhysicalDeviceFeatures2 ||
        !EnumerateDeviceExtensionProperties || !GetPhysicalDeviceQueueFamilyProperties || !CreateDevice ||
        !GetDeviceProcAddr) {
        say("VK_DEVICE_FAIL reason=missing-instance-entrypoint");
        goto out;
    }

    uint32_t ndev = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    r = EnumeratePhysicalDevices(inst, &ndev, &phys);
    say("vkEnumeratePhysicalDevices -> %d count=%u", (int)r, ndev);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || ndev == 0) goto out;

    VkPhysicalDeviceProperties props;
    GetPhysicalDeviceProperties(phys, &props);
    const uint32_t api = props.apiVersion;
    say("VK_DEVICE name=\"%s\" api=%u.%u.%u driver=0x%x vendor=0x%x device=0x%x", props.deviceName,
        VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api), props.driverVersion,
        props.vendorID, props.deviceID);

    uint32_t next = 0;
    EnumerateDeviceExtensionProperties(phys, NULL, &next, NULL);
    exts = calloc(next ? next : 1, sizeof(*exts));
    if (!exts) goto out;
    EnumerateDeviceExtensionProperties(phys, NULL, &next, exts);
    say("VK_DEVICE_EXTENSIONS count=%u", next);

    const bool core13 = api >= VK_API_VERSION_1_3;
    const bool ext_dr = has_ext(exts, next, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    const bool ext_s2 = has_ext(exts, next, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    const bool ext_pd = has_ext(exts, next, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);

    // Query the feature bits through the 1.3 core struct when available, else through the extension structs.
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeaturesKHR fdr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
    VkPhysicalDeviceSynchronization2FeaturesKHR fs2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR, .pNext = &fdr};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = core13 ? (void*)&f13 : (void*)&fs2;
    GetPhysicalDeviceFeatures2(phys, &f2);
    const bool dr = core13 ? f13.dynamicRendering : (ext_dr && fdr.dynamicRendering);
    const bool s2 = core13 ? f13.synchronization2 : (ext_s2 && fs2.synchronization2);
    const bool aniso = f2.features.samplerAnisotropy && props.limits.maxSamplerAnisotropy >= 2.0f;

    char detail[96];
    cap("dynamic_rendering", dr, core13 ? "core 1.3" : (ext_dr ? "VK_KHR_dynamic_rendering" : "not reported"));
    cap("synchronization2", s2, core13 ? "core 1.3" : (ext_s2 ? "VK_KHR_synchronization2" : "not reported"));
    cap("push_descriptor", ext_pd, ext_pd ? VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME : "extension not reported");
    snprintf(detail, sizeof detail, "feature=%u max %.1fx", (unsigned)f2.features.samplerAnisotropy,
             (double)props.limits.maxSamplerAnisotropy);
    cap("anisotropy", aniso, detail);
    const bool caps_ok = dr && s2 && ext_pd && aniso;

    // Open a device with exactly those features on the first graphics queue family.
    uint32_t nq = 0;
    GetPhysicalDeviceQueueFamilyProperties(phys, &nq, NULL);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) nq = 8;
    GetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    uint32_t qfi = UINT32_MAX;
    for (uint32_t i = 0; i < nq && qfi == UINT32_MAX; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) qfi = i;
    if (qfi == UINT32_MAX || !caps_ok) {
        say("VK_DEVICE_SKIPPED reason=%s", qfi == UINT32_MAX ? "no-graphics-queue" : "capability-missing");
        goto report;
    }
    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                         .queueFamilyIndex = qfi, .queueCount = 1, .pQueuePriorities = &prio};
    const char* dev_exts[3];
    uint32_t ndev_exts = 0;
    dev_exts[ndev_exts++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (!core13) {
        dev_exts[ndev_exts++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
        dev_exts[ndev_exts++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
    }
    VkPhysicalDeviceVulkan13Features e13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
    VkPhysicalDeviceDynamicRenderingFeaturesKHR edr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR, .dynamicRendering = VK_TRUE};
    VkPhysicalDeviceSynchronization2FeaturesKHR es2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR, .pNext = &edr,
        .synchronization2 = VK_TRUE};
    VkPhysicalDeviceFeatures2 ef2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    ef2.pNext = core13 ? (void*)&e13 : (void*)&es2;
    ef2.features.samplerAnisotropy = VK_TRUE;
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &ef2,
                                    .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                                    .enabledExtensionCount = ndev_exts, .ppEnabledExtensionNames = dev_exts};
    VkDevice dev = VK_NULL_HANDLE;
    r = CreateDevice(phys, &dci, NULL, &dev);
    if (r != VK_SUCCESS) {
        say("VK_DEVICE_FAIL vkCreateDevice=%d", (int)r);
        goto report;
    }
    PFN_vkDestroyDevice DestroyDevice = (PFN_vkDestroyDevice)GetDeviceProcAddr(dev, "vkDestroyDevice");
    say("VK_DEVICE_OK queue_family=%u", qfi);
    all_ok = true;
    if (DestroyDevice) DestroyDevice(dev, NULL);

report:
    say("VK_CAPS all_ok=%d", (caps_ok && all_ok) ? 1 : 0);
    all_ok = caps_ok && all_ok;
out:
    free(exts);
    if (DestroyInstance) DestroyInstance(inst, NULL);
    return all_ok;
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    g_log = fopen("sdmc:/switch/ngb-vkprobe.log", "w");
    say("ngb-vkprobe 0.1.0 (NXVK)");
    const bool ok = probe();
    say("RESULT %s. Press PLUS to exit.", ok ? "PASS" : "FAIL");
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    if (g_log) fclose(g_log);
    consoleExit(NULL);
    return 0;
}
