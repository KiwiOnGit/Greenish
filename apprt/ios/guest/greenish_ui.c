// greenish_ui.dylib: arm64 iOS 8 guest tweak for Greenish (iPhone 17 full-screen + iOS 11 gesture bar).
// Uses dlopen/dlsym so dyld only binds basic libSystem symbols (zero version/re-export mismatch on iOS 8.0).

#include <stdint.h>
#include <stddef.h>

typedef signed char BOOL;
#define YES ((BOOL)1)
#define NO  ((BOOL)0)

typedef struct objc_class* Class;
typedef struct objc_object* id;
typedef struct objc_selector* SEL;
typedef struct objc_method* Method;
typedef void (*IMP)(void);
typedef double CGFloat;

typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;

extern void* dlopen(const char* path, int mode);
extern void* dlsym(void* handle, const char* symbol);
extern int access(const char* path, int amode);
extern int unlink(const char* path);
extern int usleep(uint32_t usec);
extern int write(int fd, const void* buf, size_t count);
extern size_t strlen(const char* s);
extern int strcmp(const char* a, const char* b);
extern const char* getprogname(void);

static struct {
    Class (*objc_getClass)(const char*);
    SEL (*sel_registerName)(const char*);
    Method (*class_getInstanceMethod)(Class, SEL);
    IMP (*method_setImplementation)(Method, IMP);
    void* msgSend;
    int (*pthread_create)(void**, const void*, void* (*)(void*), void*);
    void* main_q;
    void (*dispatch_async_f)(void*, void*, void (*)(void*));
} G;

static void glog(const char* msg) {
    write(2, msg, strlen(msg));
}

// ---- 1. Control Center remap (SpringBoard) ----
static BOOL (*orig_shouldShowGrabber)(id, SEL);
static BOOL hooked_shouldShowGrabber(id self, SEL cmd) {
    (void)self; (void)cmd;
    return NO;
}

static int g_allow_cc_present = 0;
static void (*orig_cc_beginTransition)(id, SEL, CGPoint, CGPoint);
static void hooked_cc_beginTransition(id self, SEL cmd, CGPoint loc, CGPoint vel) {
    // Block bottom-edge swipe-up so it never conflicts with the Home Indicator gesture bar.
    if (!g_allow_cc_present && loc.y > 400.0) {
        return;
    }
    if (orig_cc_beginTransition) orig_cc_beginTransition(self, cmd, loc, vel);
}

static void present_cc_on_main(void* ctx) {
    (void)ctx;
    if (!G.objc_getClass || !G.msgSend) return;
    Class ccCls = G.objc_getClass("SBControlCenterController");
    if (!ccCls) return;
    id (*msg_shared)(Class, SEL) = (id (*)(Class, SEL))G.msgSend;
    id cc = msg_shared(ccCls, G.sel_registerName("sharedInstanceIfExists"));
    if (!cc) cc = msg_shared(ccCls, G.sel_registerName("sharedInstance"));
    if (!cc) return;
    BOOL (*msg_isVisible)(id, SEL) = (BOOL (*)(id, SEL))G.msgSend;
    BOOL vis = msg_isVisible(cc, G.sel_registerName("isVisible"));
    void (*msg_anim)(id, SEL, BOOL) = (void (*)(id, SEL, BOOL))G.msgSend;
    g_allow_cc_present = 1;
    if (vis) {
        msg_anim(cc, G.sel_registerName("dismissAnimated:"), YES);
    } else {
        msg_anim(cc, G.sel_registerName("presentAnimated:"), YES);
    }
    g_allow_cc_present = 0;
}

static void* cc_watcher_thread(void* arg) {
    (void)arg;
    for (;;) {
        if (access("/tmp/.greenish_cc", 0) == 0) {
            unlink("/tmp/.greenish_cc");
            if (G.dispatch_async_f && G.main_q) {
                G.dispatch_async_f(G.main_q, NULL, present_cc_on_main);
            }
        }
        usleep(50000);
    }
    return NULL;
}

// ---- 2. Status bar horizontal corner-safe insets ----
static void (*orig_sb_fg_setFrame)(id, SEL, CGRect);
static void hooked_sb_fg_setFrame(id self, SEL cmd, CGRect frame) {
    if (frame.size.width >= 375.0 && frame.origin.x < 10.0) {
        CGFloat pad = 14.0;
        frame.origin.x += pad;
        frame.size.width -= pad * 2.0;
    }
    if (orig_sb_fg_setFrame) orig_sb_fg_setFrame(self, cmd, frame);
}

// ---- 3. SpringBoard dock clearance above Home Indicator ----
static void (*orig_dock_setFrame)(id, SEL, CGRect);
static void hooked_dock_setFrame(id self, SEL cmd, CGRect frame) {
    if (frame.origin.y > 650.0) {
        frame.origin.y -= 10.0;
    }
    if (orig_dock_setFrame) orig_dock_setFrame(self, cmd, frame);
}

static void hook_instance(const char* clsName, const char* selName, IMP replacement, IMP* origOut) {
    Class c = G.objc_getClass(clsName);
    if (!c) return;
    Method m = G.class_getInstanceMethod(c, G.sel_registerName(selName));
    if (!m) return;
    IMP old = G.method_setImplementation(m, replacement);
    if (origOut) *origOut = old;
}

__attribute__((constructor))
static void greenish_ui_init(void) {
    void* objc = dlopen("/usr/lib/libobjc.A.dylib", 1);
    void* sys = dlopen("/usr/lib/libSystem.B.dylib", 1);
    if (!objc || !sys) return;

    *(void**)&G.objc_getClass = dlsym(objc, "objc_getClass");
    *(void**)&G.sel_registerName = dlsym(objc, "sel_registerName");
    *(void**)&G.class_getInstanceMethod = dlsym(objc, "class_getInstanceMethod");
    *(void**)&G.method_setImplementation = dlsym(objc, "method_setImplementation");
    G.msgSend = dlsym(objc, "objc_msgSend");
    *(void**)&G.pthread_create = dlsym(sys, "pthread_create");
    G.main_q = dlsym(sys, "_dispatch_main_q");
    *(void**)&G.dispatch_async_f = dlsym(sys, "dispatch_async_f");

    if (!G.objc_getClass || !G.sel_registerName || !G.class_getInstanceMethod || !G.method_setImplementation) return;
    if (!G.objc_getClass("NSObject")) return;

    const char* prog = getprogname();
    int is_sb = prog && strcmp(prog, "SpringBoard") == 0;

    hook_instance("UIStatusBarForegroundView", "setFrame:", (IMP)hooked_sb_fg_setFrame, (IMP*)&orig_sb_fg_setFrame);

    if (is_sb) {
        glog("[greenish_ui] hooked SpringBoard (gesture bar + Control Center remap + dock clearance)\n");
        hook_instance("SBControlCenterController", "_shouldShowGrabberOnFirstSwipe",
                      (IMP)hooked_shouldShowGrabber, (IMP*)&orig_shouldShowGrabber);
        hook_instance("SBControlCenterController", "beginTransitionWithTouchLocation:velocity:",
                      (IMP)hooked_cc_beginTransition, (IMP*)&orig_cc_beginTransition);
        hook_instance("SBDockView", "setFrame:", (IMP)hooked_dock_setFrame, (IMP*)&orig_dock_setFrame);
        if (G.pthread_create) {
            void* tid = NULL;
            G.pthread_create(&tid, NULL, cc_watcher_thread, NULL);
        }
    }
}
