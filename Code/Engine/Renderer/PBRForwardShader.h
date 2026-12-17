#pragma once

// Forward PBR for pbr="true" meshes outside the GI pipeline: instanced like the GBuffer pass,
// lit by GeneralLightConstants (sun + point/spot lights) plus the environment map, tonemapped to the backbuffer.

// Shared by both shaders below; prepended when compiling
static const char* const s_pbrForwardCommonSource = R"(
#include "Engine/PBREnvironment.hlsli"

cbuffer CameraConstants : register(b1)
{
    float4x4 WorldToCameraTransform;
    float4x4 CameraToRenderTransform;
    float4x4 RenderToClipTransform;
    float3 CameraWorldPosition;
    float CameraPadding;
}

float4 ToDisplay(float3 color)
{
    return float4(pow(ToneMapACES(color), 1.0 / 2.2), 1.0);
}
)";

static const char* const s_pbrForwardShaderSource = R"(
#define MAX_LIGHTS 15

struct Light
{
    float4 Color;
    float3 WorldPosition;
    int LightType;
    float3 SpotForward;
    float Ambience;
    float InnerRadius;
    float OuterRadius;
    float InnerDotThreshold;
    float OuterDotThreshold;
};

cbuffer GeneralLightConstants : register(b4)
{
    float4 SunColor;
    float3 SunNormal;
    int NumLights;
    Light LightsArray[MAX_LIGHTS];
}

cbuffer DrawConstants : register(b21)
{
    uint InstanceOffset;
}

struct InstanceData
{
    float4x4 ModelToWorld;
    float4 Color;
};
StructuredBuffer<InstanceData> g_Instances : register(t243);

struct VSInput
{
    float3 Position : POSITION;
    float4 Color : COLOR;
    float2 TexCoord : TEXCOORD;
    float3 Tangent : TANGENT;
    float3 Bitangent : BITANGENT;
    float3 Normal : NORMAL;
    uint InstanceID : SV_InstanceID;
};

struct VSOutput
{
    float4 Position : SV_POSITION;
    float3 WorldPos : WORLDPOS;
    float3 WorldNormal : NORMAL;
    float3 WorldTangent : TANGENT;
    float3 WorldBitangent : BITANGENT;
    float2 TexCoord : TEXCOORD;
    float4 Color : COLOR;
};

VSOutput VertexMain(VSInput input)
{
    InstanceData inst = g_Instances[input.InstanceID + InstanceOffset];
    float4 worldPos = mul(inst.ModelToWorld, float4(input.Position, 1.0));

    VSOutput output;
    output.Position = mul(RenderToClipTransform, mul(CameraToRenderTransform, mul(WorldToCameraTransform, worldPos)));
    output.WorldPos = worldPos.xyz;
    output.WorldNormal = mul(inst.ModelToWorld, float4(input.Normal, 0.0)).xyz;
    output.WorldTangent = mul(inst.ModelToWorld, float4(input.Tangent, 0.0)).xyz;
    output.WorldBitangent = mul(inst.ModelToWorld, float4(input.Bitangent, 0.0)).xyz;
    output.TexCoord = input.TexCoord;
    output.Color = input.Color * inst.Color;
    return output;
}

float SmoothStep3(float t)
{
    return t * t * (3.0 - 2.0 * t);
}

float4 PixelMain(VSOutput input, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    float2 uv = input.TexCoord;

    float4 baseColor = g_textures[PbrBaseColorId].Sample(g_wrapSampler, uv);
    baseColor.rgb = SRGBToLinear(baseColor.rgb);
    baseColor *= PbrBaseColorFactor * input.Color;
    if (baseColor.a < PbrAlphaCutoff)
        discard;

    float3 T = normalize(input.WorldTangent);
    float3 B = normalize(input.WorldBitangent);
    float3 N = normalize(input.WorldNormal);
    float3 nTS = g_textures[PbrNormalId].Sample(g_wrapSampler, uv).xyz * 2.0 - 1.0;
    nTS.xy *= PbrNormalScale;
    N = normalize(mul(nTS, float3x3(T, B, N)));
    if (!isFrontFace)
        N = -N;

    float2 roughMetal = g_textures[PbrMetalRoughId].Sample(g_wrapSampler, uv).gb;
    float occlusion = lerp(1.0, g_textures[PbrOcclusionId].Sample(g_wrapSampler, uv).r, PbrOcclusionStrength);

    PBRSurface s;
    s.BaseColor = baseColor.rgb;
    s.Roughness = saturate(roughMetal.x * PbrRoughnessFactor);
    s.Metallic = saturate(roughMetal.y * PbrMetallicFactor);
    s.N = N;
    s.V = normalize(CameraWorldPosition - input.WorldPos);

    float3 color = EvaluatePBRLight(s, -normalize(SunNormal), SunColor.rgb * SunColor.a * PBR_PI);

    for (int i = 0; i < NumLights; i++)
    {
        Light light = LightsArray[i];
        float3 toLight = light.WorldPosition - input.WorldPos;
        float dist = length(toLight);
        float3 L = toLight / dist;
        float falloff = SmoothStep3(saturate((light.OuterRadius - dist) / max(light.OuterRadius - light.InnerRadius, 1e-4)));
        float penumbra = 1.0;
        if (length(light.SpotForward) > 0.01)
            penumbra = SmoothStep3(saturate((dot(light.SpotForward, -L) - light.OuterDotThreshold)
                                            / max(light.InnerDotThreshold - light.OuterDotThreshold, 1e-4)));
        color += EvaluatePBRLight(s, L, light.Color.rgb * light.Color.a * falloff * penumbra * PBR_PI);
    }

    color += EvaluateEnvironmentLighting(s, occlusion);

    float3 emissive = SRGBToLinear(g_textures[PbrEmissiveId].Sample(g_wrapSampler, uv).rgb) * PbrEmissiveFactor;
    return ToDisplay(color + emissive);
}
)";

// Environment background: a camera-centered cube whose world positions give the view direction
static const char* const s_pbrSkyShaderSource = R"(
struct VSInput
{
    float3 Position : POSITION;
    float4 Color : COLOR;
    float2 TexCoord : TEXCOORD;
};

struct VSOutput
{
    float4 Position : SV_POSITION;
    float3 WorldPos : WORLDPOS;
};

VSOutput VertexMain(VSInput input)
{
    VSOutput output;
    output.Position = mul(RenderToClipTransform, mul(CameraToRenderTransform, mul(WorldToCameraTransform, float4(input.Position, 1.0))));
    output.WorldPos = input.Position;
    return output;
}

float4 PixelMain(VSOutput input) : SV_Target0
{
    return ToDisplay(SampleEnvironment(normalize(input.WorldPos - CameraWorldPosition), 0.0));
}
)";
