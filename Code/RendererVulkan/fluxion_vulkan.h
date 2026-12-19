/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Fluxion Vulkan: finding Vulkan at run time, and turning its names into
 * function pointers. Vulkan is never linked against: the loader library is
 * opened by name and vkGetInstanceProcAddr is the one symbol looked up in it;
 * everything else comes out of that function, so a program on a machine with
 * no driver still starts.
 *
 *     fx_vk_loader vk;
 *     if (fx_vk_open(&vk) != VK_SUCCESS) return;     // no Vulkan here
 *     fx_vk_global g;
 *     fx_vk_load_global(&g, vk.get_instance_proc_addr, NULL);
 *     g.createInstance(&info, NULL, &instance);
 *     fx_vk_instance in;
 *     fx_vk_load_instance(&in, vk.get_instance_proc_addr, instance, NULL);
 *     ...
 *     fx_vk_device d;
 *     fx_vk_load_device(&d, in.getDeviceProcAddr, device, NULL);
 *
 * The types are Vulkan-Headers' own (vulkan_core.h, without prototypes). Link
 * fluxion_vulkan_static and fluxion_dyn_static, or the shared fluxion_vulkan. */
#ifndef FLUXION_VULKAN_H
#define FLUXION_VULKAN_H

#include <stddef.h>
#include <stdint.h>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "fluxion_basics.h"
#include "fluxion_dyn.h"

#define FX_VK_ABI_VERSION 1u

#if !defined(FX_VK_SHARED)
#define FX_VK_API
#elif defined(FX_VK_BUILD)
#define FX_VK_API FX_EXPORT
#else
#define FX_VK_API FX_IMPORT
#endif

#include "fluxion_vulkan_tables.h"

#ifdef __cplusplus
extern "C" {
#endif

FX_VK_API uint32_t fx_vk_abi_version(void);

/* ------------------------------------------------------------- the loader */

/* The Vulkan library, opened, and the one function everything comes from. */
typedef struct fx_vk_loader {
    fx_dyn_handle library;
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    const char *name; /* the candidate that opened, or the path given */
} fx_vk_loader;

/* Open the platform's Vulkan loader under whichever name it uses
 * (vulkan-1.dll; libvulkan.so.1; libvulkan.1.dylib, MoltenVK...).
 * VK_ERROR_INITIALIZATION_FAILED when none opens, VK_ERROR_INCOMPATIBLE_DRIVER
 * when one opens without vkGetInstanceProcAddr. */
FX_VK_API VkResult fx_vk_open(fx_vk_loader *out);
FX_VK_API VkResult fx_vk_open_path(const char *path, fx_vk_loader *out);
FX_VK_API void fx_vk_close(fx_vk_loader *loader);
/* The names fx_vk_open tries, in order, on this platform. */
FX_VK_API const char *fx_vk_candidate(size_t index);

/* ------------------------------------------------------------- the tables */

/* One command: its name, the older name a promoted command is also found
 * under, whether it may be absent, and whether the loader has to see it. */
typedef struct fx_vk_command {
    const char *name;
    const char *alias;
    uint32_t optional;
    uint32_t through_loader;
} fx_vk_command;

/* Fill a table. A missing required command makes it
 * VK_ERROR_INITIALIZATION_FAILED, named by report->first_missing; a missing
 * optional one is NULL. The global table is resolved against no instance. */
FX_VK_API VkResult fx_vk_load_global(fx_vk_global *table, PFN_vkGetInstanceProcAddr get, fx_dyn_report *report);
FX_VK_API VkResult fx_vk_load_instance(fx_vk_instance *table, PFN_vkGetInstanceProcAddr get, VkInstance instance,
                                       fx_dyn_report *report);
/* Device commands are asked of the device's own vkGetDeviceProcAddr, the
 * one the driver (or the first layer) answers with, so each name is looked up
 * once in the driver instead of first in the loader's list of every command.
 * The few the loader has to see (vkDestroyDevice, vkCreateSwapchainKHR, debug
 * utils) still come from get. */
FX_VK_API VkResult fx_vk_load_device(fx_vk_device *table, PFN_vkGetDeviceProcAddr get, VkDevice device,
                                     fx_dyn_report *report);

enum { FX_VK_SCOPE_GLOBAL = 0, FX_VK_SCOPE_INSTANCE = 1, FX_VK_SCOPE_DEVICE = 2 };

/* "vkCmdDraw" for a table index, NULL past the end; and the whole entry. */
FX_VK_API const char *fx_vk_command_name(uint32_t scope, size_t index);
FX_VK_API const fx_vk_command *fx_vk_commands(uint32_t scope, size_t *count);

/* ------------------------------------------------------------- versions */

/* "1.3.280" (with "variant 1 " first for a non-zero variant); the length,
 * written into out up to cap - 1 and NUL-terminated. */
FX_VK_API size_t fx_vk_version_format(uint32_t version, char *out, size_t cap);
/* A driver version in its vendor's packing: NVIDIA's 10.8.8.6 bits, Intel's
 * major.build on Windows, the API packing for the rest. */
FX_VK_API size_t fx_vk_driver_version_format(uint32_t vendor_id, uint32_t version, char *out, size_t cap);
/* "VK_ERROR_DEVICE_LOST", or NULL for a value with no name here. */
FX_VK_API const char *fx_vk_result_name(VkResult result);

/* ------------------------------------------------------------- memory */

/* Copy into mapped memory (a staging buffer, a host-visible heap, the BAR).
 * Past a few hundred KiB the stores bypass the caches, so the copy neither
 * reads the destination in first nor pushes everything else out of them; the
 * same as memcpy otherwise, and on targets without streaming stores. */
FX_VK_API void fx_vk_copy_to_mapped(void *mapped, const void *source, size_t size);

/* ------------------------------------------------------------- lists */

FX_VK_API int fx_vk_has_extension(const VkExtensionProperties *list, uint32_t count, const char *name);
FX_VK_API int fx_vk_has_layer(const VkLayerProperties *list, uint32_t count, const char *name);
/* The first of wanted that list lacks, or NULL when it has them all. */
FX_VK_API const char *fx_vk_first_missing(const VkExtensionProperties *list, uint32_t count, const char *const *wanted,
                                          uint32_t wanted_count);
/* Those of wanted that list has, in order, into into; how many. */
FX_VK_API uint32_t fx_vk_supported(const VkExtensionProperties *list, uint32_t count, const char *const *wanted,
                                   uint32_t wanted_count, const char **into);
/* What a family can do, transfer included where graphics or compute implies it. */
FX_VK_API VkQueueFlags fx_vk_queue_capabilities(const VkQueueFamilyProperties *family);
/* The family with every wanted capability and the fewest others: the
 * dedicated one when there is one. UINT32_MAX when none has them. */
FX_VK_API uint32_t fx_vk_queue_family(const VkQueueFamilyProperties *families, uint32_t count, VkQueueFlags wanted);

#ifdef __cplusplus
}
#endif

#endif
