#pragma once

#ifdef ENGINE_DX12_RENDERER
// Appended to m_gBufferShaderSource: reuses GBufferVS and the GBuffer output layout,
// writes linear base color and tags Material.a as PBR.
const char* m_pbrGBufferPSSource = R"(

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
    float3 PbrPadding;
}

SamplerState g_wrapSampler : register(s3);

PSOutput PBRGBufferPS(VSOutput input, bool isFrontFace : SV_IsFrontFace)
{
    PSOutput output;
    float2 uv = input.TexCoord;

    float4 baseColor = g_textures[PbrBaseColorId].Sample(g_wrapSampler, uv);
    baseColor.rgb = SRGBToLinear(baseColor.rgb);
    baseColor *= PbrBaseColorFactor * input.Color;
    if (baseColor.a < PbrAlphaCutoff)
        discard;
    output.Albedo = baseColor;

    float3 T = normalize(input.WorldTangent);
    float3 B = normalize(input.WorldBitangent);
    float3 N = normalize(input.WorldNormal);
    float3 nTS = g_textures[PbrNormalId].Sample(g_wrapSampler, uv).xyz * 2.0 - 1.0;
    nTS.xy *= PbrNormalScale;
    float3 worldNormal = normalize(mul(nTS, float3x3(T, B, N)));
    if (!isFrontFace)
        worldNormal = -worldNormal;
    output.Normal = float4(worldNormal * 0.5 + 0.5, 1.0);

    float2 roughMetal = g_textures[PbrMetalRoughId].Sample(g_wrapSampler, uv).gb;
    float occlusion = g_textures[PbrOcclusionId].Sample(g_wrapSampler, uv).r;
    output.Material.r = saturate(roughMetal.x * PbrRoughnessFactor);
    output.Material.g = saturate(roughMetal.y * PbrMetallicFactor);
    output.Material.b = lerp(1.0, occlusion, PbrOcclusionStrength);
    output.Material.a = GBUFFER_SHADING_PBR;

    output.WorldPos = float4(input.WorldPos, 1.0);
    return output;
}
)";
#endif
