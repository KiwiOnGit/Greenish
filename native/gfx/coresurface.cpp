// IOCoreSurfaceRoot user client (IOSurface.framework's IOSurfaceClient* calls). CONTRACTS.md has the table.
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "gfx.h"

// GL bridge (native/gles): a written surface makes bound surface textures compare their memory
// again. Weak: absent when the core is built without the bridge (IOS_USER_GLES=OFF).
extern "C" void gles_ios_surface_written(void) __attribute__((weak));
static inline void surfaceWritten() { if (gles_ios_surface_written) gles_ios_surface_written(); }

namespace gfx {
namespace {

// ---- OSSerializeBinary (0x000000d3) -> OSSerialize XML (iOS 10+ / iOS 13 IOSurfaceClient) -------
std::string osBinOrXml(const uint8_t* p, size_t n) {
    if (!p || !n) return {};
    if (n < 4 || !(p[0] == 0xd3 && p[1] == 0 && p[2] == 0 && p[3] == 0))
        return std::string((const char*)p, strnlen((const char*)p, n));
    size_t pos = 4;
    std::vector<std::string> objs;
    auto esc = [](const std::string& s) {
        std::string r;
        r.reserve(s.size());
        for (char c : s) {
            if (c == '&') r += "&amp;";
            else if (c == '<') r += "&lt;";
            else if (c == '>') r += "&gt;";
            else r.push_back(c);
        }
        return r;
    };
    std::function<std::string(bool&, bool)> rd = [&](bool& end_col, bool as_key) -> std::string {
        end_col = false;
        if (pos + 4 > n) return {};
        uint32_t tag = 0;
        memcpy(&tag, p + pos, 4);
        pos += 4;
        end_col = (tag & 0x80000000u) != 0;
        uint32_t type = (tag >> 24) & 0x1fu;
        uint32_t len = tag & 0x00ffffffu;
        switch (type) {
            case 1: {  // kOSSerializeDictionary
                size_t idx = objs.size();
                objs.push_back({});
                std::string s = "<dict>";
                if (len > 0) {
                    while (pos + 4 <= n) {
                        bool ek = false, ev = false;
                        std::string k = rd(ek, true);
                        if (k.empty()) break;
                        std::string v = rd(ev, false);
                        s += "<key>" + esc(k) + "</key>" + v;
                        if (ev) break;
                    }
                }
                s += "</dict>";
                objs[idx] = s;
                return s;
            }
            case 2:
            case 3: {  // kOSSerializeArray / kOSSerializeSet
                size_t idx = objs.size();
                objs.push_back({});
                std::string s = "<array>";
                if (len > 0) {
                    while (pos + 4 <= n) {
                        bool ee = false;
                        std::string el = rd(ee, false);
                        if (el.empty()) break;
                        s += el;
                        if (ee) break;
                    }
                }
                s += "</array>";
                objs[idx] = s;
                return s;
            }
            case 4: {  // kOSSerializeNumber (64-bit value follows)
                if (pos + 8 > n) return {};
                uint64_t num = 0;
                memcpy(&num, p + pos, 8);
                pos += 8;
                char buf[64];
                snprintf(buf, sizeof buf, "<integer size=\"%u\">0x%llx</integer>", len ? len : 64u,
                         (unsigned long long)num);
                std::string s(buf);
                objs.push_back(s);
                return s;
            }
            case 8:
            case 9: {  // kOSSerializeSymbol / kOSSerializeString
                if (pos + len > n) return {};
                size_t slen = len;
                if (type == 8 && slen && p[pos + slen - 1] == 0) slen--;
                std::string raw((const char*)(p + pos), slen);
                pos += (len + 3u) & ~3u;
                std::string s = as_key ? raw : ("<string>" + esc(raw) + "</string>");
                objs.push_back(as_key ? ("<string>" + esc(raw) + "</string>") : s);
                return s;
            }
            case 10: {  // kOSSerializeData
                if (pos + len > n) return {};
                pos += (len + 3u) & ~3u;
                std::string s = "<data></data>";
                objs.push_back(s);
                return s;
            }
            case 11: {  // kOSSerializeBoolean
                std::string s = len ? "<true/>" : "<false/>";
                objs.push_back(s);
                return s;
            }
            case 12: {  // kOSSerializeObject (back-reference)
                if (len >= objs.size()) return {};
                if (as_key) {
                    const std::string& o = objs[len];
                    if (o.size() >= 17 && o.compare(0, 8, "<string>") == 0)
                        return o.substr(8, o.size() - 17);
                }
                return objs[len];
            }
            default:
                return {};
        }
    };
    bool dummy = false;
    return rd(dummy, false);
}

// ---- minimal IOCFSerialize XML reader: top-level <dict> -> key -> raw value XML -------------------
// Values are kept as their raw element text; ints are parsed on demand. Nested dicts/arrays are
// matched by depth so a raw value is always one balanced element.
size_t skipElement(const std::string& x, size_t p) {
    // x[p] == '<'. Returns index just past the matching close (or the self-closing tag).
    size_t gt = x.find('>', p);
    if (gt == std::string::npos) return x.size();
    if (x[gt - 1] == '/') return gt + 1;
    size_t sp = x.find_first_of(" >", p + 1);
    std::string tag = x.substr(p + 1, sp - p - 1);
    int depth = 1;
    size_t q = gt + 1;
    while (depth > 0) {
        size_t lt = x.find('<', q);
        if (lt == std::string::npos) return x.size();
        size_t e = x.find('>', lt);
        if (e == std::string::npos) return x.size();
        bool close = x[lt + 1] == '/';
        bool self = x[e - 1] == '/';
        size_t ns = x.find_first_of(" >/", lt + (close ? 2 : 1));
        std::string t = x.substr(lt + (close ? 2 : 1), ns - lt - (close ? 2 : 1));
        if (t == tag && !self) depth += close ? -1 : 1;
        q = e + 1;
    }
    return q;
}

std::map<std::string, std::string> parseDict(const std::string& x) {
    std::map<std::string, std::string> m;
    size_t p = x.find("<dict");
    if (p == std::string::npos) return m;
    p = x.find('>', p) + 1;
    for (;;) {
        size_t k = x.find("<key>", p);
        if (k == std::string::npos) break;
        size_t ke = x.find("</key>", k);
        std::string key = x.substr(k + 5, ke - k - 5);
        size_t v = x.find('<', ke + 6);
        if (v == std::string::npos) break;
        size_t ve = skipElement(x, v);
        m[key] = x.substr(v, ve - v);
        p = ve;
    }
    return m;
}

// IOCFSerialize writes a repeated value once with ID="n" and later as <integer IDREF="n"/>.
// The document being parsed (set by create) resolves such references.
thread_local const std::string* gDoc = nullptr;
std::string deref(const std::string& v) {
    size_t r = v.find("IDREF=\"");
    if (r == std::string::npos || r > v.find('>') || !gDoc) return v;  // only a reference element itself
    static bool off = getenv("IOSUSER_NO_IDREF") != nullptr;
    if (off) return v;
    size_t e = v.find('"', r + 7);
    std::string pat = " ID=\"" + v.substr(r + 7, e - r - 7) + "\"";
    size_t at = gDoc->find(pat);
    if (at == std::string::npos) return v;
    size_t lt = gDoc->rfind('<', at);
    std::string res = gDoc->substr(lt, skipElement(*gDoc, lt) - lt);
    if (getenv("IOSUSER_IDREF_TRACE")) fprintf(stderr, "[gfx] idref %s -> %s\n", v.c_str(), res.c_str());
    return res;
}

bool xmlInt(const std::map<std::string, std::string>& d, const char* k, uint64_t& out) {
    auto it = d.find(k);
    if (it == d.end()) return false;
    const std::string v = deref(it->second);
    size_t a = v.find('>');
    if (v.compare(0, 8, "<integer") != 0 || a == std::string::npos) return false;
    out = strtoull(v.c_str() + a + 1, nullptr, 0);
    return true;
}
bool xmlTrue(const std::map<std::string, std::string>& d, const char* k) {
    auto it = d.find(k);
    return it != d.end() && it->second.compare(0, 6, "<true/") == 0;
}

uint16_t bpeForFormat(uint32_t f) {
    switch (f) {
        case 0x52476641:  // 'RGfA' (RGBA32Float)
            return 16;
        case 0x52476841: case 0x42473136: case 0x72676261:  // 'RGhA' (RGBA16Float), 16-bit RGBA
            return 8;
        case 0x4c353635: case 0x53353635: case 0x35363553: case 0x4c353535: case 0x35353531:  // 565/555 family
        case 0x4c303068: case 0x4c303136: case 0x32433038:  // 'L00h' (R16Float), 'L016', '2C08' (RG8)
            return 2;
        case 0x4c303038: case 0x00000008: return 1;
        default: return 4;
    }
}

inline uint32_t get32(const void* p) { uint32_t v; memcpy(&v, p, 4); return v; }

struct CoreSurfaceClient : UserClient {
    std::shared_ptr<Gfx> g;
    uint32_t boundId = 0;   // iOS 6 IOSurfaceCreateMachPort: the connection is opened with connect_type = surface id
    // A port client retains its surface (as in the kernel): the creator may release it before the receiver looks
    // it up (the camera's JPEG).
    bool retained = false;
    CoreSurfaceClient(std::shared_ptr<Gfx> gg, uint32_t type) : g(std::move(gg)), boundId(type) {
        if (!boundId) return;
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto s = g->find(boundId)) { s->refs++; retained = true; }
    }
    ~CoreSurfaceClient() override {
        if (host) g->dropHost(host);  // the connection's UserClientHost dies with the connection
        if (!retained) return;
        std::lock_guard<std::mutex> lk(g->mu);
        auto s = g->find(boundId);
        if (s && s->id != 1 && --s->refs == 0) {
            if (s->hasHost() && s->hostSize) {
                for (auto& kv : s->maps)
                    if (kv.first && kv.first->unmap_shared && kv.second)
                        kv.first->unmap_shared(kv.second, s->hostSize);
                s->maps.clear();
            }
            g->surfaces.erase(s->id);
        }
    }
    void hostGone(UserClientHost* h) override { g->dropHost(h); }

    // Map the surface into the calling task and describe it there. The caller differs from the opener for
    // IOSurfaceCreateMachPort connections: the creator opens it, the task the port is sent to calls sel 0.
    int infoOut(Surface& s, void* structOut, size_t* structOutSize) {
        UserClientHost* h = caller ? caller : host;
        if (!g->ensureMapped(s, h)) return kIOReturnNoMemory;
        // iOS 3 passes 0x4b8 (no tile-mode byte at +0x4b8); iOS 4 passes kInfoSize.
        if (!structOut || !structOutSize || *structOutSize < kInfoSizeV3) return kIOReturnBadArgument;
        if (*structOutSize >= kInfoSize13) {
            uint8_t info13[kInfoSize13];
            g->fillInfo13(s, h, info13);
            memcpy(structOut, info13, kInfoSize13);
            *structOutSize = kInfoSize13;
            return kIOReturnSuccess;
        }
        uint8_t info[kInfoSize];
        g->fillInfo(s, h, info);
        size_t n = std::min(*structOutSize, (size_t)kInfoSize);
        memcpy(structOut, info, n);
        *structOutSize = n;
        return kIOReturnSuccess;
    }

    int create(const std::string& xml, void* out, size_t* outSize) {
        gDoc = &xml;
        if (getenv("IOSUSER_IDREF_TRACE")) fprintf(stderr, "[gfx] create xml=%s\n", xml.c_str());
        struct Reset { ~Reset() { gDoc = nullptr; } } reset;
        auto d = parseDict(xml);
        auto s = std::make_shared<Surface>();
        uint64_t v = 0;
        if (xmlInt(d, "IOSurfaceWidth", v)) s->width = (uint32_t)v;
        if (xmlInt(d, "IOSurfaceHeight", v)) s->height = (uint32_t)v;
        if (xmlInt(d, "IOSurfacePixelFormat", v)) s->pixelFormat = (uint32_t)v;
        s->bytesPerElement = xmlInt(d, "IOSurfaceBytesPerElement", v) ? (uint16_t)v : bpeForFormat(s->pixelFormat);
        if (xmlInt(d, "IOSurfaceElementWidth", v)) s->elemW = (uint8_t)v;
        if (xmlInt(d, "IOSurfaceElementHeight", v)) s->elemH = (uint8_t)v;
        uint32_t minRow = (s->width + s->elemW - 1) / s->elemW * s->bytesPerElement;
        s->bytesPerRow = xmlInt(d, "IOSurfaceBytesPerRow", v) ? (uint32_t)v : (minRow + 31) & ~31u;
        if (xmlInt(d, "IOSurfaceOffset", v)) s->offset = (uint32_t)v;
        uint32_t rows = (s->height + s->elemH - 1) / (s->elemH ? s->elemH : 1);
        s->allocSize = xmlInt(d, "IOSurfaceAllocSize", v) ? (uint32_t)v : s->offset + s->bytesPerRow * rows;
        if (xmlInt(d, "IOSurfaceAddress", v)) { s->address = (uint32_t)v; s->wrapped = true; }
        // IOSurfacePlaneInfo: <array> of plane <dict>s (CoreVideo's '420v' pixel buffers).
        auto pit = d.find("IOSurfacePlaneInfo");
        if (pit != d.end()) {
            const std::string arr = deref(pit->second);
            size_t q = arr.find('>') + 1;
            for (;;) {
                size_t lt = arr.find("<dict", q);
                if (lt == std::string::npos) break;
                size_t end = skipElement(arr, lt);
                auto pd = parseDict(arr.substr(lt, end - lt));
                Surface::Plane pl;
                if (xmlInt(pd, "IOSurfacePlaneWidth", v)) pl.width = (uint32_t)v;
                if (xmlInt(pd, "IOSurfacePlaneHeight", v)) pl.height = (uint32_t)v;
                if (xmlInt(pd, "IOSurfacePlaneBytesPerRow", v)) pl.bytesPerRow = (uint32_t)v;
                if (xmlInt(pd, "IOSurfacePlaneOffset", v)) pl.offset = (uint32_t)v;
                if (xmlInt(pd, "IOSurfacePlaneSize", v)) pl.size = (uint32_t)v;
                if (xmlInt(pd, "IOSurfacePlaneBytesPerElement", v)) pl.bytesPerElement = (uint16_t)v;
                if (xmlInt(pd, "IOSurfacePlaneElementWidth", v)) pl.elemW = (uint8_t)v;
                if (xmlInt(pd, "IOSurfacePlaneElementHeight", v)) pl.elemH = (uint8_t)v;
                s->planes.push_back(pl);
                q = end;
            }
            if (getenv("IOSUSER_SURF_PLANES"))
                fprintf(stderr, "[gfx] planar create fmt=%08x %ux%u planes=%zu xml=%s\n", s->pixelFormat, s->width, s->height,
                        s->planes.size(), xml.c_str());
            if (!s->planes.empty()) {
                // No top-level geometry (backboardd's rotated '420v' targets): describe plane 0 there too,
                // as readers that ignore the planes then still walk the luma rows at the right stride.
                if (!xmlInt(d, "IOSurfaceBytesPerRow", v)) s->bytesPerRow = s->planes[0].bytesPerRow;
                if (!xmlInt(d, "IOSurfaceBytesPerElement", v)) s->bytesPerElement = s->planes[0].bytesPerElement;
                const auto& lp = s->planes.back();
                uint32_t need = lp.offset + (lp.size ? lp.size : lp.bytesPerRow * lp.height);
                if (s->allocSize < need) s->allocSize = need;
            }
        }
        s->global = xmlTrue(d, "IOSurfaceIsGlobal");
        s->tiled = false;  // IOSurfaceBufferTileMode: we never tile; report linear
        if (!s->allocSize) s->allocSize = 0x1000;
        std::lock_guard<std::mutex> lk(g->mu);
        s->id = g->nextId++;
        g->surfaces[s->id] = s;
        if (g->cfg.trace)
            fprintf(stderr, "[gfx] IOSurface create id=%u %ux%u fmt=%08x bpr=%u size=0x%x bpe=%u planes=%zu addr=%x\n", s->id, s->width,
                    s->height, s->pixelFormat, s->bytesPerRow, s->allocSize, s->bytesPerElement, s->planes.size(), s->address);
        int r = infoOut(*s, out, outSize);
        if (r) g->surfaces.erase(s->id);
        return r;
    }

    // ---- iPhone OS 1.x CoreSurface (1A543a CoreSurface.framework, disassembled) ----
    // 0 create(IOCFSerialize XML, IOCSBuffer* keys) -> u32 id; 6 create{w, h, fmt, pitch, allocSize, address} -> u32 id
    // (the fast path when only those keys and IOCSBufferGlobal are set); 1 release(id); 4 lookup(id), nothing out;
    // 2 lock{id, options} -> 424-byte info; 3 unlock(id, options); 5/8 YCbCr matrix set/get(id[, m]).
    // Info (CoreSurfaceClientBuffer + 8): +0 base, +4 allocSize, +8 width, +0xc height, +0x10 bytesPerRow,
    // +0x14 offset (base address = base + offset), +0x18 pixel format, +0x20 plane count, 24-byte plane records
    // from +0x24 (+4 width, +8 height, +0x10 offset, +0x14 bytes per row).
    static constexpr size_t kInfoSizeV1 = 424;
    std::shared_ptr<Surface> newSurfaceV1(uint32_t w, uint32_t h, uint32_t fmt, uint32_t pitch, uint32_t alloc, uint32_t addr, bool global) {
        auto s = std::make_shared<Surface>();
        s->width = w; s->height = h; s->pixelFormat = fmt;
        s->bytesPerElement = bpeForFormat(fmt);
        s->bytesPerRow = pitch ? pitch : ((w * s->bytesPerElement + 31) & ~31u);
        s->allocSize = alloc ? alloc : s->bytesPerRow * h;
        if (!s->allocSize) s->allocSize = 0x1000;
        if (addr) { s->address = addr; s->wrapped = true; }
        s->global = global;
        std::lock_guard<std::mutex> lk(g->mu);
        s->id = g->nextId++;
        g->surfaces[s->id] = s;
        if (g->cfg.trace)
            fprintf(stderr, "[gfx] CoreSurface(v1) create id=%u %ux%u fmt=%08x pitch=%u size=0x%x addr=%x\n", s->id, w, h, fmt,
                    s->bytesPerRow, s->allocSize, addr);
        return s;
    }
    int externalMethodV1(uint32_t sel, const uint64_t* sIn, uint32_t nIn, const void* stIn, size_t stInSize,
                         uint64_t* sOut, uint32_t* nOut, void* stOut, size_t* stOutSize, size_t outCap) {
        const uint8_t* in = (const uint8_t*)stIn;
        auto idOut = [&](uint32_t id) {
            if (!stOut || outCap < 4) return kIOReturnBadArgument;
            memcpy(stOut, &id, 4);
            *stOutSize = 4;
            return kIOReturnSuccess;
        };
        switch (sel) {
            case 0: {  // create(XML)
                if (!stIn || !stInSize) return kIOReturnBadArgument;
                std::string xml((const char*)stIn, strnlen((const char*)stIn, stInSize));
                gDoc = &xml;
                struct Reset { ~Reset() { gDoc = nullptr; } } reset;
                auto d = parseDict(xml);
                uint64_t w = 0, h = 0, f = 0, p = 0, a = 0, ad = 0, off = 0;
                xmlInt(d, "IOCSBufferWidth", w); xmlInt(d, "IOCSBufferHeight", h); xmlInt(d, "IOCSBufferPixelFormat", f);
                xmlInt(d, "IOCSBufferPitch", p); xmlInt(d, "IOCSBufferAllocSize", a); xmlInt(d, "IOCSBufferAddress", ad);
                xmlInt(d, "IOCSBufferOffset", off);
                if (g->cfg.trace || getenv("IOSUSER_SURF_PLANES")) fprintf(stderr, "[gfx] CoreSurface(v1) create xml=%s\n", xml.c_str());
                auto s = newSurfaceV1((uint32_t)w, (uint32_t)h, (uint32_t)f, (uint32_t)p, (uint32_t)a, (uint32_t)ad, xmlTrue(d, "IOCSBufferGlobal"));
                s->offset = (uint32_t)off;
                // IOCSBufferPlaneInfo: <array> of plane <dict>s (CoreVideo's planar 'y420' buffers; the 2.x keys are
                // cut to 20 characters: IOCSBufferPlaneHeigh).
                auto pit = d.find("IOCSBufferPlaneInfo");
                if (pit != d.end()) {
                    const std::string arr = deref(pit->second);
                    size_t q = arr.find('>') + 1;
                    for (uint64_t v; s->planes.size() < 16;) {
                        size_t lt = arr.find("<dict", q);
                        if (lt == std::string::npos) break;
                        size_t end = skipElement(arr, lt);
                        auto pd = parseDict(arr.substr(lt, end - lt));
                        Surface::Plane pl;
                        if (xmlInt(pd, "IOCSBufferPlaneWidth", v)) pl.width = (uint32_t)v;
                        if (xmlInt(pd, "IOCSBufferPlaneHeigh", v) || xmlInt(pd, "IOCSBufferPlaneHeight", v)) pl.height = (uint32_t)v;
                        if (xmlInt(pd, "IOCSBufferPlanePitch", v)) pl.bytesPerRow = (uint32_t)v;
                        if (xmlInt(pd, "IOCSBufferPlaneOffset", v)) pl.offset = (uint32_t)v;
                        if (xmlInt(pd, "IOCSBufferPlaneSize", v)) pl.size = (uint32_t)v;
                        s->planes.push_back(pl);
                        q = end;
                    }
                }
                s->yuvShadow = s->pixelFormat == 0x79343230 && s->planes.size() >= 3 && !s->wrapped;   // 'y420' (gfx.h)
                return idOut(s->id);
            }
            case 6: {  // create{w, h, fmt, pitch, allocSize, address}
                if (stInSize < 24) return kIOReturnBadArgument;
                auto s = newSurfaceV1(get32(in), get32(in + 4), get32(in + 8), get32(in + 12), get32(in + 16), get32(in + 20), true);
                return idOut(s->id);
            }
            case 1: {  // release(id)
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                if (s->id != 1 && --s->refs == 0) {
                    if (s->hasHost() && s->hostSize) {
                        for (auto& kv : s->maps)
                            if (kv.first && kv.first->unmap_shared && kv.second)
                                kv.first->unmap_shared(kv.second, s->hostSize);
                        s->maps.clear();
                    }
                    g->surfaces.erase(s->id);
                }
                return kIOReturnSuccess;
            }
            case 4: {  // lookup(id): the client then locks it for the geometry
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                s->refs++;
                return kIOReturnSuccess;
            }
            case 2: {  // lock{id, options} -> info
                if (stInSize < 8) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);   // held as in the v3+ lock path (infoOut)
                auto s = g->find(get32(in));
                if (!s) return kIOReturnNotFound;
                if (!stOut || outCap < kInfoSizeV1) return kIOReturnBadArgument;
                if (!g->ensureMapped(*s, host)) return kIOReturnNoMemory;
                uint32_t base = s->hasHost() ? (s->maps.count(host) ? s->maps[host] : 0) : s->address;
                uint8_t info[kInfoSizeV1] = {};
                auto put = [&](size_t o, uint32_t v) { memcpy(info + o, &v, 4); };
                put(0x00, base);
                put(0x04, s->allocSize);
                put(0x08, s->width);
                put(0x0c, s->height);
                put(0x10, s->bytesPerRow);
                put(0x14, s->offset);
                put(0x18, s->pixelFormat);
                put(0x1c, s->bytesPerElement);
                // Plane records (CoreSurfaceClientBufferGetBaseAddressOfPlane: base + record +0x10).
                uint32_t np = (uint32_t)std::min<size_t>(s->planes.size(), (kInfoSizeV1 - 0x24) / 24);
                put(0x20, np);
                for (uint32_t i = 0; i < np; i++) {
                    const auto& P = s->planes[i];
                    size_t r = 0x24 + 24 * i;
                    put(r + 0x04, P.width); put(r + 0x08, P.height); put(r + 0x0c, P.size);
                    put(r + 0x10, P.offset); put(r + 0x14, P.bytesPerRow);
                }
                memcpy(stOut, info, kInfoSizeV1);
                *stOutSize = kInfoSizeV1;
                if (g->cfg.trace) fprintf(stderr, "[gfx] CoreSurface(v1) lock id=%u base=0x%08x %ux%u\n", s->id, base, s->width, s->height);
                return kIOReturnSuccess;
            }
            case 3: {  // unlock(id, options)
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                if (!(nIn >= 2 && (sIn[1] & 1))) { s->seed++; surfaceWritten(); }
                return kIOReturnSuccess;
            }
            case 5:   // SetYCbCrMatrix: accepted
                return kIOReturnSuccess;
            case 8:   // GetYCbCrMatrix -> 0
                if (sOut && nOut) { sOut[0] = 0; *nOut = 1; }
                return kIOReturnSuccess;
            default:
                fprintf(stderr, "[gfx] CoreSurface(v1) UNIMPLEMENTED selector %u (%u scalars, %zu bytes in, cap %zu)\n", sel, nIn, (size_t)stInSize, outCap);
                return kIOReturnUnsupported;
        }
    }

    int externalMethod(uint32_t sel, const uint64_t* sIn, uint32_t nIn, const void* stIn, size_t stInSize,
                       uint64_t* sOut, uint32_t* nOut, void* stOut, size_t* stOutSize) override {
        if (g->cfg.v1) {
            size_t cap = stOutSize ? *stOutSize : 0;
            if (nOut) *nOut = 0;
            if (stOutSize) *stOutSize = 0;
            if (g->cfg.trace) fprintf(stderr, "[gfx] CoreSurface(v1) sel %u nIn=%u st=%zu outcap=%zu\n", sel, nIn, stInSize, cap);
            return externalMethodV1(sel, sIn, nIn, stIn, stInSize, sOut, nOut, stOut, stOutSize, cap);
        }
        if (nOut) *nOut = 0;
        size_t outCap = stOutSize ? *stOutSize : 0;
        if (g->cfg.trace) fprintf(stderr, "[gfx] IOCoreSurfaceRoot sel %u nIn=%u st=%zu outcap=%zu\n", sel, nIn, stInSize, outCap);
        if (stOutSize) *stOutSize = 0;
        const uint8_t* in = (const uint8_t*)stIn;
        switch (sel) {
            case 0: {  // create(XML)
                if (boundId && (!stIn || !stInSize)) {   // port client: no input = info of the surface it was opened for
                    std::lock_guard<std::mutex> lk(g->mu);
                    auto s = g->find(boundId);
                    if (!s) return kIOReturnNotFound;
                    s->refs++;
                    if (stOutSize) *stOutSize = outCap;
                    return infoOut(*s, stOut, stOutSize);
                }
                if (!stIn || !stInSize) return kIOReturnBadArgument;
                if (stOutSize) *stOutSize = outCap;
                return create(osBinOrXml((const uint8_t*)stIn, stInSize), stOut, stOutSize);
            }
            case 1: {  // release(id)
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                if (s->id != 1 && --s->refs == 0) {
                    if (s->hasHost() && s->hostSize) {
                        for (auto& kv : s->maps)
                            if (kv.first && kv.first->unmap_shared && kv.second)
                                kv.first->unmap_shared(kv.second, s->hostSize);
                        s->maps.clear();
                    }
                    g->surfaces.erase(s->id);
                }
                return kIOReturnSuccess;
            }
            case 2: case 4: {  // lock / lockPlane {id, options, x}
                if (stInSize < 12) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find(get32(in));
                if (!s) return kIOReturnNotFound;
                if (sel == 4) {  // plane variant returns 12 bytes; non-planar surfaces only
                    if (stOut && outCap >= 12) { memset(stOut, 0, 12); memcpy(stOut, &s->seed, 4); *stOutSize = 12; }
                    return kIOReturnSuccess;
                }
                if (stOutSize) *stOutSize = outCap;
                return infoOut(*s, stOut, stOutSize);
            }
            case 3: case 5: {  // unlock / unlockPlane {id, options, x} -> seed
                if (stInSize < 12) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find(get32(in));
                if (!s) return kIOReturnNotFound;
                if (!(get32(in + 4) & 1)) { s->seed++; surfaceWritten(); }  // kIOSurfaceLockReadOnly keeps the seed
                g->writeState(*s);
                if (stOut && outCap >= 4) { memcpy(stOut, &s->seed, 4); *stOutSize = 4; }
                return kIOReturnSuccess;
            }
            case 6: {  // lookup(id)
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                s->refs++;
                if (stOutSize) *stOutSize = outCap;
                return infoOut(*s, stOut, stOutSize);
            }
            case 8: {  // wrapClientImage {w, h, fmt, bpe, bpr, allocSize, address}
                if (stInSize < 28) return kIOReturnBadArgument;
                auto s = std::make_shared<Surface>();
                if (g->cfg.v6 && stInSize >= 32) {
                    // iOS 6 (10B329 IOSurfaceClient wrap, 32 bytes): {u64 address, w, h, fmt, bpe, bpr, allocSize}.
                    s->address = get32(in);
                    s->width = get32(in + 8);
                    s->height = get32(in + 12);
                    s->pixelFormat = get32(in + 16);
                    s->bytesPerElement = (uint16_t)get32(in + 20);
                    s->bytesPerRow = get32(in + 24);
                    s->allocSize = get32(in + 28);
                } else {
                    s->width = get32(in);
                    s->height = get32(in + 4);
                    s->pixelFormat = get32(in + 8);
                    s->bytesPerElement = (uint16_t)get32(in + 12);
                    s->bytesPerRow = get32(in + 16);
                    s->allocSize = get32(in + 20);
                    s->address = get32(in + 24);
                }
                if (g->cfg.trace)
                    fprintf(stderr, "[gfx] IOSurface wrap id=%u %ux%u fmt=%08x bpr=%u size=0x%x addr=0x%08x\n", g->nextId,
                            s->width, s->height, s->pixelFormat, s->bytesPerRow, s->allocSize, s->address);
                s->wrapped = true;
                std::lock_guard<std::mutex> lk(g->mu);
                s->id = g->nextId++;
                g->surfaces[s->id] = s;
                if (stOutSize) *stOutSize = outCap;
                int r = infoOut(*s, stOut, stOutSize);
                if (r) g->surfaces.erase(s->id);
                return r;
            }
            case 7: case 21: case 23: case 27:  // YCbCr, bind accel, notify, bulk attachments: accepted
                return kIOReturnSuccess;
            case 14: case 15: {  // iOS 13 IOSurfaceClientIncrementUseCount / DecrementUseCount
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                if (sel == 14) s->useCount++;
                else if (s->useCount) s->useCount--;
                g->writeState(*s);
                return kIOReturnSuccess;
            }
            case 9: {  // iOS 13 IOSurfaceRootUserClient::s_set_value: {u32 id, u32 pad} + XML/OSSerializeBinary -> {u32 seed}
                if (stInSize < 9) return kIOReturnBadArgument;
                std::string x = osBinOrXml(in + 8, stInSize - 8);
                uint32_t seed = 0;
                {
                    std::lock_guard<std::mutex> lk(g->mu);
                    auto s = g->find(get32(in));
                    if (!s) return kIOReturnNotFound;
                    size_t a = x.find("<array");
                    if (a != std::string::npos) {
                        size_t p = x.find('>', a) + 1;
                        std::vector<std::string> items;
                        while (p < x.size()) {
                            size_t lt = x.find('<', p);
                            if (lt == std::string::npos || x.compare(lt, 8, "</array>") == 0) break;
                            size_t e = skipElement(x, lt);
                            items.push_back(x.substr(lt, e - lt));
                            p = e;
                        }
                        auto keyOf = [](const std::string& el) {
                            size_t b = el.find('>');
                            size_t e = el.rfind("</string>");
                            return (b == std::string::npos || e == std::string::npos) ? std::string() : el.substr(b + 1, e - b - 1);
                        };
                        if (items.size() >= 2) s->values[keyOf(items[1])] = items[0];
                        else if (items.size() == 1) for (auto& kv : parseDict(items[0])) s->values[kv.first] = kv.second;
                    }
                    seed = ++s->seed;
                    g->writeState(*s);
                }
                if (stOut && outCap >= 4) { memcpy(stOut, &seed, 4); *stOutSize = 4; }
                return kIOReturnSuccess;
            }
            case 10: {  // iOS 6/8 no-op OR iOS 13 IOSurfaceRootUserClient::s_get_value: {u32 id, u32 pad} [+ key + NUL] -> {u32 seed, u32 0} + XML + NUL
                if (stInSize < 8) return kIOReturnSuccess;   // iOS 6/8 YCbCr/accel no-op
                std::string key = (stInSize > 8) ? std::string((const char*)in + 8, strnlen((const char*)in + 8, stInSize - 8)) : std::string();
                std::string out;
                uint32_t hdr[2] = {0, 0};
                {
                    std::lock_guard<std::mutex> lk(g->mu);
                    auto s = g->find(get32(in));
                    if (!s) return kIOReturnNotFound;
                    hdr[0] = s->seed;
                    if (key.empty()) {
                        out = "<dict>";
                        for (auto& kv : s->values) out += "<key>" + kv.first + "</key>" + kv.second;
                        out += "</dict>";
                        if (s->values.empty()) out = "<dict ID=\"0\"></dict>";
                    } else {
                        auto it = s->values.find(key);
                        if (it == s->values.end()) return kIOReturnNotFound;
                        out = it->second;
                    }
                }
                size_t need = 8 + out.size() + 1;
                if (!stOut || outCap < need) return kIOReturnNoSpace;
                memcpy(stOut, hdr, 8);
                memcpy((uint8_t*)stOut + 8, out.c_str(), out.size() + 1);
                *stOutSize = need;
                return kIOReturnSuccess;
            }
            case 24: {  // IOSurfaceClientSetTiled {id, tiled} (iOS 6): accepted, the surface stays linear (we never tile)
                if (nIn < 2) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                return g->find((uint32_t)sIn[0]) ? kIOReturnSuccess : kIOReturnNotFound;
            }
            case 25: {  // IOSurfaceClientIsTiled {id} -> tiled (iOS 6): always 0
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                if (sOut && nOut) { sOut[0] = s->tiled ? 1 : 0; *nOut = 1; }
                return kIOReturnSuccess;
            }
            case 11: case 13: {  // setValue / removeValue {id} + XML/binary array (or iOS 13 get_limits on sel 13 with stInSize==0)
                if (sel == 13 && stInSize == 0 && outCap >= 20) {
                    // iOS 13 IOSurfaceRootUserClient::s_get_limits (24 bytes):
                    // [0..1] = alignment - 1 (31 -> 32-byte alignment), [2..4] = max BPR/W/H,
                    // u16 at +0x16 (hi16 of lim[5]) = struct version (must be 1 or _iosConnectInitalize closes connect!).
                    const uint32_t lim[6] = {31, 31, 0x7fffffff, 0x7fffffff, 0x7fffffff, (1u << 16)};
                    size_t n = std::min(outCap, sizeof lim);
                    if (stOut) memcpy(stOut, lim, n);
                    *stOutSize = n;
                    return kIOReturnSuccess;
                }
                if (stInSize < 5) return kIOReturnBadArgument;
                std::string x = osBinOrXml(in + 4, stInSize - 4);
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find(get32(in));
                if (!s) return kIOReturnNotFound;
                // <array>VALUE<string>KEY</string></array>, or <array>DICT</array> to set all.
                size_t a = x.find("<array");
                if (a == std::string::npos) return kIOReturnBadArgument;
                size_t p = x.find('>', a) + 1;
                std::vector<std::string> items;
                while (p < x.size()) {
                    size_t lt = x.find('<', p);
                    if (lt == std::string::npos || x.compare(lt, 8, "</array>") == 0) break;
                    size_t e = skipElement(x, lt);
                    items.push_back(x.substr(lt, e - lt));
                    p = e;
                }
                auto keyOf = [](const std::string& el) {
                    size_t b = el.find('>');
                    size_t e = el.rfind("</string>");
                    return (b == std::string::npos || e == std::string::npos) ? std::string() : el.substr(b + 1, e - b - 1);
                };
                if (sel == 11) {
                    if (items.size() >= 2) s->values[keyOf(items[1])] = items[0];
                    else if (items.size() == 1) for (auto& kv : parseDict(items[0])) s->values[kv.first] = kv.second;
                } else {
                    if (items.size() >= 1 && items[0].compare(0, 7, "<string") == 0) s->values.erase(keyOf(items[0]));
                    else if (items.size() >= 2) s->values.erase(keyOf(items[1]));
                    else s->values.clear();
                }
                return kIOReturnSuccess;
            }
            case 12: {  // copyValue {id} + key + NUL (just NUL = all values)
                if (stInSize < 5) return kIOReturnBadArgument;
                std::string key((const char*)in + 4, strnlen((const char*)in + 4, stInSize - 4));
                std::string out;
                {
                    std::lock_guard<std::mutex> lk(g->mu);
                    auto s = g->find(get32(in));
                    if (!s) return kIOReturnNotFound;
                    if (key.empty()) {
                        out = "<dict>";
                        for (auto& kv : s->values) out += "<key>" + kv.first + "</key>" + kv.second;
                        out += "</dict>";
                        if (s->values.empty()) out = "<dict ID=\"0\"></dict>";
                    } else {
                        auto it = s->values.find(key);
                        if (it == s->values.end()) return kIOReturnNotFound;
                        out = it->second;
                    }
                }
                if (!stOut || outCap < out.size() + 1) return kIOReturnNoSpace;
                memcpy(stOut, out.c_str(), out.size() + 1);
                *stOutSize = out.size() + 1;
                return kIOReturnSuccess;
            }
            case 16: {  // limits
                const uint32_t lim[5] = {31, 31, 0x7fffffff, 0x7fffffff, 0x7fffffff};
                if (!stOut || outCap < sizeof lim) return kIOReturnBadArgument;
                memcpy(stOut, lim, sizeof lim);
                *stOutSize = sizeof lim;
                return kIOReturnSuccess;
            }
            case 17: case 18: {  // increment / decrement use count
                if (nIn < 1) return kIOReturnBadArgument;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find((uint32_t)sIn[0]);
                if (!s) return kIOReturnNotFound;
                if (sel == 17) s->useCount++;
                else if (s->useCount) s->useCount--;
                g->writeState(*s);
                return kIOReturnSuccess;
            }
            case 32: {  // IOSurfaceGetGraphicsCommPageAddress (iOS 13): not needed
                return kIOReturnUnsupported;
            }
            case 34: {  // IOSurfaceClientLookupFromMachPort(port_name) -> 3536-byte IOSurfaceClient info (iOS 13)
                if (nIn < 1) return kIOReturnBadArgument;
                UserClientHost* h = caller ? caller : host;
                uint32_t sid = (h && h->lookup_tag_port_held) ? h->lookup_tag_port_held((uint32_t)sIn[0]) : 0;
                if (!sid) return kIOReturnNotFound;
                std::lock_guard<std::mutex> lk(g->mu);
                auto s = g->find(sid);
                if (!s) return kIOReturnNotFound;
                s->refs++;
                if (stOutSize) *stOutSize = outCap;
                return infoOut(*s, stOut, stOutSize);
            }
            case 35: {  // IOSurfaceClientCreateMachPort(surface_id) -> mach_port_name (iOS 13)
                if (nIn < 1) return kIOReturnBadArgument;
                uint32_t sid = (uint32_t)sIn[0];
                {
                    std::lock_guard<std::mutex> lk(g->mu);
                    auto s = g->find(sid);
                    if (!s) return kIOReturnNotFound;
                    s->refs++;  // Mach port retains the surface until destroyed (creator may release before receiver looks up)
                }
                std::weak_ptr<Gfx> wg = g;
                std::shared_ptr<void> hold(reinterpret_cast<void*>(1), [wg, sid](void*) {
                    auto gg = wg.lock();
                    if (!gg) return;
                    std::lock_guard<std::mutex> lk(gg->mu);
                    auto s = gg->find(sid);
                    if (s && s->id != 1 && --s->refs == 0) {
                        if (s->hasHost() && s->hostSize) {
                            for (auto& kv : s->maps)
                                if (kv.first && kv.first->unmap_shared && kv.second)
                                    kv.first->unmap_shared(kv.second, s->hostSize);
                            s->maps.clear();
                        }
                        gg->surfaces.erase(s->id);
                    }
                });
                UserClientHost* h = caller ? caller : host;
                uint32_t port = (h && h->make_tag_port_held) ? h->make_tag_port_held(sid, std::move(hold)) : 0;
                if (!port) return kIOReturnNoMemory;
                if (sOut && nOut) { sOut[0] = port; *nOut = 1; }
                return kIOReturnSuccess;
            }
            default:
                fprintf(stderr, "[gfx] IOCoreSurfaceRoot UNIMPLEMENTED selector %u (%u scalars, %zu bytes in, cap %zu)\n", sel, nIn, (size_t)stInSize, (size_t)outCap);
                return kIOReturnUnsupported;
        }
    }
};

}  // namespace

std::unique_ptr<UserClient> makeCoreSurfaceClient(std::shared_ptr<Gfx> g, uint32_t type) {
    return std::make_unique<CoreSurfaceClient>(std::move(g), type);
}

}  // namespace gfx
