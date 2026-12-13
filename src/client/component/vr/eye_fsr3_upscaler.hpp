#pragma once

#include "component/d3d11.hpp"
#include <d3d11.h>
#include <cstdint>

namespace vr::eye_fsr3_upscaler
{
	// Installs a vkCreateDevice hook before DXVK creates its Vulkan device so
	// cooperative matrix / float8 extensions are enabled for FSR 4 when supported.
	void prepare_dxvk_vulkan_ml_extensions() noexcept;

	// Upscales `source` for `eye` (0 or 1) from render resolution to (`display_width`, `display_height`)
	// using AMD FidelityFX FSR 3.1 / FSR 4 via D3D11<->D3D12 shared-handle interop when enabled.
	// Returns false cleanly when disabled or if inputs/DLLs are unavailable so the caller can fall back.
	[[nodiscard]] bool upscale_eye(std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		std::uint32_t display_width,
		std::uint32_t display_height,
		ID3D11Texture2D*& out_upscaled) noexcept;
}
