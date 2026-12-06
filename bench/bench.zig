// SPDX-License-Identifier: CC0-1.0

//! Vulkan through this library, timed: loading the command tables, recording
//! command buffers, submitting draws, changing state between them, and
//! uploading buffers and a texture.
//!
//!   zig build bench                          timings, printed
//!   zig build bench -- --out vulkan.json     and written as fluxion-bench-v1
//!   zig build bench -- --only record --quick some of them, five rounds
//!
//! No window: a headless device draws into a 256x256 image, the way the
//! library's own `real.zig` test and `examples/triangle.zig` do, with the
//! triangle shaders in `src/testdata`.
//!
//! What each time covers:
//!   * `load-*`, `record-*`: CPU only. Recording resets the command pool and
//!     records again each operation; nothing is submitted.
//!   * `submit-*`, `upload-staging-*`, `upload-texture-*`: CPU recording, the
//!     submit, and a fence wait - the wall time until the GPU has finished.
//!     Where the queue family has timestamps, a timestamp query pair round
//!     the work gives the GPU's own time too, as `gpu_ns` in `extra` (the
//!     median over the case's last 256 operations).
//!   * `upload-mapped-*`: a CPU memcpy into persistently mapped memory.
//!
//! When there is no Vulkan library or no device, it says so and writes a
//! file with no results.

const std = @import("std");
const builtin = @import("builtin");
const vk = @import("fluxion_vulkan");

const Allocator = std.mem.Allocator;
const Io = std.Io;
const t = vk.gen.types;
const c = vk.gen.commands;

const lib_name = "vulkan";

const target_size = 256;
const target_format: t.Format = .r8g8b8a8_unorm;
const draws_per_op = 1000;
const upload_bytes = 64 << 20;
const texture_size = 2048;
const texture_bytes = texture_size * texture_size * 4;
const fence_timeout_ns = 10_000_000_000;

const vertex_spv = @embedFile("triangle_vert_spv");
const fragment_spv = @embedFile("triangle_frag_spv");

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    const io = init.io;
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);

    var options: Options = .{};
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const a = args[i];
        const value = if (i + 1 < args.len) args[i + 1] else "";
        if (std.mem.eql(u8, a, "--out")) {
            options.out_path = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--only")) {
            options.only = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--rounds")) {
            options.rounds = std.math.clamp(try std.fmt.parseInt(usize, value, 10), 1, max_rounds);
            i += 1;
        } else if (std.mem.eql(u8, a, "--quick")) {
            options.rounds = 5;
        } else {
            std.debug.print("unknown argument: {s}\n", .{a});
            return error.BadArgument;
        }
    }

    var stdout_buffer: [4096]u8 = undefined;
    var stdout: Io.File.Writer = .init(.stdout(), io, &stdout_buffer);
    const out = &stdout.interface;
    defer out.flush() catch {};

    var bench: Bench = .{ .io = io, .arena = arena, .out = out, .options = options };

    var gpu = Gpu.init(arena) catch |err| {
        try out.print("no Vulkan device to measure ({t}); nothing timed\n", .{err});
        return bench.finish(gpa);
    };
    defer gpu.deinit();
    bench.device_name = gpu.props.name();
    try out.print("{s}, graphics queue family {d}, timestamps: {s}\n", .{
        gpu.props.name(), gpu.family, if (gpu.query_pool != .none) "yes" else "no",
    });
    try bench.header();

    // ------------------------------------------------------------ tables
    {
        var case: LoadTable(c.Device) = .{ .gpu = &gpu, .resolver = vk.deviceResolver(gpu.inst, gpu.device) };
        try bench.run("load-device-table", &case, .{ .units = commandCount(c.Device), .unit_name = "commands_s" });
    }
    {
        var case: LoadTable(c.Instance) = .{ .gpu = &gpu, .resolver = gpu.loader.instanceResolver(gpu.instance) };
        try bench.run("load-instance-table", &case, .{ .units = commandCount(c.Instance), .unit_name = "commands_s" });
    }

    // ------------------------------------------------------------ drawing
    const draw_cases = [_]struct { name: []const u8, how: Draws }{
        .{ .name = "record-primary-1k-draws", .how = .{} },
        .{ .name = "record-secondary-1k-draws", .how = .{ .secondary = true } },
        .{ .name = "record-state-changes-1k-draws", .how = .{ .state_changes = true } },
        .{ .name = "submit-empty-fence-wait", .how = .{ .submit = true, .draws = 0 } },
        .{ .name = "submit-1k-draws-fence-wait", .how = .{ .submit = true } },
        .{ .name = "submit-state-changes-1k-draws-fence-wait", .how = .{ .submit = true, .state_changes = true } },
    };
    for (draw_cases) |dc| {
        var case: DrawCase = .{ .gpu = &gpu, .how = dc.how };
        try bench.run(dc.name, &case, .{ .units = dc.how.draws, .unit_name = if (dc.how.draws != 0) "draws_s" else "" });
        if (dc.how.submit) try bench.gpuTime(dc.name, &case.gpu_samples, 0);
    }
    // What one pipeline and descriptor-set change adds to a draw, recorded.
    if (bench.find("record-state-changes-1k-draws")) |changed| if (bench.find("record-primary-1k-draws")) |plain| {
        const delta = @as(f64, @floatFromInt(changed.ns_median)) - @as(f64, @floatFromInt(plain.ns_median));
        try bench.annotate("record-state-changes-1k-draws", "ns_per_state_change", delta / draws_per_op);
    };

    // ------------------------------------------------------------ uploads
    const source = try arena.alignedAlloc(u8, .@"64", upload_bytes);
    for (source, 0..) |*b, k| b.* = @truncate(k *% 31 +% (k >> 11));

    {
        var case = try MappedUpload.init(&gpu, source, .{ .host_visible = true, .host_coherent = true }, .{ .device_local = true });
        defer case.deinit();
        try bench.run("upload-mapped-host-64mb", &case, .{});
    }
    if (MappedUpload.init(&gpu, source, .{ .host_visible = true, .host_coherent = true, .device_local = true }, .{})) |found| {
        // Device memory the CPU can write directly (resizable BAR, or the
        // small window every discrete GPU has).
        var case = found;
        defer case.deinit();
        try bench.run("upload-mapped-device-local-64mb", &case, .{});
    } else |err| try out.print("upload-mapped-device-local-64mb: skipped ({t})\n", .{err});
    {
        var case = try StagingUpload.init(&gpu, source, .buffer);
        defer case.deinit();
        try bench.run("upload-staging-copy-buffer-64mb", &case, .{});
        try bench.gpuTime("upload-staging-copy-buffer-64mb", &case.gpu_samples, upload_bytes);
    }
    {
        var case = try StagingUpload.init(&gpu, source[0..texture_bytes], .texture);
        defer case.deinit();
        try bench.run("upload-texture-2048-rgba8", &case, .{});
        try bench.gpuTime("upload-texture-2048-rgba8", &case.gpu_samples, texture_bytes);
    }

    try bench.finish(gpa);
}

fn commandCount(comptime Table: type) u64 {
    return @typeInfo(Table).@"struct".field_names.len;
}

// -------------------------------------------------------------------------
// The device
// -------------------------------------------------------------------------

const Gpu = struct {
    loader: vk.Loader,
    instance: t.Instance,
    inst: c.Instance,
    physical: t.PhysicalDevice,
    props: t.PhysicalDeviceProperties,
    memory: t.PhysicalDeviceMemoryProperties,
    family: u32,
    device: t.Device,
    dev: c.Device,
    queue: t.Queue,

    target: Image = .{},
    target_view: t.ImageView = .none,
    render_pass: t.RenderPass = .none,
    framebuffer: t.Framebuffer = .none,
    uniforms: [2]Buffer = .{ .{}, .{} },
    set_layout: t.DescriptorSetLayout = .none,
    descriptor_pool: t.DescriptorPool = .none,
    sets: [2]t.DescriptorSet = .{ .none, .none },
    pipeline_layout: t.PipelineLayout = .none,
    vertex_module: t.ShaderModule = .none,
    fragment_module: t.ShaderModule = .none,
    /// Two pipelines that differ in blending and culling: a real state change.
    pipelines: [2]t.Pipeline = .{ .none, .none },
    command_pool: t.CommandPool = .none,
    primary: t.CommandBuffer = undefined,
    secondary: t.CommandBuffer = undefined,
    fence: t.Fence = .none,
    /// Two timestamps, or `.none` when the queue family has no timestamps.
    query_pool: t.QueryPool = .none,

    fn init(arena: Allocator) !Gpu {
        var loader = try vk.Loader.init();
        errdefer loader.deinit();

        const app: t.ApplicationInfo = .{ .application_name = "fluxion-vulkan-bench", .api_version = vk.v1_0.toInt() };
        const instance_info: t.InstanceCreateInfo = .{ .application_info = &app };
        const instance = try loader.createInstance(&instance_info, null);
        const inst = try vk.load(c.Instance, loader.instanceResolver(instance));
        errdefer inst.destroyInstance(instance, null);

        const gpus = try vk.enumerate.physicalDevices(arena, inst, instance);
        if (gpus.len == 0) return error.NoDevice;
        var physical = gpus[0];
        for (gpus) |candidate| {
            var candidate_props: t.PhysicalDeviceProperties = undefined;
            inst.getPhysicalDeviceProperties(candidate, &candidate_props);
            if (candidate_props.device_type == .discrete_gpu) {
                physical = candidate;
                break;
            }
        }
        var props: t.PhysicalDeviceProperties = undefined;
        inst.getPhysicalDeviceProperties(physical, &props);
        var memory: t.PhysicalDeviceMemoryProperties = undefined;
        inst.getPhysicalDeviceMemoryProperties(physical, &memory);

        const families = try vk.enumerate.queueFamilies(arena, inst, physical);
        const family = vk.queueFamily(families, .{ .graphics = true }) orelse return error.NoGraphicsQueue;

        const priorities = [_]f32{1.0};
        const queue_infos = [_]t.DeviceQueueCreateInfo{.queues(family, &priorities)};
        var device_info: t.DeviceCreateInfo = .{};
        device_info.setQueues(&queue_infos);
        var device: t.Device = undefined;
        _ = try inst.createDevice(physical, &device_info, null, &device).check();
        const dev = try vk.load(c.Device, vk.deviceResolver(inst, device));
        errdefer dev.destroyDevice(device, null);

        var queue: t.Queue = undefined;
        dev.getDeviceQueue(device, family, 0, &queue);

        var self: Gpu = .{
            .loader = loader,
            .instance = instance,
            .inst = inst,
            .physical = physical,
            .props = props,
            .memory = memory,
            .family = family,
            .device = device,
            .dev = dev,
            .queue = queue,
        };
        errdefer self.destroyObjects();
        try self.createObjects(families[family].timestamp_valid_bits != 0 and props.limits.timestamp_period > 0);
        return self;
    }

    fn createObjects(self: *Gpu, timestamps: bool) !void {
        const dev = self.dev;
        const device = self.device;

        // The target, its view, the pass and the framebuffer.
        self.target = try self.createImage(target_size, .{ .color_attachment = true, .transfer_src = true });
        const view_info: t.ImageViewCreateInfo = .{
            .image = self.target.image,
            .view_type = .@"2d",
            .format = target_format,
            .components = .{ .r = .identity, .g = .identity, .b = .identity, .a = .identity },
            .subresource_range = colour_range,
        };
        _ = try dev.createImageView(device, &view_info, null, &self.target_view).check();

        const attachment: t.AttachmentDescription = .{
            .format = target_format,
            .samples = .{ .x1 = true },
            .load_op = .clear,
            .store_op = .store,
            .stencil_load_op = .dont_care,
            .stencil_store_op = .dont_care,
            .initial_layout = .undefined,
            .final_layout = .color_attachment_optimal,
        };
        const colour_reference: t.AttachmentReference = .{ .attachment = 0, .layout = .color_attachment_optimal };
        const subpass: t.SubpassDescription = .{
            .pipeline_bind_point = .graphics,
            .color_attachment_count = 1,
            .color_attachments = @ptrCast(&colour_reference),
        };
        const pass_info: t.RenderPassCreateInfo = .{
            .attachment_count = 1,
            .attachments = @ptrCast(&attachment),
            .subpass_count = 1,
            .subpasses = @ptrCast(&subpass),
        };
        _ = try dev.createRenderPass(device, &pass_info, null, &self.render_pass).check();
        const framebuffer_info: t.FramebufferCreateInfo = .{
            .render_pass = self.render_pass,
            .attachment_count = 1,
            .attachments = @ptrCast(&self.target_view),
            .width = target_size,
            .height = target_size,
            .layers = 1,
        };
        _ = try dev.createFramebuffer(device, &framebuffer_info, null, &self.framebuffer).check();

        // Two colours in two uniform buffers, and a descriptor set for each.
        const colours = [2][4]f32{ .{ 0, 1, 0, 1 }, .{ 1, 0.5, 0, 0.5 } };
        for (&self.uniforms, colours) |*uniform, colour| {
            uniform.* = try self.createBuffer(16, .{ .uniform_buffer = true }, .{ .host_visible = true, .host_coherent = true }, .{});
            @memcpy(uniform.mapped.?[0..16], std.mem.sliceAsBytes(&colour));
        }
        const binding: t.DescriptorSetLayoutBinding = .{
            .binding = 0,
            .descriptor_type = .uniform_buffer,
            .descriptor_count = 1,
            .stage_flags = .{ .fragment = true },
        };
        const set_layout_info: t.DescriptorSetLayoutCreateInfo = .{ .binding_count = 1, .bindings = @ptrCast(&binding) };
        _ = try dev.createDescriptorSetLayout(device, &set_layout_info, null, &self.set_layout).check();
        const pool_size: t.DescriptorPoolSize = .{ .type = .uniform_buffer, .descriptor_count = 2 };
        const pool_info: t.DescriptorPoolCreateInfo = .{ .max_sets = 2, .pool_size_count = 1, .pool_sizes = @ptrCast(&pool_size) };
        _ = try dev.createDescriptorPool(device, &pool_info, null, &self.descriptor_pool).check();
        const layouts = [2]t.DescriptorSetLayout{ self.set_layout, self.set_layout };
        const allocate_sets: t.DescriptorSetAllocateInfo = .{ .descriptor_pool = self.descriptor_pool, .descriptor_set_count = 2, .set_layouts = &layouts };
        _ = try dev.allocateDescriptorSets(device, &allocate_sets, &self.sets).check();
        for (self.sets, self.uniforms) |set, uniform| {
            const buffer_info: t.DescriptorBufferInfo = .{ .buffer = uniform.buffer, .offset = 0, .range = 16 };
            const write: t.WriteDescriptorSet = .{
                .dst_set = set,
                .dst_binding = 0,
                .dst_array_element = 0,
                .descriptor_count = 1,
                .descriptor_type = .uniform_buffer,
                .buffer_info = @ptrCast(&buffer_info),
            };
            dev.updateDescriptorSets(device, 1, @ptrCast(&write), 0, null);
        }

        const push_range: t.PushConstantRange = .{ .stage_flags = .{ .vertex = true }, .offset = 0, .size = @sizeOf(f32) };
        const layout_info: t.PipelineLayoutCreateInfo = .{
            .set_layout_count = 1,
            .set_layouts = @ptrCast(&self.set_layout),
            .push_constant_range_count = 1,
            .push_constant_ranges = @ptrCast(&push_range),
        };
        _ = try dev.createPipelineLayout(device, &layout_info, null, &self.pipeline_layout).check();

        const vertex_words = comptime words(vertex_spv);
        const fragment_words = comptime words(fragment_spv);
        _ = try dev.createShaderModule(device, &.{ .code_size = vertex_spv.len, .code = &vertex_words }, null, &self.vertex_module).check();
        _ = try dev.createShaderModule(device, &.{ .code_size = fragment_spv.len, .code = &fragment_words }, null, &self.fragment_module).check();
        self.pipelines[0] = try self.createPipeline(false);
        self.pipelines[1] = try self.createPipeline(true);

        const command_pool_info: t.CommandPoolCreateInfo = .{ .flags = .{ .transient = true }, .queue_family_index = self.family };
        _ = try dev.createCommandPool(device, &command_pool_info, null, &self.command_pool).check();
        const primary_info: t.CommandBufferAllocateInfo = .{ .command_pool = self.command_pool, .level = .primary, .command_buffer_count = 1 };
        _ = try dev.allocateCommandBuffers(device, &primary_info, @ptrCast(&self.primary)).check();
        const secondary_info: t.CommandBufferAllocateInfo = .{ .command_pool = self.command_pool, .level = .secondary, .command_buffer_count = 1 };
        _ = try dev.allocateCommandBuffers(device, &secondary_info, @ptrCast(&self.secondary)).check();
        _ = try dev.createFence(device, &.{}, null, &self.fence).check();

        if (timestamps) {
            const query_info: t.QueryPoolCreateInfo = .{ .query_type = .timestamp, .query_count = 2 };
            _ = try dev.createQueryPool(device, &query_info, null, &self.query_pool).check();
        }
    }

    fn createPipeline(self: *Gpu, blended: bool) !t.Pipeline {
        const stages = [_]t.PipelineShaderStageCreateInfo{
            .{ .stage = .{ .vertex = true }, .module = self.vertex_module, .name = "main" },
            .{ .stage = .{ .fragment = true }, .module = self.fragment_module, .name = "main" },
        };
        const vertex_input: t.PipelineVertexInputStateCreateInfo = .{};
        const input_assembly: t.PipelineInputAssemblyStateCreateInfo = .{ .topology = .triangle_list, .primitive_restart_enable = t.vk_false };
        const viewport: t.Viewport = .{ .x = 0, .y = 0, .width = target_size, .height = target_size, .min_depth = 0, .max_depth = 1 };
        const scissor: t.Rect2D = .{ .offset = .{ .x = 0, .y = 0 }, .extent = .{ .width = target_size, .height = target_size } };
        const viewport_state: t.PipelineViewportStateCreateInfo = .{
            .viewport_count = 1,
            .viewports = @ptrCast(&viewport),
            .scissor_count = 1,
            .scissors = @ptrCast(&scissor),
        };
        const rasterization: t.PipelineRasterizationStateCreateInfo = .{
            .depth_clamp_enable = t.vk_false,
            .rasterizer_discard_enable = t.vk_false,
            .polygon_mode = .fill,
            .cull_mode = if (blended) .{ .back = true } else .{},
            .front_face = .counter_clockwise,
            .depth_bias_enable = t.vk_false,
            .depth_bias_constant_factor = 0,
            .depth_bias_clamp = 0,
            .depth_bias_slope_factor = 0,
            .line_width = 1,
        };
        const multisample: t.PipelineMultisampleStateCreateInfo = .{
            .rasterization_samples = .{ .x1 = true },
            .sample_shading_enable = t.vk_false,
            .min_sample_shading = 0,
            .alpha_to_coverage_enable = t.vk_false,
            .alpha_to_one_enable = t.vk_false,
        };
        const blend_attachment: t.PipelineColorBlendAttachmentState = .{
            .blend_enable = if (blended) t.vk_true else t.vk_false,
            .src_color_blend_factor = if (blended) .src_alpha else .one,
            .dst_color_blend_factor = if (blended) .one_minus_src_alpha else .zero,
            .color_blend_op = .add,
            .src_alpha_blend_factor = .one,
            .dst_alpha_blend_factor = .zero,
            .alpha_blend_op = .add,
            .color_write_mask = .{ .r = true, .g = true, .b = true, .a = true },
        };
        const blend: t.PipelineColorBlendStateCreateInfo = .{
            .logic_op_enable = t.vk_false,
            .logic_op = .copy,
            .attachment_count = 1,
            .attachments = @ptrCast(&blend_attachment),
            .blend_constants = .{ 0, 0, 0, 0 },
        };
        const pipeline_info: t.GraphicsPipelineCreateInfo = .{
            .stage_count = stages.len,
            .stages = &stages,
            .vertex_input_state = &vertex_input,
            .input_assembly_state = &input_assembly,
            .viewport_state = &viewport_state,
            .rasterization_state = &rasterization,
            .multisample_state = &multisample,
            .color_blend_state = &blend,
            .layout = self.pipeline_layout,
            .render_pass = self.render_pass,
            .subpass = 0,
            .base_pipeline_index = -1,
        };
        var pipeline: t.Pipeline = .none;
        _ = try self.dev.createGraphicsPipelines(self.device, .none, 1, @ptrCast(&pipeline_info), null, @ptrCast(&pipeline)).check();
        return pipeline;
    }

    fn destroyObjects(self: *Gpu) void {
        const dev = self.dev;
        const device = self.device;
        _ = dev.deviceWaitIdle(device);
        if (self.query_pool != .none) dev.destroyQueryPool(device, self.query_pool, null);
        if (self.fence != .none) dev.destroyFence(device, self.fence, null);
        if (self.command_pool != .none) dev.destroyCommandPool(device, self.command_pool, null);
        for (self.pipelines) |p| if (p != .none) dev.destroyPipeline(device, p, null);
        if (self.vertex_module != .none) dev.destroyShaderModule(device, self.vertex_module, null);
        if (self.fragment_module != .none) dev.destroyShaderModule(device, self.fragment_module, null);
        if (self.pipeline_layout != .none) dev.destroyPipelineLayout(device, self.pipeline_layout, null);
        if (self.descriptor_pool != .none) dev.destroyDescriptorPool(device, self.descriptor_pool, null);
        if (self.set_layout != .none) dev.destroyDescriptorSetLayout(device, self.set_layout, null);
        for (&self.uniforms) |*u| self.destroyBuffer(u);
        if (self.framebuffer != .none) dev.destroyFramebuffer(device, self.framebuffer, null);
        if (self.render_pass != .none) dev.destroyRenderPass(device, self.render_pass, null);
        if (self.target_view != .none) dev.destroyImageView(device, self.target_view, null);
        self.destroyImage(&self.target);
    }

    fn deinit(self: *Gpu) void {
        self.destroyObjects();
        self.dev.destroyDevice(self.device, null);
        self.inst.destroyInstance(self.instance, null);
        self.loader.deinit();
    }

    fn memoryType(self: *const Gpu, allowed: u32, wanted: t.MemoryPropertyFlags, unwanted: t.MemoryPropertyFlags) ?u32 {
        const unwanted_bits: u32 = @bitCast(unwanted);
        for (self.memory.types(), 0..) |kind, index| {
            if (allowed & (@as(u32, 1) << @intCast(index)) == 0) continue;
            if (!kind.property_flags.contains(wanted)) continue;
            if (@as(u32, @bitCast(kind.property_flags)) & unwanted_bits != 0) continue;
            return @intCast(index);
        }
        return null;
    }

    /// A buffer with memory of its own, mapped for good when the CPU can see it.
    fn createBuffer(self: *Gpu, size: u64, usage: t.BufferUsageFlags, wanted: t.MemoryPropertyFlags, unwanted: t.MemoryPropertyFlags) !Buffer {
        var out: Buffer = .{};
        errdefer self.destroyBuffer(&out);
        const info: t.BufferCreateInfo = .{ .size = size, .usage = usage, .sharing_mode = .exclusive };
        _ = try self.dev.createBuffer(self.device, &info, null, &out.buffer).check();
        var requirements: t.MemoryRequirements = undefined;
        self.dev.getBufferMemoryRequirements(self.device, out.buffer, &requirements);
        const memory_type = self.memoryType(requirements.memory_type_bits, wanted, unwanted) orelse return error.NoSuchMemory;
        const heap = self.memory.heaps()[self.memory.types()[memory_type].heap_index];
        if (heap.size < requirements.size * 2) return error.HeapTooSmall;
        const allocate: t.MemoryAllocateInfo = .{ .allocation_size = requirements.size, .memory_type_index = memory_type };
        _ = try self.dev.allocateMemory(self.device, &allocate, null, &out.memory).check();
        _ = try self.dev.bindBufferMemory(self.device, out.buffer, out.memory, 0).check();
        if (wanted.host_visible) {
            var mapped: ?*anyopaque = null;
            _ = try self.dev.mapMemory(self.device, out.memory, 0, t.whole_size, .{}, &mapped).check();
            out.mapped = @ptrCast(mapped.?);
        }
        return out;
    }

    fn destroyBuffer(self: *Gpu, b: *Buffer) void {
        if (b.mapped != null) self.dev.unmapMemory(self.device, b.memory);
        if (b.buffer != .none) self.dev.destroyBuffer(self.device, b.buffer, null);
        if (b.memory != .none) self.dev.freeMemory(self.device, b.memory, null);
        b.* = .{};
    }

    fn createImage(self: *Gpu, size: u32, usage: t.ImageUsageFlags) !Image {
        var out: Image = .{};
        errdefer self.destroyImage(&out);
        const info: t.ImageCreateInfo = .{
            .image_type = .@"2d",
            .format = target_format,
            .extent = .{ .width = size, .height = size, .depth = 1 },
            .mip_levels = 1,
            .array_layers = 1,
            .samples = .{ .x1 = true },
            .tiling = .optimal,
            .usage = usage,
            .sharing_mode = .exclusive,
            .initial_layout = .undefined,
        };
        _ = try self.dev.createImage(self.device, &info, null, &out.image).check();
        var requirements: t.MemoryRequirements = undefined;
        self.dev.getImageMemoryRequirements(self.device, out.image, &requirements);
        const allocate: t.MemoryAllocateInfo = .{
            .allocation_size = requirements.size,
            .memory_type_index = self.memoryType(requirements.memory_type_bits, .{ .device_local = true }, .{}) orelse
                self.memoryType(requirements.memory_type_bits, .{}, .{}).?,
        };
        _ = try self.dev.allocateMemory(self.device, &allocate, null, &out.memory).check();
        _ = try self.dev.bindImageMemory(self.device, out.image, out.memory, 0).check();
        return out;
    }

    fn destroyImage(self: *Gpu, img: *Image) void {
        if (img.image != .none) self.dev.destroyImage(self.device, img.image, null);
        if (img.memory != .none) self.dev.freeMemory(self.device, img.memory, null);
        img.* = .{};
    }

    /// Starts the primary command buffer afresh: the pool reset, as a frame
    /// in flight is reset once it has finished.
    fn beginPrimary(self: *Gpu) !void {
        _ = try self.dev.resetCommandPool(self.device, self.command_pool, .{}).check();
        _ = try self.dev.beginCommandBuffer(self.primary, &.{ .flags = .{ .one_time_submit = true } }).check();
    }

    fn timestamp(self: *Gpu, index: u32, stage: t.PipelineStageFlags) void {
        if (self.query_pool == .none) return;
        if (index == 0) self.dev.cmdResetQueryPool(self.primary, self.query_pool, 0, 2);
        self.dev.cmdWriteTimestamp(self.primary, stage, self.query_pool, index);
    }

    /// Ends, submits and waits for the primary command buffer. The GPU's own
    /// nanoseconds between the two timestamps, when there are timestamps.
    fn submitAndWait(self: *Gpu) !?u64 {
        _ = try self.dev.endCommandBuffer(self.primary).check();
        const submit: t.SubmitInfo = .{ .command_buffer_count = 1, .command_buffers = @ptrCast(&self.primary) };
        _ = try self.dev.queueSubmit(self.queue, 1, @ptrCast(&submit), self.fence).check();
        const waited = try self.dev.waitForFences(self.device, 1, @ptrCast(&self.fence), t.vk_true, fence_timeout_ns).check();
        if (waited != .success) return error.FenceTimeout;
        _ = try self.dev.resetFences(self.device, 1, @ptrCast(&self.fence)).check();
        if (self.query_pool == .none) return null;
        var ticks: [2]u64 = undefined;
        _ = try self.dev.getQueryPoolResults(self.device, self.query_pool, 0, 2, @sizeOf([2]u64), &ticks, @sizeOf(u64), .{ .x64 = true, .wait = true }).check();
        const elapsed: f64 = @floatFromInt(ticks[1] -% ticks[0]);
        return @intFromFloat(elapsed * self.props.limits.timestamp_period);
    }
};

const colour_range: t.ImageSubresourceRange = .{ .aspect_mask = .{ .color = true }, .base_mip_level = 0, .level_count = 1, .base_array_layer = 0, .layer_count = 1 };

const Buffer = struct {
    buffer: t.Buffer = .none,
    memory: t.DeviceMemory = .none,
    mapped: ?[*]u8 = null,
};

const Image = struct {
    image: t.Image = .none,
    memory: t.DeviceMemory = .none,
};

/// SPIR-V arrives as bytes, and a `VkShaderModuleCreateInfo` wants words.
fn words(comptime bytes: []const u8) [bytes.len / 4]u32 {
    var out: [bytes.len / 4]u32 = undefined;
    @memcpy(std.mem.sliceAsBytes(&out), bytes);
    return out;
}

/// The GPU times of one round's operations, for a median.
const GpuSamples = struct {
    ns: [256]u64 = undefined,
    len: usize = 0,

    fn add(self: *GpuSamples, ns: ?u64) void {
        const value = ns orelse return;
        if (self.len == self.ns.len) self.len = 0;
        self.ns[self.len] = value;
        self.len += 1;
    }

    fn median(self: *GpuSamples) ?u64 {
        if (self.len == 0) return null;
        std.mem.sort(u64, self.ns[0..self.len], {}, std.sort.asc(u64));
        return self.ns[self.len / 2];
    }
};

// -------------------------------------------------------------------------
// The cases
// -------------------------------------------------------------------------

/// Filling a table of command pointers through a resolver: what an engine
/// pays once per instance or device.
fn LoadTable(comptime Table: type) type {
    return struct {
        gpu: *Gpu,
        resolver: vk.Resolver,
        bytes: u64 = 0,

        pub fn run(self: *@This()) !void {
            const table = try vk.load(Table, self.resolver);
            std.mem.doNotOptimizeAway(&table);
        }
    };
}

const Draws = struct {
    draws: u32 = draws_per_op,
    /// Record into a secondary buffer, inside the pass, instead of the primary.
    secondary: bool = false,
    /// Change pipeline and descriptor set before every draw.
    state_changes: bool = false,
    /// Submit and wait for the fence; otherwise record only.
    submit: bool = false,
};

const DrawCase = struct {
    gpu: *Gpu,
    how: Draws,
    bytes: u64 = 0,
    gpu_samples: GpuSamples = .{},

    pub fn run(self: *DrawCase) !void {
        const gpu = self.gpu;
        const dev = gpu.dev;
        try gpu.beginPrimary();
        gpu.timestamp(0, .{ .top_of_pipe = true });

        const clear: t.ClearValue = .{ .color = .{ .float32 = .{ 0, 0, 1, 1 } } };
        const pass_begin: t.RenderPassBeginInfo = .{
            .render_pass = gpu.render_pass,
            .framebuffer = gpu.framebuffer,
            .render_area = .{ .offset = .{ .x = 0, .y = 0 }, .extent = .{ .width = target_size, .height = target_size } },
            .clear_value_count = 1,
            .clear_values = @ptrCast(&clear),
        };

        if (self.how.secondary) {
            const inheritance: t.CommandBufferInheritanceInfo = .{
                .render_pass = gpu.render_pass,
                .subpass = 0,
                .framebuffer = gpu.framebuffer,
                .occlusion_query_enable = t.vk_false,
            };
            _ = try dev.beginCommandBuffer(gpu.secondary, &.{
                .flags = .{ .one_time_submit = true, .render_pass_continue = true },
                .inheritance_info = &inheritance,
            }).check();
            recordDraws(gpu, gpu.secondary, self.how);
            _ = try dev.endCommandBuffer(gpu.secondary).check();
            dev.cmdBeginRenderPass(gpu.primary, &pass_begin, .secondary_command_buffers);
            dev.cmdExecuteCommands(gpu.primary, 1, @ptrCast(&gpu.secondary));
        } else {
            dev.cmdBeginRenderPass(gpu.primary, &pass_begin, .@"inline");
            recordDraws(gpu, gpu.primary, self.how);
        }
        dev.cmdEndRenderPass(gpu.primary);
        gpu.timestamp(1, .{ .bottom_of_pipe = true });

        if (self.how.submit) {
            self.gpu_samples.add(try gpu.submitAndWait());
        } else {
            _ = try dev.endCommandBuffer(gpu.primary).check();
        }
    }
};

/// Small triangles, each with its own push constant: one draw call each.
fn recordDraws(gpu: *Gpu, cmd: t.CommandBuffer, how: Draws) void {
    const dev = gpu.dev;
    dev.cmdBindPipeline(cmd, .graphics, gpu.pipelines[0]);
    dev.cmdBindDescriptorSets(cmd, .graphics, gpu.pipeline_layout, 0, 1, @ptrCast(&gpu.sets[0]), 0, null);
    for (0..how.draws) |k| {
        if (how.state_changes) {
            const which = k & 1;
            dev.cmdBindPipeline(cmd, .graphics, gpu.pipelines[which]);
            dev.cmdBindDescriptorSets(cmd, .graphics, gpu.pipeline_layout, 0, 1, @ptrCast(&gpu.sets[which]), 0, null);
        }
        const scale: f32 = 0.02 + @as(f32, @floatFromInt(k % 16)) * 0.001;
        dev.cmdPushConstants(cmd, gpu.pipeline_layout, .{ .vertex = true }, 0, @sizeOf(f32), &scale);
        dev.cmdDraw(cmd, 3, 1, 0, 0);
    }
}

/// A memcpy into memory the CPU has mapped: how fast the CPU can write
/// what the GPU will read.
const MappedUpload = struct {
    gpu: *Gpu,
    source: []const u8,
    destination: Buffer,
    bytes: u64,

    fn init(gpu: *Gpu, source: []const u8, wanted: t.MemoryPropertyFlags, unwanted: t.MemoryPropertyFlags) !MappedUpload {
        return .{
            .gpu = gpu,
            .source = source,
            .destination = try gpu.createBuffer(source.len, .{ .transfer_src = true, .vertex_buffer = true }, wanted, unwanted),
            .bytes = source.len,
        };
    }

    fn deinit(self: *MappedUpload) void {
        self.gpu.destroyBuffer(&self.destination);
    }

    pub fn run(self: *MappedUpload) !void {
        const into = self.destination.mapped.?[0..self.source.len];
        @memcpy(into, self.source);
        std.mem.doNotOptimizeAway(into.ptr);
    }
};

/// The upload an engine does for a buffer or texture the GPU keeps: write a
/// host-visible staging buffer, copy it on the GPU into device-local memory,
/// wait for it to land.
const StagingUpload = struct {
    gpu: *Gpu,
    source: []const u8,
    kind: enum { buffer, texture },
    staging: Buffer,
    device_buffer: Buffer = .{},
    texture: Image = .{},
    bytes: u64,
    gpu_samples: GpuSamples = .{},

    fn init(gpu: *Gpu, source: []const u8, kind: @FieldType(StagingUpload, "kind")) !StagingUpload {
        var self: StagingUpload = .{
            .gpu = gpu,
            .source = source,
            .kind = kind,
            .staging = try gpu.createBuffer(source.len, .{ .transfer_src = true }, .{ .host_visible = true, .host_coherent = true }, .{ .device_local = true }),
            .bytes = source.len,
        };
        errdefer self.deinit();
        switch (kind) {
            .buffer => self.device_buffer = try gpu.createBuffer(source.len, .{ .transfer_dst = true, .vertex_buffer = true }, .{ .device_local = true }, .{}),
            .texture => self.texture = try gpu.createImage(texture_size, .{ .transfer_dst = true, .sampled = true }),
        }
        return self;
    }

    fn deinit(self: *StagingUpload) void {
        self.gpu.destroyBuffer(&self.staging);
        self.gpu.destroyBuffer(&self.device_buffer);
        self.gpu.destroyImage(&self.texture);
    }

    pub fn run(self: *StagingUpload) !void {
        const gpu = self.gpu;
        const dev = gpu.dev;
        const cmd = gpu.primary;
        @memcpy(self.staging.mapped.?[0..self.source.len], self.source);

        try gpu.beginPrimary();
        gpu.timestamp(0, .{ .top_of_pipe = true });
        switch (self.kind) {
            .buffer => {
                const region: t.BufferCopy = .{ .src_offset = 0, .dst_offset = 0, .size = self.source.len };
                dev.cmdCopyBuffer(cmd, self.staging.buffer, self.device_buffer.buffer, 1, @ptrCast(&region));
            },
            .texture => {
                const to_copy: t.ImageMemoryBarrier = .{
                    .src_access_mask = .{ .shader_read = true },
                    .dst_access_mask = .{ .transfer_write = true },
                    .old_layout = .undefined,
                    .new_layout = .transfer_dst_optimal,
                    .src_queue_family_index = t.queue_family_ignored,
                    .dst_queue_family_index = t.queue_family_ignored,
                    .image = self.texture.image,
                    .subresource_range = colour_range,
                };
                dev.cmdPipelineBarrier(cmd, .{ .fragment_shader = true }, .{ .transfer = true }, .{}, 0, null, 0, null, 1, @ptrCast(&to_copy));
                const region: t.BufferImageCopy = .{
                    .buffer_offset = 0,
                    .buffer_row_length = 0,
                    .buffer_image_height = 0,
                    .image_subresource = .{ .aspect_mask = .{ .color = true }, .mip_level = 0, .base_array_layer = 0, .layer_count = 1 },
                    .image_offset = .{ .x = 0, .y = 0, .z = 0 },
                    .image_extent = .{ .width = texture_size, .height = texture_size, .depth = 1 },
                };
                dev.cmdCopyBufferToImage(cmd, self.staging.buffer, self.texture.image, .transfer_dst_optimal, 1, @ptrCast(&region));
                const to_sample: t.ImageMemoryBarrier = .{
                    .src_access_mask = .{ .transfer_write = true },
                    .dst_access_mask = .{ .shader_read = true },
                    .old_layout = .transfer_dst_optimal,
                    .new_layout = .shader_read_only_optimal,
                    .src_queue_family_index = t.queue_family_ignored,
                    .dst_queue_family_index = t.queue_family_ignored,
                    .image = self.texture.image,
                    .subresource_range = colour_range,
                };
                dev.cmdPipelineBarrier(cmd, .{ .transfer = true }, .{ .fragment_shader = true }, .{}, 0, null, 0, null, 1, @ptrCast(&to_sample));
            },
        }
        gpu.timestamp(1, .{ .bottom_of_pipe = true });
        self.gpu_samples.add(try gpu.submitAndWait());
    }
};

// -------------------------------------------------------------------------
// Timing and the fluxion-bench-v1 file
// -------------------------------------------------------------------------

const max_rounds = 64;
const min_round_ns = 30 * std.time.ns_per_ms;

const Options = struct {
    out_path: ?[]const u8 = null,
    only: ?[]const u8 = null,
    rounds: usize = 9,
};

/// How a case's figures are worked out from its per-operation time.
const Per = struct {
    /// Things done per operation, for `<unit_name>` a second. Zero: none.
    units: u64 = 0,
    unit_name: []const u8 = "",
};

/// A figure measured beside the time, for a case's `extra`.
const Figure = struct {
    case: []const u8,
    key: []const u8,
    value: f64,
};

const Result = struct {
    name: []const u8,
    ns_median: u64,
    ns_p95: u64,
    iters: u64,
    bytes: u64,
    per: Per,
};

const Bench = struct {
    io: Io,
    arena: Allocator,
    out: *Io.Writer,
    options: Options,
    device_name: []const u8 = "none",
    results: std.ArrayList(Result) = .empty,
    figures: std.ArrayList(Figure) = .empty,

    fn header(self: *Bench) !void {
        try self.out.print("{s:<44}{s:>12}{s:>12}{s:>8}{s:>16}\n", .{ "case", "median", "p95", "spread", "rate" });
    }

    /// Times `case.run()`: once to warm up and size a round, then `rounds`
    /// rounds of at least 30 ms each. The result is per operation.
    fn run(self: *Bench, name: []const u8, case: anytype, per: Per) !void {
        if (self.options.only) |o| if (std.mem.indexOf(u8, name, o) == null) return;
        const start = Io.Timestamp.now(self.io, .awake);
        try case.run();
        const once = @max(nanosSince(self.io, start), 1);
        const reps: u64 = @max(1, min_round_ns / once);

        var samples: [max_rounds]u64 = undefined;
        const rounds = self.options.rounds;
        for (samples[0..rounds]) |*sample| {
            const t0 = Io.Timestamp.now(self.io, .awake);
            for (0..reps) |_| try case.run();
            sample.* = nanosSince(self.io, t0) / reps;
        }
        std.mem.sort(u64, samples[0..rounds], {}, std.sort.asc(u64));
        const p95_index = @min(rounds - 1, (rounds * 95 + 99) / 100 - 1);
        const r: Result = .{
            .name = name,
            .ns_median = @max(samples[rounds / 2], 1),
            .ns_p95 = samples[p95_index],
            .iters = reps * rounds,
            .bytes = case.bytes,
            .per = per,
        };
        try self.results.append(self.arena, r);
        try self.print(r);
    }

    fn find(self: *Bench, name: []const u8) ?Result {
        for (self.results.items) |r| if (std.mem.eql(u8, r.name, name)) return r;
        return null;
    }

    /// Adds a figure to a case already timed; nothing if it was not.
    fn annotate(self: *Bench, case: []const u8, key: []const u8, value: f64) !void {
        if (self.find(case) == null) return;
        try self.figures.append(self.arena, .{ .case = case, .key = key, .value = value });
        try self.out.print("  {s}: {s} = {d:.3}\n", .{ case, key, value });
    }

    /// The GPU's own time for a case, from its timestamp queries, and the
    /// rate `bytes` moved at by it.
    fn gpuTime(self: *Bench, case: []const u8, samples: *GpuSamples, bytes: u64) !void {
        const ns = samples.median() orelse return;
        try self.annotate(case, "gpu_ns", @floatFromInt(ns));
        if (bytes != 0 and ns != 0) try self.annotate(case, "gpu_gb_s", @as(f64, @floatFromInt(bytes)) / @as(f64, @floatFromInt(ns)));
    }

    fn print(self: *Bench, r: Result) !void {
        try self.out.print("{s:<44}{d:>9.3} ms{d:>9.3} ms{d:>7.1}%", .{
            r.name, ms(r.ns_median), ms(r.ns_p95), spreadPct(r),
        });
        if (r.per.units != 0) try self.out.print("{d:>14.0} {s}", .{ rate(r), r.per.unit_name });
        if (r.bytes != 0) try self.out.print("{d:>10.2} GB/s", .{@as(f64, @floatFromInt(r.bytes)) / @as(f64, @floatFromInt(r.ns_median))});
        try self.out.writeAll("\n");
        try self.out.flush();
    }

    fn finish(self: *Bench, gpa: Allocator) !void {
        const path = self.options.out_path orelse return;
        var j: Io.Writer.Allocating = .init(gpa);
        defer j.deinit();
        const w = &j.writer;
        try w.print("{{\"schema\": \"fluxion-bench-v1\", \"lib\": \"{s}\", \"machine\": {{\"cpu\": \"{s}\", \"arch\": \"{s}\", \"os\": \"{s}\", \"gpus\": [", .{
            lib_name, builtin.cpu.model.name, @tagName(builtin.cpu.arch), @tagName(builtin.os.tag),
        });
        try std.json.Stringify.encodeJsonString(self.device_name, .{}, w);
        try w.print("]}}, \"optimize\": \"{s}\", \"rounds\": {d},\n \"results\": [\n", .{ @tagName(builtin.mode), self.options.rounds });
        for (self.results.items, 0..) |r, k| {
            try w.print("  {{\"lib\": \"{s}\", \"case\": \"{s}\", \"better\": \"lower\", \"ns_median\": {d}, \"ns_p95\": {d}, \"bytes\": {d}, \"iters\": {d}, \"extra\": {{\"spread_pct\": {d:.2}", .{
                lib_name, r.name, r.ns_median, r.ns_p95, r.bytes, r.iters, spreadPct(r),
            });
            if (r.per.units != 0) try w.print(", \"{s}\": {d:.0}", .{ r.per.unit_name, rate(r) });
            if (r.bytes != 0) try w.print(", \"gb_s\": {d:.3}", .{@as(f64, @floatFromInt(r.bytes)) / @as(f64, @floatFromInt(r.ns_median))});
            for (self.figures.items) |f| if (std.mem.eql(u8, f.case, r.name)) try w.print(", \"{s}\": {d:.3}", .{ f.key, f.value });
            try w.print("}}}}{s}\n", .{if (k + 1 < self.results.items.len) "," else ""});
        }
        try w.writeAll(" ]}\n");
        try Io.Dir.cwd().writeFile(self.io, .{ .sub_path = path, .data = j.written() });
        try self.out.print("wrote {s}\n", .{path});
    }
};

fn nanosSince(io: Io, start: Io.Timestamp) u64 {
    const elapsed = start.durationTo(Io.Timestamp.now(io, .awake));
    return @intCast(elapsed.nanoseconds);
}

fn ms(ns: u64) f64 {
    return @as(f64, @floatFromInt(ns)) / 1e6;
}

fn spreadPct(r: Result) f64 {
    const median: f64 = @floatFromInt(r.ns_median);
    return 100 * (@as(f64, @floatFromInt(r.ns_p95)) - median) / median;
}

fn rate(r: Result) f64 {
    return @as(f64, @floatFromInt(r.per.units)) / (@as(f64, @floatFromInt(r.ns_median)) / 1e9);
}
