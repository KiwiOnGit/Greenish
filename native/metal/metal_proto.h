// Guest <-> Host Metal bridge wire protocol (arm64 iOS 13+ guests).
// Guest GreenishMetal.bundle traps via `svc #0x4d54` (cpu::kSvcMetal) with x0 = guest VA of MtlCall.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    kMtlOpInitDevice              = 1,
    kMtlOpRelease                 = 2,

    // Queues & Command Buffers
    kMtlOpNewCommandQueue         = 10,
    kMtlOpNewCommandBuffer        = 11,
    kMtlOpCmdBufCommit            = 12,
    kMtlOpCmdBufWaitCompleted     = 13,
    kMtlOpCmdBufWaitScheduled     = 14,
    kMtlOpCmdBufStatus            = 15,
    kMtlOpCmdBufEnqueue           = 16,

    // Buffers & Textures & Samplers
    kMtlOpNewBuffer               = 20,  // a0=len, a1=options, a2=guest_ptr (initial data or backing)
    kMtlOpBufferSyncToHost        = 21,  // handle=buf, a0=guest_ptr, a1=offset, a2=len
    kMtlOpBufferSyncFromHost      = 22,  // handle=buf, a0=guest_ptr, a1=offset, a2=len
    kMtlOpNewTexture              = 23,  // a0=MtlTexDesc*, a1=iosurface_id (0 if none), a2=plane
    kMtlOpTexReplaceRegion        = 24,  // handle=tex, a0=MtlRegionDesc*, a1=bytes_ptr, a2=bpr, a3=bpi
    kMtlOpTexGetBytes             = 25,  // handle=tex, a0=MtlRegionDesc*, a1=bytes_ptr, a2=bpr, a3=bpi
    kMtlOpNewTextureView          = 26,  // handle=tex, a0=MtlTexViewDesc*
    kMtlOpNewSamplerState         = 27,  // a0=MtlSamplerDesc*
    kMtlOpNewDepthStencilState    = 28,  // a0=MtlDepthStencilDesc*

    // Libraries, Functions, Pipelines
    kMtlOpNewLibraryWithData      = 30,  // a0=data_ptr, a1=len -> ret=lib_handle (a7=err_buf_out)
    kMtlOpNewLibraryWithSource    = 31,  // a0=src_ptr, a1=len, a2=fastMath, a3=langVer -> ret=lib_handle
    kMtlOpLibFunctionNames        = 32,  // handle=lib, a0=out_buf, a1=cap -> ret=bytes_written (NUL-separated)
    kMtlOpNewFunctionWithName     = 33,  // handle=lib, a0=name_ptr, a1=const_vals_ptr, a2=const_count -> ret=fn_handle
    kMtlOpFunctionType            = 34,  // handle=fn -> ret=MTLFunctionType
    kMtlOpNewRenderPipeline       = 35,  // a0=MtlRenderPipelineDesc* -> ret=pso_handle
    kMtlOpNewComputePipeline      = 36,  // a0=fn_handle -> ret=pso_handle
    kMtlOpComputePipelineInfo     = 37,  // handle=pso -> ret=(maxThreads | (execWidth << 32))
    kMtlOpNewFunctionWithGLIR     = 38,  // a0=glir_ptr, a1=glir_len, a2=inputs_ptr, a3=inputs_len, a4=funcType -> ret=fn_handle

    // Render Command Encoder
    kMtlOpNewRenderEncoder        = 40,  // handle=cmdbuf, a0=MtlRenderPassDesc* -> ret=enc_handle
    kMtlOpEncEndEncoding          = 41,  // handle=enc
    kMtlOpRenderSetPipeline       = 42,  // handle=enc, a0=pso
    kMtlOpRenderSetDepthStencil   = 43,  // handle=enc, a0=ds
    kMtlOpRenderSetViewport       = 44,  // handle=enc, a0=MtlViewport*
    kMtlOpRenderSetScissor        = 45,  // handle=enc, a0=MtlScissor*
    kMtlOpRenderSetCullMode       = 46,  // handle=enc, a0=mode, a1=frontFacingWinding
    kMtlOpRenderSetBlendColor     = 47,  // handle=enc, a0=float4_ptr
    kMtlOpRenderSetStencilRef     = 48,  // handle=enc, a0=front, a1=back
    kMtlOpRenderSetVertexBuffer   = 49,  // handle=enc, a0=buf, a1=offset, a2=index
    kMtlOpRenderSetVertexBytes    = 50,  // handle=enc, a0=ptr, a1=len, a2=index
    kMtlOpRenderSetFragmentBuffer = 51,  // handle=enc, a0=buf, a1=offset, a2=index
    kMtlOpRenderSetFragmentBytes  = 52,  // handle=enc, a0=ptr, a1=len, a2=index
    kMtlOpRenderSetVertexTex      = 53,  // handle=enc, a0=tex, a1=index
    kMtlOpRenderSetFragmentTex    = 54,  // handle=enc, a0=tex, a1=index
    kMtlOpRenderSetVertexSamp     = 55,  // handle=enc, a0=samp, a1=index
    kMtlOpRenderSetFragmentSamp   = 56,  // handle=enc, a0=samp, a1=index
    kMtlOpRenderDrawPrimitives    = 57,  // handle=enc, a0=type, a1=vstart, a2=vcount, a3=icount, a4=baseInst
    kMtlOpRenderDrawIndexed       = 58,  // handle=enc, a0=type, a1=icount, a2=itype, a3=ibuf, a4=ioff, a5=instCount, a6=baseVtx, a7=baseInst
    kMtlOpRenderSetDepthBias      = 59,  // handle=enc, a0=float3_ptr (bias, slope, clamp)
    kMtlOpRenderSetTriangleFill   = 60,  // handle=enc, a0=mode
    kMtlOpRenderSetVertexBufOffset   = 61, // handle=enc, a0=offset, a1=index
    kMtlOpRenderSetFragmentBufOffset = 62, // handle=enc, a0=offset, a1=index

    // Blit Command Encoder
    kMtlOpNewBlitEncoder          = 70,  // handle=cmdbuf -> ret=enc_handle
    kMtlOpBlitCopyTexToTex        = 71,  // handle=enc, a0=MtlBlitTexCopy*
    kMtlOpBlitCopyBufToTex        = 72,  // handle=enc, a0=MtlBlitBufTex*
    kMtlOpBlitCopyTexToBuf        = 73,  // handle=enc, a0=MtlBlitBufTex*
    kMtlOpBlitCopyBufToBuf        = 74,  // handle=enc, a0=srcBuf, a1=srcOff, a2=dstBuf, a3=dstOff, a4=size
    kMtlOpBlitFillBuffer          = 75,  // handle=enc, a0=buf, a1=loc, a2=len, a3=val
    kMtlOpBlitGenMipmaps          = 76,  // handle=enc, a0=tex

    // Compute Command Encoder
    kMtlOpNewComputeEncoder       = 80,  // handle=cmdbuf -> ret=enc_handle
    kMtlOpComputeSetPipeline      = 81,  // handle=enc, a0=pso
    kMtlOpComputeSetBuffer        = 82,  // handle=enc, a0=buf, a1=offset, a2=index
    kMtlOpComputeSetBytes         = 83,  // handle=enc, a0=ptr, a1=len, a2=index
    kMtlOpComputeSetTex           = 84,  // handle=enc, a0=tex, a1=index
    kMtlOpComputeSetSamp          = 85,  // handle=enc, a0=samp, a1=index
    kMtlOpComputeDispatchTG       = 86,  // handle=enc, a0=MtlDispatchDesc*
    kMtlOpComputeDispatchThreads  = 87,  // handle=enc, a0=MtlDispatchDesc*
    kMtlOpComputeSetTGMemLen      = 88,  // handle=enc, a0=len, a1=index
    kMtlOpComputeSetBufOffset     = 89,  // handle=enc, a0=offset, a1=index

    // Sync (Fence / Event)
    kMtlOpNewFence                = 90,
    kMtlOpNewEvent                = 91,
    kMtlOpCmdBufEncodeSignalEvent = 92,  // handle=cmdbuf, a0=ev, a1=val
    kMtlOpCmdBufEncodeWaitEvent   = 93,  // handle=cmdbuf, a0=ev, a1=val
    kMtlOpLog                     = 99,  // a0=cstr_ptr, a1=len
};

typedef struct {
    uint32_t op;
    uint32_t handle;
    uint64_t a[8];
    uint64_t ret;
    int32_t  err;
    uint32_t pad;
} MtlCall;

typedef struct {
    uint32_t index;
    uint32_t dataType;
    uint32_t size;
    uint32_t pad;
    uint8_t  data[64];
    char     name[64];
} MtlFuncConst;

typedef struct {
    uint32_t textureType;
    uint32_t pixelFormat;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipmapLevelCount;
    uint32_t sampleCount;
    uint32_t arrayLength;
    uint32_t usage;
    uint32_t storageMode;
    uint32_t cpuCacheMode;
    uint32_t pad;
} MtlTexDesc;

typedef struct {
    uint32_t x, y, z;
    uint32_t w, h, d;
    uint32_t mipLevel;
    uint32_t slice;
} MtlRegionDesc;

typedef struct {
    uint32_t pixelFormat;
    uint32_t textureType;
    uint32_t levelStart, levelLen;
    uint32_t sliceStart, sliceLen;
} MtlTexViewDesc;

typedef struct {
    uint32_t minFilter, magFilter, mipFilter;
    uint32_t sAddr, tAddr, rAddr;
    uint32_t maxAnisotropy;
    uint32_t compareFunc;
    float    lodMinClamp, lodMaxClamp;
    uint8_t  normalizedCoords;
    uint8_t  lodAverage;
    uint16_t pad;
} MtlSamplerDesc;

typedef struct {
    uint32_t depthCompareFunc;
    uint8_t  depthWriteEnabled;
    uint8_t  pad[3];
    // front & back stencil: [0]=fail, [1]=depthFail, [2]=pass, [3]=compare, [4]=readMask, [5]=writeMask
    uint32_t frontStencil[6];
    uint32_t backStencil[6];
    uint8_t  hasFrontStencil;
    uint8_t  hasBackStencil;
    uint16_t pad2;
} MtlDepthStencilDesc;

typedef struct {
    uint32_t pixelFormat;
    uint8_t  blendingEnabled;
    uint8_t  writeMask;
    uint16_t pad;
    uint32_t rgbBlendOp, alphaBlendOp;
    uint32_t srcRGB, dstRGB, srcAlpha, dstAlpha;
} MtlColorAttDesc;

typedef struct {
    uint32_t format;
    uint32_t offset;
    uint32_t bufferIndex;
} MtlVtxAttrDesc;

typedef struct {
    uint32_t stride;
    uint32_t stepFunction;
    uint32_t stepRate;
} MtlVtxLayoutDesc;

typedef struct {
    uint32_t vertexFunction;
    uint32_t fragmentFunction;
    uint32_t sampleCount;
    uint32_t depthFormat;
    uint32_t stencilFormat;
    uint8_t  alphaToCoverage;
    uint8_t  alphaToOne;
    uint8_t  rasterizationEnabled;
    uint8_t  numColorAtts;
    MtlColorAttDesc colorAtts[8];
    uint32_t numVtxAttrs;
    uint32_t numVtxLayouts;
    uint32_t vtxAttrIndices[31];
    MtlVtxAttrDesc vtxAttrs[31];
    uint32_t vtxLayoutIndices[31];
    MtlVtxLayoutDesc vtxLayouts[31];
} MtlRenderPipelineDesc;

typedef struct {
    uint32_t texture;
    uint32_t resolveTexture;
    uint32_t level, slice, depthPlane;
    uint32_t loadAction, storeAction;
    double   clearR, clearG, clearB, clearA;
} MtlRPColorAtt;

typedef struct {
    uint32_t texture;
    uint32_t level, slice, depthPlane;
    uint32_t loadAction, storeAction;
    double   clearDepth;
    uint32_t clearStencil;
    uint32_t pad;
} MtlRPDepthStencilAtt;

typedef struct {
    MtlRPColorAtt color[8];
    MtlRPDepthStencilAtt depth;
    MtlRPDepthStencilAtt stencil;
    uint32_t renderTargetWidth;
    uint32_t renderTargetHeight;
} MtlRenderPassDesc;

typedef struct {
    double originX, originY, width, height, znear, zfar;
} MtlViewport;

typedef struct {
    uint64_t x, y, width, height;
} MtlScissor;

typedef struct {
    uint32_t srcTex, srcSlice, srcLevel;
    uint32_t srcX, srcY, srcZ;
    uint32_t w, h, d;
    uint32_t dstTex, dstSlice, dstLevel;
    uint32_t dstX, dstY, dstZ;
} MtlBlitTexCopy;

typedef struct {
    uint32_t buf, tex;
    uint64_t bufOffset, bufBPR, bufBPI;
    uint32_t texSlice, texLevel;
    uint32_t x, y, z, w, h, d;
    uint32_t options;
    uint32_t pad;
} MtlBlitBufTex;

typedef struct {
    uint32_t gx, gy, gz;
    uint32_t tx, ty, tz;
} MtlDispatchDesc;

#ifdef __cplusplus
}
#endif
