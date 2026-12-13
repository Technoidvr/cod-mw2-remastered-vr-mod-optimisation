#pragma once

#include <d3d11.h>
#include <cstdint>

namespace vr::eye_motion_vectors
{
	struct eye_inputs
	{
		ID3D11Texture2D* motion_vectors{};
		ID3D11ShaderResourceView* motion_vectors_srv{};
		ID3D11Texture2D* depth_r32{};
		ID3D11ShaderResourceView* depth_srv{};
		std::uint32_t width{};
		std::uint32_t height{};
		std::uint64_t pair_id{};
		float fov_vertical_rad{1.5707963f};
		float near_plane_meters{0.0254f};
		float jitter_x{};
		float jitter_y{};
		bool jitter_active{};
		bool valid{};
	};

	void set_required_by_upscaler(bool required) noexcept;

	// Returns the most recently generated motion vectors and depth SRV for `eye` (0 or 1).
	// Borrowed pointers remain valid on the D3D11 render thread until the next eye/resize/reset.
	[[nodiscard]] bool get_eye_inputs(std::uint32_t eye, eye_inputs& out) noexcept;
}
