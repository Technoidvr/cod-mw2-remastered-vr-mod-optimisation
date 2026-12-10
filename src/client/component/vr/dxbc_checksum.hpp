#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3dcompiler.h>

namespace vr::dxbc_checksum
{
	namespace detail
	{
		constexpr std::uint32_t dxbc_magic = 0x43425844u; // 'DXBC'

		constexpr std::uint32_t k[64] = {
			0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
			0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
			0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
			0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
			0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
			0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
			0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
			0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
			0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
			0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
			0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
			0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
			0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
			0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
			0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
			0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
		};

		constexpr std::uint32_t s[64] = {
			7u, 12u, 17u, 22u, 7u, 12u, 17u, 22u, 7u, 12u, 17u, 22u, 7u, 12u, 17u, 22u,
			5u,  9u, 14u, 20u, 5u,  9u, 14u, 20u, 5u,  9u, 14u, 20u, 5u,  9u, 14u, 20u,
			4u, 11u, 16u, 23u, 4u, 11u, 16u, 23u, 4u, 11u, 16u, 23u, 4u, 11u, 16u, 23u,
			6u, 10u, 15u, 21u, 6u, 10u, 15u, 21u, 6u, 10u, 15u, 21u, 6u, 10u, 15u, 21u
		};

		[[nodiscard]] inline std::uint32_t rotl32(std::uint32_t value, std::uint32_t shift) noexcept
		{
			return (value << shift) | (value >> (32u - shift));
		}

		[[nodiscard]] inline std::uint32_t read_u32_le(const std::uint8_t* ptr) noexcept
		{
			std::uint32_t v = 0;
			std::memcpy(&v, ptr, sizeof(v));
			return v;
		}

		inline void write_u32_le(std::uint8_t* ptr, std::uint32_t v) noexcept
		{
			std::memcpy(ptr, &v, sizeof(v));
		}

		inline void md5_compress(std::uint32_t state[4], const std::uint8_t block[64]) noexcept
		{
			std::uint32_t m[16]{};
			std::memcpy(m, block, sizeof(m));

			std::uint32_t a = state[0];
			std::uint32_t b = state[1];
			std::uint32_t c = state[2];
			std::uint32_t d = state[3];

			for (std::uint32_t i = 0; i < 64; ++i)
			{
				std::uint32_t f = 0;
				std::uint32_t g = 0;
				if (i < 16u)
				{
					f = (b & c) | ((~b) & d);
					g = i;
				}
				else if (i < 32u)
				{
					f = (d & b) | ((~d) & c);
					g = (5u * i + 1u) % 16u;
				}
				else if (i < 48u)
				{
					f = b ^ c ^ d;
					g = (3u * i + 5u) % 16u;
				}
				else
				{
					f = c ^ (b | (~d));
					g = (7u * i) % 16u;
				}

				const std::uint32_t temp = d;
				d = c;
				c = b;
				b = b + rotl32(a + f + k[i] + m[g], s[i]);
				a = temp;
			}

			state[0] += a;
			state[1] += b;
			state[2] += c;
			state[3] += d;
		}
	} // namespace detail

	[[nodiscard]] inline bool compute(const void* data, std::size_t size, std::uint32_t out_hash[4]) noexcept
	{
		if (data == nullptr || out_hash == nullptr || size < 32u)
		{
			return false;
		}

		const auto* bytes = static_cast<const std::uint8_t*>(data);
		if (detail::read_u32_le(bytes) != detail::dxbc_magic)
		{
			return false;
		}

		const std::uint8_t* payload = bytes + 20u;
		const std::size_t num_bytes = size - 20u;

		std::uint32_t state[4] = {
			0x67452301u,
			0xefcdab89u,
			0x98badcfeu,
			0x10325476u
		};

		std::size_t offset = 0;
		while (offset + 64u <= num_bytes)
		{
			detail::md5_compress(state, payload + offset);
			offset += 64u;
		}

		const std::size_t rem = num_bytes - offset;
		const std::uint32_t bit_len = static_cast<std::uint32_t>(num_bytes * 8u);
		const std::uint32_t tail_word = static_cast<std::uint32_t>((num_bytes << 1u) | 1u);

		std::uint8_t block[64]{};
		if (rem < 56u)
		{
			detail::write_u32_le(block, bit_len);
			if (rem > 0)
			{
				std::memcpy(block + 4u, payload + offset, rem);
			}
			block[4u + rem] = 0x80u;
			detail::write_u32_le(block + 60u, tail_word);
			detail::md5_compress(state, block);
		}
		else
		{
			if (rem > 0)
			{
				std::memcpy(block, payload + offset, rem);
			}
			block[rem] = 0x80u;
			detail::md5_compress(state, block);
			std::memset(block, 0, sizeof(block));
			detail::write_u32_le(block, bit_len);
			detail::write_u32_le(block + 60u, tail_word);
			detail::md5_compress(state, block);
		}

		std::memcpy(out_hash, state, sizeof(state));
		return true;
	}

	inline bool ensure_valid(void* data, std::size_t size) noexcept
	{
		std::uint32_t expected[4]{};
		if (!compute(data, size, expected))
		{
			return false;
		}

		auto* bytes = static_cast<std::uint8_t*>(data);
		if (std::memcmp(bytes + 4u, expected, sizeof(expected)) == 0)
		{
			return false;
		}

		std::memcpy(bytes + 4u, expected, sizeof(expected));
		return true;
	}

	[[nodiscard]] inline HRESULT compile_signed(
		LPCVOID pSrcData,
		SIZE_T SrcDataSize,
		LPCSTR pSourceName,
		const D3D_SHADER_MACRO* pDefines,
		ID3DInclude* pInclude,
		LPCSTR pEntrypoint,
		LPCSTR pTarget,
		UINT Flags1,
		UINT Flags2,
		ID3DBlob** ppCode,
		ID3DBlob** ppErrorMsgs) noexcept
	{
		const HRESULT hr = D3DCompile(
			pSrcData,
			SrcDataSize,
			pSourceName,
			pDefines,
			pInclude,
			pEntrypoint,
			pTarget,
			Flags1,
			Flags2,
			ppCode,
			ppErrorMsgs);

		if (SUCCEEDED(hr) && ppCode != nullptr && *ppCode != nullptr)
		{
			ensure_valid((*ppCode)->GetBufferPointer(), (*ppCode)->GetBufferSize());
		}

		return hr;
	}
} // namespace vr::dxbc_checksum
