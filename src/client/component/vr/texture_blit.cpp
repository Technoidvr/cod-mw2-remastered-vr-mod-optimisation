#include <std_include.hpp>
#include "texture_blit.hpp"
#include "native_conversion_command_list.hpp"
#include <d3dcompiler.h>
#include "dxbc_checksum.hpp"
#pragma comment(lib, "d3dcompiler.lib")

namespace vr::texture_blit
{
	namespace
	{
		constexpr char vertex_source[] = R"(
struct Output
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};
Output main(uint vertex_id : SV_VertexID)
{
    // One fullscreen triangle avoids a diagonal seam between two primitives.
    const float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    const float2 uvs[3] = {float2(0,1), float2(0,-1), float2(2,1)};
    Output output;
    output.position = float4(positions[vertex_id], 0, 1);
    output.uv = uvs[vertex_id];
    return output;
})";
		constexpr char pixel_source[] = R"(
Texture2D<float4> source : register(t0);
SamplerState sampling : register(s0);
cbuffer Parameters : register(b0)
{
    uint mode;
    float dim;
    float sharpness;
    float padding0;
    float2 rcp_source_size;
    float2 input_size;
    float2 output_size;
    float2 padding1;
};
// Values match texture_blit::encoding sent through Parameters.
static const uint SOURCE_LINEAR = 0;
static const uint SOURCE_ENCODED_PREMULTIPLIED = 1;
static const uint SOURCE_ENCODED_OPAQUE = 2;
float3 decode_srgb(float3 encoded)
{
    float3 low = encoded / 12.92;
    float3 high = pow(max((encoded + 0.055) / 1.055, 0), 2.4);
    return float3(encoded.r <= 0.04045 ? low.r : high.r,
                  encoded.g <= 0.04045 ? low.g : high.g,
                  encoded.b <= 0.04045 ? low.b : high.b);
}
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 color = source.Sample(sampling, uv);
    if (mode == SOURCE_LINEAR)
    {
        if (sharpness > 0.001)
        {
            float3 ec = max(color.rgb, 0.0);
            float3 b = max(source.SampleLevel(sampling, uv + float2(0.0, -rcp_source_size.y), 0.0).rgb, 0.0);
            float3 d = max(source.SampleLevel(sampling, uv + float2(-rcp_source_size.x, 0.0), 0.0).rgb, 0.0);
            float3 f = max(source.SampleLevel(sampling, uv + float2(rcp_source_size.x, 0.0), 0.0).rgb, 0.0);
            float3 h = max(source.SampleLevel(sampling, uv + float2(0.0, rcp_source_size.y), 0.0).rgb, 0.0);
            float3 mn = min(min(min(b, d), min(f, h)), ec);
            float3 mx = max(max(max(b, d), max(f, h)), ec);
            float3 amp = sqrt(saturate(min(mn, max(1.0 - mx, 0.0)) / max(mx, 1e-5)));
            float peak = -0.2 * saturate(sharpness);
            float3 w = amp * peak;
            float3 out_rgb = max(((b + d + f + h) * w + ec) / max(1.0 + 4.0 * w, 1e-4), 0.0);
            return float4(out_rgb * (1.0 - dim), color.a);
        }
        return float4(color.rgb * (1.0 - dim), color.a);
    }

    float alpha = mode == SOURCE_ENCODED_OPAQUE ? 1 : color.a;
    float3 encoded = color.rgb;
    // Native UI was premultiplied in encoded space. Undo it before decoding,
    // then premultiply in linear space for the compositor's blend operation.
    if (mode == SOURCE_ENCODED_PREMULTIPLIED)
        encoded = color.a > 0 ? color.rgb / color.a : 0;
    return float4(decode_srgb(encoded) * alpha, alpha);
})";
		// AMD FidelityFX FSR 1.0 EASU (12-tap Edge-Adaptive Spatial Upsampling).
		constexpr char easu_pixel_source[] = R"(
Texture2D<float4> source : register(t0);
SamplerState point_sampling : register(s0);
SamplerState linear_sampling : register(s1);
cbuffer Parameters : register(b0)
{
    uint mode;
    float dim;
    float sharpness;
    float padding0;
    float2 rcp_source_size;
    float2 input_size;
    float2 output_size;
    float2 padding1;
};
float3 fsr_sample(float2 texel)
{
    return max(source.SampleLevel(point_sampling, (texel + 0.5) * rcp_source_size, 0.0).rgb, 0.0);
}
void fsr_easu_set(inout float2 dir, inout float len, float2 pp, bool biS, bool biT, bool biU, bool biV,
                  float lA, float lB, float lC, float lD, float lE)
{
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;
    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = lenX > 1e-6 ? 1.0 / lenX : 0.0;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;
    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = lenY > 1e-6 ? 1.0 / lenY : 0.0;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}
void fsr_easu_tap(inout float3 aC, inout float aW, float2 off, float2 dir, float2 len, float lob, float clp, float3 c)
{
    float2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len;
    float d2 = min(dot(v, v), clp);
    float wB = (2.0 / 5.0) * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float2 pp = uv * input_size - 0.5;
    float2 fp = floor(pp);
    pp -= fp;

    // 12-tap cross around texel quad (F, G, J, K).
    float3 b = fsr_sample(fp + float2( 0.0, -1.0));
    float3 c = fsr_sample(fp + float2( 1.0, -1.0));
    float3 e = fsr_sample(fp + float2(-1.0,  0.0));
    float3 f = fsr_sample(fp + float2( 0.0,  0.0));
    float3 g = fsr_sample(fp + float2( 1.0,  0.0));
    float3 h = fsr_sample(fp + float2( 2.0,  0.0));
    float3 i = fsr_sample(fp + float2(-1.0,  1.0));
    float3 j = fsr_sample(fp + float2( 0.0,  1.0));
    float3 k = fsr_sample(fp + float2( 1.0,  1.0));
    float3 l = fsr_sample(fp + float2( 2.0,  1.0));
    float3 n = fsr_sample(fp + float2( 0.0,  2.0));
    float3 o = fsr_sample(fp + float2( 1.0,  2.0));

    float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
    float cL = c.b * 0.5 + (c.r * 0.5 + c.g);
    float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
    float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
    float gL = g.b * 0.5 + (g.r * 0.5 + g.g);
    float hL = h.b * 0.5 + (h.r * 0.5 + h.g);
    float iL = i.b * 0.5 + (i.r * 0.5 + i.g);
    float jL = j.b * 0.5 + (j.r * 0.5 + j.g);
    float kL = k.b * 0.5 + (k.r * 0.5 + k.g);
    float lL = l.b * 0.5 + (l.r * 0.5 + l.g);
    float nL = n.b * 0.5 + (n.r * 0.5 + n.g);
    float oL = o.b * 0.5 + (o.r * 0.5 + o.g);

    float2 dir = float2(0.0, 0.0);
    float len = 0.0;
    fsr_easu_set(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    fsr_easu_set(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    fsr_easu_set(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    fsr_easu_set(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = zro ? 1.0 : rsqrt(dirR);
    dir = zro ? float2(1.0, 0.0) : dir * dirR;

    len = len * 0.5;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;

    float3 min4 = min(min(f, g), min(j, k));
    float3 max4 = max(max(f, g), max(j, k));
    float3 aC = float3(0.0, 0.0, 0.0);
    float aW = 0.0;
    fsr_easu_tap(aC, aW, float2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);
    fsr_easu_tap(aC, aW, float2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);
    fsr_easu_tap(aC, aW, float2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);
    fsr_easu_tap(aC, aW, float2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);
    fsr_easu_tap(aC, aW, float2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);
    fsr_easu_tap(aC, aW, float2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);
    fsr_easu_tap(aC, aW, float2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);
    fsr_easu_tap(aC, aW, float2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);
    fsr_easu_tap(aC, aW, float2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);
    fsr_easu_tap(aC, aW, float2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);
    fsr_easu_tap(aC, aW, float2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);
    fsr_easu_tap(aC, aW, float2( 1.0,  2.0) - pp, dir, len2, lob, clp, o);

    float3 rgb = min(max4, max(min4, aC / max(aW, 1e-5)));
    float a = source.SampleLevel(linear_sampling, uv, 0.0).a;
    return float4(rgb, a);
})";
		// AMD FidelityFX FSR 1.0 RCAS (Robust Contrast-Adaptive Sharpening).
		constexpr char rcas_pixel_source[] = R"(
Texture2D<float4> source : register(t0);
SamplerState point_sampling : register(s0);
cbuffer Parameters : register(b0)
{
    uint mode;
    float dim;
    float sharpness;
    float padding0;
    float2 rcp_source_size;
    float2 input_size;
    float2 output_size;
    float2 padding1;
};
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = source.SampleLevel(point_sampling, uv, 0.0);
    float3 e = max(c.rgb, 0.0);
    float3 b = max(source.SampleLevel(point_sampling, uv + float2(0.0, -rcp_source_size.y), 0.0).rgb, 0.0);
    float3 d = max(source.SampleLevel(point_sampling, uv + float2(-rcp_source_size.x, 0.0), 0.0).rgb, 0.0);
    float3 f = max(source.SampleLevel(point_sampling, uv + float2(rcp_source_size.x, 0.0), 0.0).rgb, 0.0);
    float3 h = max(source.SampleLevel(point_sampling, uv + float2(0.0, rcp_source_size.y), 0.0).rgb, 0.0);

    float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
    float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
    float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
    float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
    float hL = h.b * 0.5 + (h.r * 0.5 + h.g);

    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float max_l = max(max(bL, dL), max(max(fL, hL), eL));
    float min_l = min(min(bL, dL), min(min(fL, hL), eL));
    nz = saturate(abs(nz) / max(max_l - min_l, 1e-5));
    nz = -0.5 * nz + 1.0;

    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));
    float3 hitMin = min(mn4, 1.0) / max(4.0 * mx4, 1e-5);
    float3 hitMax = (1.0 - saturate(mx4)) / min(4.0 * saturate(mn4) - 4.0, -1e-5);
    float3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.25, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * saturate(sharpness);
    lobe *= nz;

    float3 rgb = max((lobe * (b + d + f + h) + e) / max(4.0 * lobe + 1.0, 1e-4), 0.0);
    return float4(rgb * (1.0 - dim), c.a);
})";
	}
	void renderer::reset() noexcept
	{
		sources_ = {};
		commands_ = {};
		last_parameters_ = {};
		last_rcas_parameters_ = {};
		has_last_parameters_ = false;
		has_last_rcas_parameters_ = false;
		intermediate_.Reset();
		intermediate_rtv_.Reset();
		intermediate_srv_.Reset();
		intermediate_width_ = 0;
		intermediate_height_ = 0;
		validated_device_.Reset();
		device_.Reset();
		deferred_.Reset();
		vertex_.Reset();
		pixel_.Reset();
		easu_pixel_.Reset();
		rcas_pixel_.Reset();
		sampler_.Reset();
		point_sampler_.Reset();
		rasterizer_.Reset();
		depth_.Reset();
		blend_.Reset();
		parameters_.Reset();
		rcas_parameters_.Reset();
		cursor_ = 0;
		command_cursor_ = 0;
	}
	bool renderer::ensure(ID3D11Device* device, std::string& error)
	{
		if (device_.Get() == device && deferred_)
			return true;
		if ((device_ && device_.Get() != device) ||
		    (validated_device_ && validated_device_.Get() != device))
			reset();
		Microsoft::WRL::ComPtr<ID3DBlob> vertex, pixel, easu_pixel, rcas_pixel, errors;
		if (FAILED(vr::dxbc_checksum::compile_signed(vertex_source,
		                      sizeof(vertex_source) - 1,
		                      "texture-blit",
		                      nullptr,
		                      nullptr,
		                      "main",
		                      "vs_5_0",
		                      D3DCOMPILE_OPTIMIZATION_LEVEL3,
		                      0,
		                      &vertex,
		                      &errors)) ||
		    FAILED(vr::dxbc_checksum::compile_signed(pixel_source,
		                      sizeof(pixel_source) - 1,
		                      "texture-blit",
		                      nullptr,
		                      nullptr,
		                      "main",
		                      "ps_5_0",
		                      D3DCOMPILE_OPTIMIZATION_LEVEL3,
		                      0,
		                      &pixel,
		                      &errors)) ||
		    FAILED(vr::dxbc_checksum::compile_signed(easu_pixel_source,
		                      sizeof(easu_pixel_source) - 1,
		                      "texture-blit-easu",
		                      nullptr,
		                      nullptr,
		                      "main",
		                      "ps_5_0",
		                      D3DCOMPILE_OPTIMIZATION_LEVEL3,
		                      0,
		                      &easu_pixel,
		                      &errors)) ||
		    FAILED(vr::dxbc_checksum::compile_signed(rcas_pixel_source,
		                      sizeof(rcas_pixel_source) - 1,
		                      "texture-blit-rcas",
		                      nullptr,
		                      nullptr,
		                      "main",
		                      "ps_5_0",
		                      D3DCOMPILE_OPTIMIZATION_LEVEL3,
		                      0,
		                      &rcas_pixel,
		                      &errors)))
		{
			error = "texture blit shader compilation failed";
			if (errors)
				error += ": " + std::string(static_cast<const char*>(errors->GetBufferPointer()),
				                            (std::min)(std::size_t(4096), errors->GetBufferSize()));
			return false;
		}
		D3D11_SAMPLER_DESC sampler{};
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD = D3D11_FLOAT32_MAX;
		D3D11_SAMPLER_DESC point_sampler = sampler;
		point_sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		D3D11_RASTERIZER_DESC raster{};
		raster.FillMode = D3D11_FILL_SOLID;
		raster.CullMode = D3D11_CULL_NONE;
		raster.DepthClipEnable = TRUE;
		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		D3D11_BLEND_DESC blend{};
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		D3D11_BUFFER_DESC buffer{};
		buffer.ByteWidth = sizeof(shader_parameters);
		buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		buffer.Usage = D3D11_USAGE_DEFAULT;
		if (FAILED(device->CreateDeferredContext(0, &deferred_)) ||
		    !native_conversion_command_list::mark_recording_context(deferred_.Get()) ||
		    FAILED(device->CreateVertexShader(
		        vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &vertex_)) ||
		    FAILED(device->CreatePixelShader(
		        pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &pixel_)) ||
		    FAILED(device->CreatePixelShader(
		        easu_pixel->GetBufferPointer(), easu_pixel->GetBufferSize(), nullptr, &easu_pixel_)) ||
		    FAILED(device->CreatePixelShader(
		        rcas_pixel->GetBufferPointer(), rcas_pixel->GetBufferSize(), nullptr, &rcas_pixel_)) ||
		    FAILED(device->CreateSamplerState(&sampler, &sampler_)) ||
		    FAILED(device->CreateSamplerState(&point_sampler, &point_sampler_)) ||
		    FAILED(device->CreateRasterizerState(&raster, &rasterizer_)) ||
		    FAILED(device->CreateDepthStencilState(&depth, &depth_)) ||
		    FAILED(device->CreateBlendState(&blend, &blend_)) ||
		    FAILED(device->CreateBuffer(&buffer, nullptr, &parameters_)) ||
		    FAILED(device->CreateBuffer(&buffer, nullptr, &rcas_parameters_)))
		{
			reset();
			error = "texture blit D3D11 pipeline creation failed";
			return false;
		}
		device_ = device;
		validated_device_ = device;
		return true;
	}
	bool renderer::ensure_intermediate(ID3D11Device* device,
	                                   const unsigned width,
	                                   const unsigned height,
	                                   std::string& error)
	{
		if (intermediate_ && intermediate_rtv_ && intermediate_srv_ &&
		    intermediate_width_ == width && intermediate_height_ == height)
			return true;
		intermediate_.Reset();
		intermediate_rtv_.Reset();
		intermediate_srv_.Reset();
		intermediate_width_ = 0;
		intermediate_height_ = 0;
		commands_ = {};
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, &intermediate_)) ||
		    FAILED(device->CreateRenderTargetView(intermediate_.Get(), nullptr, &intermediate_rtv_)) ||
		    FAILED(device->CreateShaderResourceView(intermediate_.Get(), nullptr, &intermediate_srv_)))
		{
			intermediate_.Reset();
			intermediate_rtv_.Reset();
			intermediate_srv_.Reset();
			error = "texture blit FSR intermediate target creation failed";
			return false;
		}
		intermediate_width_ = width;
		intermediate_height_ = height;
		return true;
	}
	bool renderer::draw(const draw_request& request, std::string& error)
	{
		const auto& [graphics, source, destination, width, height, format, dim, sharpness, fsr] = request;
		if (!graphics || !source || !destination || !width || !height || width > 8192 || height > 8192)
		{
			error = "invalid texture blit arguments";
			return false;
		}
		if (graphics.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
		{
			error = "texture blit requires separate source/output on the same immediate-context device";
			return false;
		}
		if ((device_ && device_.Get() != graphics.device.Get()) ||
		    (validated_device_ && validated_device_.Get() != graphics.device.Get()))
		{
			reset();
		}
		Microsoft::WRL::ComPtr<ID3D11Device> target_device;
		destination->GetDevice(&target_device);
		Microsoft::WRL::ComPtr<ID3D11Resource> target;
		destination->GetResource(&target);
		if (target_device != graphics.device || !target || target.Get() == source)
		{
			error = "texture blit requires separate source/output on the same immediate-context device";
			return false;
		}
		cached_source* any_source_entry = nullptr;
		cached_source* exact_entry = nullptr;
		if (validated_device_.Get() == graphics.device.Get())
		{
			for (auto& entry : sources_)
			{
				if (entry.texture.Get() == source)
				{
					if (!any_source_entry)
						any_source_entry = &entry;
					if (entry.format == format)
					{
						exact_entry = &entry;
						break;
					}
				}
			}
		}
		D3D11_TEXTURE2D_DESC src_desc{};
		if (any_source_entry)
		{
			src_desc = any_source_entry->description;
		}
		else
		{
			Microsoft::WRL::ComPtr<ID3D11Device> source_device;
			source->GetDevice(&source_device);
			if (source_device != graphics.device)
			{
				error = "texture blit requires separate source/output on the same immediate-context device";
				return false;
			}
			source->GetDesc(&src_desc);
			validated_device_ = graphics.device;
		}
		const float clamped_dim = std::isfinite(dim) ? std::clamp(dim, 0.f, 1.f) : 0.f;
		const float clamped_sharpness = std::isfinite(sharpness) ? std::clamp(sharpness, 0.f, 1.f) : 0.f;
		const bool use_fsr = fsr && format == encoding::linear;
		const bool fsr_upscale = use_fsr && (src_desc.Width < width || src_desc.Height < height);
		if (format == encoding::linear && !use_fsr && clamped_dim == 0.f && clamped_sharpness == 0.f)
		{
			D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
			destination->GetDesc(&rtv_desc);
			Microsoft::WRL::ComPtr<ID3D11Texture2D> target_tex;
			if (rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D &&
			    rtv_desc.Texture2D.MipSlice == 0 &&
			    SUCCEEDED(target.As(&target_tex)) && target_tex)
			{
				D3D11_TEXTURE2D_DESC dst_desc{};
				target_tex->GetDesc(&dst_desc);
				if (src_desc.Width == width && src_desc.Height == height &&
				    dst_desc.Width == width && dst_desc.Height == height &&
				    src_desc.Format == dst_desc.Format &&
				    src_desc.MipLevels == 1 && dst_desc.MipLevels == 1 &&
				    src_desc.ArraySize == 1 && dst_desc.ArraySize == 1 &&
				    src_desc.SampleDesc.Count == 1 && dst_desc.SampleDesc.Count == 1)
				{
					const auto queue = d3d11::acquire_gpu_queue_interop();
					graphics.context->CopyResource(target.Get(), source);
					if (FAILED(graphics.device->GetDeviceRemovedReason()))
					{
						error = "texture blit device was removed";
						return false;
					}
					if (!any_source_entry)
					{
						auto& entry = sources_[cursor_++ % sources_.size()];
						entry = {};
						entry.texture = source;
						entry.description = src_desc;
						entry.format = format;
					}
					return true;
				}
			}
		}
		if (!ensure(graphics.device.Get(), error))
			return false;
		cached_source* cached = exact_entry;
		if (!cached || !cached->view)
		{
			if (src_desc.MipLevels != 1 || src_desc.ArraySize != 1 || src_desc.SampleDesc.Count != 1)
			{
				error = "texture blit source is not a single sampled 2D image";
				return false;
			}
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = src_desc.Format;
			if (format != encoding::linear)
			{
				if (view.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
					view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				if (view.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
					view.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			}
			view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			view.Texture2D.MipLevels = 1;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> shader_view;
			if (FAILED(graphics.device->CreateShaderResourceView(source, &view, &shader_view)))
			{
				error = "texture blit source view creation failed";
				return false;
			}
			if (!cached)
			{
				cached = &sources_[cursor_++ % sources_.size()];
				*cached = {};
				cached->texture = source;
				cached->description = src_desc;
				cached->format = format;
			}
			cached->view = std::move(shader_view);
			for (auto& cmd : commands_)
			{
				if (cmd.source == source && cmd.format == format)
					cmd = {};
			}
		}
		if (fsr_upscale && !ensure_intermediate(graphics.device.Get(), width, height, error))
			return false;
		const float src_w = static_cast<float>((std::max)(1u, src_desc.Width));
		const float src_h = static_cast<float>((std::max)(1u, src_desc.Height));
		const float dst_w = static_cast<float>((std::max)(1u, width));
		const float dst_h = static_cast<float>((std::max)(1u, height));
		const float effective_rcas_sharpness = use_fsr
			? (0.35f + 0.65f * clamped_sharpness)
			: clamped_sharpness;
		const shader_parameters parameters{
		    static_cast<unsigned>(format),
		    fsr_upscale ? 0.f : clamped_dim,
		    use_fsr ? effective_rcas_sharpness : clamped_sharpness,
		    0.f,
		    {1.0f / src_w, 1.0f / src_h},
		    {src_w, src_h},
		    {dst_w, dst_h},
		    {0.f, 0.f}};
		const shader_parameters rcas_parameters{
		    static_cast<unsigned>(format),
		    clamped_dim,
		    effective_rcas_sharpness,
		    0.f,
		    {1.0f / dst_w, 1.0f / dst_h},
		    {dst_w, dst_h},
		    {dst_w, dst_h},
		    {0.f, 0.f}};
		Microsoft::WRL::ComPtr<ID3D11CommandList> commands;
		for (const auto& cmd : commands_)
		{
			if (cmd.list && cmd.source == source && cmd.destination == destination &&
			    cmd.width == width && cmd.height == height && cmd.format == format &&
			    cmd.fsr == use_fsr)
			{
				commands = cmd.list;
				break;
			}
		}
		if (!commands)
		{
			const float blend[4]{};
			deferred_->OMSetBlendState(blend_.Get(), blend, D3D11_DEFAULT_SAMPLE_MASK);
			deferred_->OMSetDepthStencilState(depth_.Get(), 0);
			deferred_->RSSetState(rasterizer_.Get());
			const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
			deferred_->RSSetViewports(1, &viewport);
			deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			deferred_->VSSetShader(vertex_.Get(), nullptr, 0);
			ID3D11ShaderResourceView* const null_srv = nullptr;
			if (fsr_upscale)
			{
				ID3D11RenderTargetView* const rtv = intermediate_rtv_.Get();
				deferred_->OMSetRenderTargets(1, &rtv, nullptr);
				deferred_->PSSetShader(easu_pixel_.Get(), nullptr, 0);
				deferred_->PSSetShaderResources(0, 1, cached->view.GetAddressOf());
				std::array<ID3D11SamplerState*, 2> samplers{point_sampler_.Get(), sampler_.Get()};
				deferred_->PSSetSamplers(0, 2, samplers.data());
				deferred_->PSSetConstantBuffers(0, 1, parameters_.GetAddressOf());
				deferred_->Draw(3, 0);
				deferred_->PSSetShaderResources(0, 1, &null_srv);
				deferred_->OMSetRenderTargets(0, nullptr, nullptr);

				deferred_->OMSetRenderTargets(1, &destination, nullptr);
				deferred_->PSSetShader(rcas_pixel_.Get(), nullptr, 0);
				deferred_->PSSetShaderResources(0, 1, intermediate_srv_.GetAddressOf());
				deferred_->PSSetSamplers(0, 1, point_sampler_.GetAddressOf());
				deferred_->PSSetConstantBuffers(0, 1, rcas_parameters_.GetAddressOf());
				deferred_->Draw(3, 0);
				deferred_->PSSetShaderResources(0, 1, &null_srv);
				deferred_->OMSetRenderTargets(0, nullptr, nullptr);
			}
			else if (use_fsr)
			{
				deferred_->OMSetRenderTargets(1, &destination, nullptr);
				deferred_->PSSetShader(rcas_pixel_.Get(), nullptr, 0);
				deferred_->PSSetShaderResources(0, 1, cached->view.GetAddressOf());
				deferred_->PSSetSamplers(0, 1, point_sampler_.GetAddressOf());
				deferred_->PSSetConstantBuffers(0, 1, parameters_.GetAddressOf());
				deferred_->Draw(3, 0);
				deferred_->PSSetShaderResources(0, 1, &null_srv);
				deferred_->OMSetRenderTargets(0, nullptr, nullptr);
			}
			else
			{
				deferred_->OMSetRenderTargets(1, &destination, nullptr);
				deferred_->PSSetShader(pixel_.Get(), nullptr, 0);
				deferred_->PSSetShaderResources(0, 1, cached->view.GetAddressOf());
				deferred_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
				deferred_->PSSetConstantBuffers(0, 1, parameters_.GetAddressOf());
				deferred_->Draw(3, 0);
			}
			if (FAILED(deferred_->FinishCommandList(FALSE, &commands)))
			{
				deferred_->ClearState();
				error = "texture blit recording failed";
				return false;
			}
			if (!native_conversion_command_list::mark(commands.Get()))
			{
				error = "texture blit command ownership marker failed";
				return false;
			}
			commands_[command_cursor_++ % commands_.size()] = {
			    source, destination, width, height, format, use_fsr, commands};
		}
		const auto queue = d3d11::acquire_gpu_queue_interop();
		if (!has_last_parameters_ ||
		    std::memcmp(&last_parameters_, &parameters, sizeof(parameters)) != 0)
		{
			graphics.context->UpdateSubresource(parameters_.Get(), 0, nullptr, &parameters, 0, 0);
			last_parameters_ = parameters;
			has_last_parameters_ = true;
		}
		if (fsr_upscale &&
		    (!has_last_rcas_parameters_ ||
		     std::memcmp(&last_rcas_parameters_, &rcas_parameters, sizeof(rcas_parameters)) != 0))
		{
			graphics.context->UpdateSubresource(rcas_parameters_.Get(), 0, nullptr, &rcas_parameters, 0, 0);
			last_rcas_parameters_ = rcas_parameters;
			has_last_rcas_parameters_ = true;
		}
		graphics.context->ExecuteCommandList(commands.Get(), TRUE);
		if (FAILED(graphics.device->GetDeviceRemovedReason()))
		{
			error = "texture blit device was removed";
			return false;
		}
		return true;
	}
}
