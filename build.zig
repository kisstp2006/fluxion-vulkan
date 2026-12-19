// SPDX-License-Identifier: MIT OR Apache-2.0

const std = @import("std");

const c_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" };
const c_shared_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror", "-DFX_VK_SHARED", "-DFX_VK_BUILD" };
const core_dir = "Code/RendererVulkan/";
const test_dir = "UnitTests/RendererTest/Vulkan/";

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    // The core is always optimised: a Debug build of it says nothing.
    const core_optimize: std.lang.Optimize = if (optimize == .debug) .fast else optimize;

    const dyn_static = dynCore(b, target, core_optimize);
    const static = coreLibrary(b, target, core_optimize, "fluxion_vulkan_static", .static, dyn_static);
    const shared = coreLibrary(b, target, core_optimize, "fluxion_vulkan", .dynamic, dyn_static);

    const native = b.step("native", "Build the C core as a shared and a static library, with its headers");
    native.dependOn(&b.addInstallArtifact(static, .{}).step);
    native.dependOn(&b.addInstallArtifact(dyn_static, .{}).step);
    native.dependOn(&b.addInstallArtifact(shared, .{}).step);
    b.getInstallStep().dependOn(native);

    // zig build test: the C API from C, against a stand-in loader and, where
    // there is one, this machine's Vulkan.
    const c_test_mod = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
    includes(b, c_test_mod);
    c_test_mod.addCSourceFile(.{ .file = b.path(test_dir ++ "native_c.c"), .flags = c_flags });
    c_test_mod.linkLibrary(static);
    c_test_mod.linkLibrary(dyn_static);
    const c_test = b.addExecutable(.{ .name = "fluxion-vulkan-c-tests", .root_module = c_test_mod });
    const run_c_test = b.addRunArtifact(c_test);
    run_c_test.expectExitCode(0);
    const test_step = b.step("test", "Run the C API tests");
    test_step.dependOn(&run_c_test.step);

    // zig build bench [-- --out vulkan.json]: loading the tables, recording and
    // submitting draws, uploading memory, on this machine's GPU.
    const bench_mod = b.createModule(.{ .target = target, .optimize = core_optimize, .link_libc = true });
    includes(b, bench_mod);
    bench_mod.addCSourceFile(.{ .file = b.path("Tools/Bench/bench.c"), .flags = c_flags });
    bench_mod.linkLibrary(static);
    bench_mod.linkLibrary(dyn_static);
    const bench = b.addExecutable(.{ .name = "fluxion-vulkan-bench", .root_module = bench_mod });
    const run_bench = b.addRunArtifact(bench);
    run_bench.addFileArg(b.path("Data/Shaders/triangle.vert.spv"));
    run_bench.addFileArg(b.path("Data/Shaders/triangle.frag.spv"));
    run_bench.addPassthruArgs();
    b.step("bench", "Time loading the tables, drawing and uploading on this machine's GPU").dependOn(&run_bench.step);

    // zig build test-managed: the C# layer against the shared library.
    const dotnet = b.option([]const u8, "dotnet", "Path to the .NET SDK's dotnet") orelse "dotnet";
    const managed = b.addSystemCommand(&.{ dotnet, "run", "--project" });
    managed.addFileArg(b.path(test_dir ++ "Fluxion.Vulkan.Tests/Fluxion.Vulkan.Tests.csproj"));
    managed.addArgs(&.{ "--configuration", "Release" });
    managed.addDirectoryArg2(shared.getEmittedBin().dirname(), .{ .prefix = "--property:FluxionVulkanNativeDir=", .make_absolute = true });
    b.step("test-managed", "Run the C# layer's tests (.NET 10)").dependOn(&managed.step);

    // zig build test-c3: the C3 module's tests, against the static libraries.
    const c3c = b.option([]const u8, "c3c", "Path to the C3 compiler (c3c)") orelse "c3c";
    const c3 = b.addSystemCommand(&.{ c3c, "compile-test", "--test-quiet" });
    c3.addFileArg2(b.path(core_dir ++ "C3/fluxion_vulkan_tables.c3"), .{ .make_absolute = true });
    c3.addFileArg2(b.path(core_dir ++ "C3/fluxion_vulkan.c3"), .{ .make_absolute = true });
    c3.addFileArg2(b.path(test_dir ++ "fluxion_vulkan_test.c3"), .{ .make_absolute = true });
    for ([_]*std.Build.Step.Compile{ static, dyn_static }) |lib| {
        c3.addArg("-l");
        c3.addFileArg2(lib.getEmittedBin(), .{ .make_absolute = true });
    }
    c3.addArg("--obj-out");
    _ = c3.addOutputDirectoryArg2("c3-obj", .{ .make_absolute = true });
    c3.addArg("-o");
    _ = c3.addOutputFileArg2("fluxion-vulkan-c3-tests", .{ .make_absolute = true });
    const c3_scratch = b.addWriteFiles();
    _ = c3_scratch.add("README", "c3c working directory");
    c3.setCwd(c3_scratch.getDirectory());
    b.step("test-c3", "Run the C3 module's tests").dependOn(&c3.step);
}

/// The headers the core and everything over it include: its own, Fluxion
/// Dyn's and the Fluxion Foundation's.
fn includes(b: *std.Build, m: *std.Build.Module) void {
    m.addIncludePath(b.path(core_dir));
    m.addIncludePath(b.path(core_dir ++ "Implementation"));
    m.addIncludePath(b.dependency("fluxion_dyn", .{}).path("Code/Foundation/System"));
    m.addIncludePath(b.dependency("vulkan_headers", .{}).path("include"));
    const foundation = b.dependency("fluxion_foundation", .{});
    m.addIncludePath(foundation.path("Code/Foundation/Basics"));
    m.addIncludePath(foundation.path("Code/Foundation/Testing"));
}

/// Fluxion Dyn's C core, built here from its source: what opens the Vulkan
/// loader.
fn dynCore(b: *std.Build, target: std.Build.ResolvedTarget, optimize: std.lang.Optimize) *std.Build.Step.Compile {
    const windows = target.result.os.tag == .windows;
    const m = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = !windows, .pic = true });
    includes(b, m);
    m.addCSourceFile(.{ .file = b.dependency("fluxion_dyn", .{}).path("Code/Foundation/System/Implementation/fluxion_dyn.c"), .flags = c_flags });
    if (windows) m.linkSystemLibrary("kernel32", .{});
    const lib = b.addLibrary(.{ .name = "fluxion_dyn_static", .linkage = .static, .root_module = m });
    // Its stack probes (__chkstk_ms on Windows) come from compiler-rt, which a
    // C3 or C program linking this library does not otherwise have.
    lib.bundle_compiler_rt = true;
    lib.installHeader(b.dependency("fluxion_dyn", .{}).path("Code/Foundation/System/fluxion_dyn.h"), "fluxion_dyn.h");
    return lib;
}

fn coreLibrary(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.lang.Optimize,
    name: []const u8,
    linkage: std.builtin.LinkMode,
    dyn_static: *std.Build.Step.Compile,
) *std.Build.Step.Compile {
    const shared = linkage == .dynamic;
    const m = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = target.result.os.tag != .freestanding, .pic = true });
    includes(b, m);
    m.addCSourceFile(.{ .file = b.path(core_dir ++ "Implementation/fluxion_vulkan.c"), .flags = if (shared) c_shared_flags else c_flags });
    // The shared library carries the loader inside it, so C# and C3 load one file.
    if (shared) m.linkLibrary(dyn_static);
    const lib = b.addLibrary(.{ .name = name, .linkage = linkage, .root_module = m });
    lib.installHeader(b.path(core_dir ++ "fluxion_vulkan.h"), "fluxion_vulkan.h");
    lib.installHeader(b.path(core_dir ++ "fluxion_vulkan_tables.h"), "fluxion_vulkan_tables.h");
    lib.installHeadersDirectory(b.dependency("vulkan_headers", .{}).path("include/vulkan"), "vulkan", .{});
    lib.installHeadersDirectory(b.dependency("vulkan_headers", .{}).path("include/vk_video"), "vk_video", .{});
    lib.installHeader(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/fluxion_basics.h"), "fluxion_basics.h");
    return lib;
}
