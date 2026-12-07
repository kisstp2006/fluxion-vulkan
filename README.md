# Fluxion Vulkan

Finding Vulkan at run time, and turning its names into function pointers. A C
core with a C3 module and a C# layer over it; the library opening is
[Fluxion Dyn](https://github.com/kisstp2006/fluxion-dyn), the types are
[Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers)' own
(`vulkan_core.h`, 1.4.350, without prototypes).

Vulkan is never linked against: there is no `libvulkan` on the command line and
no import library. The loader is opened by name (`vulkan-1.dll`,
`libvulkan.so.1`, `libvulkan.1.dylib`, MoltenVK...) and `vkGetInstanceProcAddr`
is the one symbol looked up in it; everything else comes out of that function,
so a program on a machine with no driver still starts.

| Call | What it does |
| --- | --- |
| `fx_vk_open`, `fx_vk_open_path`, `fx_vk_close` | Find and open the loader, and the one function everything comes from. |
| `fx_vk_load_global`, `_instance`, `_device` | Fill a table: `fx_vk_global` (4 commands), `fx_vk_instance` (33), `fx_vk_device` (135). A Vulkan 1.0 command that is missing is named (`report.first_missing`, `fx_vk_command_name`); a later or extension one is `NULL`, and a promoted one is also looked for under its `KHR` name. |
| `fx_vk_version_format`, `fx_vk_driver_version_format` | `1.3.280`, and a driver version in its vendor's own packing (NVIDIA, Intel on Windows). |
| `fx_vk_has_extension`, `_first_missing`, `_supported` | The questions anyone asks of a list of extension names. |
| `fx_vk_queue_family` | The family with every wanted capability and the fewest others: the dedicated one where there is one. |
| `fx_vk_copy_to_mapped` | A copy into mapped memory that streams past the caches once it is large. |

```c
fx_vk_loader vk;
if (fx_vk_open(&vk) != VK_SUCCESS) return;          /* no Vulkan here */
fx_vk_global g;
fx_vk_load_global(&g, vk.get_instance_proc_addr, NULL);
g.createInstance(&info, NULL, &instance);
fx_vk_instance in;
fx_vk_load_instance(&in, vk.get_instance_proc_addr, instance, NULL);
in.createDevice(gpu, &device_info, NULL, &device);
fx_vk_device d;
fx_vk_load_device(&d, in.getDeviceProcAddr, device, NULL);
```

A device's commands are asked of the device's own `vkGetDeviceProcAddr` (the
driver's, or the first layer's), except the ten the loader has to see
(`vkDestroyDevice`, `vkCreateSwapchainKHR`, debug utils), which still go through
the loader. Against the Zig library this replaced, on a GTX 1660 Ti: loading the
device table is about 2% faster, everything else (the instance table, recording,
submitting, uploading) is the same time to within a few per cent, because it is
the loader's, the driver's or the bus's time rather than this library's.

The tables are generated: `Tools/vk_commands.spec` lists the commands, and
`python Tools/gen_vk.py` writes the C header and table, the C3 structs and the
C# structs from it. To add a command, add its line and run it again.

## Layout

| Folder | What is in it |
| --- | --- |
| `Code/RendererVulkan/` | The C header (`fluxion_vulkan.h`, and `fluxion_vulkan_tables.h`, generated), the core (`Implementation/`), the C3 module (`C3/`) and the C# layer (`Managed/Fluxion.Vulkan/`). |
| `UnitTests/RendererTest/Vulkan/` | The C, C3 and C# tests: a stand-in loader always, and this machine's Vulkan where there is one. |
| `Tools/` | The command list and the generator; the benchmark (`Tools/Bench/`). |
| `Data/Shaders/` | The benchmark's SPIR-V. |

## Build

```bash
zig build test                    # the C API's tests
zig build native                  # fluxion_vulkan (shared, with the loader inside), fluxion_vulkan_static, fluxion_dyn_static
zig build test-c3 -Dc3c=<c3c>     # the C3 module
zig build test-managed            # the C# layer (.NET 10)
zig build bench [-- --out vulkan.json]  # tables, draws and uploads on this machine's GPU
```

The Zig API (`src/`) and its registry generator were replaced by this C core on
2026-12-07; a Zig program uses the C header (`@cImport` or `addTranslateC`).
Versions up to 0.2 are the Zig library, and the examples moved to
[Fluxion Examples](https://github.com/kisstp2006/fluxion-examples).

## License


`SPDX-License-Identifier: BSL-1.0`

[Boost Software License 1.0](LICENSE) - permissive, and short enough to read
in a minute: use it, change it, ship it, in anything. The one obligation is
that the copyright notice and the licence text travel with the *source*; a
binary built from it carries nothing, which is the difference from MIT and
BSD and the reason this is the usual choice for a library that ends up
compiled into somebody else's program.

Fluxion libraries are licensed by layer: the foundation is CC0, the engine
infrastructure this one belongs to is BSL-1.0, and what builds on top of it
is BSD.
