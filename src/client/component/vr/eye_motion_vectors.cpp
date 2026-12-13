#include <std_include.hpp>

#include "eye_motion_vectors.hpp"
#include "eye_composition.hpp"
#include "engine_stereo_view.hpp"
#include "render_tuning.hpp"
#include "dxbc_checksum.hpp"
#include "native_conversion_command_list.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include "loader/component_loader.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace vr::eye_motion_vectors
{
	namespace
	{
		constexpr char compute_shader_source[] = R"(
cbuffer MvParams : register(b0)
{
	row_major float4x4 invCurViewProj;
	row_major float4x4 prevViewProj;
	float4 eyeDelta;
	float4 dims;
};

Texture2D<float> gDepth : register(t0);
RWTexture2D<float2> gMotion : register(u0);
RWTexture2D<float> gDepthOut : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
	if (dtid.x >= (uint)dims.x || dtid.y >= (uint)dims.y)
		return;

	float depth = gDepth.Load(int3(dtid.xy, 0));
	gDepthOut[dtid.xy] = depth;
	if (depth <= 1e-6f)
	{
		gMotion[dtid.xy] = float2(0.0f, 0.0f);
		return;
	}

	float2 curUv = (float2(dtid.xy) + 0.5f) * dims.zw;
	float2 curNdc = float2(curUv.x * 2.0f - 1.0f, 1.0f - curUv.y * 2.0f);
	float4 relCurH = mul(float4(curNdc, depth, 1.0f), invCurViewProj);
	if (abs(relCurH.w) <= 1e-6f)
	{
		gMotion[dtid.xy] = float2(0.0f, 0.0f);
		return;
	}

	float3 relCur = relCurH.xyz / relCurH.w;
	float3 relPrev = relCur + eyeDelta.xyz;
	float4 prevClip = mul(float4(relPrev, 1.0f), prevViewProj);
	if (prevClip.w <= 1e-5f)
	{
		gMotion[dtid.xy] = float2(0.0f, 0.0f);
		return;
	}

	float2 prevNdc = prevClip.xy / prevClip.w;
	float2 prevUv = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
	float2 mv = clamp(prevUv - curUv, -1.0f, 1.0f);
	gMotion[dtid.xy] = mv;
}
)";

		constexpr char debug_shader_source[] = R"(
Texture2D<float2> gMotionSrv : register(t0);

struct VsOut
{
	float4 position : SV_Position;
};

VsOut vs(uint id : SV_VertexID)
{
	VsOut o;
	float2 uv = float2((id << 1) & 2, id & 2);
	o.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
	return o;
}

float4 ps(VsOut input) : SV_Target
{
	float2 mv = gMotionSrv.Load(int3((int2)input.position.xy, 0));
	float r = saturate(0.5f + mv.x * 25.0f);
	float g = saturate(0.5f + mv.y * 25.0f);
	float b = saturate(length(mv) * 40.0f);
	return float4(r, g, b, 0.65f);
}
)";

		struct alignas(16) mv_params_cb
		{
			std::array<float, 16> inv_cur_vp{};
			std::array<float, 16> prev_vp{};
			std::array<float, 4> eye_delta{};
			std::array<float, 4> dims{};
		};
		static_assert(sizeof(mv_params_cb) == 160);

		struct depth_format_info
		{
			DXGI_FORMAT copy_typeless{DXGI_FORMAT_UNKNOWN};
			DXGI_FORMAT srv_format{DXGI_FORMAT_UNKNOWN};
			bool is_typeless{};
		};

		[[nodiscard]] depth_format_info map_depth_format(const DXGI_FORMAT format) noexcept
		{
			switch (format)
			{
			case DXGI_FORMAT_R24G8_TYPELESS:
				return {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, true};
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
				return {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, false};
			case DXGI_FORMAT_R32_TYPELESS:
				return {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, true};
			case DXGI_FORMAT_D32_FLOAT:
				return {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, false};
			case DXGI_FORMAT_R32G8X24_TYPELESS:
				return {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, true};
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
				return {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, false};
			case DXGI_FORMAT_R16_TYPELESS:
				return {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, true};
			case DXGI_FORMAT_D16_UNORM:
				return {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, false};
			default:
				return {};
			}
		}

		[[nodiscard]] bool invert_4x4(const std::array<float, 16>& m,
			std::array<float, 16>& inv_out) noexcept
		{
			std::array<double, 16> inv{};
			auto d = [&](const std::size_t i) noexcept { return static_cast<double>(m[i]); };

			inv[0] = d(5) * d(10) * d(15) - d(5) * d(11) * d(14) - d(9) * d(6) * d(15) +
				d(9) * d(7) * d(14) + d(13) * d(6) * d(11) - d(13) * d(7) * d(10);
			inv[4] = -d(4) * d(10) * d(15) + d(4) * d(11) * d(14) + d(8) * d(6) * d(15) -
				d(8) * d(7) * d(14) - d(12) * d(6) * d(11) + d(12) * d(7) * d(10);
			inv[8] = d(4) * d(9) * d(15) - d(4) * d(11) * d(13) - d(8) * d(5) * d(15) +
				d(8) * d(7) * d(13) + d(12) * d(5) * d(11) - d(12) * d(7) * d(9);
			inv[12] = -d(4) * d(9) * d(14) + d(4) * d(10) * d(13) + d(8) * d(5) * d(14) -
				d(8) * d(6) * d(13) - d(12) * d(5) * d(10) + d(12) * d(6) * d(9);

			inv[1] = -d(1) * d(10) * d(15) + d(1) * d(11) * d(14) + d(9) * d(2) * d(15) -
				d(9) * d(3) * d(14) - d(13) * d(2) * d(11) + d(13) * d(3) * d(10);
			inv[5] = d(0) * d(10) * d(15) - d(0) * d(11) * d(14) - d(8) * d(2) * d(15) +
				d(8) * d(3) * d(14) + d(12) * d(2) * d(11) - d(12) * d(3) * d(10);
			inv[9] = -d(0) * d(9) * d(15) + d(0) * d(11) * d(13) + d(8) * d(1) * d(15) -
				d(8) * d(3) * d(13) - d(12) * d(1) * d(11) + d(12) * d(3) * d(9);
			inv[13] = d(0) * d(9) * d(14) - d(0) * d(10) * d(13) - d(8) * d(1) * d(14) +
				d(8) * d(2) * d(13) + d(12) * d(1) * d(10) - d(12) * d(2) * d(9);

			inv[2] = d(1) * d(6) * d(15) - d(1) * d(7) * d(14) - d(5) * d(2) * d(15) +
				d(5) * d(3) * d(14) + d(13) * d(2) * d(7) - d(13) * d(3) * d(6);
			inv[6] = -d(0) * d(6) * d(15) + d(0) * d(7) * d(14) + d(4) * d(2) * d(15) -
				d(4) * d(3) * d(14) - d(12) * d(2) * d(7) + d(12) * d(3) * d(6);
			inv[10] = d(0) * d(5) * d(15) - d(0) * d(7) * d(13) - d(4) * d(1) * d(15) +
				d(4) * d(3) * d(13) + d(12) * d(1) * d(7) - d(12) * d(3) * d(5);
			inv[14] = -d(0) * d(5) * d(14) + d(0) * d(6) * d(13) + d(4) * d(1) * d(14) -
				d(4) * d(2) * d(13) - d(12) * d(1) * d(6) + d(12) * d(2) * d(5);

			inv[3] = -d(1) * d(6) * d(11) + d(1) * d(7) * d(10) + d(5) * d(2) * d(11) -
				d(5) * d(3) * d(10) - d(9) * d(2) * d(7) + d(9) * d(3) * d(6);
			inv[7] = d(0) * d(6) * d(11) - d(0) * d(7) * d(10) - d(4) * d(2) * d(11) +
				d(4) * d(3) * d(10) + d(8) * d(2) * d(7) - d(8) * d(3) * d(6);
			inv[11] = -d(0) * d(5) * d(11) + d(0) * d(7) * d(9) + d(4) * d(1) * d(11) -
				d(4) * d(3) * d(9) - d(8) * d(1) * d(7) + d(8) * d(3) * d(5);
			inv[15] = d(0) * d(5) * d(10) - d(0) * d(6) * d(9) - d(4) * d(1) * d(10) +
				d(4) * d(2) * d(9) + d(8) * d(1) * d(6) - d(8) * d(2) * d(5);

			const double det = d(0) * inv[0] + d(1) * inv[4] + d(2) * inv[8] + d(3) * inv[12];
			if (!std::isfinite(det) || std::abs(det) < 1e-18)
				return false;

			const double rcp_det = 1.0 / det;
			for (std::size_t i = 0; i < 16; ++i)
			{
				const float value = static_cast<float>(inv[i] * rcp_det);
				if (!std::isfinite(value))
					return false;
				inv_out[i] = value;
			}
			return true;
		}

		struct eye_gpu_resources
		{
			Microsoft::WRL::ComPtr<ID3D11Texture2D> mv_texture;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> mv_uav;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mv_srv;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_r32_texture;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depth_r32_uav;
			std::uint32_t width{};
			std::uint32_t height{};

			// Cached direct SRV when source texture supports D3D11_BIND_SHADER_RESOURCE
			ID3D11Texture2D* direct_src_key{};
			DXGI_FORMAT direct_srv_format{DXGI_FORMAT_UNKNOWN};
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> direct_depth_srv;

			// Fallback copy when source depth lacks D3D11_BIND_SHADER_RESOURCE
			Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_copy;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> copy_depth_srv;
			DXGI_FORMAT copy_format{DXGI_FORMAT_UNKNOWN};
			std::uint32_t copy_width{};
			std::uint32_t copy_height{};

			void reset() noexcept
			{
				depth_r32_uav.Reset();
				depth_r32_texture.Reset();
				mv_srv.Reset();
				mv_uav.Reset();
				mv_texture.Reset();
				width = 0;
				height = 0;
				direct_depth_srv.Reset();
				direct_src_key = nullptr;
				direct_srv_format = DXGI_FORMAT_UNKNOWN;
				copy_depth_srv.Reset();
				depth_copy.Reset();
				copy_format = DXGI_FORMAT_UNKNOWN;
				copy_width = 0;
				copy_height = 0;
			}
		};

		struct eye_history
		{
			std::array<float, 16> vp{};
			std::array<float, 3> origin{};
			std::uint64_t pair_id{};
			std::uint64_t device_generation{};
			bool valid{};
		};

		struct gpu_pipeline
		{
			Microsoft::WRL::ComPtr<ID3D11Device> device;
			Microsoft::WRL::ComPtr<ID3D11ComputeShader> mv_cs;
			Microsoft::WRL::ComPtr<ID3D11Buffer> mv_cb;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred;
			Microsoft::WRL::ComPtr<ID3D11VertexShader> debug_vs;
			Microsoft::WRL::ComPtr<ID3D11PixelShader> debug_ps;
			Microsoft::WRL::ComPtr<ID3D11RasterizerState> debug_raster;
			Microsoft::WRL::ComPtr<ID3D11DepthStencilState> debug_depth;
			Microsoft::WRL::ComPtr<ID3D11BlendState> debug_blend;
			std::array<eye_gpu_resources, 2> eyes{};
			bool ready{};

			void reset() noexcept
			{
				for (auto& eye : eyes)
					eye.reset();
				debug_blend.Reset();
				debug_depth.Reset();
				debug_raster.Reset();
				debug_ps.Reset();
				debug_vs.Reset();
				deferred.Reset();
				mv_cb.Reset();
				mv_cs.Reset();
				device.Reset();
				ready = false;
			}

			[[nodiscard]] bool ensure(ID3D11Device* target_device) noexcept
			{
				if (device.Get() == target_device)
					return ready;

				reset();
				if (!target_device)
					return false;

				device = target_device;

				Microsoft::WRL::ComPtr<ID3DBlob> cs_blob, vs_blob, ps_blob, errors;
				if (FAILED(vr::dxbc_checksum::compile_signed(compute_shader_source,
					    sizeof(compute_shader_source) - 1,
					    "eye-motion-vectors-cs",
					    nullptr,
					    nullptr,
					    "main",
					    "cs_5_0",
					    D3DCOMPILE_OPTIMIZATION_LEVEL3,
					    0,
					    &cs_blob,
					    &errors)) ||
				    FAILED(device->CreateComputeShader(
					    cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, &mv_cs)))
				{
					return false;
				}

				if (FAILED(vr::dxbc_checksum::compile_signed(debug_shader_source,
					    sizeof(debug_shader_source) - 1,
					    "eye-motion-vectors-debug",
					    nullptr,
					    nullptr,
					    "vs",
					    "vs_5_0",
					    D3DCOMPILE_OPTIMIZATION_LEVEL3,
					    0,
					    &vs_blob,
					    &errors)) ||
				    FAILED(vr::dxbc_checksum::compile_signed(debug_shader_source,
					    sizeof(debug_shader_source) - 1,
					    "eye-motion-vectors-debug",
					    nullptr,
					    nullptr,
					    "ps",
					    "ps_5_0",
					    D3DCOMPILE_OPTIMIZATION_LEVEL3,
					    0,
					    &ps_blob,
					    &errors)) ||
				    FAILED(device->CreateVertexShader(
					    vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &debug_vs)) ||
				    FAILED(device->CreatePixelShader(
					    ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &debug_ps)) ||
				    FAILED(device->CreateDeferredContext(0, &deferred)))
				{
					return false;
				}

				D3D11_BUFFER_DESC cb_desc{};
				cb_desc.ByteWidth = sizeof(mv_params_cb);
				cb_desc.Usage = D3D11_USAGE_DYNAMIC;
				cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				if (FAILED(device->CreateBuffer(&cb_desc, nullptr, &mv_cb)))
					return false;

				D3D11_RASTERIZER_DESC raster{};
				raster.FillMode = D3D11_FILL_SOLID;
				raster.CullMode = D3D11_CULL_NONE;
				raster.DepthClipEnable = TRUE;

				D3D11_DEPTH_STENCIL_DESC depth{};
				depth.DepthEnable = FALSE;
				depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;

				D3D11_BLEND_DESC blend{};
				auto& rt = blend.RenderTarget[0];
				rt.BlendEnable = TRUE;
				rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
				rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
				rt.BlendOp = D3D11_BLEND_OP_ADD;
				rt.SrcBlendAlpha = D3D11_BLEND_ONE;
				rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
				rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
				rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

				ready = SUCCEEDED(device->CreateRasterizerState(&raster, &debug_raster)) &&
					SUCCEEDED(device->CreateDepthStencilState(&depth, &debug_depth)) &&
					SUCCEEDED(device->CreateBlendState(&blend, &debug_blend));
				return ready;
			}

			[[nodiscard]] bool ensure_eye_mv(const std::uint32_t eye,
				const std::uint32_t width,
				const std::uint32_t height) noexcept
			{
				auto& res = eyes[eye];
				if (res.mv_texture && res.mv_uav && res.mv_srv &&
				    res.depth_r32_texture && res.depth_r32_uav &&
				    res.width == width && res.height == height)
				{
					return true;
				}

				res.depth_r32_uav.Reset();
				res.depth_r32_texture.Reset();
				res.mv_srv.Reset();
				res.mv_uav.Reset();
				res.mv_texture.Reset();
				res.width = 0;
				res.height = 0;

				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = width;
				desc.Height = height;
				desc.MipLevels = 1;
				desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R16G16_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

				if (FAILED(device->CreateTexture2D(&desc, nullptr, &res.mv_texture)))
					return false;

				D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
				uav_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
				uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				if (FAILED(device->CreateUnorderedAccessView(res.mv_texture.Get(), &uav_desc, &res.mv_uav)))
					return false;

				D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
				srv_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
				srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv_desc.Texture2D.MipLevels = 1;
				if (FAILED(device->CreateShaderResourceView(res.mv_texture.Get(), &srv_desc, &res.mv_srv)))
					return false;

				D3D11_TEXTURE2D_DESC d32_desc = desc;
				d32_desc.Format = DXGI_FORMAT_R32_FLOAT;
				if (FAILED(device->CreateTexture2D(&d32_desc, nullptr, &res.depth_r32_texture)))
					return false;

				D3D11_UNORDERED_ACCESS_VIEW_DESC d32_uav_desc{};
				d32_uav_desc.Format = DXGI_FORMAT_R32_FLOAT;
				d32_uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				if (FAILED(device->CreateUnorderedAccessView(
					    res.depth_r32_texture.Get(), &d32_uav_desc, &res.depth_r32_uav)))
				{
					return false;
				}

				res.width = width;
				res.height = height;
				return true;
			}
		};

		std::mutex state_mutex;
		gpu_pipeline pipeline;
		std::array<eye_history, 2> history{};
		std::array<eye_inputs, 2> published_inputs{};

		game::dvar_t* mv_enabled_dvar{};
		game::dvar_t* mv_debug_dvar{};

		std::atomic_bool alive{false};
		std::atomic_bool required_by_upscaler{false};
		std::atomic_uint64_t dispatches{0};
		std::atomic_uint64_t failures{0};
		std::atomic_uint32_t last_width{0};
		std::atomic_uint32_t last_height{0};
		std::atomic_bool last_depth_copied{false};
		std::atomic<const char*> last_reason{"waiting for composition"};

		[[nodiscard]] bool acquire_depth_srv(ID3D11DeviceContext* context,
			ID3D11DepthStencilView* scene_depth,
			const std::uint32_t eye,
			const std::uint32_t expected_width,
			const std::uint32_t expected_height,
			ID3D11ShaderResourceView*& out_srv,
			bool& out_copied) noexcept
		{
			out_srv = nullptr;
			out_copied = false;

			if (!scene_depth)
				return false;

			Microsoft::WRL::ComPtr<ID3D11Resource> resource;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_tex;
			scene_depth->GetResource(&resource);
			if (!resource || FAILED(resource.As(&depth_tex)))
				return false;

			Microsoft::WRL::ComPtr<ID3D11Device> owner;
			depth_tex->GetDevice(&owner);
			if (owner.Get() != pipeline.device.Get())
				return false;

			D3D11_TEXTURE2D_DESC desc{};
			depth_tex->GetDesc(&desc);
			if (desc.Width != expected_width || desc.Height != expected_height ||
			    desc.SampleDesc.Count != 1 || desc.ArraySize != 1)
			{
				return false;
			}

			const auto fmt = map_depth_format(desc.Format);
			if (fmt.srv_format == DXGI_FORMAT_UNKNOWN)
				return false;

			auto& res = pipeline.eyes[eye];
			if ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 && fmt.is_typeless)
			{
				if (!res.direct_depth_srv || res.direct_src_key != depth_tex.Get() ||
				    res.direct_srv_format != fmt.srv_format)
				{
					res.direct_depth_srv.Reset();
					res.direct_src_key = nullptr;
					res.direct_srv_format = DXGI_FORMAT_UNKNOWN;

					D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
					srv_desc.Format = fmt.srv_format;
					srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					srv_desc.Texture2D.MipLevels = 1;
					if (FAILED(pipeline.device->CreateShaderResourceView(
						    depth_tex.Get(), &srv_desc, &res.direct_depth_srv)))
					{
						return false;
					}
					res.direct_src_key = depth_tex.Get();
					res.direct_srv_format = fmt.srv_format;
				}
				out_srv = res.direct_depth_srv.Get();
				out_copied = false;
				return true;
			}

			if (!res.depth_copy || !res.copy_depth_srv || res.copy_width != desc.Width ||
			    res.copy_height != desc.Height || res.copy_format != fmt.copy_typeless)
			{
				res.copy_depth_srv.Reset();
				res.depth_copy.Reset();
				res.copy_format = DXGI_FORMAT_UNKNOWN;
				res.copy_width = 0;
				res.copy_height = 0;

				D3D11_TEXTURE2D_DESC copy_desc{};
				copy_desc.Width = desc.Width;
				copy_desc.Height = desc.Height;
				copy_desc.MipLevels = 1;
				copy_desc.ArraySize = 1;
				copy_desc.Format = fmt.copy_typeless;
				copy_desc.SampleDesc.Count = 1;
				copy_desc.Usage = D3D11_USAGE_DEFAULT;
				copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

				if (FAILED(pipeline.device->CreateTexture2D(&copy_desc, nullptr, &res.depth_copy)))
					return false;

				D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
				srv_desc.Format = fmt.srv_format;
				srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv_desc.Texture2D.MipLevels = 1;
				if (FAILED(pipeline.device->CreateShaderResourceView(
					    res.depth_copy.Get(), &srv_desc, &res.copy_depth_srv)))
				{
					res.depth_copy.Reset();
					return false;
				}

				res.copy_format = fmt.copy_typeless;
				res.copy_width = desc.Width;
				res.copy_height = desc.Height;
			}

			context->CopyResource(res.depth_copy.Get(), depth_tex.Get());
			out_srv = res.copy_depth_srv.Get();
			out_copied = true;
			return true;
		}

		[[nodiscard]] bool finite_floats(const float* values, const std::size_t count) noexcept
		{
			for (std::size_t i = 0; i < count; ++i)
			{
				if (!std::isfinite(values[i]))
					return false;
			}
			return true;
		}

		[[nodiscard]] bool draw_debug_overlay(ID3D11DeviceContext* context,
			ID3D11RenderTargetView* destination,
			ID3D11ShaderResourceView* mv_srv,
			const std::uint32_t width,
			const std::uint32_t height) noexcept
		{
			if (!destination || !mv_srv || !pipeline.deferred ||
			    context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			{
				return false;
			}

			auto* def = pipeline.deferred.Get();
			const D3D11_VIEWPORT vp{0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f};
			def->RSSetViewports(1, &vp);
			def->RSSetState(pipeline.debug_raster.Get());
			def->OMSetRenderTargets(1, &destination, nullptr);
			def->OMSetDepthStencilState(pipeline.debug_depth.Get(), 0);
			def->OMSetBlendState(pipeline.debug_blend.Get(), nullptr, UINT_MAX);
			def->IASetInputLayout(nullptr);
			def->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			def->VSSetShader(pipeline.debug_vs.Get(), nullptr, 0);
			def->PSSetShader(pipeline.debug_ps.Get(), nullptr, 0);
			def->PSSetShaderResources(0, 1, &mv_srv);
			def->Draw(3, 0);

			ID3D11ShaderResourceView* null_srv = nullptr;
			def->PSSetShaderResources(0, 1, &null_srv);

			Microsoft::WRL::ComPtr<ID3D11CommandList> commands;
			if (FAILED(def->FinishCommandList(FALSE, &commands)))
				return false;
			if (!native_conversion_command_list::mark(commands.Get()))
				return false;
			context->ExecuteCommandList(commands.Get(), TRUE);
			return true;
		}

		void on_compose(const eye_composition::event& event,
			ID3D11DeviceContext* context,
			ID3D11ShaderResourceView*,
			ID3D11RenderTargetView* destination) noexcept
		{
			if (!alive.load(std::memory_order_acquire) || event.eye > 1)
				return;

			const bool enabled = (mv_enabled_dvar && mv_enabled_dvar->current.enabled) ||
				required_by_upscaler.load(std::memory_order_acquire);
			if (!enabled)
			{
				last_reason.store("disabled (vr_motionVectors = 0)", std::memory_order_relaxed);
				return;
			}

			if (!context || !event.scene_depth || !event.width || !event.height ||
			    event.width > 16384u || event.height > 16384u)
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("missing context/depth or invalid dimensions", std::memory_order_relaxed);
				return;
			}

			const auto& slot = event.views.eyes[event.eye];
			if (slot.pair_id != event.pair_id || slot.output_eye != event.eye)
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("mismatched stereo eye slot", std::memory_order_relaxed);
				return;
			}

			std::array<float, 16> cur_vp{};
			std::array<float, 3> cur_origin{};
			std::memcpy(cur_vp.data(),
				slot.bytes.data() + engine_stereo_view::h2_current_view_projection_offset,
				sizeof(cur_vp));
			std::memcpy(cur_origin.data(),
				slot.bytes.data() + engine_stereo_view::h2_view_origin_offset,
				sizeof(cur_origin));

			if (!finite_floats(cur_vp.data(), cur_vp.size()) ||
			    !finite_floats(cur_origin.data(), cur_origin.size()))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("non-finite view matrices or origin", std::memory_order_relaxed);
				return;
			}

			std::array<float, 16> inv_cur_vp{};
			if (!invert_4x4(cur_vp, inv_cur_vp))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("singular current view-projection matrix", std::memory_order_relaxed);
				return;
			}

			Microsoft::WRL::ComPtr<ID3D11Device> device;
			context->GetDevice(&device);
			if (!device)
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("missing D3D11 device", std::memory_order_relaxed);
				return;
			}

			const std::lock_guard lock(state_mutex);
			if (!pipeline.ensure(device.Get()))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("shader/pipeline compilation failed", std::memory_order_relaxed);
				return;
			}

			if (!pipeline.ensure_eye_mv(event.eye, event.width, event.height))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("MV texture allocation failed", std::memory_order_relaxed);
				return;
			}

			ID3D11ShaderResourceView* depth_srv = nullptr;
			bool depth_copied = false;
			if (!acquire_depth_srv(context,
				    event.scene_depth,
				    event.eye,
				    event.width,
				    event.height,
				    depth_srv,
				    depth_copied))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("unsupported or mismatched depth buffer", std::memory_order_relaxed);
				return;
			}

			auto& hist = history[event.eye];
			const bool contiguous = hist.valid &&
				hist.device_generation == event.device_generation &&
				event.pair_id > hist.pair_id &&
				(event.pair_id - hist.pair_id) <= 8u;

			mv_params_cb params{};
			params.inv_cur_vp = inv_cur_vp;
			if (contiguous)
			{
				params.prev_vp = hist.vp;
				params.eye_delta = {
					cur_origin[0] - hist.origin[0],
					cur_origin[1] - hist.origin[1],
					cur_origin[2] - hist.origin[2],
					0.0f};
			}
			else
			{
				params.prev_vp = cur_vp;
				params.eye_delta = {0.0f, 0.0f, 0.0f, 0.0f};
			}
			params.dims = {
				static_cast<float>(event.width),
				static_cast<float>(event.height),
				1.0f / static_cast<float>(event.width),
				1.0f / static_cast<float>(event.height)};

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(pipeline.mv_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("constant buffer Map failed", std::memory_order_relaxed);
				return;
			}
			std::memcpy(mapped.pData, &params, sizeof(params));
			context->Unmap(pipeline.mv_cb.Get(), 0);

			// Save compute state (and OM DSV if reading scene depth directly as SRV).
			Microsoft::WRL::ComPtr<ID3D11ComputeShader> prev_cs;
			Microsoft::WRL::ComPtr<ID3D11Buffer> prev_cb;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prev_srv;
			std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, 2> prev_uavs{};
			UINT prev_cs_instances = 0;
			context->CSGetShader(&prev_cs, nullptr, &prev_cs_instances);
			context->CSGetConstantBuffers(0, 1, &prev_cb);
			context->CSGetShaderResources(0, 1, &prev_srv);
			std::array<ID3D11UnorderedAccessView*, 2> prev_uav_ptrs{};
			context->CSGetUnorderedAccessViews(0, 2, prev_uav_ptrs.data());
			for (std::size_t i = 0; i < 2; ++i)
				prev_uavs[i].Attach(prev_uav_ptrs[i]);

			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> prev_rtvs{};
			Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prev_dsv;
			if (!depth_copied)
			{
				context->OMGetRenderTargets(
					D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prev_rtvs.data(), &prev_dsv);
				if (prev_dsv)
					context->OMSetRenderTargets(0, nullptr, nullptr);
			}

			auto* cb = pipeline.mv_cb.Get();
			std::array<ID3D11UnorderedAccessView*, 2> uavs{
				pipeline.eyes[event.eye].mv_uav.Get(),
				pipeline.eyes[event.eye].depth_r32_uav.Get()};
			context->CSSetShader(pipeline.mv_cs.Get(), nullptr, 0);
			context->CSSetConstantBuffers(0, 1, &cb);
			context->CSSetShaderResources(0, 1, &depth_srv);
			context->CSSetUnorderedAccessViews(0, 2, uavs.data(), nullptr);

			context->Dispatch((event.width + 7u) / 8u, (event.height + 7u) / 8u, 1u);

			ID3D11ShaderResourceView* null_srv = nullptr;
			std::array<ID3D11UnorderedAccessView*, 2> null_uavs{nullptr, nullptr};
			context->CSSetShaderResources(0, 1, &null_srv);
			context->CSSetUnorderedAccessViews(0, 2, null_uavs.data(), nullptr);

			if (!depth_copied)
			{
				if (prev_dsv)
				{
					context->OMSetRenderTargets(
						D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prev_rtvs.data(), prev_dsv.Get());
				}
				for (auto*& rtv : prev_rtvs)
				{
					if (rtv)
					{
						rtv->Release();
						rtv = nullptr;
					}
				}
			}

			std::array<ID3D11UnorderedAccessView*, 2> restore_uavs{
				prev_uavs[0].Get(),
				prev_uavs[1].Get()};
			auto* restore_srv = prev_srv.Get();
			auto* restore_cb = prev_cb.Get();
			context->CSSetUnorderedAccessViews(0, 2, restore_uavs.data(), nullptr);
			context->CSSetShaderResources(0, 1, &restore_srv);
			context->CSSetConstantBuffers(0, 1, &restore_cb);
			context->CSSetShader(prev_cs.Get(), nullptr, 0);

			float proj_y = 0.0f;
			float reverse_z_scale = 0.0f;
			std::memcpy(&proj_y, slot.bytes.data() + 0x40 + 5 * sizeof(float), sizeof(proj_y));
			std::memcpy(&reverse_z_scale, slot.bytes.data() + 0x148, sizeof(reverse_z_scale));
			const float fov_vertical_rad = (std::isfinite(proj_y) && std::abs(proj_y) > 0.05f)
				? std::clamp(2.0f * std::atan(1.0f / std::abs(proj_y)), 0.3f, 2.8f)
				: 1.5707963f;
			const float near_plane_meters = (std::isfinite(reverse_z_scale) && reverse_z_scale > 0.0f)
				? std::clamp(reverse_z_scale * 0.0254f, 0.005f, 1.0f)
				: 0.0254f;

			hist.vp = cur_vp;
			hist.origin = cur_origin;
			hist.pair_id = event.pair_id;
			hist.device_generation = event.device_generation;
			hist.valid = true;

			const auto jitter = render_tuning::sample_fsr3_jitter(event.pair_id);
			auto& out_eye = published_inputs[event.eye];
			out_eye.motion_vectors = pipeline.eyes[event.eye].mv_texture.Get();
			out_eye.motion_vectors_srv = pipeline.eyes[event.eye].mv_srv.Get();
			out_eye.depth_r32 = pipeline.eyes[event.eye].depth_r32_texture.Get();
			out_eye.depth_srv = depth_srv;
			out_eye.width = event.width;
			out_eye.height = event.height;
			out_eye.pair_id = event.pair_id;
			out_eye.fov_vertical_rad = fov_vertical_rad;
			out_eye.near_plane_meters = near_plane_meters;
			out_eye.jitter_x = jitter.px_x;
			out_eye.jitter_y = jitter.px_y;
			out_eye.jitter_active = jitter.active;
			out_eye.valid = true;

			dispatches.fetch_add(1, std::memory_order_relaxed);
			last_width.store(event.width, std::memory_order_relaxed);
			last_height.store(event.height, std::memory_order_relaxed);
			last_depth_copied.store(depth_copied, std::memory_order_relaxed);
			last_reason.store(contiguous ? "ok" : "ok (history seeded)", std::memory_order_relaxed);

			if (mv_debug_dvar && mv_debug_dvar->current.enabled)
			{
				if (!draw_debug_overlay(context,
					    destination,
					    pipeline.eyes[event.eye].mv_srv.Get(),
					    event.width,
					    event.height))
				{
					last_reason.store("debug overlay draw failed", std::memory_order_relaxed);
				}
			}
		}
	}

	void set_required_by_upscaler(const bool required) noexcept
	{
		required_by_upscaler.store(required, std::memory_order_release);
	}

	bool get_eye_inputs(const std::uint32_t eye, eye_inputs& out) noexcept
	{
		out = {};
		if (eye > 1 || !alive.load(std::memory_order_acquire))
			return false;

		const std::lock_guard lock(state_mutex);
		if (!published_inputs[eye].valid)
			return false;

		out = published_inputs[eye];
		return true;
	}

	class component final : public component_interface
	{
		eye_composition::consumer_registration composition_registration;

	  public:
		void post_unpack() override
		{
			mv_enabled_dvar = dvars::register_bool("vr_motionVectors",
				false,
				game::DVAR_FLAG_SAVED,
				"Enable per-eye 2D motion vector compute pass for temporal upscaling");
			mv_debug_dvar = dvars::register_bool("vr_mvDebug",
				false,
				game::DVAR_FLAG_NONE,
				"Overlay per-eye 2D motion vectors visualization on the VR eye target");

			alive.store(true, std::memory_order_release);
			composition_registration = eye_composition::register_consumer(
				on_compose, eye_composition::layer::motion_vectors);

			command::add("vr_mv_status", []
			{
				const bool en = mv_enabled_dvar && mv_enabled_dvar->current.enabled;
				const bool dbg = mv_debug_dvar && mv_debug_dvar->current.enabled;
				console::info(
					"[VR MV] enabled=%d debug=%d dispatches=%llu failures=%llu res=%ux%u depth=%s reason=%s\n",
					en ? 1 : 0,
					dbg ? 1 : 0,
					dispatches.load(std::memory_order_relaxed),
					failures.load(std::memory_order_relaxed),
					last_width.load(std::memory_order_relaxed),
					last_height.load(std::memory_order_relaxed),
					last_depth_copied.load(std::memory_order_relaxed) ? "copied-srv" : "direct-srv",
					last_reason.load(std::memory_order_relaxed));
			});
		}

		void pre_destroy() override
		{
			alive.store(false, std::memory_order_release);
			composition_registration.reset();
			const std::lock_guard lock(state_mutex);
			published_inputs = {};
			history = {};
			pipeline.reset();
		}
	};
}

REGISTER_COMPONENT(vr::eye_motion_vectors::component)
