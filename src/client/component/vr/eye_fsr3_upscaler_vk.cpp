#include <std_include.hpp>

#include "eye_fsr3_upscaler.hpp"
#include "eye_fsr3_upscaler_shared.hpp"
#include "openxr_vulkan.hpp"
#include <utils/hook.hpp>

#if H2V_OPENXR_HEADERS_AVAILABLE
#include "../../../../deps/ffx_api/api/include/vk/ffx_api_vk.h"
#endif

#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace vr::eye_fsr3_upscaler::detail
{
#if H2V_OPENXR_HEADERS_AVAILABLE
	namespace
	{
		std::atomic_bool g_vk_ml_coop_enabled{false};
		std::atomic_bool g_vk_ml_fp8_enabled{false};
		utils::hook::detour g_vk_create_device_detour;
		PFN_vkEnumerateDeviceExtensionProperties g_vk_enum_dev_ext{};
		PFN_vkGetPhysicalDeviceFeatures2 g_vk_get_phys_features2{};

		constexpr VkStructureType vk_stype_shader_float8_features_ext =
			static_cast<VkStructureType>(1000567000);
		constexpr const char* vk_ext_shader_float8_name = "VK_EXT_shader_float8";

		struct vk_shader_float8_features_ext
		{
			VkStructureType sType{vk_stype_shader_float8_features_ext};
			void* pNext{nullptr};
			VkBool32 shaderFloat8{VK_FALSE};
			VkBool32 shaderFloat8CooperativeMatrix{VK_FALSE};
		};

		[[nodiscard]] bool has_pnext_stype(const void* pnext, const VkStructureType stype) noexcept
		{
			for (const auto* cur = static_cast<const VkBaseInStructure*>(pnext); cur != nullptr;
			     cur = cur->pNext)
			{
				if (cur->sType == stype)
					return true;
			}
			return false;
		}

		[[nodiscard]] bool has_create_ext(const VkDeviceCreateInfo* info, const char* name) noexcept
		{
			if (!info || !info->ppEnabledExtensionNames || !name)
				return false;
			for (std::uint32_t i = 0; i < info->enabledExtensionCount; ++i)
			{
				if (info->ppEnabledExtensionNames[i] &&
				    std::strcmp(info->ppEnabledExtensionNames[i], name) == 0)
				{
					return true;
				}
			}
			return false;
		}

		VkResult VKAPI_CALL vk_create_device_hook(VkPhysicalDevice physical_device,
			const VkDeviceCreateInfo* create_info,
			const VkAllocationCallbacks* allocator,
			VkDevice* out_device)
		{
			if (!create_info || !physical_device || !g_vk_enum_dev_ext || !g_vk_get_phys_features2)
			{
				return g_vk_create_device_detour.invoke<VkResult>(
					physical_device, create_info, allocator, out_device);
			}

			std::uint32_t ext_count = 0;
			g_vk_enum_dev_ext(physical_device, nullptr, &ext_count, nullptr);
			std::vector<VkExtensionProperties> avail_exts(ext_count);
			if (ext_count > 0)
				g_vk_enum_dev_ext(physical_device, nullptr, &ext_count, avail_exts.data());

			auto phys_supports = [&](const char* name) noexcept -> bool
			{
				for (const auto& ext : avail_exts)
				{
					if (std::strcmp(ext.extensionName, name) == 0)
						return true;
				}
				return false;
			};

			const bool has_coop_in_info = has_create_ext(create_info, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
			const bool has_fp8_in_info = has_create_ext(create_info, vk_ext_shader_float8_name);
			const bool supp_coop = phys_supports(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
			const bool supp_fp8 = phys_supports(vk_ext_shader_float8_name);

			VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_feat{};
			coop_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
			vk_shader_float8_features_ext fp8_feat{};
			fp8_feat.sType = vk_stype_shader_float8_features_ext;

			VkPhysicalDeviceFeatures2 query_feats{};
			query_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
			if (supp_coop)
			{
				coop_feat.pNext = query_feats.pNext;
				query_feats.pNext = &coop_feat;
			}
			if (supp_fp8)
			{
				fp8_feat.pNext = query_feats.pNext;
				query_feats.pNext = &fp8_feat;
			}
			if (query_feats.pNext)
				g_vk_get_phys_features2(physical_device, &query_feats);

			const bool want_coop = supp_coop && coop_feat.cooperativeMatrix == VK_TRUE;
			const bool want_fp8 = supp_fp8 && fp8_feat.shaderFloat8 == VK_TRUE;

			if (!want_coop && !want_fp8)
			{
				log_fsr("VK vkCreateDevice hook: ML extensions unsupported (coop=%d fp8=%d)",
					supp_coop ? 1 : 0,
					supp_fp8 ? 1 : 0);
				return g_vk_create_device_detour.invoke<VkResult>(
					physical_device, create_info, allocator, out_device);
			}

			std::vector<const char*> exts;
			exts.reserve(create_info->enabledExtensionCount + 2u);
			for (std::uint32_t i = 0; i < create_info->enabledExtensionCount; ++i)
				exts.push_back(create_info->ppEnabledExtensionNames[i]);

			VkDeviceCreateInfo mod = *create_info;
			// Note: const_cast only preserves the original chain tail; we never mutate caller structs.
			void* next_head = const_cast<void*>(create_info->pNext);

			VkPhysicalDeviceCooperativeMatrixFeaturesKHR enable_coop{};
			enable_coop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
			enable_coop.cooperativeMatrix = coop_feat.cooperativeMatrix;
			enable_coop.cooperativeMatrixRobustBufferAccess = coop_feat.cooperativeMatrixRobustBufferAccess;

			vk_shader_float8_features_ext enable_fp8{};
			enable_fp8.sType = vk_stype_shader_float8_features_ext;
			enable_fp8.shaderFloat8 = fp8_feat.shaderFloat8;
			enable_fp8.shaderFloat8CooperativeMatrix = fp8_feat.shaderFloat8CooperativeMatrix;

			bool added_coop = false;
			bool added_fp8 = false;
			if (want_coop)
			{
				if (!has_coop_in_info)
					exts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
				if (!has_pnext_stype(
					    next_head, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR))
				{
					enable_coop.pNext = next_head;
					next_head = &enable_coop;
					added_coop = true;
				}
			}
			if (want_fp8)
			{
				if (!has_fp8_in_info)
					exts.push_back(vk_ext_shader_float8_name);
				if (!has_pnext_stype(next_head, vk_stype_shader_float8_features_ext))
				{
					enable_fp8.pNext = next_head;
					next_head = &enable_fp8;
					added_fp8 = true;
				}
			}

			mod.pNext = next_head;
			mod.enabledExtensionCount = static_cast<std::uint32_t>(exts.size());
			mod.ppEnabledExtensionNames = exts.data();

			const VkResult res = g_vk_create_device_detour.invoke<VkResult>(
				physical_device, &mod, allocator, out_device);
			if (res == VK_SUCCESS)
			{
				g_vk_ml_coop_enabled.store(want_coop, std::memory_order_release);
				g_vk_ml_fp8_enabled.store(want_fp8, std::memory_order_release);
				log_fsr("VK vkCreateDevice ML hook enabled: coop=%d(feat=%d) fp8=%d(feat=%d,coopMatFp8=%d)",
					want_coop ? 1 : 0,
					added_coop ? 1 : 0,
					want_fp8 ? 1 : 0,
					added_fp8 ? 1 : 0,
					enable_fp8.shaderFloat8CooperativeMatrix == VK_TRUE ? 1 : 0);
				return res;
			}

			log_fsr("VK vkCreateDevice ML hook failed (VkResult=%d), retrying unmodified",
				static_cast<int>(res));
			return g_vk_create_device_detour.invoke<VkResult>(
				physical_device, create_info, allocator, out_device);
		}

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
			std::vector<std::string> version_names{};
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
				version_names.clear();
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
				query_ffx_versions(api, &vk_dev_ctx, available_versions, version_ids, version_names);
				log_fsr("VK device ready: vkDevice=%p queueFamily=%u mlCoop=%d mlFp8=%d available=[%s]",
					static_cast<void*>(binding.device),
					binding.queue_family,
					g_vk_ml_coop_enabled.load(std::memory_order_acquire) ? 1 : 0,
					g_vk_ml_fp8_enabled.load(std::memory_order_acquire) ? 1 : 0,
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
				const bool jitter_active,
				const int version_index,
				std::atomic<const char*>& reason_out) noexcept
			{
				auto& e = eyes[eye_index];
				if (e.ffx_ctx && e.cmd_pool != VK_NULL_HANDLE && e.cmd_buf != VK_NULL_HANDLE &&
				    e.fence != VK_NULL_HANDLE && e.output_d11 &&
				    e.hist.render_w == render_w && e.hist.render_h == render_h &&
				    e.hist.display_w == display_w && e.hist.display_h == display_h &&
				    e.hist.color_format == color_format && e.hist.hdr == hdr &&
				    e.hist.jitter_active == jitter_active &&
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

				int effective_ver_idx = version_index;
				if (effective_ver_idx < 0 && !g_vk_ml_coop_enabled.load(std::memory_order_acquire))
				{
					for (std::size_t i = 0; i < version_names.size(); ++i)
					{
						if (!version_names[i].empty() && version_names[i][0] == '3')
						{
							effective_ver_idx = static_cast<int>(i);
							break;
						}
					}
				}

				ffxCreateContextDescUpscaleVersion version_desc{};
				version_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
				version_desc.header.pNext = nullptr;
				version_desc.version = FFX_UPSCALER_VERSION;

				ffxOverrideVersion override_desc{};
				override_desc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
				override_desc.header.pNext = &version_desc.header;

				ffxCreateBackendVKDesc backend_desc{};
				backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
				backend_desc.header.pNext = &version_desc.header;
				backend_desc.deviceContext = vk_dev_ctx;

				if (effective_ver_idx >= 0 &&
				    static_cast<std::size_t>(effective_ver_idx) < version_ids.size())
				{
					override_desc.versionId = version_ids[static_cast<std::size_t>(effective_ver_idx)];
					backend_desc.header.pNext = &override_desc.header;
				}

				ffxCreateContextDescUpscale create_desc{};
				create_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				create_desc.header.pNext = &backend_desc.header;
				create_desc.flags = build_upscale_context_flags(hdr, jitter_active);
				create_desc.maxRenderSize = {render_w, render_h};
				create_desc.maxUpscaleSize = {display_w, display_h};
				create_desc.fpMessage = &ffx_message_callback;

				const auto rc = api.create_context(&e.ffx_ctx, &create_desc.header, nullptr);
				if (rc != FFX_API_RETURN_OK || !e.ffx_ctx)
				{
					reason_out.store("ffxCreateContext(VK Upscale) failed", std::memory_order_relaxed);
					log_fsr("ffxCreateContext(VK) eye=%u failed rc=%u render=%ux%u display=%ux%u flags=0x%x verIdx=%d(eff=%d)",
						eye_index,
						rc,
						render_w,
						render_h,
						display_w,
						display_h,
						create_desc.flags,
						version_index,
						effective_ver_idx);
					e.reset(api, vk, binding.device);
					return false;
				}

				e.hist.render_w = render_w;
				e.hist.render_h = render_h;
				e.hist.display_w = display_w;
				e.hist.display_h = display_h;
				e.hist.color_format = color_format;
				e.hist.hdr = hdr;
				e.hist.jitter_active = jitter_active;
				e.hist.version_index = version_index;
				query_ffx_provider(api, e.ffx_ctx, provider_version);
				log_fsr("VK context created: eye=%u provider=%s %ux%u->%ux%u hdr=%d jitter=%d flags=0x%x verIdx=%d(eff=%d)",
					eye_index,
					provider_version.c_str(),
					render_w,
					render_h,
					display_w,
					display_h,
					hdr ? 1 : 0,
					jitter_active ? 1 : 0,
					create_desc.flags,
					version_index,
					effective_ver_idx);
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
			    mv_in.jitter_active,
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
		(void)version_index;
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
		[[maybe_unused]] const bool cleared = g_vk_create_device_detour.clear();
#endif
	}
}

namespace vr::eye_fsr3_upscaler
{
	void prepare_dxvk_vulkan_ml_extensions() noexcept
	{
#if H2V_OPENXR_HEADERS_AVAILABLE
		static std::once_flag once;
		std::call_once(once, []() noexcept
		{
			HMODULE vulkan_mod = GetModuleHandleW(L"vulkan-1.dll");
			if (!vulkan_mod)
				vulkan_mod = LoadLibraryW(L"vulkan-1.dll");
			if (!vulkan_mod)
			{
				detail::log_fsr("VK ML hook skipped: vulkan-1.dll not found");
				return;
			}

			void* const create_dev_addr = reinterpret_cast<void*>(
				GetProcAddress(vulkan_mod, "vkCreateDevice"));
			detail::g_vk_enum_dev_ext = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
				GetProcAddress(vulkan_mod, "vkEnumerateDeviceExtensionProperties"));
			detail::g_vk_get_phys_features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
				GetProcAddress(vulkan_mod, "vkGetPhysicalDeviceFeatures2"));

			if (!create_dev_addr || !detail::g_vk_enum_dev_ext || !detail::g_vk_get_phys_features2)
			{
				detail::log_fsr("VK ML hook skipped: missing Vulkan exports in vulkan-1.dll");
				return;
			}

			try
			{
				detail::g_vk_create_device_detour.create(
					create_dev_addr, reinterpret_cast<void*>(&detail::vk_create_device_hook));
				detail::log_fsr("VK vkCreateDevice ML hook installed at %p", create_dev_addr);
			}
			catch (...)
			{
				detail::log_fsr("VK vkCreateDevice ML hook detour failed");
			}
		});
#endif
	}
}
