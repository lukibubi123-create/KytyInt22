#include "common/assert.h"
#include "common/logging/log.h"
#include "gpu_blit_shaders/gpu_pssr_linear_spv.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/dlss.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>

// Experimental Pro mode (--trinity): the host pass of libPsml's PSSR request (R_PSSR), ported from
// upstream 651ef73a0 (renderPssr.cpp, gpu_pssr_linear.comp). Upstream's PSSR is a bilinear upscale
// of the request's active input rectangle into the output image, not Sony's network; so is this.
// With a DLSS model folder (--dlss, NVIDIA only) a request with depth and motion vectors is
// upscaled by DLSS instead (upstream 782a85c62, dlss.cpp); the linear pass stays the fallback.
// Differences from upstream: it records through our CommandBuffer (batched transitions, the
// recorder-aware bind/push/dispatch calls; DLSS records into the native handle) and holds its
// pipeline and DLSS contexts in PssrState; a request the pass cannot run (formats, tiling, sizes,
// overlap) is logged and skipped instead of stopping the emulator. Only reachable in Pro mode: the
// packet is never produced otherwise.

namespace Libs::Graphics {
namespace {

struct PssrParameters {
	uint32_t input_size[2];
	uint32_t output_size[2];
	uint32_t output_channels[4];
};

// DLSS reads and writes with stages and accesses of its own.
void DlssMemoryBarrier(vk::CommandBuffer command) {
	const vk::MemoryBarrier2 barrier {.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
	                                  .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
	                                  .dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
	                                  .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
	                                                   vk::AccessFlagBits2::eMemoryWrite};
	command.pipelineBarrier2(
	    vk::DependencyInfo {.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

bool Is2dColor(const ShaderTextureResource& descriptor) {
	return !descriptor.IsNull() &&
	       (descriptor.Type() == Prospero::ImageType::kColor2D ||
	        descriptor.Type() == Prospero::ImageType::kColor2DArray) &&
	       descriptor.TileMode() != Prospero::TileMode::kDepth;
}

// ASTROHYBRID_DLSS_ASYNC=0 disables the dedicated-queue path for an apples-to-apples
// comparison with the in-graphics-queue NGX path. Async remains the default when supported.
bool AsyncDlssEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("ASTROHYBRID_DLSS_ASYNC");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// A request the pass skips: logged for its first occurrences.
void SkipRequest(const char* reason, const Pssr::Request& request) {
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 16u) {
		LOGF("PSSR: request %ux%u skipped: %s (input T# %08x %08x %08x %08x, output T# %08x %08x "
		     "%08x %08x)\n",
		     request.width, request.height, reason, request.input[0], request.input[1],
		     request.input[2], request.input[3], request.output[0], request.output[1],
		     request.output[2], request.output[3]);
	}
}

} // namespace

struct RenderExecutor::PssrState {
	explicit PssrState(GraphicContext& graphics): device(graphics.device), graphics(graphics) {
		const std::array bindings {
		    vk::DescriptorSetLayoutBinding {0, vk::DescriptorType::eSampledImage, 1,
		                                    vk::ShaderStageFlagBits::eCompute},
		    vk::DescriptorSetLayoutBinding {1, vk::DescriptorType::eStorageImage, 1,
		                                    vk::ShaderStageFlagBits::eCompute}};
		vk::DescriptorSetLayoutCreateInfo descriptor_info {};
		descriptor_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		descriptor_info.bindingCount = static_cast<uint32_t>(bindings.size());
		descriptor_info.pBindings    = bindings.data();
		RequireVulkanSuccess(device.createDescriptorSetLayout(&descriptor_info, nullptr,
		                                                      &descriptor_layout),
		                     "create PSSR descriptor layout");
		const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0,
		                                  sizeof(PssrParameters)};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.setLayoutCount         = 1;
		layout_info.pSetLayouts            = &descriptor_layout;
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(device.createPipelineLayout(&layout_info, nullptr, &pipeline_layout),
		                     "create PSSR pipeline layout");
		pipeline = CreateComputePipeline(device, GPU_PSSR_LINEAR_SPV, pipeline_layout,
		                                 "create PSSR pipeline");
		if (AsyncDlssEnabled() && graphics.dlss_queue != nullptr &&
		    Dlss::Capabilities() != nullptr) {
			vk::CommandPoolCreateInfo pool_info {};
			pool_info.flags = vk::CommandPoolCreateFlagBits::eTransient |
			                  vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
			pool_info.queueFamilyIndex = graphics.dlss_queue_family;
			RequireVulkanSuccess(device.createCommandPool(&pool_info, nullptr, &compute_pool),
			                     "create DLSS compute command pool");
			std::array<vk::CommandBuffer, ComputeSlotCount> commands {};
			vk::CommandBufferAllocateInfo allocate {};
			allocate.commandPool = compute_pool;
			allocate.level = vk::CommandBufferLevel::ePrimary;
			allocate.commandBufferCount = static_cast<uint32_t>(commands.size());
			RequireVulkanSuccess(device.allocateCommandBuffers(&allocate, commands.data()),
			                     "allocate DLSS compute command buffers");
			for (size_t i = 0; i < commands.size(); ++i) {
				compute_slots[i].command = commands[i];
			}
			vk::SemaphoreTypeCreateInfo timeline_type {};
			timeline_type.semaphoreType = vk::SemaphoreType::eTimeline;
			vk::SemaphoreCreateInfo semaphore_info {};
			semaphore_info.pNext = &timeline_type;
			RequireVulkanSuccess(device.createSemaphore(&semaphore_info, nullptr, &compute_timeline),
			                     "create DLSS compute timeline");
		}
	}
	~PssrState() {
		if (compute_timeline != nullptr && compute_value != 0) {
			vk::SemaphoreWaitInfo wait {};
			wait.semaphoreCount = 1;
			wait.pSemaphores = &compute_timeline;
			wait.pValues = &compute_value;
			RequireVulkanSuccess(device.waitSemaphores(&wait, UINT64_MAX),
			                     "wait for DLSS compute shutdown");
		}
		for (auto* feature: pending_release) {
			if (feature != nullptr) {
				Dlss::ReleaseFeature(feature);
			}
		}
		for (const auto& context: dlss_contexts) {
			if (context.feature != nullptr) {
				Dlss::ReleaseFeature(context.feature);
			}
		}
		if (compute_timeline != nullptr) {
			device.destroySemaphore(compute_timeline, nullptr);
		}
		if (compute_pool != nullptr) {
			device.destroyCommandPool(compute_pool, nullptr);
		}
		device.destroyPipeline(pipeline, nullptr);
		device.destroyPipelineLayout(pipeline_layout, nullptr);
		device.destroyDescriptorSetLayout(descriptor_layout, nullptr);
	}
	PssrState(const PssrState&)            = delete;
	PssrState& operator=(const PssrState&) = delete;

	vk::Device              device;
	GraphicContext&          graphics;
	static constexpr size_t ComputeSlotCount = 4;
	struct ComputeSlot {
		vk::CommandBuffer command = nullptr;
		uint64_t value = 0;
	};
	std::array<ComputeSlot, ComputeSlotCount> compute_slots {};
	size_t next_compute_slot = 0;
	vk::CommandPool compute_pool = nullptr;
	vk::Semaphore compute_timeline = nullptr;
	uint64_t compute_value = 0;
	std::vector<Dlss::Feature*> pending_release;

	[[nodiscard]] bool AsyncAvailable() const noexcept { return compute_pool != nullptr; }

	ComputeSlot* BeginCompute() {
		if (!AsyncAvailable()) {
			return nullptr;
		}

		// The timeline is shared by all slots. Prefer any completed slot instead of
		// blocking on the round-robin slot when another command buffer is already reusable.
		uint64_t completed = 0;
		const bool has_submitted_slots = std::ranges::any_of(
		    compute_slots, [](const ComputeSlot& slot) { return slot.value != 0; });
		if (has_submitted_slots) {
			RequireVulkanSuccess(device.getSemaphoreCounterValue(compute_timeline, &completed),
			                     "query DLSS compute progress");
		}

		size_t selected = compute_slots.size();
		for (size_t offset = 0; offset < compute_slots.size(); ++offset) {
			const size_t index = (next_compute_slot + offset) % compute_slots.size();
			const auto& candidate = compute_slots[index];
			if (candidate.value == 0 || candidate.value <= completed) {
				selected = index;
				break;
			}
		}
		if (selected == compute_slots.size()) {
			// All slots are in flight. Reuse the oldest submission, which is the
			// earliest timeline value that can release a command buffer.
			selected = static_cast<size_t>(std::ranges::min_element(
			    compute_slots, {}, &ComputeSlot::value) - compute_slots.begin());
			const auto& slot = compute_slots[selected];
			vk::SemaphoreWaitInfo wait {};
			wait.semaphoreCount = 1;
			wait.pSemaphores = &compute_timeline;
			wait.pValues = &slot.value;
			RequireVulkanSuccess(device.waitSemaphores(&wait, UINT64_MAX),
			                     "wait for DLSS command buffer reuse");
		}
		next_compute_slot = (selected + 1) % compute_slots.size();
		auto& slot = compute_slots[selected];
		RequireVulkanSuccess(slot.command.reset({}),
		                     "reset DLSS compute command buffer");
		vk::CommandBufferBeginInfo begin {};
		begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		RequireVulkanSuccess(slot.command.begin(&begin), "begin DLSS compute command buffer");
		return &slot;
	}

	void SubmitCompute(CommandScheduler& scheduler, ComputeSlot& slot) {
		RequireVulkanSuccess(slot.command.end(), "end DLSS compute command buffer");
		const auto graphics_tick = scheduler.FlushObservable();
		scheduler.WaitRecorded(graphics_tick);
		const auto graphics_semaphore = scheduler.GetMasterSemaphore().Handle();
		const auto signal_value = ++compute_value;
		vk::TimelineSemaphoreSubmitInfo timeline {};
		timeline.waitSemaphoreValueCount = 1;
		timeline.pWaitSemaphoreValues = &graphics_tick;
		timeline.signalSemaphoreValueCount = 1;
		timeline.pSignalSemaphoreValues = &signal_value;
		const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eAllCommands;
		vk::SubmitInfo submit {};
		submit.pNext = &timeline;
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &graphics_semaphore;
		submit.pWaitDstStageMask = &wait_stage;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &slot.command;
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores = &compute_timeline;
		vk::Result result {};
		{
			Common::LockGuard lock(graphics.dlss_queue_mutex);
			result = graphics.dlss_queue.submit(1, &submit, nullptr);
		}
		RequireVulkanSuccess(result, "submit DLSS compute work");
		slot.value = signal_value;
		scheduler.AddNextSubmitWait(compute_timeline, signal_value,
		                             vk::PipelineStageFlagBits::eAllCommands);
	}

	void SchedulePendingReleases(CommandScheduler& scheduler) {
		for (auto* feature: pending_release) {
			if (feature != nullptr) {
				scheduler.DeferOperation([feature] { Dlss::ReleaseFeature(feature); });
			}
		}
		pending_release.clear();
	}
	vk::DescriptorSetLayout descriptor_layout = nullptr;
	vk::PipelineLayout      pipeline_layout   = nullptr;
	vk::Pipeline            pipeline          = nullptr;

	// One DLSS feature per PSSR context (the owner of the history); a library has at most four.
	struct DlssContext {
		uint64_t       context;
		Dlss::Creation creation;
		Dlss::Feature* feature;
		// NGX features are not implicitly portable between queue families.
		bool asynchronous = false;
	};
	std::vector<DlssContext> dlss_contexts;

	// Upstream RenderExecutor::Upscale (782a85c62): records DLSS for the request into command;
	// false when DLSS cannot take it (the linear pass runs instead).
	bool Upscale(CommandScheduler& scheduler, vk::CommandBuffer command,
	             const Pssr::Request& request, Dlss::Inputs& inputs, bool asynchronous = false,
	             bool* commands_recorded = nullptr) {
		if (commands_recorded != nullptr) {
			*commands_recorded = false;
		}
		const auto release = [&](Dlss::Feature* feature) {
			if (feature != nullptr) {
				if (asynchronous) {
					pending_release.push_back(feature);
				} else {
					scheduler.DeferOperation([feature] { Dlss::ReleaseFeature(feature); });
				}
			}
		};
		auto context = std::ranges::find(dlss_contexts, request.context, &DlssContext::context);
		bool reset   = (request.flags & Pssr::kReset) != 0;
		if (context == dlss_contexts.end() || context->asynchronous != asynchronous ||
		    !Dlss::Takes(context->creation, request, inputs)) {
			// A render size no quality mode takes scales linearly.
			const auto creation = Dlss::Choose(*Dlss::Capabilities(), request, inputs);
			if (!creation) {
				return false;
			}
			if (context != dlss_contexts.end()) {
				release(context->feature);
			} else {
				if (dlss_contexts.size() == 4) {
					release(dlss_contexts.front().feature);
					dlss_contexts.erase(dlss_contexts.begin());
				}
				context = dlss_contexts.insert(dlss_contexts.end(), {request.context, {}, nullptr});
			}
			context->creation = *creation;
			context->asynchronous = asynchronous;
			if (commands_recorded != nullptr) *commands_recorded = true;
			context->feature  = Dlss::CreateFeature(command, *creation);
			reset             = true;
		}
		if (context->feature == nullptr) {
			return false;
		}
		DlssMemoryBarrier(command);
		if (commands_recorded != nullptr) *commands_recorded = true;
		if (!Dlss::Evaluate(command, context->feature, request, inputs, reset)) {
			release(context->feature);
			context->feature = nullptr;
			return false;
		}
		DlssMemoryBarrier(command);
		return true;
	}
};

void RenderExecutor::ProcessPssr(CommandBuffer& buffer, const Pssr::Request& request) {
	EXIT_IF(buffer.IsInvalid());
	m_context.GetCommandScheduler().PopReadyOperations();
	RenderLockGuard lock(m_context.GetMutex());
	// Like a dispatch, the pass ends the run of the draws before it (drawPrep/drawRun.h).
	BeginDrawRun();
	ShaderTextureResource input_descriptor {};
	ShaderTextureResource output_descriptor {};
	std::copy_n(request.input, 8, input_descriptor.fields);
	std::copy_n(request.output, 8, output_descriptor.fields);
	if (!Is2dColor(input_descriptor) || !Is2dColor(output_descriptor) ||
	    !Pssr::IsColorFormat(input_descriptor.Format()) ||
	    output_descriptor.Format() != Prospero::BufferFormat::k11_11_10Float ||
	    output_descriptor.TileMode() != Prospero::TileMode::kStandard256B ||
	    output_descriptor.BaseLevel() != 0 || output_descriptor.LastLevel() != 0 ||
	    output_descriptor.MaxMip() != 0 || output_descriptor.BaseArray5() != 0 ||
	    output_descriptor.Depth() != 0 || request.width == 0 || request.height == 0) {
		SkipRequest("unsupported input or output descriptor", request);
		return;
	}
	const auto input_width =
	    std::max(1u, (input_descriptor.Width5() + 1u) >> input_descriptor.BaseLevel());
	const auto input_height =
	    std::max(1u, (input_descriptor.Height5() + 1u) >> input_descriptor.BaseLevel());
	if (request.width > input_width || request.height > input_height) {
		SkipRequest("active rectangle larger than the input", request);
		return;
	}
	PssrParameters parameters {
	    {request.width, request.height},
	    {output_descriptor.Width5() + 1u, output_descriptor.Height5() + 1u},
	    {4, 4, 4, 4}};
	// The output channel c stores the colour component its descriptor swizzle reads it from.
	for (uint32_t component = 0; component < 3; ++component) {
		for (uint32_t source = 0; source < 4; ++source) {
			if (GetDstSel(output_descriptor.DstSelXYZW(), source) == 4u + component) {
				parameters.output_channels[component] = source;
				break;
			}
		}
	}
	const auto resolve = [&](const uint32_t* words, bool output) {
		ShaderRecompiler::IR::ImageResource resource {};
		resource.resource_class = output ? ShaderRecompiler::IR::ImageResourceClass::Storage
		                                 : ShaderRecompiler::IR::ImageResourceClass::Sampled;
		resource.numeric_class  = Prospero::TextureNumericClass::Float;
		resource.dimension      = ShaderRecompiler::Decoder::ImageDimension::Dim2D;
		resource.read           = !output;
		resource.written        = output;
		ShaderRecompiler::IR::DescriptorValue value {};
		std::copy_n(words, 8, value.dwords.begin());
		value.dword_count = 8;
		auto binding      = ResolveTexture(resource, value);
		binding.desc.view_info.level_count = 1;
		binding.desc.view_info.min_lod     = 0;
		return binding;
	};
	auto& cache  = m_context.GetTextureCache();
	auto  input  = resolve(request.input, false);
	BindImage(input.image_id, false);
	auto output = resolve(request.output, true);
	BindImage(output.image_id, true);
	if (input.desc.info.data.address < output.desc.info.data.End() &&
	    output.desc.info.data.address < input.desc.info.data.End()) {
		ResetBindings();
		SkipRequest("input and output memory overlap", request);
		return;
	}
	// Depth, motion vectors and exposure for DLSS, which writes the output unswizzled.
	const std::array<const uint32_t*, 3>         dlss_words {request.depth, request.motion,
	                                                         request.exposure};
	std::array<std::optional<TextureBinding>, 3> dlss_bindings;
	if (Dlss::Capabilities() != nullptr && Dlss::Accepts(request) &&
	    parameters.output_channels[0] == 0 && parameters.output_channels[1] == 1 &&
	    parameters.output_channels[2] == 2) {
		for (size_t i = 0; i < dlss_words.size(); ++i) {
			ShaderTextureResource descriptor {};
			std::copy_n(dlss_words[i], 8, descriptor.fields);
			if (!descriptor.IsNull()) {
				dlss_bindings[i] = resolve(dlss_words[i], false);
				BindImage(dlss_bindings[i]->image_id, false);
			}
		}
	}
	// Resolving the output may have dropped or rebuilt the input's image (and the reverse for a
	// rediscovered binding): such a binding is resolved again before its view is acquired.
	const auto acquire = [&](TextureBinding& binding, const uint32_t* words, bool storage) {
		auto& previous = cache.GetImage(binding.image_id);
		if (!previous.registered || previous.binding.needs_rebind) {
			previous.binding = {};
			binding          = resolve(words, storage);
			BindImage(binding.image_id, storage);
		}
		binding.image_view = cache.FindTexture(binding.image_id, binding.desc);
	};
	for (size_t i = 0; i < dlss_words.size(); ++i) {
		if (dlss_bindings[i]) {
			acquire(*dlss_bindings[i], dlss_words[i], false);
		}
	}
	acquire(input, request.input, false);
	acquire(output, request.output, true);
	auto&       source           = cache.GetImage(input.image_id);
	auto&       destination      = cache.GetImage(output.image_id);
	const auto& source_view      = input.desc.view_info;
	const auto& destination_view = output.desc.view_info;
	if (source.info.IsDepth() || destination.info.IsDepth() || source.info.samples != 1 ||
	    destination.info.samples != 1 || input.image_view == nullptr ||
	    output.image_view == nullptr ||
	    (input.image_id == output.image_id && source_view.base_level == destination_view.base_level &&
	     source_view.base_layer == destination_view.base_layer)) {
		ResetBindings();
		SkipRequest("depth, multisampled or self-overlapping images", request);
		return;
	}
	if (m_pssr == nullptr) {
		m_pssr = std::make_shared<PssrState>(m_context.GetGraphics());
	}
	auto& pass = *m_pssr;
	buffer.EndRendering();
	// Transitions are batched (recorded before the dispatch below, Sink()).
	const auto identity = buffer.Identity();
	source.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead,
	               ImageSubresourceRange {source_view.base_level, 1, source_view.base_layer, 1},
	               identity, true);
	destination.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite,
	                    ImageSubresourceRange {destination_view.base_level, 1,
	                                           destination_view.base_layer, 1},
	                    identity, true);
	if (dlss_bindings[0] && dlss_bindings[1]) {
		const auto range = [](const ImageViewInfo& view) {
			return ImageSubresourceRange {view.base_level, 1, view.base_layer, 1};
		};
		for (const auto& binding: dlss_bindings) {
			if (binding) {
				cache.GetImage(binding->image_id)
				    .Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead,
				             range(binding->desc.view_info), identity, true);
			}
		}
		const auto resource = [&](const TextureBinding& binding, bool write) {
			const auto& image  = cache.GetImage(binding.image_id);
			const auto& view   = binding.desc.view_info;
			const auto  width  = std::max(binding.desc.info.extent.width >> view.base_level, 1u);
			const auto  height = std::max(binding.desc.info.extent.height >> view.base_level, 1u);
			// DLSS takes a depth image in its backing format and depth aspect.
			const bool depth  = image.info.IsDepth();
			const auto aspect = depth ? vk::ImageAspectFlagBits::eDepth : view.aspect;
			return Dlss::Resource {
			    .view       = static_cast<VkImageView>(binding.image_view),
			    .image      = static_cast<VkImage>(image.backing.image),
			    .range      = {static_cast<VkImageAspectFlags>(aspect), view.base_level, 1,
			                   view.base_layer, 1},
			    .format     = static_cast<VkFormat>(depth ? image.backing.format : view.format),
			    .width      = width,
			    .height     = height,
			    .type       = 0,
			    .read_write = static_cast<uint8_t>(write ? 1 : 0)};
		};
		auto exposure = dlss_bindings[2] ? resource(*dlss_bindings[2], false) : Dlss::Resource {};
		Dlss::Inputs inputs {resource(input, false), resource(*dlss_bindings[0], false),
		                     resource(*dlss_bindings[1], false),
		                     dlss_bindings[2] ? &exposure : nullptr, resource(output, true)};
		// Concurrently shared images need no queue-family ownership transfer. The graphics
		// submission publishes their layout transitions; the compute submission waits on its tick,
		// and the next graphics submission waits on the compute timeline.
		auto& scheduler = m_context.GetCommandScheduler();
		const auto shared = [&](const TextureBinding& binding) {
			return cache.GetImage(binding.image_id).backing.dlss_shared;
		};
		const bool async_images_shared =
		    AsyncDlssEnabled() && pass.AsyncAvailable() && source.backing.dlss_shared &&
		    destination.backing.dlss_shared &&
		    shared(input) && shared(*dlss_bindings[0]) && shared(*dlss_bindings[1]) &&
		    (!dlss_bindings[2] || shared(*dlss_bindings[2]));
		if (async_images_shared) {
			// Flush the batched transitions into the graphics command buffer before recording NGX
			// on the independent compute-family command buffer.
			(void)buffer.Handle();
			if (auto* slot = pass.BeginCompute(); slot != nullptr) {
				bool commands_recorded = false;
				const bool upscaled = pass.Upscale(scheduler, slot->command, request, inputs, true,
				                                  &commands_recorded);
				if (upscaled || commands_recorded) {
					pass.SubmitCompute(scheduler, *slot);
					pass.SchedulePendingReleases(scheduler);
					const auto adopt = [&](const TextureBinding& binding) {
						auto& image = cache.GetImage(binding.image_id);
						const auto& view = binding.desc.view_info;
						image.AdoptState(vk::PipelineStageFlagBits2::eNone,
						                 vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
						                 ImageSubresourceRange {view.base_level, 1, view.base_layer, 1});
					};
					adopt(input);
					adopt(*dlss_bindings[0]);
					adopt(*dlss_bindings[1]);
					if (dlss_bindings[2]) adopt(*dlss_bindings[2]);
					adopt(output);
					if (upscaled) {
						ResetBindings();
						static std::atomic<uint32_t> logged {0};
						if (logged.fetch_add(1, std::memory_order_relaxed) < 4u) {
							LOGF("PSSR: asynchronous DLSS upscale %ux%u -> %ux%u\n", request.width,
							     request.height, parameters.output_size[0], parameters.output_size[1]);
						}
						return;
					}
				}
			}
		}
		// Devices without a compute-only family, images outside the shared set, and requests NGX
		// declines retain the original in-command-buffer DLSS path.
		if (pass.Upscale(scheduler, buffer.Handle(), request, inputs)) {
			ResetBindings();
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 4u) {
				LOGF("PSSR: DLSS upscale %ux%u -> %ux%u\n", request.width, request.height,
				     parameters.output_size[0], parameters.output_size[1]);
			}
			return;
		}
	}
	buffer.BeginEmission();
	const std::array images {
	    vk::DescriptorImageInfo {nullptr, input.image_view, vk::ImageLayout::eGeneral},
	    vk::DescriptorImageInfo {nullptr, output.image_view, vk::ImageLayout::eGeneral}};
	std::array<vk::WriteDescriptorSet, 2> writes {};
	for (uint32_t i = 0; i < writes.size(); ++i) {
		writes[i].dstBinding      = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType =
		    i == 0 ? vk::DescriptorType::eSampledImage : vk::DescriptorType::eStorageImage;
		writes[i].pImageInfo = &images[i];
	}
	ShaderWriteHazardBarrier(buffer, vk::PipelineStageFlagBits::eComputeShader);
	buffer.BindPipeline(vk::PipelineBindPoint::eCompute, pass.pipeline);
	(void)buffer.PushDescriptors(vk::PipelineBindPoint::eCompute, pass.pipeline_layout, 0,
	                             static_cast<uint32_t>(writes.size()), writes.data());
	buffer.PushConstants(pass.pipeline_layout, vk::ShaderStageFlagBits::eCompute,
	                     sizeof(parameters), &parameters);
	buffer.Sink().dispatch((parameters.output_size[0] + 7) / 8, (parameters.output_size[1] + 7) / 8,
	                       1);
	ShaderAccessBarrier(buffer, vk::PipelineStageFlagBits::eComputeShader);
	ResetBindings();
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 4u) {
		LOGF("PSSR: linear upscale %ux%u -> %ux%u (input 0x%010" PRIx64 ", output 0x%010" PRIx64
		     ")\n",
		     request.width, request.height, parameters.output_size[0], parameters.output_size[1],
		     input_descriptor.Base40(), output_descriptor.Base40());
	}
}

} // namespace Libs::Graphics
