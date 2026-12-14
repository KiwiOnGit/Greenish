// purplishcam: the camera capture source for iOS 6 guests (armv7).
//
// Celestial finds the camera by IOService name and loads a capture plugin for it: AppleH1CamIn means
// /System/Library/MediaCapture/H1ISP.mediacapture, symbol H1ISPCaptureDeviceCreate. It tries H1 first, and that
// path is not in the iOS 6.1.3 shared cache, so a file there loads (Apple's H3 one drives the ISP's firmware).
// kern/seed.cpp writes this plugin there; media/camera.cpp serves the AppleH1CamIn user client, which writes the
// host camera's picture into the planes of the pixel buffers made here.
//
// ABI (from H3ISP.mediacapture 10B329): H1ISPCaptureDeviceCreate(allocator, flags, &device) makes a CMDerivedObject
// of class FigCaptureDeviceGetClassID(); vtable {0, &base class, &device class {1}}; base class {1, storage size,
// equal, invalidate, finalize, copyDebugDescription, copyProperty, setProperty}. The device has the properties
// Clock and StreamArray. Each stream (FigCaptureStreamGetClassID(), stream class {1, start, stop}) delivers
// CMSampleBuffers into the CMBufferQueue its BufferQueue / StillImageBufferQueue properties return.
//
// Everything outside the stub libSystem (dlopen, dlsym, malloc, free, memset) is looked up with dlsym.
typedef unsigned int u32;
typedef int i32;
typedef long long i64;
typedef const void* CFTypeRef;
typedef i32 OSStatus;
typedef unsigned long size_t;

void* dlopen(const char*, int);
void* dlsym(void*, const char*);
void* malloc(size_t);
void free(void*);
void* memset(void*, int, size_t);

#pragma pack(push, 4)
typedef struct { i64 value; i32 timescale; u32 flags; i64 epoch; } CMTime;
typedef struct { CMTime duration, pts, dts; } Timing;
#pragma pack(pop)

enum { kErrParam = -12780, kErrNoProperty = -12784, kFmt420v = 0x34323076 };

static struct {
    int ready;
    // CoreFoundation
    CFTypeRef (*CFStringCreateWithCString)(CFTypeRef, const char*, u32);
    int (*CFStringGetCString)(CFTypeRef, char*, i32, u32);
    CFTypeRef (*CFDictionaryCreate)(CFTypeRef, const void**, const void**, i32, const void*, const void*);
    CFTypeRef (*CFArrayCreate)(CFTypeRef, const void**, i32, const void*);
    CFTypeRef (*CFNumberCreate)(CFTypeRef, i32, const void*);
    int (*CFNumberGetValue)(CFTypeRef, i32, void*);
    u32 (*CFGetTypeID)(CFTypeRef);
    u32 (*CFNumberGetTypeID)(void);
    int (*CFEqual)(CFTypeRef, CFTypeRef);
    CFTypeRef (*CFRetain)(CFTypeRef);
    void (*CFRelease)(CFTypeRef);
    void (*CMSetAttachment)(CFTypeRef, CFTypeRef, CFTypeRef, u32);
    const void *keyCB, *valCB, *arrayCB;
    const CFTypeRef *kTrue, *kFalse;
    // CoreMedia
    OSStatus (*CMDerivedObjectCreate)(CFTypeRef, const void*, u32, void*);
    void* (*CMBaseObjectGetDerivedStorage)(CFTypeRef);
    OSStatus (*CMVideoFormatDescriptionCreate)(CFTypeRef, u32, i32, i32, CFTypeRef, CFTypeRef*);
    OSStatus (*CMVideoFormatDescriptionCreateForImageBuffer)(CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CMSampleBufferCreateForImageBuffer)(CFTypeRef, CFTypeRef, int, void*, void*, CFTypeRef, const Timing*, CFTypeRef*);
    const void* (*CMBufferQueueGetCallbacksForUnsortedSampleBuffers)(void);
    OSStatus (*CMBufferQueueCreate)(CFTypeRef, i32, const void*, CFTypeRef*);
    OSStatus (*CMBufferQueueEnqueue)(CFTypeRef, CFTypeRef);
    CFTypeRef (*CMBufferQueueDequeueAndRetain)(CFTypeRef);
    i32 (*CMBufferQueueGetBufferCount)(CFTypeRef);
    OSStatus (*CMNotificationCenterPostNotification)(CFTypeRef, CFTypeRef, const void*, CFTypeRef, u32);
    CFTypeRef (*CMClockGetHostTimeClock)(void);
    i64 (*FigHostTimeToNanoseconds)(i64);
    // MediaToolbox
    u32 (*FigCaptureDeviceGetClassID)(void);
    u32 (*FigCaptureStreamGetClassID)(void);
    CFTypeRef (*FigCaptureStreamGetFigBaseObject)(CFTypeRef);
    CFTypeRef (*FigCaptureDeviceGetNotificationCenter)(void);
    // CoreVideo
    OSStatus (*CVPixelBufferPoolCreate)(CFTypeRef, CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CVPixelBufferPoolCreatePixelBuffer)(CFTypeRef, CFTypeRef, CFTypeRef*);
    OSStatus (*CVPixelBufferLockBaseAddress)(CFTypeRef, u32);
    OSStatus (*CVPixelBufferUnlockBaseAddress)(CFTypeRef, u32);
    void* (*CVPixelBufferGetBaseAddressOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetBytesPerRowOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetHeightOfPlane)(CFTypeRef, size_t);
    size_t (*CVPixelBufferGetWidthOfPlane)(CFTypeRef, size_t);
    // IOKit, libSystem
    CFTypeRef (*IOServiceMatching)(const char*);
    u32 (*IOServiceGetMatchingService)(u32, CFTypeRef);
    i32 (*IOServiceOpen)(u32, u32, u32, u32*);
    i32 (*IOServiceClose)(u32);
    i32 (*IOObjectRelease)(u32);
    i32 (*IOConnectCallStructMethod)(u32, u32, const void*, size_t, void*, size_t*);
    u32* mach_task_self_;
    int (*pthread_create)(void**, const void*, void* (*)(void*), void*);
    int (*pthread_join)(void*, void**);
    int (*usleep)(u32);
    i64 (*mach_absolute_time)(void);
    void *mt, *cm, *cv;
} F;

#define SYM(h, n) (*(void**)&F.n = dlsym(h, #n))

static int load(void) {
    if (F.ready) return F.ready > 0;
    F.ready = -1;
    void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
    void* cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", 1);
    void* cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", 1);
    void* mt = dlopen("/System/Library/Frameworks/MediaToolbox.framework/MediaToolbox", 1);
    void* io = dlopen("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit", 1);
    void* sys = dlopen("/usr/lib/libSystem.B.dylib", 1);
    if (!cf || !cm || !cv || !mt || !io || !sys) return 0;
    F.mt = mt; F.cm = cm; F.cv = cv;
    SYM(cf, CFStringCreateWithCString); SYM(cf, CFStringGetCString); SYM(cf, CFDictionaryCreate); SYM(cf, CFArrayCreate);
    SYM(cf, CFNumberCreate); SYM(cf, CFNumberGetValue); SYM(cf, CFGetTypeID); SYM(cf, CFNumberGetTypeID); SYM(cf, CFEqual);
    SYM(cf, CFRetain); SYM(cf, CFRelease);
    F.keyCB = dlsym(cf, "kCFTypeDictionaryKeyCallBacks"); F.valCB = dlsym(cf, "kCFTypeDictionaryValueCallBacks");
    F.arrayCB = dlsym(cf, "kCFTypeArrayCallBacks");
    F.kTrue = dlsym(cf, "kCFBooleanTrue"); F.kFalse = dlsym(cf, "kCFBooleanFalse");
    SYM(cm, CMDerivedObjectCreate); SYM(cm, CMBaseObjectGetDerivedStorage); SYM(cm, CMVideoFormatDescriptionCreate);
    SYM(cm, CMVideoFormatDescriptionCreateForImageBuffer); SYM(cm, CMSampleBufferCreateForImageBuffer);
    SYM(cm, CMBufferQueueGetCallbacksForUnsortedSampleBuffers); SYM(cm, CMBufferQueueCreate); SYM(cm, CMBufferQueueEnqueue);
    SYM(cm, CMBufferQueueDequeueAndRetain); SYM(cm, CMBufferQueueGetBufferCount); SYM(cm, CMNotificationCenterPostNotification);
    SYM(cm, CMClockGetHostTimeClock); SYM(cm, CMSetAttachment); SYM(cm, FigHostTimeToNanoseconds);
    SYM(mt, FigCaptureDeviceGetClassID); SYM(mt, FigCaptureStreamGetClassID); SYM(mt, FigCaptureStreamGetFigBaseObject);
    SYM(mt, FigCaptureDeviceGetNotificationCenter);
    SYM(cv, CVPixelBufferPoolCreate); SYM(cv, CVPixelBufferPoolCreatePixelBuffer); SYM(cv, CVPixelBufferLockBaseAddress);
    SYM(cv, CVPixelBufferUnlockBaseAddress); SYM(cv, CVPixelBufferGetBaseAddressOfPlane);
    SYM(cv, CVPixelBufferGetBytesPerRowOfPlane); SYM(cv, CVPixelBufferGetHeightOfPlane); SYM(cv, CVPixelBufferGetWidthOfPlane);
    SYM(io, IOServiceMatching); SYM(io, IOServiceGetMatchingService); SYM(io, IOServiceOpen); SYM(io, IOServiceClose);
    SYM(io, IOObjectRelease); SYM(io, IOConnectCallStructMethod);
    F.mach_task_self_ = dlsym(sys, "mach_task_self_");
    SYM(sys, pthread_create); SYM(sys, pthread_join); SYM(sys, usleep); SYM(sys, mach_absolute_time);
    if (!F.CMDerivedObjectCreate || !F.CMBufferQueueCreate || !F.FigCaptureDeviceGetClassID || !F.CVPixelBufferPoolCreate ||
        !F.IOConnectCallStructMethod || !F.mach_task_self_ || !F.pthread_create || !F.CMClockGetHostTimeClock)
        return 0;
    F.ready = 1;
    return 1;
}

static CFTypeRef str(const char* s) { return F.CFStringCreateWithCString(0, s, 0x08000100); }
static CFTypeRef num(i32 v) { return F.CFNumberCreate(0, 3 /* kCFNumberSInt32Type */, &v); }
// An exported CFStringRef constant, or null.
static CFTypeRef konst(void* image, const char* name) {
    const CFTypeRef* p = dlsym(image, name);
    return p ? *p : 0;
}
static CFTypeRef dict(const void** k, const void** v, i32 n) { return F.CFDictionaryCreate(0, k, v, n, F.keyCB, F.valCB); }

// Host user client (media/camera.cpp). sel 0 start, 1 frame, 2 stop, 3 log; see there.
static u32 host_open(void) {
    CFTypeRef m = F.IOServiceMatching("AppleH1CamIn");
    u32 svc = m ? F.IOServiceGetMatchingService(0, m) : 0;
    if (!svc) return 0;
    u32 conn = 0;
    if (F.IOServiceOpen(svc, *F.mach_task_self_, 0, &conn)) conn = 0;
    F.IOObjectRelease(svc);
    return conn;
}

static u32 g_conn;
static void host_log(const char* what, CFTypeRef key) {
    char b[160];
    int n = 0;
    while (*what && n < 60) b[n++] = *what++;
    b[n++] = ' ';
    b[n] = 0;
    if (key && !F.CFStringGetCString(key, b + n, (i32)sizeof b - n, 0x08000100)) b[n] = 0;
    while (b[n]) n++;
    size_t out = 0;
    if (g_conn) F.IOConnectCallStructMethod(g_conn, 3, b, (size_t)n, 0, &out);
}


typedef struct { i32 w, h, fps; } Fmt;
static const Fmt kBack[] = {{2592, 1936, 15}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {352, 288, 30}};
static const Fmt kFront[] = {{640, 480, 30}, {352, 288, 30}, {320, 240, 30}};
// iPhone 5 (MediaToolbox N41/AVCaptureSession.plist).
static const Fmt kBack5[] = {{3264, 2448, 20}, {2592, 1936, 20}, {1920, 1080, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}};
static const Fmt kFront5[] = {{1280, 960, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}, {352, 288, 30}, {320, 240, 30}};
// iPhone 4S (MediaToolbox N94/AVCaptureSession.plist; 720p60 left out as on the iPhone 5).
static const Fmt kBack4S[] = {{3264, 2448, 20}, {2592, 1936, 20}, {2048, 1536, 20}, {1920, 1080, 30}, {1280, 720, 30}, {960, 540, 30}, {640, 480, 30}, {480, 360, 30}};
static const Fmt kFront4S[] = {{640, 480, 30}, {480, 360, 30}, {352, 288, 30}, {320, 240, 30}};
#define COUNT(a) (int)(sizeof(a) / sizeof *(a))

typedef struct {
    CFTypeRef self;           // the stream object (not retained)
    int front;
    const Fmt* fmts;
    int nfmt, fmt, fps;
    u32 conn;
    CFTypeRef queue, stillQueue;
    CFTypeRef pool;
    CFTypeRef desc;           // format description of the pool's buffers
    void* thread;
    volatile int run, still;
} Stream;

static Stream* stream_of(CFTypeRef base) { return (Stream*)F.CMBaseObjectGetDerivedStorage(base); }

static CFTypeRef make_pool(i32 w, i32 h) {
    CFTypeRef empty = dict(0, 0, 0);
    const void* k[4] = {konst(F.cv, "kCVPixelBufferPixelFormatTypeKey"), konst(F.cv, "kCVPixelBufferWidthKey"),
                        konst(F.cv, "kCVPixelBufferHeightKey"), konst(F.cv, "kCVPixelBufferIOSurfacePropertiesKey")};
    const void* v[4] = {num(kFmt420v), num(w), num(h), empty};
    CFTypeRef attrs = dict(k, v, 4), pool = 0;
    F.CVPixelBufferPoolCreate(0, 0, attrs, &pool);
    for (int i = 0; i < 4; i++) F.CFRelease(v[i]);
    F.CFRelease(attrs);
    return pool;
}

// What the ISP says about each frame: a picture that needs no more focus or exposure work.
static void attach_metadata(CFTypeRef sb) {
    static CFTypeRef meta;
    if (!meta) {
        static const char* const stable[] = {"kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AFStable",
                                             "kFigCaptureStreamMetadata_AWBStable"};
        const void* k[3];
        const void* v[3];
        for (int i = 0; i < 3; i++) {
            k[i] = konst(F.mt, stable[i]);
            v[i] = *F.kTrue;
            if (!k[i]) return;
        }
        meta = dict(k, v, 3);
    }
    CFTypeRef key = konst(F.mt, "kFigCaptureStreamSampleBufferAttachmentKey_MetadataDictionary");
    if (key) F.CMSetAttachment(sb, key, meta, 1 /* propagate */);
}

// One picture from the host into `queue`.
static void deliver(Stream* s, CFTypeRef queue) {
    CFTypeRef pb = 0;
    if (!s->pool || F.CVPixelBufferPoolCreatePixelBuffer(0, s->pool, &pb) || !pb) return;
    u32 in[9] = {kFmt420v};
    u32 out[2] = {1, 0};
    size_t outSize = sizeof out;
    F.CVPixelBufferLockBaseAddress(pb, 0);
    for (int p = 0; p < 2; p++) {
        in[1 + 4 * p] = (u32)(unsigned long)F.CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)p);
        in[2 + 4 * p] = (u32)F.CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)p);
        in[3 + 4 * p] = (u32)F.CVPixelBufferGetWidthOfPlane(pb, (size_t)p);
        in[4 + 4 * p] = (u32)F.CVPixelBufferGetHeightOfPlane(pb, (size_t)p);
    }
    i32 kr = F.IOConnectCallStructMethod(s->conn, 1, in, sizeof in, out, &outSize);
    F.CVPixelBufferUnlockBaseAddress(pb, 0);
    CFTypeRef sb = 0;
    if (!kr && !out[0]) {
        if (!s->desc) F.CMVideoFormatDescriptionCreateForImageBuffer(0, pb, &s->desc);
        Timing t;
        memset(&t, 0, sizeof t);
        t.duration.value = 1; t.duration.timescale = s->fps; t.duration.flags = 1;
        t.pts.value = F.FigHostTimeToNanoseconds(F.mach_absolute_time()); t.pts.timescale = 1000000000; t.pts.flags = 1;
        if (s->desc) F.CMSampleBufferCreateForImageBuffer(0, pb, 1, 0, 0, s->desc, &t, &sb);
    }
    if (sb) {
        attach_metadata(sb);
        while (F.CMBufferQueueGetBufferCount(queue) > 1) {   // the consumer is behind: drop the oldest
            CFTypeRef old = F.CMBufferQueueDequeueAndRetain(queue);
            if (!old) break;
            F.CFRelease(old);
        }
        F.CMBufferQueueEnqueue(queue, sb);
        F.CFRelease(sb);
    }
    F.CFRelease(pb);
}

static void* pump(void* arg) {
    Stream* s = arg;
    while (s->run) {
        deliver(s, s->queue);
        if (s->still) { s->still = 0; deliver(s, s->stillQueue); }
        F.usleep(s->fps >= 24 ? 33000 : 66000);   // no divide: no libgcc helpers here
    }
    return 0;
}

static void drop_pool(Stream* s) {
    if (s->pool) F.CFRelease(s->pool);
    if (s->desc) F.CFRelease(s->desc);
    s->pool = s->desc = 0;
}

static void post(Stream* s, const char* name) {
    CFTypeRef n = konst(F.mt, name);
    if (n) F.CMNotificationCenterPostNotification(F.FigCaptureDeviceGetNotificationCenter(), n, s->self, 0, 0);
}

static OSStatus stream_stop(CFTypeRef stream) {
    Stream* s = stream_of(F.FigCaptureStreamGetFigBaseObject(stream));
    host_log("stop", 0);
    if (!s->run) return 0;
    s->run = 0;
    F.pthread_join(s->thread, 0);
    u32 in = 0;
    size_t out = 0;
    F.IOConnectCallStructMethod(s->conn, 2, &in, sizeof in, 0, &out);
    drop_pool(s);
    post(s, "kFigCaptureStreamNotification_StreamStopped");
    return 0;
}

static OSStatus stream_start(CFTypeRef stream) {
    Stream* s = stream_of(F.FigCaptureStreamGetFigBaseObject(stream));
    host_log("start", 0);
    if (s->run) return 0;
    const Fmt* f = &s->fmts[s->fmt];
    u32 in[4] = {0x50434d31 /* PCM1 */, (u32)s->front, (u32)f->w, (u32)f->h};
    u32 out = 1;
    size_t outSize = sizeof out;
    if (F.IOConnectCallStructMethod(s->conn, 0, in, sizeof in, &out, &outSize) || out) return kErrParam;
    drop_pool(s);
    s->pool = make_pool(f->w, f->h);
    s->run = 1;
    if (F.pthread_create(&s->thread, 0, pump, s)) { s->run = 0; return kErrParam; }
    post(s, "kFigCaptureStreamNotification_StreamStarted");
    return 0;
}

static CFTypeRef supported_formats(const Stream* s) {
    const void* k[4] = {konst(F.mt, "kFigSupportedFormat_FormatDescription"), konst(F.mt, "kFigSupportedFormat_VideoIsBinned"),
                        konst(F.mt, "kFigSupportedFormat_VideoScaleFactor"), konst(F.mt, "kFigSupportedFormat_VideoMaxFrameRate")};
    const void* all[8];
    for (int i = 0; i < s->nfmt; i++) {
        CFTypeRef d = 0;
        F.CMVideoFormatDescriptionCreate(0, kFmt420v, s->fmts[i].w, s->fmts[i].h, 0, &d);
        float one = 1.0f;
        const void* v[4] = {d, *F.kFalse, F.CFNumberCreate(0, 12 /* kCFNumberFloatType */, &one), num(s->fmts[i].fps)};
        all[i] = dict(k, v, 4);
        F.CFRelease(v[0]); F.CFRelease(v[2]); F.CFRelease(v[3]);
    }
    CFTypeRef a = F.CFArrayCreate(0, all, s->nfmt, F.arrayCB);
    for (int i = 0; i < s->nfmt; i++) F.CFRelease(all[i]);
    return a;
}

static int is(CFTypeRef key, const char* name) {
    CFTypeRef k = konst(F.mt, name);
    return k && F.CFEqual(key, k);
}

// Celestial asks which properties a stream has: {name: {type, read/write status, serialised}}.
static CFTypeRef supported_properties(void) {
    static const char* const props[][3] = {
        {"BufferQueue", "BufferQueue", "ReadOnly"}, {"StillImageBufferQueue", "BufferQueue", "ReadOnly"},
        {"SupportedFormatsArray", "Collection", "ReadOnly"}, {"FormatIndex", "Number", "ReadWrite"},
        {"FormatDescription", "FormatDescription", "ReadOnly"}, {"MaximumFrameRate", "Number", "ReadWrite"},
        {"MinimumFrameRate", "Number", "ReadWrite"}, {"PortType", "String", "ReadOnly"},
        {"StillImageCaptureNow", "Unused", "WriteOnly"}, {"ModuleInfo", "Collection", "ReadOnly"}};
    enum { N = sizeof props / sizeof *props };
    const void *names[N], *entries[N];
    const void* k[3] = {konst(F.mt, "kFigCapturePropertyTypeKey"), konst(F.mt, "kFigCapturePropertyReadWriteStatusKey"),
                        konst(F.mt, "kFigCapturePropertyShouldBeSerializedKey")};
    for (int i = 0; i < N; i++) {
        char sym[96] = "kFigCapturePropertyType_";
        char rw[96] = "kFigCapturePropertyReadWriteStatus_";
        char prop[96] = "kFigCaptureStreamProperty_";
        int a = 0, b = 0, c = 0;
        while (sym[a]) a++;
        while (rw[b]) b++;
        while (prop[c]) c++;
        for (const char* q = props[i][1]; (sym[a++] = *q); q++) {}
        for (const char* q = props[i][2]; (rw[b++] = *q); q++) {}
        for (const char* q = props[i][0]; (prop[c++] = *q); q++) {}
        const void* v[3] = {konst(F.mt, sym), konst(F.mt, rw), *F.kFalse};
        names[i] = konst(F.mt, prop);
        entries[i] = names[i] && v[0] && v[1] ? dict(k, v, 3) : 0;
        if (!entries[i]) return 0;
    }
    CFTypeRef d = dict(names, entries, N);
    for (int i = 0; i < N; i++) F.CFRelease(entries[i]);
    return d;
}

static CFTypeRef module_info(int front, int iphone5) {
    const void* k[2] = {konst(F.mt, "kFigCapturePropertyValue_SensorID"), konst(F.mt, "kFigCapturePropertyValue_ModuleIntegratorInfo")};
    i32 id = iphone5 ? (front ? 0x9760 : 0x0149) : (front ? 0x7738 : 0x5651);   // the sensors in CameraSetup.plist
    const void* v[2] = {num(id), num(0)};
    CFTypeRef d = dict(k, v, 2);
    F.CFRelease(v[0]);
    F.CFRelease(v[1]);
    return d;
}

static int named(CFTypeRef key, const char* name) {
    CFTypeRef k = str(name);
    int same = F.CFEqual(key, k);
    F.CFRelease(k);
    return same;
}

static OSStatus stream_copy(CFTypeRef base, CFTypeRef key, CFTypeRef alloc, CFTypeRef* out) {
    (void)alloc;
    Stream* s = stream_of(base);
    if (!out) return kErrParam;
    *out = 0;
    if (is(key, "kFigCaptureStreamProperty_BufferQueue")) *out = F.CFRetain(s->queue);
    else if (is(key, "kFigCaptureStreamProperty_StillImageBufferQueue")) *out = F.CFRetain(s->stillQueue);
    else if (is(key, "kFigCaptureStreamProperty_PortType"))
        *out = F.CFRetain(konst(F.mt, s->front ? "kFigCapturePortType_FrontFacingCamera" : "kFigCapturePortType_Camera"));
    else if (is(key, "kFigCaptureStreamProperty_SupportedFormatsArray")) *out = supported_formats(s);
    else if (is(key, "kFigCaptureStreamProperty_FormatIndex")) *out = num(s->fmt);
    else if (is(key, "kFigCaptureStreamProperty_FormatDescription"))
        F.CMVideoFormatDescriptionCreate(0, kFmt420v, s->fmts[s->fmt].w, s->fmts[s->fmt].h, 0, out);
    else if (is(key, "kFigCaptureStreamProperty_MaximumFrameRate")) *out = num(s->fps);
    else if (is(key, "kFigCaptureStreamProperty_MinimumFrameRate")) *out = num(s->fps);
    else if (is(key, "kFigCaptureProperty_SupportedPropertiesDictionary")) *out = supported_properties();
    else if (is(key, "kFigCaptureStreamProperty_ModuleInfo")) *out = module_info(s->front, s->fmts == kBack5 || s->fmts == kFront5);
    else if (named(key, "ColorPrimaries")) *out = F.CFRetain(konst(F.cv, "kCVImageBufferColorPrimaries_ITU_R_709_2"));
    else if (named(key, "TransferFunction")) *out = F.CFRetain(konst(F.cv, "kCVImageBufferTransferFunction_ITU_R_709_2"));
    else if (named(key, "YCbCrMatrix")) *out = F.CFRetain(konst(F.cv, "kCVImageBufferYCbCrMatrix_ITU_R_601_4"));
    else {
        host_log("stream copy?", key);
        return kErrNoProperty;
    }
    return 0;
}

static OSStatus stream_set(CFTypeRef base, CFTypeRef key, CFTypeRef value) {
    Stream* s = stream_of(base);
    i32 v = 0;
    if (value && F.CFGetTypeID(value) == F.CFNumberGetTypeID()) F.CFNumberGetValue(value, 3, &v);
    if (is(key, "kFigCaptureStreamProperty_FormatIndex")) {
        if (v < 0 || v >= s->nfmt) return kErrParam;
        s->fmt = v;
        host_log(s->front ? "front format index" : "back format index", 0);
    } else if (is(key, "kFigCaptureStreamProperty_MaximumFrameRate")) {
        if (v > 0 && v <= 60) s->fps = v;
    } else if (is(key, "kFigCaptureStreamProperty_StillImageCaptureNow")) {
        s->still = 1;
        host_log("still", 0);
    } else {
        host_log("stream set", key);
    }
    return 0;   // the ISP's tuning knobs: accepted and ignored
}

static void stream_finalize(CFTypeRef base) {
    Stream* s = stream_of(base);
    if (s->run) { s->run = 0; F.pthread_join(s->thread, 0); }
    drop_pool(s);
    if (s->queue) F.CFRelease(s->queue);
    if (s->stillQueue) F.CFRelease(s->stillQueue);
    if (s->conn) F.IOServiceClose(s->conn);
}

typedef struct { CFTypeRef clock, streams; } Device;

static OSStatus device_copy(CFTypeRef base, CFTypeRef key, CFTypeRef alloc, CFTypeRef* out) {
    (void)alloc;
    Device* d = (Device*)F.CMBaseObjectGetDerivedStorage(base);
    if (!out) return kErrParam;
    *out = 0;
    if (is(key, "kFigCaptureDeviceProperty_StreamArray")) *out = F.CFRetain(d->streams);
    else if (is(key, "kFigCaptureDeviceProperty_Clock")) *out = F.CFRetain(d->clock);
    else {
        host_log("device copy?", key);
        return kErrNoProperty;
    }
    return 0;
}
static OSStatus device_set(CFTypeRef base, CFTypeRef key, CFTypeRef value) {
    (void)base; (void)value;
    host_log("device set", key);
    return 0;
}
static OSStatus invalidate(CFTypeRef base) { (void)base; return 0; }
static void device_finalize(CFTypeRef base) {
    Device* d = (Device*)F.CMBaseObjectGetDerivedStorage(base);
    if (d->streams) F.CFRelease(d->streams);
}
static CFTypeRef copy_desc(CFTypeRef base) { (void)base; return str("<purplish camera>"); }

typedef struct {
    u32 version, size;
    void* equal;
    void* invalidate;
    void* finalize;
    void* copyDesc;
    void* copyProperty;
    void* setProperty;
} BaseClass;
typedef struct { u32 version; void* start; void* stop; void* reserved; } StreamClass;
typedef struct { u32 version; const void* base; const void* cls; } VTable;

static BaseClass g_devBase, g_streamBase;
static StreamClass g_streamClass, g_devClass;
static VTable g_devVT, g_streamVT;

static CFTypeRef make_stream(CFTypeRef alloc, int front, u32 conn) {
    CFTypeRef obj = 0;
    if (F.CMDerivedObjectCreate(alloc, &g_streamVT, F.FigCaptureStreamGetClassID(), &obj) || !obj) return 0;
    Stream* s = stream_of(F.FigCaptureStreamGetFigBaseObject(obj));
    memset(s, 0, sizeof *s);
    s->self = obj;
    s->front = front;
    u32 in = 0, board = 0;   // 5 = iPhone 5, 41 = iPhone 4S (iPhone4,1), else iPhone 4
    size_t boardSize = sizeof board;
    if (F.IOConnectCallStructMethod(conn, 4, &in, sizeof in, &board, &boardSize)) board = 4;
    if (board == 5) {
        s->fmts = front ? kFront5 : kBack5;
        s->nfmt = front ? COUNT(kFront5) : COUNT(kBack5);
    } else if (board == 41) {
        s->fmts = front ? kFront4S : kBack4S;
        s->nfmt = front ? COUNT(kFront4S) : COUNT(kBack4S);
    } else {
        s->fmts = front ? kFront : kBack;
        s->nfmt = front ? COUNT(kFront) : COUNT(kBack);
    }
    s->fps = 30;
    s->conn = conn;
    const void* cb = F.CMBufferQueueGetCallbacksForUnsortedSampleBuffers();
    F.CMBufferQueueCreate(alloc, 0, cb, &s->queue);
    F.CMBufferQueueCreate(alloc, 0, cb, &s->stillQueue);
    return obj;
}

__attribute__((visibility("default"))) OSStatus H1ISPCaptureDeviceCreate(CFTypeRef alloc, u32 flags, CFTypeRef* out) {
    (void)flags;
    if (!out || !load()) return kErrParam;
    // One connection per stream: each runs its own host capture.
    u32 conn[2] = {host_open(), host_open()};
    if (!conn[0] || !conn[1]) return kErrParam;
    g_conn = conn[0];
    host_log("create", 0);
    g_devBase = (BaseClass){1, sizeof(Device), 0, (void*)invalidate, (void*)device_finalize, (void*)copy_desc,
                            (void*)device_copy, (void*)device_set};
    g_streamBase = (BaseClass){1, sizeof(Stream), 0, (void*)invalidate, (void*)stream_finalize, (void*)copy_desc,
                               (void*)stream_copy, (void*)stream_set};
    g_devClass = (StreamClass){1, 0, 0, 0};
    g_streamClass = (StreamClass){1, (void*)stream_start, (void*)stream_stop, 0};
    g_devVT = (VTable){0, &g_devBase, &g_devClass};
    g_streamVT = (VTable){0, &g_streamBase, &g_streamClass};

    CFTypeRef dev = 0;
    if (F.CMDerivedObjectCreate(alloc, &g_devVT, F.FigCaptureDeviceGetClassID(), &dev) || !dev) return kErrParam;
    // A CMDerivedObject is its own base object.
    Device* d = (Device*)F.CMBaseObjectGetDerivedStorage(dev);
    d->clock = F.CMClockGetHostTimeClock();
    const void* st[2] = {make_stream(alloc, 0, conn[0]), make_stream(alloc, 1, conn[1])};
    if (!st[0] || !st[1]) return kErrParam;
    d->streams = F.CFArrayCreate(0, st, 2, F.arrayCB);
    F.CFRelease(st[0]);
    F.CFRelease(st[1]);
    *out = dev;
    return 0;
}

__attribute__((visibility("default"))) OSStatus H6ISPCaptureDeviceCreate(CFTypeRef alloc, u32 flags, CFTypeRef* out) {
    return H1ISPCaptureDeviceCreate(alloc, flags, out);
}
