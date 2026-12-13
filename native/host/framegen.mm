// Experimental frame generation: see framegen.h.
#import "framegen.h"
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <vector>

// BT.601 video range, the 420v the model takes (it only has to round-trip: the same matrix both ways).
static const char* kYuvShader = R"MSL(
#include <metal_stdlib>
using namespace metal;
// One thread per 2x2 block: four Y, one averaged CbCr.
kernel void fg_to_yuv(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> y [[texture(1)]],
                      texture2d<float, access::write> uv [[texture(2)]], uint2 g [[thread_position_in_grid]]) {
    if (g.x >= uv.get_width() || g.y >= uv.get_height()) return;
    float3 s = 0;
    for (uint i = 0; i < 4; i++) {
        uint2 p = g * 2 + uint2(i & 1, i >> 1);
        float3 c = src.read(p).rgb;
        y.write(float4((16.0 + 65.481 * c.r + 128.553 * c.g + 24.966 * c.b) / 255.0), p);
        s += c;
    }
    s *= 0.25;
    uv.write(float4((128.0 - 37.797 * s.r - 74.203 * s.g + 112.0 * s.b) / 255.0,
                    (128.0 + 112.0 * s.r - 93.786 * s.g - 18.214 * s.b) / 255.0, 0, 0), g);
}
kernel void fg_from_yuv(texture2d<float, access::read> y [[texture(0)]], texture2d<float, access::read> uv [[texture(1)]],
                        texture2d<float, access::write> dst [[texture(2)]], uint2 g [[thread_position_in_grid]]) {
    if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;
    float Y = y.read(g).r * 255.0 - 16.0;
    float2 C = uv.read(g / 2).rg * 255.0 - 128.0;
    float3 c = float3(1.164 * Y + 1.596 * C.y, 1.164 * Y - 0.813 * C.y - 0.391 * C.x, 1.164 * Y + 2.018 * C.x) / 255.0;
    dst.write(float4(saturate(c), 1), g);
}
)MSL";

struct YuvBuf {
    CVPixelBufferRef pb = nullptr;
    CVMetalTextureRef cy = nullptr, cuv = nullptr;   // keep the Metal views alive
    id<MTLTexture> y, uv;
};

@implementation PUFrameGen {
    id<MTLDevice> _dev;
    id<MTLCommandQueue> _mq;
    id<MTLComputePipelineState> _toYuv, _fromYuv;
    CVMetalTextureCacheRef _cache;
    std::vector<YuvBuf> _in;      // one per slot
    YuvBuf _out[2];               // model output, alternating
    id<MTLTexture> _bgra[2];      // its BGRA conversion, alternating
    int _outN;
    dispatch_queue_t _q;          // model calls, in order
    id _proc;                     // VTFrameProcessor
    int64_t _pts;
    BOOL _ready;
    int _w, _h;
}

- (int)width { return _w; }
- (int)height { return _h; }
- (BOOL)ready { return _ready; }

- (void)dealloc {
    if (@available(macOS 26.0, iOS 26.0, *)) {
        VTFrameProcessor* p = _proc;
        if (p) dispatch_async(_q, ^{ [p endSession]; });
    }
    auto drop = [](YuvBuf& b) {
        if (b.cy) CFRelease(b.cy);
        if (b.cuv) CFRelease(b.cuv);
        if (b.pb) CVPixelBufferRelease(b.pb);
        b = YuvBuf{};
    };
    for (auto& b : _in) drop(b);
    drop(_out[0]); drop(_out[1]);
    if (_cache) CFRelease(_cache);
}

static bool makeYuv(CVMetalTextureCacheRef cache, int w, int h, NSDictionary* attrs, YuvBuf& b) {
    NSMutableDictionary* a = [attrs mutableCopy] ?: [NSMutableDictionary new];
    a[(id)kCVPixelBufferIOSurfacePropertiesKey] = @{};
    a[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
    a[(id)kCVPixelBufferPixelFormatTypeKey] = @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    if (CVPixelBufferCreate(nullptr, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)a, &b.pb))
        return false;
    NSDictionary* ta = @{ (id)kCVMetalTextureUsage: @(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite) };
    if (CVMetalTextureCacheCreateTextureFromImage(nullptr, cache, b.pb, (__bridge CFDictionaryRef)ta, MTLPixelFormatR8Unorm,
                                                  w, h, 0, &b.cy) ||
        CVMetalTextureCacheCreateTextureFromImage(nullptr, cache, b.pb, (__bridge CFDictionaryRef)ta, MTLPixelFormatRG8Unorm,
                                                  w / 2, h / 2, 1, &b.cuv))
        return false;
    b.y = CVMetalTextureGetTexture(b.cy);
    b.uv = CVMetalTextureGetTexture(b.cuv);
    return b.y && b.uv;
}

+ (instancetype)makeWithDevice:(id<MTLDevice>)dev width:(int)w height:(int)h slots:(int)slots {
    if (w < 64 || h < 64 || (w & 1) || (h & 1)) return nil;
    if (@available(macOS 26.0, iOS 26.0, *)) {
        if (!VTLowLatencyFrameInterpolationConfiguration.supported) {
            NSLog(@"[framegen] VTLowLatencyFrameInterpolation not supported here");
            return nil;
        }
        VTLowLatencyFrameInterpolationConfiguration* cfg =
            [[VTLowLatencyFrameInterpolationConfiguration alloc] initWithFrameWidth:w frameHeight:h numberOfInterpolatedFrames:1];
        if (!cfg) { NSLog(@"[framegen] no configuration for %dx%d", w, h); return nil; }
        PUFrameGen* f = [PUFrameGen new];
        f->_dev = dev; f->_w = w; f->_h = h;
        f->_mq = [dev newCommandQueue];
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kYuvShader) options:nil error:&err];
        if (!lib) { NSLog(@"[framegen] shader: %@", err); return nil; }
        f->_toYuv = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fg_to_yuv"] error:&err];
        f->_fromYuv = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fg_from_yuv"] error:&err];
        if (!f->_toYuv || !f->_fromYuv) { NSLog(@"[framegen] pipeline: %@", err); return nil; }
        if (CVMetalTextureCacheCreate(nullptr, nullptr, dev, nullptr, &f->_cache)) return nil;
        f->_in.resize(slots);
        for (auto& b : f->_in)
            if (!makeYuv(f->_cache, w, h, cfg.sourcePixelBufferAttributes, b)) { NSLog(@"[framegen] buffers"); return nil; }
        for (auto& b : f->_out)
            if (!makeYuv(f->_cache, w, h, cfg.destinationPixelBufferAttributes, b)) { NSLog(@"[framegen] buffers"); return nil; }
        for (auto& t : f->_bgra) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:w height:h mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
            td.storageMode = MTLStorageModePrivate;
            t = [dev newTextureWithDescriptor:td];
        }
        f->_q = dispatch_queue_create("purplish.framegen", DISPATCH_QUEUE_SERIAL);
        VTFrameProcessor* p = [VTFrameProcessor new];
        f->_proc = p;
        __weak PUFrameGen* wf = f;
        dispatch_async(f->_q, ^{   // model load: longer than a frame (header), never on the main thread
            NSError* e = nil;
            CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
            BOOL ok = [p startSessionWithConfiguration:cfg error:&e];
            fprintf(stderr, "[framegen] VideoToolbox interpolation %dx%d: %s (%.0f ms)\n", w, h,
                    ok ? "ready" : e.description.UTF8String, (CFAbsoluteTimeGetCurrent() - t0) * 1000);
            dispatch_async(dispatch_get_main_queue(), ^{ PUFrameGen* s = wf; if (s) s->_ready = ok; });
        });
        return f;
    }
    return nil;
}

static void dispatch2(id<MTLComputeCommandEncoder> e, id<MTLComputePipelineState> p, int w, int h) {
    [e setComputePipelineState:p];
    NSUInteger tw = p.threadExecutionWidth, th = MAX(1, p.maxTotalThreadsPerThreadgroup / tw);
    [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(tw, MIN(th, (NSUInteger)8), 1)];
}

- (void)encodeIngest:(id<MTLCommandBuffer>)cb tex:(id<MTLTexture>)tex slot:(int)slot {
    YuvBuf& b = _in[slot];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setTexture:tex atIndex:0]; [e setTexture:b.y atIndex:1]; [e setTexture:b.uv atIndex:2];
    dispatch2(e, _toYuv, _w / 2, _h / 2);
    [e endEncoding];
}

- (void)interpolatePrev:(int)prevSlot cur:(int)curSlot done:(void (^)(id<MTLTexture>))done {
    if (@available(macOS 26.0, iOS 26.0, *)) {
        if (!_ready) { done(nil); return; }
        const int o = _outN;
        _outN ^= 1;
        CVPixelBufferRef pa = _in[prevSlot].pb, pc = _in[curSlot].pb, po = _out[o].pb;
        CVPixelBufferRetain(pa); CVPixelBufferRetain(pc); CVPixelBufferRetain(po);
        id<MTLTexture> oy = _out[o].y, ouv = _out[o].uv, dst = _bgra[o];
        const int64_t t = _pts += 2;
        VTFrameProcessor* p = _proc;
        id<MTLCommandQueue> mq = _mq;
        id<MTLComputePipelineState> from = _fromYuv;
        const int w = _w, h = _h;
        dispatch_async(_q, ^{
            VTFrameProcessorFrame* fa = [[VTFrameProcessorFrame alloc] initWithBuffer:pa presentationTimeStamp:CMTimeMake(t - 2, 120)];
            VTFrameProcessorFrame* fc = [[VTFrameProcessorFrame alloc] initWithBuffer:pc presentationTimeStamp:CMTimeMake(t, 120)];
            VTFrameProcessorFrame* fo = [[VTFrameProcessorFrame alloc] initWithBuffer:po presentationTimeStamp:CMTimeMake(t - 1, 120)];
            CVPixelBufferRelease(pa); CVPixelBufferRelease(pc); CVPixelBufferRelease(po);   // the frames retain them
            VTLowLatencyFrameInterpolationParameters* prm = fa && fc && fo ? [[VTLowLatencyFrameInterpolationParameters alloc]
                initWithSourceFrame:fc previousFrame:fa interpolationPhase:@[ @0.5f ] destinationFrames:@[ fo ]] : nil;
            NSError* e = nil;
            if (!prm || ![p processWithParameters:prm error:&e]) {
                static int logged = 0;
                if (logged++ < 3) fprintf(stderr, "[framegen] interpolation failed: %s\n", e ? e.description.UTF8String : "no parameters");
                dispatch_async(dispatch_get_main_queue(), ^{ done(nil); });
                return;
            }
            id<MTLCommandBuffer> cb = [mq commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setTexture:oy atIndex:0]; [enc setTexture:ouv atIndex:1]; [enc setTexture:dst atIndex:2];
            dispatch2(enc, from, w, h);
            [enc endEncoding];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
                BOOL ok = c.status == MTLCommandBufferStatusCompleted;
                dispatch_async(dispatch_get_main_queue(), ^{ done(ok ? dst : nil); });
            }];
            [cb commit];
        });
        return;
    }
    done(nil);
}
@end
