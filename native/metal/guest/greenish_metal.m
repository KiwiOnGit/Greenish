// Guest arm64 Metal plugin bundle (/System/Library/Extensions/GreenishMetal.bundle/GreenishMetal).
// Loaded automatically by iOS 13 Metal.framework via AGXAccelerator's MetalPluginName/MetalPluginClassName.
// Traps all Metal calls via `svc #0x4d54` (cpu::kSvcMetal) to the host Apple Silicon Metal GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "../metal_proto.h"

static inline void mtl_trap(MtlCall* c) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)c;
    __asm__ volatile("svc #0x4d54" : : "r"(x0) : "memory");
}

static void mtl_log_str(const char *s) {
    if (!s) return;
    MtlCall c = { kMtlOpLog, 0 };
    c.a[0] = (uint64_t)(uintptr_t)s;
    c.a[1] = strlen(s);
    mtl_trap(&c);
}

// ============================================================================
// MTLFunctionConstantValues swizzle (captures constants for host specialization)
// ============================================================================
static char kFcvAssocKey = 0;

static size_t mtl_data_type_size(MTLDataType t) {
    switch (t) {
    case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
    case MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2:
    case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
    case MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3: return 3;
    case MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4:
    case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2:
    case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
    case MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3: return 6;
    case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4:
    case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2: return 8;
    case MTLDataTypeInt3: case MTLDataTypeUInt3: case MTLDataTypeFloat3: return 12;
    case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeFloat4:
    case MTLDataTypeFloat2x2: return 16;
    case MTLDataTypeFloat3x3: return 48;
    case MTLDataTypeFloat4x4: return 64;
    default: return 4;
    }
}

static NSMutableArray* fcv_list(id obj, BOOL create) {
    if (!obj) return nil;
    NSMutableArray* arr = objc_getAssociatedObject(obj, &kFcvAssocKey);
    if (!arr && create) {
        arr = [NSMutableArray array];
        objc_setAssociatedObject(obj, &kFcvAssocKey, arr, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return arr;
}

static void (*orig_fcv_setAtIndex)(id, SEL, const void*, MTLDataType, NSUInteger);
static void swiz_fcv_setAtIndex(id self, SEL _cmd, const void* value, MTLDataType type, NSUInteger index) {
    if (orig_fcv_setAtIndex) orig_fcv_setAtIndex(self, _cmd, value, type, index);
    if (value) {
        MtlFuncConst fc; memset(&fc, 0, sizeof(fc));
        fc.index = (uint32_t)index;
        fc.dataType = (uint32_t)type;
        size_t sz = mtl_data_type_size(type);
        if (sz > sizeof(fc.data)) sz = sizeof(fc.data);
        fc.size = (uint32_t)sz;
        memcpy(fc.data, value, sz);
        [fcv_list(self, YES) addObject:[NSData dataWithBytes:&fc length:sizeof(fc)]];
    }
}

static void (*orig_fcv_setWithRange)(id, SEL, const void*, MTLDataType, NSRange);
static void swiz_fcv_setWithRange(id self, SEL _cmd, const void* values, MTLDataType type, NSRange range) {
    if (orig_fcv_setWithRange) orig_fcv_setWithRange(self, _cmd, values, type, range);
    if (values && range.length) {
        size_t sz = mtl_data_type_size(type);
        const uint8_t* p = (const uint8_t*)values;
        NSMutableArray* arr = fcv_list(self, YES);
        for (NSUInteger i = 0; i < range.length; i++) {
            MtlFuncConst fc; memset(&fc, 0, sizeof(fc));
            fc.index = (uint32_t)(range.location + i);
            fc.dataType = (uint32_t)type;
            size_t cp = sz > sizeof(fc.data) ? sizeof(fc.data) : sz;
            fc.size = (uint32_t)cp;
            memcpy(fc.data, p + i * sz, cp);
            [arr addObject:[NSData dataWithBytes:&fc length:sizeof(fc)]];
        }
    }
}

static void (*orig_fcv_setWithName)(id, SEL, const void*, MTLDataType, NSString*);
static void swiz_fcv_setWithName(id self, SEL _cmd, const void* value, MTLDataType type, NSString* name) {
    if (orig_fcv_setWithName) orig_fcv_setWithName(self, _cmd, value, type, name);
    if (value && name) {
        MtlFuncConst fc; memset(&fc, 0, sizeof(fc));
        fc.dataType = (uint32_t)type;
        size_t sz = mtl_data_type_size(type);
        if (sz > sizeof(fc.data)) sz = sizeof(fc.data);
        fc.size = (uint32_t)sz;
        memcpy(fc.data, value, sz);
        const char* s = [name UTF8String];
        if (s) strncpy(fc.name, s, sizeof(fc.name) - 1);
        [fcv_list(self, YES) addObject:[NSData dataWithBytes:&fc length:sizeof(fc)]];
    }
}

static void (*orig_fcv_reset)(id, SEL);
static void swiz_fcv_reset(id self, SEL _cmd) {
    if (orig_fcv_reset) orig_fcv_reset(self, _cmd);
    [fcv_list(self, NO) removeAllObjects];
}

static id (*orig_fcv_copy)(id, SEL, NSZone*);
static id swiz_fcv_copy(id self, SEL _cmd, NSZone* zone) {
    id cp = orig_fcv_copy ? orig_fcv_copy(self, _cmd, zone) : nil;
    NSMutableArray* src = fcv_list(self, NO);
    if (cp && src && src.count) {
        objc_setAssociatedObject(cp, &kFcvAssocKey, [[src mutableCopy] autorelease], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return cp;
}

static void install_fcv_swizzles(void) {
    Class c = objc_getClass("MTLFunctionConstantValuesInternal");
    if (!c) c = [MTLFunctionConstantValues class];
    if (!c) return;
    Method m;
    if ((m = class_getInstanceMethod(c, @selector(setConstantValue:type:atIndex:))))
        orig_fcv_setAtIndex = (void*)method_setImplementation(m, (IMP)swiz_fcv_setAtIndex);
    if ((m = class_getInstanceMethod(c, @selector(setConstantValues:type:withRange:))))
        orig_fcv_setWithRange = (void*)method_setImplementation(m, (IMP)swiz_fcv_setWithRange);
    if ((m = class_getInstanceMethod(c, @selector(setConstantValue:type:withName:))))
        orig_fcv_setWithName = (void*)method_setImplementation(m, (IMP)swiz_fcv_setWithName);
    if ((m = class_getInstanceMethod(c, @selector(reset))))
        orig_fcv_reset = (void*)method_setImplementation(m, (IMP)swiz_fcv_reset);
    if ((m = class_getInstanceMethod(c, @selector(copyWithZone:))))
        orig_fcv_copy = (void*)method_setImplementation(m, (IMP)swiz_fcv_copy);
}

static uint32_t iosurface_get_id(IOSurfaceRef surf) {
    if (!surf) return 0;
    typedef uint32_t (*Fn)(IOSurfaceRef);
    static Fn fn = NULL;
    static int resolved = 0;
    if (!resolved) {
        fn = (Fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetID");
        resolved = 1;
    }
    return fn ? fn(surf) : 0;
}

static void mtl_release_handle(uint32_t h) {
    if (!h) return;
    MtlCall c = { kMtlOpRelease, h };
    mtl_trap(&c);
}

// Forward declarations
@class GreenishMTLDevice, GreenishMTLCommandQueue, GreenishMTLCommandBuffer;
@class GreenishMTLBuffer, GreenishMTLTexture, GreenishMTLSamplerState, GreenishMTLDepthStencilState;
@class GreenishMTLLibrary, GreenishMTLFunction, GreenishMTLRenderPipelineState, GreenishMTLComputePipelineState;
@class GreenishMTLRenderCommandEncoder, GreenishMTLBlitCommandEncoder, GreenishMTLComputeCommandEncoder;
@class GreenishMTLFence, GreenishMTLEvent;

// ============================================================================
// Base object with host handle
// ============================================================================
@interface GreenishMTLObject : NSObject {
@public
    uint32_t _handle;
    id _device;
    NSString* _label;
}
@property (copy) NSString* label;
@property (readonly) id<MTLDevice> device;
- (instancetype)initWithHandle:(uint32_t)h device:(id)dev;
@end

static NSMethodSignature* mtl_fallback_sig(id self, SEL aSelector) {
    const char* name = sel_getName(aSelector);
    char buf[256];
    snprintf(buf, sizeof(buf), "UNRECOGNIZED -[%s %s]", object_getClassName(self), name ? name : "?");
    mtl_log_str(buf);
    int nargs = 0;
    if (name) for (const char* p = name; *p; p++) if (*p == ':') nargs++;
    if (nargs > 12) nargs = 12;
    char sig[32];
    sig[0] = 'q'; sig[1] = '@'; sig[2] = ':';
    for (int i = 0; i < nargs; i++) sig[3 + i] = 'q';
    sig[3 + nargs] = '\0';
    return [NSMethodSignature signatureWithObjCTypes:sig];
}

@implementation GreenishMTLObject
@synthesize label = _label;
- (NSMethodSignature*)methodSignatureForSelector:(SEL)aSelector {
    NSMethodSignature* s = [super methodSignatureForSelector:aSelector];
    return s ? s : mtl_fallback_sig(self, aSelector);
}
- (void)forwardInvocation:(NSInvocation*)inv {
    int64_t zero = 0;
    if (inv.methodSignature.methodReturnLength > 0) [inv setReturnValue:&zero];
}
- (void)doesNotRecognizeSelector:(SEL)aSelector {
    char buf[256];
    snprintf(buf, sizeof(buf), "UNRECOGNIZED -[%s %s]", object_getClassName(self), sel_getName(aSelector));
    mtl_log_str(buf);
    [super doesNotRecognizeSelector:aSelector];
}
- (id<MTLDevice>)device { return _device; }
- (instancetype)initWithHandle:(uint32_t)h device:(id)dev {
    if ((self = [super init])) {
        _handle = h;
        _device = [dev retain];
    }
    return self;
}
- (void)dealloc {
    mtl_release_handle(_handle);
    [_device release];
    [_label release];
    [super dealloc];
}
@end

// ============================================================================
// Buffer
// ============================================================================
@interface GreenishMTLBuffer : GreenishMTLObject <MTLBuffer> {
@public
    void* _backing;
    NSUInteger _length;
    MTLResourceOptions _options;
    BOOL _ownsBacking;
    void (^_deallocator)(void*, NSUInteger);
}
@end

@implementation GreenishMTLBuffer
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len bytes:(const void*)bytes options:(MTLResourceOptions)opts {
    NSUInteger allocLen = len ? len : 16;
    void* mem = calloc(1, allocLen);
    if (!mem) return nil;
    if (bytes && len) memcpy(mem, bytes, len);
    MtlCall c = { kMtlOpNewBuffer, 0, { allocLen, (uint64_t)opts, (uint64_t)(uintptr_t)mem } };
    mtl_trap(&c);
    if (c.err || !c.ret) { free(mem); return nil; }
    if ((self = [super initWithHandle:(uint32_t)c.ret device:dev])) {
        _backing = mem;
        _length = len;
        _options = opts;
        _ownsBacking = YES;
    } else {
        free(mem);
    }
    return self;
}
- (instancetype)initNoCopyWithDevice:(id)dev bytes:(void*)bytes length:(NSUInteger)len options:(MTLResourceOptions)opts deallocator:(void(^)(void*, NSUInteger))dealloc {
    if (!bytes) return [self initWithDevice:dev length:len bytes:NULL options:opts];
    NSUInteger allocLen = len ? len : 16;
    MtlCall c = { kMtlOpNewBuffer, 0, { allocLen, (uint64_t)opts, (uint64_t)(uintptr_t)bytes } };
    mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    if ((self = [super initWithHandle:(uint32_t)c.ret device:dev])) {
        _backing = bytes;
        _length = len;
        _options = opts;
        _ownsBacking = NO;
        if (dealloc) _deallocator = [dealloc copy];
    }
    return self;
}
- (void)dealloc {
    if (_backing) {
        if (_ownsBacking) free(_backing);
        else if (_deallocator) _deallocator(_backing, _length);
        _backing = NULL;
    }
    if (_deallocator) { [_deallocator release]; _deallocator = nil; }
    [super dealloc];
}
- (void)syncToHost {
    if (!_backing || !_length) return;
    MtlCall c = { kMtlOpBufferSyncToHost, _handle, { (uint64_t)(uintptr_t)_backing, 0, _length } };
    mtl_trap(&c);
}
- (void)syncFromHost {
    if (!_backing || !_length) return;
    MtlCall c = { kMtlOpBufferSyncFromHost, _handle, { (uint64_t)(uintptr_t)_backing, 0, _length } };
    mtl_trap(&c);
}
- (void*)contents { return _backing; }
- (NSUInteger)length { return _length; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_options & 0xf); }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options >> 4) & 0xf); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _length; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (void)didModifyRange:(NSRange)range { [self syncToHost]; }
- (void)addDebugMarker:(NSString*)marker range:(NSRange)range {}
- (void)removeAllDebugMarkers {}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    id<MTLTexture> tex = [(id<MTLDevice>)_device newTextureWithDescriptor:desc];
    if (tex && _backing && desc.width && desc.height) {
        NSUInteger rowBytes = bpr ? bpr : (desc.width * 4);
        [tex replaceRegion:MTLRegionMake2D(0, 0, desc.width, desc.height)
               mipmapLevel:0
                 withBytes:(const uint8_t*)_backing + offset
               bytesPerRow:rowBytes];
    }
    return tex;
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor*)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    (void)bpi;
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bpr];
}
@end

// ============================================================================
// Texture
// ============================================================================
@interface GreenishMTLTexture : GreenishMTLObject <MTLTexture> {
@public
    MTLTextureType _textureType;
    MTLPixelFormat _pixelFormat;
    NSUInteger _width, _height, _depth, _mipmapLevelCount, _sampleCount, _arrayLength;
    MTLTextureUsage _usage;
    MTLStorageMode _storageMode;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
}
@end

@implementation GreenishMTLTexture
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor*)d iosurface:(IOSurfaceRef)surf plane:(NSUInteger)plane {
    MtlTexDesc td = {
        (uint32_t)d.textureType, (uint32_t)d.pixelFormat,
        (uint32_t)d.width, (uint32_t)d.height, (uint32_t)d.depth,
        (uint32_t)d.mipmapLevelCount, (uint32_t)d.sampleCount, (uint32_t)d.arrayLength,
        (uint32_t)d.usage, (uint32_t)d.storageMode, (uint32_t)d.cpuCacheMode, 0
    };
    uint32_t sid = iosurface_get_id(surf);
    MtlCall c = { kMtlOpNewTexture, 0, { (uint64_t)(uintptr_t)&td, sid, (uint64_t)plane } };
    mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    if ((self = [super initWithHandle:(uint32_t)c.ret device:dev])) {
        _textureType = d.textureType;
        _pixelFormat = d.pixelFormat;
        _width = d.width; _height = d.height; _depth = d.depth;
        _mipmapLevelCount = d.mipmapLevelCount;
        _sampleCount = d.sampleCount;
        _arrayLength = d.arrayLength;
        _usage = d.usage;
        _storageMode = d.storageMode;
        _iosurface = surf;
        if (_iosurface) CFRetain(_iosurface);
        _iosurfacePlane = plane;
    }
    return self;
}
- (void)dealloc {
    if (_iosurface) CFRelease(_iosurface);
    [super dealloc];
}
- (MTLTextureType)textureType { return _textureType; }
- (MTLPixelFormat)pixelFormat { return _pixelFormat; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _mipmapLevelCount; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return (MTLResourceOptions)(_storageMode << 4); }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isShareable { return _iosurface != NULL; }
- (MTLTextureSwizzleChannels)swizzle { return MTLTextureSwizzleChannelsDefault; }
- (unsigned int)swizzleKey { return (5u << 24) | (4u << 16) | (3u << 8) | 2u; }
- (NSUInteger)rotation { return 0; }
- (BOOL)isCompressed { return NO; }
- (NSUInteger)compressionFootprint { return 0; }
- (BOOL)isDrawable { return NO; }
- (NSUInteger)numFaces { return (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? 6 : 1; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (BOOL)isSparse { return NO; }
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle {
    (void)swizzle;
    return [self newTextureViewWithPixelFormat:pf textureType:tt levels:levels slices:slices];
}
- (BOOL)allowGPUOptimizedContents { return YES; }
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
- (id<MTLResource>)rootResource { return nil; }
- (id<MTLTexture>)parentTexture { return nil; }
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (id<MTLBuffer>)buffer { return nil; }
- (NSUInteger)bufferOffset { return 0; }
- (NSUInteger)bufferBytesPerRow { return 0; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize {
    NSUInteger sz = _width * _height * 4;
    NSUInteger minBlk = ((_width + 3) / 4) * ((_height + 3) / 4) * 16;
    return sz > minBlk ? sz : minBlk;
}
- (NSUInteger)size { return [self allocatedSize]; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void*)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    MtlRegionDesc r = { (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
                        (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth,
                        (uint32_t)level, (uint32_t)slice };
    MtlCall c = { kMtlOpTexReplaceRegion, _handle, { (uint64_t)(uintptr_t)&r, (uint64_t)(uintptr_t)bytes, bpr, bpi } };
    mtl_trap(&c);
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void*)bytes bytesPerRow:(NSUInteger)bpr {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:0];
}
- (void)getBytes:(void*)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    MtlRegionDesc r = { (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
                        (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth,
                        (uint32_t)level, (uint32_t)slice };
    MtlCall c = { kMtlOpTexGetBytes, _handle, { (uint64_t)(uintptr_t)&r, (uint64_t)(uintptr_t)bytes, bpr, bpi } };
    mtl_trap(&c);
}
- (void)getBytes:(void*)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:bytes bytesPerRow:bpr bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt levels:(NSRange)levels slices:(NSRange)slices {
    MtlTexViewDesc d = { (uint32_t)pf, (uint32_t)tt, (uint32_t)levels.location, (uint32_t)levels.length, (uint32_t)slices.location, (uint32_t)slices.length };
    MtlCall c = { kMtlOpNewTextureView, _handle, { (uint64_t)(uintptr_t)&d } };
    mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    GreenishMTLTexture* t = [[GreenishMTLTexture alloc] initWithHandle:(uint32_t)c.ret device:_device];
    t->_textureType = tt; t->_pixelFormat = pf;
    t->_width = _width; t->_height = _height; t->_depth = _depth;
    t->_mipmapLevelCount = levels.length; t->_sampleCount = _sampleCount; t->_arrayLength = slices.length;
    t->_usage = _usage; t->_storageMode = _storageMode;
    return t;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf {
    return [self newTextureViewWithPixelFormat:pf textureType:_textureType levels:NSMakeRange(0, _mipmapLevelCount) slices:NSMakeRange(0, _arrayLength)];
}
@end

// ============================================================================
// Sampler, DepthStencil, Library, Function, Pipelines, Fence, Event
// ============================================================================
@interface GreenishMTLTextureLayout : NSObject {
@public
    NSUInteger _width, _height, _depth, _blockW, _blockH, _bpe, _size;
}
@end
@implementation GreenishMTLTextureLayout
- (instancetype)initWithDescriptor:(MTLTextureDescriptor*)desc {
    if ((self = [super init])) {
        _width = desc.width ? desc.width : 1;
        _height = desc.height ? desc.height : 1;
        _depth = desc.depth ? desc.depth : 1;
        MTLPixelFormat pf = desc.pixelFormat;
        _blockW = 1; _blockH = 1; _bpe = 4;
        if (pf >= 186 && pf <= 236) {
            int k = (int)((pf - 186) % 18);
            static const uint8_t kW[18] = {4,5,5,6,6,1,8,8,8,10,10,10,10,12,12,1,1,1};
            static const uint8_t kH[18] = {4,4,5,5,6,1,5,6,8,5,6,8,10,10,12,1,1,1};
            _blockW = kW[k]; _blockH = kH[k]; _bpe = 16;
        } else if (pf == 115 || pf == 113 || pf == 114) {
            _bpe = 8;
        } else if (pf == 125 || pf == 123 || pf == 124) {
            _bpe = 16;
        } else if (pf == 10 || pf == 12 || pf == 13 || pf == 14) {
            _bpe = 1;
        } else if (pf == 20 || pf == 22 || pf == 25 || pf == 30 || pf == 32 || pf == 40 || pf == 41 || pf == 42 || pf == 43) {
            _bpe = 2;
        }
        NSUInteger bw = (_width + _blockW - 1) / _blockW;
        NSUInteger bh = (_height + _blockH - 1) / _blockH;
        _size = bw * bh * _bpe * _depth;
        if (_size < 64) _size = 64;
    }
    return self;
}
- (NSUInteger)size { return _size; }
- (NSUInteger)alignment { return 64; }
- (NSUInteger)watermark { return 0; }
- (MTLSize)copyGranularity { return MTLSizeMake(_blockW, _blockH, 1); }
- (void)initializeTextureMemory:(void*)textureMemory {
    if (textureMemory && _size) memset(textureMemory, 0, _size);
}
- (void)finalizeTextureMemory:(void*)textureMemory { (void)textureMemory; }
- (void)copyFromTextureMemory:(const void*)textureMemory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region toLinearBytes:(void*)dst linearOffset:(NSUInteger)dstOffset linearBytesPerRow:(NSUInteger)dstBpr linearBytesPerImage:(NSUInteger)dstBpi {
    (void)slice; (void)level; (void)dstBpi;
    if (!textureMemory || !dst) return;
    NSUInteger w = region.size.width ? region.size.width : _width;
    NSUInteger h = region.size.height ? region.size.height : _height;
    NSUInteger cols = (w + _blockW - 1) / _blockW;
    NSUInteger rows = (h + _blockH - 1) / _blockH;
    NSUInteger srcBpr = ((_width + _blockW - 1) / _blockW) * _bpe;
    NSUInteger rowBytes = cols * _bpe;
    if (!dstBpr) dstBpr = rowBytes;
    const uint8_t* sp = (const uint8_t*)textureMemory;
    uint8_t* dp = (uint8_t*)dst + dstOffset;
    NSUInteger cp = rowBytes < dstBpr ? rowBytes : dstBpr;
    for (NSUInteger y = 0; y < rows; y++) memcpy(dp + y * dstBpr, sp + y * srcBpr, cp);
}
- (void)copyFromLinearBytes:(const void*)src linearOffset:(NSUInteger)srcOffset linearBytesPerRow:(NSUInteger)srcBpr linearBytesPerImage:(NSUInteger)srcBpi toTextureMemory:(void*)textureMemory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region {
    (void)slice; (void)level; (void)srcBpi;
    if (!src || !textureMemory) return;
    NSUInteger w = region.size.width ? region.size.width : _width;
    NSUInteger h = region.size.height ? region.size.height : _height;
    NSUInteger cols = (w + _blockW - 1) / _blockW;
    NSUInteger rows = (h + _blockH - 1) / _blockH;
    NSUInteger dstBpr = ((_width + _blockW - 1) / _blockW) * _bpe;
    NSUInteger rowBytes = cols * _bpe;
    if (!srcBpr) srcBpr = rowBytes;
    const uint8_t* sp = (const uint8_t*)src + srcOffset;
    uint8_t* dp = (uint8_t*)textureMemory;
    NSUInteger cp = rowBytes < srcBpr ? rowBytes : srcBpr;
    for (NSUInteger y = 0; y < rows; y++) memcpy(dp + y * dstBpr, sp + y * srcBpr, cp);
}
@end

@interface GreenishMTLSamplerState : GreenishMTLObject <MTLSamplerState>
@end
@implementation GreenishMTLSamplerState
@end

@interface GreenishMTLDepthStencilState : GreenishMTLObject <MTLDepthStencilState>
@end
static pthread_mutex_t g_ds_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uintptr_t ptr; uint32_t handle; } g_ds_live[1024];
static uint32_t g_ds_count = 0;
static void ds_register(id obj, uint32_t h) {
    if (!obj) return;
    pthread_mutex_lock(&g_ds_mu);
    for (uint32_t i = 0; i < g_ds_count; i++) {
        if (g_ds_live[i].ptr == (uintptr_t)obj) { g_ds_live[i].handle = h; pthread_mutex_unlock(&g_ds_mu); return; }
    }
    if (g_ds_count < 1024) { g_ds_live[g_ds_count].ptr = (uintptr_t)obj; g_ds_live[g_ds_count].handle = h; g_ds_count++; }
    pthread_mutex_unlock(&g_ds_mu);
}
static uint32_t ds_lookup(id obj) {
    if (!obj) return 0;
    pthread_mutex_lock(&g_ds_mu);
    for (uint32_t i = 0; i < g_ds_count; i++) {
        if (g_ds_live[i].ptr == (uintptr_t)obj) { uint32_t h = g_ds_live[i].handle; pthread_mutex_unlock(&g_ds_mu); return h; }
    }
    pthread_mutex_unlock(&g_ds_mu);
    return 0;
}
@implementation GreenishMTLDepthStencilState
- (instancetype)initWithHandle:(uint32_t)h device:(id)dev {
    if ((self = [super initWithHandle:h device:dev])) ds_register(self, h);
    return self;
}
- (void)dealloc {
    pthread_mutex_lock(&g_ds_mu);
    for (uint32_t i = 0; i < g_ds_count; i++) {
        if (g_ds_live[i].ptr == (uintptr_t)self) { g_ds_live[i] = g_ds_live[--g_ds_count]; break; }
    }
    pthread_mutex_unlock(&g_ds_mu);
    [super dealloc];
}
@end

@interface GreenishMTLFence : GreenishMTLObject <MTLFence>
@end
@implementation GreenishMTLFence
@end

@interface GreenishMTLEvent : GreenishMTLObject <MTLEvent>
@end
@implementation GreenishMTLEvent
@end

@interface GreenishMTLFunction : GreenishMTLObject <MTLFunction> {
@public
    NSString* _name;
    MTLFunctionType _functionType;
}
@end
@implementation GreenishMTLFunction
- (NSString*)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (NSArray*)vertexAttributes { return @[]; }
- (NSArray*)stageInputAttributes { return @[]; }
- (NSDictionary*)functionConstantsDictionary { return @{}; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (void)dealloc { [_name release]; [super dealloc]; }
@end

@interface GreenishMTLLibrary : GreenishMTLObject <MTLLibrary>
@end
@implementation GreenishMTLLibrary
- (NSArray<NSString*>*)_fetchFunctionNames:(uint64_t)wantExtern {
    MtlCall c = { kMtlOpLibFunctionNames, _handle, { 0, 0, wantExtern } };
    mtl_trap(&c);
    if (c.err || !c.ret) return @[];
    size_t sz = (size_t)c.ret;
    char* buf = (char*)malloc(sz + 1);
    if (!buf) return @[];
    MtlCall c2 = { kMtlOpLibFunctionNames, _handle, { (uint64_t)(uintptr_t)buf, sz, wantExtern } };
    mtl_trap(&c2);
    NSMutableArray* arr = [NSMutableArray array];
    size_t off = 0;
    while (off < sz) {
        size_t l = strnlen(buf + off, sz - off);
        if (l) [arr addObject:[NSString stringWithUTF8String:buf + off]];
        off += l + 1;
    }
    free(buf);
    return arr;
}
- (NSArray<NSString*>*)functionNames {
    return [self _fetchFunctionNames:0];
}
- (NSArray<NSString*>*)externFunctionNames {
    return [self _fetchFunctionNames:1];
}
- (id<MTLFunction>)newFunctionWithName:(NSString*)name {
    const char* s = [name UTF8String];
    if (!s) return nil;
    MtlCall c = { kMtlOpNewFunctionWithName, _handle, { (uint64_t)(uintptr_t)s, 0, 0 } };
    mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    MtlCall ct = { kMtlOpFunctionType, (uint32_t)c.ret };
    mtl_trap(&ct);
    GreenishMTLFunction* fn = [[GreenishMTLFunction alloc] initWithHandle:(uint32_t)c.ret device:_device];
    fn->_name = [name copy];
    fn->_functionType = (MTLFunctionType)ct.ret;
    return fn;
}
- (id<MTLFunction>)newFunctionWithName:(NSString*)name constantValues:(MTLFunctionConstantValues*)cv error:(NSError**)err {
    const char* s = [name UTF8String];
    if (!s) return nil;
    NSMutableArray* arr = fcv_list(cv, NO);
    uint32_t cnt = arr ? (uint32_t)arr.count : 0;
    MtlFuncConst* buf = NULL;
    if (cnt) {
        buf = (MtlFuncConst*)malloc(cnt * sizeof(MtlFuncConst));
        for (uint32_t i = 0; i < cnt; i++) {
            NSData* d = [arr objectAtIndex:i];
            memcpy(&buf[i], d.bytes, sizeof(MtlFuncConst));
        }
    }
    MtlCall c = { kMtlOpNewFunctionWithName, _handle, { (uint64_t)(uintptr_t)s, (uint64_t)(uintptr_t)buf, cnt } };
    mtl_trap(&c);
    if (buf) free(buf);
    if (c.err || !c.ret) {
        if (err) *err = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:1 userInfo:nil];
        return nil;
    }
    MtlCall ct = { kMtlOpFunctionType, (uint32_t)c.ret };
    mtl_trap(&ct);
    GreenishMTLFunction* fn = [[GreenishMTLFunction alloc] initWithHandle:(uint32_t)c.ret device:_device];
    fn->_name = [name copy];
    fn->_functionType = (MTLFunctionType)ct.ret;
    return fn;
}
- (id<MTLFunction>)newFunctionWithName:(NSString*)name constantValues:(MTLFunctionConstantValues*)cv functionCache:(id)cache error:(NSError**)err {
    return [self newFunctionWithName:name constantValues:cv error:err];
}
- (id<MTLFunction>)newFunctionWithName:(NSString*)name constantValues:(MTLFunctionConstantValues*)cv pipelineLibrary:(id)pl error:(NSError**)err {
    return [self newFunctionWithName:name constantValues:cv error:err];
}
- (void)newFunctionWithName:(NSString*)name constantValues:(MTLFunctionConstantValues*)cv pipelineLibrary:(id)pl completionHandler:(void(^)(id<MTLFunction>, NSError*))handler {
    [self newFunctionWithName:name constantValues:cv completionHandler:handler];
}
- (id<MTLFunction>)newExternFunctionWithName:(NSString*)name {
    return [self newFunctionWithName:name];
}
- (void)newFunctionWithName:(NSString*)name constantValues:(MTLFunctionConstantValues*)cv completionHandler:(void(^)(id<MTLFunction>, NSError*))handler {
    NSError* err = nil;
    id<MTLFunction> fn = cv ? [self newFunctionWithName:name constantValues:cv error:&err]
                            : [self newFunctionWithName:name];
    if (handler) handler(fn, err);
    [fn release];
}
@end

@interface GreenishMTLRenderPipelineState : GreenishMTLObject <MTLRenderPipelineState>
@end
@implementation GreenishMTLRenderPipelineState
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@interface GreenishMTLComputePipelineState : GreenishMTLObject <MTLComputePipelineState> {
@public
    NSUInteger _maxThreads;
    NSUInteger _execWidth;
}
@end
@implementation GreenishMTLComputePipelineState
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxThreads ? _maxThreads : 1024; }
- (NSUInteger)threadExecutionWidth { return _execWidth ? _execWidth : 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

// ============================================================================
// Encoders
// ============================================================================
@interface GreenishMTLRenderCommandEncoder : GreenishMTLObject <MTLRenderCommandEncoder>
@end
@implementation GreenishMTLRenderCommandEncoder
- (void)endEncoding { MtlCall c = { kMtlOpEncEndEncoding, _handle }; mtl_trap(&c); }
- (void)insertDebugSignpost:(NSString*)s {}
- (void)pushDebugGroup:(NSString*)s {}
- (void)popDebugGroup {}
- (void)setProvokingVertexMode:(NSUInteger)mode { (void)mode; }
- (void)setPrimitiveRestartEnabled:(BOOL)en { (void)en; }
- (void)setAlphaTestReferenceValue:(float)v { (void)v; }
- (void)setAlphaTestFunction:(NSUInteger)f { (void)f; }
- (void)setLogicOperation:(NSUInteger)op { (void)op; }
- (void)setLogicOperationEnabled:(BOOL)en { (void)en; }
- (void)setPointSize:(float)sz { (void)sz; }
- (void)setPointSmoothEnabled:(BOOL)en { (void)en; }
- (void)setViewportTransformEnabled:(BOOL)enabled { (void)enabled; }
- (void)setClipRects:(const void*)rects count:(NSUInteger)count { (void)rects; (void)count; }
- (void)setLineWidth:(float)width { (void)width; }
- (void)setDepthCleared {}
- (void)setStencilCleared {}
- (void)setTransformFeedbackState:(NSUInteger)state { (void)state; }
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value { (void)mode; (void)value; }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { (void)mode; }
- (void)setFragmentTexture:(id<MTLTexture>)tex atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)samp atSamplerIndex:(NSUInteger)si {
    [self setFragmentTexture:tex atIndex:ti];
    [self setFragmentSamplerState:samp atIndex:si];
}
- (void)addSplitHandler:(void (^)(id, uint64_t))handler { (void)handler; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pso {
    uint32_t h = [pso isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)pso)->_handle : 0;
    MtlCall c = { kMtlOpRenderSetPipeline, _handle, { h } }; mtl_trap(&c);
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)ds {
    uint32_t h = ds_lookup(ds);
    MtlCall c = { kMtlOpRenderSetDepthStencil, _handle, { h } }; mtl_trap(&c);
}
- (void)setViewport:(MTLViewport)vp {
    MtlViewport v = { vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar };
    MtlCall c = { kMtlOpRenderSetViewport, _handle, { (uint64_t)(uintptr_t)&v } }; mtl_trap(&c);
}
- (void)setScissorRect:(MTLScissorRect)sr {
    MtlScissor s = { sr.x, sr.y, sr.width, sr.height };
    MtlCall c = { kMtlOpRenderSetScissor, _handle, { (uint64_t)(uintptr_t)&s } }; mtl_trap(&c);
}
- (void)setCullMode:(MTLCullMode)m {
    MtlCall c = { kMtlOpRenderSetCullMode, _handle, { (uint64_t)m, 0xffffffffULL } }; mtl_trap(&c);
}
- (void)setFrontFacingWinding:(MTLWinding)w {
    MtlCall c = { kMtlOpRenderSetCullMode, _handle, { 0xffffffffULL, (uint64_t)w } }; mtl_trap(&c);
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    float rgba[4] = { r, g, b, a };
    MtlCall c = { kMtlOpRenderSetBlendColor, _handle, { (uint64_t)(uintptr_t)rgba } }; mtl_trap(&c);
}
- (void)setStencilReferenceValue:(uint32_t)v {
    MtlCall c = { kMtlOpRenderSetStencilRef, _handle, { v, v } }; mtl_trap(&c);
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    MtlCall c = { kMtlOpRenderSetStencilRef, _handle, { f, b } }; mtl_trap(&c);
}
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)cl {
    float p[3] = { b, s, cl };
    MtlCall c = { kMtlOpRenderSetDepthBias, _handle, { (uint64_t)(uintptr_t)p } }; mtl_trap(&c);
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)m {
    MtlCall c = { kMtlOpRenderSetTriangleFill, _handle, { (uint64_t)m } }; mtl_trap(&c);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    uint32_t h = 0;
    if ([buf isKindOfClass:[GreenishMTLBuffer class]]) {
        [(GreenishMTLBuffer*)buf syncToHost];
        h = ((GreenishMTLBuffer*)buf)->_handle;
    }
    MtlCall c = { kMtlOpRenderSetVertexBuffer, _handle, { h, off, idx } }; mtl_trap(&c);
}
- (void)setVertexBytes:(const void*)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpRenderSetVertexBytes, _handle, { (uint64_t)(uintptr_t)bytes, len, idx } }; mtl_trap(&c);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    uint32_t h = 0;
    if ([buf isKindOfClass:[GreenishMTLBuffer class]]) {
        [(GreenishMTLBuffer*)buf syncToHost];
        h = ((GreenishMTLBuffer*)buf)->_handle;
    }
    MtlCall c = { kMtlOpRenderSetFragmentBuffer, _handle, { h, off, idx } }; mtl_trap(&c);
}
- (void)setFragmentBytes:(const void*)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpRenderSetFragmentBytes, _handle, { (uint64_t)(uintptr_t)bytes, len, idx } }; mtl_trap(&c);
}
- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    uint32_t h = [tex isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)tex)->_handle : 0;
    MtlCall c = { kMtlOpRenderSetVertexTex, _handle, { h, idx } }; mtl_trap(&c);
}
- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    uint32_t h = [tex isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)tex)->_handle : 0;
    MtlCall c = { kMtlOpRenderSetFragmentTex, _handle, { h, idx } }; mtl_trap(&c);
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)idx {
    uint32_t h = [s isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)s)->_handle : 0;
    MtlCall c = { kMtlOpRenderSetVertexSamp, _handle, { h, idx } }; mtl_trap(&c);
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)idx {
    uint32_t h = [s isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)s)->_handle : 0;
    MtlCall c = { kMtlOpRenderSetFragmentSamp, _handle, { h, idx } }; mtl_trap(&c);
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    (void)lo; (void)hi; [self setVertexSamplerState:s atIndex:idx];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    (void)lo; (void)hi; [self setFragmentSamplerState:s atIndex:idx];
}
- (void)setVertexBuffers:(const id<MTLBuffer>*)bufs offsets:(const NSUInteger*)offs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setVertexBuffer:bufs[i] offset:offs[i] atIndex:r.location + i];
}
- (void)setFragmentBuffers:(const id<MTLBuffer>*)bufs offsets:(const NSUInteger*)offs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setFragmentBuffer:bufs[i] offset:offs[i] atIndex:r.location + i];
}
- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpRenderSetVertexBufOffset, _handle, { off, idx } }; mtl_trap(&c);
}
- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpRenderSetFragmentBufOffset, _handle, { off, idx } }; mtl_trap(&c);
}
- (void)setVertexTextures:(const id<MTLTexture>*)texs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setVertexTexture:texs[i] atIndex:r.location + i];
}
- (void)setFragmentTextures:(const id<MTLTexture>*)texs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setFragmentTexture:texs[i] atIndex:r.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState>*)samps withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setVertexSamplerState:samps[i] atIndex:r.location + i];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState>*)samps withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setFragmentSamplerState:samps[i] atIndex:r.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState>*)samps lodMinClamps:(const float*)lo lodMaxClamps:(const float*)hi withRange:(NSRange)r {
    (void)lo; (void)hi; [self setVertexSamplerStates:samps withRange:r];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState>*)samps lodMinClamps:(const float*)lo lodMaxClamps:(const float*)hi withRange:(NSRange)r {
    (void)lo; (void)hi; [self setFragmentSamplerStates:samps withRange:r];
}
- (void)setViewports:(const MTLViewport*)vps count:(NSUInteger)cnt { if (cnt && vps) [self setViewport:vps[0]]; }
- (void)setScissorRects:(const MTLScissorRect*)srs count:(NSUInteger)cnt { if (cnt && srs) [self setScissorRect:srs[0]]; }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)off { (void)mode; (void)off; }
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)idx { (void)a; (void)idx; }
- (void)setDepthStoreAction:(MTLStoreAction)a { (void)a; }
- (void)setStencilStoreAction:(MTLStoreAction)a { (void)a; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)idx { (void)o; (void)idx; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o { (void)o; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o { (void)o; }
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)u { (void)res; (void)u; }
- (void)useResources:(const id<MTLResource>*)res count:(NSUInteger)cnt usage:(MTLResourceUsage)u { (void)res; (void)cnt; (void)u; }
- (void)useHeap:(id<MTLHeap>)h { (void)h; }
- (void)useHeaps:(const id<MTLHeap>*)h count:(NSUInteger)cnt { (void)h; (void)cnt; }
- (void)updateFence:(id<MTLFence>)f afterStages:(MTLRenderStages)st { (void)f; (void)st; }
- (void)waitForFence:(id<MTLFence>)f beforeStages:(MTLRenderStages)st { (void)f; (void)st; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)s afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b { (void)s; (void)a; (void)b; }
- (void)memoryBarrierWithResources:(const id<MTLResource>*)r count:(NSUInteger)c afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b { (void)r; (void)c; (void)a; (void)b; }
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)vs vertexCount:(NSUInteger)vc instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
    MtlCall c = { kMtlOpRenderDrawPrimitives, _handle, { (uint64_t)type, vs, vc, ic, bi } }; mtl_trap(&c);
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)vs vertexCount:(NSUInteger)vc instanceCount:(NSUInteger)ic {
    [self drawPrimitives:type vertexStart:vs vertexCount:vc instanceCount:ic baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)vs vertexCount:(NSUInteger)vc {
    [self drawPrimitives:type vertexStart:vs vertexCount:vc instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)ic indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io instanceCount:(NSUInteger)inst baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    uint32_t h = 0;
    if ([ib isKindOfClass:[GreenishMTLBuffer class]]) {
        [(GreenishMTLBuffer*)ib syncToHost];
        h = ((GreenishMTLBuffer*)ib)->_handle;
    }
    MtlCall c = { kMtlOpRenderDrawIndexed, _handle, { (uint64_t)type, ic, (uint64_t)it, h, io, inst, (uint64_t)bv, bi } }; mtl_trap(&c);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)ic indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io instanceCount:(NSUInteger)inst {
    [self drawIndexedPrimitives:type indexCount:ic indexType:it indexBuffer:ib indexBufferOffset:io instanceCount:inst baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)ic indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io {
    [self drawIndexedPrimitives:type indexCount:ic indexType:it indexBuffer:ib indexBufferOffset:io instanceCount:1 baseVertex:0 baseInstance:0];
}
@end

@interface GreenishMTLBlitCommandEncoder : GreenishMTLObject <MTLBlitCommandEncoder>
@end
@implementation GreenishMTLBlitCommandEncoder
- (void)endEncoding { MtlCall c = { kMtlOpEncEndEncoding, _handle }; mtl_trap(&c); }
- (void)insertDebugSignpost:(NSString*)s {}
- (void)pushDebugGroup:(NSString*)s {}
- (void)popDebugGroup {}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)do_ {
    MtlBlitTexCopy d = {
        ((GreenishMTLObject*)src)->_handle, (uint32_t)ss, (uint32_t)sl,
        (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
        (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth,
        ((GreenishMTLObject*)dst)->_handle, (uint32_t)ds, (uint32_t)dl,
        (uint32_t)do_.x, (uint32_t)do_.y, (uint32_t)do_.z
    };
    MtlCall c = { kMtlOpBlitCopyTexToTex, _handle, { (uint64_t)(uintptr_t)&d } }; mtl_trap(&c);
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)do_ options:(MTLBlitOption)opt {
    if ([src isKindOfClass:[GreenishMTLBuffer class]]) [(GreenishMTLBuffer*)src syncToHost];
    MtlBlitBufTex d = { ((GreenishMTLObject*)src)->_handle, ((GreenishMTLObject*)dst)->_handle, so, bpr, bpi, (uint32_t)ds, (uint32_t)dl, (uint32_t)do_.x, (uint32_t)do_.y, (uint32_t)do_.z, (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth, (uint32_t)opt, 0 };
    MtlCall c = { kMtlOpBlitCopyBufToTex, _handle, { (uint64_t)(uintptr_t)&d } }; mtl_trap(&c);
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)do_ {
    [self copyFromBuffer:src sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:sz toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:do_ options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)do_ destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)opt {
    MtlBlitBufTex d = { ((GreenishMTLObject*)dst)->_handle, ((GreenishMTLObject*)src)->_handle, do_, bpr, bpi, (uint32_t)ss, (uint32_t)sl, (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z, (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth, (uint32_t)opt, 0 };
    MtlCall c = { kMtlOpBlitCopyTexToBuf, _handle, { (uint64_t)(uintptr_t)&d } }; mtl_trap(&c);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)do_ destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz toBuffer:dst destinationOffset:do_ destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)do_ size:(NSUInteger)sz {
    if ([src isKindOfClass:[GreenishMTLBuffer class]]) [(GreenishMTLBuffer*)src syncToHost];
    MtlCall c = { kMtlOpBlitCopyBufToBuf, _handle, { ((GreenishMTLObject*)src)->_handle, so, ((GreenishMTLObject*)dst)->_handle, do_, sz } }; mtl_trap(&c);
}
- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)r value:(uint8_t)v {
    MtlCall c = { kMtlOpBlitFillBuffer, _handle, { ((GreenishMTLObject*)buf)->_handle, r.location, r.length, v } }; mtl_trap(&c);
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)tex {
    MtlCall c = { kMtlOpBlitGenMipmaps, _handle, { ((GreenishMTLObject*)tex)->_handle } }; mtl_trap(&c);
}
- (void)synchronizeResource:(id<MTLResource>)res { (void)res; }
- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)s level:(NSUInteger)l { (void)tex; (void)s; (void)l; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)s level:(NSUInteger)l { (void)tex; (void)s; (void)l; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)s level:(NSUInteger)l { (void)tex; (void)s; (void)l; }
- (void)updateFence:(id<MTLFence>)f { (void)f; }
- (void)waitForFence:(id<MTLFence>)f { (void)f; }
@end

@interface GreenishMTLComputeCommandEncoder : GreenishMTLObject <MTLComputeCommandEncoder>
@end
@implementation GreenishMTLComputeCommandEncoder
- (void)endEncoding { MtlCall c = { kMtlOpEncEndEncoding, _handle }; mtl_trap(&c); }
- (void)insertDebugSignpost:(NSString*)s {}
- (void)pushDebugGroup:(NSString*)s {}
- (void)popDebugGroup {}
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pso {
    uint32_t h = [pso isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)pso)->_handle : 0;
    MtlCall c = { kMtlOpComputeSetPipeline, _handle, { h } }; mtl_trap(&c);
}
- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    uint32_t h = 0;
    if ([buf isKindOfClass:[GreenishMTLBuffer class]]) {
        [(GreenishMTLBuffer*)buf syncToHost];
        h = ((GreenishMTLBuffer*)buf)->_handle;
    }
    MtlCall c = { kMtlOpComputeSetBuffer, _handle, { h, off, idx } }; mtl_trap(&c);
}
- (void)setBytes:(const void*)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpComputeSetBytes, _handle, { (uint64_t)(uintptr_t)bytes, len, idx } }; mtl_trap(&c);
}
- (void)setTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    uint32_t h = [tex isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)tex)->_handle : 0;
    MtlCall c = { kMtlOpComputeSetTex, _handle, { h, idx } }; mtl_trap(&c);
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)idx {
    uint32_t h = [s isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)s)->_handle : 0;
    MtlCall c = { kMtlOpComputeSetSamp, _handle, { h, idx } }; mtl_trap(&c);
}
- (void)setSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    (void)lo; (void)hi; [self setSamplerState:s atIndex:idx];
}
- (void)setBuffers:(const id<MTLBuffer>*)bufs offsets:(const NSUInteger*)offs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setBuffer:bufs[i] offset:offs[i] atIndex:r.location + i];
}
- (void)setBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpComputeSetBufOffset, _handle, { off, idx } }; mtl_trap(&c);
}
- (void)setTextures:(const id<MTLTexture>*)texs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setTexture:texs[i] atIndex:r.location + i];
}
- (void)setSamplerStates:(const id<MTLSamplerState>*)samps withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setSamplerState:samps[i] atIndex:r.location + i];
}
- (void)setSamplerStates:(const id<MTLSamplerState>*)samps lodMinClamps:(const float*)lo lodMaxClamps:(const float*)hi withRange:(NSRange)r {
    (void)lo; (void)hi; [self setSamplerStates:samps withRange:r];
}
- (void)setStageInRegion:(MTLRegion)r { (void)r; }
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)u { (void)res; (void)u; }
- (void)useResources:(const id<MTLResource>*)res count:(NSUInteger)cnt usage:(MTLResourceUsage)u { (void)res; (void)cnt; (void)u; }
- (void)useHeap:(id<MTLHeap>)h { (void)h; }
- (void)useHeaps:(const id<MTLHeap>*)h count:(NSUInteger)cnt { (void)h; (void)cnt; }
- (void)updateFence:(id<MTLFence>)f { (void)f; }
- (void)waitForFence:(id<MTLFence>)f { (void)f; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)s { (void)s; }
- (void)memoryBarrierWithResources:(const id<MTLResource>*)r count:(NSUInteger)c { (void)r; (void)c; }
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx {
    MtlCall c = { kMtlOpComputeSetTGMemLen, _handle, { len, idx } }; mtl_trap(&c);
}
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t {
    MtlDispatchDesc d = { (uint32_t)g.width, (uint32_t)g.height, (uint32_t)g.depth, (uint32_t)t.width, (uint32_t)t.height, (uint32_t)t.depth };
    MtlCall c = { kMtlOpComputeDispatchTG, _handle, { (uint64_t)(uintptr_t)&d } }; mtl_trap(&c);
}
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t {
    MtlDispatchDesc d = { (uint32_t)g.width, (uint32_t)g.height, (uint32_t)g.depth, (uint32_t)t.width, (uint32_t)t.height, (uint32_t)t.depth };
    MtlCall c = { kMtlOpComputeDispatchThreads, _handle, { (uint64_t)(uintptr_t)&d } }; mtl_trap(&c);
}
@end

// ============================================================================
// CommandBuffer & CommandQueue
// ============================================================================
@interface GreenishMTLCommandBuffer : GreenishMTLObject <MTLCommandBuffer> {
@public
    id _queue;
    NSMutableArray* _scheduledHandlers;
    NSMutableArray* _completedHandlers;
    NSMutableDictionary* _userDictionary;
}
@end
@implementation GreenishMTLCommandBuffer
- (instancetype)initWithHandle:(uint32_t)h device:(id)dev queue:(id)q {
    if ((self = [super initWithHandle:h device:dev])) {
        _queue = [q retain];
        _scheduledHandlers = [[NSMutableArray alloc] init];
        _completedHandlers = [[NSMutableArray alloc] init];
    }
    return self;
}
- (void)dealloc {
    [_queue release];
    [_scheduledHandlers release];
    [_completedHandlers release];
    [_userDictionary release];
    [super dealloc];
}
- (NSMutableDictionary*)userDictionary {
    if (!_userDictionary) _userDictionary = [[NSMutableDictionary alloc] init];
    return _userDictionary;
}
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferStatus)status {
    MtlCall c = { kMtlOpCmdBufStatus, _handle }; mtl_trap(&c);
    return (MTLCommandBufferStatus)c.ret;
}
- (NSError*)error { return nil; }
- (CFTimeInterval)kernelStartTime { return 0; }
- (CFTimeInterval)kernelEndTime { return 0; }
- (CFTimeInterval)GPUStartTime { return 0; }
- (CFTimeInterval)GPUEndTime { return 0; }
- (void)enqueue { MtlCall c = { kMtlOpCmdBufEnqueue, _handle }; mtl_trap(&c); }
- (void)addScheduledHandler:(MTLCommandBufferHandler)block { if (block) [_scheduledHandlers addObject:[[block copy] autorelease]]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)block { if (block) [_completedHandlers addObject:[[block copy] autorelease]]; }
- (void)presentDrawable:(id<MTLDrawable>)d { if (d) [d present]; }
- (void)presentDrawable:(id<MTLDrawable>)d atTime:(CFTimeInterval)t { if (d) [d present]; }
- (void)presentDrawable:(id<MTLDrawable>)d afterMinimumDuration:(CFTimeInterval)t { if (d) [d present]; }
- (void)commit {
    MtlCall c = { kMtlOpCmdBufCommit, _handle }; mtl_trap(&c);
    if (_scheduledHandlers.count || _completedHandlers.count) {
        MtlCall w = { kMtlOpCmdBufWaitCompleted, _handle }; mtl_trap(&w);
        for (MTLCommandBufferHandler h in _scheduledHandlers) h(self);
        for (MTLCommandBufferHandler h in _completedHandlers) h(self);
        [_scheduledHandlers removeAllObjects];
        [_completedHandlers removeAllObjects];
    }
}
- (void)waitUntilScheduled { MtlCall c = { kMtlOpCmdBufWaitScheduled, _handle }; mtl_trap(&c); }
- (void)waitUntilCompleted { MtlCall c = { kMtlOpCmdBufWaitCompleted, _handle }; mtl_trap(&c); }
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor*)d {
    MtlRenderPassDesc rp;
    memset(&rp, 0, sizeof(rp));
    for (int i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor* a = d.colorAttachments[i];
        if (!a || !a.texture) continue;
        rp.color[i].texture = [a.texture isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)a.texture)->_handle : 0;
        rp.color[i].resolveTexture = [a.resolveTexture isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)a.resolveTexture)->_handle : 0;
        rp.color[i].level = (uint32_t)a.level;
        rp.color[i].slice = (uint32_t)a.slice;
        rp.color[i].depthPlane = (uint32_t)a.depthPlane;
        rp.color[i].loadAction = (uint32_t)a.loadAction;
        rp.color[i].storeAction = (uint32_t)a.storeAction;
        rp.color[i].clearR = a.clearColor.red;
        rp.color[i].clearG = a.clearColor.green;
        rp.color[i].clearB = a.clearColor.blue;
        rp.color[i].clearA = a.clearColor.alpha;
    }
    if (d.depthAttachment && d.depthAttachment.texture) {
        MTLRenderPassDepthAttachmentDescriptor* a = d.depthAttachment;
        rp.depth.texture = [a.texture isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)a.texture)->_handle : 0;
        rp.depth.level = (uint32_t)a.level; rp.depth.slice = (uint32_t)a.slice; rp.depth.depthPlane = (uint32_t)a.depthPlane;
        rp.depth.loadAction = (uint32_t)a.loadAction; rp.depth.storeAction = (uint32_t)a.storeAction;
        rp.depth.clearDepth = a.clearDepth;
    }
    if (d.stencilAttachment && d.stencilAttachment.texture) {
        MTLRenderPassStencilAttachmentDescriptor* a = d.stencilAttachment;
        rp.stencil.texture = [a.texture isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)a.texture)->_handle : 0;
        rp.stencil.level = (uint32_t)a.level; rp.stencil.slice = (uint32_t)a.slice; rp.stencil.depthPlane = (uint32_t)a.depthPlane;
        rp.stencil.loadAction = (uint32_t)a.loadAction; rp.stencil.storeAction = (uint32_t)a.storeAction;
        rp.stencil.clearStencil = a.clearStencil;
    }
    rp.renderTargetWidth = (uint32_t)d.renderTargetWidth;
    rp.renderTargetHeight = (uint32_t)d.renderTargetHeight;
    MtlCall c = { kMtlOpNewRenderEncoder, _handle, { (uint64_t)(uintptr_t)&rp } };
    mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[[GreenishMTLRenderCommandEncoder alloc] initWithHandle:(uint32_t)c.ret device:_device] autorelease];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    MtlCall c = { kMtlOpNewBlitEncoder, _handle }; mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[[GreenishMTLBlitCommandEncoder alloc] initWithHandle:(uint32_t)c.ret device:_device] autorelease];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    MtlCall c = { kMtlOpNewComputeEncoder, _handle }; mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[[GreenishMTLComputeCommandEncoder alloc] initWithHandle:(uint32_t)c.ret device:_device] autorelease];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dt { return [self computeCommandEncoder]; }
- (void)encodeSignalEvent:(id<MTLEvent>)ev value:(uint64_t)val {
    uint32_t h = [ev isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)ev)->_handle : 0;
    MtlCall c = { kMtlOpCmdBufEncodeSignalEvent, _handle, { h, val } }; mtl_trap(&c);
}
- (void)encodeWaitForEvent:(id<MTLEvent>)ev value:(uint64_t)val {
    uint32_t h = [ev isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)ev)->_handle : 0;
    MtlCall c = { kMtlOpCmdBufEncodeWaitEvent, _handle, { h, val } }; mtl_trap(&c);
}
- (void)pushDebugGroup:(NSString*)s {}
- (void)popDebugGroup {}
// MTLCommandBufferSPI
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)e {}
- (NSDictionary*)profilingResults { return @{}; }
- (void)commitAndHold { [self commit]; }
- (BOOL)commitAndWaitUntilSubmitted { [self commit]; return YES; }
- (void)setOwnedByGPU:(BOOL)v {}
- (NSUInteger)getListIndex { return 0; }
@end

@interface GreenishMTLCommandQueue : GreenishMTLObject <MTLCommandQueue>
@end
@implementation GreenishMTLCommandQueue
- (id<MTLCommandBuffer>)commandBuffer {
    MtlCall c = { kMtlOpNewCommandBuffer, _handle }; mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[[GreenishMTLCommandBuffer alloc] initWithHandle:(uint32_t)c.ret device:_device queue:self] autorelease];
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
// MTLCommandQueueSPI
- (BOOL)setGPUPriority:(NSUInteger)p { return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(unsigned short)o { return YES; }
- (NSUInteger)getGPUPriority { return 2; }
- (NSUInteger)getGPUPriorityOffset { return 0; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(unsigned short)o { return YES; }
- (NSUInteger)getBackgroundGPUPriority { return 2; }
- (NSUInteger)getBackgroundGPUPriorityOffset { return 0; }
- (void)setSubmissionQueue:(dispatch_queue_t)q {}
- (void)setCompletionQueue:(dispatch_queue_t)q {}
- (BOOL)isStatEnabled { return NO; }
- (void)setStatEnabled:(BOOL)e {}
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)e {}
- (BOOL)skipRender { return NO; }
- (void)setSkipRender:(BOOL)s {}
- (BOOL)executionEnabled { return YES; }
- (void)setExecutionEnabled:(BOOL)e {}
- (int)backgroundTrackingPID { return 0; }
- (void)setBackgroundTrackingPID:(int)pid {}
- (NSUInteger)qosLevel { return 2; }
- (NSUInteger)maxCommandBufferCount { return 64; }
- (void)finish {}
@end

// ============================================================================
// Device (Principal Class loaded by Metal.framework)
// ============================================================================
@interface MTLIOAccelDevice : NSObject
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

@interface GreenishMTLDevice : MTLIOAccelDevice <MTLDevice>
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

@implementation GreenishMTLDevice
+ (void)load {
    static const struct { const char *cls; const char *proto; } kSpi[] = {
        { "GreenishMTLDevice", "MTLDeviceSPI" },
        { "GreenishMTLCommandQueue", "MTLCommandQueueSPI" },
        { "GreenishMTLCommandBuffer", "MTLCommandBufferSPI" },
        { "GreenishMTLBuffer", "MTLBufferSPI" },
        { "GreenishMTLTexture", "MTLTextureSPI" },
        { "GreenishMTLLibrary", "MTLLibrarySPI" },
        { "GreenishMTLFunction", "MTLFunctionSPI" },
        { "GreenishMTLRenderPipelineState", "MTLRenderPipelineStateSPI" },
        { "GreenishMTLComputePipelineState", "MTLComputePipelineStateSPI" },
        { "GreenishMTLDepthStencilState", "MTLDepthStencilStateSPI" },
        { "GreenishMTLSamplerState", "MTLSamplerStateSPI" },
        { "GreenishMTLRenderCommandEncoder", "MTLRenderCommandEncoderSPI" },
        { "GreenishMTLComputeCommandEncoder", "MTLComputeCommandEncoderSPI" },
        { "GreenishMTLBlitCommandEncoder", "MTLBlitCommandEncoderSPI" },
    };
    for (size_t i = 0; i < sizeof(kSpi) / sizeof(kSpi[0]); i++) {
        Class c = objc_getClass(kSpi[i].cls);
        Protocol *p = objc_getProtocol(kSpi[i].proto);
        if (c && p) class_addProtocol(c, p);
    }
    install_fcv_swizzles();
}
- (instancetype)initWithAcceleratorPort:(uint32_t)port {
    // Call _MTLDevice's -init directly, bypassing MTLIOAccelDevice's IOKit open.
    struct objc_super sup = { self, NSClassFromString(@"_MTLDevice") ?: [NSObject class] };
    self = ((id (*)(struct objc_super*, SEL))objc_msgSendSuper)(&sup, @selector(init));
    if (self) {
        MtlCall c = { kMtlOpInitDevice, 0 };
        mtl_trap(&c);
        if (c.err) { [self release]; return nil; }
        if (objc_getClass("SpringBoard")) {
            static int sb_wp_hook = 0;
            if (!sb_wp_hook) {
                sb_wp_hook = 1;
                // SpringBoard's SBFStaticWallpaperView uses a CPBitmap (ImageProvider) CGImage
                // which QuartzCore does not serialize across processes to backboardd; redraw it
                // once into a standard sRGB bitmap UIImage so the wallpaper renders natively.
                Class wpc = objc_getClass("SBFStaticWallpaperView");
                Method mwpl = wpc ? class_getInstanceMethod(wpc, sel_registerName("layoutSubviews")) : NULL;
                static void (*orig_wpl)(id, SEL) = NULL;
                if (mwpl && !orig_wpl) {
                    orig_wpl = (void*)method_getImplementation(mwpl);
                    IMP imp = imp_implementationWithBlock(^(id s) {
                        orig_wpl(s, sel_registerName("layoutSubviews"));
                        id win = ((id(*)(id,SEL))objc_msgSend)(s, sel_registerName("window"));
                        if (!win || !strstr(class_getName([win class]), "Wallpaper")) return;
                        id cv = [s respondsToSelector:sel_registerName("contentView")]
                            ? ((id(*)(id,SEL))objc_msgSend)(s, sel_registerName("contentView")) : nil;
                        id cvi = (cv && [cv respondsToSelector:sel_registerName("image")])
                            ? ((id(*)(id,SEL))objc_msgSend)(cv, sel_registerName("image")) : nil;
                        static void* last_redrawn_cv = NULL;
                        static void* last_redrawn_img = NULL;
                        if (cv && cvi && ((void*)cv != last_redrawn_cv || (void*)cvi != last_redrawn_img)) {
                            typedef struct { double w, h; } GSize;
                            typedef struct { double x, y, w, h; } GRect;
                            GSize sz = { 375.0, 812.0 };
                            void (*beginCtx)(GSize, BOOL, double) = dlsym(RTLD_DEFAULT, "UIGraphicsBeginImageContextWithOptions");
                            id (*getImg)(void) = dlsym(RTLD_DEFAULT, "UIGraphicsGetImageFromCurrentImageContext");
                            void (*endCtx)(void) = dlsym(RTLD_DEFAULT, "UIGraphicsEndImageContext");
                            if (beginCtx && getImg && endCtx) {
                                beginCtx(sz, YES, 2.0);
                                GRect dr = { 0, 0, 375.0, 812.0 };
                                ((void(*)(id,SEL,GRect))objc_msgSend)(cvi, sel_registerName("drawInRect:"), dr);
                                id fresh = getImg();
                                endCtx();
                                if (fresh) {
                                    last_redrawn_cv = (void*)cv;
                                    last_redrawn_img = (void*)fresh;
                                    ((void(*)(id,SEL,id))objc_msgSend)(cv, sel_registerName("setImage:"), fresh);
                                }
                            }
                        }
                    });
                    method_setImplementation(mwpl, imp);
                }
                // iOS 13 SBMainWorkspace _preflightTransitionRequest: returns NO without full
                // activation/setup/hardware state, blocking both Setup.app at boot and Home Screen
                // app launches; allow transitions to proceed.
                Class sbw = objc_getClass("SBMainWorkspace");
                Method mmw4 = sbw ? class_getInstanceMethod(sbw, sel_registerName("_preflightTransitionRequest:")) : NULL;
                if (mmw4) {
                    IMP imp = imp_implementationWithBlock(^BOOL(id s, id req) {
                        (void)s; (void)req;
                        return YES;
                    });
                    method_setImplementation(mmw4, imp);
                }
            }
        }
    }
    return self;
}
- (NSMethodSignature*)methodSignatureForSelector:(SEL)aSelector {
    NSMethodSignature* s = [super methodSignatureForSelector:aSelector];
    return s ? s : mtl_fallback_sig(self, aSelector);
}
- (void)forwardInvocation:(NSInvocation*)inv {
    int64_t zero = 0;
    if (inv.methodSignature.methodReturnLength > 0) [inv setReturnValue:&zero];
}
- (void)doesNotRecognizeSelector:(SEL)aSelector {
    char buf[256];
    snprintf(buf, sizeof(buf), "UNRECOGNIZED -[%s %s]", object_getClassName(self), sel_getName(aSelector));
    mtl_log_str(buf);
    [super doesNotRecognizeSelector:aSelector];
}
- (NSString*)name { return @"Apple A11 GPU"; }
- (uint64_t)registryID { return 0x100000100ULL; }
- (NSUInteger)featureProfile { return 5; /* AGXA11Device featureProfile */ }
- (const void*)targetDeviceInfo {
    static const struct { uint32_t cpuType; uint32_t subType; const char *version; } kArch = { 0x0100000c, 0, "applegpu_g10p" };
    return &kArch;
}
- (NSUInteger)maxRasterizationRateLayerCount { return 0; }
- (BOOL)shaderDebugInfoCaching { return NO; }
- (void)setShaderDebugInfoCaching:(BOOL)v {}
- (NSUInteger)minConstantBufferAlignmentBytes { return 16; }
- (NSUInteger)linearTextureAlignmentBytes { return 64; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 64; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
- (NSUInteger)maxColorAttachments { return 8; }
- (NSUInteger)maxVertexAttributes { return 31; }
- (NSUInteger)maxVertexBuffers { return 31; }
- (NSUInteger)maxFragmentBuffers { return 31; }
- (NSUInteger)maxComputeBuffers { return 31; }
- (NSUInteger)maxVertexTextures { return 31; }
- (NSUInteger)maxFragmentTextures { return 31; }
- (NSUInteger)maxComputeTextures { return 31; }
- (NSUInteger)maxVertexSamplers { return 16; }
- (NSUInteger)maxFragmentSamplers { return 16; }
- (NSUInteger)maxComputeSamplers { return 16; }
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureCube { return 16384; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (NSUInteger)maxFramebufferStorageBits { return 512; }
- (NSUInteger)maxComputeThreadgroupMemory { return 32768; }
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup { return 1024; }
- (BOOL)supportsSampleCount:(NSUInteger)count { return count == 1 || count == 2 || count == 4; }
- (uint32_t)acceleratorPort { return 0; }
- (BOOL)isMetal2 { return YES; }
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)hasUnifiedMemory { return YES; }
- (uint64_t)recommendedMaxWorkingSetSize { return 1024ULL * 1024 * 1024; }
- (NSUInteger)maxBufferLength { return 256ULL * 1024 * 1024; }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 96; }
- (NSUInteger)currentAllocatedSize { return 0; }
- (BOOL)areProgrammableSamplePositionsSupported { return YES; }
- (BOOL)areRasterOrderGroupsSupported { return YES; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (BOOL)supportsFeatureSet:(MTLFeatureSet)fs {
    // Support iOS GPU Family 1..4 (A11 Bionic)
    return (NSUInteger)fs <= 14;
}
- (BOOL)supportsFamily:(MTLGPUFamily)fam {
    return fam == MTLGPUFamilyApple1 || fam == MTLGPUFamilyApple2 || fam == MTLGPUFamilyApple3 ||
           fam == MTLGPUFamilyApple4 || fam == MTLGPUFamilyCommon1 || fam == MTLGPUFamilyCommon2 || fam == MTLGPUFamilyCommon3;
}
- (BOOL)supportsTextureSampleCount:(NSUInteger)sc { return sc == 1 || sc == 2 || sc == 4; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)pf { return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)pf { return 64; }
- (id<MTLCommandQueue>)newCommandQueue {
    MtlCall c = { kMtlOpNewCommandQueue, 0 }; mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[GreenishMTLCommandQueue alloc] initWithHandle:(uint32_t)c.ret device:self];
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)cnt { return [self newCommandQueue]; }
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id)desc { return [self newCommandQueue]; }
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opts {
    return [[GreenishMTLBuffer alloc] initWithDevice:self length:len bytes:NULL options:opts];
}
- (id<MTLBuffer>)newBufferWithBytes:(const void*)ptr length:(NSUInteger)len options:(MTLResourceOptions)opts {
    return [[GreenishMTLBuffer alloc] initWithDevice:self length:len bytes:ptr options:opts];
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void*)ptr length:(NSUInteger)len options:(MTLResourceOptions)opts deallocator:(void(^)(void*, NSUInteger))dealloc {
    return [[GreenishMTLBuffer alloc] initNoCopyWithDevice:self bytes:ptr length:len options:opts deallocator:dealloc];
}
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor*)d isHeapOrBufferBacked:(BOOL)backed {
    (void)backed;
    return [[GreenishMTLTextureLayout alloc] initWithDescriptor:d];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)d {
    return [[GreenishMTLTexture alloc] initWithDevice:self descriptor:d iosurface:NULL plane:0];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)d iosurface:(IOSurfaceRef)surf plane:(NSUInteger)plane {
    return [[GreenishMTLTexture alloc] initWithDevice:self descriptor:d iosurface:surf plane:plane];
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor*)d {
    MtlSamplerDesc sd = {
        (uint32_t)d.minFilter, (uint32_t)d.magFilter, (uint32_t)d.mipFilter,
        (uint32_t)d.sAddressMode, (uint32_t)d.tAddressMode, (uint32_t)d.rAddressMode,
        (uint32_t)d.maxAnisotropy, (uint32_t)d.compareFunction,
        d.lodMinClamp, d.lodMaxClamp, d.normalizedCoordinates ? 1 : 0, 0, 0
    };
    MtlCall c = { kMtlOpNewSamplerState, 0, { (uint64_t)(uintptr_t)&sd } }; mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[GreenishMTLSamplerState alloc] initWithHandle:(uint32_t)c.ret device:self];
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor*)d {
    MtlDepthStencilDesc dd;
    memset(&dd, 0, sizeof(dd));
    dd.depthCompareFunc = (uint32_t)d.depthCompareFunction;
    dd.depthWriteEnabled = d.depthWriteEnabled ? 1 : 0;
    if (d.frontFaceStencil) {
        dd.hasFrontStencil = 1;
        dd.frontStencil[0] = (uint32_t)d.frontFaceStencil.stencilFailureOperation;
        dd.frontStencil[1] = (uint32_t)d.frontFaceStencil.depthFailureOperation;
        dd.frontStencil[2] = (uint32_t)d.frontFaceStencil.depthStencilPassOperation;
        dd.frontStencil[3] = (uint32_t)d.frontFaceStencil.stencilCompareFunction;
        dd.frontStencil[4] = d.frontFaceStencil.readMask;
        dd.frontStencil[5] = d.frontFaceStencil.writeMask;
    }
    if (d.backFaceStencil) {
        dd.hasBackStencil = 1;
        dd.backStencil[0] = (uint32_t)d.backFaceStencil.stencilFailureOperation;
        dd.backStencil[1] = (uint32_t)d.backFaceStencil.depthFailureOperation;
        dd.backStencil[2] = (uint32_t)d.backFaceStencil.depthStencilPassOperation;
        dd.backStencil[3] = (uint32_t)d.backFaceStencil.stencilCompareFunction;
        dd.backStencil[4] = d.backFaceStencil.readMask;
        dd.backStencil[5] = d.backFaceStencil.writeMask;
    }
    MtlCall c = { kMtlOpNewDepthStencilState, 0, { (uint64_t)(uintptr_t)&dd } }; mtl_trap(&c);
    if (c.err || !c.ret) return nil;
    return [[GreenishMTLDepthStencilState alloc] initWithHandle:(uint32_t)c.ret device:self];
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError**)err {
    if (!data) return nil;
    const void* buf = NULL;
    size_t sz = 0;
    dispatch_data_t map = dispatch_data_create_map(data, &buf, &sz);
    MtlCall c = { kMtlOpNewLibraryWithData, 0, { (uint64_t)(uintptr_t)buf, sz } };
    mtl_trap(&c);
    dispatch_release(map);
    if (c.err || !c.ret) {
        if (err) *err = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:1 userInfo:nil];
        return nil;
    }
    GreenishMTLLibrary* lib = [[GreenishMTLLibrary alloc] initWithHandle:(uint32_t)c.ret device:self];
    if (lib && lib.functionNames.count == 0 && lib.externFunctionNames.count > 0) {
        // CoreImage CIKernel libraries contain only extern/stitchable functions and CoreImage
        // reads their private C++ MTLLibraryData* via -[MTLFunctionSPI libraryData/bitCodeOffset].
        // Delegate to _MTLDevice's native _MTLLibrary so CoreImage can stitch them in-process.
        id<MTLLibrary> superLib = [super newLibraryWithData:data error:err];
        if (superLib) {
            [lib release];
            return superLib;
        }
    }
    return lib;
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString*)filepath error:(NSError**)err {
    NSData* d = [NSData dataWithContentsOfFile:filepath options:0 error:err];
    if (!d) return nil;
    MtlCall c = { kMtlOpNewLibraryWithData, 0, { (uint64_t)(uintptr_t)d.bytes, d.length } };
    mtl_trap(&c);
    if (c.err || !c.ret) {
        if (err) *err = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:1 userInfo:nil];
        return nil;
    }
    GreenishMTLLibrary* lib = [[GreenishMTLLibrary alloc] initWithHandle:(uint32_t)c.ret device:self];
    if (lib && lib.functionNames.count == 0 && lib.externFunctionNames.count > 0) {
        // CoreImage CIKernel libraries contain only extern/stitchable functions and CoreImage
        // reads their private C++ MTLLibraryData* via -[MTLFunctionSPI libraryData/bitCodeOffset].
        // Delegate to _MTLDevice's native _MTLLibrary so CoreImage can stitch them in-process.
        id<MTLLibrary> superLib = [super newLibraryWithFile:filepath error:err];
        if (superLib) {
            [lib release];
            return superLib;
        }
    }
    return lib;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL*)url error:(NSError**)err {
    return [self newLibraryWithFile:url.path error:err];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle*)bundle error:(NSError**)err {
    NSString* p = [bundle pathForResource:@"default" ofType:@"metallib"];
    if (!p) return nil;
    return [self newLibraryWithFile:p error:err];
}
- (id<MTLLibrary>)newDefaultLibrary {
    return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:nil];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString*)src options:(MTLCompileOptions*)opts error:(NSError**)err {
    NSData* d = [src dataUsingEncoding:NSUTF8StringEncoding];
    if (!d) return nil;
    MtlCall c = { kMtlOpNewLibraryWithSource, 0, { (uint64_t)(uintptr_t)d.bytes, d.length, opts ? opts.fastMathEnabled : 1 } };
    mtl_trap(&c);
    if (c.err || !c.ret) {
        if (err) *err = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3 userInfo:nil];
        return nil;
    }
    return [[GreenishMTLLibrary alloc] initWithHandle:(uint32_t)c.ret device:self];
}
- (void)newLibraryWithSource:(NSString*)src options:(MTLCompileOptions*)opts completionHandler:(MTLNewLibraryCompletionHandler)h {
    NSError* err = nil;
    id<MTLLibrary> lib = [self newLibraryWithSource:src options:opts error:&err];
    if (h) h(lib, err);
    [lib release];
}
static uint32_t greenish_fn_handle(id<MTLFunction> fn, id dev) {
    if (!fn) return 0;
    if ([fn isKindOfClass:[GreenishMTLObject class]]) return ((GreenishMTLObject*)fn)->_handle;
    static char kGlirFnKey = 0;
    GreenishMTLFunction* cached = objc_getAssociatedObject(fn, &kGlirFnKey);
    if (cached) return cached->_handle;
    if ([fn respondsToSelector:@selector(bitcodeData)]) {
        NSData* bd = [fn performSelector:@selector(bitcodeData)];
        if (bd && bd.length) {
            MtlCall c = { kMtlOpNewFunctionWithGLIR, 0, {
                (uint64_t)(uintptr_t)bd.bytes, bd.length, 0, 0, (uint64_t)[fn functionType]
            }};
            mtl_trap(&c);
            if (!c.err && c.ret) {
                GreenishMTLFunction* gf = [[GreenishMTLFunction alloc] initWithHandle:(uint32_t)c.ret device:dev];
                gf->_functionType = [fn functionType];
                objc_setAssociatedObject(fn, &kGlirFnKey, gf, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                [gf release];
                return (uint32_t)c.ret;
            }
        }
    }
    return 0;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d error:(NSError**)err {
    MtlRenderPipelineDesc rp;
    memset(&rp, 0, sizeof(rp));
    rp.vertexFunction = greenish_fn_handle(d.vertexFunction, self);
    rp.fragmentFunction = greenish_fn_handle(d.fragmentFunction, self);
    rp.sampleCount = (uint32_t)d.sampleCount;
    rp.depthFormat = (uint32_t)d.depthAttachmentPixelFormat;
    rp.stencilFormat = (uint32_t)d.stencilAttachmentPixelFormat;
    rp.alphaToCoverage = d.alphaToCoverageEnabled ? 1 : 0;
    rp.alphaToOne = d.alphaToOneEnabled ? 1 : 0;
    rp.rasterizationEnabled = d.rasterizationEnabled ? 1 : 0;
    rp.numColorAtts = 8;
    for (int i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[i];
        if (!a || !a.pixelFormat) continue;
        rp.colorAtts[i].pixelFormat = (uint32_t)a.pixelFormat;
        rp.colorAtts[i].blendingEnabled = a.blendingEnabled ? 1 : 0;
        rp.colorAtts[i].writeMask = (uint8_t)a.writeMask;
        rp.colorAtts[i].rgbBlendOp = (uint32_t)a.rgbBlendOperation;
        rp.colorAtts[i].alphaBlendOp = (uint32_t)a.alphaBlendOperation;
        rp.colorAtts[i].srcRGB = (uint32_t)a.sourceRGBBlendFactor;
        rp.colorAtts[i].dstRGB = (uint32_t)a.destinationRGBBlendFactor;
        rp.colorAtts[i].srcAlpha = (uint32_t)a.sourceAlphaBlendFactor;
        rp.colorAtts[i].dstAlpha = (uint32_t)a.destinationAlphaBlendFactor;
    }
    if (d.vertexDescriptor) {
        for (uint32_t i = 0; i < 31; i++) {
            MTLVertexAttributeDescriptor* va = d.vertexDescriptor.attributes[i];
            if (va && va.format != MTLVertexFormatInvalid) {
                uint32_t k = rp.numVtxAttrs++;
                rp.vtxAttrIndices[k] = i;
                rp.vtxAttrs[k].format = (uint32_t)va.format;
                rp.vtxAttrs[k].offset = (uint32_t)va.offset;
                rp.vtxAttrs[k].bufferIndex = (uint32_t)va.bufferIndex;
            }
            MTLVertexBufferLayoutDescriptor* vl = d.vertexDescriptor.layouts[i];
            if (vl && vl.stride != 0) {
                uint32_t k = rp.numVtxLayouts++;
                rp.vtxLayoutIndices[k] = i;
                rp.vtxLayouts[k].stride = (uint32_t)vl.stride;
                rp.vtxLayouts[k].stepFunction = (uint32_t)vl.stepFunction;
                rp.vtxLayouts[k].stepRate = (uint32_t)vl.stepRate;
            }
        }
    }
    MtlCall c = { kMtlOpNewRenderPipeline, 0, { (uint64_t)(uintptr_t)&rp } }; mtl_trap(&c);
    if (c.err || !c.ret) {
        if (err) *err = [NSError errorWithDomain:@"MTLRenderPipelineErrorDomain" code:1 userInfo:nil];
        return nil;
    }
    return [[GreenishMTLRenderPipelineState alloc] initWithHandle:(uint32_t)c.ret device:self];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d options:(MTLPipelineOption)o reflection:(MTLRenderPipelineReflection**)r error:(NSError**)err {
    if (r) *r = nil;
    return [self newRenderPipelineStateWithDescriptor:d error:err];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d completionHandler:(MTLNewRenderPipelineStateCompletionHandler)h {
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:d error:&err];
    if (h) h(pso, err);
    [pso release];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError**)err {
    uint32_t fh = [fn isKindOfClass:[GreenishMTLObject class]] ? ((GreenishMTLObject*)fn)->_handle : 0;
    MtlCall c = { kMtlOpNewComputePipeline, 0, { fh } }; mtl_trap(&c);
    if (c.err || !c.ret) {
        if (err) *err = [NSError errorWithDomain:@"MTLComputePipelineErrorDomain" code:1 userInfo:nil];
        return nil;
    }
    MtlCall ci = { kMtlOpComputePipelineInfo, (uint32_t)c.ret }; mtl_trap(&ci);
    GreenishMTLComputePipelineState* pso = [[GreenishMTLComputePipelineState alloc] initWithHandle:(uint32_t)c.ret device:self];
    pso->_maxThreads = (NSUInteger)(ci.ret & 0xffffffffULL);
    pso->_execWidth = (NSUInteger)(ci.ret >> 32);
    return pso;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn options:(MTLPipelineOption)o reflection:(MTLComputePipelineReflection**)r error:(NSError**)err {
    if (r) *r = nil;
    return [self newComputePipelineStateWithFunction:fn error:err];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)d error:(NSError**)err {
    return [self newComputePipelineStateWithFunction:d.computeFunction error:err];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)d options:(MTLPipelineOption)o reflection:(MTLComputePipelineReflection**)r error:(NSError**)err {
    if (r) *r = nil;
    return [self newComputePipelineStateWithFunction:d.computeFunction error:err];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)d options:(MTLPipelineOption)o completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)h {
    NSError* err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:d.computeFunction error:&err];
    if (h) h(pso, nil, err);
    [pso release];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    NSError* err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (h) h(pso, err);
    [pso release];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn options:(MTLPipelineOption)o completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)h {
    NSError* err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (h) h(pso, nil, err);
    [pso release];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d options:(MTLPipelineOption)o completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)h {
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:d error:&err];
    if (h) h(pso, nil, err);
    [pso release];
}
- (id<MTLFence>)newFence {
    MtlCall c = { kMtlOpNewFence, 0 }; mtl_trap(&c);
    return c.ret ? [[GreenishMTLFence alloc] initWithHandle:(uint32_t)c.ret device:self] : nil;
}
- (id<MTLEvent>)newEvent {
    MtlCall c = { kMtlOpNewEvent, 0 }; mtl_trap(&c);
    return c.ret ? [[GreenishMTLEvent alloc] initWithHandle:(uint32_t)c.ret device:self] : nil;
}
@end
