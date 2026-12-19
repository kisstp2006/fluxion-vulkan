/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* zig build bench [-- --out vulkan.json --rounds N --only NAME]: loading the
   tables, recording and submitting draws and uploading memory on this
   machine's first discrete GPU (or its first GPU), through the C core. Each
   case runs once to warm up and size a round of at least 30 ms, then N rounds;
   the median of those is the result, per operation. Written as
   fluxion-bench-v1 when asked. The two SPIR-V shaders are the first two
   arguments, which zig build passes. */
#include "fluxion_vulkan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if FX_PLATFORM_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static double now_ns(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e9 / (double)freq.QuadPart;
}
#else
static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
#endif

#define TARGET 256
#define DRAWS 1000
#define UPLOAD (64u << 20)
#define TEXTURE 2048
#define TEXTURE_BYTES (TEXTURE * TEXTURE * 4)

typedef struct result { const char *name; double median, p95; } result;
static result results[32];
static int result_count, rounds = 9;
static const char *only;
static volatile uintptr_t sink;

static int compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void run(const char *name, void (*fn)(void *), void *state, double units) {
    if (only && !strstr(name, only)) return;
    double start = now_ns();
    fn(state);
    double once = now_ns() - start;
    long reps = once >= 30e6 ? 1 : (long)(30e6 / (once > 1 ? once : 1));
    double samples[64];
    for (int r = 0; r < rounds; r++) {
        double t = now_ns();
        for (long i = 0; i < reps; i++) fn(state);
        samples[r] = (now_ns() - t) / (double)reps;
    }
    qsort(samples, (size_t)rounds, sizeof samples[0], compare);
    int p95 = (rounds * 95 + 99) / 100 - 1;
    if (p95 >= rounds) p95 = rounds - 1;
    results[result_count++] = (result){name, samples[rounds / 2], samples[p95]};
    printf("%-44s%12.3f ms%12.3f ms", name, samples[rounds / 2] / 1e6, samples[p95] / 1e6);
    if (units > 0) printf("%16.0f /s", units * 1e9 / samples[rounds / 2]);
    putchar('\n');
}

#define CHECK(call)                                                                       \
    do {                                                                                  \
        VkResult r_ = (call);                                                             \
        if (r_ < 0) {                                                                     \
            printf("%s:%d: %s: %s\n", __FILE__, __LINE__, #call, fx_vk_result_name(r_)); \
            exit(1);                                                                      \
        }                                                                                 \
    } while (0)

typedef struct buffer { VkBuffer buffer; VkDeviceMemory memory; uint8_t *mapped; } buffer;
typedef struct image { VkImage image; VkDeviceMemory memory; } image;

static fx_vk_loader loader;
static fx_vk_global g;
static fx_vk_instance in;
static fx_vk_device d;
static VkInstance instance;
static VkPhysicalDevice physical;
static VkPhysicalDeviceProperties props;
static VkPhysicalDeviceMemoryProperties memory;
static uint32_t family;
static VkDevice device;
static VkQueue queue;
static image target;
static VkImageView target_view;
static VkRenderPass render_pass;
static VkFramebuffer framebuffer;
static buffer uniforms[2];
static VkDescriptorSetLayout set_layout;
static VkDescriptorPool descriptor_pool;
static VkDescriptorSet sets[2];
static VkPipelineLayout pipeline_layout;
static VkShaderModule modules[2];
static VkPipeline pipelines[2];
static VkCommandPool command_pool;
static VkCommandBuffer primary, secondary;
static VkFence fence;
static VkQueryPool query_pool;

static const VkImageSubresourceRange colour_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

static uint32_t memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags unwanted) {
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = memory.memoryTypes[i].propertyFlags;
        if ((allowed >> i & 1) && (f & wanted) == wanted && !(f & unwanted)) return i;
    }
    return UINT32_MAX;
}

static int create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags wanted,
                         VkMemoryPropertyFlags unwanted, buffer *out) {
    memset(out, 0, sizeof *out);
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    CHECK(d.createBuffer(device, &info, NULL, &out->buffer));
    VkMemoryRequirements req;
    d.getBufferMemoryRequirements(device, out->buffer, &req);
    uint32_t type = memory_type(req.memoryTypeBits, wanted, unwanted);
    if (type == UINT32_MAX || memory.memoryHeaps[memory.memoryTypes[type].heapIndex].size < req.size * 2) {
        d.destroyBuffer(device, out->buffer, NULL);
        memset(out, 0, sizeof *out);
        return 0;
    }
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
    CHECK(d.allocateMemory(device, &allocate, NULL, &out->memory));
    CHECK(d.bindBufferMemory(device, out->buffer, out->memory, 0));
    if (wanted & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        CHECK(d.mapMemory(device, out->memory, 0, VK_WHOLE_SIZE, 0, (void **)&out->mapped));
    return 1;
}

static void destroy_buffer(buffer *b) {
    if (b->mapped) d.unmapMemory(device, b->memory);
    if (b->buffer) d.destroyBuffer(device, b->buffer, NULL);
    if (b->memory) d.freeMemory(device, b->memory, NULL);
    memset(b, 0, sizeof *b);
}

static void create_image(uint32_t size, VkImageUsageFlags usage, image *out) {
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                              {size, size, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, usage,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    CHECK(d.createImage(device, &info, NULL, &out->image));
    VkMemoryRequirements req;
    d.getImageMemoryRequirements(device, out->image, &req);
    uint32_t type = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (type == UINT32_MAX) type = memory_type(req.memoryTypeBits, 0, 0);
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
    CHECK(d.allocateMemory(device, &allocate, NULL, &out->memory));
    CHECK(d.bindImageMemory(device, out->image, out->memory, 0));
}

static void destroy_image(image *i) {
    if (i->image) d.destroyImage(device, i->image, NULL);
    if (i->memory) d.freeMemory(device, i->memory, NULL);
    memset(i, 0, sizeof *i);
}

static uint32_t *read_spirv(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("cannot read %s\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    *size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *words = malloc(*size);
    if (!words || fread(words, 1, *size, f) != *size) exit(1);
    fclose(f);
    return words;
}

static VkPipeline create_pipeline(int blended) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, modules[0], "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, modules[1], "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vertex_input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 0, NULL, 0, NULL};
    VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                       VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkViewport viewport = {0, 0, TARGET, TARGET, 0, 1};
    VkRect2D scissor = {{0, 0}, {TARGET, TARGET}};
    VkPipelineViewportStateCreateInfo viewport_state = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &viewport, 1, &scissor};
    VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE,
                                                     VK_POLYGON_MODE_FILL, blended ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE,
                                                     VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1};
    VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
                                                        VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 0, NULL, VK_FALSE, VK_FALSE};
    VkPipelineColorBlendAttachmentState attachment = {
        blended ? VK_TRUE : VK_FALSE, blended ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE,
        blended ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xF};
    VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE,
                                                 VK_LOGIC_OP_COPY, 1, &attachment, {0, 0, 0, 0}};
    VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, stages, &vertex_input, &assembly, NULL,
                                         &viewport_state, &raster, &multisample, NULL, &blend, NULL, pipeline_layout, render_pass, 0,
                                         VK_NULL_HANDLE, -1};
    VkPipeline p;
    CHECK(d.createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &p));
    return p;
}

static int gpu_init(const char *vert_path, const char *frag_path) {
    if (fx_vk_open(&loader) != VK_SUCCESS) return 0;
    CHECK(fx_vk_load_global(&g, loader.get_instance_proc_addr, NULL));
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "fluxion-vulkan-bench", 0, NULL, 0, VK_API_VERSION_1_0};
    VkInstanceCreateInfo instance_info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    CHECK(g.createInstance(&instance_info, NULL, &instance));
    CHECK(fx_vk_load_instance(&in, loader.get_instance_proc_addr, instance, NULL));
    uint32_t n = 0;
    CHECK(in.enumeratePhysicalDevices(instance, &n, NULL));
    if (!n) return 0;
    VkPhysicalDevice gpus[16];
    if (n > 16) n = 16;
    CHECK(in.enumeratePhysicalDevices(instance, &n, gpus));
    physical = gpus[0];
    for (uint32_t i = 0; i < n; i++) {
        in.getPhysicalDeviceProperties(gpus[i], &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            physical = gpus[i];
            break;
        }
    }
    in.getPhysicalDeviceProperties(physical, &props);
    in.getPhysicalDeviceMemoryProperties(physical, &memory);
    VkQueueFamilyProperties families[32];
    uint32_t family_count = 32;
    in.getPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    family = fx_vk_queue_family(families, family_count, VK_QUEUE_GRAPHICS_BIT);
    if (family == UINT32_MAX) return 0;
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &priority};
    VkDeviceCreateInfo device_info = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &queue_info, 0, NULL, 0, NULL, NULL};
    CHECK(in.createDevice(physical, &device_info, NULL, &device));
    CHECK(fx_vk_load_device(&d, in.getDeviceProcAddr, device, NULL));
    d.getDeviceQueue(device, family, 0, &queue);

    create_image(TARGET, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &target);
    VkImageViewCreateInfo view_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, target.image, VK_IMAGE_VIEW_TYPE_2D,
                                       VK_FORMAT_R8G8B8A8_UNORM, {0, 0, 0, 0}, colour_range};
    CHECK(d.createImageView(device, &view_info, NULL, &target_view));
    VkAttachmentDescription attachment = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                          VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &reference, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo pass_info = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &attachment, 1, &subpass, 0, NULL};
    CHECK(d.createRenderPass(device, &pass_info, NULL, &render_pass));
    VkFramebufferCreateInfo fb_info = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, render_pass, 1, &target_view, TARGET, TARGET, 1};
    CHECK(d.createFramebuffer(device, &fb_info, NULL, &framebuffer));

    static const float colours[2][4] = {{0, 1, 0, 1}, {1, 0.5f, 0, 0.5f}};
    for (int i = 0; i < 2; i++) {
        if (!create_buffer(16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0,
                           &uniforms[i]))
            return 0;
        memcpy(uniforms[i].mapped, colours[i], 16);
    }
    VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo set_layout_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &binding};
    CHECK(d.createDescriptorSetLayout(device, &set_layout_info, NULL, &set_layout));
    VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2};
    VkDescriptorPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 2, 1, &pool_size};
    CHECK(d.createDescriptorPool(device, &pool_info, NULL, &descriptor_pool));
    VkDescriptorSetLayout layouts[2] = {set_layout, set_layout};
    VkDescriptorSetAllocateInfo allocate_sets = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, descriptor_pool, 2, layouts};
    CHECK(d.allocateDescriptorSets(device, &allocate_sets, sets));
    for (int i = 0; i < 2; i++) {
        VkDescriptorBufferInfo buffer_info = {uniforms[i].buffer, 0, 16};
        VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &buffer_info, NULL};
        d.updateDescriptorSets(device, 1, &write, 0, NULL);
    }
    VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float)};
    VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &set_layout, 1, &push};
    CHECK(d.createPipelineLayout(device, &layout_info, NULL, &pipeline_layout));
    const char *paths[2] = {vert_path, frag_path};
    for (int i = 0; i < 2; i++) {
        size_t size;
        uint32_t *code = read_spirv(paths[i], &size);
        VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
        CHECK(d.createShaderModule(device, &info, NULL, &modules[i]));
        free(code);
    }
    pipelines[0] = create_pipeline(0);
    pipelines[1] = create_pipeline(1);
    VkCommandPoolCreateInfo command_pool_info = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family};
    CHECK(d.createCommandPool(device, &command_pool_info, NULL, &command_pool));
    VkCommandBufferAllocateInfo primary_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, command_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(d.allocateCommandBuffers(device, &primary_info, &primary));
    VkCommandBufferAllocateInfo secondary_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, command_pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
    CHECK(d.allocateCommandBuffers(device, &secondary_info, &secondary));
    VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
    CHECK(d.createFence(device, &fence_info, NULL, &fence));
    if (families[family].timestampValidBits && props.limits.timestampPeriod > 0) {
        VkQueryPoolCreateInfo query_info = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
        CHECK(d.createQueryPool(device, &query_info, NULL, &query_pool));
    }
    return 1;
}

static void gpu_deinit(void) {
    d.deviceWaitIdle(device);
    if (query_pool) d.destroyQueryPool(device, query_pool, NULL);
    d.destroyFence(device, fence, NULL);
    d.destroyCommandPool(device, command_pool, NULL);
    for (int i = 0; i < 2; i++) d.destroyPipeline(device, pipelines[i], NULL), d.destroyShaderModule(device, modules[i], NULL);
    d.destroyPipelineLayout(device, pipeline_layout, NULL);
    d.destroyDescriptorPool(device, descriptor_pool, NULL);
    d.destroyDescriptorSetLayout(device, set_layout, NULL);
    for (int i = 0; i < 2; i++) destroy_buffer(&uniforms[i]);
    d.destroyFramebuffer(device, framebuffer, NULL);
    d.destroyRenderPass(device, render_pass, NULL);
    d.destroyImageView(device, target_view, NULL);
    destroy_image(&target);
    d.destroyDevice(device, NULL);
    in.destroyInstance(instance, NULL);
    fx_vk_close(&loader);
}

static void begin_primary(void) {
    CHECK(d.resetCommandPool(device, command_pool, 0));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    CHECK(d.beginCommandBuffer(primary, &begin));
}

static void timestamp(uint32_t index, VkPipelineStageFlagBits stage) {
    if (!query_pool) return;
    if (index == 0) d.cmdResetQueryPool(primary, query_pool, 0, 2);
    d.cmdWriteTimestamp(primary, stage, query_pool, index);
}

static void submit_and_wait(void) {
    CHECK(d.endCommandBuffer(primary));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &primary, 0, NULL};
    CHECK(d.queueSubmit(queue, 1, &submit, fence));
    if (d.waitForFences(device, 1, &fence, VK_TRUE, 10000000000ull) != VK_SUCCESS) {
        puts("fence timeout");
        exit(1);
    }
    CHECK(d.resetFences(device, 1, &fence));
    if (query_pool) {
        uint64_t ticks[2];
        CHECK(d.getQueryPoolResults(device, query_pool, 0, 2, sizeof ticks, ticks, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        sink += ticks[1] - ticks[0];
    }
}

/* ------------------------------------------------------------------ cases */

static void load_device(void *s) {
    (void)s;
    fx_vk_device t;
    CHECK(fx_vk_load_device(&t, in.getDeviceProcAddr, device, NULL));
    sink += (uintptr_t)t.cmdDraw;
}

static void load_instance(void *s) {
    (void)s;
    fx_vk_instance t;
    CHECK(fx_vk_load_instance(&t, loader.get_instance_proc_addr, instance, NULL));
    sink += (uintptr_t)t.createDevice;
}

typedef struct draws { uint32_t count; int secondary, state_changes, submit; } draws;

static void record_draws(VkCommandBuffer cmd, const draws *how) {
    d.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[0]);
    d.cmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &sets[0], 0, NULL);
    for (uint32_t k = 0; k < how->count; k++) {
        if (how->state_changes) {
            uint32_t which = k & 1;
            d.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[which]);
            d.cmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &sets[which], 0, NULL);
        }
        float scale = 0.02f + (float)(k % 16) * 0.001f;
        d.cmdPushConstants(cmd, pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof scale, &scale);
        d.cmdDraw(cmd, 3, 1, 0, 0);
    }
}

static void draw_case(void *s) {
    const draws *how = s;
    begin_primary();
    timestamp(0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    VkClearValue clear = {.color = {.float32 = {0, 0, 1, 1}}};
    VkRenderPassBeginInfo pass = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, render_pass, framebuffer, {{0, 0}, {TARGET, TARGET}}, 1, &clear};
    if (how->secondary) {
        VkCommandBufferInheritanceInfo inheritance = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, NULL, render_pass, 0, framebuffer, VK_FALSE, 0, 0};
        VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                          VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inheritance};
        CHECK(d.beginCommandBuffer(secondary, &begin));
        record_draws(secondary, how);
        CHECK(d.endCommandBuffer(secondary));
        d.cmdBeginRenderPass(primary, &pass, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
        d.cmdExecuteCommands(primary, 1, &secondary);
    } else {
        d.cmdBeginRenderPass(primary, &pass, VK_SUBPASS_CONTENTS_INLINE);
        record_draws(primary, how);
    }
    d.cmdEndRenderPass(primary);
    timestamp(1, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    if (how->submit) submit_and_wait();
    else CHECK(d.endCommandBuffer(primary));
}

typedef struct upload { const uint8_t *source; size_t len; buffer staging, destination; image texture; int is_texture; } upload;

static void mapped_upload(void *s) {
    upload *u = s;
    fx_vk_copy_to_mapped(u->destination.mapped, u->source, u->len);
    sink += (uintptr_t)u->destination.mapped;
}

static void staging_upload(void *s) {
    upload *u = s;
    fx_vk_copy_to_mapped(u->staging.mapped, u->source, u->len);
    begin_primary();
    timestamp(0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    if (!u->is_texture) {
        VkBufferCopy region = {0, 0, u->len};
        d.cmdCopyBuffer(primary, u->staging.buffer, u->destination.buffer, 1, &region);
    } else {
        VkImageMemoryBarrier to_copy = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED, u->texture.image, colour_range};
        d.cmdPipelineBarrier(primary, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_copy);
        VkBufferImageCopy region = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {TEXTURE, TEXTURE, 1}};
        d.cmdCopyBufferToImage(primary, u->staging.buffer, u->texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier to_sample = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                          VK_QUEUE_FAMILY_IGNORED, u->texture.image, colour_range};
        d.cmdPipelineBarrier(primary, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &to_sample);
    }
    timestamp(1, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    submit_and_wait();
}

int main(int argc, char **argv) {
    const char *out_path = NULL, *shaders[2] = {NULL, NULL};
    int shader_count = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quick")) rounds = 5;
        else if (shader_count < 2) shaders[shader_count++] = argv[i];
        else {
            printf("unknown argument: %s\n", argv[i]);
            return 1;
        }
    }
    if (rounds < 1) rounds = 1;
    if (rounds > 64) rounds = 64;
    if (shader_count < 2) {
        puts("usage: fluxion-vulkan-bench <vert.spv> <frag.spv> [--out file] [--rounds N] [--only NAME]");
        return 1;
    }
    if (!gpu_init(shaders[0], shaders[1])) {
        puts("no Vulkan device to measure; nothing timed");
        return 0;
    }
    printf("%s, graphics queue family %u, timestamps: %s\n", props.deviceName, family, query_pool ? "yes" : "no");

    run("load-device-table", load_device, NULL, FX_VK_DEVICE_COUNT);
    run("load-instance-table", load_instance, NULL, FX_VK_INSTANCE_COUNT);

    static const struct { const char *name; draws how; } draw_cases[] = {
        {"record-primary-1k-draws", {DRAWS, 0, 0, 0}},
        {"record-secondary-1k-draws", {DRAWS, 1, 0, 0}},
        {"record-state-changes-1k-draws", {DRAWS, 0, 1, 0}},
        {"submit-empty-fence-wait", {0, 0, 0, 1}},
        {"submit-1k-draws-fence-wait", {DRAWS, 0, 0, 1}},
        {"submit-state-changes-1k-draws-fence-wait", {DRAWS, 0, 1, 1}},
    };
    for (size_t i = 0; i < sizeof draw_cases / sizeof draw_cases[0]; i++)
        run(draw_cases[i].name, draw_case, (void *)&draw_cases[i].how, draw_cases[i].how.count);

    uint8_t *source = malloc(UPLOAD + 64);
    uint8_t *aligned = source + ((64 - ((uintptr_t)source & 63)) & 63);
    for (size_t k = 0; k < UPLOAD; k++) aligned[k] = (uint8_t)(k * 31 + (k >> 11));
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    upload u;
    memset(&u, 0, sizeof u);
    u.source = aligned, u.len = UPLOAD;
    if (create_buffer(UPLOAD, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, host,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &u.destination)) {
        run("upload-mapped-host-64mb", mapped_upload, &u, 0);
        destroy_buffer(&u.destination);
    }
    if (create_buffer(UPLOAD, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                      host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, &u.destination)) {
        run("upload-mapped-device-local-64mb", mapped_upload, &u, 0);
        destroy_buffer(&u.destination);
    } else puts("upload-mapped-device-local-64mb: skipped (no such memory)");
    if (create_buffer(UPLOAD, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &u.staging) &&
        create_buffer(UPLOAD, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0,
                      &u.destination)) {
        run("upload-staging-copy-buffer-64mb", staging_upload, &u, 0);
        destroy_buffer(&u.staging);
        destroy_buffer(&u.destination);
    }
    u.len = TEXTURE_BYTES, u.is_texture = 1;
    if (create_buffer(TEXTURE_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &u.staging)) {
        create_image(TEXTURE, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &u.texture);
        run("upload-texture-2048-rgba8", staging_upload, &u, 0);
        destroy_buffer(&u.staging);
        destroy_image(&u.texture);
    }
    free(source);

    if (out_path) {
        FILE *f = fopen(out_path, "w");
        if (!f) return 1;
        fprintf(f, "{\"schema\": \"fluxion-bench-v1\", \"lib\": \"vulkan\", \"rounds\": %d,\n \"results\": [\n", rounds);
        for (int i = 0; i < result_count; i++)
            fprintf(f, "  {\"lib\": \"vulkan\", \"case\": \"%s\", \"better\": \"lower\", \"ns_median\": %.0f, \"ns_p95\": %.0f}%s\n",
                    results[i].name, results[i].median, results[i].p95, i + 1 < result_count ? "," : "");
        fputs(" ]}\n", f);
        fclose(f);
        printf("wrote %s\n", out_path);
    }
    gpu_deinit();
    return 0;
}
