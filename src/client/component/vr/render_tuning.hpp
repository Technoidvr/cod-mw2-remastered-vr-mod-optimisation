#pragma once
#include "engine_scene_extent.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace vr::render_tuning
{
	inline std::atomic<float> render_scale{1.0f};
	inline std::atomic<float> sharpening{0.0f};
	inline std::atomic<bool> hidden_area_mesh{true};
	inline std::atomic<bool> tight_culling{true};
	inline std::atomic<bool> alternate_eye{false};
	inline std::atomic<bool> fsr{false};
	inline std::atomic<bool> fsr3_jitter_active{false};
	inline std::atomic<std::uint32_t> fsr3_render_width{0};
	inline std::atomic<std::uint32_t> fsr3_render_height{0};
	inline std::atomic<std::uint32_t> fsr3_display_width{0};

	struct jitter_sample
	{
		float px_x{};
		float px_y{};
		float ndc_x{};
		float ndc_y{};
		bool active{};
	};

	[[nodiscard]] inline float halton_sequence(std::uint32_t index, const std::uint32_t base) noexcept
	{
		float result = 0.0f;
		float f = 1.0f;
		while (index > 0u)
		{
			f /= static_cast<float>(base);
			result += f * static_cast<float>(index % base);
			index /= base;
		}
		return result;
	}

	[[nodiscard]] inline jitter_sample sample_fsr3_jitter(const std::uint64_t pair_id) noexcept
	{
		if (!fsr3_jitter_active.load(std::memory_order_acquire))
			return {};

		const std::uint32_t rw = fsr3_render_width.load(std::memory_order_acquire);
		const std::uint32_t rh = fsr3_render_height.load(std::memory_order_acquire);
		const std::uint32_t dw = fsr3_display_width.load(std::memory_order_acquire);
		if (!rw || !rh || !dw)
			return {};

		const float ratio = (std::max)(1.0f, static_cast<float>(dw) / static_cast<float>(rw));
		const int phase_count = std::clamp(static_cast<int>(std::ceil(8.0f * ratio * ratio)), 8, 64);
		const std::uint32_t index = static_cast<std::uint32_t>(pair_id % static_cast<std::uint64_t>(phase_count)) + 1u;

		const float px_x = halton_sequence(index, 2u) - 0.5f;
		const float px_y = halton_sequence(index, 3u) - 0.5f;
		const float ndc_x = 2.0f * px_x / static_cast<float>(rw);
		const float ndc_y = -2.0f * px_y / static_cast<float>(rh);
		return {px_x, px_y, ndc_x, ndc_y, true};
	}

	inline engine_scene_resolution::extent scale_extent(
	    const std::uint32_t base_width,
	    const std::uint32_t base_height,
	    const std::uint32_t max_width = 16384u,
	    const std::uint32_t max_height = 16384u) noexcept
	{
		const float raw = render_scale.load(std::memory_order_acquire);
		const float s = std::isfinite(raw) ? std::clamp(raw, 0.50f, 1.20f) : 1.0f;
		if (std::abs(s - 1.0f) < 0.005f)
			return {base_width, base_height};
		const auto round8 = [](const float v) noexcept -> std::uint32_t
		{
			const auto rounded = static_cast<std::uint32_t>(std::lround((std::max)(64.0f, v)));
			return (std::max)(64u, (rounded + 4u) & ~7u);
		};
		const std::uint32_t cap_w = (max_width >= 64u) ? (max_width & ~7u) : 16384u;
		const std::uint32_t cap_h = (max_height >= 64u) ? (max_height & ~7u) : 16384u;
		const std::uint32_t w = std::clamp(round8(static_cast<float>(base_width) * s), 64u, cap_w);
		const std::uint32_t h = std::clamp(round8(static_cast<float>(base_height) * s), 64u, cap_h);
		const engine_scene_resolution::extent scaled{w, h};
		return engine_scene_resolution::valid(scaled) ? scaled
		                                              : engine_scene_resolution::extent{base_width, base_height};
	}
}
