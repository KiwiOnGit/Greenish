// AppleH1CamIn: the host side of media/guest/purplishcam.c, the iOS 6 camera capture plugin. Struct methods:
//   sel 0 start in {'PCM1', front (0/1), width, height}. out {status (0 = ok)}.
//   sel 1 frame in {pixel format ('420v'), then per plane (2) {base, bytes per row, width, height}}: writes the
//               newest picture into the guest's planes. out {status (0 = written), frame number}.
//   sel 2 stop
//   sel 3 log   in: text from the plugin (unhandled properties).
//   sel 4 board out {5 = iPhone 5, else 4}: which cameras to describe.
#include "media/camera.h"

#include "gfx/gfx.h"
#include "kern/iokit/user_client.h"
#include "profile/profile.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace media {
namespace {
using namespace kern::iokit;

// Moving colour bars: the picture when the host has no camera (headless runs, permission refused).
void testPattern(int w, int h, uint32_t n, bool front, std::vector<uint8_t>& y, std::vector<uint8_t>& uv) {
    static const uint8_t bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                       {106, 202, 222}, {81, 90, 240}, {41, 240, 110}, {16, 128, 128}};
    y.resize((size_t)w * h);
    uv.resize((size_t)w * ((h + 1) / 2));
    for (int r = 0; r < h; r++)
        for (int x = 0; x < w; x++) y[(size_t)r * w + x] = bars[(x * 8 / w + (front ? 4 : 0)) & 7][0];
    for (int r = 0; r < (h + 1) / 2; r++)
        for (int x = 0; x + 1 < w; x += 2) {
            const uint8_t* b = bars[(x * 8 / w + (front ? 4 : 0)) & 7];
            uv[(size_t)r * w + x] = b[1];
            uv[(size_t)r * w + x + 1] = b[2];
        }
    for (int r = 0; r < h / 6; r++) memset(&y[(size_t)r * w], 16, w / 10);   // a dark block at the sensor's top left
    int top = (int)(n * 8 % (uint32_t)h);   // a white line that moves, to show frames arrive
    for (int r = top; r < std::min(h, top + 8); r++) memset(&y[(size_t)r * w], 235, w);
}

struct CameraClient : UserClient {
    int width = 0, height = 0;
    bool front = false, host_cam = false;
    uint32_t frames = 0;
    std::vector<uint8_t> y, uv;

    ~CameraClient() override { stop(); }
    void stop() {
        if (host_cam) camera::stop();
        host_cam = false;
        if (frames) fprintf(stderr, "[camera] %s stopped after %u frames\n", front ? "front" : "back", frames);
        frames = 0;
    }

    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* sin, size_t sinSize, uint64_t*, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        const uint32_t* w = (const uint32_t*)sin;
        uint32_t* o = (uint32_t*)sout;
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        if (soutSize) *soutSize = 0;
        if (sel == 3) {
            fprintf(stderr, "[camera] guest: %.*s\n", (int)std::min<size_t>(sinSize, 160), (const char*)sin);
            return kIOReturnSuccess;
        }
        if (sel == 2) { stop(); return kIOReturnSuccess; }
        if (sel == 4 && o && outMax >= 4) {
            const std::string id = profile::dev().id;   // board for the guest's format table (purplishcam.c)
            o[0] = (id == "n41ap" || id == "n51ap") ? 5 : id == "n94ap" ? 41 : 4;
            *soutSize = 4;
            return kIOReturnSuccess;
        }
        if (sel == 0 && sinSize >= 16 && o && outMax >= 4 && w[0] == 0x50434d31) {
            stop();
            front = w[1] != 0;
            width = (int)w[2];
            height = (int)w[3];
            bool ok = width > 0 && height > 0 && width <= 4096 && height <= 4096 && !(width & 1);
            if (ok) host_cam = camera::start(front, width, height);
            fprintf(stderr, "[camera] start %s %dx%d: %s\n", front ? "front" : "back", width, height,
                    !ok ? "bad size" : host_cam ? "host camera" : "test pattern");
            o[0] = ok ? 0 : 1;
            *soutSize = 4;
            return kIOReturnSuccess;
        }
        if (sel == 1 && sinSize >= 36 && o && outMax >= 8) {
            o[0] = 1;
            o[1] = frames;
            *soutSize = 8;
            if (!width || !host || !host->write) return kIOReturnSuccess;
            if (!host_cam || !camera::frame(width, height, y, uv)) {
                if (host_cam) return kIOReturnSuccess;   // no picture yet
                testPattern(width, height, frames, front, y, uv);
            }
            const uint32_t* pl = w + 1;
            auto plane = [&](int i, const std::vector<uint8_t>& src, size_t rowBytes, size_t rows) {
                uint32_t base = pl[4 * i], bpr = pl[4 * i + 1];
                rows = std::min<size_t>(rows, pl[4 * i + 3]);
                size_t n = std::min<size_t>(rowBytes, bpr);
                if (!base) return false;
                for (size_t r = 0; r < rows; r++)
                    if (!host->write(base + (uint32_t)(r * bpr), src.data() + r * rowBytes, n)) return false;
                return true;
            };
            if (plane(0, y, (size_t)width, (size_t)height) && plane(1, uv, (size_t)width, (size_t)(height + 1) / 2)) {
                o[0] = 0;
                o[1] = ++frames;
                if (frames == 1 || frames % 60 == 0) fprintf(stderr, "[camera] %u frames\n", frames);
            } else {
                static int warned;
                if (warned++ < 4) fprintf(stderr, "[camera] plane write failed (%x %u, %x %u)\n", pl[0], pl[1], pl[4], pl[5]);
            }
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
};

// The JPEG hardware a still is written with (Celestial). Scalar 2 (no arguments), then struct 3: 88 bytes in
// {source id, source size, destination id, destination size, 0, width, height, level, ...}, 88 bytes out with the
// JPEG's length in w4; the file goes to the destination surface. Everything else is refused (software decode).
struct JpegClient : UserClient {
    std::shared_ptr<gfx::Gfx> g;
    explicit JpegClient(std::shared_ptr<gfx::Gfx> gg) : g(std::move(gg)) {}

    bool encode(const uint32_t* w, uint32_t& length) {
        gfx::Surface s, d;
        {
            std::lock_guard<std::mutex> lk(g->mu);
            auto ps = g->find(w[0]);
            auto pd = g->find(w[2]);
            if (!ps || !pd) return false;
            s = *ps;
            d = *pd;
        }
        if (!s.hasHost() || !d.hasHost()) return false;
        // 4:2:2 'yuvs' / 'yuvf' (what Celestial converts a still to), or bi-planar 4:2:0.
        bool packed = s.pixelFormat == 0x79757673 || s.pixelFormat == 0x79757666;
        bool full = s.pixelFormat == 0x79757666 || s.pixelFormat == 0x34323066;
        uint32_t wd = w[5], ht = w[6];
        if (!wd || !ht || wd > 8192 || ht > 8192 || d.offset >= d.stateOff) return false;
        const uint8_t *y = nullptr, *uv = nullptr;
        size_t yRow = 0, uvRow = 0;
        if (packed) {
            if (wd > s.width || ht > s.height || (uint64_t)(wd + 1) / 2 * 4 > s.bytesPerRow ||
                (uint64_t)s.offset + (uint64_t)s.bytesPerRow * s.height > s.stateOff)
                return false;
            y = s.hostBase() + s.offset;
            yRow = s.bytesPerRow;
        } else {
            if (s.planes.size() < 2) return false;
            const auto& Y = s.planes[0];
            const auto& C = s.planes[1];
            if (wd > Y.width || ht > Y.height || Y.width > Y.bytesPerRow || C.bytesPerRow < (wd + 1) / 2 * 2 ||
                (uint64_t)Y.offset + (uint64_t)Y.bytesPerRow * Y.height > s.stateOff ||
                (uint64_t)C.offset + (uint64_t)C.bytesPerRow * ((Y.height + 1) / 2) > s.stateOff)
                return false;
            y = s.hostBase() + Y.offset;
            uv = s.hostBase() + C.offset;
            yRow = Y.bytesPerRow;
            uvRow = C.bytesPerRow;
        }
        std::vector<uint8_t> out;
        if (!camera::jpeg(y, yRow, uv, uvRow, (int)wd, (int)ht, full, 0.9f, out) || out.size() > d.stateOff - d.offset)
            return false;
        memcpy(d.hostBase() + d.offset, out.data(), out.size());
        length = (uint32_t)out.size();
        std::lock_guard<std::mutex> lk(g->mu);
        if (auto pd = g->find(w[2])) { pd->seed++; g->writeState(*pd); }
        return true;
    }

    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* sin, size_t sinSize, uint64_t*, uint32_t* nout,
                       void* sout, size_t* soutSize) override {
        if (nout) *nout = 0;
        size_t outMax = soutSize ? *soutSize : 0;
        if (soutSize) *soutSize = 0;
        if (sel == 2) return kIOReturnSuccess;
        if (sel == 3 && sin && sinSize >= 32 && sout && outMax >= 20) {
            const uint32_t* w = (const uint32_t*)sin;
            uint32_t length = 0;
            bool ok = encode(w, length);
            fprintf(stderr, "[camera] jpeg %ux%u: %s, %u bytes\n", w[5], w[6], ok ? "ok" : "failed", length);
            if (!ok) return gfx::kIOReturnError;
            memset(sout, 0, outMax);
            ((uint32_t*)sout)[4] = length;
            *soutSize = outMax;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
};
}  // namespace

void registerCamera(std::shared_ptr<gfx::Gfx> g) {
    if (!profile::camera_plugin() || !g) return;
    kern::iokit::register_service("AppleH1CamIn", {"AppleH1CamIn"}, "<dict></dict>");
    kern::iokit::register_user_client("AppleH1CamIn", [](const std::string&, uint32_t) { return std::make_unique<CameraClient>(); });
    kern::iokit::register_service("AppleJPEGDriver", {"AppleJPEGDriver"}, "<dict></dict>");
    kern::iokit::register_user_client("AppleJPEGDriver", [g](const std::string&, uint32_t) { return std::make_unique<JpegClient>(g); });
}
}  // namespace media
