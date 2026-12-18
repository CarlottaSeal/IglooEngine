#pragma once

class Renderer;
class Texture;

// Image-based lighting from an equirectangular .hdr, prefiltered on the CPU at load:
// radiance mip m is GGX-filtered for roughness m / (mipCount - 1), diffuse is order-2 SH.
class EnvironmentMap
{
public:
	static EnvironmentMap* CreateFromHDRFile(Renderer* renderer, char const* hdrFilePath);

public:
	Texture* m_radiance = nullptr;  // owned by the renderer's texture list
	int m_mipCount = 0;
	float m_irradianceSH[9][4] = {};
	float m_intensity = 1.f;
};
