// Embedding API server (host/api.h): WebSocket (RFC 6455) on loopback, one reader + one writer thread per
// client. Frames are pulled: the client asks {"op":"frame","after":N} and gets the next frame newer than N,
// as the band of rows that changed since the frame it has (or the whole frame when it has none).
#include "api.h"

#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace host::api {
namespace {

constexpr int kProtocol = 1;

// ---- tiny JSON (requests are small flat objects; touches is an array of objects) ----
struct J {
    enum T { Null, Bool, Num, Str, Arr, Obj } t = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<J> a;
    std::vector<std::pair<std::string, J>> o;
    const J* get(const char* k) const {
        if (t != Obj) return nullptr;
        for (auto& kv : o)
            if (kv.first == k) return &kv.second;
        return nullptr;
    }
    double num(const char* k, double d) const { const J* v = get(k); return v && v->t == Num ? v->n : d; }
    bool boolean(const char* k, bool d) const { const J* v = get(k); return v && v->t == Bool ? v->b : d; }
    std::string str(const char* k) const { const J* v = get(k); return v && v->t == Str ? v->s : std::string(); }
};

struct Parser {
    const char* p;
    const char* e;
    bool ok = true;
    void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++; }
    bool lit(const char* w) {
        size_t n = strlen(w);
        if ((size_t)(e - p) < n || memcmp(p, w, n)) return false;
        p += n;
        return true;
    }
    static void utf8(std::string& out, unsigned c) {
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xc0 | c >> 6); out += (char)(0x80 | (c & 0x3f)); }
        else { out += (char)(0xe0 | c >> 12); out += (char)(0x80 | ((c >> 6) & 0x3f)); out += (char)(0x80 | (c & 0x3f)); }
    }
    std::string string() {
        std::string out;
        p++;  // opening quote
        while (p < e && *p != '"') {
            char c = *p++;
            if (c != '\\') { out += c; continue; }
            if (p >= e) break;
            char x = *p++;
            switch (x) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    if (e - p < 4) { ok = false; return out; }
                    utf8(out, (unsigned)strtoul(std::string(p, 4).c_str(), nullptr, 16));
                    p += 4;
                    break;
                }
                default: out += x;
            }
        }
        if (p >= e) ok = false;
        else p++;
        return out;
    }
    J value(int depth) {
        J v;
        ws();
        if (p >= e || depth > 16) { ok = false; return v; }
        if (*p == '{') {
            v.t = J::Obj;
            p++;
            ws();
            if (p < e && *p == '}') { p++; return v; }
            while (ok) {
                ws();
                if (p >= e || *p != '"') { ok = false; break; }
                std::string k = string();
                ws();
                if (p >= e || *p != ':') { ok = false; break; }
                p++;
                v.o.emplace_back(std::move(k), value(depth + 1));
                ws();
                if (p < e && *p == ',') { p++; continue; }
                if (p < e && *p == '}') { p++; break; }
                ok = false;
            }
        } else if (*p == '[') {
            v.t = J::Arr;
            p++;
            ws();
            if (p < e && *p == ']') { p++; return v; }
            while (ok) {
                v.a.push_back(value(depth + 1));
                ws();
                if (p < e && *p == ',') { p++; continue; }
                if (p < e && *p == ']') { p++; break; }
                ok = false;
            }
        } else if (*p == '"') {
            v.t = J::Str;
            v.s = string();
        } else if (lit("true")) { v.t = J::Bool; v.b = true; }
        else if (lit("false")) { v.t = J::Bool; }
        else if (lit("null")) {}
        else {
            char* end = nullptr;
            std::string tmp(p, std::min<size_t>(e - p, 64));
            v.n = strtod(tmp.c_str(), &end);
            if (end == tmp.c_str()) { ok = false; return v; }
            v.t = J::Num;
            p += end - tmp.c_str();
        }
        return v;
    }
};

bool parse(const std::string& s, J& out) {
    Parser ps{s.data(), s.data() + s.size()};
    out = ps.value(0);
    return ps.ok && out.t == J::Obj;
}

std::string esc(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}

// ---- WebSocket plumbing ----
std::string base64(const unsigned char* d, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += t[v >> 18 & 63];
        o += t[v >> 12 & 63];
        o += i + 1 < n ? t[v >> 6 & 63] : '=';
        o += i + 2 < n ? t[v & 63] : '=';
    }
    return o;
}

std::string accept_key(const std::string& key) {
    std::string k = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char h[CC_SHA1_DIGEST_LENGTH];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1(k.data(), (CC_LONG)k.size(), h);
#pragma clang diagnostic pop
    return base64(h, sizeof h);
}

bool send_all(int fd, const void* buf, size_t n) {
    const char* p = (const char*)buf;
    while (n) {
        ssize_t w = ::send(fd, p, n, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

bool recv_all(int fd, void* buf, size_t n) {
    char* p = (char*)buf;
    while (n) {
        ssize_t r = ::recv(fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

// WebSocket frame header (server -> client: never masked).
void ws_header(std::string& h, uint8_t opcode, size_t len) {
    h += (char)(0x80 | opcode);
    if (len < 126) h += (char)len;
    else if (len < 65536) { h += (char)126; h += (char)(len >> 8); h += (char)len; }
    else { h += (char)127; for (int i = 7; i >= 0; i--) h += (char)(len >> (i * 8)); }
}

bool ws_send(int fd, uint8_t opcode, const void* data, size_t len) {
    std::string h;
    ws_header(h, opcode, len);
    return send_all(fd, h.data(), h.size()) && send_all(fd, data, len);
}

// One whole message (continuations joined). Pings answered inline (under the client's send lock).
// Returns false on close or error.
struct Client;
bool ws_recv(Client& c, std::string& msg, uint8_t& opcode);

// ---- shared state ----
struct Client {
    int fd = -1;
    std::mutex sendmu;                 // one writer on the socket at a time (writer thread, pong)
    // under g_mu:
    std::deque<std::string> textq;
    bool closed = false;
    bool wantFrame = false;
    uint64_t after = 0;                // seq the client says it has
    uint64_t checkedSeq = ~0ull;       // g_seq last looked at for this request
    // writer thread only:
    uint64_t sentSeq = 0;
    std::vector<uint32_t> prev;        // raw frame last sent (delta base)
    std::thread writer;
};

Config g_cfg;
Hooks g_hooks;
Display* g_inner = nullptr;
int g_w = 0, g_h = 0;
std::mutex g_mu;
std::condition_variable g_cv;
std::vector<std::shared_ptr<Client>> g_list;
std::atomic<int> g_nclients{0};
std::atomic<uint64_t> g_seq{0};
std::atomic<bool> g_started{false};

void push_all(const std::string& json) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& c : g_list) c->textq.push_back(json);
    g_cv.notify_all();
}

bool ws_recv(Client& c, std::string& msg, uint8_t& opcode) {
    msg.clear();
    opcode = 0;
    for (;;) {
        uint8_t h[2];
        if (!recv_all(c.fd, h, 2)) return false;
        bool fin = h[0] & 0x80;
        uint8_t op = h[0] & 0x0f;
        bool masked = h[1] & 0x80;
        uint64_t len = h[1] & 0x7f;
        if (len == 126) { uint8_t b[2]; if (!recv_all(c.fd, b, 2)) return false; len = b[0] << 8 | b[1]; }
        else if (len == 127) {
            uint8_t b[8];
            if (!recv_all(c.fd, b, 8)) return false;
            len = 0;
            for (int i = 0; i < 8; i++) len = len << 8 | b[i];
        }
        if (len > (1u << 20) || !masked) return false;   // clients must mask; requests are small
        uint8_t mask[4];
        if (!recv_all(c.fd, mask, 4)) return false;
        std::string payload(len, '\0');
        if (len && !recv_all(c.fd, payload.data(), len)) return false;
        for (size_t i = 0; i < len; i++) payload[i] ^= mask[i & 3];
        if (op == 0x8) {   // close: echo it
            std::lock_guard<std::mutex> lk(c.sendmu);
            ws_send(c.fd, 0x8, payload.data(), std::min<size_t>(payload.size(), 2));
            return false;
        }
        if (op == 0x9) { std::lock_guard<std::mutex> lk(c.sendmu); ws_send(c.fd, 0xA, payload.data(), payload.size()); continue; }
        if (op == 0xA) continue;
        if (op != 0) opcode = op;
        msg += payload;
        if (msg.size() > (1u << 20)) return false;
        if (fin) return true;
    }
}

// ---- frames ----
// BGRA words -> RGBA bytes, alpha 255 (the guest's alpha is not meant for the screen).
void to_rgba(const uint32_t* src, uint8_t* dst, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint32_t v = src[i];
        dst[4 * i + 0] = (uint8_t)(v >> 16);
        dst[4 * i + 1] = (uint8_t)(v >> 8);
        dst[4 * i + 2] = (uint8_t)v;
        dst[4 * i + 3] = 0xff;
    }
}

// Builds the binary message for this client, or returns false when nothing changed since its frame.
// Layout (little endian): "PFRM", u32 seq, u16 width, u16 height, u16 y0, u16 rows, rows*width*4 RGBA.
bool build_frame(Client& c, uint64_t seq, bool full, std::vector<uint32_t>& cur, std::string& out) {
    if (!g_inner->latestFrame(cur) || cur.size() != (size_t)g_w * g_h) return false;
    int y0 = 0, y1 = g_h;   // [y0, y1)
    if (!full && c.prev.size() == cur.size()) {
        const size_t row = (size_t)g_w;
        while (y0 < g_h && !memcmp(&cur[y0 * row], &c.prev[y0 * row], row * 4)) y0++;
        if (y0 == g_h) return false;
        while (y1 > y0 && !memcmp(&cur[(y1 - 1) * row], &c.prev[(y1 - 1) * row], row * 4)) y1--;
    }
    int rows = y1 - y0;
    std::string h;
    size_t body = 16 + (size_t)rows * g_w * 4;
    ws_header(h, 0x2, body);
    out.resize(h.size() + body);
    memcpy(out.data(), h.data(), h.size());
    uint8_t* p = (uint8_t*)out.data() + h.size();
    uint32_t s32 = (uint32_t)seq;
    memcpy(p, "PFRM", 4);
    memcpy(p + 4, &s32, 4);
    uint16_t hdr[4] = {(uint16_t)g_w, (uint16_t)g_h, (uint16_t)y0, (uint16_t)rows};
    memcpy(p + 8, hdr, 8);
    to_rgba(&cur[(size_t)y0 * g_w], p + 16, (size_t)rows * g_w);
    return true;
}

void writer_loop(std::shared_ptr<Client> c) {
    std::vector<uint32_t> cur;
    std::string msg;
    std::unique_lock<std::mutex> lk(g_mu);
    for (;;) {
        g_cv.wait(lk, [&] {
            return c->closed || !c->textq.empty() || (c->wantFrame && g_seq.load() != c->checkedSeq);
        });
        if (c->closed) break;
        if (!c->textq.empty()) {
            std::string t = std::move(c->textq.front());
            c->textq.pop_front();
            lk.unlock();
            bool ok;
            {
                std::lock_guard<std::mutex> sl(c->sendmu);
                ok = ws_send(c->fd, 0x1, t.data(), t.size());
            }
            lk.lock();
            if (!ok) { c->closed = true; break; }
            if (c->textq.empty()) g_cv.notify_all();   // exiting() waits for the queues to drain
            continue;
        }
        uint64_t seq = g_seq.load();
        c->checkedSeq = seq;
        bool full = c->sentSeq == 0 || c->after != c->sentSeq;
        c->wantFrame = false;
        lk.unlock();
        bool have = build_frame(*c, seq ? seq : 1, full, cur, msg);
        bool ok = true;
        if (have) {
            std::lock_guard<std::mutex> sl(c->sendmu);
            ok = send_all(c->fd, msg.data(), msg.size());
        }
        lk.lock();
        if (!ok) { c->closed = true; break; }
        if (have) { c->prev.swap(cur); c->sentSeq = seq ? seq : 1; }
        else if (!c->wantFrame) c->wantFrame = true;   // unchanged pixels: keep the request for the next seq
    }
}

// ---- requests ----
host::TouchPhase phase_of(const std::string& s) {
    if (s == "began" || s == "start" || s == "down") return host::TouchPhase::Began;
    if (s == "moved" || s == "move") return host::TouchPhase::Moved;
    return host::TouchPhase::Ended;   // ended, cancelled, up
}

bool button_of(const std::string& s, host::Button& b) {
    if (s == "home") b = host::Button::Home;
    else if (s == "power" || s == "lock" || s == "sleep") b = host::Button::Power;
    else if (s == "volup" || s == "volumeUp") b = host::Button::VolumeUp;
    else if (s == "voldown" || s == "volumeDown") b = host::Button::VolumeDown;
    else if (s == "ringer") b = host::Button::Ringer;
    else if (s == "homePress") b = host::Button::HomePress;
    else return false;
    return true;
}

bool vec3(const J& o, const char* k, float& x, float& y, float& z) {
    const J* v = o.get(k);
    if (!v || v->t != J::Arr || v->a.size() < 3) return false;
    x = (float)v->a[0].n, y = (float)v->a[1].n, z = (float)v->a[2].n;
    return true;
}

void reply(Client& c, const std::string& json) {
    std::lock_guard<std::mutex> lk(g_mu);
    c.textq.push_back(json);
    g_cv.notify_all();
}

void handle(Client& c, const std::string& text) {
    J m;
    if (!parse(text, m)) { reply(c, "{\"type\":\"error\",\"error\":\"bad json\"}"); return; }
    std::string op = m.str("op");
    std::string idf;
    if (const J* id = m.get("id")) {
        if (id->t == J::Num) { char b[32]; snprintf(b, sizeof b, ",\"id\":%.0f", id->n); idf = b; }
        else if (id->t == J::Str) idf = ",\"id\":" + esc(id->s);
    }
    if (op == "frame") {
        std::lock_guard<std::mutex> lk(g_mu);
        c.after = (uint64_t)m.num("after", 0);
        c.wantFrame = true;
        c.checkedSeq = ~0ull;   // look at the current frame at least once
        g_cv.notify_all();
    } else if (op == "touch") {
        std::vector<host::TouchPoint> pts;
        auto clampx = [](double v, int n) { return (int)std::clamp(v, 0.0, (double)n - 1); };
        if (const J* arr = m.get("touches"); arr && arr->t == J::Arr) {
            for (auto& t : arr->a)
                pts.push_back({(uint64_t)t.num("id", 0), phase_of(t.str("phase")), clampx(t.num("x", 0), g_w), clampx(t.num("y", 0), g_h)});
        } else {
            pts.push_back({(uint64_t)m.num("id", 0), phase_of(m.str("phase")), clampx(m.num("x", 0), g_w), clampx(m.num("y", 0), g_h)});
        }
        if (pts.empty()) return;
        if (g_hooks.input.touches) g_hooks.input.touches(pts);
        else if (g_hooks.input.touch) g_hooks.input.touch(pts[0].phase, pts[0].x, pts[0].y);
    } else if (op == "button") {
        host::Button b;
        if (!button_of(m.str("button"), b)) { reply(c, "{\"type\":\"error\",\"error\":\"unknown button\"" + idf + "}"); return; }
        if (g_hooks.input.button) g_hooks.input.button(b, m.boolean("down", true));
    } else if (op == "motion") {
        host::MotionSample s;
        s.hasAccel = vec3(m, "accel", s.ax, s.ay, s.az);
        s.hasGyro = vec3(m, "gyro", s.gx, s.gy, s.gz);
        s.hasMag = vec3(m, "mag", s.mx, s.my, s.mz);
        if (g_hooks.input.motion) g_hooks.input.motion(s);
    } else if (op == "battery") {
        if (g_hooks.input.battery)
            g_hooks.input.battery((int)m.num("percent", 100), m.boolean("charging", false), m.boolean("external", false));
    } else if (op == "png") {
        std::string path = m.str("path");
        bool ok = !path.empty() && path[0] == '/' && g_hooks.savePNG && g_hooks.savePNG(path);
        reply(c, std::string("{\"type\":\"png\",\"ok\":") + (ok ? "true" : "false") + idf + "}");
    } else if (op == "ping") {
        reply(c, "{\"type\":\"pong\"" + idf + "}");
    } else if (op == "quit") {
        if (g_hooks.quit) g_hooks.quit();
    } else {
        reply(c, "{\"type\":\"error\",\"error\":\"unknown op\"" + idf + "}");
    }
}

// ---- connections ----
std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }

std::string query_param(const std::string& target, const char* name) {
    size_t q = target.find('?');
    if (q == std::string::npos) return "";
    std::string want = std::string(name) + "=";
    size_t i = q + 1;
    while (i < target.size()) {
        size_t amp = target.find('&', i);
        std::string kv = target.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
        if (kv.rfind(want, 0) == 0) {
            std::string v = kv.substr(want.size()), o;
            for (size_t j = 0; j < v.size(); j++) {
                if (v[j] == '%' && j + 2 < v.size()) { o += (char)strtol(v.substr(j + 1, 2).c_str(), nullptr, 16); j += 2; }
                else o += v[j] == '+' ? ' ' : v[j];
            }
            return o;
        }
        if (amp == std::string::npos) break;
        i = amp + 1;
    }
    return "";
}

bool handshake(int fd) {
    std::string req;
    char buf[1024];
    while (req.find("\r\n\r\n") == std::string::npos) {
        ssize_t r = ::recv(fd, buf, sizeof buf, 0);
        if (r <= 0 || req.size() > 16384) return false;
        req.append(buf, (size_t)r);
    }
    auto bad = [&](const char* status) {
        std::string r = std::string("HTTP/1.1 ") + status + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(fd, r.data(), r.size());
        return false;
    };
    size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
    if (req.compare(0, 4, "GET ") || sp2 == std::string::npos) return bad("400 Bad Request");
    std::string target = req.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string key, upgrade;
    size_t pos = req.find("\r\n") + 2;
    while (pos < req.size()) {
        size_t eol = req.find("\r\n", pos);
        if (eol == std::string::npos || eol == pos) break;
        std::string line = req.substr(pos, eol - pos);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string k = lower(line.substr(0, colon)), v = line.substr(colon + 1);
            while (!v.empty() && v[0] == ' ') v.erase(0, 1);
            if (k == "sec-websocket-key") key = v;
            else if (k == "upgrade") upgrade = lower(v);
        }
        pos = eol + 2;
    }
    if (query_param(target, "token") != g_cfg.token) return bad("403 Forbidden");
    if (upgrade != "websocket" || key.empty()) return bad("426 Upgrade Required");
    std::string r = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + accept_key(key) + "\r\n\r\n";
    return send_all(fd, r.data(), r.size());
}

std::string hello() {
    char b[512];
    snprintf(b, sizeof b,
             "{\"type\":\"hello\",\"protocol\":%d,\"width\":%d,\"height\":%d,\"scale\":%d,\"profile\":%s,"
             "\"pixelFormat\":\"rgba8\",\"frames\":%llu,\"pid\":%d}",
             kProtocol, g_w, g_h, g_cfg.scale, esc(g_cfg.profile).c_str(), (unsigned long long)g_seq.load(), (int)getpid());
    return b;
}

void serve(int fd) {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (!handshake(fd)) { close(fd); return; }
    auto c = std::make_shared<Client>();
    c->fd = fd;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        c->textq.push_back(hello());
        g_list.push_back(c);
        g_nclients++;
    }
    fprintf(stderr, "[api] client connected (%d)\n", g_nclients.load());
    c->writer = std::thread(writer_loop, c);
    std::string msg;
    uint8_t op;
    while (ws_recv(*c, msg, op))
        if (op == 0x1) handle(*c, msg);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        c->closed = true;
        g_cv.notify_all();
    }
    shutdown(fd, SHUT_RDWR);
    c->writer.join();
    close(fd);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_list.erase(std::remove(g_list.begin(), g_list.end(), c), g_list.end());
        g_nclients--;
    }
    fprintf(stderr, "[api] client disconnected (%d)\n", g_nclients.load());
}

void watch_parent(int pid) {
    std::thread([pid] {
        int kq = kqueue();
        struct kevent ev;
        EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
        if (kq < 0 || kevent(kq, &ev, 1, nullptr, 0, nullptr) < 0) {
            if (errno != ESRCH) { perror("[api] parent watch"); return; }
        } else {
            struct kevent out;
            while (kevent(kq, nullptr, 0, &out, 1, nullptr) < 0 && errno == EINTR) {}
        }
        fprintf(stderr, "ios-user: api parent %d exited\n", pid);
        if (g_hooks.quit) g_hooks.quit();
    }).detach();
}

class ApiDisplay final : public Display {
public:
    std::unique_ptr<Display> inner;
    explicit ApiDisplay(std::unique_ptr<Display> d) : inner(std::move(d)) {}
    void present(const uint32_t* px, int stride) override {
        inner->present(px, stride);
        uint64_t s = ++g_seq;
        if (s == 1) push_all("{\"type\":\"firstFrame\"}");
        if (g_nclients.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cv.notify_all();
        }
    }
    bool savePNG(const std::string& p) override { return inner->savePNG(p); }
    void run() override { inner->run(); }
    void quit() override { inner->quit(); }
    uint64_t framesPresented() const override { return inner->framesPresented(); }
    uint64_t framesShown() const override { return inner->framesShown(); }
    bool latestFrame(std::vector<uint32_t>& out) override { return inner->latestFrame(out); }
};

}  // namespace

std::unique_ptr<Display> wrap(std::unique_ptr<Display> inner, int width, int height) {
    g_w = width, g_h = height;
    auto d = std::make_unique<ApiDisplay>(std::move(inner));
    g_inner = d->inner.get();
    return d;
}

bool start(const Config& cfg, Hooks hooks) {
    g_cfg = cfg;
    g_hooks = std::move(hooks);
    if (!g_inner) { fprintf(stderr, "ios-user: api: no display\n"); return false; }
    std::vector<uint32_t> probe;
    if (!g_inner->latestFrame(probe)) { fprintf(stderr, "ios-user: api: this display keeps no frame copy\n"); return false; }
    // A restarted boot (iOS reboot re-execs with the same argv) keeps the port and token it had.
    if (const char* p = getenv("IOSUSER_API_PORT"); p && getenv("IOSUSER_RESTARTED")) g_cfg.port = atoi(p);
    if (g_cfg.token.empty()) {
        char t[33];
        for (int i = 0; i < 16; i++) snprintf(t + 2 * i, 3, "%02x", (unsigned)arc4random_uniform(256));
        g_cfg.token = t;
        setenv("PURPLISH_API_TOKEN", t, 1);
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)g_cfg.port);
    if (inet_pton(AF_INET, g_cfg.host.c_str(), &a.sin_addr) != 1) {
        fprintf(stderr, "ios-user: api: bad host %s (IPv4 address)\n", g_cfg.host.c_str());
        close(fd);
        return false;
    }
    if (bind(fd, (sockaddr*)&a, sizeof a) < 0 || listen(fd, 8) < 0) {
        fprintf(stderr, "ios-user: api: cannot listen on %s:%d: %s\n", g_cfg.host.c_str(), g_cfg.port, strerror(errno));
        close(fd);
        return false;
    }
    socklen_t al = sizeof a;
    getsockname(fd, (sockaddr*)&a, &al);
    g_cfg.port = ntohs(a.sin_port);
    char ps[16];
    snprintf(ps, sizeof ps, "%d", g_cfg.port);
    setenv("IOSUSER_API_PORT", ps, 1);
    // A token the launcher passed is not logged (it has it). A generated one is, or nobody could connect.
    std::string shown = cfg.token.empty() ? g_cfg.token : "<PURPLISH_API_TOKEN>";
    fprintf(stderr, "ios-user: api ws://%s:%d/?token=%s\n", g_cfg.host.c_str(), g_cfg.port, shown.c_str());
    if (g_cfg.parentPid > 0) watch_parent(g_cfg.parentPid);
    g_started = true;
    std::thread([fd] {
        for (;;) {
            int c = accept(fd, nullptr, nullptr);
            if (c < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; perror("[api] accept"); return; }
            std::thread(serve, c).detach();
        }
    }).detach();
    return true;
}

void exiting(int code, const char* why) {
    if (!g_started) return;
    push_all("{\"type\":\"exit\",\"code\":" + std::to_string(code) + ",\"reason\":" + esc(why ? why : "") + "}");
    std::unique_lock<std::mutex> lk(g_mu);
    g_cv.wait_for(lk, std::chrono::milliseconds(200), [] {
        for (auto& c : g_list)
            if (!c->closed && !c->textq.empty()) return false;
        return true;
    });
}

void restarting() {
    if (!g_started) return;
    push_all("{\"type\":\"restart\"}");
    std::unique_lock<std::mutex> lk(g_mu);
    g_cv.wait_for(lk, std::chrono::milliseconds(200), [] {
        for (auto& c : g_list)
            if (!c->closed && !c->textq.empty()) return false;
        return true;
    });
}

}  // namespace host::api
