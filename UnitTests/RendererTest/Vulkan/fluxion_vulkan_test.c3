// SPDX-License-Identifier: MIT OR Apache-2.0
// The C3 module: tables filled from a stand-in look-up, and the helpers. Run
// with `zig build test-c3 -Dc3c=<path to c3c>`.
module fluxion::renderervulkan::tests;
import fluxion::renderervulkan;
import std::core::test;

fn void stand_in() {}
// Every name but vkGetDeviceProcAddr, so a device's commands are asked of
// this look-up itself.
fn void* answer(void* handle, ZString name) => name.str_view() == "vkGetDeviceProcAddr" ? null : &stand_in;

fn void fills_the_tables() @test
{
	renderervulkan::GlobalCommands g;
	renderervulkan::Report report;
	renderervulkan::load_global(&g, &answer, &report)!!;
	assert(report.loaded == report.requested && g.createInstance == &stand_in);
	renderervulkan::DeviceCommands d;
	renderervulkan::load_device(&d, &answer, (void*)1)!!;
	assert(d.cmdDraw == &stand_in);
	assert(renderervulkan::fx_vk_command_name(renderervulkan::SCOPE_DEVICE, 0) != null);
}

fn void helpers() @test
{
	char[32] buffer;
	assert(renderervulkan::version_text(renderervulkan::make_version(1, 3, 280), &buffer) == "1.3.280");
	renderervulkan::QueueFamily[2] families = { { .queue_flags = 3, .queue_count = 1 }, { .queue_flags = 2, .queue_count = 1 } };
	assert(renderervulkan::queue_family(&families, renderervulkan::QUEUE_COMPUTE) == 1);
	assert(renderervulkan::queue_family(&families, 8) == renderervulkan::NO_FAMILY);
	assert(renderervulkan::fx_vk_result_name(-4).str_view() == "VK_ERROR_DEVICE_LOST");
}
