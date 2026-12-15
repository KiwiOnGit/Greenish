// Host Metal backend for iOS 13+ arm64 guests (macOS + iOS Apple Silicon).
// Receives packed MtlCall structs via `svc #0x4d54` (cpu::kSvcMetal) from GreenishMetal.bundle.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gfx/gfx.h"
#include "mem/guest_mem.h"
#include "metal/metal_host.h"
#include "metal/metal_proto.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <TargetConditionals.h>
#import <objc/message.h>

namespace metal {
namespace {

bool g_trace = getenv("IOSUSER_METAL_TRACE") != nullptr;

struct BufRec {
    id<MTLBuffer> buf = nil;
    uint32_t guest_va = 0;
    size_t len = 0;
    mem::GuestMem* mem = nullptr;
};

struct TexRec {
    id<MTLTexture> tex = nil;
    uint32_t iosurface_id = 0;
    uint32_t plane = 0;
    uint32_t width = 0, height = 0, bpr = 0;
    uint32_t synced_seed = 0;
};

struct CmdBufRec {
    id<MTLCommandBuffer> cb = nil;
    std::vector<uint32_t> write_textures;   // IOSurface-backed textures rendered into
    std::vector<uint32_t> read_buffers;     // guest-backed buffers bound for GPU read
    std::vector<uint32_t> write_buffers;    // guest-backed buffers possibly modified by GPU
};

struct State {
    std::mutex mu;
    id<MTLDevice> dev = nil;
    std::shared_ptr<gfx::Gfx> gfx;
    uint32_t next_id = 1;
    std::unordered_map<uint32_t, id> objs;
    std::unordered_map<uint32_t, BufRec> bufs;
    std::unordered_map<uint32_t, TexRec> texs;
    std::unordered_map<uint32_t, CmdBufRec> cbs;
    std::unordered_map<uint32_t, uint32_t> enc_cb; // encoder handle -> command buffer handle
    std::unordered_set<uint32_t> specialized_fns;

    uint32_t add(id obj) {
        if (!obj) return 0;
        std::lock_guard<std::mutex> g(mu);
        uint32_t idn = next_id++;
        if (idn == 0) idn = next_id++;
        objs[idn] = obj;
        return idn;
    }
    id get(uint32_t h) {
        std::lock_guard<std::mutex> g(mu);
        auto it = objs.find(h);
        return it == objs.end() ? nil : it->second;
    }
    void release(uint32_t h) {
        std::lock_guard<std::mutex> g(mu);
        objs.erase(h);
        bufs.erase(h);
        texs.erase(h);
        cbs.erase(h);
        enc_cb.erase(h);
        specialized_fns.erase(h);
    }
    bool is_specialized(uint32_t h) {
        std::lock_guard<std::mutex> g(mu);
        return specialized_fns.count(h) != 0;
    }
};

State& S() {
    static State s;
    return s;
}

static MTLPixelFormat sanitize_pixel_format(uint32_t pf) {
    // Map iOS-only packed/sRGB formats if needed on macOS; most Apple Silicon formats match 1:1.
    return (MTLPixelFormat)pf;
}

static bool has_unspecialized_constants(id<MTLFunction> fn) {
    if (!fn) return false;
    NSDictionary<NSString*, MTLFunctionConstant*>* dict = fn.functionConstantsDictionary;
    for (MTLFunctionConstant* fc in dict.allValues) {
        if (fc.required) return true;
    }
    return false;
}

static MTLStorageMode sanitize_storage_mode(uint32_t sm) {
    // On Apple Silicon (macOS & iOS), Shared works everywhere and allows direct CPU readback for IOSurface sync.
    if (sm == MTLStorageModePrivate) return MTLStorageModePrivate;
    return MTLStorageModeShared;
}

static void sync_tex_from_iosurface(const TexRec& tr) {
    if (!tr.iosurface_id || !tr.tex || !S().gfx) return;
    if (tr.tex.storageMode == MTLStorageModePrivate) return;
    auto surf = S().gfx->find(tr.iosurface_id);
    if (!surf || !surf->hasHost()) return;
    uint32_t off = surf->offset;
    uint32_t w = surf->width, h = surf->height, bpr = surf->bytesPerRow;
    if (tr.plane < surf->planes.size()) {
        off = surf->planes[tr.plane].offset;
        w = surf->planes[tr.plane].width;
        h = surf->planes[tr.plane].height;
        bpr = surf->planes[tr.plane].bytesPerRow;
    }
    if (!w || !h || !bpr) return;
    if (w > tr.tex.width) w = (uint32_t)tr.tex.width;
    if (h > tr.tex.height) h = (uint32_t)tr.tex.height;
    [tr.tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
              mipmapLevel:0
                withBytes:surf->hostBase() + off
              bytesPerRow:bpr];
}

static void sync_tex_to_iosurface(const TexRec& tr) {
    if (!tr.iosurface_id || !tr.tex || !S().gfx) return;
    if (tr.tex.storageMode == MTLStorageModePrivate) return;
    auto surf = S().gfx->find(tr.iosurface_id);
    if (!surf || !surf->hasHost()) return;
    uint32_t off = surf->offset;
    uint32_t w = surf->width, h = surf->height, bpr = surf->bytesPerRow;
    if (tr.plane < surf->planes.size()) {
        off = surf->planes[tr.plane].offset;
        w = surf->planes[tr.plane].width;
        h = surf->planes[tr.plane].height;
        bpr = surf->planes[tr.plane].bytesPerRow;
    }
    if (!w || !h || !bpr) return;
    if (w > tr.tex.width) w = (uint32_t)tr.tex.width;
    if (h > tr.tex.height) h = (uint32_t)tr.tex.height;
    [tr.tex getBytes:surf->hostBase() + off
         bytesPerRow:bpr
          fromRegion:MTLRegionMake2D(0, 0, w, h)
         mipmapLevel:0];
    surf->seed++;
}

static void read_guest_best_effort(mem::GuestMem& mem, uint32_t va, void* dst, size_t len) {
    if (!va || !len) return;
    if (mem.read(va, dst, len)) return;
    // Handle 16 KB page-rounded newBufferWithBytesNoCopy: on 4 KB guest pages by copying mapped pages and zeroing unmapped tails.
    uint8_t* dp = (uint8_t*)dst;
    size_t pos = 0;
    while (pos < len) {
        uint32_t cur = va + (uint32_t)pos;
        size_t chunk = std::min(len - pos, (size_t)(0x1000u - (cur & 0xfffu)));
        if (!mem.read(cur, dp + pos, chunk)) memset(dp + pos, 0, chunk);
        pos += chunk;
    }
}

static std::string read_cstr(mem::GuestMem& mem, uint32_t va, size_t max_len = 512) {
    if (!va) return {};
    std::string out;
    out.reserve(64);
    for (size_t i = 0; i < max_len; i++) {
        char c = 0;
        if (!mem.read(va + (uint32_t)i, &c, 1) || c == 0) break;
        out.push_back(c);
    }
    return out;
}

static void handle_call(mem::GuestMem& mem, MtlCall& c) {
    c.ret = 0;
    c.err = 0;
    id<MTLDevice> dev = S().dev;
    if (!dev) { c.err = -1; return; }

    switch (c.op) {
    case kMtlOpInitDevice: {
        c.ret = 1;
        break;
    }
    case kMtlOpRelease: {
        S().release(c.handle);
        break;
    }
    case kMtlOpNewCommandQueue: {
        id<MTLCommandQueue> q = [dev newCommandQueue];
        c.ret = S().add(q);
        break;
    }
    case kMtlOpNewCommandBuffer: {
        id<MTLCommandQueue> q = S().get(c.handle);
        if (!q) { c.err = -1; break; }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        uint32_t h = S().add(cb);
        {
            std::lock_guard<std::mutex> g(S().mu);
            S().cbs[h] = CmdBufRec{cb, {}, {}};
        }
        c.ret = h;
        break;
    }
    case kMtlOpCmdBufEnqueue: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        if (cb) [cb enqueue];
        break;
    }
    case kMtlOpCmdBufCommit: {
        CmdBufRec rec;
        {
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().cbs.find(c.handle);
            if (it != S().cbs.end()) rec = it->second;
        }
        if (!rec.cb) { c.err = -1; break; }
        // Sync any guest-backed buffers bound to this command buffer (guest may have written after setVertexBuffer:).
        if (!rec.read_buffers.empty()) {
            std::unordered_set<uint32_t> seen_b;
            std::vector<BufRec> brecs;
            {
                std::lock_guard<std::mutex> g(S().mu);
                for (uint32_t bh : rec.read_buffers) {
                    if (!bh || !seen_b.insert(bh).second) continue;
                    auto it = S().bufs.find(bh);
                    if (it != S().bufs.end() && it->second.buf && it->second.guest_va && it->second.len && it->second.mem)
                        brecs.push_back(it->second);
                }
            }
            for (const auto& br : brecs) {
                read_guest_best_effort(*br.mem, br.guest_va, br.buf.contents, br.len);
            }
        }
        // Copy IOSurface-backed render/blit/compute targets back to Gfx::Surface hostBase().
        std::vector<TexRec> targets;
        if (!rec.write_textures.empty()) {
            std::unordered_set<uint64_t> seen;
            std::lock_guard<std::mutex> g(S().mu);
            for (uint32_t th : rec.write_textures) {
                auto it = S().texs.find(th);
                if (it != S().texs.end() && it->second.iosurface_id) {
                    uint64_t key = ((uint64_t)it->second.iosurface_id << 32) | it->second.plane;
                    if (seen.insert(key).second) targets.push_back(it->second);
                }
            }
        }
        // Collect GPU-modified buffers to sync back to guest memory.
        std::vector<BufRec> wbufs;
        if (!rec.write_buffers.empty()) {
            std::unordered_set<uint32_t> seen_wb;
            std::lock_guard<std::mutex> g(S().mu);
            for (uint32_t bh : rec.write_buffers) {
                if (!bh || !seen_wb.insert(bh).second) continue;
                auto it = S().bufs.find(bh);
                if (it != S().bufs.end() && it->second.buf && it->second.guest_va && it->second.len && it->second.mem)
                    wbufs.push_back(it->second);
            }
        }
        [rec.cb commit];
        if (!targets.empty() || !wbufs.empty()) {
            [rec.cb waitUntilCompleted];
            for (const auto& tr : targets) sync_tex_to_iosurface(tr);
            for (const auto& br : wbufs) br.mem->write(br.guest_va, br.buf.contents, br.len);
        }
        break;
    }
    case kMtlOpCmdBufWaitCompleted: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        if (cb) {
            [cb waitUntilCompleted];
            // Also sync any IOSurface-backed textures synchronously before returning to guest.
            std::vector<TexRec> targets;
            {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().cbs.find(c.handle);
                if (it != S().cbs.end()) {
                    for (uint32_t th : it->second.write_textures) {
                        auto tit = S().texs.find(th);
                        if (tit != S().texs.end() && tit->second.iosurface_id) targets.push_back(tit->second);
                    }
                }
            }
            for (const auto& tr : targets) sync_tex_to_iosurface(tr);
        }
        break;
    }
    case kMtlOpCmdBufWaitScheduled: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        if (cb) [cb waitUntilScheduled];
        break;
    }
    case kMtlOpCmdBufStatus: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        c.ret = cb ? (uint64_t)cb.status : 0;
        break;
    }

    // --- Buffers ---
    case kMtlOpNewBuffer: {
        size_t len = (size_t)c.a[0];
        if (len == 0) len = 16;
        uint32_t guest_va = (uint32_t)c.a[2];
        id<MTLBuffer> buf = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
        if (!buf) { c.err = -1; break; }
        if (guest_va) read_guest_best_effort(mem, guest_va, buf.contents, len);
        uint32_t h = S().add(buf);
        {
            std::lock_guard<std::mutex> g(S().mu);
            S().bufs[h] = BufRec{buf, guest_va, len, &mem};
        }
        c.ret = h;
        break;
    }
    case kMtlOpBufferSyncToHost: {
        BufRec br;
        {
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().bufs.find(c.handle);
            if (it != S().bufs.end()) br = it->second;
        }
        if (!br.buf) { c.err = -1; break; }
        uint32_t gptr = (uint32_t)c.a[0];
        size_t off = (size_t)c.a[1], len = (size_t)c.a[2];
        if (off + len <= br.len && gptr && len)
            read_guest_best_effort(mem, gptr, (uint8_t*)br.buf.contents + off, len);
        break;
    }
    case kMtlOpBufferSyncFromHost: {
        BufRec br;
        {
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().bufs.find(c.handle);
            if (it != S().bufs.end()) br = it->second;
        }
        if (!br.buf) { c.err = -1; break; }
        uint32_t gptr = (uint32_t)c.a[0];
        size_t off = (size_t)c.a[1], len = (size_t)c.a[2];
        if (off + len <= br.len && gptr && len)
            mem.write(gptr, (const uint8_t*)br.buf.contents + off, len);
        break;
    }

    // --- Textures ---
    case kMtlOpNewTexture: {
        MtlTexDesc d{};
        if (!mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        uint32_t surfId = (uint32_t)c.a[1];
        uint32_t plane = (uint32_t)c.a[2];
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType = (MTLTextureType)d.textureType;
        td.pixelFormat = sanitize_pixel_format(d.pixelFormat);
        td.width = d.width ? d.width : 1;
        td.height = d.height ? d.height : 1;
        td.depth = d.depth ? d.depth : 1;
        td.mipmapLevelCount = d.mipmapLevelCount ? d.mipmapLevelCount : 1;
        td.sampleCount = d.sampleCount ? d.sampleCount : 1;
        td.arrayLength = d.arrayLength ? d.arrayLength : 1;
        const bool is_compressed = (d.pixelFormat >= 130 && d.pixelFormat <= 236);
        MTLTextureUsage req_usage = (MTLTextureUsage)(d.usage ? d.usage : (is_compressed ? MTLTextureUsageShaderRead : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)));
        if (is_compressed) req_usage &= ~(MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite);
        td.usage = req_usage ? req_usage : MTLTextureUsageShaderRead;
        // IOSurface-backed textures MUST be Shared so we can sync pixels to/from Gfx::Surface hostBase().
        td.storageMode = surfId ? MTLStorageModeShared : sanitize_storage_mode(d.storageMode);
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) {
            // Fallback: try Shared + ShaderRead (and RenderTarget only for uncompressed formats).
            td.storageMode = MTLStorageModeShared;
            td.usage = is_compressed ? MTLTextureUsageShaderRead : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
            tex = [dev newTextureWithDescriptor:td];
        }
        if (!tex) {
            if (g_trace) fprintf(stderr, "[metal] newTexture failed fmt=%u %ux%u type=%u\n", d.pixelFormat, d.width, d.height, d.textureType);
            c.err = -1;
            break;
        }
        uint32_t h = S().add(tex);
        uint32_t init_seed = 0;
        if (surfId && S().gfx) {
            if (auto surf = S().gfx->find(surfId)) init_seed = surf->seed;
        }
        TexRec tr{tex, surfId, plane, d.width, d.height, init_seed};
        if (surfId) sync_tex_from_iosurface(tr);
        {
            std::lock_guard<std::mutex> g(S().mu);
            S().texs[h] = tr;
        }
        c.ret = h;
        break;
    }
    case kMtlOpTexReplaceRegion: {
        id<MTLTexture> tex = S().get(c.handle);
        MtlRegionDesc r{};
        if (!tex || !mem.read((uint32_t)c.a[0], &r, sizeof(r))) { c.err = -1; break; }
        uint32_t bytes_va = (uint32_t)c.a[1];
        size_t bpr = (size_t)c.a[2], bpi = (size_t)c.a[3];
        size_t bh = 1;
        MTLPixelFormat pf = tex.pixelFormat;
        if (pf >= 186 && pf <= 236) {
            int k = (int)((pf - 186) % 18);
            static const uint8_t kAstcH[18] = {4,4,5,5,6,1,5,6,8,5,6,8,10,10,12,1,1,1};
            bh = kAstcH[k];
        }
        size_t rows = ((r.h ? r.h : 1) + bh - 1) / bh;
        size_t total = bpi ? bpi * (r.d ? r.d : 1) : bpr * rows;
        if (!total || !bytes_va) break;
        std::vector<uint8_t> tmp(total);
        read_guest_best_effort(mem, bytes_va, tmp.data(), total);
        MTLRegion reg = MTLRegionMake3D(r.x, r.y, r.z, r.w ? r.w : 1, r.h ? r.h : 1, r.d ? r.d : 1);
        [tex replaceRegion:reg mipmapLevel:r.mipLevel slice:r.slice withBytes:tmp.data() bytesPerRow:bpr bytesPerImage:bpi];
        break;
    }
    case kMtlOpTexGetBytes: {
        id<MTLTexture> tex = S().get(c.handle);
        MtlRegionDesc r{};
        if (!tex || !mem.read((uint32_t)c.a[0], &r, sizeof(r))) { c.err = -1; break; }
        uint32_t bytes_va = (uint32_t)c.a[1];
        size_t bpr = (size_t)c.a[2], bpi = (size_t)c.a[3];
        size_t bh = 1;
        MTLPixelFormat pf = tex.pixelFormat;
        if (pf >= 186 && pf <= 236) {
            int k = (int)((pf - 186) % 18);
            static const uint8_t kAstcH[18] = {4,4,5,5,6,1,5,6,8,5,6,8,10,10,12,1,1,1};
            bh = kAstcH[k];
        }
        size_t rows = ((r.h ? r.h : 1) + bh - 1) / bh;
        size_t total = bpi ? bpi * (r.d ? r.d : 1) : bpr * rows;
        if (!total || !bytes_va) break;
        std::vector<uint8_t> tmp(total);
        MTLRegion reg = MTLRegionMake3D(r.x, r.y, r.z, r.w ? r.w : 1, r.h ? r.h : 1, r.d ? r.d : 1);
        [tex getBytes:tmp.data() bytesPerRow:bpr bytesPerImage:bpi fromRegion:reg mipmapLevel:r.mipLevel slice:r.slice];
        mem.write(bytes_va, tmp.data(), total);
        break;
    }
    case kMtlOpNewTextureView: {
        id<MTLTexture> tex = S().get(c.handle);
        MtlTexViewDesc d{};
        if (!tex || !mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        id<MTLTexture> v = [tex newTextureViewWithPixelFormat:sanitize_pixel_format(d.pixelFormat)
                                                  textureType:(MTLTextureType)d.textureType
                                                       levels:NSMakeRange(d.levelStart, d.levelLen ? d.levelLen : 1)
                                                       slices:NSMakeRange(d.sliceStart, d.sliceLen ? d.sliceLen : 1)];
        uint32_t h = S().add(v);
        if (h) {
            std::lock_guard<std::mutex> g(S().mu);
            auto pit = S().texs.find(c.handle);
            if (pit != S().texs.end()) {
                TexRec tr = pit->second;
                tr.tex = v;
                S().texs[h] = tr;
            }
        }
        c.ret = h;
        break;
    }
    case kMtlOpNewSamplerState: {
        MtlSamplerDesc d{};
        if (!mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = (MTLSamplerMinMagFilter)d.minFilter;
        sd.magFilter = (MTLSamplerMinMagFilter)d.magFilter;
        sd.mipFilter = (MTLSamplerMipFilter)d.mipFilter;
        sd.sAddressMode = (MTLSamplerAddressMode)d.sAddr;
        sd.tAddressMode = (MTLSamplerAddressMode)d.tAddr;
        sd.rAddressMode = (MTLSamplerAddressMode)d.rAddr;
        sd.maxAnisotropy = d.maxAnisotropy ? d.maxAnisotropy : 1;
        sd.compareFunction = (MTLCompareFunction)d.compareFunc;
        sd.lodMinClamp = d.lodMinClamp;
        sd.lodMaxClamp = d.lodMaxClamp;
        sd.normalizedCoordinates = d.normalizedCoords != 0;
        id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
        c.ret = S().add(ss);
        break;
    }
    case kMtlOpNewDepthStencilState: {
        MtlDepthStencilDesc d{};
        if (!mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        MTLDepthStencilDescriptor* dd = [[MTLDepthStencilDescriptor alloc] init];
        dd.depthCompareFunction = (MTLCompareFunction)d.depthCompareFunc;
        dd.depthWriteEnabled = d.depthWriteEnabled != 0;
        if (d.hasFrontStencil) {
            MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
            st.stencilFailureOperation = (MTLStencilOperation)d.frontStencil[0];
            st.depthFailureOperation = (MTLStencilOperation)d.frontStencil[1];
            st.depthStencilPassOperation = (MTLStencilOperation)d.frontStencil[2];
            st.stencilCompareFunction = (MTLCompareFunction)d.frontStencil[3];
            st.readMask = d.frontStencil[4];
            st.writeMask = d.frontStencil[5];
            dd.frontFaceStencil = st;
        }
        if (d.hasBackStencil) {
            MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
            st.stencilFailureOperation = (MTLStencilOperation)d.backStencil[0];
            st.depthFailureOperation = (MTLStencilOperation)d.backStencil[1];
            st.depthStencilPassOperation = (MTLStencilOperation)d.backStencil[2];
            st.stencilCompareFunction = (MTLCompareFunction)d.backStencil[3];
            st.readMask = d.backStencil[4];
            st.writeMask = d.backStencil[5];
            dd.backFaceStencil = st;
        }
        id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dd];
        c.ret = S().add(ds);
        break;
    }

    // --- Libraries & Functions & Pipelines ---
    case kMtlOpNewLibraryWithData: {
        uint32_t data_va = (uint32_t)c.a[0];
        size_t len = (size_t)c.a[1];
        if (!data_va || !len || len > (64u << 20)) { c.err = -1; break; }
        std::vector<uint8_t> buf(len);
        if (!mem.read(data_va, buf.data(), len)) { c.err = -1; break; }
#if !TARGET_OS_IPHONE
        // On macOS host, iOS 13 MTLB containers have bit 7 of byte 5 clear; setting 0x80 lets Apple Silicon macOS
        // load iOS 13 metallib AIR bitcode natively on the host GPU.
        if (len >= 16 && buf[0] == 'M' && buf[1] == 'T' && buf[2] == 'L' && buf[3] == 'B') {
            buf[5] |= 0x80;
        }
#endif
        dispatch_data_t dd = dispatch_data_create(buf.data(), buf.size(), dispatch_get_global_queue(0, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
        if (!lib) {
            if (g_trace) fprintf(stderr, "[metal] newLibraryWithData(%zu) failed: %s\n", len, err ? err.localizedDescription.UTF8String : "?");
            c.err = -1;
            break;
        }
        if (g_trace) fprintf(stderr, "[metal] newLibraryWithData(%zu) -> %lu funcs\n", len, (unsigned long)lib.functionNames.count);
        c.ret = S().add(lib);
        break;
    }
    case kMtlOpNewLibraryWithSource: {
        uint32_t src_va = (uint32_t)c.a[0];
        size_t len = (size_t)c.a[1];
        if (!src_va || !len || len > (16u << 20)) { c.err = -1; break; }
        std::string src(len, '\0');
        if (!mem.read(src_va, src.data(), len)) { c.err = -1; break; }
        NSString* ns = [[NSString alloc] initWithBytes:src.data() length:src.size() encoding:NSUTF8StringEncoding];
        MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
        opts.fastMathEnabled = c.a[2] != 0;
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:ns options:opts error:&err];
        if (!lib) {
            if (g_trace) fprintf(stderr, "[metal] newLibraryWithSource failed: %s\n", err ? err.localizedDescription.UTF8String : "?");
            c.err = -1;
            break;
        }
        c.ret = S().add(lib);
        break;
    }
    case kMtlOpLibFunctionNames: {
        id<MTLLibrary> lib = S().get(c.handle);
        if (!lib) { c.err = -1; break; }
        uint32_t out_va = (uint32_t)c.a[0];
        size_t cap = (size_t)c.a[1];
        bool want_extern = (c.a[2] != 0);
        NSArray<NSString*>* names = nil;
        if (want_extern) {
            SEL sel = NSSelectorFromString(@"externFunctionNames");
            if ([lib respondsToSelector:sel])
                names = ((NSArray<NSString*>*(*)(id, SEL))objc_msgSend)(lib, sel);
        } else {
            names = lib.functionNames;
        }
        std::string packed;
        for (NSString* name in names) {
            const char* s = name.UTF8String;
            if (!s) continue;
            packed.append(s);
            packed.push_back('\0');
        }
        if (out_va && cap) {
            size_t n = packed.size() < cap ? packed.size() : cap;
            mem.write(out_va, packed.data(), n);
        }
        c.ret = packed.size();
        break;
    }
    case kMtlOpNewFunctionWithName: {
        id<MTLLibrary> lib = S().get(c.handle);
        if (!lib) { c.err = -1; break; }
        std::string name = read_cstr(mem, (uint32_t)c.a[0]);
        NSString* ns = [NSString stringWithUTF8String:name.c_str()];
        id<MTLFunction> fn = nil;
        uint32_t cv_va = (uint32_t)c.a[1];
        uint32_t cv_cnt = (uint32_t)c.a[2];
        if (cv_va && cv_cnt) {
            MTLFunctionConstantValues* fcv = [[MTLFunctionConstantValues alloc] init];
            for (uint32_t i = 0; i < cv_cnt && i < 256; i++) {
                MtlFuncConst fc{};
                if (!mem.read(cv_va + i * (uint32_t)sizeof(MtlFuncConst), &fc, sizeof(fc))) break;
                if (fc.name[0]) {
                    NSString* cname = [NSString stringWithUTF8String:fc.name];
                    [fcv setConstantValue:fc.data type:(MTLDataType)fc.dataType withName:cname];
                } else {
                    [fcv setConstantValue:fc.data type:(MTLDataType)fc.dataType atIndex:fc.index];
                }
            }
            NSError* err = nil;
            @try {
                fn = [lib newFunctionWithName:ns constantValues:fcv error:&err];
            } @catch (NSException* ex) {
                if (g_trace) fprintf(stderr, "[metal] newFunctionWithName(%s, %u consts) exception: %s\n", name.c_str(), cv_cnt, ex.reason.UTF8String);
            }
            if (!fn && g_trace) fprintf(stderr, "[metal] newFunctionWithName(%s, %u consts) -> nil (%s)\n", name.c_str(), cv_cnt, err ? err.localizedDescription.UTF8String : "");
        } else {
            fn = [lib newFunctionWithName:ns];
            if (!fn) {
                SEL sel = NSSelectorFromString(@"newExternFunctionWithName:");
                if ([lib respondsToSelector:sel])
                    fn = ((id<MTLFunction>(*)(id, SEL, NSString*))objc_msgSend)(lib, sel, ns);
            }
            if (!fn && g_trace) fprintf(stderr, "[metal] newFunctionWithName(%s) -> nil\n", name.c_str());
        }
        uint32_t h = S().add(fn);
        if (h && cv_va && cv_cnt) {
            std::lock_guard<std::mutex> g(S().mu);
            S().specialized_fns.insert(h);
        }
        c.ret = h;
        break;
    }
    case kMtlOpFunctionType: {
        id<MTLFunction> fn = S().get(c.handle);
        c.ret = fn ? (uint64_t)fn.functionType : 0;
        break;
    }
    case kMtlOpNewFunctionWithGLIR: {
        // iOS 13 GLIR (v3) is not binary-compatible with macOS 15+ MTLCompilerService;
        // return nil cleanly so AppleMetalGLRenderer does not crash host MTLCompilerService.
        c.ret = 0;
        break;
    }
    case kMtlOpNewRenderPipeline: {
        MtlRenderPipelineDesc d{};
        if (!mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        MTLRenderPipelineDescriptor* rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = S().get(d.vertexFunction);
        rpd.fragmentFunction = S().get(d.fragmentFunction);
        rpd.rasterSampleCount = d.sampleCount ? d.sampleCount : 1;
        rpd.depthAttachmentPixelFormat = sanitize_pixel_format(d.depthFormat);
        rpd.stencilAttachmentPixelFormat = sanitize_pixel_format(d.stencilFormat);
        rpd.alphaToCoverageEnabled = d.alphaToCoverage != 0;
        rpd.alphaToOneEnabled = d.alphaToOne != 0;
        rpd.rasterizationEnabled = d.rasterizationEnabled != 0;
        for (uint32_t i = 0; i < d.numColorAtts && i < 8; i++) {
            const auto& ca = d.colorAtts[i];
            if (!ca.pixelFormat) continue;
            MTLRenderPipelineColorAttachmentDescriptor* dst = rpd.colorAttachments[i];
            dst.pixelFormat = sanitize_pixel_format(ca.pixelFormat);
            dst.blendingEnabled = ca.blendingEnabled != 0;
            dst.writeMask = (MTLColorWriteMask)ca.writeMask;
            dst.rgbBlendOperation = (MTLBlendOperation)ca.rgbBlendOp;
            dst.alphaBlendOperation = (MTLBlendOperation)ca.alphaBlendOp;
            dst.sourceRGBBlendFactor = (MTLBlendFactor)ca.srcRGB;
            dst.destinationRGBBlendFactor = (MTLBlendFactor)ca.dstRGB;
            dst.sourceAlphaBlendFactor = (MTLBlendFactor)ca.srcAlpha;
            dst.destinationAlphaBlendFactor = (MTLBlendFactor)ca.dstAlpha;
        }
        if (d.numVtxAttrs || d.numVtxLayouts) {
            MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
            for (uint32_t i = 0; i < d.numVtxAttrs && i < 31; i++) {
                uint32_t idx = d.vtxAttrIndices[i];
                if (idx >= 31) continue;
                vd.attributes[idx].format = (MTLVertexFormat)d.vtxAttrs[i].format;
                vd.attributes[idx].offset = d.vtxAttrs[i].offset;
                vd.attributes[idx].bufferIndex = d.vtxAttrs[i].bufferIndex;
            }
            for (uint32_t i = 0; i < d.numVtxLayouts && i < 31; i++) {
                uint32_t idx = d.vtxLayoutIndices[i];
                if (idx >= 31) continue;
                vd.layouts[idx].stride = d.vtxLayouts[i].stride;
                vd.layouts[idx].stepFunction = (MTLVertexStepFunction)d.vtxLayouts[i].stepFunction;
                vd.layouts[idx].stepRate = d.vtxLayouts[i].stepRate ? d.vtxLayouts[i].stepRate : 1;
            }
            rpd.vertexDescriptor = vd;
        }
        if (!rpd.vertexFunction ||
            (!S().is_specialized(d.vertexFunction) && has_unspecialized_constants(rpd.vertexFunction)) ||
            (!S().is_specialized(d.fragmentFunction) && has_unspecialized_constants(rpd.fragmentFunction))) {
            if (g_trace) fprintf(stderr, "[metal] newRenderPipelineState: nil or unspecialized function (vh=%u v=%s vspec=%d vunspec=%d fh=%u f=%s fspec=%d funspec=%d)\n",
                                 d.vertexFunction, rpd.vertexFunction ? rpd.vertexFunction.name.UTF8String : "nil",
                                 (int)S().is_specialized(d.vertexFunction), (int)has_unspecialized_constants(rpd.vertexFunction),
                                 d.fragmentFunction, rpd.fragmentFunction ? rpd.fragmentFunction.name.UTF8String : "nil",
                                 (int)S().is_specialized(d.fragmentFunction), (int)has_unspecialized_constants(rpd.fragmentFunction));
            c.err = -1;
            break;
        }
        NSError* err = nil;
        id<MTLRenderPipelineState> pso = nil;
        @try {
            pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        } @catch (NSException* ex) {
            fprintf(stderr, "[metal] newRenderPipelineState exception: %s\n", ex.reason.UTF8String);
        }
        if (!pso) {
            if (g_trace) fprintf(stderr, "[metal] newRenderPipelineState failed: %s\n", err ? err.localizedDescription.UTF8String : "?");
            c.err = -1;
            break;
        }
        c.ret = S().add(pso);
        break;
    }
    case kMtlOpNewComputePipeline: {
        uint32_t fn_h = (uint32_t)c.a[0];
        id<MTLFunction> fn = S().get(fn_h);
        if (!fn || (!S().is_specialized(fn_h) && has_unspecialized_constants(fn))) { c.err = -1; break; }
        NSError* err = nil;
        id<MTLComputePipelineState> pso = nil;
        @try {
            pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        } @catch (NSException* ex) {
            fprintf(stderr, "[metal] newComputePipelineState exception: %s\n", ex.reason.UTF8String);
        }
        if (!pso) {
            if (g_trace) fprintf(stderr, "[metal] newComputePipelineState failed: %s\n", err ? err.localizedDescription.UTF8String : "?");
            c.err = -1;
            break;
        }
        c.ret = S().add(pso);
        break;
    }
    case kMtlOpComputePipelineInfo: {
        id<MTLComputePipelineState> pso = S().get(c.handle);
        if (!pso) { c.err = -1; break; }
        c.ret = ((uint64_t)pso.maxTotalThreadsPerThreadgroup & 0xffffffffULL) |
                (((uint64_t)pso.threadExecutionWidth & 0xffffffffULL) << 32);
        break;
    }

    // --- Render Command Encoder ---
    case kMtlOpNewRenderEncoder: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        MtlRenderPassDesc d{};
        if (!cb || !mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 8; i++) {
            const auto& ca = d.color[i];
            if (!ca.texture) continue;
            MTLRenderPassColorAttachmentDescriptor* dst = rpd.colorAttachments[i];
            dst.texture = S().get(ca.texture);
            if (ca.resolveTexture) dst.resolveTexture = S().get(ca.resolveTexture);
            dst.level = ca.level;
            dst.slice = ca.slice;
            dst.depthPlane = ca.depthPlane;
            dst.loadAction = (MTLLoadAction)ca.loadAction;
            dst.storeAction = (MTLStoreAction)ca.storeAction;
            dst.clearColor = MTLClearColorMake(ca.clearR, ca.clearG, ca.clearB, ca.clearA);
            std::lock_guard<std::mutex> g(S().mu);
            S().cbs[c.handle].write_textures.push_back(ca.texture);
            if (ca.resolveTexture) S().cbs[c.handle].write_textures.push_back(ca.resolveTexture);
        }
        if (d.depth.texture) {
            rpd.depthAttachment.texture = S().get(d.depth.texture);
            rpd.depthAttachment.level = d.depth.level;
            rpd.depthAttachment.slice = d.depth.slice;
            rpd.depthAttachment.depthPlane = d.depth.depthPlane;
            rpd.depthAttachment.loadAction = (MTLLoadAction)d.depth.loadAction;
            rpd.depthAttachment.storeAction = (MTLStoreAction)d.depth.storeAction;
            rpd.depthAttachment.clearDepth = d.depth.clearDepth;
        }
        if (d.stencil.texture) {
            rpd.stencilAttachment.texture = S().get(d.stencil.texture);
            rpd.stencilAttachment.level = d.stencil.level;
            rpd.stencilAttachment.slice = d.stencil.slice;
            rpd.stencilAttachment.depthPlane = d.stencil.depthPlane;
            rpd.stencilAttachment.loadAction = (MTLLoadAction)d.stencil.loadAction;
            rpd.stencilAttachment.storeAction = (MTLStoreAction)d.stencil.storeAction;
            rpd.stencilAttachment.clearStencil = d.stencil.clearStencil;
        }
        if (d.renderTargetWidth) rpd.renderTargetWidth = d.renderTargetWidth;
        if (d.renderTargetHeight) rpd.renderTargetHeight = d.renderTargetHeight;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        uint32_t h = S().add(enc);
        if (h) { std::lock_guard<std::mutex> g(S().mu); S().enc_cb[h] = c.handle; }
        c.ret = h;
        break;
    }
    case kMtlOpEncEndEncoding: {
        id<MTLCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc endEncoding];
        break;
    }
    case kMtlOpRenderSetPipeline: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        id<MTLRenderPipelineState> pso = S().get((uint32_t)c.a[0]);
        if (enc && pso) [enc setRenderPipelineState:pso];
        break;
    }
    case kMtlOpRenderSetDepthStencil: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        id<MTLDepthStencilState> ds = S().get((uint32_t)c.a[0]);
        if (enc && ds) [enc setDepthStencilState:ds];
        break;
    }
    case kMtlOpRenderSetViewport: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        MtlViewport vp{};
        if (enc && mem.read((uint32_t)c.a[0], &vp, sizeof(vp)))
            [enc setViewport:{vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar}];
        break;
    }
    case kMtlOpRenderSetScissor: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        MtlScissor sc{};
        if (enc && mem.read((uint32_t)c.a[0], &sc, sizeof(sc)))
            [enc setScissorRect:{(NSUInteger)sc.x, (NSUInteger)sc.y, (NSUInteger)sc.width, (NSUInteger)sc.height}];
        break;
    }
    case kMtlOpRenderSetCullMode: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        if (enc) {
            if (c.a[0] != 0xffffffffULL) [enc setCullMode:(MTLCullMode)c.a[0]];
            if (c.a[1] != 0xffffffffULL) [enc setFrontFacingWinding:(MTLWinding)c.a[1]];
        }
        break;
    }
    case kMtlOpRenderSetBlendColor: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        float rgba[4] = {};
        if (enc && mem.read((uint32_t)c.a[0], rgba, sizeof(rgba)))
            [enc setBlendColorRed:rgba[0] green:rgba[1] blue:rgba[2] alpha:rgba[3]];
        break;
    }
    case kMtlOpRenderSetStencilRef: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc setStencilFrontReferenceValue:(uint32_t)c.a[0] backReferenceValue:(uint32_t)c.a[1]];
        break;
    }
    case kMtlOpRenderSetVertexBuffer: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        uint32_t bh = (uint32_t)c.a[0];
        id<MTLBuffer> buf = S().get(bh);
        if (enc) {
            [enc setVertexBuffer:buf offset:(NSUInteger)c.a[1] atIndex:(NSUInteger)c.a[2]];
            if (bh) {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().enc_cb.find(c.handle);
                if (it != S().enc_cb.end()) S().cbs[it->second].read_buffers.push_back(bh);
            }
        }
        break;
    }
    case kMtlOpRenderSetVertexBufOffset: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc setVertexBufferOffset:(NSUInteger)c.a[0] atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpRenderSetVertexBytes: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        size_t len = (size_t)c.a[1];
        if (enc && len && len <= 4096) {
            uint8_t tmp[4096];
            if (mem.read((uint32_t)c.a[0], tmp, len))
                [enc setVertexBytes:tmp length:len atIndex:(NSUInteger)c.a[2]];
        }
        break;
    }
    case kMtlOpRenderSetFragmentBuffer: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        uint32_t bh = (uint32_t)c.a[0];
        id<MTLBuffer> buf = S().get(bh);
        if (enc) {
            [enc setFragmentBuffer:buf offset:(NSUInteger)c.a[1] atIndex:(NSUInteger)c.a[2]];
            if (bh) {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().enc_cb.find(c.handle);
                if (it != S().enc_cb.end()) S().cbs[it->second].read_buffers.push_back(bh);
            }
        }
        break;
    }
    case kMtlOpRenderSetFragmentBufOffset: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc setFragmentBufferOffset:(NSUInteger)c.a[0] atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpRenderSetFragmentBytes: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        size_t len = (size_t)c.a[1];
        if (enc && len && len <= 4096) {
            uint8_t tmp[4096];
            if (mem.read((uint32_t)c.a[0], tmp, len))
                [enc setFragmentBytes:tmp length:len atIndex:(NSUInteger)c.a[2]];
        }
        break;
    }
    case kMtlOpRenderSetVertexTex: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        uint32_t th = (uint32_t)c.a[0];
        id<MTLTexture> tex = S().get(th);
        if (th) {
            TexRec tr{};
            bool need = false;
            {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().texs.find(th);
                if (it != S().texs.end() && it->second.iosurface_id && S().gfx) {
                    auto surf = S().gfx->find(it->second.iosurface_id);
                    if (surf && surf->seed != it->second.synced_seed) {
                        it->second.synced_seed = surf->seed;
                        tr = it->second;
                        need = true;
                    }
                }
            }
            if (need) sync_tex_from_iosurface(tr);
        }
        if (enc) [enc setVertexTexture:tex atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpRenderSetFragmentTex: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        uint32_t th = (uint32_t)c.a[0];
        id<MTLTexture> tex = S().get(th);
        if (th) {
            TexRec tr{};
            bool need = false;
            {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().texs.find(th);
                if (it != S().texs.end() && it->second.iosurface_id && S().gfx) {
                    auto surf = S().gfx->find(it->second.iosurface_id);
                    if (surf && surf->seed != it->second.synced_seed) {
                        it->second.synced_seed = surf->seed;
                        tr = it->second;
                        need = true;
                    }
                }
            }
            if (need) sync_tex_from_iosurface(tr);
        }
        if (enc) [enc setFragmentTexture:tex atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpRenderSetVertexSamp: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        id<MTLSamplerState> s = S().get((uint32_t)c.a[0]);
        if (enc) [enc setVertexSamplerState:s atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpRenderSetFragmentSamp: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        id<MTLSamplerState> s = S().get((uint32_t)c.a[0]);
        if (enc) [enc setFragmentSamplerState:s atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpRenderDrawPrimitives: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc drawPrimitives:(MTLPrimitiveType)c.a[0]
                         vertexStart:(NSUInteger)c.a[1]
                         vertexCount:(NSUInteger)c.a[2]
                       instanceCount:(NSUInteger)(c.a[3] ? c.a[3] : 1)
                        baseInstance:(NSUInteger)c.a[4]];
        break;
    }
    case kMtlOpRenderDrawIndexed: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        id<MTLBuffer> ibuf = S().get((uint32_t)c.a[3]);
        if (enc && ibuf) {
            {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().enc_cb.find(c.handle);
                if (it != S().enc_cb.end()) S().cbs[it->second].read_buffers.push_back((uint32_t)c.a[3]);
            }
            [enc drawIndexedPrimitives:(MTLPrimitiveType)c.a[0]
                            indexCount:(NSUInteger)c.a[1]
                             indexType:(MTLIndexType)c.a[2]
                           indexBuffer:ibuf
                     indexBufferOffset:(NSUInteger)c.a[4]
                         instanceCount:(NSUInteger)(c.a[5] ? c.a[5] : 1)
                            baseVertex:(NSInteger)c.a[6]
                          baseInstance:(NSUInteger)c.a[7]];
        }
        break;
    }
    case kMtlOpRenderSetDepthBias: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        float p[3] = {};
        if (enc && mem.read((uint32_t)c.a[0], p, sizeof(p)))
            [enc setDepthBias:p[0] slopeScale:p[1] clamp:p[2]];
        break;
    }
    case kMtlOpRenderSetTriangleFill: {
        id<MTLRenderCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc setTriangleFillMode:(MTLTriangleFillMode)c.a[0]];
        break;
    }

    // --- Blit Command Encoder ---
    case kMtlOpNewBlitEncoder: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        id<MTLBlitCommandEncoder> enc = cb ? [cb blitCommandEncoder] : nil;
        uint32_t h = S().add(enc);
        if (h) { std::lock_guard<std::mutex> g(S().mu); S().enc_cb[h] = c.handle; }
        c.ret = h;
        break;
    }
    case kMtlOpBlitCopyTexToTex: {
        id<MTLBlitCommandEncoder> enc = S().get(c.handle);
        MtlBlitTexCopy d{};
        if (!enc || !mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        id<MTLTexture> src = S().get(d.srcTex), dst = S().get(d.dstTex);
        if (src && dst) {
            [enc copyFromTexture:src sourceSlice:d.srcSlice sourceLevel:d.srcLevel
                    sourceOrigin:MTLOriginMake(d.srcX, d.srcY, d.srcZ)
                      sourceSize:MTLSizeMake(d.w, d.h, d.d ? d.d : 1)
                       toTexture:dst destinationSlice:d.dstSlice destinationLevel:d.dstLevel
               destinationOrigin:MTLOriginMake(d.dstX, d.dstY, d.dstZ)];
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().enc_cb.find(c.handle);
            if (it != S().enc_cb.end()) S().cbs[it->second].write_textures.push_back(d.dstTex);
        }
        break;
    }
    case kMtlOpBlitCopyBufToTex: {
        id<MTLBlitCommandEncoder> enc = S().get(c.handle);
        MtlBlitBufTex d{};
        if (!enc || !mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        id<MTLBuffer> buf = S().get(d.buf);
        id<MTLTexture> tex = S().get(d.tex);
        if (buf && tex) {
            [enc copyFromBuffer:buf sourceOffset:(NSUInteger)d.bufOffset
              sourceBytesPerRow:(NSUInteger)d.bufBPR sourceBytesPerImage:(NSUInteger)d.bufBPI
                     sourceSize:MTLSizeMake(d.w, d.h, d.d ? d.d : 1)
                      toTexture:tex destinationSlice:d.texSlice destinationLevel:d.texLevel
              destinationOrigin:MTLOriginMake(d.x, d.y, d.z)
                        options:(MTLBlitOption)d.options];
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().enc_cb.find(c.handle);
            if (it != S().enc_cb.end()) S().cbs[it->second].write_textures.push_back(d.tex);
        }
        break;
    }
    case kMtlOpBlitCopyTexToBuf: {
        id<MTLBlitCommandEncoder> enc = S().get(c.handle);
        MtlBlitBufTex d{};
        if (!enc || !mem.read((uint32_t)c.a[0], &d, sizeof(d))) { c.err = -1; break; }
        id<MTLTexture> tex = S().get(d.tex);
        id<MTLBuffer> buf = S().get(d.buf);
        if (buf && tex) {
            [enc copyFromTexture:tex sourceSlice:d.texSlice sourceLevel:d.texLevel
                    sourceOrigin:MTLOriginMake(d.x, d.y, d.z)
                      sourceSize:MTLSizeMake(d.w, d.h, d.d ? d.d : 1)
                        toBuffer:buf destinationOffset:(NSUInteger)d.bufOffset
               destinationBytesPerRow:(NSUInteger)d.bufBPR destinationBytesPerImage:(NSUInteger)d.bufBPI
                         options:(MTLBlitOption)d.options];
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().enc_cb.find(c.handle);
            if (it != S().enc_cb.end()) S().cbs[it->second].write_buffers.push_back(d.buf);
        }
        break;
    }
    case kMtlOpBlitCopyBufToBuf: {
        id<MTLBlitCommandEncoder> enc = S().get(c.handle);
        id<MTLBuffer> src = S().get((uint32_t)c.a[0]), dst = S().get((uint32_t)c.a[2]);
        if (enc && src && dst) {
            [enc copyFromBuffer:src sourceOffset:(NSUInteger)c.a[1] toBuffer:dst destinationOffset:(NSUInteger)c.a[3] size:(NSUInteger)c.a[4]];
            std::lock_guard<std::mutex> g(S().mu);
            auto it = S().enc_cb.find(c.handle);
            if (it != S().enc_cb.end()) {
                S().cbs[it->second].read_buffers.push_back((uint32_t)c.a[0]);
                S().cbs[it->second].write_buffers.push_back((uint32_t)c.a[2]);
            }
        }
        break;
    }
    case kMtlOpBlitFillBuffer: {
        id<MTLBlitCommandEncoder> enc = S().get(c.handle);
        id<MTLBuffer> buf = S().get((uint32_t)c.a[0]);
        if (enc && buf) [enc fillBuffer:buf range:NSMakeRange((NSUInteger)c.a[1], (NSUInteger)c.a[2]) value:(uint8_t)c.a[3]];
        break;
    }
    case kMtlOpBlitGenMipmaps: {
        id<MTLBlitCommandEncoder> enc = S().get(c.handle);
        id<MTLTexture> tex = S().get((uint32_t)c.a[0]);
        if (enc && tex) [enc generateMipmapsForTexture:tex];
        break;
    }

    // --- Compute Command Encoder ---
    case kMtlOpNewComputeEncoder: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
        uint32_t h = S().add(enc);
        if (h) { std::lock_guard<std::mutex> g(S().mu); S().enc_cb[h] = c.handle; }
        c.ret = h;
        break;
    }
    case kMtlOpComputeSetPipeline: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        id<MTLComputePipelineState> pso = S().get((uint32_t)c.a[0]);
        if (enc && pso) [enc setComputePipelineState:pso];
        break;
    }
    case kMtlOpComputeSetBuffer: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        uint32_t bh = (uint32_t)c.a[0];
        id<MTLBuffer> buf = S().get(bh);
        if (enc) {
            [enc setBuffer:buf offset:(NSUInteger)c.a[1] atIndex:(NSUInteger)c.a[2]];
            if (bh) {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().enc_cb.find(c.handle);
                if (it != S().enc_cb.end()) {
                    S().cbs[it->second].read_buffers.push_back(bh);
                    S().cbs[it->second].write_buffers.push_back(bh);
                }
            }
        }
        break;
    }
    case kMtlOpComputeSetBufOffset: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc setBufferOffset:(NSUInteger)c.a[0] atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpComputeSetBytes: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        size_t len = (size_t)c.a[1];
        if (enc && len && len <= 4096) {
            uint8_t tmp[4096];
            if (mem.read((uint32_t)c.a[0], tmp, len))
                [enc setBytes:tmp length:len atIndex:(NSUInteger)c.a[2]];
        }
        break;
    }
    case kMtlOpComputeSetTex: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        uint32_t th = (uint32_t)c.a[0];
        id<MTLTexture> tex = S().get(th);
        if (enc) {
            [enc setTexture:tex atIndex:(NSUInteger)c.a[1]];
            if (th) {
                std::lock_guard<std::mutex> g(S().mu);
                auto it = S().enc_cb.find(c.handle);
                auto tit = S().texs.find(th);
                if (it != S().enc_cb.end() && tit != S().texs.end() && tit->second.iosurface_id)
                    S().cbs[it->second].write_textures.push_back(th);
            }
        }
        break;
    }
    case kMtlOpComputeSetSamp: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        id<MTLSamplerState> s = S().get((uint32_t)c.a[0]);
        if (enc) [enc setSamplerState:s atIndex:(NSUInteger)c.a[1]];
        break;
    }
    case kMtlOpComputeDispatchTG: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        MtlDispatchDesc d{};
        if (enc && mem.read((uint32_t)c.a[0], &d, sizeof(d)))
            [enc dispatchThreadgroups:MTLSizeMake(d.gx, d.gy, d.gz) threadsPerThreadgroup:MTLSizeMake(d.tx, d.ty, d.tz)];
        break;
    }
    case kMtlOpComputeDispatchThreads: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        MtlDispatchDesc d{};
        if (enc && mem.read((uint32_t)c.a[0], &d, sizeof(d)))
            [enc dispatchThreads:MTLSizeMake(d.gx, d.gy, d.gz) threadsPerThreadgroup:MTLSizeMake(d.tx, d.ty, d.tz)];
        break;
    }
    case kMtlOpComputeSetTGMemLen: {
        id<MTLComputeCommandEncoder> enc = S().get(c.handle);
        if (enc) [enc setThreadgroupMemoryLength:(NSUInteger)c.a[0] atIndex:(NSUInteger)c.a[1]];
        break;
    }

    // --- Sync ---
    case kMtlOpNewFence: {
        c.ret = S().add([dev newFence]);
        break;
    }
    case kMtlOpNewEvent: {
        c.ret = S().add([dev newEvent]);
        break;
    }
    case kMtlOpCmdBufEncodeSignalEvent: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        id<MTLEvent> ev = S().get((uint32_t)c.a[0]);
        if (cb && ev) [cb encodeSignalEvent:ev value:c.a[1]];
        break;
    }
    case kMtlOpCmdBufEncodeWaitEvent: {
        id<MTLCommandBuffer> cb = S().get(c.handle);
        id<MTLEvent> ev = S().get((uint32_t)c.a[0]);
        if (cb && ev) [cb encodeWaitForEvent:ev value:c.a[1]];
        break;
    }
    case kMtlOpLog: {
        size_t len = std::min<size_t>((size_t)c.a[1], 512);
        std::string s(len, '\0');
        if (len && mem.read((uint32_t)c.a[0], s.data(), len)) {
            fprintf(stderr, "[metal-guest] %s\n", s.c_str());
        }
        break;
    }

    default:
        if (g_trace) fprintf(stderr, "[metal] unknown op %u\n", c.op);
        c.err = -1;
        break;
    }
}

}  // namespace

void init(std::shared_ptr<gfx::Gfx> gfx) {
    @autoreleasepool {
        S().gfx = std::move(gfx);
        S().dev = MTLCreateSystemDefaultDevice();
        if (S().dev)
            fprintf(stderr, "ios-user: Metal host bridge ready (%s)\n", S().dev.name.UTF8String);
        else
            fprintf(stderr, "ios-user: Metal host bridge: no host MTLDevice\n");
    }
}

void dispatch(mem::GuestMem& mem, uint32_t call_addr) {
    @autoreleasepool {
        MtlCall c{};
        if (!mem.read(call_addr, &c, sizeof(c))) return;
        handle_call(mem, c);
        mem.write(call_addr, &c, sizeof(c));
    }
}

}  // namespace metal
