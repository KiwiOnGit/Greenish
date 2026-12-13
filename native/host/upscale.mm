#import "upscale.h"
#import "framegen.h"
#import <Metal/Metal.h>

#include <cmath>
#include <cstdlib>
#include <cstring>

// Upscale (drawable bigger than the frame): AMD FSR 1.0 in two passes, run on the gamma-encoded frame as AMD
// specifies (EASU and RCAS expect perceptual input).
//   EASU: edge-adaptive 12-tap upsample into an RGBA16F target at drawable size.
//   RCAS: robust contrast-adaptive sharpen from that target into the drawable.
// 1:1 or smaller: one bilinear pass in linear light (sRGB texture view decodes before filtering, re-encoded on
// output), so thin bright text is not darkened by gamma-space averaging.
// Port of ffx_fsr1.h (MIT, Advanced Micro Devices) to MSL with direct texel reads.
static const char* kShader = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VO { float4 pos [[position]]; float2 uv; };
vertex VO vs(uint id [[vertex_id]]) {
    float2 p = float2((id << 1) & 2, id & 2);
    VO o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;
}
struct U { float2 src; float2 dst; float sharp; };

static float3 srgbEncode(float3 l) {
    return select(1.055 * pow(l, 1.0 / 2.4) - 0.055, l * 12.92, l <= 0.0031308);
}

// Linear-light bilinear: t is the BGRA8Unorm_sRGB view, so samples arrive linear and are filtered linear.
fragment float4 fs_linear(VO in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    return float4(srgbEncode(t.sample(s, in.uv).rgb), 1.0);
}

// ---- EASU ----
static float3 tx(texture2d<float> t, int2 p, int2 m) { return t.read(uint2(clamp(p, int2(0), m))).rgb; }
static float lum(float3 c) { return c.g + 0.5 * (c.r + c.b); }

static void easuSet(thread float2& dir, thread float& len, float w,
                    float lA, float lB, float lC, float lD, float lE) {
    float dc = lD - lC, cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    float dirX = lD - lB;
    lenX = clamp(abs(dirX) / max(lenX, 1e-5), 0.0, 1.0);
    lenX *= lenX;
    float ec = lE - lC, ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    float dirY = lE - lA;
    lenY = clamp(abs(dirY) / max(lenY, 1e-5), 0.0, 1.0);
    lenY *= lenY;
    dir += float2(dirX, dirY) * w;
    len += (lenX + lenY) * w;
}

static void easuTap(thread float3& aC, thread float& aW, float2 off, float2 dir, float2 len2,
                    float lob, float clp, float3 c) {
    float2 v = float2(dot(off, dir), dot(off, float2(-dir.y, dir.x))) * len2;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0, wA = lob * d2 - 1.0;
    wB *= wB; wA *= wA;
    wB = 1.5625 * wB - 0.5625;
    float w = wB * wA;
    aC += c * w; aW += w;
}

fragment float4 fs_easu(VO in [[stage_in]], texture2d<float> t [[texture(0)]], constant U& u [[buffer(0)]]) {
    float2 scale = u.src / u.dst;
    float2 pp = floor(in.pos.xy) * scale + (0.5 * scale - 0.5);   // output pixel centre in input texel space
    float2 fp = floor(pp);
    pp -= fp;
    int2 f0 = int2(fp), m = int2(u.src) - 1;
    //    b c
    //  e f g h
    //  i j k l
    //    n o
    float3 bC = tx(t, f0 + int2(0, -1), m), cC = tx(t, f0 + int2(1, -1), m);
    float3 eC = tx(t, f0 + int2(-1, 0), m), fC = tx(t, f0, m);
    float3 gC = tx(t, f0 + int2(1, 0), m),  hC = tx(t, f0 + int2(2, 0), m);
    float3 iC = tx(t, f0 + int2(-1, 1), m), jC = tx(t, f0 + int2(0, 1), m);
    float3 kC = tx(t, f0 + int2(1, 1), m),  lC = tx(t, f0 + int2(2, 1), m);
    float3 nC = tx(t, f0 + int2(0, 2), m),  oC = tx(t, f0 + int2(1, 2), m);
    float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);
    float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);

    float2 dir = 0.0; float len = 0.0;
    easuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    easuSet(dir, len, pp.x * (1.0 - pp.y),         cL, fL, gL, hL, kL);
    easuSet(dir, len, (1.0 - pp.x) * pp.y,         fL, iL, jL, kL, nL);
    easuSet(dir, len, pp.x * pp.y,                 gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0 / 32768.0);
    dirR = zro ? 1.0 : rsqrt(dirR);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;
    len = len * 0.5; len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;

    float3 aC = 0.0; float aW = 0.0;
    easuTap(aC, aW, float2( 0, -1) - pp, dir, len2, lob, clp, bC);
    easuTap(aC, aW, float2( 1, -1) - pp, dir, len2, lob, clp, cC);
    easuTap(aC, aW, float2(-1,  1) - pp, dir, len2, lob, clp, iC);
    easuTap(aC, aW, float2( 0,  1) - pp, dir, len2, lob, clp, jC);
    easuTap(aC, aW, float2( 0,  0) - pp, dir, len2, lob, clp, fC);
    easuTap(aC, aW, float2(-1,  0) - pp, dir, len2, lob, clp, eC);
    easuTap(aC, aW, float2( 1,  1) - pp, dir, len2, lob, clp, kC);
    easuTap(aC, aW, float2( 2,  1) - pp, dir, len2, lob, clp, lC);
    easuTap(aC, aW, float2( 2,  0) - pp, dir, len2, lob, clp, hC);
    easuTap(aC, aW, float2( 1,  0) - pp, dir, len2, lob, clp, gC);
    easuTap(aC, aW, float2( 1,  2) - pp, dir, len2, lob, clp, oC);
    easuTap(aC, aW, float2( 0,  2) - pp, dir, len2, lob, clp, nC);
    float3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));
    return float4(clamp(aC / aW, mn, mx), 1.0);
}

// ---- RCAS ----
fragment float4 fs_rcas(VO in [[stage_in]], texture2d<float> t [[texture(0)]], constant U& u [[buffer(0)]]) {
    int2 p = int2(in.pos.xy), m = int2(u.dst) - 1;
    //    b
    //  d e f
    //    h
    float3 b = tx(t, p + int2(0, -1), m), d = tx(t, p + int2(-1, 0), m), e = tx(t, p, m);
    float3 f = tx(t, p + int2(1, 0), m),  h = tx(t, p + int2(0, 1), m);
    float3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    float3 hitMin = mn4 / (4.0 * mx4 + 1e-5);
    float3 hitMax = (1.0 - mx4) / (4.0 * mn4 - 4.0 - 1e-5);
    float3 lobeRGB = max(-hitMin, hitMax);
    const float limit = 0.25 - 1.0 / 16.0;
    float lobe = max(-limit, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * u.sharp;
    float3 c = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    return float4(clamp(c, 0.0, 1.0), 1.0);
}
)MSL";

struct PUUniforms { float src[2]; float dst[2]; float sharp; };

static constexpr int kRing = 5;       // frame slots: a command buffer reads up to two (frame generation: prev + cur)
static constexpr int kInflight = 3;   // command buffers in flight; kRing >= kInflight + 2 keeps written slots unread

// Settings > Graphics (purplish_set_upscale): kept here so a call before the view exists still applies.
static int g_mode = 1;
static float g_stops = 0.2f;
static __weak PUUpscaler* g_live = nil;

@implementation PUUpscaler {
    id<MTLDevice> _dev;
    id<MTLCommandQueue> _q;
    id<MTLRenderPipelineState> _easu, _rcas, _lin;
    CAMetalLayer* _ml;
    id<MTLTexture> _tex[kRing], _srgb[kRing];   // frame ring + its sRGB views (linear-light sampling)
    id<MTLTexture> _mid;                        // EASU output, drawable size
    int _cur, _w, _h;   // _cur: ring slot of the last uploaded frame (-1: none yet)
    dispatch_semaphore_t _inflight;
    float _sharp;
    int _mode;
    // Experimental frame generation (framegen.h): while a paced game is in front, each new frame first shows the
    // generated frame between it and the last one, then itself half a frame interval later.
    PUFrameGen* _fg;
    BOOL _fgHave;                // the last frame went into _fg too
    BOOL _fgBusy;                // a generated frame is being made
    uint64_t _fgRealGen;         // _gen of the last real frame shown after its delay (a later generated one is dropped)
    int _fgFails;
    double _lastT, _gap;         // CACurrentMediaTime of the last frame; gap before this one
    uint64_t _gen;               // bumped per frame: a deferred present of an older frame is dropped
    int _fgShown, _fgFrames;     // run.log line every 5 s while on: generated frames shown / frames of the paced game
    double _fgLogT;
}

extern "C" uint64_t purplish_paced_present_age_ns();   // gfx/clcd.cpp

// PURPLISH_FRAMEGEN=1 (Settings > Graphics > 120 Hz > Frame Generation), read once a second: env changes apply
// at the next iOS start in the app, but the upscaler lives on.
static bool framegenWanted() {
    static double next = 0;
    static bool on = false;
    double t = CACurrentMediaTime();
    if (t >= next) {
        next = t + 1;
        const char* e = getenv("PURPLISH_FRAMEGEN");
        on = e && atoi(e) != 0;
    }
    return on;
}

static id<MTLRenderPipelineState> makePipe(id<MTLDevice> dev, id<MTLLibrary> lib, NSString* fs, MTLPixelFormat pf) {
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"];
    pd.fragmentFunction = [lib newFunctionWithName:fs];
    pd.colorAttachments[0].pixelFormat = pf;
    NSError* err = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!p) NSLog(@"[upscale] pipeline %@: %@", fs, err);
    return p;
}

+ (instancetype)make {
    const char* e = getenv("PURPLISH_UPSCALE");
    if (e && !strcmp(e, "0")) return nil;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) return nil;
    NSError* err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShader) options:nil error:&err];
    if (!lib) { NSLog(@"[upscale] shader: %@", err); return nil; }
    PUUpscaler* u = [PUUpscaler new];
    u->_easu = makePipe(dev, lib, @"fs_easu", MTLPixelFormatRGBA16Float);
    u->_rcas = makePipe(dev, lib, @"fs_rcas", MTLPixelFormatBGRA8Unorm);
    u->_lin = makePipe(dev, lib, @"fs_linear", MTLPixelFormatBGRA8Unorm);
    if (!u->_easu || !u->_rcas || !u->_lin) return nil;
    u->_dev = dev;
    u->_q = [dev newCommandQueue];
    u->_cur = -1;
    u->_inflight = dispatch_semaphore_create(kInflight);
    u->_mode = g_mode;
    u->_sharp = exp2f(-g_stops);
    CAMetalLayer* ml = [CAMetalLayer layer];
    ml.device = dev;
    ml.pixelFormat = MTLPixelFormatBGRA8Unorm;
    ml.framebufferOnly = YES;
    ml.opaque = YES;
    ml.maximumDrawableCount = 3;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);   // match the sRGB-tagged CGImage path
    ml.colorspace = cs;
    CGColorSpaceRelease(cs);
    ml.actions = @{ @"bounds": [NSNull null], @"position": [NSNull null], @"frame": [NSNull null],
                    @"contents": [NSNull null] };
    u->_ml = ml;
    g_live = u;
    return u;
}

- (void)setMode:(int)mode stops:(float)stops {
    _mode = mode;
    _sharp = exp2f(-stops);
    if (_cur >= 0) [self encode];
}

- (CALayer*)layer { return _ml; }

- (void)setSize:(CGSize)pts scale:(CGFloat)scale {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _ml.frame = CGRectMake(0, 0, pts.width, pts.height);
    _ml.contentsScale = scale;
    CGSize px = CGSizeMake(MAX(1, round(pts.width * scale)), MAX(1, round(pts.height * scale)));
    BOOL changed = !CGSizeEqualToSize(px, _ml.drawableSize);
    _ml.drawableSize = px;
    [CATransaction commit];
    if (changed && _cur >= 0) [self encode];   // a still screen sends no new frame: redraw at the new size
}

- (BOOL)draw:(const uint32_t*)px width:(int)w height:(int)h {
    // Wait for a free ring slot (at most kInflight command buffers in flight, each reading the newest two slots at
    // most, so the slot written next is never read).
    if (dispatch_semaphore_wait(_inflight, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC))) return NO;
    const double now = CACurrentMediaTime();
    _gap = _lastT > 0 ? now - _lastT : 1;
    _lastT = now;
    _gen++;
    // Frame generation: wanted, and a paced game (60 Hz GL app under 120 Hz) presented in the last 100 ms.
    const bool gen = framegenWanted() && purplish_paced_present_age_ns() < 100000000ull && _fgFails < 30;
    if (gen && (!_fg || _fg.width != w || _fg.height != h)) {
        _fg = [PUFrameGen makeWithDevice:_dev width:w height:h slots:kRing];   // model loads in the background
        _fgHave = NO;
        if (!_fg) _fgFails = 30;   // unsupported: stop trying
    }
    const int prev = _cur;
    int slot = (_cur + 1) % kRing;
    if (!_tex[slot] || w != _w || h != _h) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeShared;   // both apps are Apple silicon (unified memory)
        if (w != _w || h != _h) for (int i = 0; i < kRing; i++) { _tex[i] = nil; _srgb[i] = nil; }
        _tex[slot] = [_dev newTextureWithDescriptor:td];
        _srgb[slot] = [_tex[slot] newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
        _w = w; _h = h;
    }
    [_tex[slot] replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)w * 4];
    _cur = slot;
    if (!gen || !_fg || prev < 0 || !_tex[prev]) {
        _fgHave = NO;
        return [self encodeHolding];
    }
    // Every frame of the paced game goes into the generator's YUV slots; the generated frame is made only when the
    // last frame went in too, the model is free, and the gap fits a 30-90 fps game frame.
    id<MTLCommandBuffer> cb = [_q commandBuffer];
    [_fg encodeIngest:cb tex:_tex[slot] slot:slot];
    const BOOL make = _fgHave && _fg.ready && !_fgBusy && _gap >= 0.011 && _gap <= 0.034;
    _fgHave = YES;
    _fgFrames++;
    if (now - _fgLogT >= 5) {
        if (_fgLogT > 0)
            fprintf(stderr, "[framegen] %dx%d: %d of %d frames got a generated frame before them\n", w, h, _fgShown, _fgFrames);
        _fgLogT = now; _fgShown = 0; _fgFrames = 0;
    }
    if (!make) return [self encodeHolding:cb src:_tex[_cur] srgb:_srgb[_cur]];
    // Generated frame as soon as the model has it, the real frame half a gap after it arrived: at most ~8 ms later
    // than without frame generation. A generated frame that comes after that point is dropped.
    _fgBusy = YES;
    const uint64_t g = _gen;
    const int pv = prev;
    const double due = now + _gap * 0.5;
    __weak PUUpscaler* ws = self;
    PUFrameGen* fg = _fg;
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [fg interpolatePrev:pv cur:slot done:^(id<MTLTexture> out) {
                PUUpscaler* s = ws;
                if (!s) return;
                s->_fgBusy = NO;
                if (!out) { if (++s->_fgFails == 30) NSLog(@"[framegen] off: interpolation keeps failing"); return; }
                s->_fgFails = 0;
                if (s->_gen != g || s->_fgRealGen == g || CACurrentMediaTime() > due - 0.002) return;
                if (dispatch_semaphore_wait(s->_inflight, DISPATCH_TIME_NOW)) return;
                if ([s encodeHolding:nil src:out srgb:[out newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB]])
                    s->_fgShown++;
            }];
        });
    }];
    [cb commit];
    dispatch_semaphore_signal(_inflight);   // nothing presented now
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(_gap * 0.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        PUUpscaler* s = ws;
        if (!s || s->_gen != g) return;
        s->_fgRealGen = g;
        [s encode];
    });
    return YES;
}

- (BOOL)encode {
    if (dispatch_semaphore_wait(_inflight, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC))) return NO;
    return [self encodeHolding];
}

- (BOOL)encodeHolding {
    return [self encodeHolding:nil src:_cur >= 0 ? _tex[_cur] : nil srgb:_cur >= 0 ? _srgb[_cur] : nil];
}

static void pass(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> pipe, id<MTLTexture> src,
                 const PUUniforms& un) {
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pipe];
    [enc setFragmentTexture:src atIndex:0];
    [enc setFragmentBytes:&un length:sizeof un atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

// Caller holds one _inflight count; released when the GPU is done (or now, on failure). cb: work already encoded
// (frame generation) that this present follows, or nil.
- (BOOL)encodeHolding:(id<MTLCommandBuffer>)cb src:(id<MTLTexture>)src srgb:(id<MTLTexture>)srgb {
    CGSize ds = _ml.drawableSize;
    id<CAMetalDrawable> d = (src && ds.width >= 1 && ds.height >= 1) ? [_ml nextDrawable] : nil;
    if (!d) {
        if (cb) [cb commit];   // keep the frame generator's history work
        dispatch_semaphore_signal(_inflight);
        return NO;
    }
    int dw = (int)d.texture.width, dh = (int)d.texture.height;
    PUUniforms un = { { (float)_w, (float)_h }, { (float)dw, (float)dh }, _sharp };
    if (!cb) cb = [_q commandBuffer];
    if (_mode == 1 && (dw > _w * 1.02 || dh > _h * 1.02)) {
        if (!_mid || (int)_mid.width != dw || (int)_mid.height != dh) {
            // One target for all frames in flight: the queue runs command buffers in order and Metal tracks the hazard.
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                          width:dw height:dh mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            _mid = [_dev newTextureWithDescriptor:td];
        }
        pass(cb, _mid, _easu, src, un);
        pass(cb, d.texture, _rcas, _mid, un);
    } else {
        _mid = nil;
        pass(cb, d.texture, _lin, srgb, un);
    }
    dispatch_semaphore_t sem = _inflight;
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(sem); }];
    [cb presentDrawable:d];
    [cb commit];
    return YES;
}
@end

extern "C" void purplish_set_upscale(int mode, float stops) {
    g_mode = mode;
    g_stops = stops;
    PUUpscaler* u = g_live;
    if (u) [u setMode:mode stops:stops];
}
