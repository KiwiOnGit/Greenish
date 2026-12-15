// Serialized IOHIDEvent writer (format: CONTRACTS.md section 5).
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "hid.h"
#include "profile/profile.h"

namespace hid {
namespace {

constexpr uint32_t kTypeKeyboard = 3, kTypeTranslation = 4, kTypeGyro = 20, kTypeCompass = 21;
// iPhone OS 1.0 has one event type fewer below them (1A543a IOKit: IOHIDEventCreateDigitizerEvent type 10,
// IOHIDEventCreateAccelerometerEvent type 12); SpringBoard reads fingers as type-10 children.
// Read on every call, never cached: the app boots several profiles in one process.
bool ios1() { return profile::os().version[0] == '1' && profile::os().version[1] == '.'; }
uint32_t typeDigitizer() { return ios1() ? 10 : 11; }
uint32_t typeAccel() { return ios1() ? 12 : 13; }
constexpr uint32_t kOptAbsolute = 0x1, kOptCollection = 0x2, kOptRange = 0x10000, kOptTouch = 0x20000;
constexpr uint32_t kTransducerFinger = 0x22, kTransducerHand = 0x23;
// iOS 13 IOKit _IOHIDEventCreateDigitizerFingerEvent (0x181407e1c) uses IOHIDDigitizerTransducerType enum
// values (Finger=2, Hand=3) instead of HID Usage IDs (0x22/0x23).
constexpr uint32_t kTransducerFinger13 = 2, kTransducerHand13 = 3;
constexpr uint32_t kOrientationQuality = 2;

// iOS 4 (and 3): header 0x18 {u64 ts, u64 senderID, u32 flags, u32 count}; event base 0x14
// {size, type, u64 ts, options}; children follow the parent in order.
// iOS 6 (10B329 _IOHIDEventCreateWithData 0x31d2329c, _IOHIDEventCreateDigitizerEvent 0x31d21a78,
// _IOHIDEventCreateKeyboardEvent 0x31d21650): header 0x10 {u64 ts, u32 options, u32 count}; event base
// 0x20 {size, type, u64 ts, options, u8 depth, 3 reserved, 8 bytes}; an event whose depth is greater than
// the previous one's becomes its child. Digitizer 0x68, keyboard 0x28; all fields move by +0xc.
// iOS 7 (11D257 IOKit __IOHIDEventCreateWithBytes 0x2e16437c, _IOHIDEventCreateDigitizerEvent 0x2e16262c,
// _IOHIDEventCreateKeyboardEvent 0x2e161f60): header 0x1c {u64 ts, u64 senderID, u32 options, u32 attribute
// length, u32 count}, events after the attribute bytes; event base 0x10 {size, type, options, u8 depth, 3
// reserved} (the timestamp is the header's). Digitizer 0x58, keyboard 0x18; fields as iOS 6, from the base.
struct Layout {
    uint32_t header, base, keyboard, digitizer, motion;
    bool v6, v7;
};
constexpr Layout kV4{0x18, 0x14, 0x1c, 0x5c, 0x28, false, false};
constexpr Layout kV6{0x10, 0x20, 0x28, 0x68, 0x34, true, false};
constexpr Layout kV7{0x1c, 0x10, 0x18, 0x58, 0x24, true, true};
// iOS 7.0 (11A470a IOKit _IOHIDEventCreateWithBytes 0x182597aac, arm64): header 0x24 {u64 ts, u64, u64, u32
// options, u32 attribute length, u32 count}; event base as 7.1.
constexpr Layout kV70{0x24, 0x10, 0x18, 0x58, 0x24, true, true};
// iOS 8 (12A365 IOKit _IOHIDEventCreateDigitizerEvent 0x182e03a5c): digitizer 0x5c, one more word at the end;
// twist and auxPressure trade places (+0x28/+0x2c), both 0 here. Header and other events as 7.1.
constexpr Layout kV8{0x1c, 0x10, 0x18, 0x5c, 0x24, true, true};
// iOS 13 (17H35 IOKit _IOHIDEventCreateDigitizerEvent 0x181407b94, _IOHIDEventCreateKeyboardEvent 0x18140744c):
// header 0x1c, base 0x10, keyboard 0x20, digitizer 0x68.
constexpr Layout kV13{0x1c, 0x10, 0x20, 0x68, 0x24, true, true};

// iOS 5 (9A334 IOKit _IOHIDEventCreateWithData 0x34c92504): the iOS 4 header (0x18, count at +0x14, at least
// 0x18 bytes), events at header + running offset with the iOS 6 depth byte but no trailing 8 bytes: base 0x18
// {size, type, u64 ts, options, u8 depth, 3 reserved}; an event shorter than its type's minimum (digitizer 0x60,
// keyboard 0x20, motion 0x2c) is rejected.
constexpr Layout kV5{0x18, 0x18, 0x20, 0x60, 0x2c, true, false};


// v6: the iOS 6 family layout, which iOS 7 changed (profile version 7+).
const Layout& layout(bool v6) {
    const int major = atoi(profile::os().version);   // not static: see ios1()
    const bool ios7 = major >= 7;
    const bool ios70 = strncmp(profile::os().version, "7.0", 3) == 0;
    // iOS 4.3 (8L1 IOKit _IOHIDEventCreateWithData 0x3050fe44) already parses the iOS 5 layout: depth at +0x14.
    if (major == 5 || !strncmp(profile::os().version, "4.3", 3)) return kV5;
    return !v6 ? kV4 : ios70 ? kV70 : major >= 13 ? kV13 : profile::ios8plus() ? kV8 : ios7 ? kV7 : kV6;
}

void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
void put16(uint8_t* p, uint16_t v) { memcpy(p, &v, 2); }
void put64(uint8_t* p, uint64_t v) { memcpy(p, &v, 8); }
int32_t fixed(float v) { return (int32_t)lroundf(v * 65536.0f); }

void header(const Layout& L, std::vector<uint8_t>& out, uint64_t ts, uint32_t count) {
    out.assign(L.header, 0);
    put64(&out[0x00], ts);
    if (L.v7) {
        put32(&out[L.header - 4], count);   // senderID, options, attribute length: 0
    } else if (L.header == 0x10) {   // iOS 6 (iOS 5 has the depth byte but the iOS 4 header)
        put32(&out[0x08], 0);  // options
        put32(&out[0x0c], count);
    } else {
        put64(&out[0x08], 0);  // senderID (IOHIDEventCreateWithData ignores it)
        put32(&out[0x10], 0);  // event flags
        put32(&out[0x14], count);
    }
}

// Returns a pointer such that p[L.base + k] is data field k (k counted from the iOS 4 offset 0x14).
uint8_t* base(const Layout& L, std::vector<uint8_t>& out, uint32_t size, uint32_t type, uint64_t ts,
              uint32_t options, uint8_t depth) {
    size_t off = out.size();
    out.resize(off + size, 0);
    uint8_t* p = &out[off];
    put32(p + 0x00, size);
    put32(p + 0x04, type);
    if (L.v7) {
        put32(p + 0x08, options);
        p[0x0c] = depth;
        return p;
    }
    put64(p + 0x08, ts);
    put32(p + 0x10, options);
    if (L.v6) p[0x14] = depth;
    return p;
}

void digitizer(const Layout& L, std::vector<uint8_t>& out, uint64_t ts, uint8_t depth, uint32_t transducer,
               uint32_t index, uint32_t identity, uint32_t mask, uint32_t childMask, bool touching, float x,
               float y, bool isCollection = false) {
    uint32_t opts = kOptAbsolute | (isCollection ? kOptCollection : 0) | (touching ? kOptRange | kOptTouch : 0);
    uint8_t* p = base(L, out, L.digitizer, typeDigitizer(), ts, opts, depth);
    uint8_t* d = p + L.base;  // field offsets below are relative to the end of the base
    put32(d + 0x00, (uint32_t)fixed(x));
    put32(d + 0x04, (uint32_t)fixed(y));
    put32(d + 0x08, 0);  // z
    put32(d + 0x0c, index);
    put32(d + 0x10, transducer);
    put32(d + 0x14, identity);
    put32(d + 0x18, mask);
    put32(d + 0x1c, childMask);
    put32(d + 0x20, 0);                                     // buttonMask
    put32(d + 0x24, (uint32_t)fixed(touching ? 1.0f : 0));  // pressure
    put32(d + 0x28, 0);                                     // auxPressure
    put32(d + 0x2c, 0);                                     // twist
    put32(d + 0x30, kOrientationQuality);
    put32(d + 0x34, (uint32_t)fixed(1.0f));                  // quality
    put32(d + 0x38, (uint32_t)fixed(1.0f));                  // density
    put32(d + 0x3c, 0);                                      // irregularity
    put32(d + 0x40, (uint32_t)fixed(touching ? 5.0f : 0));   // majorRadius
    put32(d + 0x44, (uint32_t)fixed(touching ? 5.0f : 0));   // minorRadius
}

}  // namespace

// iPhone OS 1.0 (1A543a IOKit _IOHIDEventCreateWithData 0x309ce98c) walks the events with the running byte
// offset multiplied by 20 (`add r5, r3(off<<4), off, lsl #2`): event k is read at 20 * (sum of the sizes before
// it) past the header, not at the sum. SpringBoard takes the fingers from the hand's children
// (IOHIDEventGetChildren), so place each event where that walk looks for it.
static void ios1_spread(const Layout& L, std::vector<uint8_t>& out) {
    std::vector<uint8_t> ev(out.begin() + L.header, out.end());
    out.resize(L.header);
    size_t off = 0;   // unscaled running offset, as IOKit counts it
    for (size_t p = 0; p + 4 <= ev.size();) {
        uint32_t sz;
        memcpy(&sz, &ev[p], 4);
        if (!sz || p + sz > ev.size()) break;
        size_t at = L.header + 20 * off;
        if (out.size() < at + sz) out.resize(at + sz, 0);
        memcpy(&out[at], &ev[p], sz);
        off += sz;
        p += sz;
    }
}

std::vector<uint8_t> encodeDigitizer(uint64_t ts, uint32_t parentMask, bool parentTouch,
                                     const std::vector<Finger>& fingers, bool v6, bool moved, float dx, float dy) {
    const Layout& L = layout(v6);
    std::vector<uint8_t> out;
    // 2.0 SpringBoard drops drags without it too; 5A347 IOKit has the same translation type (4) and a plain walk.
    // 3.0 (7A341) still needs it: without it slide to unlock never moves (3.1.3 does not).
    const bool translation = moved && (profile::pre3() || !strncmp(profile::os().version, "3.0", 3)) && !v6;
    header(L, out, ts, 1 + (uint32_t)fingers.size() + (translation ? 1 : 0));
    uint32_t childMask = 0;
    for (auto& f : fingers) childMask |= f.eventMask;
    float px = fingers.empty() ? 0 : fingers[0].x, py = fingers.empty() ? 0 : fingers[0].y;
    const bool v13 = atoi(profile::os().version) >= 13;
    digitizer(L, out, ts, 0, v13 ? kTransducerHand13 : kTransducerHand, 0, 0, parentMask, childMask, parentTouch, px, py, v13);
    for (auto& f : fingers)
        digitizer(L, out, ts, 1, v13 ? kTransducerFinger13 : kTransducerFinger, f.index, f.identity, f.eventMask, 0, f.touching, f.x, f.y);
    if (translation) {
        // 1A543a IOKit __IOHIDEventCreateAxisEvent (0x309cefa0): size 0x20, x/y/z IOFixed at data +0/+4/+8.
        // SpringBoard truncates them to integers and needs one nonzero, so a move is at least one point.
        auto pt = [](float v) { return v > 0 ? std::max(1.0f, v) : v < 0 ? std::min(-1.0f, v) : 0.0f; };
        if (dx == 0 && dy == 0) dy = 1;
        uint8_t* p = base(L, out, 0x20, kTypeTranslation, ts, 0, 1);
        put32(p + L.base + 0x0, (uint32_t)fixed(pt(dx)));
        put32(p + L.base + 0x4, (uint32_t)fixed(pt(dy)));
    }
    if (ios1() && !v6) ios1_spread(L, out);
    return out;
}

std::vector<uint8_t> encodeKeyboard(uint64_t ts, uint16_t usagePage, uint16_t usage, bool down, bool v6) {
    const Layout& L = layout(v6);
    std::vector<uint8_t> out;
    header(L, out, ts, 1);
    // iOS 6: no options, like the kernel button drivers. Option bit 0 on a keyboard event makes
    // backboardd (10B329 0xbea8: IOHIDEventGetIntegerValueWithOptions(e, usage, 1)) post the power
    // button as GSEvent 0x3fe/0x3ff instead of 0x3f2/0x3f3, and SpringBoard then locks from source 1,
    // which skips the lock sound.
    // iOS 4.x too (4.2.1 and 4.3.5): with option bit 0 the power button locked the device without the lock
    // sound (no audio I/O at all on the press; unlock and Settings previews played). iOS 1-3 keep the bit
    // (3.1.3 plays its lock sound with it).
    const bool no_opts = v6 || profile::os().version[0] == '4';
    uint8_t* p = base(L, out, L.keyboard, kTypeKeyboard, ts, no_opts ? 0 : kOptAbsolute, 0);
    put16(p + L.base + 0x0, usagePage);
    put16(p + L.base + 0x2, usage);
    put32(p + L.base + 0x4, down ? 1 : 0);
    return out;
}

std::vector<uint8_t> encodeMotion(uint64_t ts, Sensor s, float x, float y, float z, bool v6) {
    const Layout& L = layout(v6);
    std::vector<uint8_t> out;
    header(L, out, ts, 1);
    uint8_t* p = base(L, out, L.motion, s == Sensor::Gyro ? kTypeGyro : s == Sensor::Compass ? kTypeCompass : typeAccel(), ts, 0, 0);
    uint8_t* d = p + L.base;
    put32(d + 0x0, (uint32_t)fixed(x));
    put32(d + 0x4, (uint32_t)fixed(y));
    put32(d + 0x8, (uint32_t)fixed(z));
    put32(d + 0xc, 0);   // motion type
    put32(d + 0x10, 0);  // subtype
    return out;
}

// iPhone OS 2.x too: its software-rendered SpringBoard drains slowly on an iPhone host, and a 120 Hz finger
// fills 4 KB (~14 touch entries) in a tenth of a second; dropped entries lose lifts and taps.
uint32_t queueDataSize() {
    return profile::pre3() ? 0x10000 : kQueueDataSize;   // not static: see ios1()
}

void buttonUsage(Button b, uint16_t* page, uint16_t* usage) {
    *page = 0x0C;  // consumer
    switch (b) {
        case Button::Home: *usage = 0x40; break;        // Menu
        case Button::Power: *usage = 0x30; break;       // Power (lock)
        case Button::VolumeUp: *usage = 0xE9; break;
        case Button::VolumeDown: *usage = 0xEA; break;
        case Button::Ringer: *page = 0x0B; *usage = 0x2E; break;   // telephony page; backboardd (iOS 6) 0xe1bc
    }
}

}  // namespace hid
