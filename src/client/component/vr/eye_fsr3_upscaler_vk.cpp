#include <std_include.hpp>

#include "eye_fsr3_upscaler_shared.hpp"
#include "openxr_vulkan.hpp"

#if H2V_OPENXR_HEADERS_AVAILABLE
#include "../../../../deps/ffx_api/api/include/vk/ffx_api_vk.h"
#endif

#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

namespace vr::eye_fsr3_upscaler::detail
{
#if H2V_OPENXR_HEADERS_AVAILABLE
	namespace
	{
		PFN_vkGetDeviceProcAddr g_vk_loader_get_device_proc{};

		PFN_vkVoidFunction VKAPI_CALL khr_fallback_get_device_proc(VkDevice device, const char* name)
		{
			if (name && device && g_vk_loader_get_device_proc)
			{
				const std::string_view requested(name);
				if (requested.size() > 5 && requested.ends_with("KHR"))
				{
					const std::string core(requested.substr(0, requested.size() - 3));
					if (const auto fn = g_vk_loader_get_device_proc(device, core.c_str()))
						return fn;
				}
			}
			return g_vk_loader_get_device_proc ? g_vk_loader_get_device_proc(device, name) : nullptr;
		}

		struct vk_device_procs
		{
			PFN_vkCreateCommandPool create_command_pool{};
			PFN_vkDestroyCommandPool destroy_command_pool{};
			PFN_vkResetCommandPool reset_command_pool{};
			PFN_vkAllocateCommandBuffers allocate_command_buffers{};
			PFN_vkBeginCommandBuffer begin_command_buffer{};
			PFN_vkEndCommandBuffer end_command_buffer{};
			PFN_vkCmdPipelineBarrier cmd_pipeline_barrier{};
			PFN_vkCreateFence create_fence{};
			PFN_vkDestroyFence destroy_fence{};
			PFN_vkWaitForFences wait_for_fences{};
			PFN_vkResetFences reset_fences{};
			PFN_vkQueueSubmit queue_submit{};
			PFN_vkDeviceWaitIdle device_wait_idle{};

			[[nodiscard]] bool resolve(VkDevice dev) noexcept
			{
				auto load = [&](auto& fn, const char* name) noexcept -> bool
				{
					fn = reinterpret_cast<std::decay_t<decltype(fn)>>(
						khr_fallback_get_device_proc(dev, name));
					return fn != nullptr;
				};
				return load(create_command_pool, "vkCreateCommandPool") &&
					load(destroy_command_pool, "vkDestroyCommandPool") &&
					load(reset_command_pool, "vkResetCommandPool") &&
					load(allocate_command_buffers, "vkAllocateCommandBuffers") &&
					load(begin_command_buffer, "vkBeginCommandBuffer") &&
					load(end_command_buffer, "vkEndCommandBuffer") &&
					load(cmd_pipeline_barrier, "vkCmdPipelineBarrier") &&
					load(create_fence, "vkCreateFence") &&
					load(destroy_fence, "vkDestroyFence") &&
					load(wait_for_fences, "vkWaitForFences") &&
					load(reset_fences, "vkResetFences") &&
					load(queue_submit, "vkQueueSubmit") &&
					load(device_wait_idle, "vkDeviceWaitIdle");
			}
		};

		struct vk_eye_state
		{
			VkCommandPool cmd_pool{VK_NULL_HANDLE};
			VkCommandBuffer cmd_buf{VK_NULL_HANDLE};
			VkFence fence{VK_NULL_HANDLE};
			bool fence_submitted{};

			Microsoft::WRL::ComPtr<ID3D11Texture2D> exposure_d11;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> output_d11;
			ffxContext ffx_ctx{};
			eye_history_tracker hist{};

			void wait_fence(const vk_device_procs& vk, VkDevice dev) noexcept
			{
				if (dev != VK_NULL_HANDLE && fence != VK_NULL_HANDLE && fence_submitted && vk.wait_for_fences)
				{
					vk.wait_for_fences(dev, 1, &fence, VK_TRUE, 2'000'000'000ULL);
					fence_submitted = false;
				}
			}

			void reset(ffx_dll_api& api, const vk_device_procs& vk, VkDevice dev) noexcept
			{
				wait_fence(vk, dev);
				if (ffx_ctx && api.destroy_context)
					api.destroy_context(&ffx_ctx, nullptr);
				ffx_ctx = nullptr;

				output_d11.Reset();
				exposure_d11.Reset();

				if (dev != VK_NULL_HANDLE)
				{
					if (fence != VK_NULL_HANDLE && vk.destroy_fence)
						vk.destroy_fence(dev, fence, nullptr);
					if (cmd_pool != VK_NULL_HANDLE && vk.destroy_command_pool)
						vk.destroy_command_pool(dev, cmd_pool, nullptr);
				}
				fence = VK_NULL_HANDLE;
				cmd_buf = VK_NULL_HANDLE;
				cmd_pool = VK_NULL_HANDLE;
				fence_submitted = false;
				hist.reset();
			}
		};

		class dxvk_submission_lock
		{
		  public:
			explicit dxvk_submission_lock(IDXGIVkInteropDevice1* interop) noexcept : interop_(interop)
			{
				if (interop_)
					interop_->LockSubmissionQueue();
			}
			~dxvk_submission_lock()
			{
				if (interop_)
					interop_->ReleaseSubmissionQueue();
			}
			dxvk_submission_lock(const dxvk_submission_lock&) = delete;
			dxvk_submission_lock& operator=(const dxvk_submission_lock&) = delete;

		  private:
			IDXGIVkInteropDevice1* interop_;
		};

		struct vk_upscaler_backend
		{
			HMODULE vulkan_mod{};
			ffx_dll_api api{};
			vk_device_procs vk{};

			Microsoft::WRL::ComPtr<ID3D11Device> bound_d11_device;
			vr::openxr::vulkan::binding binding{};
			VkDeviceContext vk_dev_ctx{};
			std::array<vk_eye_state, 2> eyes{};
			std::string provider_version{"unknown"};
			std::string available_versions{"unknown"};
			std::vector<std::uint64_t> version_ids{};
			bool device_ready{};

			[[nodiscard]] bool ensure_dlls(std::atomic<const char*>& reason_out) noexcept
			{
				if (api.ready && g_vk_loader_get_device_proc)
					return true;
				if (api.attempted)
					return false;
				api.attempted = true;

				vulkan_mod = GetModuleHandleW(L"vulkan-1.dll");
				if (!vulkan_mod)
					vulkan_mod = LoadLibraryW(L"vulkan-1.dll");
				if (!vulkan_mod)
				{
					reason_out.store("vulkan-1.dll unavailable", std::memory_order_relaxed);
					return false;
				}
				g_vk_loader_get_device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
					GetProcAddress(vulkan_mod, "vkGetDeviceProcAddr"));
				if (!g_vk_loader_get_device_proc)
				{
					reason_out.store("missing vkGetDeviceProcAddr", std::memory_order_relaxed);
					return false;
				}

				return api.load_loader(L"amd_fidelityfx_loader_vk.dll",
					"amd_fidelityfx_loader_vk.dll not found",
					reason_out);
			}

			void reset_device() noexcept
			{
				if (device_ready && binding.interop && binding.device != VK_NULL_HANDLE && vk.device_wait_idle)
				{
					const dxvk_submission_lock lock(binding.interop.Get());
					vk.device_wait_idle(binding.device);
				}

				for (auto& eye : eyes)
					eye.reset(api, vk, binding.device);

				binding = {};
				vk_dev_ctx = {};
				vk = {};
				bound_d11_device.Reset();
				provider_version = "unknown";
				available_versions = "unknown";
				version_ids.clear();
				device_ready = false;
			}

			void shutdown() noexcept
			{
				reset_device();
				api.unload();
				g_vk_loader_get_device_proc = nullptr;
				vulkan_mod = nullptr;
			}

			[[nodiscard]] bool ensure_device(ID3D11Device* d11_dev,
				const vr::openxr::vulkan::binding& detected,
				std::atomic<const char*>& reason_out) noexcept
			{
				if (bound_d11_device.Get() == d11_dev && device_ready &&
				    binding.device == detected.device && binding.queue == detected.queue)
				{
					return true;
				}

				reset_device();
				if (!d11_dev || !detected || !ensure_dlls(reason_out))
					return false;

				if (!vk.resolve(detected.device))
				{
					reason_out.store("failed to resolve Vulkan device entry points", std::memory_order_relaxed);
					return false;
				}

				binding = detected;
				vk_dev_ctx = {binding.device, binding.physical, &khr_fallback_get_device_proc};
				bound_d11_device = d11_dev;
				query_ffx_versions(api, &vk_dev_ctx, available_versions, version_ids);
				log_fsr("VK device ready: vkDevice=%p queueFamily=%u available=[%s]",
					static_cast<void*>(binding.device),
					binding.queue_family,
					available_versions.c_str());
				device_ready = true;
				return true;
			}

			[[nodiscard]] bool ensure_eye(const std::uint32_t eye_index,
				ID3D11Device* d11_dev,
				ID3D11DeviceContext* d11_ctx,
				const std::uint32_t render_w,
				const std::uint32_t render_h,
				const std::uint32_t display_w,
				const std::uint32_t display_h,
				const DXGI_FORMAT color_format,
				const bool hdr,
				const int version_index,
				std::atomic<const char*>& reason_out) noexcept
			{
				auto& e = eyes[eye_index];
				if (e.ffx_ctx && e.cmd_pool != VK_NULL_HANDLE && e.cmd_buf != VK_NULL_HANDLE &&
				    e.fence != VK_NULL_HANDLE && e.output_d11 &&
				    e.hist.render_w == render_w && e.hist.render_h == render_h &&
				    e.hist.display_w == display_w && e.hist.display_h == display_h &&
				    e.hist.color_format == color_format && e.hist.hdr == hdr &&
				    e.hist.version_index == version_index)
				{
					return true;
				}

				e.reset(api, vk, binding.device);

				VkCommandPoolCreateInfo pool_info{};
				pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
				pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
				pool_info.queueFamilyIndex = binding.queue_family;
				if (vk.create_command_pool(binding.device, &pool_info, nullptr, &e.cmd_pool) != VK_SUCCESS)
				{
					reason_out.store("vkCreateCommandPool failed", std::memory_order_relaxed);
					e.reset(api, vk, binding.device);
					return false;
				}

				VkCommandBufferAllocateInfo alloc_info{};
				alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
				alloc_info.commandPool = e.cmd_pool;
				alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
				alloc_info.commandBufferCount = 1;
				if (vk.allocate_command_buffers(binding.device, &alloc_info, &e.cmd_buf) != VK_SUCCESS)
				{
					reason_out.store("vkAllocateCommandBuffers failed", std::memory_order_relaxed);
					e.reset(api, vk, binding.device);
					return false;
				}

				VkFenceCreateInfo fence_info{};
				fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
				if (vk.create_fence(binding.device, &fence_info, nullptr, &e.fence) != VK_SUCCESS)
				{
					reason_out.store("vkCreateFence failed", std::memory_order_relaxed);
					e.reset(api, vk, binding.device);
					return false;
				}

				D3D11_TEXTURE2D_DESC out_desc{};
				out_desc.Width = display_w;
				out_desc.Height = display_h;
				out_desc.MipLevels = 1;
				out_desc.ArraySize = 1;
				out_desc.Format = color_format;
				out_desc.SampleDesc.Count = 1;
				out_desc.Usage = D3D11_USAGE_DEFAULT;
				out_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
				if (FAILED(d11_dev->CreateTexture2D(&out_desc, nullptr, &e.output_d11)) || !e.output_d11)
				{
					reason_out.store("DXVK output texture allocation failed", std::memory_order_relaxed);
					e.reset(api, vk, binding.device);
					return false;
				}

				D3D11_TEXTURE2D_DESC exp_desc{};
				exp_desc.Width = 1;
				exp_desc.Height = 1;
				exp_desc.MipLevels = 1;
				exp_desc.ArraySize = 1;
				exp_desc.Format = DXGI_FORMAT_R32_FLOAT;
				exp_desc.SampleDesc.Count = 1;
				exp_desc.Usage = D3D11_USAGE_DEFAULT;
				exp_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				const float exp_one = 1.0f;
				D3D11_SUBRESOURCE_DATA exp_init{&exp_one, sizeof(float), sizeof(float)};
				if (FAILED(d11_dev->CreateTexture2D(&exp_desc, &exp_init, &e.exposure_d11)) || !e.exposure_d11)
				{
					reason_out.store("DXVK exposure texture allocation failed", std::memory_order_relaxed);
					e.reset(api, vk, binding.device);
					return false;
				}

				// Initialize DXVK's internal VkImage layout before GetVulkanImageInfo queries it.
				Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> init_uav;
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
				uav_desc.Format = color_format;
				uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				if (SUCCEEDED(d11_dev->CreateUnorderedAccessView(e.output_d11.Get(), &uav_desc, &init_uav)))
				{
					const float zeros[4]{0.0f, 0.0f, 0.0f, 1.0f};
					d11_ctx->ClearUnorderedAccessViewFloat(init_uav.Get(), zeros);
				}

				ffxOverrideVersion override_desc{};
				override_desc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
				override_desc.header.pNext = nullptr;

				ffxCreateBackendVKDesc backend_desc{};
				backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
				backend_desc.header.pNext = nullptr;
				backend_desc.deviceContext = vk_dev_ctx;

				if (version_index >= 0 && static_cast<std::size_t>(version_index) < version_ids.size())
				{
					override_desc.versionId = version_ids[static_cast<std::size_t>(version_index)];
					backend_desc.header.pNext = &override_desc.header;
				}

				ffxCreateContextDescUpscale create_desc{};
				create_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				create_desc.header.pNext = &backend_desc.header;
				create_desc.flags = build_upscale_context_flags(hdr);
				create_desc.maxRenderSize = {render_w, render_h};
				create_desc.maxUpscaleSize = {display_w, display_h};
				create_desc.fpMessage = &ffx_message_callback;

				const auto rc = api.create_context(&e.ffx_ctx, &create_desc.header, nullptr);
				if (rc != FFX_API_RETURN_OK || !e.ffx_ctx)
				{
					reason_out.store("ffxCreateContext(VK Upscale) failed", std::memory_order_relaxed);
					log_fsr("ffxCreateContext(VK) eye=%u failed rc=%u render=%ux%u display=%ux%u flags=0x%x verIdx=%d",
						eye_index,
						rc,
						render_w,
						render_h,
						display_w,
						display_h,
						create_desc.flags,
						version_index);
					e.reset(api, vk, binding.device);
					return false;
				}

				e.hist.render_w = render_w;
				e.hist.render_h = render_h;
				e.hist.display_w = display_w;
				e.hist.display_h = display_h;
				e.hist.color_format = color_format;
				e.hist.hdr = hdr;
				e.hist.version_index = version_index;
				query_ffx_provider(api, e.ffx_ctx, provider_version);
				log_fsr("VK context created: eye=%u provider=%s %ux%u->%ux%u hdr=%d flags=0x%x verIdx=%d",
					eye_index,
					provider_version.c_str(),
					render_w,
					render_h,
					display_w,
					display_h,
					hdr ? 1 : 0,
					create_desc.flags,
					version_index);
				return true;
			}
		};

		std::mutex vk_mutex;
		vk_upscaler_backend vk_backend;
	}
#endif

	bool try_upscale_eye_vk(const std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		const D3D11_TEXTURE2D_DESC& src_desc,
		const std::uint32_t display_width,
		const std::uint32_t display_height,
		const DXGI_FORMAT uav_fmt,
		const bool hdr,
		const float sharpness,
		const int version_index,
		const eye_motion_vectors::eye_inputs& mv_in,
		shared_stats& stats,
		ID3D11Texture2D*& out_upscaled,
		bool& out_is_dxvk) noexcept
	{
#if H2V_OPENXR_HEADERS_AVAILABLE
		const auto detected = vr::openxr::vulkan::detect(graphics.device.Get());
		if (!detected)
		{
			out_is_dxvk = false;
			return false;
		}
		out_is_dxvk = true;

		const std::lock_guard lock(vk_mutex);
		if (!vk_backend.ensure_device(graphics.device.Get(), detected, stats.last_reason) ||
		    !vk_backend.ensure_eye(eye,
			    graphics.device.Get(),
			    graphics.context.Get(),
			    src_desc.Width,
			    src_desc.Height,
			    display_width,
			    display_height,
			    uav_fmt,
			    hdr,
			    version_index,
			    stats.last_reason))
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		auto& e = vk_backend.eyes[eye];

		struct vk_surface_info
		{
			VkImage image{VK_NULL_HANDLE};
			VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
			VkImageCreateInfo info{};
		};
		auto query_surface = [](ID3D11Texture2D* tex, vk_surface_info& out) noexcept -> bool
		{
			if (!tex)
				return false;
			Microsoft::WRL::ComPtr<IDXGIVkInteropSurface> surf;
			if (FAILED(tex->QueryInterface(IID_PPV_ARGS(&surf))) || !surf)
				return false;
			out.info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
			return SUCCEEDED(surf->GetVulkanImageInfo(&out.image, &out.layout, &out.info)) &&
				out.image != VK_NULL_HANDLE;
		};

		vk_surface_info color_vk{}, depth_vk{}, mv_vk{}, exp_vk{}, out_vk{};
		if (!query_surface(source, color_vk) ||
		    !query_surface(mv_in.depth_r32, depth_vk) ||
		    !query_surface(mv_in.motion_vectors, mv_vk) ||
		    !query_surface(e.exposure_d11.Get(), exp_vk) ||
		    !query_surface(e.output_d11.Get(), out_vk))
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("DXVK GetVulkanImageInfo failed", std::memory_order_relaxed);
			return false;
		}

		// Preserve linear/UNORM format instead of auto-promoting MUTABLE_FORMAT to SRGB.
		color_vk.info.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
		out_vk.info.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

		const auto color_ffx_desc = ffxApiGetImageResourceDescriptionVK(color_vk.image, color_vk.info, 0);
		const auto depth_ffx_desc = ffxApiGetImageResourceDescriptionVK(depth_vk.image, depth_vk.info, 0);
		const auto mv_ffx_desc = ffxApiGetImageResourceDescriptionVK(mv_vk.image, mv_vk.info, 0);
		const auto exp_ffx_desc = ffxApiGetImageResourceDescriptionVK(exp_vk.image, exp_vk.info, 0);
		const auto out_ffx_desc = ffxApiGetImageResourceDescriptionVK(
			out_vk.image, out_vk.info, FFX_API_RESOURCE_USAGE_UAV);

		{
			const auto queue_guard = d3d11::acquire_gpu_queue_interop();
			vk_backend.binding.interop->FlushRenderingCommands();
		}

		const dxvk_submission_lock lock_queue(vk_backend.binding.interop.Get());
		e.wait_fence(vk_backend.vk, vk_backend.binding.device);

		if (vk_backend.vk.reset_fences(vk_backend.binding.device, 1, &e.fence) != VK_SUCCESS ||
		    vk_backend.vk.reset_command_pool(vk_backend.binding.device, e.cmd_pool, 0) != VK_SUCCESS)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("Vulkan fence/pool reset failed", std::memory_order_relaxed);
			return false;
		}

		VkCommandBufferBeginInfo begin_info{};
		begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (vk_backend.vk.begin_command_buffer(e.cmd_buf, &begin_info) != VK_SUCCESS)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("vkBeginCommandBuffer failed", std::memory_order_relaxed);
			return false;
		}

		auto make_barrier = [](VkImage img,
			                    VkImageLayout old_layout,
			                    VkImageLayout new_layout,
			                    VkAccessFlags src_access,
			                    VkAccessFlags dst_access) noexcept
		{
			VkImageMemoryBarrier b{};
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask = src_access;
			b.dstAccessMask = dst_access;
			b.oldLayout = old_layout;
			b.newLayout = new_layout;
			b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = img;
			b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			return b;
		};

		const std::array<VkImageMemoryBarrier, 5> pre_barriers{
			make_barrier(color_vk.image,
				color_vk.layout,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
				VK_ACCESS_SHADER_READ_BIT),
			make_barrier(depth_vk.image,
				depth_vk.layout,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
				VK_ACCESS_SHADER_READ_BIT),
			make_barrier(mv_vk.image,
				mv_vk.layout,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
				VK_ACCESS_SHADER_READ_BIT),
			make_barrier(exp_vk.image,
				exp_vk.layout,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
				VK_ACCESS_SHADER_READ_BIT),
			make_barrier(out_vk.image,
				out_vk.layout,
				VK_IMAGE_LAYOUT_GENERAL,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
				VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT),
		};

		vk_backend.vk.cmd_pipeline_barrier(e.cmd_buf,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0,
			0,
			nullptr,
			0,
			nullptr,
			static_cast<std::uint32_t>(pre_barriers.size()),
			pre_barriers.data());

		const auto now = std::chrono::steady_clock::now();
		bool reset_history = false;
		ffxDispatchDescUpscale dispatch_desc{};
		populate_common_dispatch(dispatch_desc,
			src_desc.Width,
			src_desc.Height,
			display_width,
			display_height,
			hdr,
			sharpness,
			mv_in,
			e.hist,
			now,
			reset_history);
		dispatch_desc.commandList = e.cmd_buf;
		dispatch_desc.color = ffxApiGetResourceVK(
			color_vk.image, color_ffx_desc, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch_desc.depth = ffxApiGetResourceVK(
			depth_vk.image, depth_ffx_desc, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch_desc.motionVectors = ffxApiGetResourceVK(
			mv_vk.image, mv_ffx_desc, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch_desc.exposure = ffxApiGetResourceVK(
			exp_vk.image, exp_ffx_desc, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch_desc.output = ffxApiGetResourceVK(
			out_vk.image, out_ffx_desc, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

		const auto rc = vk_backend.api.dispatch(&e.ffx_ctx, &dispatch_desc.header);

		auto safe_restore = [](const VkImageLayout l) noexcept
		{
			return l == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : l;
		};

		const std::array<VkImageMemoryBarrier, 5> post_barriers{
			make_barrier(color_vk.image,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				safe_restore(color_vk.layout),
				VK_ACCESS_SHADER_READ_BIT,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT),
			make_barrier(depth_vk.image,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				safe_restore(depth_vk.layout),
				VK_ACCESS_SHADER_READ_BIT,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT),
			make_barrier(mv_vk.image,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				safe_restore(mv_vk.layout),
				VK_ACCESS_SHADER_READ_BIT,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT),
			make_barrier(exp_vk.image,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				safe_restore(exp_vk.layout),
				VK_ACCESS_SHADER_READ_BIT,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT),
			make_barrier(out_vk.image,
				VK_IMAGE_LAYOUT_GENERAL,
				safe_restore(out_vk.layout),
				VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
				VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT),
		};

		vk_backend.vk.cmd_pipeline_barrier(e.cmd_buf,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			0,
			0,
			nullptr,
			0,
			nullptr,
			static_cast<std::uint32_t>(post_barriers.size()),
			post_barriers.data());

		const VkResult end_res = vk_backend.vk.end_command_buffer(e.cmd_buf);
		if (rc != FFX_API_RETURN_OK || end_res != VK_SUCCESS)
		{
			const auto fail_count = stats.failures.fetch_add(1, std::memory_order_relaxed) + 1;
			stats.last_reason.store("ffxDispatch(VK Upscale) failed", std::memory_order_relaxed);
			if (fail_count <= 8u)
				log_fsr("VK dispatch failed: eye=%u rc=%u end_res=%d", eye, rc, static_cast<int>(end_res));
			return false;
		}

		if (!e.hist.logged_first_dispatch)
		{
			e.hist.logged_first_dispatch = true;
			log_fsr(
				"VK dispatch OK: eye=%u color(vkFmt=%d layout=%d ffxFmt=%u usage=0x%x) "
				"depth(vkFmt=%d layout=%d ffxFmt=%u) mv(vkFmt=%d layout=%d ffxFmt=%u) "
				"out(vkFmt=%d layout=%d ffxFmt=%u usage=0x%x) fov=%.3f near=%.4f dFlags=0x%x",
				eye,
				static_cast<int>(color_vk.info.format),
				static_cast<int>(color_vk.layout),
				color_ffx_desc.format,
				color_ffx_desc.usage,
				static_cast<int>(depth_vk.info.format),
				static_cast<int>(depth_vk.layout),
				depth_ffx_desc.format,
				static_cast<int>(mv_vk.info.format),
				static_cast<int>(mv_vk.layout),
				mv_ffx_desc.format,
				static_cast<int>(out_vk.info.format),
				static_cast<int>(out_vk.layout),
				out_ffx_desc.format,
				out_ffx_desc.usage,
				mv_in.fov_vertical_rad,
				mv_in.near_plane_meters,
				dispatch_desc.flags);
		}

		VkSubmitInfo submit_info{};
		submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit_info.commandBufferCount = 1;
		submit_info.pCommandBuffers = &e.cmd_buf;
		if (vk_backend.vk.queue_submit(vk_backend.binding.queue, 1, &submit_info, e.fence) != VK_SUCCESS)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("vkQueueSubmit failed", std::memory_order_relaxed);
			return false;
		}
		e.fence_submitted = true;

		e.hist.last_pair_id = mv_in.pair_id;
		e.hist.last_time = now;
		e.hist.has_last_pair = true;

		stats.active_backend.store("vulkan-dxvk", std::memory_order_relaxed);
		stats.dispatches.fetch_add(1, std::memory_order_relaxed);
		stats.last_render_w.store(src_desc.Width, std::memory_order_relaxed);
		stats.last_render_h.store(src_desc.Height, std::memory_order_relaxed);
		stats.last_display_w.store(display_width, std::memory_order_relaxed);
		stats.last_display_h.store(display_height, std::memory_order_relaxed);
		stats.last_reason.store(reset_history ? "ok (history reset)" : "ok", std::memory_order_relaxed);

		out_upscaled = e.output_d11.Get();
		return true;
#else
		(void)eye;
		(void)graphics;
		(void)source;
		(void)src_desc;
		(void)display_width;
		(void)display_height;
		(void)uav_fmt;
		(void)hdr;
		(void)sharpness;
		(void)mv_in;
		(void)stats;
		out_upscaled = nullptr;
		out_is_dxvk = false;
		return false;
#endif
	}

	void get_vk_status(vk_backend_status& out) noexcept
	{
#if H2V_OPENXR_HEADERS_AVAILABLE
		const std::lock_guard lock(vk_mutex);
		out.dll_ready = vk_backend.api.ready;
		out.dev_ready = vk_backend.device_ready;
		out.provider = vk_backend.provider_version;
		out.available = vk_backend.available_versions;
#else
		out = {};
#endif
	}

	void shutdown_vk() noexcept
	{
#if H2V_OPENXR_HEADERS_AVAILABLE
		const std::lock_guard lock(vk_mutex);
		vk_backend.shutdown();
#endif
	}
}
