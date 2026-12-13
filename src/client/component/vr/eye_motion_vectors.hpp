#pragma once

#include <d3d11.h>
#include <cstdint>

namespace vr::eye_motion_vectors
{
	struct eye_inputs
	{
		ID3D11Texture2D* motion_vectors{};
		ID3D11ShaderResourceView* motion_vectors_srv{};
		ID3D11ShaderResourceView* depth_srv{};
		std::uint32_t width{};
		std::uint32_t height{};
		std::uint64_t pair_id{};
		bool valid{};
	};

	// Returns the most recently generated motion vectors and depth SRV for `eye` (0 or 1).
	// Borrowed pointers remain valid on the D3D11 render thread until the next eye/resize/reset.
	[[nodiscard]] bool get_eye_inputs(std::uint32_t eye, eye_inputs& out) noexcept;
}
