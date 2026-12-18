#pragma once

#include "Engine/Core/EngineCommon.hpp"

#ifdef ENGINE_VULKAN_RENDERER
#include <vulkan/vulkan.h>
#include <vector>
#include "Engine/Renderer/VulkanRenderer.h"
#include "Engine/Renderer/VulkanMemoryPool.hpp"

struct VulkanBLAS
{
    VkAccelerationStructureKHR  handle      = VK_NULL_HANDLE;
    VkBuffer                    asBuffer    = VK_NULL_HANDLE;
    VkDeviceMemory              asMemory    = VK_NULL_HANDLE;
    VkBuffer                    vertexBuf   = VK_NULL_HANDLE;
    VkDeviceMemory              vertexMem   = VK_NULL_HANDLE;
    VkBuffer                    indexBuf    = VK_NULL_HANDLE;
    VkDeviceMemory              indexMem    = VK_NULL_HANDLE;
    VkDeviceAddress             address     = 0;
};

struct VulkanTLAS
{
    VkAccelerationStructureKHR  handle      = VK_NULL_HANDLE;
    VkBuffer                    buffer      = VK_NULL_HANDLE;
    VkDeviceMemory              memory      = VK_NULL_HANDLE;
    VkBuffer                    instBuffer  = VK_NULL_HANDLE;
    VkDeviceMemory              instMemory  = VK_NULL_HANDLE;
    VkDeviceAddress             address     = 0;
    uint32_t                    instanceCount = 0;
};

struct VulkanSBT  // Shader Binding Table
{
    VkBuffer        buffer = VK_NULL_HANDLE;
    VkDeviceMemory  memory = VK_NULL_HANDLE;

    VkStridedDeviceAddressRegionKHR raygenRegion{};
    VkStridedDeviceAddressRegionKHR missRegion{};
    VkStridedDeviceAddressRegionKHR hitRegion{};
    VkStridedDeviceAddressRegionKHR callableRegion{};
};

class VulkanRTPath
{
public:
    void Init(VulkanRenderer* renderer);
    void Shutdown();

    void OnSwapchainResized();

    VulkanBLAS BuildBLAS(const float* vertexPositions, uint32_t vertexCount,
                         const uint32_t* indices,        uint32_t indexCount);
    VulkanTLAS BuildTLAS(const std::vector<VkAccelerationStructureInstanceKHR>& instances);

    void DestroyBLAS(VulkanBLAS& blas);
    void DestroyTLAS(VulkanTLAS& tlas);

    void CreateRTPipeline(const char* rgenSpvPath,
                          const char* rchitSpvPath,
                          const char* rmissSpvPath,
                          const char* rshadowMissSpvPath);
    void CreateSBT();

    void UpdateDescriptors(const VulkanTLAS& tlas, const VulkanBLAS& geomBLAS);

    // matColorsRGB: 3 floats per material. triMatIds: one uint per triangle.
    void SetMaterialBuffers(const float*    matColorsRGB, uint32_t numMaterials,
                            const uint32_t* triMatIds,    uint32_t numTriangles);

    // uvCoords: 2 floats per UV vertex. uvIndices: 3 uints per triangle.
    void SetUVs(const float*    uvCoords,   uint32_t numUVs,
                const uint32_t* uvIndices,  uint32_t numTriangles);

    // Loads TGAs from disk into a bindless texture array (binding 7).
    // matDiffuseSlot[mat] / matNormalSlot[mat] = -1 means "no texture".
    // Up to kMaxRTTextures unique textures supported.
    void SetTextures(const std::vector<std::string>& texturePaths,
                     const int32_t* matDiffuseSlot,
                     const int32_t* matNormalSlot,
                     uint32_t numMaterials);

    static constexpr uint32_t kMaxRTTextures = 64;

    void UpdateCameraVectors(const float eye[3],
                             const float forward[3],
                             const float right[3],
                             const float up[3],
                             float fovTan,
                             float aspect,
                             uint32_t frameId,
                             uint32_t numLights);

    // 8 floats per light: vec4(pos.xyz, intensity), vec4(color.rgb, _pad).
    void SetLights(const float* lightData, uint32_t numLights);
    void SetGIMode(uint32_t mode) { m_giMode = mode; }
    // Ground-truth shading for bias measurement: 0 off, 1 all lights + sky term, 2 also one-bounce GI,
    // 3 normal shading without the firefly clamp.
    void SetReferenceMode(uint32_t mode) { m_refMode = mode; }

    void RecreateOutput(uint32_t width, uint32_t height);

    void TraceRays(VkCommandBuffer cmd, uint32_t width, uint32_t height);

    // finalLayout = COLOR_ATTACHMENT_OPTIMAL when an overlay pass loads after.
    void BlitToSwapImage(VkCommandBuffer cmd, uint32_t swapW, uint32_t swapH,
                         VkImageLayout finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    // CPU denoise round trip. EndDenoiseFrame (after TraceRays) copies the
    // noisy light and albedo into a host-visible slot; that slot comes back
    // from BeginDenoiseFrame two frames later, after the renderer has waited
    // on its fence. If the caller filled `upload` with RGBA8, pass
    // uploadWritten=true and it replaces outImage before the blit.
    struct DenoiseFrame
    {
        const uint16_t* light  = nullptr;  // RGBA16F, demodulated; null until the slot has data
        const uint8_t*  albedo = nullptr;  // RGBA8, a=0 for sky
        uint8_t*        upload = nullptr;  // RGBA8, width*height*4
        uint32_t        width  = 0;
        uint32_t        height = 0;
    };
    DenoiseFrame BeginDenoiseFrame();
    void         EndDenoiseFrame(VkCommandBuffer cmd, bool uploadWritten);

    // GPU KPCN: the network from ml/export_kpcn.py as compute passes that read
    // historyImage/albedoImage, then a temporal pass that reprojects last
    // frame's result and writes the tonemapped image to outImage.
    // Weights file = export_kpcn.py's .weights (flat float32, shader layout).
    // convMidCMSpv: the mid layers on the tensor cores (VK_KHR_cooperative_matrix).
    void  CreateNeuralDenoiser(const char* weightsPath, const char* convInSpv, const char* convMidSpv,
                               const char* convMidCMSpv, const char* applySpv, const char* temporalSpv);
    void  SetNeuralDenoiseCoopMat(bool on) { m_nnUseCoopMat = on; }
    bool  GetNeuralDenoiseCoopMat() const  { return m_nnUseCoopMat; }
    bool  HasNeuralDenoiser() const { return m_nnApply != VK_NULL_HANDLE; }
    void  RunNeuralDenoise(VkCommandBuffer cmd);   // after TraceRays, before BlitToSwapImage
    float GetNeuralDenoiseMs() const { return m_nnGpuMs; }
    float GetTraceMs() const { return m_traceMs; }
    float GetTraceMsLast() const { return m_traceMsLast; }
    float GetNeuralDenoiseMsLast() const { return m_nnGpuMsLast; }
    // conv_in, mid1, mid2, mid3, apply, temporal; smoothed like the total.
    // Which model of a multi-model weights file to run; out-of-range picks the last.
    void SetNeuralDenoiseModel(uint32_t k) { m_nnModel = m_nnModelCount ? (k < m_nnModelCount ? k : m_nnModelCount - 1) : 0; }
    const float* GetNeuralDenoisePassMs() const { return m_nnPassMs; }
    const float* GetNeuralDenoisePassMsLast() const { return m_nnPassMsLast; }
    uint32_t     GetNeuralDenoiseSamples() const { return m_nnSamples; }

    VkImage     GetOutputImage() const { return m_outputImage; }
    VkImageView GetOutputImageView() const { return m_outputImageView; }
    VkImage     GetDepthImage()     const { return m_depthImage; }
    VkImageView GetDepthImageView() const { return m_depthImageView; }

private:
    VulkanRenderer* m_renderer = nullptr;
    VkDevice        m_device   = VK_NULL_HANDLE;

    VkImage        m_outputImage     = VK_NULL_HANDLE;
    VkImageView    m_outputImageView = VK_NULL_HANDLE;
    VkDeviceMemory m_outputImageMem  = VK_NULL_HANDLE;
    uint32_t       m_outputWidth     = 0;
    uint32_t       m_outputHeight    = 0;

    // Noisy albedo-demodulated light (RGBA16F, GENERAL). Raygen writes it
    // every frame; alpha=0 marks sky. Denoiser input.
    VkImage        m_historyImage    = VK_NULL_HANDLE;
    VkImageView    m_historyImageView= VK_NULL_HANDLE;
    VkDeviceMemory m_historyImageMem = VK_NULL_HANDLE;

    // Albedo G-buffer (rgba8 storage). Closesthit writes baseColor; raygen
    // multiplies it back onto the demodulated light.
    VkImage        m_albedoImage     = VK_NULL_HANDLE;
    VkImageView    m_albedoImageView = VK_NULL_HANDLE;
    VkDeviceMemory m_albedoImageMem  = VK_NULL_HANDLE;

    // Material-ID G-buffer (R32UI). closesthit stamps the hit triangle's
    // material id; raygen compares prev-frame matId at the reprojected
    // pixel against current matId to reject cross-material history.
    VkImage        m_matIdImage      = VK_NULL_HANDLE;
    VkImageView    m_matIdImageView  = VK_NULL_HANDLE;
    VkDeviceMemory m_matIdImageMem   = VK_NULL_HANDLE;

    // RT depth output (D32_SFLOAT, storage + depth-stencil-attachment).
    // raygen writes clip-space depth so a downstream forward pass can
    // depth-test debug primitives against the RT scene.
    VkImage        m_depthImage      = VK_NULL_HANDLE;
    VkImageView    m_depthImageView  = VK_NULL_HANDLE;
    VkDeviceMemory m_depthImageMem   = VK_NULL_HANDLE;

    VkPipelineLayout      m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline            m_rtPipeline     = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_setLayout      = VK_NULL_HANDLE;
    VkDescriptorPool      m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet       m_descriptorSet  = VK_NULL_HANDLE;

    VulkanSBT m_sbt;

    VkBuffer       m_cameraUBO       = VK_NULL_HANDLE;
    VkDeviceMemory m_cameraUBOMem    = VK_NULL_HANDLE;
    void*          m_cameraUBOMapped = nullptr;

    VkBuffer       m_matColorsBuf    = VK_NULL_HANDLE;
    VkDeviceMemory m_matColorsMem    = VK_NULL_HANDLE;
    VkBuffer       m_triMatIdsBuf    = VK_NULL_HANDLE;
    VkDeviceMemory m_triMatIdsMem    = VK_NULL_HANDLE;

    VkBuffer       m_uvCoordsBuf     = VK_NULL_HANDLE;
    VkDeviceMemory m_uvCoordsMem     = VK_NULL_HANDLE;
    VkBuffer       m_uvIdxBuf        = VK_NULL_HANDLE;
    VkDeviceMemory m_uvIdxMem        = VK_NULL_HANDLE;
    VkBuffer       m_matTexSlotBuf   = VK_NULL_HANDLE;
    VkDeviceMemory m_matTexSlotMem   = VK_NULL_HANDLE;
    VkBuffer       m_matNormalSlotBuf = VK_NULL_HANDLE;
    VkDeviceMemory m_matNormalSlotMem = VK_NULL_HANDLE;

    VkBuffer       m_lightsBuf       = VK_NULL_HANDLE;
    VkDeviceMemory m_lightsMem       = VK_NULL_HANDLE;

    // ReSTIR reservoir SSBOs: 16 bytes per pixel. Two buffers ping-pong for
    // spatial reuse (so neighbor reads see last frame's data, not partially-
    // written current frame). Shader picks read/write half via frameId & 1.
    VkBuffer       m_reservoirBuf    = VK_NULL_HANDLE;
    VkDeviceMemory m_reservoirMem    = VK_NULL_HANDLE;
    VkBuffer       m_reservoirBuf2   = VK_NULL_HANDLE;
    VkDeviceMemory m_reservoirMem2   = VK_NULL_HANDLE;

    // ReSTIR GI reservoirs, same 48 B/pixel ping-pong as DI.
    VkBuffer       m_giReservoirBuf  = VK_NULL_HANDLE;
    VkDeviceMemory m_giReservoirMem  = VK_NULL_HANDLE;
    VkBuffer       m_giReservoirBuf2 = VK_NULL_HANDLE;
    VkDeviceMemory m_giReservoirMem2 = VK_NULL_HANDLE;

    struct LoadedTexture {
        VkImage        image = VK_NULL_HANDLE;
        VkDeviceMemory mem   = VK_NULL_HANDLE;
        VkImageView    view  = VK_NULL_HANDLE;
    };
    std::vector<LoadedTexture> m_textures;
    VkSampler                  m_textureSampler = VK_NULL_HANDLE;

    VkAccelerationStructureKHR m_lastBoundTLAS = VK_NULL_HANDLE;

    // Prev-frame camera cache for raygen reprojection.
    bool  m_havePrevCam     = false;
    float m_prevEye[3]      = {0};
    float m_prevForward[3]  = {0};
    float m_prevRight[3]    = {0};
    float m_prevUp[3]       = {0};
    float m_prevFovTan      = 0.f;
    float m_prevAspect      = 0.f;

    VkCommandPool m_oneShotPool = VK_NULL_HANDLE;

    static constexpr uint32_t kDenoiseSlots = 2;  // matches MAX_FRAMES_IN_FLIGHT
    // Sub-allocated from g_vulkanMemoryPool: readback as GPU_TO_CPU (cached),
    // upload as CPU_TO_GPU. Both stay mapped for the pool's lifetime.
    struct DenoiseSlot
    {
        VkBuffer         readback = VK_NULL_HANDLE;
        VulkanAllocation readbackAlloc;
        VkBuffer         upload   = VK_NULL_HANDLE;
        VulkanAllocation uploadAlloc;
        bool             hasData  = false;
    };
    bool         m_denoiseReadbackCoherent = true;
    VkDeviceSize m_nonCoherentAtom = 1;
    DenoiseSlot m_denoise[kDenoiseSlots];
    uint32_t    m_denoiseFrame = 0;

    void           CreateOutputImage(uint32_t width, uint32_t height);
    void           DestroyOutputImage();
    void           CreateDenoiseBuffers();
    void           DestroyDenoiseBuffers();

    // GPU KPCN. Activations are fp16, 32 channels per pixel (4 x uvec4),
    // ping-ponged between two GPU_ONLY pool buffers; m_nnSet[i] reads
    // m_nnAct[i] and writes m_nnAct[1-i].
    VkDescriptorSetLayout m_nnSetLayout      = VK_NULL_HANDLE;
    VkPipelineLayout      m_nnPipelineLayout = VK_NULL_HANDLE;
    VkPipeline            m_nnConvIn         = VK_NULL_HANDLE;
    VkPipeline            m_nnConvMid        = VK_NULL_HANDLE;
    VkPipeline            m_nnConvMidCM      = VK_NULL_HANDLE;
    bool                  m_nnUseCoopMat     = true;
    int                   m_nnMid16Off       = 0;  // fp16 mid weights, in halves into m_nnWeights
    uint32_t              m_nnModelCount     = 0;  // models in the weights file
    uint32_t              m_nnModel          = 0;
    VkPipeline            m_nnApply          = VK_NULL_HANDLE;
    VkPipeline            m_nnTemporal       = VK_NULL_HANDLE;
    VkBuffer              m_nnHistory        = VK_NULL_HANDLE;  // 2 x (rgb, eye distance, history length) halves per pixel
    VulkanAllocation      m_nnHistoryAlloc;
    uint32_t              m_nnHistRead       = 0;
    uint32_t              m_nnLastFrameId    = 0;  // history is dropped if a frame was skipped
    bool                  m_nnHistValid      = false;
    uint32_t              m_frameId          = 0;  // from UpdateCameraVectors
    uint32_t              m_giMode           = 0;  // camera UBO misc.z
    uint32_t              m_refMode          = 0;  // camera UBO misc.w
    VkDescriptorPool      m_nnDescPool       = VK_NULL_HANDLE;
    VkDescriptorSet       m_nnSet[2]         = {};
    VkBuffer              m_nnAct[2]         = {};
    VulkanAllocation      m_nnActAlloc[2];
    VkBuffer              m_nnWeights        = VK_NULL_HANDLE;
    VulkanAllocation      m_nnWeightsAlloc;
    static constexpr uint32_t kNNPasses     = 6;
    static constexpr uint32_t kNNTimestamps = kNNPasses + 1;    // before/between/after the passes
    VkQueryPool           m_nnQueries        = VK_NULL_HANDLE;  // kNNTimestamps per frame slot
    uint32_t              m_nnFrame          = 0;
    float                 m_nnGpuMs          = 0.f;
    float                 m_nnPassMs[kNNPasses] = {};
    float                 m_nnPassMsLast[kNNPasses] = {};
    uint32_t              m_nnSamples        = 0;   // readbacks that were ready
    float                 m_timestampPeriodNs = 1.f;
    VkQueryPool           m_rtQueries        = VK_NULL_HANDLE;  // start/end of TraceRays per frame slot
    uint32_t              m_rtFrame          = 0;
    float                 m_traceMs          = 0.f;
    float                 m_traceMsLast      = 0.f;  // unsmoothed, for benchmarking
    float                 m_nnGpuMsLast      = 0.f;

    void           CreateNeuralDenoiseBuffers();
    void           DestroyNeuralDenoiseBuffers();
    void           DestroyNeuralDenoiser();
    uint32_t       FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props);
    VkDeviceAddress GetBufferDeviceAddress(VkBuffer buffer);
    void           CreateAndAllocateBuffer(VkDeviceSize size,
                                           VkBufferUsageFlags usage,
                                           VkMemoryPropertyFlags memProps,
                                           VkBuffer& outBuffer, VkDeviceMemory& outMemory);
    VkDeviceAddress GetASDeviceAddress(VkAccelerationStructureKHR as);
    void           CreateDeviceLocalBuffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* data,
                                           VkBuffer& outBuffer, VkDeviceMemory& outMemory);

    VkCommandBuffer BeginOneShotCmd();
    void            EndAndSubmitOneShotCmd(VkCommandBuffer cmd);
};

#endif // ENGINE_VULKAN_RENDERER
