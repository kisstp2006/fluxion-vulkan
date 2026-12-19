// SPDX-License-Identifier: MIT OR Apache-2.0
using System.Runtime.InteropServices;
using Fluxion.Vulkan;

static unsafe class Program
{
    static int checks;

    static void Check(bool condition, string what)
    {
        checks++;
        if (!condition) throw new Exception("check failed: " + what);
    }

    [UnmanagedCallersOnly] static void StandIn() { }
    // Answers every name but vkGetDeviceProcAddr, so a device's commands are
    // asked of this look-up itself.
    [UnmanagedCallersOnly] static nint Answer(nint handle, byte* name) =>
        Marshal.PtrToStringUTF8((nint)name) == "vkGetDeviceProcAddr" ? 0 : (nint)(delegate* unmanaged<void>)&StandIn;
    [UnmanagedCallersOnly] static nint RefuseDraw(nint handle, byte* name) =>
        Marshal.PtrToStringUTF8((nint)name) is "vkCmdDraw" or "vkGetDeviceProcAddr" ? 0 : (nint)(delegate* unmanaged<void>)&StandIn;

    static int Main()
    {
        Check(Vulkan.AbiVersion == 1, "abi");
        var standIn = (nint)(delegate* unmanaged<void>)&StandIn;
        var global = new GlobalCommands();
        Check(Vulkan.Load(ref global, (nint)(delegate* unmanaged<nint, byte*, nint>)&Answer).Loaded == 4, "global table");
        Check(global.CreateInstance == standIn, "createInstance filled");
        var device = new DeviceCommands();
        Check(Vulkan.Load(ref device, (nint)(delegate* unmanaged<nint, byte*, nint>)&Answer, 1).Loaded == 135, "device table");
        try
        {
            Vulkan.Load(ref device, (nint)(delegate* unmanaged<nint, byte*, nint>)&RefuseDraw, 1);
            Check(false, "throws");
        }
        catch (VulkanException e)
        {
            Check(e.Message == "vkCmdDraw is missing", "names the missing command");
        }

        Check(Vulkan.VersionText(Vulkan.MakeVersion(1, 3, 280)) == "1.3.280", "version");
        Check(Vulkan.DriverVersionText(0x10DE, 551u << 22 | 61u << 14) == "551.61.0.0", "nvidia driver");
        Check(Vulkan.ResultName(-4) == "VK_ERROR_DEVICE_LOST", "result name");
        QueueFamily[] families = [new() { QueueFlags = 3, QueueCount = 1 }, new() { QueueFlags = 2, QueueCount = 1 }];
        Check(Vulkan.QueueFamilyFor(families, 2) == 1 && Vulkan.QueueFamilyFor(families, 8) == null, "queue family");
        var from = new byte[1 << 20];
        new Random(7).NextBytes(from);
        var to = new byte[from.Length];
        fixed (byte* t = to) Vulkan.CopyToMapped((nint)t, from);
        Check(from.AsSpan().SequenceEqual(to), "copy");

        if (Vulkan.Open() is { } loader)
        {
            Check(loader.GetInstanceProcAddr != null && loader.Name.Length > 0, "loader opened");
            var g = new GlobalCommands();
            Vulkan.Load(ref g, (nint)loader.GetInstanceProcAddr);
            Check(g.CreateInstance != 0, "the real createInstance");
            Vulkan.Close(ref loader);
            Check(loader.Library == 0, "closed");
        }

        Console.WriteLine($"Fluxion.Vulkan: {checks} checks passed");
        return 0;
    }
}
