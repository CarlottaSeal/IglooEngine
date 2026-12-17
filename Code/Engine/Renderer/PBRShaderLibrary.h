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

#endif
)";
