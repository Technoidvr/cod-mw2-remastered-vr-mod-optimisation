#pragma once

#include "component/d3d11.hpp"
#include "eye_motion_vectors.hpp"
#include "../../../../deps/ffx_api/api/include/ffx_api.h"
#include "../../../../deps/ffx_api/upscalers/include/ffx_upscale.h"

#include <Windows.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>

namespace vr::eye_fsr3_upscaler::detail
{
	inline void log_fsr(const char* fmt, ...) noexcept
	{
		static std::mutex log_mutex;
		static std::atomic_uint32_t line_count{0};
		static bool truncated_once = false;

		const auto n = line_count.fetch_add(1, std::memory_order_relaxed);
		if (n >= 256u)
			return;

		const std::lock_guard lock(log_mutex);
		wchar_t exe_path[MAX_PATH]{};
		std::filesystem::path log_path = L"overlord_fsr.log";
		if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0)
			log_path = std::filesystem::path(exe_path).parent_path() / L"overlord_fsr.log";

		const wchar_t* mode = truncated_once ? L"a" : L"w";
		truncated_once = true;

		FILE* fp = nullptr;
		if (_wfopen_s(&fp, log_path.c_str(), mode) != 0 || !fp)
			return;

		char msg[1024]{};
		va_list args;
		va_start(args, fmt);
		std::vsnprintf(msg, sizeof(msg), fmt, args);
		va_end(args);

		std::fprintf(fp, "[%llu] %s\n", static_cast<unsigned long long>(GetTickCount64()), msg);
		std::fclose(fp);
	}

	inline void ffx_message_callback(const std::uint32_t type, const wchar_t* message)
	{
		if (!message)
			return;
		char utf8[512]{};
		WideCharToMultiByte(CP_UTF8, 0, message, -1, utf8, static_cast<int>(sizeof(utf8) - 1), nullptr, nullptr);
		log_fsr("[FFX-%s] %s", type == FFX_API_MESSAGE_TYPE_ERROR ? "ERR" : "WARN", utf8);
	}

	struct ffx_dll_api
	{
		HMODULE loader_mod{};
		PfnFfxCreateContext create_context{};
		PfnFfxDestroyContext destroy_context{};
		PfnFfxDispatch dispatch{};
		PfnFfxQuery query{};
		bool attempted{};
		bool ready{};

		void unload() noexcept
		{
			create_context = nullptr;
			destroy_context = nullptr;
			dispatch = nullptr;
			query = nullptr;
			if (loader_mod)
			{
				FreeLibrary(loader_mod);
				loader_mod = nullptr;
			}
			ready = false;
			attempted = false;
		}

		[[nodiscard]] bool load_loader(const wchar_t* dll_name,
			const char* not_found_msg,
			std::atomic<const char*>& reason_out) noexcept
		{
			wchar_t exe_path[MAX_PATH]{};
			std::filesystem::path loader_path = dll_name;
			if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0)
				loader_path = std::filesystem::path(exe_path).parent_path() / dll_name;

			loader_mod = LoadLibraryExW(loader_path.c_str(),
				nullptr,
				LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			if (!loader_mod)
				loader_mod = LoadLibraryW(dll_name);

			if (!loader_mod)
			{
				reason_out.store(not_found_msg, std::memory_order_relaxed);
				log_fsr("LoadLibrary failed: %s (err=%lu)", not_found_msg, GetLastError());
				return false;
			}

			create_context = reinterpret_cast<PfnFfxCreateContext>(
				GetProcAddress(loader_mod, "ffxCreateContext"));
			destroy_context = reinterpret_cast<PfnFfxDestroyContext>(
				GetProcAddress(loader_mod, "ffxDestroyContext"));
			dispatch = reinterpret_cast<PfnFfxDispatch>(
				GetProcAddress(loader_mod, "ffxDispatch"));
			query = reinterpret_cast<PfnFfxQuery>(
				GetProcAddress(loader_mod, "ffxQuery"));

			if (!create_context || !destroy_context || !dispatch)
			{
				reason_out.store("missing exports in FidelityFX loader DLL", std::memory_order_relaxed);
				log_fsr("Missing exports in FidelityFX loader DLL");
				return false;
			}

			ready = true;
			return true;
		}
	};

	[[nodiscard]] inline std::uint32_t build_upscale_context_flags(
		const bool hdr,
		const bool jitter_cancellation) noexcept
	{
		std::uint32_t flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
			FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
		if (hdr)
		{
			flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
		}
		else
		{
			flags |= FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
		}
		if (jitter_cancellation)
		{
			flags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
		}
		return flags;
	}

	struct eye_history_tracker
	{
		std::uint32_t render_w{};
		std::uint32_t render_h{};
		std::uint32_t display_w{};
		std::uint32_t display_h{};
		DXGI_FORMAT color_format{DXGI_FORMAT_UNKNOWN};
		bool hdr{};
		bool jitter_active{};
		int version_index{-1};
		std::uint64_t last_pair_id{};
		bool has_last_pair{};
		bool logged_first_dispatch{};
		std::chrono::steady_clock::time_point last_time{};

		void reset() noexcept
		{
			render_w = 0;
			render_h = 0;
			display_w = 0;
			display_h = 0;
			color_format = DXGI_FORMAT_UNKNOWN;
			hdr = false;
			jitter_active = false;
			version_index = -1;
			last_pair_id = 0;
			has_last_pair = false;
			logged_first_dispatch = false;
		}
	};

	inline void populate_common_dispatch(ffxDispatchDescUpscale& desc,
		const std::uint32_t render_w,
		const std::uint32_t render_h,
		const std::uint32_t display_w,
		const std::uint32_t display_h,
		const bool hdr,
		const float sharpness,
		const eye_motion_vectors::eye_inputs& mv_in,
		const eye_history_tracker& tracker,
		const std::chrono::steady_clock::time_point now,
		bool& out_reset_history) noexcept
	{
		float frame_dt_ms = 11.11f;
		if (tracker.has_last_pair)
		{
			const float measured = std::chrono::duration<float, std::milli>(now - tracker.last_time).count();
			if (std::isfinite(measured))
				frame_dt_ms = std::clamp(measured, 1.0f, 100.0f);
		}
		out_reset_history = !tracker.has_last_pair ||
			mv_in.pair_id <= tracker.last_pair_id ||
			(mv_in.pair_id - tracker.last_pair_id) > 8u;

		desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
		desc.header.pNext = nullptr;
		desc.jitterOffset = {mv_in.jitter_x, mv_in.jitter_y};
		desc.motionVectorScale = {
			static_cast<float>(render_w),
			static_cast<float>(render_h)};
		desc.renderSize = {render_w, render_h};
		desc.upscaleSize = {display_w, display_h};
		desc.enableSharpening = sharpness > 0.001f;
		desc.sharpness = sharpness;
		desc.frameTimeDelta = frame_dt_ms;
		desc.preExposure = 1.0f;
		desc.reset = out_reset_history;
		desc.cameraNear = (std::numeric_limits<float>::max)();
		desc.cameraFar = mv_in.near_plane_meters;
		desc.cameraFovAngleVertical = mv_in.fov_vertical_rad;
		desc.viewSpaceToMetersFactor = 1.0f;
		desc.flags = hdr ? 0u : FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
	}

	inline void query_ffx_versions(const ffx_dll_api& api,
		void* device_ptr,
		std::string& available_out,
		std::vector<std::uint64_t>& ids_out,
		std::vector<std::string>& names_out) noexcept
	{
		available_out = "unknown";
		ids_out.clear();
		names_out.clear();
		if (!api.query || !device_ptr)
			return;

		std::uint64_t count = 0;
		ffxQueryDescGetVersions q{};
		q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		q.device = device_ptr;
		q.outputCount = &count;
		if (api.query(nullptr, &q.header) != FFX_API_RETURN_OK || count == 0)
			return;

		const std::size_t cap = static_cast<std::size_t>((std::min<std::uint64_t>)(count, 16ull));
		std::array<std::uint64_t, 16> ids{};
		std::array<const char*, 16> names{};
		count = cap;
		q.versionIds = ids.data();
		q.versionNames = names.data();
		if (api.query(nullptr, &q.header) != FFX_API_RETURN_OK || count == 0)
			return;

		available_out.clear();
		for (std::size_t i = 0; i < static_cast<std::size_t>(count) && i < cap; ++i)
		{
			ids_out.push_back(ids[i]);
			names_out.emplace_back(names[i] ? names[i] : "");
			if (!names[i])
				continue;
			if (!available_out.empty())
				available_out += ", ";
			available_out += std::to_string(i) + ":" + names[i];
		}
		if (available_out.empty())
			available_out = "none";
	}

	inline void query_ffx_provider(const ffx_dll_api& api,
		ffxContext ctx,
		std::string& provider_out) noexcept
	{
		if (!api.query || !ctx)
			return;
		ffxQueryGetProviderVersion pv{};
		pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		if (api.query(&ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
			provider_out = pv.versionName;
	}

	struct shared_stats
	{
		std::atomic<const char*> active_backend{"none"};
		std::atomic_uint64_t dispatches{0};
		std::atomic_uint64_t failures{0};
		std::atomic_uint32_t last_render_w{0};
		std::atomic_uint32_t last_render_h{0};
		std::atomic_uint32_t last_display_w{0};
		std::atomic_uint32_t last_display_h{0};
		std::atomic<const char*> last_reason{"waiting for VR frame"};
	};

	struct vk_backend_status
	{
		bool dll_ready{};
		bool dev_ready{};
		std::string provider{"unknown"};
		std::string available{"unknown"};
	};

	[[nodiscard]] bool try_upscale_eye_vk(std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		const D3D11_TEXTURE2D_DESC& src_desc,
		std::uint32_t display_width,
		std::uint32_t display_height,
		DXGI_FORMAT uav_fmt,
		bool hdr,
		float sharpness,
		int version_index,
		const eye_motion_vectors::eye_inputs& mv_in,
		shared_stats& stats,
		ID3D11Texture2D*& out_upscaled,
		bool& out_is_dxvk) noexcept;

	void get_vk_status(vk_backend_status& out) noexcept;
	void shutdown_vk() noexcept;
}
