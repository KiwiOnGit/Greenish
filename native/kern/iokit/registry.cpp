#include "profile/profile.h"
#include "kern/abi64.h"
#include "kern/iokit/registry.h"

#include <CommonCrypto/CommonDigest.h>
#include <stdlib.h>

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <tuple>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <thread>
#include <iterator>
#include <sstream>

#include "kern/ipc/mig.h"
#include "kern/kernel.h"
#include "kern/iokit/user_client.h"
#include "kern/timerq.h"
#include "host/perf.h"
#include "gfx/gfx.h"

namespace kern::iokit {

using namespace ipc;

namespace {

constexpr int32_t kIOReturnNotFound = (int32_t)0xe00002f0;
constexpr int32_t kIOReturnBadArgument = (int32_t)0xe00002c2;

// ---- XML ----

const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64(const std::string& in) {
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) | (uint8_t)in[i + 2];
        out += kB64[v >> 18]; out += kB64[(v >> 12) & 63]; out += kB64[(v >> 6) & 63]; out += kB64[v & 63];
    }
    if (i + 1 == in.size()) {
        uint32_t v = (uint8_t)in[i] << 16;
        out += kB64[v >> 18]; out += kB64[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == in.size()) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
        out += kB64[v >> 18]; out += kB64[(v >> 12) & 63]; out += kB64[(v >> 6) & 63]; out += '=';
    }
    return out;
}

std::string unb64(const std::string& in) {
    std::string out;
    uint32_t v = 0;
    int n = 0;
    for (char c : in) {
        const char* p = strchr(kB64, c);
        if (!p || !c) continue;
        v = (v << 6) | (uint32_t)(p - kB64);
        if (++n == 4) { out += (char)(v >> 16); out += (char)(v >> 8); out += (char)v; v = 0; n = 0; }
    }
    if (n == 3) { out += (char)(v >> 10); out += (char)(v >> 2); }
    else if (n == 2) out += (char)(v >> 4);
    return out;
}

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else o += c;
    }
    return o;
}

std::string unesc(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '&') {
            if (!s.compare(i, 5, "&amp;")) { o += '&'; i += 4; continue; }
            if (!s.compare(i, 4, "&lt;")) { o += '<'; i += 3; continue; }
            if (!s.compare(i, 4, "&gt;")) { o += '>'; i += 3; continue; }
            if (!s.compare(i, 6, "&quot;")) { o += '"'; i += 5; continue; }
            if (!s.compare(i, 6, "&apos;")) { o += '\''; i += 5; continue; }
        }
        o += s[i];
    }
    return o;
}

void ser(const Value& v, std::string& o) {
    switch (v.kind) {
    case Value::Dict:
        o += "<dict>";
        for (auto& [k, x] : v.dict) { o += "<key>" + esc(k) + "</key>"; ser(*x, o); }
        o += "</dict>";
        break;
    case Value::Array:
        o += "<array>";
        for (auto& x : v.array) ser(*x, o);
        o += "</array>";
        break;
    case Value::String: o += "<string>" + esc(v.str) + "</string>"; break;
    case Value::Data: o += "<data>" + b64(v.str) + "</data>"; break;
    case Value::Number: {
        char b[64];
        snprintf(b, sizeof b, "<integer size=\"%d\">0x%llx</integer>", v.bits, (unsigned long long)v.num);
        o += b;
        break;
    }
    case Value::Bool: o += v.b ? "<true/>" : "<false/>"; break;
    }
}

struct Parser {
    const std::string& t;
    size_t p = 0;
    std::map<std::string, ValueRef> ids;
    explicit Parser(const std::string& s) : t(s) {}
    void ws() { while (p < t.size() && isspace((unsigned char)t[p])) p++; }
    // Reads "<tag attrs>" or "<tag/>"; returns false on '</'.
    bool open(std::string& tag, std::string& attrs, bool& empty) {
        ws();
        if (p >= t.size() || t[p] != '<') return false;
        if (p + 1 < t.size() && t[p + 1] == '/') return false;
        size_t e = t.find('>', p);
        if (e == std::string::npos) return false;
        std::string in = t.substr(p + 1, e - p - 1);
        p = e + 1;
        empty = !in.empty() && in.back() == '/';
        if (empty) in.pop_back();
        size_t sp = in.find_first_of(" \t\n");
        tag = in.substr(0, sp);
        attrs = sp == std::string::npos ? "" : in.substr(sp);
        return true;
    }
    void close() {
        ws();
        size_t e = t.find('>', p);
        p = e == std::string::npos ? t.size() : e + 1;
    }
    std::string text(const std::string& tag) {
        size_t e = t.find("</" + tag, p);
        if (e == std::string::npos) e = t.size();
        std::string s = t.substr(p, e - p);
        p = e;
        close();
        return s;
    }
    static std::string attr(const std::string& attrs, const char* name) {
        std::string k = std::string(name) + "=\"";
        size_t a = attrs.find(k);
        if (a == std::string::npos) return "";
        a += k.size();
        size_t b = attrs.find('"', a);
        return attrs.substr(a, b - a);
    }
    ValueRef value() {
        std::string tag, attrs;
        bool empty;
        if (!open(tag, attrs, empty)) return nullptr;
        std::string idref = attr(attrs, "IDREF");
        if (!idref.empty()) { auto it = ids.find(idref); if (!empty) close(); return it == ids.end() ? nullptr : it->second; }
        auto v = std::make_shared<Value>();
        if (tag == "dict") {
            v->kind = Value::Dict;
            while (!empty) {
                std::string kt, ka;
                bool ke;
                if (!open(kt, ka, ke)) { close(); break; }
                std::string key = ke ? "" : unesc(text(kt));
                ValueRef x = value();
                if (x) v->dict.push_back({key, x});
            }
        } else if (tag == "array" || tag == "set") {
            v->kind = Value::Array;
            while (!empty) {
                ValueRef x = value();
                if (!x) { close(); break; }
                v->array.push_back(x);
            }
        } else if (tag == "string") {
            v->kind = Value::String;
            if (!empty) v->str = unesc(text(tag));
        } else if (tag == "integer") {
            v->kind = Value::Number;
            std::string sz = attr(attrs, "size");
            v->bits = sz.empty() ? 32 : atoi(sz.c_str());
            if (!empty) v->num = strtoull(text(tag).c_str(), nullptr, 0);
        } else if (tag == "data") {
            v->kind = Value::Data;
            if (!empty) v->str = unb64(text(tag));
        } else if (tag == "true" || tag == "false") {
            v->kind = Value::Bool;
            v->b = tag == "true";
            if (!empty) close();
        } else {
            v->kind = Value::String;
            if (!empty) text(tag);
        }
        std::string id = attr(attrs, "ID");
        if (!id.empty()) ids[id] = v;
        return v;
    }
};

bool equal(const Value& a, const Value& b) {
    std::string x, y;
    ser(a, x);
    ser(b, y);
    return x == y;
}

// ---- kernel objects ----

struct MainObj : KObject {
    Registry* r;
    explicit MainObj(Registry* x) : r(x) {}
    const char* kind() const override { return "io_main"; }
    void handle(Kernel&, Task& s, std::unique_ptr<Message> m) override { r->handle(s, std::move(m), nullptr, nullptr, nullptr); }
};
struct EntryObj : KObject {
    Registry* r;
    Entry* e;
    EntryObj(Registry* x, Entry* y) : r(x), e(y) {}
    const char* kind() const override { return "io_registry_entry"; }
    void handle(Kernel&, Task& s, std::unique_ptr<Message> m) override { r->handle(s, std::move(m), e, nullptr, nullptr); }
};

}  // namespace

struct Iter : KObject {
    Registry* r;
    std::vector<Entry*> items;
    size_t idx = 0;
    const char* kind() const override { return "io_iterator"; }
    void handle(Kernel&, Task& s, std::unique_ptr<Message> m) override { r->handle(s, std::move(m), nullptr, this, nullptr); }
};
// Notification ports of one connection (io_connect_set_notification_port), shared with the
// send_async closure so async senders (vsync thread, HID injector) outlive the connection safely.
struct NotifyPorts {
    std::mutex mu;
    std::map<uint32_t, PortRef> ports;  // type -> port (we hold one send right on it)
};

namespace {
// The iokit async sender: one host thread that turns queued send_async calls into Mach messages.
// Callers only take `mu` (a leaf lock), so send_async is safe from any thread, including one that
// holds a module mutex the guest-side externalMethod path also takes, or Ipc::mu itself.
struct AsyncSender {
    struct Item { PortRef port; int32_t id; std::vector<uint8_t> body; };
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Item> q;
    ipc::Ipc* ipc = nullptr;
    bool started = false;
    uint64_t sent = 0, dropped = 0;
    void push(PortRef p, int32_t id, const void* b, size_t n) {
        std::lock_guard<std::mutex> g(mu);
        if (q.size() > 256) { dropped++; return; }
        q.push_back({std::move(p), id, std::vector<uint8_t>((const uint8_t*)b, (const uint8_t*)b + n)});
#ifdef IOS_USER_COOPERATIVE
        // S9: drain from a scheduler timer due now (clock 0 + when 0 = the current steady time).
        if (!started) { started = true; timerq::run_at(0, [] { return (uint64_t)0; }, [this](uint64_t) -> uint64_t { drain(); return 0; }); }
#else
        if (!started) { started = true; timerq::service("iokit sender", [this] { loop(); }).detach(); }
#endif
        cv.notify_one();
    }
    void loop() {
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [&] { return !q.empty(); });
            Item it = std::move(q.front());
            q.pop_front();
            lk.unlock();
            bool ok = send(it);
            lk.lock();
            if (ok) sent++; else dropped++;
        }
    }
    bool send(Item& it) {
        bool full;
        {
            std::lock_guard<std::mutex> g(ipc->mu);
            full = it.port->dead || it.port->queue.size() >= std::max<uint32_t>(it.port->qlimit, 1);
        }
        return !full && ipc->send_from_host(it.port, PORT_SEND, it.id, it.body.data(), it.body.size());
    }
#ifdef IOS_USER_COOPERATIVE
    void drain() {
        std::unique_lock<std::mutex> lk(mu);
        while (!q.empty()) {
            Item it = std::move(q.front());
            q.pop_front();
            lk.unlock();
            bool ok = send(it);
            lk.lock();
            if (ok) sent++; else dropped++;
        }
        started = false;   // the next push queues a new drain
    }
#endif
};
AsyncSender& async_sender() { static AsyncSender* s = new AsyncSender; return *s; }  // never destroyed

struct ExtraService { std::string name; std::vector<std::string> classes; std::string xml; std::vector<std::string> hidden_from; };
std::vector<ExtraService>& extra_services() { static std::vector<ExtraService> v; return v; }

// Latest host battery state (set_host_battery) and the registry that shows it. `mu` is a leaf lock.
struct HostBattery {
    std::mutex mu;
    bool have = false;
    int percent = 100;
    bool charging = false, external = true;
    Registry* reg = nullptr;
};
HostBattery& host_battery() { static HostBattery* b = new HostBattery; return *b; }   // never destroyed

// IOPM.h: iokit_family_msg(sub_iokit_pmu, 0x100); sys_iokit = err_system(0x38), sub_iokit_pmu = err_sub(9).
constexpr uint32_t kIOPMMessageBatteryStatusHasChanged = (0x38u << 26) | (9u << 14) | 0x100u;
constexpr uint32_t kIOServiceMessageNotificationType = 160, kOSNotificationMessageID = 53;
constexpr uint32_t kIOUserNotifyMaxMessageSize = 64;
}  // namespace

void set_host_battery(int percent, bool charging, bool external) {
    percent = std::clamp(percent, 0, 100);
    Registry* r;
    {
        auto& b = host_battery();
        std::lock_guard<std::mutex> g(b.mu);
        if (b.have && b.percent == percent && b.charging == charging && b.external == external) return;
        b.have = true;
        b.percent = percent, b.charging = charging, b.external = external;
        r = b.reg;
    }
    fprintf(stderr, "[iokit] host battery %d%%%s%s\n", percent, external ? ", external power" : "", charging ? ", charging" : "");
    if (r) r->apply_battery(true);
}

void Registry::apply_battery(bool notify) {
    if (!battery_) return;
    auto& b = host_battery();
    bool have;
    int pct;
    bool chg, ext;
    {
        std::lock_guard<std::mutex> g(b.mu);
        b.reg = this;
        have = b.have, pct = b.percent, chg = b.charging, ext = b.external;
    }
    if (!have) return;
    // The guest's status bar shows a curve of CurrentCapacity (profile table): send the largest capacity
    // it shows as at most the host's %, so both screens read the same.
    int cap = pct;
    if (const uint8_t* shown = chg ? profile::os().battery_shown_charging : profile::os().battery_shown_unplugged) {
        cap = 0;
        for (int c = 0; c <= 100; c++)
            if (shown[c] <= pct) cap = c;
    }
    std::lock_guard<std::mutex> g(k_.ipc.mu);
    Entry* ps = battery_;
    bool full = ext && !chg;   // on power, not charging: the host reports full
    ps->set("ExternalConnected", Value::boolean(ext));
    ps->set("IsCharging", Value::boolean(chg));
    ps->set("FullyCharged", Value::boolean(full));
    ps->set("CurrentCapacity", Value::n((uint64_t)cap));
    ps->set("Amperage", Value::n(chg ? 500u : ext ? 0u : (uint32_t)-200, 32));
    ps->set("InstantAmperage", Value::n(chg ? 500u : ext ? 0u : (uint32_t)-200, 32));
    // Minutes; 0xffff = still calculating. A rough figure from the design capacity at 200/500 mA.
    uint32_t mah = profile::dev().battery_design_mah;
    ps->set("TimeRemaining", Value::n(chg ? mah * (100 - cap) / 100 * 60 / 500 : ext ? 0 : mah * cap / 100 * 60 / 200));
    ps->set("AvgTimeToEmpty", Value::n(ext ? 0xffff : mah * cap / 100 * 60 / 200));
    ps->set("AvgTimeToFull", Value::n(chg ? mah * (100 - cap) / 100 * 60 / 500 : 0xffff));
    if (!notify) return;
    size_t sent = message_interest_held(ps, kIOPMMessageBatteryStatusHasChanged, nullptr, 0);
    if (sent) fprintf(stderr, "[iokit] battery status change -> %zu interest client(s)\n", sent);
}

size_t Registry::message_interest_held(Entry* e, uint32_t msg_type, const void* arg, size_t n) {
    // IOServiceMessageUserNotification::handler (xnu IOUserClient.cpp): complex message id 53, the
    // provider in one port descriptor (MAKE_SEND), then OSNotificationHeader64 {size, type, reference
    // as sent} and IOServiceInterestContent64 {messageType, argument (4 bytes for a 32-bit task)}.
    // size is extraSize: kIOUserNotifyMaxMessageSize + sizeof(IOServiceInterestContent64) = 76.
    // With argument data (messageClients argSize != 0) the handler copies up to 64 bytes in place of the
    // argument and msgh_size ends after them. IOKitLib (IODispatchCalloutFromCFMessage, 11D257 arm64) hands
    // the callback a pointer to them when more than 8 bytes follow messageType+4, else the 8-byte value.
    if (n > kIOUserNotifyMaxMessageSize) n = kIOUserNotifyMaxMessageSize;
    size_t sent = 0;
    for (auto it = interests_.begin(); it != interests_.end();) {
        // Gone when the wake port died or the client released the notification object (no senders).
        if (!it->wake || it->wake->dead || !it->obj || it->obj->srights == 0) {
            Right w{it->wake, PORT_SEND};
            if (w.port) k_.ipc.release(w);
            it = interests_.erase(it);
            continue;
        }
        if (it->e != e || it->type != "IOGeneralInterest") { ++it; continue; }
        auto m = std::make_unique<Message>();
        m->bits = 0x80000000u;
        m->id = kOSNotificationMessageID;
        it->wake->srights++;
        m->dest = Right{it->wake, PORT_SEND};
        m->data.assign(40, 0);
        auto put = [&](uint32_t v) { size_t o = m->data.size(); m->data.resize(o + 4); memcpy(&m->data[o], &v, 4); };
        uint32_t one = 1;
        memcpy(&m->data[24], &one, 4);
        Desc d;
        d.type = 0;
        d.off = 28;
        d.ports_type = PORT_SEND;
        PortRef pp = port_of(e);
        pp->srights++;
        d.right = Right{pp, PORT_SEND};
        m->descs.push_back(std::move(d));
        m->data[28 + 11] = 0;   // MACH_MSG_PORT_DESCRIPTOR
        put(kIOUserNotifyMaxMessageSize + 12);
        put(kIOServiceMessageNotificationType);
        m->data.insert(m->data.end(), it->ref.begin(), it->ref.end());
        put(msg_type);
        if (n) {
            const uint8_t* a = static_cast<const uint8_t*>(arg);
            m->data.insert(m->data.end(), a, a + n);
            while (m->data.size() & 3) m->data.push_back(0);
        } else {
            put(0);
            if (it->ref.size() == 64) put(0);   // 2869: client64, 8-byte argument
        }
        uint32_t sz = (uint32_t)m->data.size();
        memcpy(&m->data[4], &sz, 4);
        memcpy(&m->data[20], &m->id, 4);
        k_.ipc.deliver(std::move(m));
        sent++;
        ++it;
    }
    return sent;
}

struct Conn : KObject {
    Registry* r;
    Entry* service;
    uint32_t type;
    std::shared_ptr<NotifyPorts> notify = std::make_shared<NotifyPorts>();
    UserClientHost host;
    // Task that opened the connection (host's address space) and hosts for other tasks that call through the
    // connection's port (Registry::handle, io_connect_method), by pid; mem tells a reused pid apart.
    int ownerPid = 0;
    mem::GuestMem* ownerMem = nullptr;
    struct Foreign { mem::GuestMem* mem = nullptr; std::unique_ptr<UserClientHost> host; };
    std::map<int, Foreign> foreign;
    std::map<uint32_t, uint32_t> mapped32;   // io_connect_map_memory (old32) views: guest address -> size
    std::unique_ptr<UserClient> client;  // declared after host: destroyed first, host still valid
    ~Conn() { if (client) for (auto& [pid, f] : foreign) client->hostGone(f.host.get()); }
    const char* kind() const override { return "io_connect"; }
    void handle(Kernel&, Task& s, std::unique_ptr<Message> m) override { r->handle(s, std::move(m), nullptr, nullptr, this); }
};

int connect_trap(void* kobject, uint32_t index, const uint32_t* args) {
    auto* o = static_cast<ipc::KObject*>(kobject);
    if (!o || std::strcmp(o->kind(), "io_connect") != 0) return (int)0xe00002c2;   // kIOReturnBadArgument
    Conn* c = static_cast<Conn*>(o);
    return c->client ? c->client->trap(index, args) : kIOReturnUnsupported;
}

namespace {
// Stub user client: logs and refuses every call. Used for AppleCLCD / IOCoreSurfaceRoot until
// the gfx/ module registers real handlers, and for every other class.
struct StubClient : UserClient {
    std::string cls;
    explicit StubClient(std::string c) : cls(std::move(c)) {}
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t nin, const void*, size_t sin, uint64_t*, uint32_t* nout, void*,
                       size_t* sout) override {
        fprintf(stderr, "[iokit] %s externalMethod(selector %u, %u scalars, %zu struct bytes) -> kIOReturnUnsupported (stub)\n", cls.c_str(), sel, nin, sin);
        *nout = 0;
        *sout = 0;
        return kIOReturnUnsupported;
    }
    int mapMemory(uint32_t type, uint32_t*, uint32_t*) override {
        fprintf(stderr, "[iokit] %s mapMemory(type %u) -> kIOReturnUnsupported (stub)\n", cls.c_str(), type);
        return kIOReturnUnsupported;
    }
};
// AppleKeyStore with no passcode and no content protection keys: every call succeeds with zero
// outputs, except selector 17 (MKBGetDeviceLockState) = 3 (kMobileKeyBagDisabled: no passcode), and the
// key wrap pair securityd uses for every keychain item (aks_wrap_key / aks_unwrap_key): selector 10 wraps
// the item's 32-byte key (scalars: keybag, class), selector 11 unwraps it. They must round-trip: with no
// output securityd stored an empty wrapped key, could never decrypt the item again (ks_decrypt_data: GCM
// tag mismatch), and every keychain reader failed (ubd then exits and restarts forever, and SpringBoard's
// delete-app alert waits on it for good). No hardware key here: the wrapped form is an 8-byte marker
// (the RFC 3394 default IV, the size AES key wrap adds) + the key. An empty or foreign blob still fails.
// Passcode (Touch ID devices, which register AppleEffaceableStorage below; elsewhere keybagd cannot save a passcode
// keybag, so none of this runs and the answers stay the no-passcode ones). A software system keybag: keybagd sets the
// passcode with aks_change_secret (15) on the system bag (aks_get_system, 14), saves it (aks_save_bag, 3) to
// systembag.kb under a key in an effaceable locker, and at boot loads it back (aks_load_bag 6, aks_set_system 5);
// the device is then locked until aks_unlock_bag (12) gets the passcode. No real crypto: the blob carries a SHA-256
// of the passcode, which is all this needs to tell a right passcode from a wrong one.
struct SoftBag { bool pass = false; std::array<uint8_t, 32> hash{}; std::array<uint8_t, 16> uuid{}; };
struct SoftAks {
    std::mutex mu;
    std::map<uint64_t, SoftBag> bags;   // 0 = the system bag
    uint64_t next = 1;
    bool locked = false, unlocked_once = false;
    bool bio = false;   // last unlock was a fingerprint match (extended lock state 7)
    // The system bag survives a reboot: on a device AppleKeyStore has it loaded before keybagd starts (keybagd only
    // asks for it, aks_get_system). Kept in <overlay>/.ios-user-systembag (the host cwd is the overlay) in the
    // aks_save_bag blob form; a passcode bag boots locked.
    static constexpr const char* kFile = ".ios-user-systembag";
    SoftAks();
    void load();
    void save_system();
};
static SoftAks& soft_aks() { static SoftAks a; return a; }
// AppleKeyStore posts com.apple.mobile.keybagd.lock_status when the lock state changes: SpringBoard's
// SBUIBiometricEventMonitor learns "device locked" only from it (and then arms the lock-screen match), and
// reads extended state 7 after it to treat a fingerprint unlock as the unlock event.
static ipc::Ipc* g_aks_ipc = nullptr;
static constexpr const char* kLockStatusNote = "com.apple.mobile.keybagd.lock_status";
static constexpr const char* kFirstUnlockNote = "com.apple.mobile.keybagd.first_unlock";
static std::array<uint8_t, 32> secret_hash(const uint8_t* p, size_t n) {
    std::array<uint8_t, 32> h{};
    CC_SHA256(p, (CC_LONG)n, h.data());
    return h;
}
static constexpr char kBagMagic[8] = {'P', 'R', 'P', 'L', 'A', 'K', 'S', '1'};
SoftAks::SoftAks() { load(); }
void SoftAks::load() {   // boot: the saved system bag, locked if it has a passcode (mu held or not yet shared)
    bags.clear();
    next = 1;
    locked = unlocked_once = bio = false;
    arc4random_buf(bags[0].uuid.data(), 16);
    if (FILE* f = fopen(kFile, "rb")) {
        uint8_t b[57];
        if (fread(b, 1, sizeof b, f) == sizeof b && memcmp(b, kBagMagic, 8) == 0) {
            bags[0].pass = b[8];
            memcpy(bags[0].hash.data(), b + 9, 32);
            memcpy(bags[0].uuid.data(), b + 41, 16);
            locked = bags[0].pass;
            fprintf(stderr, "[aks] system keybag loaded: passcode %s\n", locked ? "on (locked)" : "off");
        }
        fclose(f);
    }
}
void SoftAks::save_system() {   // mu held
    uint8_t b[57];
    memcpy(b, kBagMagic, 8);
    b[8] = bags[0].pass;
    memcpy(b + 9, bags[0].hash.data(), 32);
    memcpy(b + 41, bags[0].uuid.data(), 16);
    if (FILE* f = fopen(kFile, "wb")) { fwrite(b, 1, sizeof b, f); fclose(f); }
}
static constexpr uint32_t kAksNotPermitted = 0xe00002e2;   // kIOReturnNotPermitted: wrong passcode
// AppleEffaceableStorage lockers (keybagd's storeBlastableBytes = selector 6, loadBlastableBytes = 5): small blobs by
// id, kept in <overlay>/.ios-user-effaceable (the host cwd is the overlay) so they survive a reboot as on a device.
struct EffaceableClient : UserClient {
    static constexpr const char* kFile = ".ios-user-effaceable";
    static std::mutex& mu() { static std::mutex m; return m; }
    static std::map<uint64_t, std::vector<uint8_t>> load() {
        std::map<uint64_t, std::vector<uint8_t>> m;
        FILE* f = fopen(kFile, "rb");
        if (!f) return m;
        uint64_t id; uint32_t n;
        while (fread(&id, 8, 1, f) == 1 && fread(&n, 4, 1, f) == 1 && n <= 65536) {
            std::vector<uint8_t> b(n);
            if (n && fread(b.data(), 1, n, f) != n) break;
            m[id] = std::move(b);
        }
        fclose(f);
        return m;
    }
    static void save(const std::map<uint64_t, std::vector<uint8_t>>& m) {
        FILE* f = fopen(kFile, "wb");
        if (!f) return;
        for (auto& [id, b] : m) {
            uint32_t n = (uint32_t)b.size();
            fwrite(&id, 8, 1, f); fwrite(&n, 4, 1, f); fwrite(b.data(), 1, n, f);
        }
        fclose(f);
    }
    int externalMethod(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin_p, size_t sin, uint64_t*, uint32_t* nout,
                       void* sout_p, size_t* sout) override {
        *nout = 0;
        std::lock_guard<std::mutex> g(mu());
        int r = kIOReturnSuccess;
        if (sel == 6 && nin >= 1 && sin_p && sin <= 65536) {   // store
            auto m = load();
            m[in[0]].assign((const uint8_t*)sin_p, (const uint8_t*)sin_p + sin);
            save(m);
            *sout = 0;
        } else if (sel == 5 && nin >= 1) {   // load
            auto m = load();
            auto it = m.find(in[0]);
            if (it == m.end()) { *sout = 0; r = kIOReturnNotFound; }
            else if (!sout_p || *sout < it->second.size()) { *sout = 0; r = gfx::kIOReturnNoSpace; }
            else { memcpy(sout_p, it->second.data(), it->second.size()); *sout = it->second.size(); }
        } else {
            *sout = 0;
        }
        fprintf(stderr, "[iokit] AppleEffaceableStorage externalMethod(selector %u, id %llx, %zu bytes) -> 0x%x\n", sel,
                nin ? (unsigned long long)in[0] : 0ull, sel == 5 ? *sout : sin, r);
        return r;
    }
};
struct KeyStoreClient : UserClient {
    static constexpr uint8_t kWrapMark[8] = {0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6};
    // The keybag calls (see SoftAks). -1: not one of them, the caller answers as before.
    static int soft_keybag(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin_p, size_t sin, uint64_t* out,
                           uint32_t* nout, void* sout_p, size_t* sout) {
        SoftAks& k = soft_aks();
        std::lock_guard<std::mutex> g(k.mu);
        const uint8_t* p = (const uint8_t*)sin_p;
        auto done = [&](int r, size_t outn = 0) { if (sout) *sout = outn; return r; };
        auto bag = [&](uint64_t h) -> SoftBag* { auto it = k.bags.find(h); return it == k.bags.end() ? nullptr : &it->second; };
        switch (sel) {
        case 14:   // aks_get_system -> handle
            if (*nout >= 1) out[0] = 0;
            return done(kIOReturnSuccess);
        case 15: {   // aks_change_secret(handle, ...; struct: u32 2, then {u32 len, bytes, pad to 4} old, new)
            SoftBag* b = nin >= 1 ? bag(in[0]) : nullptr;
            if (!b || !p || sin < 4) return done(kIOReturnBadArgument);
            std::vector<std::vector<uint8_t>> parts;
            uint32_t cnt; memcpy(&cnt, p, 4);
            size_t o = 4;
            for (uint32_t i = 0; i < cnt && i < 4 && o + 4 <= sin; i++) {
                uint32_t n; memcpy(&n, p + o, 4); o += 4;
                if (o + n > sin) return done(kIOReturnBadArgument);
                parts.emplace_back(p + o, p + o + n);
                o += (n + 3) & ~3u;
            }
            if (parts.size() < 2) return done(kIOReturnBadArgument);
            if (b->pass && secret_hash(parts[0].data(), parts[0].size()) != b->hash) return done(kAksNotPermitted);
            b->pass = !parts[1].empty();
            b->hash = secret_hash(parts[1].data(), parts[1].size());
            if (in[0] == 0) k.locked = false, k.unlocked_once = true;
            if (*nout >= 1) out[0] = 0;
            if (in[0] == 0) k.save_system();
            fprintf(stderr, "[aks] change_secret on bag %llu: passcode %s\n", (unsigned long long)in[0], b->pass ? "set" : "removed");
            return done(kIOReturnSuccess);
        }
        case 3: {   // aks_save_bag(handle) -> blob
            SoftBag* b = nin >= 1 ? bag(in[0]) : nullptr;
            if (!b) return done(kIOReturnBadArgument);
            uint8_t blob[8 + 1 + 32 + 16];
            memcpy(blob, kBagMagic, 8);
            blob[8] = b->pass;
            memcpy(blob + 9, b->hash.data(), 32);
            memcpy(blob + 41, b->uuid.data(), 16);
            if (!sout_p || *sout < sizeof blob) return done(gfx::kIOReturnNoSpace);
            memcpy(sout_p, blob, sizeof blob);
            return done(kIOReturnSuccess, sizeof blob);
        }
        case 6: {   // aks_load_bag(blob) -> handle
            if (!p || sin < 57 || memcmp(p, kBagMagic, 8) != 0) return done(kIOReturnBadArgument);
            uint64_t h = k.next++;
            SoftBag& b = k.bags[h];
            b.pass = p[8];
            memcpy(b.hash.data(), p + 9, 32);
            memcpy(b.uuid.data(), p + 41, 16);
            if (*nout >= 1) out[0] = h;
            return done(kIOReturnSuccess);
        }
        case 2: {   // aks_create_bag(type; struct passcode) -> handle
            uint64_t h = k.next++;
            SoftBag& b = k.bags[h];
            b.pass = p && sin;
            b.hash = secret_hash(p, p ? sin : 0);
            arc4random_buf(b.uuid.data(), 16);
            if (*nout >= 1) out[0] = h;
            return done(kIOReturnSuccess);
        }
        case 5: {   // aks_set_system(handle): it becomes the system bag, locked if it has a passcode
            SoftBag* b = nin >= 1 ? bag(in[0]) : nullptr;
            if (!b) return done(kIOReturnBadArgument);
            if (in[0] != 0) { k.bags[0] = *b; k.bags.erase(in[0]); }
            k.locked = k.bags[0].pass;
            k.save_system();
            fprintf(stderr, "[aks] set_system: passcode %s\n", k.bags[0].pass ? "on (locked)" : "off");
            return done(kIOReturnSuccess);
        }
        case 4:   // aks_unload_bag(handle)
            if (nin >= 1 && in[0] != 0) k.bags.erase(in[0]);
            return done(kIOReturnSuccess);
        case 12: {   // aks_unlock_bag(handle; struct passcode)
            SoftBag* b = nin >= 1 ? bag(in[0]) : nullptr;
            if (!b) return done(kIOReturnBadArgument);
            bool ok = !b->pass || secret_hash(p, p ? sin : 0) == b->hash;
            if (ok && in[0] == 0) k.locked = false, k.unlocked_once = true, k.bio = false;
            fprintf(stderr, "[aks] unlock_bag %llu: %s\n", (unsigned long long)in[0], ok ? "ok" : "wrong passcode");
            return done(ok ? kIOReturnSuccess : kAksNotPermitted);
        }
        case 8: case 32:   // MKBLockDevice (grace period: "Require Passcode" Immediately is all we do), MKBLockDeviceNow
            if (k.bags[0].pass && !k.locked) { k.locked = true, k.bio = false; fprintf(stderr, "[aks] device locked (sel %u)\n", sel); }
            return done(kIOReturnSuccess);
        case 9: {   // MKBUnlockDevice(struct passcode)
            // Empty passcode after a fingerprint unlock (SpringBoard's unlock): the keybag is already open.
            bool ok = !k.bags[0].pass || (!sin && !k.locked) || secret_hash(p, p ? sin : 0) == k.bags[0].hash;
            if (ok && sin) k.locked = false, k.unlocked_once = true, k.bio = false;
            fprintf(stderr, "[aks] unlock device (%zu bytes): %s\n", sin, ok ? "ok" : "wrong passcode");
            return done(ok ? kIOReturnSuccess : kAksNotPermitted);
        }
        case 13:   // aks_lock_bag(handle)
            if (nin >= 1 && in[0] == 0 && k.bags[0].pass) k.locked = true;
            return done(kIOReturnSuccess);
        case 23: {   // aks_get_bag_uuid(handle) -> 16 bytes
            SoftBag* b = nin >= 1 ? bag(in[0]) : nullptr;
            if (!b || !sout_p || *sout < 16) return -1;
            memcpy(sout_p, b->uuid.data(), 16);
            return done(kIOReturnSuccess, 16);
        }
        }
        return -1;
    }
    int externalMethod(uint32_t sel, const uint64_t* in, uint32_t nin, const void* sin_p, size_t sin, uint64_t* out, uint32_t* nout,
                       void* sout_p, size_t* sout) override {
        for (uint32_t i = 0; i < *nout; i++) out[i] = 0;
        static const bool aks_log = getenv("IOSUSER_AKS_LOG") != nullptr;
        if (aks_log) {
            fprintf(stderr, "[aks] pid %d sel %u in[%u]", (kern::Kernel::current() ? kern::Kernel::current()->task->pid : -1), sel, nin);
            for (uint32_t i = 0; i < nin && i < 6; i++) fprintf(stderr, " %llx", (unsigned long long)in[i]);
            fprintf(stderr, " struct %zu, out %u scalars %zu bytes\n", sin, *nout, sout ? *sout : 0);
        }
        // aks_wrap_key (10: in keybag, class; struct key -> out actual class; struct wrapped) and aks_unwrap_key (11: in
        // keybag, class; struct wrapped -> struct key). iOS 8 securityd stores the class wrap returns in every keychain
        // item (v3 blob) and maps it to the item's protection on read: class 0 and an empty wrapped key made securityd
        // crash (SecAccessControlCopyData(NULL)) on every boot after the first. No device keys here: the "wrap" is the
        // RFC 3394 IV (8 bytes, the real wrap's overhead) then the key, and unwrap strips it.
        // Soft keybag (passcode) only on Touch ID devices, which have AppleEffaceableStorage; the others answer as before.
        static const bool soft = profile::dev().touch_id;
        if (soft && (sel == 2 || sel == 3 || sel == 4 || sel == 5 || sel == 6 || sel == 8 || sel == 9 || sel == 12 || sel == 13 ||
                     sel == 14 || sel == 15 || sel == 23 || sel == 32)) {
            auto state = [] {
                SoftAks& k = soft_aks();
                std::lock_guard<std::mutex> g(k.mu);
                return std::make_tuple(k.bags[0].pass, k.locked, k.unlocked_once);
            };
            auto before = state();
            int r = soft_keybag(sel, in, nin, sin_p, sin, out, nout, sout_p, sout);
            if (r != -1) {
                auto after = state();
                if (after != before && g_aks_ipc) {   // user client methods run under Ipc::mu
                    bool ok = g_aks_ipc->notify_post_held(kLockStatusNote);
                    fprintf(stderr, "[aks] lock state changed (sel %u): posted lock_status%s\n", sel, ok ? "" : " FAILED (no notifyd port yet)");
                    // First unlock since boot of a passcode bag: biometrickitd restores its templates on it.
                    if (std::get<0>(after) && std::get<2>(after) && !std::get<2>(before)) g_aks_ipc->notify_post_held(kFirstUnlockNote);
                }
                return r;
            }
        }
        if (profile::ios8plus() && (sel == 10 || sel == 11) && nin >= 2) {
            static const uint8_t iv[8] = {0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6};
            const uint8_t* src = (const uint8_t*)sin_p;
            uint8_t* dst = (uint8_t*)sout_p;
            if (sel == 10) {
                if (sin + 8 > *sout) return gfx::kIOReturnNoSpace;
                memcpy(dst, iv, 8);
                memcpy(dst + 8, src, sin);
                *sout = sin + 8;
                if (*nout >= 1) out[0] = in[1];   // the class asked for
            } else {
                if (sin < 8 || memcmp(src, iv, 8) != 0) return kIOReturnBadArgument;   // not ours (e.g. empty, old items)
                if (sin - 8 > *sout) return gfx::kIOReturnNoSpace;
                memcpy(dst, src + 8, sin - 8);
                *sout = sin - 8;
                *nout = 0;
            }
            return kIOReturnSuccess;
        }
        bool passcode = false, locked = false, once = false;
        if (soft) {
            SoftAks& k = soft_aks();
            std::lock_guard<std::mutex> g(k.mu);
            passcode = k.bags[0].pass, locked = k.locked, once = k.unlocked_once;
        }
        // MKBGetDeviceLockState: 3 kMobileKeyBagDisabled (no passcode), else 1 locked / 0 unlocked.
        if (sel == 17 && *nout >= 1) out[0] = !passcode ? 3 : locked ? 1 : 0;
        // Extended lock state (35; MKBGetDeviceLockState with ExtendedDeviceLockState): as 17, plus 7 after an unlock
        // by a fingerprint match.
        if (soft && sel == 35 && *nout >= 1) {
            bool bio;
            { SoftAks& k = soft_aks(); std::lock_guard<std::mutex> g(k.mu); bio = k.bio; }
            out[0] = !passcode ? 3 : locked ? 1 : bio ? 7 : 0;
            if (sout) *sout = 0;
            return kIOReturnSuccess;
        }
        if (sel == 7 && *nout >= 1 && passcode) {   // aks_get_lock_state with a passcode: bit 0 locked, bit 2 unlocked since boot
            out[0] = (locked ? 1 : 0) | (once ? 4 : 0);
            *sout = 0;
            return kIOReturnSuccess;
        }
        // aks_get_lock_state (selector 7): bit 2 = unlocked since boot. iOS 8 MKBDeviceUnlockedSinceBoot reads it;
        // 0 makes datamigrator launch PreBoard (the passcode-at-boot app) and wait for it forever. With no passcode a
        // real device is unlocked since boot on every version; iOS 7 biometrickitd restores its fingerprint templates
        // only then (else it waits for keybagd's first_unlock, which never comes). Other iOS 7 devices keep 0 for now.
        if (sel == 7 && *nout >= 1 && (profile::ios8plus() || profile::dev().touch_id)) out[0] = 4;
        if (sel == 10 && sin_p && sin > 0 && sin <= 64) {   // wrap
            if (!sout_p || *sout < sin + 8) { *sout = 0; return kIOReturnBadArgument; }
            memcpy(sout_p, kWrapMark, 8);
            memcpy((uint8_t*)sout_p + 8, sin_p, sin);
            *sout = sin + 8;
            return kIOReturnSuccess;
        }
        if (sel == 11) {   // unwrap
            if (!sin_p || sin <= 8 || memcmp(sin_p, kWrapMark, 8) != 0 || !sout_p || *sout < sin - 8) { *sout = 0; return kIOReturnBadArgument; }
            memcpy(sout_p, (const uint8_t*)sin_p + 8, sin - 8);
            *sout = sin - 8;
            return kIOReturnSuccess;
        }
        *sout = 0;
        static int logged = 0;
        if (logged++ < 40) fprintf(stderr, "[iokit] AppleKeyStore externalMethod(selector %u, %u scalars, %zu struct bytes) -> ok\n", sel, nin, sin);
        return kIOReturnSuccess;
    }
};
std::map<std::string, UserClientFactory>& factories() {
    static std::map<std::string, UserClientFactory> f = {
        {"AppleKeyStore", [](const std::string&, uint32_t) { return std::make_unique<KeyStoreClient>(); }},
        {"AppleEffaceableStorage", [](const std::string&, uint32_t) { return std::make_unique<EffaceableClient>(); }},
        {"AppleCLCD", [](const std::string& c, uint32_t) { return std::make_unique<StubClient>(c); }},
        {"IOCoreSurfaceRoot", [](const std::string& c, uint32_t) { return std::make_unique<StubClient>(c); }},
    };
    return f;
}
}  // namespace

void register_user_client(const std::string& service_class, UserClientFactory f) { factories()[service_class] = std::move(f); }
void clear_services() { extra_services().clear(); }

void register_service(const std::string& name, const std::vector<std::string>& classes, const std::string& props_xml,
                      const std::vector<std::string>& hidden_from) {
    extra_services().push_back({name, classes, props_xml, hidden_from});
}

std::string serialize_xml(const Value& v) { std::string o; ser(v, o); return o; }
ValueRef parse_xml(const std::string& text) { Parser p(text); return p.value(); }

// OSSerializeBinary (kOSSerializeBinarySignature = 0x000000d3) -> ValueRef.
// Used by iOS 10+ / iOS 13 IOKit *_bin MIG calls (2880..2884).
ValueRef parse_os_bin(const uint8_t* p, size_t n) {
    if (!p || n < 4) return nullptr;
    uint32_t sig = 0;
    memcpy(&sig, p, 4);
    if (sig != 0x000000d3u) return parse_xml(std::string((const char*)p, n));
    size_t pos = 4;
    std::vector<ValueRef> objs;
    std::function<ValueRef(bool&)> rd = [&](bool& end_col) -> ValueRef {
        end_col = false;
        if (pos + 4 > n) return nullptr;
        uint32_t tag = 0;
        memcpy(&tag, p + pos, 4); pos += 4;
        end_col = (tag & 0x80000000u) != 0;
        uint32_t type = (tag >> 24) & 0x1f;
        uint32_t len = tag & 0x00ffffffu;
        ValueRef v;
        switch (type) {
        case 1: {  // kOSSerializeDictionary
            v = std::make_shared<Value>();
            v->kind = Value::Dict;
            objs.push_back(v);
            while (pos + 4 <= n) {
                bool ek = false, ev = false;
                ValueRef k = rd(ek);
                if (!k) break;
                ValueRef val = rd(ev);
                if (!val) break;
                v->dict.push_back({k->str, val});
                if (ev) break;
            }
            return v;
        }
        case 2: case 3: {  // kOSSerializeArray / kOSSerializeSet
            v = std::make_shared<Value>();
            v->kind = Value::Array;
            objs.push_back(v);
            while (pos + 4 <= n) {
                bool ee = false;
                ValueRef el = rd(ee);
                if (!el) break;
                v->array.push_back(el);
                if (ee) break;
            }
            return v;
        }
        case 4: {  // kOSSerializeNumber (64-bit value follows)
            if (pos + 8 > n) return nullptr;
            uint64_t num = 0;
            memcpy(&num, p + pos, 8); pos += 8;
            v = Value::n(num);
            objs.push_back(v);
            return v;
        }
        case 8: case 9: {  // kOSSerializeSymbol / kOSSerializeString
            if (pos + len > n) return nullptr;
            size_t slen = len;
            if (type == 8 && slen && p[pos + slen - 1] == 0) slen--;
            v = Value::s(std::string((const char*)(p + pos), slen));
            pos += (len + 3) & ~3u;
            objs.push_back(v);
            return v;
        }
        case 10: {  // kOSSerializeData
            if (pos + len > n) return nullptr;
            v = Value::d(std::string((const char*)(p + pos), len));
            pos += (len + 3) & ~3u;
            objs.push_back(v);
            return v;
        }
        case 11: {  // kOSSerializeBoolean
            v = Value::boolean(len != 0);
            objs.push_back(v);
            return v;
        }
        case 12: {  // kOSSerializeObject (back-reference)
            return len < objs.size() ? objs[len] : nullptr;
        }
        default:
            return nullptr;
        }
    };
    bool dummy = false;
    return rd(dummy);
}

const Value* Value::get(const std::string& k) const {
    for (auto& [kk, v] : dict)
        if (kk == k) return v.get();
    return nullptr;
}

void Entry::set(const std::string& k, ValueRef v) {
    props.kind = Value::Dict;
    for (auto& [kk, vv] : props.dict)
        if (kk == k) { vv = std::move(v); return; }
    props.dict.push_back({k, std::move(v)});
}

bool Entry::conforms(const std::string& cls) const {
    for (auto& c : classes)
        if (c == cls) return true;
    return false;
}

// ---- registry ----

static const std::vector<std::string> kService = {"IOService", "IORegistryEntry", "OSObject"};
static std::vector<std::string> chain(std::initializer_list<const char*> head) {
    std::vector<std::string> v(head.begin(), head.end());
    v.insert(v.end(), kService.begin(), kService.end());
    return v;
}

void aks_reboot() {
    SoftAks& k = soft_aks();
    std::lock_guard<std::mutex> g(k.mu);
    k.load();
}

bool aks_biometric_unlock() {
    {
        SoftAks& k = soft_aks();
        std::lock_guard<std::mutex> g(k.mu);
        if (!k.bags[0].pass || !k.locked) return false;
        k.locked = false, k.unlocked_once = true, k.bio = true;
    }
    bool ok = g_aks_ipc && g_aks_ipc->notify_post(kLockStatusNote);
    fprintf(stderr, "[aks] fingerprint match: device unlocked, posted lock_status%s\n", ok ? "" : " FAILED");
    return true;
}

std::unique_ptr<Registry> Registry::create(Kernel& k) { return std::make_unique<Registry>(k); }

Registry::Registry(Kernel& k) : k_(k) {
    g_aks_ipc = &k.ipc;
    main_ = k.ipc.new_port("io_main", std::make_shared<MainObj>(this));
    root_ = std::make_unique<Entry>();
    root_->name = "Root";
    root_->classes = {"IORegistryEntry", "OSObject"};
    root_->id = next_id_++;
    root_->set("IOKitBuildVersion", Value::s("Darwin Kernel Version 10.4.0 (ios-user)"));
    root_->set("IORegistryPlanes", [] {
        auto d = std::make_shared<Value>();
        d->kind = Value::Dict;
        d->dict = {{"IOService", Value::s("IOService")}, {"IODeviceTree", Value::s("IODeviceTree")}, {"IOPower", Value::s("IOPower")}};
        return d;
    }());
    auto res = std::make_unique<Entry>();
    res->name = "IOResources";
    res->classes = chain({"IOResources"});
    res->parent = root_.get();
    res->id = next_id_++;
    root_->children.push_back(std::move(res));
}

void Registry::load_device_tree(const std::string& path) {
    auto plat = std::make_unique<Entry>();
    Entry* pe = plat.get();
    pe->parent = root_.get();
    pe->classes = chain({"IOPlatformExpertDevice"});
    pe->dt_name = "device-tree";
    pe->name = profile::dev().hw_model;
    pe->id = next_id_++;
    root_->children.insert(root_->children.begin(), std::move(plat));
    dt_root_ = pe;

    std::string buf;
    if (!path.empty()) {
        std::ifstream f(path, std::ios::binary);
        buf.assign(std::istreambuf_iterator<char>(f), {});
    }
    size_t pos = 0;
    auto u32 = [&]() -> uint32_t { uint32_t v = 0; if (pos + 4 <= buf.size()) memcpy(&v, buf.data() + pos, 4); pos += 4; return v; };
    int count = 0;
    std::function<void(Entry*)> node = [&](Entry* e) {
        uint32_t np = u32(), nc = u32();
        for (uint32_t i = 0; i < np && pos + 36 <= buf.size(); i++) {
            std::string name(buf.data() + pos, strnlen(buf.data() + pos, 32));
            pos += 32;
            uint32_t len = u32() & 0x7fffffff;
            if (pos + len > buf.size()) { pos = buf.size(); return; }
            e->set(name, Value::d(buf.substr(pos, len)));
            pos += (len + 3) & ~3u;
        }
        if (const Value* n = e->props.get("name")) {
            std::string s = n->str.c_str();
            // The 10B329 DeviceTree has a child of "product" whose name is binary garbage (a node
            // iBoot rewrites). Give such a node a printable placeholder name (cosmetic: configd's
            // InterfaceNamer walks and logs every entry).
            if (std::any_of(s.begin(), s.end(), [](char ch) { return (unsigned char)ch < 0x20 || (unsigned char)ch >= 0x7f; }))
                s = "node-" + std::to_string(count);
            if (e != pe) { e->dt_name = s; e->name = s; }
        }
        count++;
        for (uint32_t i = 0; i < nc && pos < buf.size(); i++) {
            auto c = std::make_unique<Entry>();
            c->parent = e;
            c->classes = chain({"IOPlatformDevice"});
            c->id = next_id_++;
            Entry* cp = c.get();
            e->children.push_back(std::move(c));
            node(cp);
        }
    };
    if (buf.size() > 8) node(pe);
    fprintf(stderr, "[iokit] device tree: %d nodes from %s\n", count, path.empty() ? "(none)" : path.c_str());
    if (const Value* m = pe->props.get("model")) pe->name = m->str.c_str();
    if (const Value* c = pe->props.get("compatible")) (void)c;    // iBoot fills these root-node strings from syscfg at boot; the decrypted DeviceTree.bin has
    // them zeroed. lockdownd's ModelNumber/RegionInfo (Settings > General > About "Model") come
    // from here; Preferences' About reads "model-number" directly. Values from the device profile.
    auto dtstr = [&](const char* k, const char* v) {
        std::string s(v);
        s.resize(32, '\0');
        pe->set(k, Value::d(s));
    };
    dtstr("serial-number", "ios-user0001");
    dtstr("mlb-serial-number", "ios-user-mlb0001");
    dtstr("model-number", profile::dev().model_number);
    dtstr("region-info", profile::dev().region_info);
    dtstr("platform-name", profile::dev().platform_name);
    pe->set("IOPlatformSerialNumber", Value::s("ios-user0001"));
    // iBoot also fills product/product-id (20 bytes, zero in the decrypted DeviceTree.bin): libMobileGestalt's
    // MGIsDeviceOfType compares it against a SHA-1 the caller passes. iOS 6 GraphicsServices (font cache pick)
    // asks MGIsDeviceOfType for the 3GS and then loads CGFontCacheUR (_UH_ fonts, the only ones its rootfs has);
    // with zeros it took CGFontCache (_H_ fonts, absent), every font came back nil and SpringBoard threw on a nil
    // NSParagraphStyle. Value is that hash. Only the 3GS on iOS 6+ for now.
    if (!strcmp(profile::dev().id, "n88ap") && atoi(profile::os().version) >= 6)
        for (auto& c : pe->children)
            if (c->dt_name == "product") {
                static const unsigned char id[20] = {0x87, 0x84, 0xae, 0x8d, 0x70, 0x66, 0xb0, 0xf0, 0x13, 0x6b,
                                                     0xe9, 0x1d, 0xcf, 0xe6, 0x32, 0xa4, 0x36, 0xff, 0xd6, 0xfb};
                c->set("product-id", Value::d(std::string((const char*)id, 20)));
            }
    pe->set("IOPlatformUUID", Value::s("00000000-0000-1000-8000-000000000001"));

    // IODTNVRAM on the "options" node (synthesized if missing). Variables are this host's fakes.
    Entry* opt = nullptr;
    for (auto& c : pe->children)
        if (c->dt_name == "options") opt = c.get();
    if (!opt) {
        auto c = std::make_unique<Entry>();
        c->parent = pe;
        c->dt_name = c->name = "options";
        c->id = next_id_++;
        opt = c.get();
        pe->children.push_back(std::move(c));
    }
    opt->classes = chain({"IODTNVRAM"});
    opt->props.dict.clear();
    opt->set("auto-boot", Value::boolean(true));
    opt->set("backlight-level", Value::d("1424"));
    opt->set("boot-args", Value::s(""));
    opt->set("com.apple.System.tz0-size", Value::d("0xc0000"));
    opt->set("platform-uuid", Value::d("00000000-0000-1000-8000-000000000001"));
    for (auto& c : pe->children) {
        if (c->dt_name != "chosen") continue;
        c->classes = chain({"IOService"});
        // iBoot also fills chosen/display-scale (u32; 0 in the decrypted DeviceTree.bin). iOS 6
        // backboardd (BKDisplayStartWindowServer) divides every touch location by it, so 0 made each
        // touch point inf/NaN and contextIdAtPosition: never found a context. iOS 4.3 GraphicsServices takes
        // the main screen scale from it (0: scale 1, a 640-point screen, so UIKit picked the iPad idiom and
        // ~ipad artwork). Gated to iOS 4.3+ to keep the 3.x/4.2.1 boots byte-identical; real iBoot sets it on every version.
        const Value* ds = c->props.get("display-scale");
        if (profile::os().gfx_v6 || profile::os().mfb_swap_v6) {
            uint32_t sc = profile::dev().display_scale ? profile::dev().display_scale : profile::dev().screen_w >= 640 ? 2 : 1;
            bool force_scale = profile::dev().display_scale != 0;
            if (force_scale || (ds && ds->str.size() >= 4 && !memcmp(ds->str.data(), "\0\0\0\0", 4)))
                c->set("display-scale", Value::d(std::string((const char*)&sc, 4)));
        }
    }
    // iBoot fills arm-io/clcd/dot-pitch (or disp0/dot-pitch on A7+); MobileGestalt main-screen-pitch reads it.
    if (uint32_t dp = profile::dev().dot_pitch) {
        for (auto& io : pe->children) {
            if (io->dt_name != "arm-io") continue;
            for (auto& c : io->children) {
                if (c->dt_name == "clcd" || c->dt_name == "disp0") {
                    c->set("dot-pitch", Value::d(std::string((const char*)&dp, 4)));
                }
            }
        }
    }
    // Display services the user clients hang off (not in the DeviceTree; XNU drivers publish them).
    auto clcd = std::make_unique<Entry>();
    clcd->parent = pe;
    if (const char* hc = profile::dev().clcd_class) {   // e.g. AppleM2CLCD (iPhone 3GS)
        // iPhone OS 3.0 on the 2G/3G: QuartzCore's H1Display (AppleH1CLCD) always takes MBXServer, which draws and
        // swaps through the MBX 2D unit (not emulated). As AppleM2CLCD the display is an M2Display, which probes an
        // ES 2.0 context first and then runs EAGLServer on the GL override, as on the 3GS (kern/bsd_file.cpp access).
        if (!strncmp(profile::os().version, "3.0", 3) && !strcmp(hc, "AppleH1CLCD")) hc = "AppleM2CLCD";
        clcd->name = hc;
        clcd->classes = chain({hc, "AppleCLCD", "IOMobileFramebuffer"});
    } else {
        clcd->name = "AppleCLCD";
        clcd->classes = chain({"AppleCLCD", "IOMobileFramebuffer"});
    }
    clcd->id = next_id_++;
    clcd->user_client = "AppleCLCDUserClient";
    // IOMobileFramebuffer::init publishes swap_notify_trace (9A334 kernelcache); iOS 5 IOMobileFramebufferOpen
    // CFReleases the value unchecked (CF HALT, bkpt 0xcf, in SpringBoard when it is missing).
    if (profile::os().mfb_swap_notify_trace) clcd->set("swap_notify_trace", Value::boolean(false));
    pe->children.push_back(std::move(clcd));
    auto cs = std::make_unique<Entry>();
    cs->parent = root_.get();
    cs->name = "IOCoreSurfaceRoot";
    cs->classes = chain({"IOCoreSurfaceRoot"});
    cs->id = next_id_++;
    cs->user_client = "IOCoreSurfaceRootUserClient";
    root_->children.push_back(std::move(cs));
    // Power management root (IOPower:/IOPowerConnection/IOPMrootDomain). IORegisterForSystemPower
    // opens it and asks for interest notifications; PersistentConnection (locationd, SpringBoard)
    // asserts if that fails.
    auto pm = std::make_unique<Entry>();
    pm->parent = root_.get();
    pm->name = "IOPMrootDomain";
    pm->classes = chain({"IOPMrootDomain"});
    pm->id = next_id_++;
    pm->props.kind = Value::Dict;
    pm->set("IOClass", Value::s("IOPMrootDomain"));
    pm->set("SystemPowerCapabilities", Value::n(0xf));
    {
        // IOPMCopyPowerProfiles takes its deep-copying path only with an override dict here; the
        // other path adds defaults into immutable plist dictionaries and configd hits CF's HALT.
        auto od = std::make_shared<Value>();
        od->kind = Value::Dict;
        pm->set("SystemPowerProfileOverrideDict", od);
    }
    pm->user_client = "RootDomainUserClient";
    root_->children.push_back(std::move(pm));
    // AppleKeyStore (data protection). MobileKeyBag's MKBGetDeviceLockState is selector 17; with no
    // service it returns an error and ManagedConfiguration treats the device as passcode-protected
    // (SpringBoard shows "Enter Passcode"). KeyStoreClient reports "no passcode" (see below).
    if (profile::os().keystore) {
        auto ks = std::make_unique<Entry>();
        ks->parent = pe;
        ks->name = "AppleKeyStore";
        ks->classes = chain({"AppleKeyStore"});
        ks->id = next_id_++;
        ks->props.kind = Value::Dict;
        ks->set("IOClass", Value::s("AppleKeyStore"));
        ks->user_client = "AppleKeyStoreUserClient";
        pe->children.push_back(std::move(ks));
        // keybagd keeps the key of a passcode keybag in an effaceable locker; without the service it cannot set a
        // passcode. Touch ID devices only for now (Touch ID unlock needs a passcode); others keep "no passcode".
        if (profile::dev().touch_id) {
            auto es = std::make_unique<Entry>();
            es->parent = pe;
            es->name = "AppleEffaceableStorage";
            es->classes = chain({"AppleEffaceableNAND", "AppleEffaceableStorage"});
            es->id = next_id_++;
            es->props.kind = Value::Dict;
            es->set("IOClass", Value::s("AppleEffaceableNAND"));
            es->user_client = "AppleEffaceableStorageUserClient";
            pe->children.push_back(std::move(es));
        }
    }
    // Battery: a full battery on external power (the PMU's IOPMPowerSource). SpringBoard's status
    // bar and the power code match IOPMPowerSource (built-in) and read these properties.
    auto ps = std::make_unique<Entry>();
    ps->parent = pe;
    ps->name = profile::dev().pmu_power_source;
    ps->classes = chain({profile::dev().pmu_power_source, "AppleARMPMUPowerSource", "IOPMPowerSource"});
    ps->id = next_id_++;
    ps->props.kind = Value::Dict;
    ps->set("IOClass", Value::s(profile::dev().pmu_power_source));
    ps->set("built-in", Value::boolean(true));
    ps->set("BatteryInstalled", Value::boolean(true));
    ps->set("ExternalConnected", Value::boolean(true));
    ps->set("ExternalChargeCapable", Value::boolean(true));
    ps->set("IsCharging", Value::boolean(false));
    ps->set("FullyCharged", Value::boolean(true));
    ps->set("AtCriticalLevel", Value::boolean(false));   // never: host battery must not shut the guest down
    ps->set("CurrentCapacity", Value::n(100));
    ps->set("MaxCapacity", Value::n(100));
    battery_ = ps.get();
    ps->set("DesignCapacity", Value::n(profile::dev().battery_design_mah));
    ps->set("Voltage", Value::n(4200));
    ps->set("Amperage", Value::n(0));
    ps->set("InstantAmperage", Value::n(0));
    ps->set("Temperature", Value::n(2500));
    ps->set("CycleCount", Value::n(1));
    ps->set("TimeRemaining", Value::n(0));
    ps->set("AvgTimeToEmpty", Value::n(0xffff));
    ps->set("AvgTimeToFull", Value::n(0xffff));
    pe->children.push_back(std::move(ps));
    apply_battery(false);   // host state, if the app already sent one (else full on external power)
    // iPhone OS 1.x lockdownd sets the serial number on IOIpodUSBDevice and opens AppleUSBDeviceMux (usbmux) at
    // start; with either missing it logs and exits 1, and SpringBoard waits on its localcomm socket forever.
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') {
        for (const char* cls : {"IOIpodUSBDevice", "AppleUSBDeviceMux"}) {
            auto u = std::make_unique<Entry>();
            u->parent = pe;
            u->name = cls;
            u->classes = chain({cls});
            u->id = next_id_++;
            u->props.kind = Value::Dict;
            u->set("IOClass", Value::s(cls));
            pe->children.push_back(std::move(u));
        }
    }
    // Module services (hid/: CMHIDTouchscreen, CMHIDButtons).
    for (auto& x : extra_services()) {
        auto e = std::make_unique<Entry>();
        // "Parent/Name": a child of an earlier module service (net/: AppleBCMWLANCore/en0).
        Entry* parent = pe;
        std::string nm = x.name;
        if (size_t sl = nm.find('/'); sl != std::string::npos) {
            for (auto& c : pe->children)
                if (c->name == nm.substr(0, sl)) parent = c.get();
            nm = nm.substr(sl + 1);
        }
        e->parent = parent;
        e->name = nm;
        e->classes = x.classes;
        e->classes.insert(e->classes.end(), kService.begin(), kService.end());
        e->hidden_from = x.hidden_from;
        e->id = next_id_++;
        e->props.kind = Value::Dict;
        if (ValueRef v = parse_xml(x.xml); v && v->kind == Value::Dict) e->props = *v;
        e->set("IOClass", Value::s(x.classes.empty() ? x.name : x.classes[0]));
        fprintf(stderr, "[iokit] service %s (%s), %zu properties\n", x.name.c_str(), e->classes[0].c_str(), e->props.dict.size());
        parent->children.push_back(std::move(e));
    }
}

void Registry::walk(Entry* e, std::vector<Entry*>& out) {
    out.push_back(e);
    for (auto& c : e->children) walk(c.get(), out);
}

Entry* Registry::lookup_path(const std::string& path) {
    size_t colon = path.find(':');
    std::string plane = colon == std::string::npos ? "IOService" : path.substr(0, colon);
    std::string rest = colon == std::string::npos ? path : path.substr(colon + 1);
    bool dt = plane == "IODeviceTree";
    Entry* cur = dt ? dt_root_ : root_.get();
    if (!cur) return nullptr;
    if (plane == "IOPower") {
        // No separate power plane: IOPowerConnection nodes are skipped, the last name is searched.
        std::string last = rest.substr(rest.find_last_of('/') + 1);
        if (last.empty() || last == "IOPowerConnection") return root_.get();
        std::vector<Entry*> all;
        walk(cur, all);
        for (Entry* e : all)
            if (e->name == last || e->conforms(last)) return e;
        return nullptr;
    }
    std::stringstream ss(rest);
    std::string comp;
    while (std::getline(ss, comp, '/')) {
        if (comp.empty()) continue;
        std::string nm = comp.substr(0, comp.find('@'));
        Entry* next = nullptr;
        for (auto& c : cur->children) {
            const std::string& cn = dt ? c->dt_name : c->name;
            if (cn == nm || c->conforms(nm)) { next = c.get(); break; }
        }
        if (!next) {
            // IOService paths name classes along the way; search the subtree by name/class.
            std::vector<Entry*> all;
            walk(cur, all);
            for (Entry* e : all)
                if (e != cur && (e->name == nm || e->conforms(nm))) { next = e; break; }
        }
        if (!next) return nullptr;
        cur = next;
    }
    return cur;
}

std::string Registry::path_of(Entry* e, const std::string& plane) {
    bool dt = plane == "IODeviceTree";
    std::vector<std::string> parts;
    for (Entry* x = e; x && x != (dt ? dt_root_ : root_.get()); x = x->parent) parts.push_back(dt ? x->dt_name : x->name);
    std::string p = plane + ":";
    if (parts.empty()) return p + "/";
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) p += "/" + *it;
    return p;
}

std::vector<Entry*> Registry::match(const Value& m) {
    std::vector<Entry*> all, out;
    walk(root_.get(), all);
    const Value* cls = m.get("IOProviderClass");
    const Value* name = m.get("IONameMatch");
    const Value* prop = m.get("IOPropertyMatch");
    const Value* path = m.get("IOPathMatch");
    // IOService::matchInternal propMatch: kIOBSDNameKey/MajorKey/MinorKey/UnitKey compare the entry's own
    // property (IOBSDNameMatching gives {"BSD Name": "en0"}; ignoring it matched every service).
    static const char* const kBsdKeys[] = {"BSD Name", "BSD Major", "BSD Minor", "BSD Unit"};
    const std::string& exe = k_.task().exe;
    const std::string exe_name = exe.substr(exe.rfind('/') + 1);
    for (Entry* e : all) {
        if (cls ? !e->conforms(cls->str) : !e->conforms("IOService")) continue;
        if (std::find(e->hidden_from.begin(), e->hidden_from.end(), exe_name) != e->hidden_from.end()) continue;
        if (name) {
            std::vector<std::string> want;
            if (name->kind == Value::String) want.push_back(name->str);
            for (auto& x : name->array) want.push_back(x->str);
            std::vector<std::string> have = {e->name};
            if (const Value* c = e->props.get("compatible")) {
                std::string s = c->str;
                for (size_t i = 0; i < s.size();) { size_t z = s.find('\0', i); if (z == std::string::npos) z = s.size(); if (z > i) have.push_back(s.substr(i, z - i)); i = z + 1; }
            }
            bool ok = false;
            for (auto& w : want) for (auto& h : have) ok |= w == h;
            if (!ok) continue;
        }
        if (prop) {
            bool ok = true;
            for (auto& [k, v] : prop->dict) { const Value* x = e->props.get(k); ok &= x && equal(*x, *v); }
            if (!ok) continue;
        }
        if (path && lookup_path(path->str) != e) continue;
        bool bsd_ok = true;
        for (const char* k : kBsdKeys)
            if (const Value* want = m.get(k)) { const Value* x = e->props.get(k); bsd_ok &= x && equal(*x, *want); }
        if (!bsd_ok) continue;
        out.push_back(e);
    }
    return out;
}

PortRef Registry::port_of(Entry* e) {
    if (!e) return nullptr;
    if (!e->port) e->port = k_.ipc.new_port("io_entry", std::make_shared<EntryObj>(this, e));
    return e->port;
}

// ---- MIG server (iokit subsystem 2800) ----

// Point a user-client host's memory functions at `t`'s address space.
static void bindTaskMemory(UserClientHost& h, Task& t) {
    mem::GuestMem* gm = t.mem;
    Task* st = &t;
    h.is64 = gm->is64;
    h.read = [gm](uint32_t a, void* d, size_t n) { return gm->read(a, d, n); };
    h.write = [gm](uint32_t a, const void* s, size_t n) { return gm->write(a, s, n); };
    h.map_anywhere = [gm, st](uint32_t size) {
        std::lock_guard<std::recursive_mutex> g(gm->mu);
        uint32_t len = (size + mem::kPageMask) & ~mem::kPageMask;
        uint32_t a = gm->find_free(len, st->mmap_hint);
        if (a) gm->map(a, len, 3);
        return a;
    };
    h.map_shared = [gm](void* p, uint32_t size) { return gm->map_shared(p, size, 3); };
    h.unmap_shared = [gm](uint32_t a, uint32_t size) { gm->unmap_shared(a, size); };
#ifdef IOS_USER_SOFT_MMU
    h.map_object = [gm](const std::shared_ptr<mem::MemObject>& o, uint32_t size) { return gm->map_shared(o, 0, size, 3); };
#endif
}

void Registry::handle(Task& sender, std::unique_ptr<Message> mp, Entry* target, Iter* it, Conn* conn) {
    Message& m = *mp;
    Req q(m);
    std::unique_ptr<Message> rep;
    auto simple = [&](int32_t kr) { rep = Reply::error(m, kr); };
    auto send = [](const PortRef& p) { if (!p) return Right{}; p->srights++; return Right{p, PORT_SEND}; };
    auto new_iter = [&](std::vector<Entry*> items) {
        auto i = std::make_shared<Iter>();
        i->r = this;
        i->items = std::move(items);
        return k_.ipc.new_port("io_iterator", i);
    };
    auto ool_value = [&](const Value& v) {
        std::string x = serialize_xml(v);
        std::vector<uint8_t> b(x.begin(), x.end());
        b.push_back(0);
        uint32_t n = (uint32_t)b.size();
        Reply r(m); r.ool(std::move(b)); r.ndr(); r.u32(n);
        rep = r.build();
    };
    auto plane_children = [&](Entry* e, const std::string& plane) {
        std::vector<Entry*> v;
        for (auto& c : e->children)
            if (plane != "IODeviceTree" || !c->dt_name.empty()) v.push_back(c.get());
        return v;
    };
    // Debug: IOSUSER_IOKIT_PID=<pid> traces every IOKit MIG call of that task (as --trace does for all).
    static const int trace_pid = [] { const char* e = getenv("IOSUSER_IOKIT_PID"); return e ? atoi(e) : -1; }();
    if (k_.trace || k_.task().pid == trace_pid)
        fprintf(stderr, "[iokit] %d id %d %s on %s\n", k_.task().pid, m.id, k_.mig_name(m.id), target ? target->name.c_str() : it ? "iterator" : conn ? "connect" : "main");
    perf::set_call_key(perf::kKeyMig | ((uint32_t)m.id & 0xffffffu));   // the mach_msg in progress is this routine
    // xnu-1878 (iOS 5) has no io_connect_method_var_output: its 2872/2873 are io_service_get_matching_service(_ool),
    // one below the numbers here (9A334 kernelcache iokit subsystem 2800..2873). Replies keep m.id.
    int mid = m.id;
    if (profile::os().iokit_no_var_output && (mid == 2872 || mid == 2873)) mid++;

    switch (mid) {
    case 2800: {  // io_object_get_class -> className
        std::string c = target ? target->classes[0] : it ? "OSIterator" : conn ? (conn->service->user_client.empty() ? "IOUserClient" : conn->service->user_client) : "IOMasterPort";
        Reply r(m); r.ndr(); r.u32(0); r.cstr(c);
        rep = r.build();
        break;
    }
    case 2801: {  // io_object_conforms_to(className) -> conforms
        std::string c = q.cstr(0);
        bool ok = target ? target->conforms(c) : it ? (c == "OSIterator" || c == "OSObject") : conn ? (c == "IOUserClient" || c == "OSObject") : false;
        Reply r(m); r.ndr(); r.u32(0); r.u32(ok);
        rep = r.build();
        break;
    }
    case 2802: {  // io_iterator_next -> object
        if (!it) { simple(kIOReturnBadArgument); break; }
        Entry* e = it->idx < it->items.size() ? it->items[it->idx++] : nullptr;
        Reply r(m); r.port(send(port_of(e)));
        rep = r.build();
        break;
    }
    case 2803: if (it) it->idx = 0; simple(0); break;  // io_iterator_reset
    case 2834: { Reply r(m); r.ndr(); r.u32(0); r.u32(1); rep = r.build(); break; }  // io_iterator_is_valid
    case 2877: { Reply r(m); r.ndr(); r.u32(0); r.u64(0x20190000ull); rep = r.build(); break; }  // io_server_version
    case 2804:    // io_service_get_matching_services(matching) -> existing
    case 2857: {  // ..._ool(matching OOL) -> result, existing
        std::string text;
        if (m.id == 2804) text = q.cstr(0);
        else if (Desc* d = q.desc(0)) text.assign(d->ool.begin(), d->ool.end());
        ValueRef md = parse_xml(text.c_str());
        std::vector<Entry*> found = md ? match(*md) : std::vector<Entry*>{};
        fprintf(stderr, "[iokit] get_matching_services %s -> %zu\n", text.c_str(), found.size());
        Reply r(m); r.port(send(new_iter(std::move(found))));
        if (m.id == 2857) { r.ndr(); r.u32(0); }
        rep = r.build();
        break;
    }
    case 2873:    // io_service_get_matching_service(matching) -> service (first match, or the null port)
    case 2874: {  // ..._ool(matching OOL) -> service, result (iOS 6 IOServiceGetMatchingService)
        std::string text;
        if (mid == 2873) text = q.cstr(0);
        else if (Desc* d = q.desc(0)) text.assign(d->ool.begin(), d->ool.end());
        ValueRef md = parse_xml(text.c_str());
        std::vector<Entry*> found = md ? match(*md) : std::vector<Entry*>{};
        if (k_.trace || found.empty()) fprintf(stderr, "[iokit] get_matching_service %s -> %zu\n", text.c_str(), found.size());
        Reply r(m);
        if (found.empty()) r.port(Right{}); else r.port(send(port_of(found[0])));
        if (mid == 2874) { r.ndr(); r.u32(0); }
        rep = r.build();
        break;
    }
    case 2880:    // io_service_get_matching_service_bin(matching inband) -> service
    case 2881: {  // io_service_get_matching_services_bin(matching inband) -> iterator
        uint32_t off = q.args_off();
        uint32_t cnt = m.u32(off);
        const uint8_t* ptr = (off + 4 + cnt <= m.data.size()) ? (m.data.data() + off + 4) : nullptr;
        ValueRef md = parse_os_bin(ptr, cnt);
        std::vector<Entry*> found = md ? match(*md) : std::vector<Entry*>{};
        if (k_.trace || found.empty()) fprintf(stderr, "[iokit] get_matching_service%s_bin(%s) -> %zu\n",
                                               m.id == 2881 ? "s" : "", md ? serialize_xml(*md).c_str() : "?", found.size());
        Reply r(m);
        if (m.id == 2881) r.port(send(new_iter(std::move(found))));
        else if (found.empty()) r.port(Right{});
        else r.port(send(port_of(found[0])));
        rep = r.build();
        break;
    }
    case 2882: {  // io_service_match_property_table_bin(matching inband) -> matches
        uint32_t off = q.args_off();
        uint32_t cnt = m.u32(off);
        const uint8_t* ptr = (off + 4 + cnt <= m.data.size()) ? (m.data.data() + off + 4) : nullptr;
        ValueRef md = parse_os_bin(ptr, cnt);
        bool hit = false;
        if (target && md) {
            auto found = match(*md);
            hit = std::find(found.begin(), found.end(), target) != found.end();
        }
        Reply r(m); r.ndr(); r.u32(0); r.u32(hit ? 1 : 0);
        rep = r.build();
        break;
    }
    case 2887: {  // io_device_tree_entry_exists_with_name(name) -> exists
        std::string nm = q.cstr(0);
        std::vector<Entry*> all;
        if (dt_root_) walk(dt_root_, all);
        bool exists = std::any_of(all.begin(), all.end(), [&](Entry* e) { return e->dt_name == nm || e->name == nm; });
        Reply r(m); r.ndr(); r.u32(0); r.u32(exists ? 1 : 0);
        rep = r.build();
        break;
    }
    case 2805: {  // io_registry_entry_get_property(name) -> OOL
        std::string name = q.cstr(0);
        const Value* v = target ? target->props.get(name) : nullptr;
        if (k_.trace || !v) fprintf(stderr, "[iokit] get_property(%s, \"%s\") -> %s\n", target ? target->name.c_str() : "?", name.c_str(), v ? "ok" : "not found");
        if (!v) { simple(kIOReturnNotFound); break; }
        ool_value(*v);
        break;
    }
    case 2855:    // io_registry_entry_get_property_recursively(plane, name, options) -> OOL
    case 2879: {  // io_registry_entry_get_property_bin(plane, name, options) -> OOL
        int nx = 0;
        std::string plane = q.cstr(0, &nx);
        int nx2 = 0;
        std::string name = q.cstr(nx, &nx2);
        uint32_t options = q.arg(nx2);
        const Value* v = nullptr;
        if (target) {
            std::vector<Entry*> order;
            if (options & 2) for (Entry* e = target; e; e = e->parent) order.push_back(e);  // kIORegistryIterateParents
            else walk(target, order);
            for (Entry* e : order)
                if ((v = e->props.get(name))) break;
        }
        if (k_.trace || !v) fprintf(stderr, "[iokit] get_property_recursively(%s, \"%s\") -> %s\n", target ? target->name.c_str() : "?", name.c_str(), v ? "ok" : "not found");
        if (!v) { simple(kIOReturnNotFound); break; }
        ool_value(*v);
        break;
    }
    case 2809: {  // io_registry_entry_from_path(path) -> entry
        std::string path = q.cstr(0);
        Entry* e = lookup_path(path);
        fprintf(stderr, "[iokit] from_path(\"%s\") -> %s\n", path.c_str(), e ? e->name.c_str() : "not found");
        Reply r(m); r.port(send(port_of(e)));
        rep = r.build();
        break;
    }
    case 2810:    // io_registry_entry_get_name -> name
    case 2843: {  // io_registry_entry_get_name_in_plane(plane) -> name
        std::string plane = m.id == 2843 ? q.cstr(0) : "IOService";
        if (!target) { simple(kIOReturnBadArgument); break; }
        Reply r(m); r.ndr(); r.u32(0); r.cstr(plane == "IODeviceTree" && !target->dt_name.empty() ? target->dt_name : target->name);
        rep = r.build();
        break;
    }
    case 2854: {  // io_registry_entry_get_location_in_plane(plane) -> location
        if (!target || target->location.empty()) { simple(kIOReturnNotFound); break; }
        Reply r(m); r.ndr(); r.u32(0); r.cstr(target->location);
        rep = r.build();
        break;
    }
    case 2811:    // io_registry_entry_get_properties -> OOL
    case 2878:    // io_registry_entry_get_properties_bin -> OOL
        if (!target) { simple(kIOReturnBadArgument); break; }
        ool_value(target->props);
        break;
    case 2888:   // io_registry_entry_get_properties_bin_buf(buf, inout bufsize) -> OOL properties
    case 2889: { // io_registry_entry_get_property_bin_buf(plane, name, options, buf, inout bufsize) -> OOL properties
        if (!target) { simple(kIOReturnBadArgument); break; }
        const Value* v = nullptr;
        int nx = 0;
        if (m.id == 2888) {
            v = &target->props;
        } else {
            std::string plane = q.cstr(0, &nx);
            int nx2 = 0;
            std::string name = q.cstr(nx, &nx2);
            uint32_t options = q.arg(nx2);
            nx = nx2 + 1;
            if (options & 1) {   // kIORegistryIterateRecursively
                std::vector<Entry*> order;
                if (options & 2) for (Entry* e = target; e; e = e->parent) order.push_back(e);
                else walk(target, order);
                for (Entry* e : order) if ((v = e->props.get(name))) break;
            } else {
                v = target->props.get(name);
            }
            if (k_.trace) fprintf(stderr, "[iokit] get_property_bin_buf(%s, \"%s\", opt=0x%x) -> %s\n",
                                  target->name.c_str(), name.c_str(), options, v ? "ok" : "not found");
        }
        if (!v) { simple(kIOReturnNotFound); break; }
        uint64_t buf = (uint64_t)q.arg(nx) | ((uint64_t)q.arg(nx + 1) << 32);
        uint64_t bufsize = (uint64_t)q.arg(nx + 2) | ((uint64_t)q.arg(nx + 3) << 32);
        std::string x = serialize_xml(*v);
        std::vector<uint8_t> b(x.begin(), x.end());
        b.push_back(0);
        uint32_t n = (uint32_t)b.size();
        if (buf && n <= bufsize && k_.mem().write((uint32_t)abi64::win(buf), b.data(), n)) {
            Reply r(m); r.ool(std::vector<uint8_t>{}); r.ndr(); r.u64(n); r.u32(0);
            rep = r.build();
        } else {
            Reply r(m); r.ool(std::move(b)); r.ndr(); r.u64(0); r.u32(n);
            rep = r.build();
        }
        break;
    }
    case 2813:    // io_registry_entry_get_child_iterator(plane)
    case 2814: {  // io_registry_entry_get_parent_iterator(plane)
        if (!target) { simple(kIOReturnBadArgument); break; }
        std::string plane = q.cstr(0);
        std::vector<Entry*> v;
        if (m.id == 2813) v = plane_children(target, plane);
        else if (target->parent) v.push_back(target->parent);
        Reply r(m); r.port(send(new_iter(std::move(v))));
        rep = r.build();
        break;
    }
    case 2812:    // io_registry_create_iterator(plane, options) on the main port
    case 2833:    // io_registry_entry_create_iterator (xnu-2050+ / iOS 13)
    case 2835: {  // io_registry_entry_create_iterator(plane, options); on the main port, io_make_matching (below)
        if (!target && !it && !conn) {
        // io_make_matching(of_type, options, input inband) -> result, matching (io_string_t): xnu-1504/1878 MIG 2835
        // (a skip from xnu-2050 on).
        // xnu IOUserClient.cpp is_io_make_matching: kIOBSDNameMatching (101) = IOService::bsdNameMatching(input),
        // {"BSD Name": input}, serialized. iOS 5.1 IOBSDNameMatching goes through it (9B206 wifid adds en0 by BSD name;
        // without it "No Matching Service Found" and Settings shows No Wi-Fi). kIOOFPathMatching (102) not done.
        uint32_t off = q.args_off(), type = m.u32(off), n = std::min<uint32_t>(m.u32(off + 8), 4096);
        std::string in;
        if (off + 12 + n <= m.data.size()) in.assign((const char*)m.data.data() + off + 12, n);
        in = in.c_str();   // up to the NUL
        if (type != 101) {
            fprintf(stderr, "[iokit] io_make_matching(type %u, \"%s\") -> unsupported\n", type, in.c_str());
            Reply r(m); r.ndr(); r.u32(0xe00002c7); r.cstr(""); rep = r.build(); break;
        }
        std::string esc;
        for (char c : in) esc += c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : std::string(1, c);
        std::string x = "<dict><key>BSD Name</key><string>" + esc + "</string></dict>";
        fprintf(stderr, "[iokit] io_make_matching(BSD name \"%s\") -> %s\n", in.c_str(), x.c_str());
        Reply r(m); r.ndr(); r.u32(0); r.cstr(x);
        rep = r.build();
        break;
        }
        int nx = 0;
        std::string plane = q.cstr(0, &nx);
        uint32_t options = q.arg(nx);
        Entry* from = target ? target : root_.get();
        std::vector<Entry*> v;
        if (options & 1) {  // kIORegistryIterateRecursively: the whole subtree, depth first
            std::vector<Entry*> all;
            walk(from, all);
            for (Entry* e : all)
                if (e != from && (plane != "IODeviceTree" || !e->dt_name.empty())) v.push_back(e);
        } else {
            v = plane_children(from, plane);
        }
        Reply r(m); r.port(send(new_iter(std::move(v))));
        rep = r.build();
        break;
    }
    case 2826: {  // io_registry_entry_get_path(plane) -> path
        if (!target) { simple(kIOReturnBadArgument); break; }
        Reply r(m); r.ndr(); r.u32(0); r.cstr(path_of(target, q.cstr(0)));
        rep = r.build();
        break;
    }
    case 2827: { Reply r(m); r.port(send(port_of(root_.get()))); rep = r.build(); break; }  // io_registry_get_root_entry
    case 2828: {  // io_registry_entry_set_properties(OOL) -> result
        Desc* d = q.desc(0);
        std::string text = d ? std::string(d->ool.begin(), d->ool.end()) : "";
        fprintf(stderr, "[iokit] set_properties(%s, %s)\n", target ? target->name.c_str() : "?", text.c_str());
        if (ValueRef v = parse_xml(text.c_str()); v && target)
            for (auto& [k, x] : v->dict) {
                target->set(k, x);
                // iPhone OS 1.x/2.x SpringBoard -setBacklightFactor: (1.0 0x3b1ec, IOHIDEventSystemSetProperty): 0 = off.
                if (k == "DisplayBrightnessFactor" && profile::pre3() && target->name == "CMHIDTouchscreen" && x)
                    gfx::display_dark.store(x->kind == Value::Number && x->num == 0, std::memory_order_relaxed);
            }
        Reply r(m); r.ndr(); r.u32(0); r.u32(0);
        rep = r.build();
        break;
    }
    case 2830: { Reply r(m); r.ndr(); r.u32(0); r.u32(1); rep = r.build(); break; }  // io_object_get_retain_count
    case 2831: { Reply r(m); r.ndr(); r.u32(0); r.u32(0); rep = r.build(); break; }  // io_service_get_busy_state
    case 2832: simple(0); break;                                                        // io_service_wait_quiet
    case 2856: {  // io_service_get_state -> state (u64), busy_state, accumulated_busy_time (u64): registered, matched, not busy
        Reply r(m); r.ndr(); r.u32(0); r.u64(0x7); r.u32(0); r.u64(0); rep = r.build(); break;
    }
    case 2871: { Reply r(m); r.ndr(); r.u32(0); r.u64(target ? target->id : 0); rep = r.build(); break; }  // get_registry_entry_id
    case 2862: {  // io_service_open_extended(owningTask, properties; connect_type, ndr) -> result, connection
        if (!target) { simple(kIOReturnBadArgument); break; }
        uint32_t type = q.arg(0);
        auto c = std::make_shared<Conn>();
        c->r = this;
        c->service = target;
        c->type = type;
        UserClientFactory f;
        for (auto& cls : target->classes)
            if (auto fit = factories().find(cls); fit != factories().end()) { f = fit->second; break; }
        c->client = f ? f(target->classes[0], type) : std::make_unique<StubClient>(target->classes[0]);
        bindTaskMemory(c->host, sender);
        c->ownerPid = sender.pid;
        c->ownerMem = sender.mem;
        {
            std::weak_ptr<NotifyPorts> np = c->notify;
            ipc::Ipc* ipcp = &k_.ipc;
            c->host.send_async = [np, ipcp](uint32_t type, int32_t id, const void* body, size_t n) {
                auto sp = np.lock();
                if (!sp) return;
                PortRef p;
                {
                    std::lock_guard<std::mutex> g(sp->mu);
                    auto it = sp->ports.find(type);
                    if (it != sp->ports.end()) p = it->second;
                }
                if (!p) return;
                auto& s = async_sender();
                s.ipc = ipcp;
                s.push(std::move(p), id, body, n);
            };
        }
        {
            ipc::Ipc* ipcp = &k_.ipc;
            Entry* se = target;
            c->host.set_property = [se, ipcp](const std::string& key, const std::string& xml) {
                ValueRef v = parse_xml(xml);
                if (!v) return;
                std::lock_guard<std::mutex> g(ipcp->mu);  // registry handlers run under Ipc::mu
                se->set(key, v);
            };
            c->host.set_property_held = [se](const std::string& key, const std::string& xml) {
                if (ValueRef v = parse_xml(xml)) se->set(key, v);
            };
            c->host.get_property_held = [se](const std::string& key) -> const Value* {
                for (Entry* e = se; e; e = e->parent)
                    if (const Value* v = e->props.get(key)) return v;
                return nullptr;
            };
            Registry* reg = this;
            c->host.send_interest = [reg, se, ipcp](uint32_t type, const void* arg, size_t n) {
                std::lock_guard<std::mutex> g(ipcp->mu);
                reg->message_interest_held(se, type, arg, n);
            };
            c->host.send_interest_held = [reg, se](uint32_t type, const void* arg, size_t n) { reg->message_interest_held(se, type, arg, n); };
            Task* stask = &sender;
            static std::unordered_map<ipc::Port*, uint32_t> s_tag_ports;
            struct TagPortObj : ipc::KObject {
                ipc::Port* raw = nullptr;
                std::shared_ptr<void> hold;
                ~TagPortObj() override { if (raw) s_tag_ports.erase(raw); }
                const char* kind() const override { return "iosurface_port"; }
                void handle(Kernel&, Task&, std::unique_ptr<ipc::Message>) override {}
            };
            c->host.make_tag_port_held = [ipcp, stask](uint32_t tag, std::shared_ptr<void> hold) -> uint32_t {
                auto obj = std::make_shared<TagPortObj>();
                obj->hold = std::move(hold);
                PortRef p = ipcp->new_port("iosurface_port", obj);
                obj->raw = p.get();
                s_tag_ports[p.get()] = tag;
                p->srights++;
                return ipcp->insert(*stask, Right{std::move(p), PORT_SEND});
            };
            c->host.lookup_tag_port_held = [stask](uint32_t port_name) -> uint32_t {
                ipc::Entry* e = stask->space.find(port_name);
                if (!e || !e->port) return 0;
                auto it = s_tag_ports.find(e->port.get());
                return it != s_tag_ports.end() ? it->second : 0;
            };
        }
        c->client->host = &c->host;
        fprintf(stderr, "[iokit] service_open_extended(%s, type %u) -> %s handler\n", target->name.c_str(), type, f ? "registered" : "stub");
        Reply r(m); r.port(send(k_.ipc.new_port("io_connect", c))); r.ndr(); r.u32(0);
        rep = r.build();
        break;
    }
    case 2816: simple(0); break;  // io_service_close
    case 2817: { Reply r(m); r.port(send(port_of(conn ? conn->service : nullptr))); rep = r.build(); break; }  // io_connect_get_service
    case 2818: case 2867: {  // io_connect_set_notification_port(port desc; NDR, type, reference)
        uint32_t type = q.arg(0), reference = q.arg(1);   // 2867: u64 reference, low word first
        if (conn) {
            PortRef p;
            if (Desc* d = q.desc(0); d && d->right.port) {
                p = d->right.port;
                d->right = Right{};  // keep the carried send right (not released with the message)
            }
            std::lock_guard<std::mutex> g(conn->notify->mu);
            auto& slot = conn->notify->ports[type];
            if (slot) { Right old{slot, PORT_SEND}; k_.ipc.release(old); }  // handlers run with Ipc::mu held
            slot = p;
        }
        if (k_.trace) fprintf(stderr, "[iokit] set_notification_port(%s, type %u)\n", conn ? conn->service->name.c_str() : "?", type);
        if (conn && conn->client) conn->client->setNotificationPort(type, reference);
        simple(0);
        break;
    }
    case 2865: {  // io_connect_method
        // 32-bit iOS 4 layout (checked against the device trace, gfx/CONTRACTS.md "MIG framing"):
        // Request: NDR, selector, scalar_inputCnt, u64 scalar_input[cnt], inband_inputCnt, inband_input[round4],
        //          u32 ool_input, u32 ool_input_size, u32 scalar_outputCnt, u32 inband_outputCnt, u32 ool_output, u32 ool_output_size.
        // Reply:   NDR, RetCode, scalar_outputCnt, u64 scalar_output[cnt], inband_outputCnt, inband_output[round4], u32 ool_output_size.
        if (!conn || !conn->client) { simple(kIOReturnBadArgument); break; }
        uint32_t off = q.args_off();
        auto rd = [&](uint32_t o) { return m.u32(o); };
        uint32_t selector = rd(off), nsin = std::min<uint32_t>(rd(off + 4), 16);
        if (perf::on) perf::set_call_key(perf::kKeyIokit | perf::intern(conn->service->name.c_str()) << 8 | (selector & 0xff));
        off += 8;
        uint64_t sin[16] = {};
        for (uint32_t i = 0; i < nsin; i++) sin[i] = (uint64_t)rd(off + 8 * i) | ((uint64_t)rd(off + 8 * i + 4) << 32);
        off += 8 * nsin;
        uint32_t nbin = std::min<uint32_t>(rd(off), 4096);
        off += 4;
        std::vector<uint8_t> bin(nbin);
        if (off + nbin <= m.data.size()) memcpy(bin.data(), m.data.data() + off, nbin);
        off += (nbin + 3) & ~3u;
        // iOS 6 (xnu-2107): ool_input, ool_input_size, ool_output, ool_output_size are 64-bit (two words each).
        // iOS 4.3 (xnu-1735, Os::iokit_inband_first): still 32-bit, but already the iOS 6 order (inband count
        // before scalar count, and inband output before scalar output in the reply).
        const bool w64 = profile::mig64();
        const bool ib1 = w64 || profile::os().iokit_inband_first;
        const uint32_t step = w64 ? 8 : 4;
        uint32_t ool_in, ool_in_size, nsout, nbout, ool_out, ool_out_size;
        if (ib1) {
            ool_in = rd(off); ool_in_size = rd(off + step);
            nbout = std::min<uint32_t>(rd(off + 2 * step), 4096); nsout = std::min<uint32_t>(rd(off + 2 * step + 4), 16);
            ool_out = rd(off + 2 * step + 8); ool_out_size = rd(off + 2 * step + 8 + step);
        } else {
            ool_in = rd(off); ool_in_size = rd(off + 4);
            nsout = std::min<uint32_t>(rd(off + 8), 16); nbout = std::min<uint32_t>(rd(off + 12), 4096);
            ool_out = rd(off + 16); ool_out_size = rd(off + 20);
        }
        if (ool_in && ool_in_size && !nbin) {  // large struct input comes by address in the caller's memory
            bin.resize(std::min<uint32_t>(ool_in_size, 16u << 20));
            sender.mem->read(ool_in, bin.data(), bin.size());
        }
        uint64_t sout[16] = {};
        // Large struct output goes straight to the caller's buffer (ool_output); else inband.
        bool big = ool_out && ool_out_size && !nbout;
        std::vector<uint8_t> bout(big ? std::min<uint32_t>(ool_out_size, 16u << 20) : 4096);
        size_t bout_size = big ? bout.size() : nbout;
        // The method runs in the caller's context: a task other than the opener (the connection's port was
        // handed on, e.g. IOSurfaceCreateMachPort) gets a host bound to its own address space.
        UserClientHost* caller = &conn->host;
        if (sender.pid != conn->ownerPid || sender.mem != conn->ownerMem) {
            auto& f = conn->foreign[sender.pid];
            if (!f.host || f.mem != sender.mem) {
                if (f.host) conn->client->hostGone(f.host.get());
                f.host = std::make_unique<UserClientHost>(conn->host);
                bindTaskMemory(*f.host, sender);
                f.mem = sender.mem;
            }
            caller = f.host.get();
        }
        conn->client->caller = caller;
        int kr = conn->client->externalMethod(selector, sin, nsin, bin.data(), bin.size(), sout, &nsout, bout.data(), &bout_size);
        conn->client->caller = nullptr;
        if (k_.trace) fprintf(stderr, "[iokit] connect_method(%s, sel %u, %u scalars in, %zu bytes in) -> 0x%x, %u scalars, %zu bytes\n",
                              conn->service->name.c_str(), selector, nsin, bin.size(), (uint32_t)kr, nsout, bout_size);
        if (kr) { simple(kr); break; }
        if (bout_size > bout.size()) bout_size = bout.size();
        Reply r(m); r.ndr(); r.u32(0);
        if (ib1) {   // iOS 6 reply order: inband_output, scalar_output, ool_output_size (u64 on iOS 6)
            if (big) {
                sender.mem->write(ool_out, bout.data(), bout_size);
                r.u32(0);
            } else {
                r.u32((uint32_t)bout_size); r.bytes(bout.data(), bout_size);
            }
            r.u32(nsout);
            for (uint32_t i = 0; i < nsout; i++) r.u64(sout[i]);
            r.u32(big ? (uint32_t)bout_size : 0);
            if (w64) r.u32(0);
        } else {
            r.u32(nsout);
            for (uint32_t i = 0; i < nsout; i++) r.u64(sout[i]);
            if (big) {
                sender.mem->write(ool_out, bout.data(), bout_size);
                r.u32(0); r.u32((uint32_t)bout_size);
            } else {
                r.u32((uint32_t)bout_size); r.bytes(bout.data(), bout_size); r.u32(0);
            }
        }
        rep = r.build();
        break;
    }
    case 2866: case 2872: {  // io_connect_async_method / method_var_output: not unpacked yet
        fprintf(stderr, "[iokit] %s on %s -> kIOReturnUnsupported\n", k_.mig_name(m.id), conn ? conn->service->name.c_str() : "?");
        simple(kIOReturnUnsupported);
        break;
    }
    case 2819:    // io_connect_map_memory (old32): type, task port, inout address, inout size, flags
    case 2863: {  // io_connect_map_memory_into_task: same idea, 64-bit address/size
        if (!conn || !conn->client) { simple(kIOReturnBadArgument); break; }
        uint32_t type = q.arg(0), addr = 0, size = 0;
        int kr = conn->client->mapMemory(type, &addr, &size);
        if (kr) { simple(kr); break; }
        if (m.id == 2819) conn->mapped32[addr] = size;
        Reply r(m); r.ndr(); r.u32(0);
        if (m.id == 2819) { r.u32(addr); r.u32(size); } else { r.u64(abi64::out(*sender.mem, addr)); r.u64(size); }   // va for a 64-bit task
        rep = r.build();
        break;
    }
    case 2853: {  // io_connect_unmap_memory (old32): type, task port, address (iPhone OS 3 IOStreamClose)
        uint32_t addr = q.arg(1);
        if (conn) {
            auto mit = conn->mapped32.find(addr);
            if (mit != conn->mapped32.end()) {
                if (conn->host.unmap_shared) conn->host.unmap_shared(addr, mit->second);
                conn->mapped32.erase(mit);
            }
        }
        simple(0);
        break;
    }
    case 2849: case 2868: {  // io_service_add_notification(type, matching, wake_port, ref) -> notification iterator
        int nx = 0;
        std::string type = q.cstr(0, &nx);
        std::string text = q.cstr(nx);
        ValueRef md = parse_xml(text.c_str());
        std::vector<Entry*> found = md ? match(*md) : std::vector<Entry*>{};
        fprintf(stderr, "[iokit] add_notification(%s, %s) -> %zu now\n", type.c_str(), text.c_str(), found.size());
        if (type != "IOServicePublish" && type != "IOServiceFirstPublish" && type != "IOServiceMatched" && type != "IOServiceFirstMatch") found.clear();
        Reply r(m); r.port(send(new_iter(std::move(found))));
        rep = r.build();
        break;
    }
    case 2883: case 2884: {  // io_service_add_notification_bin(type, matching inband, wake_port, ref) -> notification iterator
        int nx = 0;
        std::string type = q.cstr(0, &nx);
        uint32_t off = q.args_off() + 4 * (uint32_t)nx;
        uint32_t cnt = m.u32(off);
        const uint8_t* ptr = (off + 4 + cnt <= m.data.size()) ? (m.data.data() + off + 4) : nullptr;
        ValueRef md = parse_os_bin(ptr, cnt);
        std::vector<Entry*> found = md ? match(*md) : std::vector<Entry*>{};
        if (k_.trace || found.empty()) fprintf(stderr, "[iokit] add_notification_bin(%s, %s) -> %zu now\n",
                                               type.c_str(), md ? serialize_xml(*md).c_str() : "?", found.size());
        if (type != "IOServicePublish" && type != "IOServiceFirstPublish" && type != "IOServiceMatched" && type != "IOServiceFirstMatch") found.clear();
        Reply r(m); r.port(send(new_iter(std::move(found))));
        rep = r.build();
        break;
    }
    case 2850: case 2869: {  // io_service_add_interest_notification(type, wake_port, reference[]) -> notification object
        // Kept as an IOServiceMessageUserNotification; only the power source sends messages so far
        // (apply_battery). 2850 reference: natural_t[], 2869: io_user_reference_t[] (copied as sent).
        int nx = 0;
        std::string type = q.cstr(0, &nx);
        uint32_t cnt = std::min<uint32_t>(q.arg(nx), 8);
        size_t rb = cnt * (m.id == 2869 ? 8 : 4), ro = q.args_off() + 4 * (nx + 1);
        PortRef obj = new_iter({});
        Desc* wd = q.desc(0);
        if (target && wd && wd->right.port && ro + rb <= m.data.size()) {
            // xnu passes sizeof(io_async_ref_t) / sizeof(io_async_ref64_t), not referenceCnt: the
            // message always carries the whole array (IOKitLib reads the content after 8 refs).
            Interest in{target, type, wd->right.port, obj, std::vector<uint8_t>(m.data.begin() + ro, m.data.begin() + ro + rb)};
            in.ref.resize(m.id == 2869 ? 64 : 32, 0);
            wd->right = Right{};   // our send right now
            interests_.push_back(std::move(in));
        }
        if (k_.trace || target == battery_)
            fprintf(stderr, "[iokit] add_interest_notification(%s, %s) by pid %d, %zu ref bytes\n", target ? target->name.c_str() : "?",
                    type.c_str(), sender.pid, rb);
        Reply r(m); r.port(send(obj));
        rep = r.build();
        break;
    }
    default:
        fprintf(stderr, "[iokit] UNIMPLEMENTED id %d %s on %s -> MIG_BAD_ID\n", m.id, k_.mig_name(m.id),
                target ? target->name.c_str() : it ? "iterator" : conn ? "connect" : "main");
        simple(MIG_BAD_ID);
    }
    (void)sender;
    if (rep && rep->dest) k_.ipc.deliver(std::move(rep));
    k_.ipc.destroy_message(std::move(mp));
}

}  // namespace kern::iokit
