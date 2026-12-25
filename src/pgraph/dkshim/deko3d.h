// SPDX-License-Identifier: GPL-3.0-or-later
// HOST TEST STAND-IN for deko3d (docs/research/DEKO3D-SHIM.md). Not libdeko3d and not built into any Switch binary:
// the subset of deko3d's C API that src/switch/gfx_dk uses, implemented on Vulkan (MoltenVK, lavapipe) by
// dkshim.cpp, so DkNvRenderer's own logic runs on the Mac harness and in CI. Included instead of libnx's <deko3d.h>
// only by host builds that put src/pgraph/dkshim first on the include path.
//
// The names, signatures and the Defaults() values follow deko3d 0.5.0's public header (deko3d.h, (C) fincs, zlib
// licence; docs/ATTRIBUTION.md) so the renderer's source compiles unchanged. The declarations are written here; no
// deko3d implementation code is used. Struct layouts are NOT deko3d's (no bitfields, opaque objects hold shim ids):
// nothing here is binary compatible, and nothing may be.
#pragma once
#if defined(__SWITCH__)
#error "src/pgraph/dkshim is a host test stand-in; Switch builds use libnx's deko3d.h"
#endif
#include <stddef.h>
#include <stdint.h>

#define DK_MEMBLOCK_ALIGNMENT 0x1000
#define DK_UNIFORM_BUF_ALIGNMENT 0x100
#define DK_SHADER_CODE_ALIGNMENT 0x100
#define DK_SHADER_CODE_UNUSABLE_SIZE 0x400
#define DK_IMAGE_DESCRIPTOR_ALIGNMENT 0x20
#define DK_SAMPLER_DESCRIPTOR_ALIGNMENT 0x20
#define DK_PER_WARP_SCRATCH_MEM_ALIGNMENT 0x200
#define DK_QUEUE_MIN_CMDMEM_SIZE 0x10000

typedef struct tag_DkDevice* DkDevice;
typedef struct tag_DkMemBlock* DkMemBlock;
typedef struct tag_DkCmdBuf* DkCmdBuf;
typedef struct tag_DkQueue* DkQueue;
typedef struct tag_DkSwapchain* DkSwapchain;
typedef uint64_t DkGpuAddr;
typedef uintptr_t DkCmdList;
typedef uint32_t DkResHandle;

// Opaque objects held by value: a shim id (0: not initialised) and nothing else of meaning.
typedef struct DkShader { uint64_t id; uint32_t stage; uint32_t valid; } DkShader;
// A fence: the queue it belongs to and the submission count it waits for (zero-initialised: never signalled).
typedef struct DkFence { void* queue; uint64_t serial; uint64_t reserved[6]; } DkFence;
typedef struct DkImageLayout {
    uint32_t type, flags, format, ms, dims[3], mips;
    uint64_t size;
    uint32_t align;
} DkImageLayout;
typedef struct DkImage { uint64_t id; } DkImage;
// Descriptors live in GPU-visible memory the caller owns: 32 bytes, written by the Initialize calls below and read by
// the shim at execution time, as the GPU would.
typedef struct DkImageDescriptor { uint32_t words[8]; } DkImageDescriptor;
typedef struct DkSamplerDescriptor { uint32_t words[8]; } DkSamplerDescriptor;

typedef enum DkResult {
    DkResult_Success = 0,
    DkResult_Fail,
    DkResult_Timeout,
    DkResult_OutOfMemory,
    DkResult_NotImplemented,
    DkResult_MisalignedSize,
    DkResult_MisalignedData,
    DkResult_BadInput,
    DkResult_BadFlags,
    DkResult_BadState,
} DkResult;

typedef void (*DkDebugFunc)(void* userData, const char* context, DkResult result, const char* message);
typedef DkResult (*DkAllocFunc)(void* userData, size_t alignment, size_t size, void** out);
typedef void (*DkFreeFunc)(void* userData, void* mem);
typedef void (*DkCmdBufAddMemFunc)(void* userData, DkCmdBuf cmdbuf, size_t minReqSize);

enum { DkDeviceFlags_DepthZeroToOne = 1u << 8, DkDeviceFlags_OriginUpperLeft = 1u << 9 };
enum {
    DkMemBlockFlags_CpuUncached = 1u << 0,
    DkMemBlockFlags_CpuCached = 2u << 0,
    DkMemBlockFlags_GpuUncached = 1u << 2,
    DkMemBlockFlags_GpuCached = 2u << 2,
    DkMemBlockFlags_Code = 1u << 4,
    DkMemBlockFlags_Image = 1u << 5,
    DkMemBlockFlags_ZeroFillInit = 1u << 8,
};
enum {
    DkQueueFlags_Graphics = 1u << 0,
    DkQueueFlags_Compute = 1u << 1,
    DkQueueFlags_MediumPrio = 1u << 2,
    DkQueueFlags_EnableZcull = 0,
    DkQueueFlags_DisableZcull = 1u << 4,
};

typedef struct DkDeviceMaker {
    void* userData;
    DkDebugFunc cbDebug;
    DkAllocFunc cbAlloc;
    DkFreeFunc cbFree;
    uint32_t flags;
} DkDeviceMaker;
typedef struct DkMemBlockMaker {
    DkDevice device;
    uint32_t size;
    uint32_t flags;
    void* storage;
} DkMemBlockMaker;
typedef struct DkCmdBufMaker {
    DkDevice device;
    void* userData;
    DkCmdBufAddMemFunc cbAddMem;
} DkCmdBufMaker;
typedef struct DkQueueMaker {
    DkDevice device;
    uint32_t flags;
    uint32_t commandMemorySize;
    uint32_t flushThreshold;
    uint32_t perWarpScratchMemorySize;
    uint32_t maxConcurrentComputeJobs;
} DkQueueMaker;
typedef struct DkShaderMaker {
    DkMemBlock codeMem;
    const void* control;
    uint32_t codeOffset;
    uint32_t programId;
} DkShaderMaker;

typedef enum DkStage {
    DkStage_Vertex = 0,
    DkStage_TessCtrl,
    DkStage_TessEval,
    DkStage_Geometry,
    DkStage_Fragment,
    DkStage_Compute,
    DkStage_MaxGraphics = 5,
} DkStage;
enum {
    DkStageFlag_Vertex = 1u << DkStage_Vertex,
    DkStageFlag_TessCtrl = 1u << DkStage_TessCtrl,
    DkStageFlag_TessEval = 1u << DkStage_TessEval,
    DkStageFlag_Geometry = 1u << DkStage_Geometry,
    DkStageFlag_Fragment = 1u << DkStage_Fragment,
    DkStageFlag_Compute = 1u << DkStage_Compute,
    DkStageFlag_GraphicsMask = (1u << DkStage_MaxGraphics) - 1,
};

typedef enum DkBarrier {
    DkBarrier_None = 0,
    DkBarrier_Tiles,
    DkBarrier_Fragments,
    DkBarrier_Primitives,
    DkBarrier_Full,
} DkBarrier;
enum {
    DkInvalidateFlags_Image = 1u << 0,
    DkInvalidateFlags_Shader = 1u << 1,
    DkInvalidateFlags_Descriptors = 1u << 2,
    DkInvalidateFlags_Zcull = 1u << 3,
    DkInvalidateFlags_L2Cache = 1u << 4,
};

typedef enum DkImageType {
    DkImageType_None = 0,
    DkImageType_1D,
    DkImageType_2D,
    DkImageType_3D,
} DkImageType;
typedef enum DkImageFormat {
    DkImageFormat_None = 0,
    DkImageFormat_RGBA8_Unorm,
    DkImageFormat_RGBA8_Snorm,
    DkImageFormat_BGRA8_Unorm,
    DkImageFormat_Z16,
    DkImageFormat_Z24S8,
    DkImageFormat_RGBA_BC1,
    DkImageFormat_RGBA_BC2,
    DkImageFormat_RGBA_BC3,
    DkImageFormat_Count,
} DkImageFormat;
enum {
    DkImageFlags_BlockLinear = 0,
    DkImageFlags_PitchLinear = 1u << 0,
    DkImageFlags_CustomTileSize = 1u << 1,
    DkImageFlags_HwCompression = 1u << 2,
    DkImageFlags_D16EnableZbc = 1u << 3,
    DkImageFlags_UsageRender = 1u << 8,
    DkImageFlags_UsageLoadStore = 1u << 9,
    DkImageFlags_UsagePresent = 1u << 10,
    DkImageFlags_Usage2DEngine = 1u << 11,
    DkImageFlags_UsageVideo = 1u << 12,
};
typedef enum DkMsMode { DkMsMode_1x = 0, DkMsMode_2x, DkMsMode_4x, DkMsMode_8x } DkMsMode;
typedef enum DkTileSize { DkTileSize_OneGob = 0 } DkTileSize;
typedef enum DkImageSwizzle {
    DkImageSwizzle_Zero = 0,
    DkImageSwizzle_One,
    DkImageSwizzle_Red,
    DkImageSwizzle_Green,
    DkImageSwizzle_Blue,
    DkImageSwizzle_Alpha,
} DkImageSwizzle;
typedef enum DkDsSource { DkDsSource_Depth = 0, DkDsSource_Stencil } DkDsSource;

typedef struct DkImageLayoutMaker {
    DkDevice device;
    DkImageType type;
    uint32_t flags;
    DkImageFormat format;
    DkMsMode msMode;
    uint32_t dimensions[3];
    uint32_t mipLevels;
    union {
        uint32_t pitchStride;
        DkTileSize tileSize;
    };
} DkImageLayoutMaker;
typedef struct DkImageView {
    DkImage const* pImage;
    DkImageType type;
    DkImageFormat format;
    DkImageSwizzle swizzle[4];
    DkDsSource dsSource;
    uint16_t layerOffset;
    uint16_t layerCount;
    uint8_t mipLevelOffset;
    uint8_t mipLevelCount;
} DkImageView;

typedef enum DkFilter { DkFilter_Nearest = 1, DkFilter_Linear = 2 } DkFilter;
typedef enum DkMipFilter { DkMipFilter_None = 1, DkMipFilter_Nearest = 2, DkMipFilter_Linear = 3 } DkMipFilter;
typedef enum DkWrapMode {
    DkWrapMode_Repeat = 0,
    DkWrapMode_MirroredRepeat,
    DkWrapMode_ClampToEdge,
    DkWrapMode_ClampToBorder,
    DkWrapMode_Clamp,
    DkWrapMode_MirrorClampToEdge,
    DkWrapMode_MirrorClampToBorder,
    DkWrapMode_MirrorClamp,
} DkWrapMode;
typedef enum DkCompareOp {
    DkCompareOp_Never = 1,
    DkCompareOp_Less,
    DkCompareOp_Equal,
    DkCompareOp_Lequal,
    DkCompareOp_Greater,
    DkCompareOp_NotEqual,
    DkCompareOp_Gequal,
    DkCompareOp_Always,
} DkCompareOp;
typedef enum DkSamplerReduction { DkSamplerReduction_WeightedAverage = 0, DkSamplerReduction_Min, DkSamplerReduction_Max } DkSamplerReduction;
typedef struct DkSampler {
    DkFilter minFilter;
    DkFilter magFilter;
    DkMipFilter mipFilter;
    DkWrapMode wrapMode[3];
    float lodClampMin;
    float lodClampMax;
    float lodBias;
    float lodSnap;
    bool compareEnable;
    DkCompareOp compareOp;
    union {
        float value_f;
        uint32_t value_ui;
        int32_t value_i;
    } borderColor[4];
    float maxAnisotropy;
    DkSamplerReduction reductionMode;
} DkSampler;

typedef struct DkBufExtents {
    DkGpuAddr addr;
    uint32_t size;
} DkBufExtents;
typedef struct DkViewport {
    float x, y, width, height, near, far;
} DkViewport;
typedef struct DkScissor {
    uint32_t x, y, width, height;
} DkScissor;

typedef enum DkPolygonMode { DkPolygonMode_Point = 0, DkPolygonMode_Line, DkPolygonMode_Fill } DkPolygonMode;
typedef enum DkFace { DkFace_None = 0, DkFace_Front, DkFace_Back, DkFace_FrontAndBack } DkFace;
typedef enum DkFrontFace { DkFrontFace_CW = 0, DkFrontFace_CCW } DkFrontFace;
typedef enum DkProvokingVertex { DkProvokingVertex_First = 0, DkProvokingVertex_Last } DkProvokingVertex;
enum {
    DkPolygonFlag_Point = 1u << DkPolygonMode_Point,
    DkPolygonFlag_Line = 1u << DkPolygonMode_Line,
    DkPolygonFlag_Fill = 1u << DkPolygonMode_Fill,
    DkPolygonFlag_All = DkPolygonFlag_Point | DkPolygonFlag_Line | DkPolygonFlag_Fill,
};
typedef enum DkCoverageModulation {
    DkCoverageModulation_None = 0,
    DkCoverageModulation_Rgb = 1,
    DkCoverageModulation_Alpha = 2,
    DkCoverageModulation_Rgba = 3,
} DkCoverageModulation;
typedef struct DkMultisampleState {
    DkMsMode mode;
    DkMsMode rasterizerMode;
    uint32_t alphaToCoverageEnable;
    uint32_t alphaToCoverageDither;
    uint32_t coverageToColorEnable;
    uint32_t coverageToColorOutput;
    DkCoverageModulation coverageModulation;
    uint32_t sampleLocations[4];
} DkMultisampleState;
typedef struct DkRasterizerState {
    uint32_t rasterizerEnable;
    uint32_t depthClampEnable;
    uint32_t fillRectangleEnable;
    DkPolygonMode polygonModeFront;
    DkPolygonMode polygonModeBack;
    DkFace cullMode;
    DkFrontFace frontFace;
    DkProvokingVertex provokingVertex;
    uint32_t polygonSmoothEnableMask;
    uint32_t depthBiasEnableMask;
} DkRasterizerState;

typedef enum DkLogicOp { DkLogicOp_Clear = 0, DkLogicOp_Copy = 3 } DkLogicOp;
typedef struct DkColorState {
    uint32_t blendEnableMask;
    DkLogicOp logicOp;
    DkCompareOp alphaCompareOp;
} DkColorState;
enum {
    DkColorMask_R = 1u << 0,
    DkColorMask_G = 1u << 1,
    DkColorMask_B = 1u << 2,
    DkColorMask_A = 1u << 3,
    DkColorMask_RGBA = 0xF,
};
typedef struct DkColorWriteState {
    uint32_t masks;
} DkColorWriteState;

typedef enum DkBlendOp { DkBlendOp_Add = 1, DkBlendOp_Sub, DkBlendOp_RevSub, DkBlendOp_Min, DkBlendOp_Max } DkBlendOp;
typedef enum DkBlendFactor {
    DkBlendFactor_Zero = 1,
    DkBlendFactor_One,
    DkBlendFactor_SrcColor,
    DkBlendFactor_InvSrcColor,
    DkBlendFactor_SrcAlpha,
    DkBlendFactor_InvSrcAlpha,
    DkBlendFactor_DstAlpha,
    DkBlendFactor_InvDstAlpha,
    DkBlendFactor_DstColor,
    DkBlendFactor_InvDstColor,
    DkBlendFactor_SrcAlphaSaturate,
    DkBlendFactor_Src1Color,
    DkBlendFactor_InvSrc1Color,
    DkBlendFactor_Src1Alpha,
    DkBlendFactor_InvSrc1Alpha,
    DkBlendFactor_ConstColor,
    DkBlendFactor_InvConstColor,
    DkBlendFactor_ConstAlpha,
    DkBlendFactor_InvConstAlpha,
} DkBlendFactor;
typedef struct DkBlendState {
    DkBlendOp colorBlendOp;
    DkBlendFactor srcColorBlendFactor;
    DkBlendFactor dstColorBlendFactor;
    DkBlendOp alphaBlendOp;
    DkBlendFactor srcAlphaBlendFactor;
    DkBlendFactor dstAlphaBlendFactor;
} DkBlendState;

typedef enum DkStencilOp {
    DkStencilOp_Keep = 1,
    DkStencilOp_Zero,
    DkStencilOp_Replace,
    DkStencilOp_Incr,
    DkStencilOp_Decr,
    DkStencilOp_Invert,
    DkStencilOp_IncrWrap,
    DkStencilOp_DecrWrap,
} DkStencilOp;
typedef struct DkDepthStencilState {
    uint32_t depthTestEnable;
    uint32_t depthWriteEnable;
    uint32_t stencilTestEnable;
    DkCompareOp depthCompareOp;
    DkStencilOp stencilFrontFailOp;
    DkStencilOp stencilFrontPassOp;
    DkStencilOp stencilFrontDepthFailOp;
    DkCompareOp stencilFrontCompareOp;
    DkStencilOp stencilBackFailOp;
    DkStencilOp stencilBackPassOp;
    DkStencilOp stencilBackDepthFailOp;
    DkCompareOp stencilBackCompareOp;
} DkDepthStencilState;

typedef enum DkVtxAttribSize {
    DkVtxAttribSize_1x32 = 0x12,
    DkVtxAttribSize_2x32 = 0x04,
    DkVtxAttribSize_3x32 = 0x02,
    DkVtxAttribSize_4x32 = 0x01,
    DkVtxAttribSize_4x8 = 0x0A,
} DkVtxAttribSize;
typedef enum DkVtxAttribType {
    DkVtxAttribType_None = 0,
    DkVtxAttribType_Snorm,
    DkVtxAttribType_Unorm,
    DkVtxAttribType_Sint,
    DkVtxAttribType_Uint,
    DkVtxAttribType_Sscaled,
    DkVtxAttribType_Uscaled,
    DkVtxAttribType_Float,
} DkVtxAttribType;
typedef struct DkVtxAttribState {
    uint32_t bufferId;
    uint32_t isFixed;
    uint32_t offset;
    DkVtxAttribSize size;
    DkVtxAttribType type;
    uint32_t isBgra;
} DkVtxAttribState;
typedef struct DkVtxBufferState {
    uint32_t stride;
    uint32_t divisor;
} DkVtxBufferState;

typedef enum DkCounter {
    DkCounter_TimestampPipelineTop = 0,
    DkCounter_Timestamp = 1,
    DkCounter_SamplesPassed = 2,
} DkCounter;

typedef enum DkPrimitive {
    DkPrimitive_Points = 0,
    DkPrimitive_Lines,
    DkPrimitive_LineLoop,
    DkPrimitive_LineStrip,
    DkPrimitive_Triangles,
    DkPrimitive_TriangleStrip,
    DkPrimitive_TriangleFan,
} DkPrimitive;
typedef enum DkIdxFormat { DkIdxFormat_Uint8 = 0, DkIdxFormat_Uint16, DkIdxFormat_Uint32 } DkIdxFormat;

typedef struct DkImageRect {
    uint32_t x, y, z, width, height, depth;
} DkImageRect;
typedef struct DkCopyBuf {
    DkGpuAddr addr;
    uint32_t rowLength;
    uint32_t imageHeight;
} DkCopyBuf;
enum {
    DkBlitFlag_FlipX = 1u << 0,
    DkBlitFlag_FlipY = 1u << 1,
    DkBlitFlag_FlipZ = 1u << 2,
    DkBlitFlag_FilterNearest = 0u << 4,
    DkBlitFlag_FilterLinear = 1u << 4,
};

typedef struct DkSwapchainMaker {
    DkDevice device;
    void* nativeWindow;
    DkImage const* const* pImages;
    uint32_t numImages;
} DkSwapchainMaker;

// ---- Defaults (deko3d's values) -----------------------------------------------------------------------------------

static inline void dkDeviceMakerDefaults(DkDeviceMaker* m) {
    m->userData = NULL;
    m->cbDebug = NULL;
    m->cbAlloc = NULL;
    m->cbFree = NULL;
    m->flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
}
static inline void dkMemBlockMakerDefaults(DkMemBlockMaker* m, DkDevice device, uint32_t size) {
    m->device = device;
    m->size = size;
    m->flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    m->storage = NULL;
}
static inline void dkCmdBufMakerDefaults(DkCmdBufMaker* m, DkDevice device) {
    m->device = device;
    m->userData = NULL;
    m->cbAddMem = NULL;
}
static inline void dkQueueMakerDefaults(DkQueueMaker* m, DkDevice device) {
    m->device = device;
    m->flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio | DkQueueFlags_EnableZcull;
    m->commandMemorySize = DK_QUEUE_MIN_CMDMEM_SIZE;
    m->flushThreshold = DK_QUEUE_MIN_CMDMEM_SIZE / 8;
    m->perWarpScratchMemorySize = 4 * DK_PER_WARP_SCRATCH_MEM_ALIGNMENT;
    m->maxConcurrentComputeJobs = 128;
}
static inline void dkShaderMakerDefaults(DkShaderMaker* m, DkMemBlock codeMem, uint32_t codeOffset) {
    m->codeMem = codeMem;
    m->control = NULL;
    m->codeOffset = codeOffset;
    m->programId = 0;
}
static inline void dkImageLayoutMakerDefaults(DkImageLayoutMaker* m, DkDevice device) {
    m->device = device;
    m->type = DkImageType_2D;
    m->flags = 0;
    m->format = DkImageFormat_None;
    m->msMode = DkMsMode_1x;
    m->dimensions[0] = m->dimensions[1] = m->dimensions[2] = 0;
    m->mipLevels = 1;
    m->pitchStride = 0;
}
static inline void dkImageViewDefaults(DkImageView* v, DkImage const* image) {
    v->pImage = image;
    v->type = DkImageType_None;
    v->format = DkImageFormat_None;
    v->swizzle[0] = DkImageSwizzle_Red;
    v->swizzle[1] = DkImageSwizzle_Green;
    v->swizzle[2] = DkImageSwizzle_Blue;
    v->swizzle[3] = DkImageSwizzle_Alpha;
    v->dsSource = DkDsSource_Depth;
    v->layerOffset = 0;
    v->layerCount = 0;
    v->mipLevelOffset = 0;
    v->mipLevelCount = 0;
}
static inline void dkSamplerDefaults(DkSampler* s) {
    s->minFilter = DkFilter_Nearest;
    s->magFilter = DkFilter_Nearest;
    s->mipFilter = DkMipFilter_None;
    s->wrapMode[0] = s->wrapMode[1] = s->wrapMode[2] = DkWrapMode_Repeat;
    s->lodClampMin = 0.0f;
    s->lodClampMax = 1000.0f;
    s->lodBias = 0.0f;
    s->lodSnap = 0.0f;
    s->compareEnable = false;
    s->compareOp = DkCompareOp_Less;
    for (int i = 0; i < 4; ++i) s->borderColor[i].value_ui = 0;
    s->maxAnisotropy = 1.0f;
    s->reductionMode = DkSamplerReduction_WeightedAverage;
}
static inline void dkRasterizerStateDefaults(DkRasterizerState* s) {
    s->rasterizerEnable = 1;
    s->depthClampEnable = 0;
    s->fillRectangleEnable = 0;
    s->polygonModeFront = s->polygonModeBack = DkPolygonMode_Fill;
    s->cullMode = DkFace_Back;
    s->frontFace = DkFrontFace_CCW;
    s->provokingVertex = DkProvokingVertex_Last;
    s->polygonSmoothEnableMask = 0;
    s->depthBiasEnableMask = 0;
}
static inline void dkMultisampleStateDefaults(DkMultisampleState* s) {
    s->mode = DkMsMode_1x;
    s->rasterizerMode = DkMsMode_1x;
    s->alphaToCoverageEnable = 0;
    s->alphaToCoverageDither = 1;
    s->coverageToColorEnable = 0;
    s->coverageToColorOutput = 0;
    s->coverageModulation = DkCoverageModulation_None;
    for (int i = 0; i < 4; ++i) s->sampleLocations[i] = 0x88888888u;
}
static inline void dkColorStateDefaults(DkColorState* s) {
    s->blendEnableMask = 0;
    s->logicOp = DkLogicOp_Copy;
    s->alphaCompareOp = DkCompareOp_Always;
}
static inline void dkColorWriteStateDefaults(DkColorWriteState* s) { s->masks = 0xFFFFFFFFu; }
static inline void dkBlendStateDefaults(DkBlendState* s) {
    s->colorBlendOp = DkBlendOp_Add;
    s->srcColorBlendFactor = DkBlendFactor_SrcAlpha;
    s->dstColorBlendFactor = DkBlendFactor_InvSrcAlpha;
    s->alphaBlendOp = DkBlendOp_Add;
    s->srcAlphaBlendFactor = DkBlendFactor_One;
    s->dstAlphaBlendFactor = DkBlendFactor_Zero;
}
static inline void dkDepthStencilStateDefaults(DkDepthStencilState* s) {
    s->depthTestEnable = 1;
    s->depthWriteEnable = 1;
    s->stencilTestEnable = 0;
    s->depthCompareOp = DkCompareOp_Less;
    s->stencilFrontFailOp = s->stencilBackFailOp = DkStencilOp_Keep;
    s->stencilFrontPassOp = s->stencilBackPassOp = DkStencilOp_Replace;
    s->stencilFrontDepthFailOp = s->stencilBackDepthFailOp = DkStencilOp_Keep;
    s->stencilFrontCompareOp = s->stencilBackCompareOp = DkCompareOp_Always;
}
static inline void dkSwapchainMakerDefaults(DkSwapchainMaker* m, DkDevice device, void* nativeWindow, DkImage const* const images[],
                                            uint32_t numImages) {
    m->device = device;
    m->nativeWindow = nativeWindow;
    m->pImages = images;
    m->numImages = numImages;
}
static inline DkResHandle dkMakeImageHandle(uint32_t id) { return id & ((1u << 20) - 1); }
static inline DkResHandle dkMakeSamplerHandle(uint32_t id) { return id << 20; }
static inline DkResHandle dkMakeTextureHandle(uint32_t imageId, uint32_t samplerId) {
    return dkMakeImageHandle(imageId) | dkMakeSamplerHandle(samplerId);
}

// ---- Objects --------------------------------------------------------------------------------------------------------

DkDevice dkDeviceCreate(DkDeviceMaker const* maker);
void dkDeviceDestroy(DkDevice obj);

DkMemBlock dkMemBlockCreate(DkMemBlockMaker const* maker);
void dkMemBlockDestroy(DkMemBlock obj);
void* dkMemBlockGetCpuAddr(DkMemBlock obj);
DkGpuAddr dkMemBlockGetGpuAddr(DkMemBlock obj);
uint32_t dkMemBlockGetSize(DkMemBlock obj);

DkCmdBuf dkCmdBufCreate(DkCmdBufMaker const* maker);
void dkCmdBufDestroy(DkCmdBuf obj);
void dkCmdBufAddMemory(DkCmdBuf obj, DkMemBlock mem, uint32_t offset, uint32_t size);
DkCmdList dkCmdBufFinishList(DkCmdBuf obj);
void dkCmdBufClear(DkCmdBuf obj);

DkQueue dkQueueCreate(DkQueueMaker const* maker);
void dkQueueDestroy(DkQueue obj);
bool dkQueueIsInErrorState(DkQueue obj);
void dkQueueSubmitCommands(DkQueue obj, DkCmdList cmds);
void dkQueueFlush(DkQueue obj);
void dkQueueWaitIdle(DkQueue obj);
// The fence signals once every command list submitted to the queue before it has finished on the GPU.
void dkQueueSignalFence(DkQueue obj, DkFence* fence, bool flush);
// timeout_ns < 0: wait for ever; 0: poll. DkResult_Timeout when not signalled in time; a never-signalled fence is
// reported as signalled.
DkResult dkFenceWait(DkFence* obj, int64_t timeout_ns);
int dkQueueAcquireImage(DkQueue obj, DkSwapchain swapchain);
void dkQueuePresentImage(DkQueue obj, DkSwapchain swapchain, int imageSlot);

void dkShaderInitialize(DkShader* obj, DkShaderMaker const* maker);
bool dkShaderIsValid(DkShader const* obj);
DkStage dkShaderGetStage(DkShader const* obj);

void dkImageLayoutInitialize(DkImageLayout* obj, DkImageLayoutMaker const* maker);
uint64_t dkImageLayoutGetSize(DkImageLayout const* obj);
uint32_t dkImageLayoutGetAlignment(DkImageLayout const* obj);
void dkImageInitialize(DkImage* obj, DkImageLayout const* layout, DkMemBlock memBlock, uint32_t offset);
void dkImageDescriptorInitialize(DkImageDescriptor* obj, DkImageView const* view, bool usesLoadOrStore, bool decayMS);
void dkSamplerDescriptorInitialize(DkSamplerDescriptor* obj, DkSampler const* sampler);

DkSwapchain dkSwapchainCreate(DkSwapchainMaker const* maker);
void dkSwapchainDestroy(DkSwapchain obj);

// ---- Command recording ------------------------------------------------------------------------------------------------

void dkCmdBufBarrier(DkCmdBuf obj, DkBarrier mode, uint32_t invalidateFlags);
void dkCmdBufBindShaders(DkCmdBuf obj, uint32_t stageMask, DkShader const* const shaders[], uint32_t numShaders);
void dkCmdBufBindUniformBuffers(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkBufExtents const buffers[], uint32_t numBuffers);
void dkCmdBufBindStorageBuffers(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkBufExtents const buffers[], uint32_t numBuffers);
void dkCmdBufBindTextures(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkResHandle const handles[], uint32_t numHandles);
void dkCmdBufBindImageDescriptorSet(DkCmdBuf obj, DkGpuAddr setAddr, uint32_t numDescriptors);
void dkCmdBufBindSamplerDescriptorSet(DkCmdBuf obj, DkGpuAddr setAddr, uint32_t numDescriptors);
void dkCmdBufBindRenderTargets(DkCmdBuf obj, DkImageView const* const colorTargets[], uint32_t numColorTargets, DkImageView const* depthTarget);
void dkCmdBufBindRasterizerState(DkCmdBuf obj, DkRasterizerState const* state);
void dkCmdBufBindColorState(DkCmdBuf obj, DkColorState const* state);
void dkCmdBufBindMultisampleState(DkCmdBuf obj, DkMultisampleState const* state);
void dkCmdBufSetDepthBias(DkCmdBuf obj, float constantFactor, float clamp, float slopeFactor);
void dkCmdBufResolveImage(DkCmdBuf obj, DkImageView const* srcView, DkImageView const* dstView);
void dkCmdBufBindColorWriteState(DkCmdBuf obj, DkColorWriteState const* state);
void dkCmdBufBindBlendStates(DkCmdBuf obj, uint32_t firstId, DkBlendState const states[], uint32_t numStates);
void dkCmdBufBindDepthStencilState(DkCmdBuf obj, DkDepthStencilState const* state);
void dkCmdBufBindVtxAttribState(DkCmdBuf obj, DkVtxAttribState const attribs[], uint32_t numAttribs);
void dkCmdBufBindVtxBufferState(DkCmdBuf obj, DkVtxBufferState const buffers[], uint32_t numBuffers);
void dkCmdBufBindVtxBuffers(DkCmdBuf obj, uint32_t firstId, DkBufExtents const buffers[], uint32_t numBuffers);
void dkCmdBufBindIdxBuffer(DkCmdBuf obj, DkIdxFormat format, DkGpuAddr address);
void dkCmdBufSetViewports(DkCmdBuf obj, uint32_t firstId, DkViewport const viewports[], uint32_t numViewports);
void dkCmdBufSetScissors(DkCmdBuf obj, uint32_t firstId, DkScissor const scissors[], uint32_t numScissors);
void dkCmdBufSetBlendConst(DkCmdBuf obj, float red, float green, float blue, float alpha);
void dkCmdBufSetStencil(DkCmdBuf obj, DkFace face, uint8_t mask, uint8_t funcRef, uint8_t funcMask);
void dkCmdBufClearColor(DkCmdBuf obj, uint32_t targetId, uint32_t clearMask, const void* clearData);
void dkCmdBufClearDepthStencil(DkCmdBuf obj, bool clearDepth, float depthValue, uint8_t stencilMask, uint8_t stencilValue);
void dkCmdBufDraw(DkCmdBuf obj, DkPrimitive prim, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
void dkCmdBufDrawIndexed(DkCmdBuf obj, DkPrimitive prim, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                         uint32_t firstInstance);
void dkCmdBufBlitImage(DkCmdBuf obj, DkImageView const* srcView, DkImageRect const* srcRect, DkImageView const* dstView, DkImageRect const* dstRect,
                       uint32_t flags, uint32_t factor);
void dkCmdBufCopyImage(DkCmdBuf obj, DkImageView const* srcView, DkImageRect const* srcRect, DkImageView const* dstView, DkImageRect const* dstRect,
                       uint32_t flags);
void dkCmdBufCopyBufferToImage(DkCmdBuf obj, DkCopyBuf const* src, DkImageView const* dstView, DkImageRect const* dstRect, uint32_t flags);
void dkCmdBufCopyImageToBuffer(DkCmdBuf obj, DkImageView const* srcView, DkImageRect const* srcRect, DkCopyBuf const* dst, uint32_t flags);

// Reports are 16 bytes at addr: a 64-bit value, then a 64-bit GPU timestamp (written when the GPU reaches the command;
// the stand-in fills them in when the submission's fence signals, timestamps in Maxwell ticks: ns x 384 / 625).
void dkCmdBufReportCounter(DkCmdBuf obj, DkCounter type, DkGpuAddr addr);
void dkCmdBufReportValue(DkCmdBuf obj, uint32_t value, DkGpuAddr addr);
void dkCmdBufResetCounter(DkCmdBuf obj, DkCounter type);

static inline void dkCmdBufBindUniformBuffer(DkCmdBuf obj, DkStage stage, uint32_t id, DkGpuAddr addr, uint32_t size) {
    DkBufExtents e = {addr, size};
    dkCmdBufBindUniformBuffers(obj, stage, id, &e, 1);
}
static inline void dkCmdBufBindStorageBuffer(DkCmdBuf obj, DkStage stage, uint32_t id, DkGpuAddr addr, uint32_t size) {
    DkBufExtents e = {addr, size};
    dkCmdBufBindStorageBuffers(obj, stage, id, &e, 1);
}
static inline void dkCmdBufBindRenderTarget(DkCmdBuf obj, DkImageView const* color, DkImageView const* depth) {
    dkCmdBufBindRenderTargets(obj, &color, 1, depth);
}
static inline void dkCmdBufBindVtxBuffer(DkCmdBuf obj, uint32_t id, DkGpuAddr addr, uint32_t size) {
    DkBufExtents e = {addr, size};
    dkCmdBufBindVtxBuffers(obj, id, &e, 1);
}
static inline void dkCmdBufClearColorFloat(DkCmdBuf obj, uint32_t targetId, uint32_t clearMask, float r, float g, float b, float a) {
    const float data[4] = {r, g, b, a};
    dkCmdBufClearColor(obj, targetId, clearMask, data);
}
