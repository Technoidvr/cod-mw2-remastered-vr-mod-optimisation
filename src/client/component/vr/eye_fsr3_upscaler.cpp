#include <std_include.hpp>

#include "eye_fsr3_upscaler.hpp"
#include "eye_fsr3_upscaler_shared.hpp"
#include "render_tuning.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include "loader/component_loader.hpp"

#include "../../../../deps/ffx_api/api/include/dx12/ffx_api_dx12.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>

namespace vr::eye_fsr3_upscaler
{
	namespace
	{
		using pfn_d3d12_create_device = HRESULT(WINAPI*)(IUnknown* adapter,
			D3D_FEATURE_LEVEL min_feature_level,
			REFIID riid,
			void** pp_device);

		[[nodiscard]] DXGI_FORMAT map_uav_safe_color_format(const DXGI_FORMAT fmt, bool& out_hdr) noexcept
		{
			out_hdr = false;
			switch (fmt)
			{
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				out_hdr = true;
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			case DXGI_FORMAT_R11G11B10_FLOAT:
				out_hdr = true;
				return DXGI_FORMAT_R11G11B10_FLOAT;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		struct dx12_eye_state
		{
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> cmd_alloc;
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd_list;
			HANDLE fence_event{};
			std::uint64_t in_flight_fence_value{};

			Microsoft::WRL::ComPtr<ID3D12Resource> color_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> color_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> depth_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> mv_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> mv_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> exposure_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> exposure_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> output_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> output_d11;

			ffxContext ffx_ctx{};
			detail::eye_history_tracker hist{};

			void wait_idle(ID3D12Fence* fence) noexcept
			{
				if (fence && fence_event && in_flight_fence_value != 0 &&
				    fence->GetCompletedValue() < in_flight_fence_value)
				{
					if (SUCCEEDED(fence->SetEventOnCompletion(in_flight_fence_value, fence_event)))
						WaitForSingleObject(fence_event, 2000);
				}
				in_flight_fence_value = 0;
			}

			void reset(detail::ffx_dll_api& api, ID3D12Fence* fence) noexcept
			{
				wait_idle(fence);
				if (ffx_ctx && api.destroy_context)
					api.destroy_context(&ffx_ctx, nullptr);
				ffx_ctx = nullptr;

				output_d11.Reset();
				output_d12.Reset();
				exposure_d11.Reset();
				exposure_d12.Reset();
				mv_d11.Reset();
				mv_d12.Reset();
				depth_d11.Reset();
				depth_d12.Reset();
				color_d11.Reset();
				color_d12.Reset();

				cmd_list.Reset();
				cmd_alloc.Reset();
				if (fence_event)
				{
					CloseHandle(fence_event);
					fence_event = nullptr;
				}
				hist.reset();
			}
		};

		[[nodiscard]] bool create_shared_texture_pair(ID3D12Device* d12_device,
			ID3D11Device5* d11_device5,
			const std::uint32_t width,
			const std::uint32_t height,
			const DXGI_FORMAT format,
			const D3D12_RESOURCE_FLAGS flags,
			Microsoft::WRL::ComPtr<ID3D12Resource>& out_d12,
			Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_d11) noexcept
		{
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;

			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = width;
			desc.Height = height;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			desc.Flags = flags;

			if (FAILED(d12_device->CreateCommittedResource(&heap,
				    D3D12_HEAP_FLAG_SHARED,
				    &desc,
				    D3D12_RESOURCE_STATE_COMMON,
				    nullptr,
				    IID_PPV_ARGS(&out_d12))))
			{
				return false;
			}

			HANDLE nt_handle = nullptr;
			if (FAILED(d12_device->CreateSharedHandle(
				    out_d12.Get(), nullptr, GENERIC_ALL, nullptr, &nt_handle)) ||
			    !nt_handle)
			{
				out_d12.Reset();
				return false;
			}

			const HRESULT open_hr = d11_device5->OpenSharedResource1(nt_handle, IID_PPV_ARGS(&out_d11));
			CloseHandle(nt_handle);
			if (FAILED(open_hr) || !out_d11)
			{
				out_d12.Reset();
				return false;
			}
			return true;
		}

		struct dx12_upscaler_backend
		{
			HMODULE d3d12_mod{};
			pfn_d3d12_create_device d3d12_create_device{};
			detail::ffx_dll_api api{};

			Microsoft::WRL::ComPtr<ID3D11Device> bound_d11_device;
			Microsoft::WRL::ComPtr<ID3D11Device5> d11_device5;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext4> d11_context4;

			Microsoft::WRL::ComPtr<ID3D12Device> d12_device;
			Microsoft::WRL::ComPtr<ID3D12CommandQueue> d12_queue;
			Microsoft::WRL::ComPtr<ID3D12Fence> shared_fence_d12;
			Microsoft::WRL::ComPtr<ID3D11Fence> shared_fence_d11;
			std::uint64_t fence_counter{0};
			std::array<dx12_eye_state, 2> eyes{};
			std::string provider_version{"unknown"};
			std::string available_versions{"unknown"};
			std::vector<std::uint64_t> version_ids{};
			std::vector<std::string> version_names{};
			bool device_ready{};

			[[nodiscard]] bool ensure_dlls(std::atomic<const char*>& reason_out) noexcept
			{
				if (api.ready && d3d12_create_device)
					return true;
				if (api.attempted)
					return false;
				api.attempted = true;

				d3d12_mod = LoadLibraryW(L"d3d12.dll");
				if (!d3d12_mod)
				{
					reason_out.store("failed to load d3d12.dll", std::memory_order_relaxed);
					return false;
				}
				d3d12_create_device = reinterpret_cast<pfn_d3d12_create_device>(
					GetProcAddress(d3d12_mod, "D3D12CreateDevice"));
				if (!d3d12_create_device)
				{
					reason_out.store("missing D3D12CreateDevice", std::memory_order_relaxed);
					return false;
				}
				return api.load_loader(L"amd_fidelityfx_loader_dx12.dll",
					"amd_fidelityfx_loader_dx12.dll not found",
					reason_out);
			}

			void reset_device() noexcept
			{
				for (auto& eye : eyes)
					eye.reset(api, shared_fence_d12.Get());

				shared_fence_d11.Reset();
				shared_fence_d12.Reset();
				d12_queue.Reset();
				d12_device.Reset();
				d11_context4.Reset();
				d11_device5.Reset();
				bound_d11_device.Reset();
				fence_counter = 0;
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
				d3d12_create_device = nullptr;
				if (d3d12_mod)
				{
					FreeLibrary(d3d12_mod);
					d3d12_mod = nullptr;
				}
			}

			[[nodiscard]] bool ensure_device(ID3D11Device* d11_dev,
				ID3D11DeviceContext* d11_ctx,
				std::atomic<const char*>& reason_out) noexcept
			{
				if (bound_d11_device.Get() == d11_dev && device_ready)
					return true;

				reset_device();
				if (!d11_dev || !d11_ctx || !ensure_dlls(reason_out))
					return false;

				if (FAILED(d11_dev->QueryInterface(IID_PPV_ARGS(&d11_device5))) ||
				    FAILED(d11_ctx->QueryInterface(IID_PPV_ARGS(&d11_context4))))
				{
					reason_out.store("D3D11.4 (ID3D11Device5 / Context4) unsupported", std::memory_order_relaxed);
					return false;
				}

				Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_dev;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				if (FAILED(d11_dev->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) ||
				    FAILED(dxgi_dev->GetAdapter(&adapter)))
				{
					reason_out.store("failed to resolve DXGI adapter from D3D11 device", std::memory_order_relaxed);
					return false;
				}

				if (FAILED(d3d12_create_device(
					    adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12_device))))
				{
					reason_out.store("D3D12CreateDevice failed on adapter", std::memory_order_relaxed);
					return false;
				}

				D3D12_COMMAND_QUEUE_DESC qdesc{};
				qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
				if (FAILED(d12_device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&d12_queue))))
				{
					reason_out.store("CreateCommandQueue(DIRECT) failed", std::memory_order_relaxed);
					return false;
				}

				if (FAILED(d12_device->CreateFence(
					    0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence_d12))))
				{
					reason_out.store("CreateFence(SHARED) failed", std::memory_order_relaxed);
					return false;
				}

				HANDLE fence_handle = nullptr;
				if (FAILED(d12_device->CreateSharedHandle(
					    shared_fence_d12.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle)) ||
				    !fence_handle)
				{
					reason_out.store("CreateSharedHandle(Fence) failed", std::memory_order_relaxed);
					return false;
				}

				const HRESULT open_fence_hr = d11_device5->OpenSharedFence(
					fence_handle, IID_PPV_ARGS(&shared_fence_d11));
				CloseHandle(fence_handle);
				if (FAILED(open_fence_hr) || !shared_fence_d11)
				{
					reason_out.store("OpenSharedFence on D3D11 failed", std::memory_order_relaxed);
					return false;
				}

				bound_d11_device = d11_dev;
				detail::query_ffx_versions(
					api, d12_device.Get(), available_versions, version_ids, version_names);
				detail::log_fsr("DX12 device ready: available=[%s]", available_versions.c_str());
				device_ready = true;
				return true;
			}

			[[nodiscard]] bool ensure_eye(const std::uint32_t eye_index,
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
				if (e.ffx_ctx && e.cmd_alloc && e.cmd_list && e.fence_event &&
				    e.hist.render_w == render_w && e.hist.render_h == render_h &&
				    e.hist.display_w == display_w && e.hist.display_h == display_h &&
				    e.hist.color_format == color_format && e.hist.hdr == hdr &&
				    e.hist.jitter_active == jitter_active &&
				    e.hist.version_index == version_index)
				{
					return true;
				}

				e.reset(api, shared_fence_d12.Get());

				e.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (!e.fence_event ||
				    FAILED(d12_device->CreateCommandAllocator(
					    D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&e.cmd_alloc))) ||
				    FAILED(d12_device->CreateCommandList(0,
					    D3D12_COMMAND_LIST_TYPE_DIRECT,
					    e.cmd_alloc.Get(),
					    nullptr,
					    IID_PPV_ARGS(&e.cmd_list))) ||
				    FAILED(e.cmd_list->Close()))
				{
					reason_out.store("D3D12 eye command list creation failed", std::memory_order_relaxed);
					e.reset(api, shared_fence_d12.Get());
					return false;
				}

				if (!create_shared_texture_pair(d12_device.Get(),
					    d11_device5.Get(),
					    render_w,
					    render_h,
					    color_format,
					    D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
					    e.color_d12,
					    e.color_d11) ||
				    !create_shared_texture_pair(d12_device.Get(),
					    d11_device5.Get(),
					    render_w,
					    render_h,
					    DXGI_FORMAT_R32_FLOAT,
					    D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
					    e.depth_d12,
					    e.depth_d11) ||
				    !create_shared_texture_pair(d12_device.Get(),
					    d11_device5.Get(),
					    render_w,
					    render_h,
					    DXGI_FORMAT_R16G16_FLOAT,
					    D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
					    e.mv_d12,
					    e.mv_d11) ||
				    !create_shared_texture_pair(d12_device.Get(),
					    d11_device5.Get(),
					    1u,
					    1u,
					    DXGI_FORMAT_R32_FLOAT,
					    D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
					    e.exposure_d12,
					    e.exposure_d11) ||
				    !create_shared_texture_pair(d12_device.Get(),
					    d11_device5.Get(),
					    display_w,
					    display_h,
					    color_format,
					    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
						    D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
					    e.output_d12,
					    e.output_d11))
				{
					reason_out.store("shared D3D11/D3D12 texture allocation failed", std::memory_order_relaxed);
					e.reset(api, shared_fence_d12.Get());
					return false;
				}
				const float exp_one = 1.0f;
				d11_context4->UpdateSubresource(
					e.exposure_d11.Get(), 0, nullptr, &exp_one, sizeof(float), sizeof(float));

				ffxCreateContextDescUpscaleVersion version_desc{};
				version_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
				version_desc.header.pNext = nullptr;
				version_desc.version = FFX_UPSCALER_VERSION;

				ffxOverrideVersion override_desc{};
				override_desc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
				override_desc.header.pNext = &version_desc.header;

				ffxCreateBackendDX12Desc backend_desc{};
				backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
				backend_desc.header.pNext = &version_desc.header;
				backend_desc.device = d12_device.Get();

				if (version_index >= 0 && static_cast<std::size_t>(version_index) < version_ids.size())
				{
					override_desc.versionId = version_ids[static_cast<std::size_t>(version_index)];
					backend_desc.header.pNext = &override_desc.header;
				}

				ffxCreateContextDescUpscale create_desc{};
				create_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				create_desc.header.pNext = &backend_desc.header;
				create_desc.flags = detail::build_upscale_context_flags(hdr, jitter_active);
				create_desc.maxRenderSize = {render_w, render_h};
				create_desc.maxUpscaleSize = {display_w, display_h};
				create_desc.fpMessage = &detail::ffx_message_callback;

				const auto rc = api.create_context(&e.ffx_ctx, &create_desc.header, nullptr);
				if (rc != FFX_API_RETURN_OK || !e.ffx_ctx)
				{
					reason_out.store("ffxCreateContext(DX12 Upscale) failed", std::memory_order_relaxed);
					detail::log_fsr("ffxCreateContext(DX12) eye=%u failed rc=%u", eye_index, rc);
					e.reset(api, shared_fence_d12.Get());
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
				detail::query_ffx_provider(api, e.ffx_ctx, provider_version);
				detail::log_fsr("DX12 context created: eye=%u provider=%s %ux%u->%ux%u",
					eye_index,
					provider_version.c_str(),
					render_w,
					render_h,
					display_w,
					display_h);
				return true;
			}
		};

		std::mutex dx12_mutex;
		dx12_upscaler_backend dx12_backend;
		detail::shared_stats stats;

		game::dvar_t* fsr3_enabled_dvar{};
		game::dvar_t* fsr3_sharpness_dvar{};
		game::dvar_t* fsr3_version_dvar{};
		game::dvar_t* fsr3_jitter_dvar{};
		std::atomic_bool alive{false};

		[[nodiscard]] bool upscale_eye_dx12(const std::uint32_t eye,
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
			ID3D11Texture2D*& out_upscaled) noexcept
		{
			const std::lock_guard lock(dx12_mutex);
			if (!dx12_backend.ensure_device(graphics.device.Get(), graphics.context.Get(), stats.last_reason) ||
			    !dx12_backend.ensure_eye(eye,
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

			auto& e = dx12_backend.eyes[eye];
			e.wait_idle(dx12_backend.shared_fence_d12.Get());

			auto* ctx = graphics.context.Get();
			ctx->CopyResource(e.color_d11.Get(), source);
			ctx->CopyResource(e.depth_d11.Get(), mv_in.depth_r32);
			ctx->CopyResource(e.mv_d11.Get(), mv_in.motion_vectors);

			const std::uint64_t d11_signal_val = ++dx12_backend.fence_counter;
			if (FAILED(dx12_backend.d11_context4->Signal(dx12_backend.shared_fence_d11.Get(), d11_signal_val)) ||
			    FAILED(dx12_backend.d12_queue->Wait(dx12_backend.shared_fence_d12.Get(), d11_signal_val)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D11->D3D12 fence sync failed", std::memory_order_relaxed);
				return false;
			}

			if (FAILED(e.cmd_alloc->Reset()) ||
			    FAILED(e.cmd_list->Reset(e.cmd_alloc.Get(), nullptr)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D12 command list reset failed", std::memory_order_relaxed);
				return false;
			}

			const auto now = std::chrono::steady_clock::now();
			bool reset_history = false;
			ffxDispatchDescUpscale dispatch_desc{};
			detail::populate_common_dispatch(dispatch_desc,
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
			dispatch_desc.commandList = e.cmd_list.Get();
			dispatch_desc.color = ffxApiGetResourceDX12(e.color_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			dispatch_desc.depth = ffxApiGetResourceDX12(e.depth_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			dispatch_desc.motionVectors = ffxApiGetResourceDX12(e.mv_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			dispatch_desc.exposure = ffxApiGetResourceDX12(e.exposure_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			dispatch_desc.output = ffxApiGetResourceDX12(
				e.output_d12.Get(), FFX_API_RESOURCE_STATE_COMMON, FFX_API_RESOURCE_USAGE_UAV);

			const auto rc = dx12_backend.api.dispatch(&e.ffx_ctx, &dispatch_desc.header);
			const HRESULT close_hr = e.cmd_list->Close();
			if (rc != FFX_API_RETURN_OK || FAILED(close_hr))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("ffxDispatch(DX12 Upscale) failed", std::memory_order_relaxed);
				return false;
			}

			ID3D12CommandList* lists[]{e.cmd_list.Get()};
			dx12_backend.d12_queue->ExecuteCommandLists(1, lists);

			const std::uint64_t d12_signal_val = ++dx12_backend.fence_counter;
			if (FAILED(dx12_backend.d12_queue->Signal(dx12_backend.shared_fence_d12.Get(), d12_signal_val)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D12 fence Signal failed", std::memory_order_relaxed);
				return false;
			}
			e.in_flight_fence_value = d12_signal_val;

			if (FAILED(dx12_backend.d11_context4->Wait(dx12_backend.shared_fence_d11.Get(), d12_signal_val)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D11 Wait on D3D12 fence failed", std::memory_order_relaxed);
				return false;
			}

			e.hist.last_pair_id = mv_in.pair_id;
			e.hist.last_time = now;
			e.hist.has_last_pair = true;

			stats.active_backend.store("dx12-interop", std::memory_order_relaxed);
			stats.dispatches.fetch_add(1, std::memory_order_relaxed);
			stats.last_render_w.store(src_desc.Width, std::memory_order_relaxed);
			stats.last_render_h.store(src_desc.Height, std::memory_order_relaxed);
			stats.last_display_w.store(display_width, std::memory_order_relaxed);
			stats.last_display_h.store(display_height, std::memory_order_relaxed);
			stats.last_reason.store(reset_history ? "ok (history reset)" : "ok", std::memory_order_relaxed);

			out_upscaled = e.output_d11.Get();
			return true;
		}
	}

	bool upscale_eye(const std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		const std::uint32_t display_width,
		const std::uint32_t display_height,
		ID3D11Texture2D*& out_upscaled) noexcept
	{
		out_upscaled = nullptr;

		const bool enabled = alive.load(std::memory_order_acquire) &&
			fsr3_enabled_dvar && fsr3_enabled_dvar->current.enabled;
		eye_motion_vectors::set_required_by_upscaler(enabled);
		if (!enabled)
		{
			render_tuning::fsr3_jitter_active.store(false, std::memory_order_release);
			stats.last_reason.store("disabled (vr_fsr3 = 0)", std::memory_order_relaxed);
			return false;
		}

		if (eye > 1 || !graphics.device || !graphics.context || !source ||
		    !display_width || !display_height || display_width > 16384u || display_height > 16384u)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("invalid upscale arguments", std::memory_order_relaxed);
			return false;
		}

		D3D11_TEXTURE2D_DESC src_desc{};
		source->GetDesc(&src_desc);
		if (!src_desc.Width || !src_desc.Height || src_desc.SampleDesc.Count != 1)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("unsupported MSAA/empty source texture", std::memory_order_relaxed);
			return false;
		}

		bool hdr = false;
		const DXGI_FORMAT uav_fmt = map_uav_safe_color_format(src_desc.Format, hdr);
		if (uav_fmt == DXGI_FORMAT_UNKNOWN)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			stats.last_reason.store("unsupported source color DXGI format", std::memory_order_relaxed);
			return false;
		}

		eye_motion_vectors::eye_inputs mv_in{};
		if (!eye_motion_vectors::get_eye_inputs(eye, mv_in) || !mv_in.valid ||
		    !mv_in.motion_vectors || !mv_in.depth_r32)
		{
			stats.last_reason.store("waiting for motion vectors + depth inputs", std::memory_order_relaxed);
			return false;
		}

		if (mv_in.width != src_desc.Width || mv_in.height != src_desc.Height)
		{
			stats.last_reason.store("source/MV resolution mismatch", std::memory_order_relaxed);
			return false;
		}

		const float sharpness = fsr3_sharpness_dvar
			? std::clamp(fsr3_sharpness_dvar->current.value, 0.0f, 1.0f)
			: 0.35f;
		const int version_index = fsr3_version_dvar ? fsr3_version_dvar->current.integer : -1;
		const bool want_jitter = fsr3_jitter_dvar && fsr3_jitter_dvar->current.enabled;

		render_tuning::fsr3_render_width.store(src_desc.Width, std::memory_order_release);
		render_tuning::fsr3_render_height.store(src_desc.Height, std::memory_order_release);
		render_tuning::fsr3_display_width.store(display_width, std::memory_order_release);
		render_tuning::fsr3_jitter_active.store(want_jitter, std::memory_order_release);

		bool is_dxvk = false;
		const bool vk_ok = detail::try_upscale_eye_vk(eye,
			graphics,
			source,
			src_desc,
			display_width,
			display_height,
			uav_fmt,
			hdr,
			sharpness,
			version_index,
			mv_in,
			stats,
			out_upscaled,
			is_dxvk);
		if (is_dxvk)
			return vk_ok;

		return upscale_eye_dx12(eye,
			graphics,
			source,
			src_desc,
			display_width,
			display_height,
			uav_fmt,
			hdr,
			sharpness,
			version_index,
			mv_in,
			out_upscaled);
	}

	class component final : public component_interface
	{
	  public:
		void post_unpack() override
		{
			fsr3_enabled_dvar = dvars::register_bool("vr_fsr3",
				false,
				game::DVAR_FLAG_SAVED,
				"Enable per-eye AMD FSR 3.1 / FSR 4 upscaling (native Vulkan on DXVK or DX12 interop)");
			fsr3_sharpness_dvar = dvars::register_float("vr_fsr3Sharpness",
				0.35f,
				0.0f,
				1.0f,
				game::DVAR_FLAG_SAVED,
				"Sharpness for AMD FSR 3.1 / FSR 4 upscaler");
			fsr3_version_dvar = dvars::register_int("vr_fsr3Version",
				-1,
				-1,
				15,
				game::DVAR_FLAG_NONE,
				"Override FidelityFX upscaler provider index (-1 = auto)");
			fsr3_jitter_dvar = dvars::register_bool("vr_fsr3Jitter",
				true,
				game::DVAR_FLAG_SAVED,
				"Enable Halton 2,3 sub-pixel projection jitter per eye for FSR temporal upscaling");

			alive.store(true, std::memory_order_release);

			command::add("vr_fsr3_status", []
			{
				const bool en = fsr3_enabled_dvar && fsr3_enabled_dvar->current.enabled;
				const float sharp = fsr3_sharpness_dvar ? fsr3_sharpness_dvar->current.value : 0.0f;

				detail::vk_backend_status vk_st{};
				detail::get_vk_status(vk_st);

				std::string provider = vk_st.provider;
				std::string available = vk_st.available;
				bool dll_ready = vk_st.dll_ready;
				bool dev_ready = vk_st.dev_ready;
				if (!dev_ready)
				{
					const std::lock_guard lock(dx12_mutex);
					if (dx12_backend.device_ready || !vk_st.dll_ready)
					{
						dll_ready = dx12_backend.api.ready;
						dev_ready = dx12_backend.device_ready;
						provider = dx12_backend.provider_version;
						available = dx12_backend.available_versions;
					}
				}

				console::info(
					"[VR FSR3/4] enabled=%d backend=%s sharp=%.2f dll=%d dev=%d dispatches=%llu failures=%llu "
					"render=%ux%u display=%ux%u active_provider=%s available=[%s] reason=%s\n",
					en ? 1 : 0,
					stats.active_backend.load(std::memory_order_relaxed),
					sharp,
					dll_ready ? 1 : 0,
					dev_ready ? 1 : 0,
					stats.dispatches.load(std::memory_order_relaxed),
					stats.failures.load(std::memory_order_relaxed),
					stats.last_render_w.load(std::memory_order_relaxed),
					stats.last_render_h.load(std::memory_order_relaxed),
					stats.last_display_w.load(std::memory_order_relaxed),
					stats.last_display_h.load(std::memory_order_relaxed),
					provider.c_str(),
					available.c_str(),
					stats.last_reason.load(std::memory_order_relaxed));
			});
		}

		void pre_destroy() override
		{
			alive.store(false, std::memory_order_release);
			render_tuning::fsr3_jitter_active.store(false, std::memory_order_release);
			eye_motion_vectors::set_required_by_upscaler(false);
			detail::shutdown_vk();
			const std::lock_guard lock(dx12_mutex);
			dx12_backend.shutdown();
		}
	};
}

REGISTER_COMPONENT(vr::eye_fsr3_upscaler::component)
