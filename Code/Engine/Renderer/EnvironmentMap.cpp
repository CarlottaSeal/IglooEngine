#include "Engine/Renderer/EnvironmentMap.hpp"
#include "Engine/Renderer/Renderer.hpp"
#include "Engine/Core/EngineCommon.hpp"
#include "Engine/Core/ErrorWarningAssert.hpp"
#include "ThirdParty/stb/stb_image.h"

#include <algorithm>
#include <cmath>
#include <thread>
#include <vector>

#ifdef ENGINE_DX12_RENDERER
#include "Engine/Renderer/DX12Renderer.hpp"
#endif

namespace
{
	constexpr float PI = 3.14159265358979f;
	constexpr int BASE_WIDTH = 1024;
	constexpr int MAX_MIPS = 8;           // 1024x512 down to 8x4
	constexpr int PREFILTER_SAMPLES = 128;

	struct Color3
	{
		float r = 0.f, g = 0.f, b = 0.f;
		Color3 operator+(Color3 const& o) const { return { r + o.r, g + o.g, b + o.b }; }
		Color3 operator*(float s) const { return { r * s, g * s, b * s }; }
	};

	struct Dir3
	{
		float x, y, z;
		Dir3 operator+(Dir3 const& o) const { return { x + o.x, y + o.y, z + o.z }; }
		Dir3 operator-(Dir3 const& o) const { return { x - o.x, y - o.y, z - o.z }; }
		Dir3 operator*(float s) const { return { x * s, y * s, z * s }; }
	};

	float Dot(Dir3 const& a, Dir3 const& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	Dir3 Cross(Dir3 const& a, Dir3 const& b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	Dir3 Normalize(Dir3 const& d) { return d * (1.f / sqrtf(Dot(d, d))); }

	struct HDRImage
	{
		int w = 0, h = 0;
		std::vector<Color3> px;
		Color3 const& At(int x, int y) const { return px[y * w + x]; }
	};

	// Engine space (X forward, Y left, Z up); keep in sync with EquirectUV in PBR.hlsli
	Dir3 DirFromUV(float u, float v)
	{
		float phi = (0.5f - u) * 2.f * PI;
		float theta = v * PI;
		return { sinf(theta) * cosf(phi), sinf(theta) * sinf(phi), cosf(theta) };
	}

	void UVFromDir(Dir3 const& d, float& u, float& v)
	{
		u = 0.5f - atan2f(d.y, d.x) / (2.f * PI);
		v = acosf(std::clamp(d.z, -1.f, 1.f)) / PI;
	}

	HDRImage Downsample(HDRImage const& src)
	{
		HDRImage dst;
		dst.w = (std::max)(src.w / 2, 1);
		dst.h = (std::max)(src.h / 2, 1);
		dst.px.resize(dst.w * dst.h);
		for (int y = 0; y < dst.h; ++y)
		{
			for (int x = 0; x < dst.w; ++x)
			{
				int x0 = (std::min)(x * 2, src.w - 1), x1 = (std::min)(x * 2 + 1, src.w - 1);
				int y0 = (std::min)(y * 2, src.h - 1), y1 = (std::min)(y * 2 + 1, src.h - 1);
				dst.px[y * dst.w + x] = (src.At(x0, y0) + src.At(x1, y0) + src.At(x0, y1) + src.At(x1, y1)) * 0.25f;
			}
		}
		return dst;
	}

	Color3 SampleBilinear(HDRImage const& img, float u, float v)
	{
		float fx = u * img.w - 0.5f;
		float fy = std::clamp(v * img.h - 0.5f, 0.f, (float)(img.h - 1));
		int x0 = (int)floorf(fx);
		int y0 = (int)fy;
		float tx = fx - (float)x0;
		float ty = fy - (float)y0;
		int y1 = (std::min)(y0 + 1, img.h - 1);
		auto wrapX = [&](int x) { return ((x % img.w) + img.w) % img.w; };
		int xa = wrapX(x0), xb = wrapX(x0 + 1);
		Color3 top = img.At(xa, y0) * (1.f - tx) + img.At(xb, y0) * tx;
		Color3 bottom = img.At(xa, y1) * (1.f - tx) + img.At(xb, y1) * tx;
		return top * (1.f - ty) + bottom * ty;
	}

	Color3 SampleLod(std::vector<HDRImage> const& pyramid, Dir3 const& dir, float lod)
	{
		float u, v;
		UVFromDir(dir, u, v);
		lod = std::clamp(lod, 0.f, (float)(pyramid.size() - 1));
		int l0 = (int)lod;
		int l1 = (std::min)(l0 + 1, (int)pyramid.size() - 1);
		float t = lod - (float)l0;
		return SampleBilinear(pyramid[l0], u, v) * (1.f - t) + SampleBilinear(pyramid[l1], u, v) * t;
	}

	float RadicalInverse(unsigned bits)
	{
		bits = (bits << 16u) | (bits >> 16u);
		bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
		bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
		bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
		bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
		return (float)bits * 2.3283064365386963e-10f;
	}

	// Split-sum prefilter with V = N, sampling a lower source mip for wide lobes (filtered importance sampling)
	HDRImage PrefilterGGX(std::vector<HDRImage> const& pyramid, int outW, int outH, float roughness)
	{
		HDRImage out;
		out.w = outW;
		out.h = outH;
		out.px.resize(outW * outH);

		float alpha = roughness * roughness;
		float a2 = alpha * alpha;
		float texelSolidAngle = 4.f * PI / (float)(pyramid[0].w * pyramid[0].h);

		auto filterRows = [&](int rowBegin, int rowEnd)
		{
			for (int y = rowBegin; y < rowEnd; ++y)
			{
				for (int x = 0; x < outW; ++x)
				{
					Dir3 n = DirFromUV(((float)x + 0.5f) / (float)outW, ((float)y + 0.5f) / (float)outH);
					Dir3 up = fabsf(n.z) < 0.999f ? Dir3{ 0.f, 0.f, 1.f } : Dir3{ 1.f, 0.f, 0.f };
					Dir3 t = Normalize(Cross(up, n));
					Dir3 b = Cross(n, t);

					Color3 sum;
					float weight = 0.f;
					for (int i = 0; i < PREFILTER_SAMPLES; ++i)
					{
						float e1 = ((float)i + 0.5f) / (float)PREFILTER_SAMPLES;
						float e2 = RadicalInverse((unsigned)i);
						float phi = 2.f * PI * e1;
						float cosTheta = sqrtf((1.f - e2) / (1.f + (a2 - 1.f) * e2));
						float sinTheta = sqrtf(1.f - cosTheta * cosTheta);
						Dir3 h = t * (sinTheta * cosf(phi)) + b * (sinTheta * sinf(phi)) + n * cosTheta;
						Dir3 l = h * (2.f * Dot(n, h)) - n;
						float nDotL = Dot(n, l);
						if (nDotL <= 0.f)
							continue;

						float d = (cosTheta * cosTheta * (a2 - 1.f) + 1.f);
						float pdf = a2 / (PI * d * d) * 0.25f;  // D * NdotH / (4 VdotH), V = N
						float sampleSolidAngle = 1.f / ((float)PREFILTER_SAMPLES * pdf + 1e-6f);
						float lod = 0.5f * log2f(sampleSolidAngle / texelSolidAngle) + 1.f;
						sum = sum + SampleLod(pyramid, l, lod) * nDotL;
						weight += nDotL;
					}
					out.px[y * outW + x] = weight > 0.f ? sum * (1.f / weight) : Color3{};
				}
			}
		};

		int threadCount = std::clamp((int)std::thread::hardware_concurrency(), 1, outH);
		std::vector<std::thread> threads;
		for (int i = 0; i < threadCount; ++i)
		{
			threads.emplace_back(filterRows, outH * i / threadCount, outH * (i + 1) / threadCount);
		}
		for (std::thread& thread : threads)
		{
			thread.join();
		}
		return out;
	}

	// Projects radiance onto order-2 SH, then folds in the clamped-cosine convolution and 1/pi
	// so the shader gets diffuse radiance for albedo 1 directly.
	void ComputeIrradianceSH(HDRImage const& img, float sh[9][4])
	{
		double acc[9][3] = {};
		for (int y = 0; y < img.h; ++y)
		{
			float v = ((float)y + 0.5f) / (float)img.h;
			float solidAngle = (2.f * PI / (float)img.w) * (PI / (float)img.h) * sinf(v * PI);
			for (int x = 0; x < img.w; ++x)
			{
				Dir3 d = DirFromUV(((float)x + 0.5f) / (float)img.w, v);
				float basis[9] =
				{
					0.282095f,
					0.488603f * d.y, 0.488603f * d.z, 0.488603f * d.x,
					1.092548f * d.x * d.y, 1.092548f * d.y * d.z, 0.315392f * (3.f * d.z * d.z - 1.f),
					1.092548f * d.x * d.z, 0.546274f * (d.x * d.x - d.y * d.y)
				};
				Color3 const& c = img.At(x, y);
				for (int k = 0; k < 9; ++k)
				{
					acc[k][0] += c.r * basis[k] * solidAngle;
					acc[k][1] += c.g * basis[k] * solidAngle;
					acc[k][2] += c.b * basis[k] * solidAngle;
				}
			}
		}

		// A_l / pi for bands 0, 1, 2
		float const bandScale[9] = { 1.f, 2.f / 3.f, 2.f / 3.f, 2.f / 3.f, 0.25f, 0.25f, 0.25f, 0.25f, 0.25f };
		for (int k = 0; k < 9; ++k)
		{
			for (int c = 0; c < 3; ++c)
				sh[k][c] = (float)acc[k][c] * bandScale[k];
			sh[k][3] = 0.f;
		}
	}
}

EnvironmentMap* EnvironmentMap::CreateFromHDRFile(Renderer* renderer, char const* hdrFilePath)
{
	int width = 0, height = 0, channels = 0;
	float* pixels = stbi_loadf(hdrFilePath, &width, &height, &channels, 3);
	if (!pixels)
	{
		DebuggerPrintf("[EnvironmentMap] Cannot load %s\n", hdrFilePath);
		return nullptr;
	}

	HDRImage source;
	source.w = width;
	source.h = height;
	source.px.resize(width * height);
	for (int i = 0; i < width * height; ++i)
	{
		source.px[i] = { pixels[i * 3], pixels[i * 3 + 1], pixels[i * 3 + 2] };
	}
	stbi_image_free(pixels);

	while (source.w > BASE_WIDTH && source.w % 2 == 0 && source.h % 2 == 0)
	{
		source = Downsample(source);
	}

	std::vector<HDRImage> pyramid;
	pyramid.push_back(source);
	while ((int)pyramid.size() < MAX_MIPS && pyramid.back().w > 1 && pyramid.back().h > 1)
	{
		pyramid.push_back(Downsample(pyramid.back()));
	}

	EnvironmentMap* env = new EnvironmentMap();
	env->m_mipCount = (int)pyramid.size();
	ComputeIrradianceSH(pyramid[0], env->m_irradianceSH);

	std::vector<std::vector<float>> mips(env->m_mipCount);
	for (int m = 0; m < env->m_mipCount; ++m)
	{
		HDRImage const& level = pyramid[m];
		HDRImage filtered = (m == 0) ? level
			: PrefilterGGX(pyramid, level.w, level.h, (float)m / (float)(env->m_mipCount - 1));
		mips[m].resize(filtered.px.size() * 4);
		for (size_t i = 0; i < filtered.px.size(); ++i)
		{
			mips[m][i * 4 + 0] = filtered.px[i].r;
			mips[m][i * 4 + 1] = filtered.px[i].g;
			mips[m][i * 4 + 2] = filtered.px[i].b;
			mips[m][i * 4 + 3] = 1.f;
		}
	}

#ifdef ENGINE_DX12_RENDERER
	env->m_radiance = renderer->GetSubRenderer()->CreateHDRTexture(mips, pyramid[0].w, pyramid[0].h, hdrFilePath);
#else
	UNUSED(renderer);
	ERROR_AND_DIE("EnvironmentMap needs the DX12 renderer")
#endif
	return env;
}
