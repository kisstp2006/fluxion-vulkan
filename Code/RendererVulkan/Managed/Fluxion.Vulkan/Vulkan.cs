// SPDX-License-Identifier: MIT OR Apache-2.0
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Fluxion.Vulkan;

/// <summary>The Vulkan loader, opened (fx_vk_loader).</summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct VulkanLoader
{
    public nint Library;
    /// <summary>vkGetInstanceProcAddr: everything else comes out of it.</summary>
    public delegate* unmanaged<nint, byte*, nint> GetInstanceProcAddr;
    public byte* NamePointer;

    public readonly string Name => Marshal.PtrToStringUTF8((nint)NamePointer) ?? "";
}

/// <summary>What a load found (fx_dyn_report).</summary>
[StructLayout(LayoutKind.Sequential)]
public struct LoadReport
{
    public nuint Requested, Loaded, Absent, Missing, FirstMissing;
}

/// <summary>VkQueueFamilyProperties.</summary>
[StructLayout(LayoutKind.Sequential)]
public struct QueueFamily
{
    public uint QueueFlags, QueueCount, TimestampValidBits;
    public uint GranularityWidth, GranularityHeight, GranularityDepth;
}

public enum CommandScope : uint { Global = 0, Instance = 1, Device = 2 }

public sealed class VulkanException(string message, int result = 0) : Exception(message)
{
    public int Result { get; } = result;
}

/// <summary>Finding Vulkan and filling the command tables, through the C core.</summary>
public static unsafe partial class Vulkan
{
    private const string Lib = "fluxion_vulkan";

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial uint fx_vk_abi_version();
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial int fx_vk_open(VulkanLoader* loader);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial void fx_vk_close(VulkanLoader* loader);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial int fx_vk_load_global(GlobalCommands* table, nint get, LoadReport* report);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial int fx_vk_load_instance(InstanceCommands* table, nint get, nint instance, LoadReport* report);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial int fx_vk_load_device(DeviceCommands* table, nint get, nint device, LoadReport* report);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial byte* fx_vk_command_name(uint scope, nuint index);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial nuint fx_vk_version_format(uint version, byte* text, nuint capacity);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial nuint fx_vk_driver_version_format(uint vendor, uint version, byte* text, nuint capacity);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial byte* fx_vk_result_name(int result);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial uint fx_vk_queue_family(QueueFamily* families, uint count, uint wanted);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] private static partial void fx_vk_copy_to_mapped(void* mapped, void* source, nuint size);

    public static uint AbiVersion => fx_vk_abi_version();

    /// <summary>Open the platform's Vulkan loader; null where there is none.</summary>
    public static VulkanLoader? Open()
    {
        VulkanLoader l;
        return fx_vk_open(&l) == 0 ? l : null;
    }

    public static void Close(ref VulkanLoader loader) { fixed (VulkanLoader* p = &loader) fx_vk_close(p); }

    public static LoadReport Load(ref GlobalCommands table, nint getInstanceProcAddr)
    {
        LoadReport r;
        fixed (GlobalCommands* t = &table) Ensure(fx_vk_load_global(t, getInstanceProcAddr, &r), CommandScope.Global, r);
        return r;
    }

    public static LoadReport Load(ref InstanceCommands table, nint getInstanceProcAddr, nint instance)
    {
        LoadReport r;
        fixed (InstanceCommands* t = &table) Ensure(fx_vk_load_instance(t, getInstanceProcAddr, instance, &r), CommandScope.Instance, r);
        return r;
    }

    /// <summary>The device's commands, asked of its own vkGetDeviceProcAddr (pass the instance table's).</summary>
    public static LoadReport Load(ref DeviceCommands table, nint getDeviceProcAddr, nint device)
    {
        LoadReport r;
        fixed (DeviceCommands* t = &table) Ensure(fx_vk_load_device(t, getDeviceProcAddr, device, &r), CommandScope.Device, r);
        return r;
    }

    private static void Ensure(int result, CommandScope scope, LoadReport r)
    {
        if (result != 0) throw new VulkanException($"{CommandName(scope, (int)r.FirstMissing)} is missing", result);
    }

    public static string CommandName(CommandScope scope, int index) => Marshal.PtrToStringUTF8((nint)fx_vk_command_name((uint)scope, (nuint)index)) ?? "";

    public static uint MakeVersion(uint major, uint minor, uint patch) => major << 22 | minor << 12 | patch;

    public static string VersionText(uint version)
    {
        byte* text = stackalloc byte[48];
        fx_vk_version_format(version, text, 48);
        return Marshal.PtrToStringUTF8((nint)text)!;
    }

    public static string DriverVersionText(uint vendor, uint version)
    {
        byte* text = stackalloc byte[48];
        fx_vk_driver_version_format(vendor, version, text, 48);
        return Marshal.PtrToStringUTF8((nint)text)!;
    }

    public static string? ResultName(int result) => Marshal.PtrToStringUTF8((nint)fx_vk_result_name(result));

    /// <summary>The family with every wanted capability and the fewest others; null when none.</summary>
    public static uint? QueueFamilyFor(ReadOnlySpan<QueueFamily> families, uint wanted)
    {
        fixed (QueueFamily* f = families)
        {
            uint i = fx_vk_queue_family(f, (uint)families.Length, wanted);
            return i == uint.MaxValue ? null : i;
        }
    }

    /// <summary>Copy into mapped memory, streaming past the caches for large copies.</summary>
    public static void CopyToMapped(nint mapped, ReadOnlySpan<byte> source)
    {
        fixed (byte* s = source) fx_vk_copy_to_mapped((void*)mapped, s, (nuint)source.Length);
    }
}
