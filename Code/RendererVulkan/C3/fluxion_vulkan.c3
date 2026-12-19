// SPDX-License-Identifier: MIT OR Apache-2.0
<*
 Fluxion Vulkan for C3: the Vulkan loader found at run time and the command
 tables filled through the C core (../fluxion_vulkan.h). The tables hold each
 command's address (fluxion_vulkan_tables.c3, generated), to be called through
 a function type of your own. Link fluxion_vulkan_static and
 fluxion_dyn_static (`zig build native`), or the shared fluxion_vulkan.

 ```c3
 import fluxion::renderervulkan;

 renderervulkan::Loader vk;
 renderervulkan::open(&vk)!;
 renderervulkan::GlobalCommands g;
 renderervulkan::load_global(&g, vk.get_instance_proc_addr)!;
 ```
*>
module fluxion::renderervulkan;

const uint ABI_VERSION = 1;
const uint SCOPE_GLOBAL = 0;
const uint SCOPE_INSTANCE = 1;
const uint SCOPE_DEVICE = 2;
const uint QUEUE_GRAPHICS = 0x1;
const uint QUEUE_COMPUTE = 0x2;
const uint QUEUE_TRANSFER = 0x4;
const uint NO_FAMILY = 0xFFFF_FFFF;

alias GetProcAddr = fn void*(void* handle, ZString name);

<* fx_vk_loader *>
struct Loader
{
	void* library;
	GetProcAddr get_instance_proc_addr;
	ZString name;
}

<* fx_dyn_report *>
struct Report
{
	usz requested;
	usz loaded;
	usz absent;
	usz missing;
	usz first_missing;
}

<* VkQueueFamilyProperties *>
struct QueueFamily
{
	uint queue_flags;
	uint queue_count;
	uint timestamp_valid_bits;
	uint[3] min_image_transfer_granularity;
}

extern fn uint fx_vk_abi_version();
extern fn CInt fx_vk_open(Loader* out);
extern fn CInt fx_vk_open_path(ZString path, Loader* out);
extern fn void fx_vk_close(Loader* loader);
extern fn ZString fx_vk_candidate(usz index);
extern fn CInt fx_vk_load_global(GlobalCommands* table, GetProcAddr get, Report* report);
extern fn CInt fx_vk_load_instance(InstanceCommands* table, GetProcAddr get, void* instance, Report* report);
extern fn CInt fx_vk_load_device(DeviceCommands* table, GetProcAddr get, void* device, Report* report);
extern fn ZString fx_vk_command_name(uint scope, usz index);
extern fn usz fx_vk_version_format(uint version, char* out, usz cap);
extern fn usz fx_vk_driver_version_format(uint vendor, uint version, char* out, usz cap);
extern fn ZString fx_vk_result_name(CInt result);
extern fn uint fx_vk_queue_family(QueueFamily* families, uint count, uint wanted);

excuse { NO_VULKAN, COMMAND_MISSING }

fn void? open(Loader* out)
{
	if (fx_vk_open(out) != 0) return NO_VULKAN~;
}

fn void Loader.close(&self) => fx_vk_close(self);

fn void? load_global(GlobalCommands* table, GetProcAddr get, Report* report = null)
{
	if (fx_vk_load_global(table, get, report) != 0) return COMMAND_MISSING~;
}

fn void? load_instance(InstanceCommands* table, GetProcAddr get, void* instance, Report* report = null)
{
	if (fx_vk_load_instance(table, get, instance, report) != 0) return COMMAND_MISSING~;
}

fn void? load_device(DeviceCommands* table, GetProcAddr get, void* device, Report* report = null)
{
	if (fx_vk_load_device(table, get, device, report) != 0) return COMMAND_MISSING~;
}

macro uint make_version(uint major, uint minor, uint patch) => major << 22 | minor << 12 | patch;

<* "1.3.280", written into buffer. *>
fn String version_text(uint version, char[] buffer)
{
	usz n = fx_vk_version_format(version, buffer.ptr, buffer.len);
	return (String)buffer[:n < buffer.len ? n : buffer.len - 1];
}

<* The family with every wanted capability and the fewest others; NO_FAMILY when none. *>
fn uint queue_family(QueueFamily[] families, uint wanted) => fx_vk_queue_family(families.ptr, (uint)families.len, wanted);
