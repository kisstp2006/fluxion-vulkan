/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "fluxion_vulkan.h"

#include <string.h>

#include "fluxion_vulkan_tables.inc"

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define FX_VK_STREAM 1
#endif

_Static_assert(sizeof(fx_vk_global) == FX_VK_GLOBAL_COUNT * sizeof(PFN_vkVoidFunction), "one pointer per command");
_Static_assert(sizeof(fx_vk_instance) == FX_VK_INSTANCE_COUNT * sizeof(PFN_vkVoidFunction), "one pointer per command");
_Static_assert(sizeof(fx_vk_device) == FX_VK_DEVICE_COUNT * sizeof(PFN_vkVoidFunction), "one pointer per command");

FX_VK_API uint32_t fx_vk_abi_version(void) { return FX_VK_ABI_VERSION; }

/* ------------------------------------------------------------- the loader */

#if FX_PLATFORM_WINDOWS
static const char *const candidates[] = {"vulkan-1.dll"};
#elif FX_PLATFORM_APPLE
static const char *const candidates[] = {"libvulkan.dylib", "libvulkan.1.dylib", "libMoltenVK.dylib",
                                         "vulkan.framework/vulkan", "MoltenVK.framework/MoltenVK",
                                         "/usr/local/lib/libvulkan.dylib"};
#elif FX_PLATFORM_ANDROID
static const char *const candidates[] = {"libvulkan.so"};
#else
static const char *const candidates[] = {"libvulkan.so.1", "libvulkan.so"};
#endif
#define CANDIDATES (sizeof candidates / sizeof candidates[0])

FX_VK_API const char *fx_vk_candidate(size_t index) { return index < CANDIDATES ? candidates[index] : NULL; }

static VkResult adopt(fx_dyn_handle library, const char *name, fx_vk_loader *out) {
    fx_dyn_proc get = fx_dyn_symbol(library, "vkGetInstanceProcAddr");
    if (!get) {
        fx_dyn_close(library);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    out->library = library;
    out->get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)get;
    out->name = name;
    return VK_SUCCESS;
}

FX_VK_API VkResult fx_vk_open(fx_vk_loader *out) {
    memset(out, 0, sizeof *out);
    size_t which = 0;
    fx_dyn_handle library = NULL;
    if (fx_dyn_open_any(candidates, CANDIDATES, FX_DYN_SEARCH_DEFAULT, &library, &which) != FX_DYN_OK)
        return VK_ERROR_INITIALIZATION_FAILED;
    return adopt(library, candidates[which], out);
}

FX_VK_API VkResult fx_vk_open_path(const char *path, fx_vk_loader *out) {
    memset(out, 0, sizeof *out);
    fx_dyn_handle library = NULL;
    if (fx_dyn_open(path, &library) != FX_DYN_OK) return VK_ERROR_INITIALIZATION_FAILED;
    return adopt(library, path, out);
}

FX_VK_API void fx_vk_close(fx_vk_loader *loader) {
    if (!loader) return;
    fx_dyn_close(loader->library);
    memset(loader, 0, sizeof *loader);
}

/* ------------------------------------------------------------- the tables */

/* Both look-ups take a handle first and a name second, and return the same
 * kind of pointer; only the handle's type differs. */
typedef PFN_vkVoidFunction(VKAPI_PTR *lookup_fn)(void *handle, const char *name);

static VkResult fill(const fx_vk_command *commands, size_t count, PFN_vkVoidFunction *table, lookup_fn direct,
                     lookup_fn loader, void *handle, fx_dyn_report *report) {
    fx_dyn_report r = {count, 0, 0, 0, FX_DYN_NONE};
    for (size_t i = 0; i < count; i++) {
        const fx_vk_command *c = &commands[i];
        /* What the driver does not have, the loader's list does not have
         * either: it was filled from the driver. So a name asks one of them. */
        lookup_fn lookup = c->through_loader ? loader : direct;
        PFN_vkVoidFunction p = lookup(handle, c->name);
        if (!p && c->alias) p = lookup(handle, c->alias);
        if (p) {
            table[i] = p;
            r.loaded++;
        } else if (c->optional) {
            table[i] = NULL;
            r.absent++;
        } else if (!r.missing++) {
            r.first_missing = i;
        }
    }
    if (report) *report = r;
    return r.missing ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS;
}

FX_VK_API VkResult fx_vk_load_global(fx_vk_global *table, PFN_vkGetInstanceProcAddr get, fx_dyn_report *report) {
    if (!table || !get) return VK_ERROR_INITIALIZATION_FAILED;
    return fill(fx_vk_global_commands, FX_VK_GLOBAL_COUNT, (PFN_vkVoidFunction *)(void *)table, (lookup_fn)get,
                (lookup_fn)get, NULL, report);
}

FX_VK_API VkResult fx_vk_load_instance(fx_vk_instance *table, PFN_vkGetInstanceProcAddr get, VkInstance instance,
                                       fx_dyn_report *report) {
    if (!table || !get) return VK_ERROR_INITIALIZATION_FAILED;
    return fill(fx_vk_instance_commands, FX_VK_INSTANCE_COUNT, (PFN_vkVoidFunction *)(void *)table, (lookup_fn)get,
                (lookup_fn)get, (void *)instance, report);
}

FX_VK_API VkResult fx_vk_load_device(fx_vk_device *table, PFN_vkGetDeviceProcAddr get, VkDevice device,
                                     fx_dyn_report *report) {
    if (!table || !get) return VK_ERROR_INITIALIZATION_FAILED;
    /* The device's own look-up: what the loader's vkGetDeviceProcAddr hands
     * over once it has matched the name against its whole list. */
    PFN_vkGetDeviceProcAddr own = (PFN_vkGetDeviceProcAddr)get(device, "vkGetDeviceProcAddr");
    return fill(fx_vk_device_commands, FX_VK_DEVICE_COUNT, (PFN_vkVoidFunction *)(void *)table,
                (lookup_fn)(own ? own : get), (lookup_fn)get, (void *)device, report);
}

static const fx_vk_command *scope_table(uint32_t scope, size_t *count) {
    switch (scope) {
    case FX_VK_SCOPE_GLOBAL: *count = FX_VK_GLOBAL_COUNT; return fx_vk_global_commands;
    case FX_VK_SCOPE_INSTANCE: *count = FX_VK_INSTANCE_COUNT; return fx_vk_instance_commands;
    case FX_VK_SCOPE_DEVICE: *count = FX_VK_DEVICE_COUNT; return fx_vk_device_commands;
    default: *count = 0; return NULL;
    }
}

FX_VK_API const fx_vk_command *fx_vk_commands(uint32_t scope, size_t *count) {
    size_t n;
    const fx_vk_command *t = scope_table(scope, &n);
    if (count) *count = n;
    return t;
}

FX_VK_API const char *fx_vk_command_name(uint32_t scope, size_t index) {
    size_t n;
    const fx_vk_command *t = scope_table(scope, &n);
    return index < n ? t[index].name : NULL;
}

/* ------------------------------------------------------------- versions */

/* Decimal digits of v into p, returning how many. */
static size_t digits(uint32_t v, char *p) {
    char tmp[10];
    size_t n = 0;
    do tmp[n++] = (char)('0' + v % 10), v /= 10;
    while (v);
    for (size_t i = 0; i < n; i++) p[i] = tmp[n - 1 - i];
    return n;
}

/* Numbers joined by dots, written as far as cap allows. */
static size_t dotted(const uint32_t *parts, int count, const char *prefix, char *out, size_t cap) {
    char buf[64];
    size_t n = 0;
    while (prefix && *prefix) buf[n++] = *prefix++;
    for (int i = 0; i < count; i++) {
        if (i) buf[n++] = '.';
        n += digits(parts[i], buf + n);
    }
    if (cap) {
        size_t w = n < cap - 1 ? n : cap - 1;
        memcpy(out, buf, w);
        out[w] = 0;
    }
    return n;
}

FX_VK_API size_t fx_vk_version_format(uint32_t v, char *out, size_t cap) {
    uint32_t parts[3] = {VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v)};
    char prefix[24] = "";
    uint32_t variant = VK_API_VERSION_VARIANT(v);
    if (variant) {
        size_t n = 0;
        static const char word[] = "variant ";
        memcpy(prefix, word, sizeof word - 1), n = sizeof word - 1;
        n += digits(variant, prefix + n);
        prefix[n++] = ' ', prefix[n] = 0;
    }
    return dotted(parts, 3, prefix, out, cap);
}

FX_VK_API size_t fx_vk_driver_version_format(uint32_t vendor, uint32_t v, char *out, size_t cap) {
    if (vendor == 0x10DE) {
        uint32_t parts[4] = {v >> 22 & 0x3FF, v >> 14 & 0xFF, v >> 6 & 0xFF, v & 0x3F};
        return dotted(parts, 4, NULL, out, cap);
    }
#if FX_PLATFORM_WINDOWS
    if (vendor == 0x8086) {
        uint32_t parts[2] = {v >> 14, v & 0x3FFF};
        return dotted(parts, 2, NULL, out, cap);
    }
#endif
    return fx_vk_version_format(v, out, cap);
}

FX_VK_API const char *fx_vk_result_name(VkResult r) {
    switch (r) {
#define NAME(x) \
    case x: return #x;
    NAME(VK_SUCCESS) NAME(VK_NOT_READY) NAME(VK_TIMEOUT) NAME(VK_EVENT_SET) NAME(VK_EVENT_RESET) NAME(VK_INCOMPLETE)
    NAME(VK_ERROR_OUT_OF_HOST_MEMORY) NAME(VK_ERROR_OUT_OF_DEVICE_MEMORY) NAME(VK_ERROR_INITIALIZATION_FAILED)
    NAME(VK_ERROR_DEVICE_LOST) NAME(VK_ERROR_MEMORY_MAP_FAILED) NAME(VK_ERROR_LAYER_NOT_PRESENT)
    NAME(VK_ERROR_EXTENSION_NOT_PRESENT) NAME(VK_ERROR_FEATURE_NOT_PRESENT) NAME(VK_ERROR_INCOMPATIBLE_DRIVER)
    NAME(VK_ERROR_TOO_MANY_OBJECTS) NAME(VK_ERROR_FORMAT_NOT_SUPPORTED) NAME(VK_ERROR_FRAGMENTED_POOL)
    NAME(VK_ERROR_UNKNOWN) NAME(VK_ERROR_OUT_OF_POOL_MEMORY) NAME(VK_ERROR_INVALID_EXTERNAL_HANDLE)
    NAME(VK_ERROR_FRAGMENTATION) NAME(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) NAME(VK_PIPELINE_COMPILE_REQUIRED)
    NAME(VK_ERROR_SURFACE_LOST_KHR) NAME(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) NAME(VK_SUBOPTIMAL_KHR)
    NAME(VK_ERROR_OUT_OF_DATE_KHR) NAME(VK_ERROR_INCOMPATIBLE_DISPLAY_KHR) NAME(VK_ERROR_VALIDATION_FAILED_EXT)
#undef NAME
    default: return NULL;
    }
}

/* ------------------------------------------------------------- memory */

FX_VK_API void fx_vk_copy_to_mapped(void *mapped, const void *source, size_t size) {
#if FX_VK_STREAM
    if (size >= (256u << 10)) {
        unsigned char *d = mapped;
        const unsigned char *s = source;
        size_t head = (64 - ((uintptr_t)d & 63)) & 63;
        memcpy(d, s, head);
        d += head, s += head, size -= head;
        for (; size >= 64; d += 64, s += 64, size -= 64) {
            __m128i a = _mm_loadu_si128((const __m128i *)(const void *)s);
            __m128i b = _mm_loadu_si128((const __m128i *)(const void *)(s + 16));
            __m128i c = _mm_loadu_si128((const __m128i *)(const void *)(s + 32));
            __m128i e = _mm_loadu_si128((const __m128i *)(const void *)(s + 48));
            _mm_stream_si128((__m128i *)(void *)d, a);
            _mm_stream_si128((__m128i *)(void *)(d + 16), b);
            _mm_stream_si128((__m128i *)(void *)(d + 32), c);
            _mm_stream_si128((__m128i *)(void *)(d + 48), e);
        }
        _mm_sfence();
        memcpy(d, s, size);
        return;
    }
#endif
    memcpy(mapped, source, size);
}

/* ------------------------------------------------------------- lists */

FX_VK_API int fx_vk_has_extension(const VkExtensionProperties *list, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++)
        if (strncmp(list[i].extensionName, name, VK_MAX_EXTENSION_NAME_SIZE) == 0) return 1;
    return 0;
}

FX_VK_API int fx_vk_has_layer(const VkLayerProperties *list, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++)
        if (strncmp(list[i].layerName, name, VK_MAX_EXTENSION_NAME_SIZE) == 0) return 1;
    return 0;
}

FX_VK_API const char *fx_vk_first_missing(const VkExtensionProperties *list, uint32_t count, const char *const *wanted,
                                          uint32_t wanted_count) {
    for (uint32_t i = 0; i < wanted_count; i++)
        if (!fx_vk_has_extension(list, count, wanted[i])) return wanted[i];
    return NULL;
}

FX_VK_API uint32_t fx_vk_supported(const VkExtensionProperties *list, uint32_t count, const char *const *wanted,
                                   uint32_t wanted_count, const char **into) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < wanted_count; i++)
        if (fx_vk_has_extension(list, count, wanted[i])) into[n++] = wanted[i];
    return n;
}

FX_VK_API VkQueueFlags fx_vk_queue_capabilities(const VkQueueFamilyProperties *family) {
    VkQueueFlags f = family->queueFlags;
    if (f & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) f |= VK_QUEUE_TRANSFER_BIT;
    return f;
}

static int bits(uint32_t v) {
    int n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

FX_VK_API uint32_t fx_vk_queue_family(const VkQueueFamilyProperties *families, uint32_t count, VkQueueFlags wanted) {
    uint32_t best = UINT32_MAX;
    int fewest = 33;
    for (uint32_t i = 0; i < count; i++) {
        if (!families[i].queueCount) continue;
        VkQueueFlags can = fx_vk_queue_capabilities(&families[i]);
        if ((can & wanted) != wanted) continue;
        int breadth = bits(can);
        if (breadth < fewest) fewest = breadth, best = i;
    }
    return best;
}
