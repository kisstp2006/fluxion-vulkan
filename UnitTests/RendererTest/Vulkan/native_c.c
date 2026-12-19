/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* The C API from C: tables filled from a stand-in vkGetInstanceProcAddr, the
   version and list helpers against known values, and, where this machine
   has one, the real loader as far as a device. */
#include "fluxion_test.h"
#include "fluxion_vulkan.h"

#include <string.h>

static void VKAPI_PTR stand_in(void) {}
static const char *refuse;
static int device_asks, own_asks;

static PFN_vkVoidFunction VKAPI_PTR own_gdpa(VkDevice device, const char *name) {
    (void)device;
    own_asks++;
    if (refuse && strcmp(name, refuse) == 0) return NULL;
    return stand_in;
}

static PFN_vkVoidFunction VKAPI_PTR gipa(VkInstance instance, const char *name) {
    (void)instance;
    if (refuse && strcmp(name, refuse) == 0) return NULL;
    return stand_in;
}

static PFN_vkVoidFunction VKAPI_PTR gdpa(VkDevice device, const char *name) {
    (void)device;
    device_asks++;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)own_gdpa;
    if (refuse && strcmp(name, refuse) == 0) return NULL;
    return stand_in;
}

static int printed(uint32_t v, const char *want, size_t (*fmt)(uint32_t, char *, size_t)) {
    char buf[64];
    return fmt(v, buf, sizeof buf) == strlen(want) && strcmp(buf, want) == 0;
}

static size_t nvidia(uint32_t v, char *out, size_t cap) { return fx_vk_driver_version_format(0x10DE, v, out, cap); }

int main(void) {
    FX_CHECK(fx_vk_abi_version() == FX_VK_ABI_VERSION);
    FX_CHECK(strcmp(fx_vk_command_name(FX_VK_SCOPE_GLOBAL, 0), "vkCreateInstance") == 0);
    FX_CHECK(fx_vk_command_name(FX_VK_SCOPE_DEVICE, FX_VK_DEVICE_COUNT) == NULL);
    FX_CHECK(fx_vk_command_name(7, 0) == NULL);
    FX_CHECK(fx_vk_candidate(0) != NULL);

    fx_vk_global g;
    fx_dyn_report report;
    FX_CHECK(fx_vk_load_global(&g, gipa, &report) == VK_SUCCESS && report.loaded == FX_VK_GLOBAL_COUNT);
    FX_CHECK((PFN_vkVoidFunction)g.createInstance == stand_in);
    fx_vk_instance in;
    FX_CHECK(fx_vk_load_instance(&in, gipa, (VkInstance)(uintptr_t)1, &report) == VK_SUCCESS);

    /* A device's commands come from its own look-up, except those the loader
     * has to see. */
    fx_vk_device d;
    device_asks = own_asks = 0;
    FX_CHECK(fx_vk_load_device(&d, gdpa, (VkDevice)(uintptr_t)1, &report) == VK_SUCCESS);
    FX_CHECK(report.loaded == FX_VK_DEVICE_COUNT && (PFN_vkVoidFunction)d.cmdDraw == stand_in);
    FX_CHECK(device_asks == 1 + 10 && own_asks == FX_VK_DEVICE_COUNT - 10);

    /* An optional command absent: NULL, and still a success. */
    refuse = "vkCmdBeginRendering";
    FX_CHECK(fx_vk_load_device(&d, gdpa, (VkDevice)(uintptr_t)1, &report) == VK_SUCCESS);
    FX_CHECK(d.cmdBeginRendering == (PFN_vkCmdBeginRendering)stand_in || d.cmdBeginRendering == NULL);
    /* A required one: named. */
    refuse = "vkCmdDraw";
    FX_CHECK(fx_vk_load_device(&d, gdpa, (VkDevice)(uintptr_t)1, &report) == VK_ERROR_INITIALIZATION_FAILED);
    FX_CHECK(strcmp(fx_vk_command_name(FX_VK_SCOPE_DEVICE, report.first_missing), "vkCmdDraw") == 0);
    refuse = NULL;

    FX_CHECK(printed(VK_MAKE_API_VERSION(0, 1, 3, 280), "1.3.280", fx_vk_version_format));
    FX_CHECK(printed(VK_MAKE_API_VERSION(1, 1, 0, 0), "variant 1 1.0.0", fx_vk_version_format));
    FX_CHECK(printed(551u << 22 | 61u << 14 | 0u << 6, "551.61.0.0", nvidia));
    char small[4];
    FX_CHECK(fx_vk_version_format(VK_MAKE_API_VERSION(0, 1, 3, 280), small, sizeof small) == 7 && strcmp(small, "1.3") == 0);
    FX_CHECK(strcmp(fx_vk_result_name(VK_ERROR_DEVICE_LOST), "VK_ERROR_DEVICE_LOST") == 0);
    FX_CHECK(fx_vk_result_name((VkResult)12345) == NULL);

    VkExtensionProperties ext[2];
    memset(ext, 0, sizeof ext);
    strcpy(ext[0].extensionName, "VK_KHR_swapchain");
    strcpy(ext[1].extensionName, "VK_EXT_debug_utils");
    FX_CHECK(fx_vk_has_extension(ext, 2, "VK_KHR_swapchain") && !fx_vk_has_extension(ext, 2, "VK_KHR"));
    const char *wanted[] = {"VK_KHR_swapchain", "VK_KHR_maintenance4", "VK_EXT_debug_utils"};
    FX_CHECK(strcmp(fx_vk_first_missing(ext, 2, wanted, 3), "VK_KHR_maintenance4") == 0);
    const char *into[3];
    FX_CHECK(fx_vk_supported(ext, 2, wanted, 3, into) == 2 && into[1] == wanted[2]);

    VkQueueFamilyProperties fam[3];
    memset(fam, 0, sizeof fam);
    fam[0].queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, fam[0].queueCount = 1;
    fam[1].queueFlags = VK_QUEUE_COMPUTE_BIT, fam[1].queueCount = 1;
    fam[2].queueFlags = VK_QUEUE_TRANSFER_BIT, fam[2].queueCount = 1;
    FX_CHECK(fx_vk_queue_family(fam, 3, VK_QUEUE_GRAPHICS_BIT) == 0);
    FX_CHECK(fx_vk_queue_family(fam, 3, VK_QUEUE_COMPUTE_BIT) == 1);
    FX_CHECK(fx_vk_queue_family(fam, 3, VK_QUEUE_TRANSFER_BIT) == 2);
    FX_CHECK(fx_vk_queue_family(fam, 3, VK_QUEUE_SPARSE_BINDING_BIT) == UINT32_MAX);

    /* The copy, at sizes either side of where it starts streaming and at an
     * odd offset. */
    static unsigned char from[(1u << 20) + 77], to[(1u << 20) + 77];
    for (size_t i = 0; i < sizeof from; i++) from[i] = (unsigned char)(i * 131 + (i >> 9));
    fx_vk_copy_to_mapped(to + 3, from + 5, sizeof from - 8);
    FX_CHECK(memcmp(to + 3, from + 5, sizeof from - 8) == 0);
    memset(to, 0, sizeof to);
    fx_vk_copy_to_mapped(to, from, 1000);
    FX_CHECK(memcmp(to, from, 1000) == 0 && to[1000] == 0);

    /* The real thing, where there is one. */
    fx_vk_loader vk;
    if (fx_vk_open(&vk) == VK_SUCCESS) {
        FX_REQUIRE(fx_vk_load_global(&g, vk.get_instance_proc_addr, NULL) == VK_SUCCESS);
        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "fluxion-vulkan-tests", 0, NULL, 0, VK_API_VERSION_1_0};
        VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
        VkInstance instance;
        if (g.createInstance(&info, NULL, &instance) == VK_SUCCESS) {
            FX_CHECK(fx_vk_load_instance(&in, vk.get_instance_proc_addr, instance, NULL) == VK_SUCCESS);
            uint32_t n = 1;
            VkPhysicalDevice gpu;
            VkResult r = in.enumeratePhysicalDevices(instance, &n, &gpu);
            if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && n) {
                VkPhysicalDeviceProperties p;
                in.getPhysicalDeviceProperties(gpu, &p);
                char version[32], driver[32];
                fx_vk_version_format(p.apiVersion, version, sizeof version);
                fx_vk_driver_version_format(p.vendorID, p.driverVersion, driver, sizeof driver);
                printf("%s: Vulkan %s, driver %s (loader %s)\n", p.deviceName, version, driver, vk.name);
                VkQueueFamilyProperties families[16];
                uint32_t count = 16;
                in.getPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
                uint32_t family = fx_vk_queue_family(families, count, VK_QUEUE_GRAPHICS_BIT);
                float priority = 1;
                VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &priority};
                VkDeviceCreateInfo dinfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, 0, NULL, NULL};
                VkDevice device;
                if (family != UINT32_MAX && in.createDevice(gpu, &dinfo, NULL, &device) == VK_SUCCESS) {
                    FX_CHECK(fx_vk_load_device(&d, in.getDeviceProcAddr, device, &report) == VK_SUCCESS);
                    VkQueue queue;
                    d.getDeviceQueue(device, family, 0, &queue);
                    FX_CHECK(queue != VK_NULL_HANDLE && d.deviceWaitIdle(device) == VK_SUCCESS);
                    d.destroyDevice(device, NULL);
                }
            }
            in.destroyInstance(instance, NULL);
        }
        fx_vk_close(&vk);
        FX_CHECK(vk.library == NULL);
    }
    return fx_test_result("fluxion_vulkan C API");
}
