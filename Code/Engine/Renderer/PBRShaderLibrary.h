#pragma once

// Served by ShaderIncludeHandler as #include "Engine/PBR.hlsli", so engine and game shaders share one BRDF.
static const char* const s_pbrShaderLibrarySource = R"(
#ifndef ENGINE_PBR_HLSLI
#define ENGINE_PBR_HLSLI

// GBuffer Material.a tags the shading model
#define GBUFFER_SHADING_LEGACY 1.0
#define GBUFFER_SHADING_PBR    0.0

bool IsPBRSurface(float4 gbufferMaterial)
{
    return gbufferMaterial.a < 0.5;
}

static const float PBR_PI = 3.14159265;

float3 SRGBToLinear(float3 c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

float D_GGX(float NdotH, float alpha)
{
    float a2 = alpha * alpha;
    float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
    return a2 / (PBR_PI * d * d);
}

float V_SmithGGXCorrelated(float NdotV, float NdotL, float alpha)
{
    float a2 = alpha * alpha;
    float gv = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
    float gl = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-5);
}

float3 F_Schlick(float3 F0, float VdotH)
{
    return F0 + (1.0 - F0) * pow(1.0 - VdotH, 5.0);
}

struct PBRSurface
{
    float3 BaseColor;   // linear
    float Metallic;
    float Roughness;    // perceptual, squared below
    float3 N;
    float3 V;           // surface to eye
};

// Radiance toward V from a light of color lightColor arriving along L, NdotL included.
// Diffuse is albedo / pi; the legacy Lambert path has no 1/pi, so scale lights by PBR_PI to match its brightness.
float3 EvaluatePBRLight(PBRSurface s, float3 L, float3 lightColor)
{
    float NdotL = saturate(dot(s.N, L));
    if (NdotL <= 0.0)
        return 0.0;

    float3 H = normalize(s.V + L);
    float NdotV = max(dot(s.N, s.V), 1e-4);
    float NdotH = saturate(dot(s.N, H));
    float VdotH = saturate(dot(s.V, H));
    float alpha = max(s.Roughness * s.Roughness, 0.002);

    float3 F0 = lerp(0.04, s.BaseColor, s.Metallic);
    float3 F = F_Schlick(F0, VdotH);
    float3 specular = D_GGX(NdotH, alpha) * V_SmithGGXCorrelated(NdotV, NdotL, alpha) * F;
    float3 diffuse = (1.0 - F) * (1.0 - s.Metallic) * s.BaseColor / PBR_PI;
    return (diffuse + specular) * lightColor * NdotL;
}

// Split-sum environment BRDF, analytic fit (Karis 2014). Multiply by a uniform ambient radiance.
float3 EnvBRDFApprox(float3 F0, float roughness, float NdotV)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    float4 r = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NdotV)) * r.x + r.y;
    float2 AB = float2(-1.04, 1.04) * a004 + r.zw;
    return F0 * AB.x + AB.y;
}

// Equirectangular environment lookup in engine space (X forward, Y left, Z up).
// Must match EnvironmentMap.cpp: u runs to the right of the panorama (toward -Y), v = 0 at +Z.
float2 EquirectUV(float3 dir)
{
    float u = 0.5 - atan2(dir.y, dir.x) / (2.0 * PBR_PI);
    float v = acos(clamp(dir.z, -1.0, 1.0)) / PBR_PI;
    return float2(u, v);
}

// Order-2 SH irradiance, coefficients pre-scaled by the cosine lobe and 1/pi (see EnvironmentMap.cpp)
float3 EvaluateIrradianceSH(float4 sh[9], float3 n)
{
    float3 e = sh[0].rgb * 0.282095
             + sh[1].rgb * 0.488603 * n.y
             + sh[2].rgb * 0.488603 * n.z
             + sh[3].rgb * 0.488603 * n.x
             + sh[4].rgb * 1.092548 * n.x * n.y
             + sh[5].rgb * 1.092548 * n.y * n.z
             + sh[6].rgb * 0.315392 * (3.0 * n.z * n.z - 1.0)
             + sh[7].rgb * 1.092548 * n.x * n.z
             + sh[8].rgb * 0.546274 * (n.x * n.x - n.y * n.y);
    return max(e, 0.0);
}

float3 ToneMapACES(float3 c)
{
    return saturate((c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14));
}

#endif
)";

// Served as #include "Engine/PBREnvironment.hlsli": PBRMaterialConstants at b13 (environment fields included),
// the bindless texture table at t0 and the wrap sampler at s3. Forward PBR uses it per draw;
// a deferred pass gets the environment fields from DX12Renderer::RenderingCompositePass.
static const char* const s_pbrEnvironmentLibrarySource = R"(
#ifndef ENGINE_PBR_ENVIRONMENT_HLSLI
#define ENGINE_PBR_ENVIRONMENT_HLSLI

#include "Engine/PBR.hlsli"

cbuffer PBRMaterialConstants : register(b13)
{
    int PbrBaseColorId;
    int PbrNormalId;
    int PbrMetalRoughId;
    int PbrOcclusionId;
    float4 PbrBaseColorFactor;
    float PbrMetallicFactor;
    float PbrRoughnessFactor;
    float PbrNormalScale;
    float PbrOcclusionStrength;
    float PbrAlphaCutoff;
    int PbrEmissiveId;
    int EnvRadianceId;
    float EnvMaxMip;
    float3 PbrEmissiveFactor;
    float EnvIntensity;
    float4 EnvIrradianceSH[9];
}

Texture2D g_textures[200] : register(t0);
SamplerState g_wrapSampler : register(s3);

bool HasEnvironment()
{
    return EnvRadianceId >= 0;
}

float3 SampleEnvironment(float3 dir, float mip)
{
    return g_textures[EnvRadianceId].SampleLevel(g_wrapSampler, EquirectUV(dir), mip).rgb * EnvIntensity;
}

// Diffuse SH irradiance plus split-sum specular. Without an environment map this is a flat grey ambient.
float3 EvaluateEnvironmentLighting(PBRSurface s, float occlusion)
{
    float3 F0 = lerp(0.04, s.BaseColor, s.Metallic);
    float3 diffuseColor = s.BaseColor * (1.0 - s.Metallic);
    float3 specularWeight = EnvBRDFApprox(F0, s.Roughness, saturate(dot(s.N, s.V)));
    if (!HasEnvironment())
        return 0.2 * (diffuseColor + specularWeight) * occlusion;

    float3 irradiance = EvaluateIrradianceSH(EnvIrradianceSH, s.N) * EnvIntensity;
    float3 prefiltered = SampleEnvironment(reflect(-s.V, s.N), s.Roughness * EnvMaxMip);
    return (diffuseColor * irradiance + prefiltered * specularWeight) * occlusion;
}

#endif
)";
