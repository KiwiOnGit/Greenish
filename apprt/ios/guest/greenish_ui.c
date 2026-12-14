// greenish_ui.dylib: Real in-OS iOS 8 SpringBoard tweak for Greenish (iPhone 17).
//
// Runs INSIDE SpringBoard (arm64) — never drawn by the host before iOS boots!
// Features:
//   - Iconic iOS 8 Mountain Stars wallpaper injected cleanly into SBWallpaperWindow.
//   - 100% rounded superellipse app icons (hooks SBIconImageView setIcon:location:animated:,
//     updateImageAnimated:, didMoveToWindow, plus initial + delayed pass across all windows).
//   - Dynamic Island & rounded-corner safe status bar (positioned cleanly below the island, inset from corners).
//   - Native iOS 11 / iPhone X Home Indicator pill & gesture zone at the bottom center:
//       * Swipe up           -> Home (SBUIController clickedMenuButton) or Unlock on Lock Screen
//       * Swipe up & hold    -> App Switcher (SBUIController handleMenuDoubleTap)
//       * Swipe left / right -> App Switcher
//   - Disables iOS 8's bottom-edge Control Center gesture completely (allowShowTransitionSystemGesture -> NO).
//   - Top-right swipe-down (below Dynamic Island) -> iOS 8 Control Center.
//   - Top-left swipe-down (below Dynamic Island)  -> iOS 8 Notification Center.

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
typedef long NSInteger;
typedef unsigned long NSUInteger;

typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;

extern void* dlopen(const char* path, int mode);
extern void* dlsym(void* handle, const char* symbol);
extern int open(const char* path, int oflag, ...);
extern long write(int fd, const void* buf, size_t count);
extern int close(int fd);
extern int usleep(uint32_t usec);
extern int pthread_create(void** thread, const void* attr, void* (*start_routine)(void*), void* arg);
extern int strcmp(const char* a, const char* b);
extern const char* getprogname(void);

static struct {
    Class (*objc_getClass)(const char*);
    const char* (*object_getClassName)(id);
    Class (*objc_allocateClassPair)(Class, const char*, size_t);
    void (*objc_registerClassPair)(Class);
    BOOL (*class_addMethod)(Class, SEL, IMP, const char*);
    SEL (*sel_registerName)(const char*);
    Method (*class_getInstanceMethod)(Class, SEL);
    IMP (*method_setImplementation)(Method, IMP);
    void* msgSend;
    void* main_q;
    void (*dispatch_async_f)(void*, void*, void (*)(void*));
    void (*dispatch_after_f)(uint64_t, void*, void*, void (*)(void*));
    uint64_t (*dispatch_time)(uint64_t, int64_t);
} G;

static void glog(const char* s) {
    size_t n = 0;
    while (s[n]) n++;
    int fd = open("/var/mobile/greenish_ui.log", 0x0209, 0666);
    if (fd >= 0) { write(fd, s, n); close(fd); }
}

// Typed objc_msgSend helpers (arm64 ABI)
static inline id msg0(id o, const char* s) {
    return ((id (*)(id, SEL))G.msgSend)(o, G.sel_registerName(s));
}
static inline id msg1_id(id o, const char* s, id a) {
    return ((id (*)(id, SEL, id))G.msgSend)(o, G.sel_registerName(s), a);
}
static inline void msg1_v_id(id o, const char* s, id a) {
    ((void (*)(id, SEL, id))G.msgSend)(o, G.sel_registerName(s), a);
}
static inline void msg1_v_bool(id o, const char* s, BOOL a) {
    ((void (*)(id, SEL, BOOL))G.msgSend)(o, G.sel_registerName(s), a);
}
static inline void msg1_v_f(id o, const char* s, CGFloat a) {
    ((void (*)(id, SEL, CGFloat))G.msgSend)(o, G.sel_registerName(s), a);
}
static inline void msg1_v_int(id o, const char* s, NSInteger a) {
    ((void (*)(id, SEL, NSInteger))G.msgSend)(o, G.sel_registerName(s), a);
}
static inline void msg1_v_rect(id o, const char* s, CGRect r) {
    ((void (*)(id, SEL, CGRect))G.msgSend)(o, G.sel_registerName(s), r);
}
static inline id msg1_rect(id o, const char* s, CGRect r) {
    return ((id (*)(id, SEL, CGRect))G.msgSend)(o, G.sel_registerName(s), r);
}
static inline CGRect msg0_rect(id o, const char* s) {
    return ((CGRect (*)(id, SEL))G.msgSend)(o, G.sel_registerName(s));
}
static inline CGPoint msg1_pt_id(id o, const char* s, id a) {
    return ((CGPoint (*)(id, SEL, id))G.msgSend)(o, G.sel_registerName(s), a);
}
static inline NSInteger msg0_int(id o, const char* s) {
    return ((NSInteger (*)(id, SEL))G.msgSend)(o, G.sel_registerName(s));
}
static inline BOOL msg0_bool(id o, const char* s) {
    return ((BOOL (*)(id, SEL))G.msgSend)(o, G.sel_registerName(s));
}
static inline id msg2_id_sel(id o, const char* s, id target, SEL action) {
    return ((id (*)(id, SEL, id, SEL))G.msgSend)(o, G.sel_registerName(s), target, action);
}
static inline id nsstring(const char* s) {
    id cls = (id)G.objc_getClass("NSString");
    return ((id (*)(id, SEL, const char*))G.msgSend)(cls, G.sel_registerName("stringWithUTF8String:"), s);
}
static inline id color_rgba(CGFloat r, CGFloat g, CGFloat b, CGFloat a) {
    id cls = (id)G.objc_getClass("UIColor");
    return ((id (*)(id, SEL, CGFloat, CGFloat, CGFloat, CGFloat))G.msgSend)(
        cls, G.sel_registerName("colorWithRed:green:blue:alpha:"), r, g, b, a);
}

// ---- SpringBoard actions ----
static int g_allow_cc = 0;

static void sb_go_home(void) {
    Class lsCls = G.objc_getClass("SBLockScreenManager");
    if (lsCls) {
        id ls = msg0((id)lsCls, "sharedInstanceIfExists");
        if (ls && msg0_bool(ls, "isUILocked")) {
            ((void (*)(id, SEL, int, id))G.msgSend)(ls, G.sel_registerName("unlockUIFromSource:withOptions:"), 0, NULL);
            return;
        }
    }
    Class uiCls = G.objc_getClass("SBUIController");
    if (uiCls) {
        id ui = msg0((id)uiCls, "sharedInstanceIfExists");
        if (!ui) ui = msg0((id)uiCls, "sharedInstance");
        if (ui) ((void (*)(id, SEL))G.msgSend)(ui, G.sel_registerName("clickedMenuButton"));
    }
}

static void sb_app_switcher(void) {
    Class uiCls = G.objc_getClass("SBUIController");
    if (uiCls) {
        id ui = msg0((id)uiCls, "sharedInstanceIfExists");
        if (!ui) ui = msg0((id)uiCls, "sharedInstance");
        if (ui) ((void (*)(id, SEL))G.msgSend)(ui, G.sel_registerName("handleMenuDoubleTap"));
    }
}

static void sb_toggle_control_center(void) {
    Class ccCls = G.objc_getClass("SBControlCenterController");
    if (!ccCls) return;
    id cc = msg0((id)ccCls, "sharedInstanceIfExists");
    if (!cc) cc = msg0((id)ccCls, "sharedInstance");
    if (!cc) return;
    g_allow_cc = 1;
    if (msg0_bool(cc, "isVisible")) {
        msg1_v_bool(cc, "dismissAnimated:", YES);
    } else {
        msg1_v_bool(cc, "presentAnimated:", YES);
    }
    g_allow_cc = 0;
}

static void sb_toggle_notification_center(void) {
    Class ncCls = G.objc_getClass("SBNotificationCenterController");
    if (!ncCls) return;
    id nc = msg0((id)ncCls, "sharedInstanceIfExists");
    if (!nc) nc = msg0((id)ncCls, "sharedInstance");
    if (!nc) return;
    if (msg0_bool(nc, "isVisible")) {
        msg1_v_bool(nc, "dismissAnimated:", YES);
    } else {
        msg1_v_bool(nc, "presentAnimated:", YES);
    }
}

// ---- Rounded App Icons (SBIconImageView) ----
static void round_icon_view(id v) {
    if (!v) return;
    CGRect b = msg0_rect(v, "bounds");
    CGFloat w = b.size.width >= 24.0 ? b.size.width : 60.0;
    id layer = msg0(v, "layer");
    if (layer) {
        msg1_v_f(layer, "setCornerRadius:", w * 0.225);
        msg1_v_bool(layer, "setMasksToBounds:", YES);
    }
}

static void round_existing_icons(id view, Class iconImgCls) {
    if (!view || !iconImgCls) return;
    if (((BOOL (*)(id, SEL, Class))G.msgSend)(view, G.sel_registerName("isKindOfClass:"), iconImgCls)) {
        round_icon_view(view);
        return;
    }
    id subs = msg0(view, "subviews");
    if (!subs) return;
    NSUInteger n = (NSUInteger)msg0_int(subs, "count");
    for (NSUInteger i = 0; i < n; i++) {
        id sv = ((id (*)(id, SEL, NSUInteger))G.msgSend)(subs, G.sel_registerName("objectAtIndex:"), i);
        round_existing_icons(sv, iconImgCls);
    }
}

static void (*orig_icon_setIcon)(id, SEL, id, int, BOOL);
static void hooked_icon_setIcon(id self, SEL cmd, id icon, int loc, BOOL anim) {
    if (orig_icon_setIcon) orig_icon_setIcon(self, cmd, icon, loc, anim);
    round_icon_view(self);
}

static void (*orig_icon_updateImg)(id, SEL, BOOL);
static void hooked_icon_updateImg(id self, SEL cmd, BOOL anim) {
    if (orig_icon_updateImg) orig_icon_updateImg(self, cmd, anim);
    round_icon_view(self);
}

static void (*orig_icon_didMove)(id, SEL);
static void hooked_icon_didMove(id self, SEL cmd) {
    if (orig_icon_didMove) orig_icon_didMove(self, cmd);
    round_icon_view(self);
}

static void (*orig_icon_layout)(id, SEL);
static void hooked_icon_layout(id self, SEL cmd) {
    if (orig_icon_layout) orig_icon_layout(self, cmd);
    round_icon_view(self);
}

// ---- Dynamic Island & rounded-corner safe status bar ----
static void (*orig_sb_fg_setFrame)(id, SEL, CGRect);
static void hooked_sb_fg_setFrame(id self, SEL cmd, CGRect frame) {
    if (frame.size.width >= 370.0 && frame.origin.x < 10.0) {
        CGFloat pad = 20.0;
        frame.origin.x += pad;
        frame.size.width -= pad * 2.0;
    }
    if (orig_sb_fg_setFrame) orig_sb_fg_setFrame(self, cmd, frame);
}

static void (*orig_sb_win_setFrame)(id, SEL, CGRect);
static void hooked_sb_win_setFrame(id self, SEL cmd, CGRect frame) {
    if (frame.size.height > 750.0 && frame.origin.y < 10.0) {
        frame.origin.y = 46.0;
    }
    if (orig_sb_win_setFrame) orig_sb_win_setFrame(self, cmd, frame);
}

// ---- Disable iOS 8 bottom-edge Control Center gesture completely ----
static BOOL (*orig_cc_allowSysGesture)(id, SEL);
static BOOL hooked_cc_allowSysGesture(id self, SEL cmd) {
    if (g_allow_cc && orig_cc_allowSysGesture) return orig_cc_allowSysGesture(self, cmd);
    return NO;
}

static BOOL (*orig_cc_allowSysGesture2)(id, SEL);
static BOOL hooked_cc_allowSysGesture2(id self, SEL cmd) {
    if (g_allow_cc && orig_cc_allowSysGesture2) return orig_cc_allowSysGesture2(self, cmd);
    return NO;
}

static void (*orig_cc_beginPres)(id, SEL, CGPoint);
static void hooked_cc_beginPres(id self, SEL cmd, CGPoint loc) {
    if (!g_allow_cc) return;
    if (orig_cc_beginPres) orig_cc_beginPres(self, cmd, loc);
}

static BOOL (*orig_shouldShowGrabber)(id, SEL);
static BOOL hooked_shouldShowGrabber(id self, SEL cmd) {
    (void)self; (void)cmd;
    return NO;
}

// ---- Native UIWindow + Home Indicator pill + Pan Gesture handlers ----
static id g_homeWindow = NULL;
static id g_ccWindow = NULL;
static id g_ncWindow = NULL;
static id g_wallWindow = NULL;
static id g_pillView = NULL;
static id g_handler = NULL;
static CGRect g_pillRestFrame;
static int g_holdFired = 0;
static uint64_t g_holdSeq = 0;

static void hold_timer_fired(void* ctx) {
    uint64_t seq = (uint64_t)(uintptr_t)ctx;
    if (seq == g_holdSeq && !g_holdFired) {
        g_holdFired = 1;
        sb_app_switcher();
    }
}

static void on_home_pan(id self, SEL cmd, id gr) {
    (void)self; (void)cmd;
    NSInteger state = msg0_int(gr, "state");
    CGPoint tr = msg1_pt_id(gr, "translationInView:", g_homeWindow);
    CGPoint vel = msg1_pt_id(gr, "velocityInView:", g_homeWindow);

    if (state == 1) {
        g_holdFired = 0;
        g_holdSeq++;
    } else if (state == 2) {
        if (g_pillView) {
            CGRect f = g_pillRestFrame;
            CGFloat dx = tr.x * 0.25;
            CGFloat dy = tr.y * 0.25;
            if (dx > 24.0) dx = 24.0;
            if (dx < -24.0) dx = -24.0;
            if (dy < -18.0) dy = -18.0;
            if (dy > 4.0) dy = 4.0;
            f.origin.x += dx;
            f.origin.y += dy;
            msg1_v_rect(g_pillView, "setFrame:", f);
        }
        if (!g_holdFired && tr.y < -36.0 && tr.x > -45.0 && tr.x < 45.0 && vel.y > -120.0 && vel.y < 120.0) {
            uint64_t seq = ++g_holdSeq;
            if (G.dispatch_after_f && G.dispatch_time && G.main_q) {
                G.dispatch_after_f(G.dispatch_time(0, 220000000LL), G.main_q, (void*)(uintptr_t)seq, hold_timer_fired);
            }
        } else {
            g_holdSeq++;
        }
    } else if (state == 3 || state == 4) {
        g_holdSeq++;
        if (g_pillView) msg1_v_rect(g_pillView, "setFrame:", g_pillRestFrame);
        if (state == 3 && !g_holdFired) {
            if (tr.y < -28.0 || vel.y < -280.0) {
                sb_go_home();
            } else if ((tr.x > 48.0 || tr.x < -48.0) && tr.y > -35.0 && tr.y < 35.0) {
                sb_app_switcher();
            }
        }
        g_holdFired = 0;
    }
}

static int g_ccFired = 0;
static void on_cc_pan(id self, SEL cmd, id gr) {
    (void)self; (void)cmd;
    NSInteger state = msg0_int(gr, "state");
    CGPoint tr = msg1_pt_id(gr, "translationInView:", g_ccWindow);
    if (state == 1) {
        g_ccFired = 0;
    } else if (state == 2 && !g_ccFired && tr.y > 26.0 && tr.x > -50.0 && tr.x < 50.0) {
        g_ccFired = 1;
        sb_toggle_control_center();
    } else if (state == 3 || state == 4) {
        g_ccFired = 0;
    }
}

static int g_ncFired = 0;
static void on_nc_pan(id self, SEL cmd, id gr) {
    (void)self; (void)cmd;
    NSInteger state = msg0_int(gr, "state");
    CGPoint tr = msg1_pt_id(gr, "translationInView:", g_ncWindow);
    if (state == 1) {
        g_ncFired = 0;
    } else if (state == 2 && !g_ncFired && tr.y > 26.0 && tr.x > -50.0 && tr.x < 50.0) {
        g_ncFired = 1;
        sb_toggle_notification_center();
    } else if (state == 3 || state == 4) {
        g_ncFired = 0;
    }
}

static void sweep_all_icons_on_main(void* ctx) {
    (void)ctx;
    Class appCls = G.objc_getClass("UIApplication");
    Class iconImgCls = G.objc_getClass("SBIconImageView");
    if (!appCls || !iconImgCls) return;
    id app = msg0((id)appCls, "sharedApplication");
    id wins = app ? msg0(app, "windows") : NULL;
    NSUInteger cnt = wins ? (NSUInteger)msg0_int(wins, "count") : 0;
    for (NSUInteger i = 0; i < cnt; i++) {
        id w = ((id (*)(id, SEL, NSUInteger))G.msgSend)(wins, G.sel_registerName("objectAtIndex:"), i);
        round_existing_icons(w, iconImgCls);
    }
}

static void hook_m(Class cls, const char* sel, IMP repl, IMP* origOut) {
    if (!cls) return;
    Method m = G.class_getInstanceMethod(cls, G.sel_registerName(sel));
    if (!m) return;
    IMP old = G.method_setImplementation(m, repl);
    if (origOut) *origOut = old;
}

static void setup_gesture_bar_on_main(void* ctx) {
    (void)ctx;
    if (g_homeWindow) return;

    Class screenCls = G.objc_getClass("UIScreen");
    Class winCls = G.objc_getClass("UIWindow");
    Class viewCls = G.objc_getClass("UIView");
    Class panCls = G.objc_getClass("UIPanGestureRecognizer");
    Class nsObjCls = G.objc_getClass("NSObject");
    if (!screenCls || !winCls || !viewCls || !panCls || !nsObjCls) return;

    id mainScreen = msg0((id)screenCls, "mainScreen");
    if (!mainScreen) return;
    CGRect bounds = msg0_rect(mainScreen, "bounds");
    CGFloat W = bounds.size.width;
    CGFloat H = bounds.size.height;
    if (W < 200.0 || H < 400.0) return;

    // 1. Disable iOS 8 bottom-edge Control Center completely
    Class ccCls = G.objc_getClass("SBControlCenterController");
    hook_m(ccCls, "allowShowTransitionSystemGesture", (IMP)hooked_cc_allowSysGesture, (IMP*)&orig_cc_allowSysGesture);
    hook_m(ccCls, "_allowShowTransitionSystemGesture", (IMP)hooked_cc_allowSysGesture2, (IMP*)&orig_cc_allowSysGesture2);
    hook_m(ccCls, "beginPresentationWithTouchLocation:", (IMP)hooked_cc_beginPres, (IMP*)&orig_cc_beginPres);
    hook_m(ccCls, "_shouldShowGrabberOnFirstSwipe", (IMP)hooked_shouldShowGrabber, (IMP*)&orig_shouldShowGrabber);

    // 2. Round 100% of app icons (all SBIconImageView lifecycle methods + immediate & delayed sweeps)
    Class iconImgCls = G.objc_getClass("SBIconImageView");
    hook_m(iconImgCls, "setIcon:location:animated:", (IMP)hooked_icon_setIcon, (IMP*)&orig_icon_setIcon);
    hook_m(iconImgCls, "updateImageAnimated:", (IMP)hooked_icon_updateImg, (IMP*)&orig_icon_updateImg);
    hook_m(iconImgCls, "didMoveToWindow", (IMP)hooked_icon_didMove, (IMP*)&orig_icon_didMove);
    hook_m(iconImgCls, "layoutSubviews", (IMP)hooked_icon_layout, (IMP*)&orig_icon_layout);

    // 3. Dynamic Island & corner-safe status bar
    hook_m(G.objc_getClass("UIStatusBarForegroundView"), "setFrame:", (IMP)hooked_sb_fg_setFrame, (IMP*)&orig_sb_fg_setFrame);
    hook_m(G.objc_getClass("UIStatusBarWindow"), "setFrame:", (IMP)hooked_sb_win_setFrame, (IMP*)&orig_sb_win_setFrame);

    // Reposition existing UIStatusBarWindow below Dynamic Island immediately
    Class appCls2 = G.objc_getClass("UIApplication");
    if (appCls2) {
        id app = msg0((id)appCls2, "sharedApplication");
        id wins = app ? msg0(app, "windows") : NULL;
        NSUInteger cnt = wins ? (NSUInteger)msg0_int(wins, "count") : 0;
        for (NSUInteger i = 0; i < cnt; i++) {
            id w = ((id (*)(id, SEL, NSUInteger))G.msgSend)(wins, G.sel_registerName("objectAtIndex:"), i);
            if (!w || !G.object_getClassName) continue;
            const char* cn = G.object_getClassName(w);
            if (cn && strcmp(cn, "UIStatusBarWindow") == 0 && H > 750.0) {
                CGRect wf = msg0_rect(w, "frame");
                wf.origin.y = 46.0;
                msg1_v_rect(w, "setFrame:", wf);
            }
        }
    }

    // 4. Iconic iOS 8 Wallpaper (100.MountainStars@2x~iphone.png) inside SBWallpaperWindow
    Class imgCls = G.objc_getClass("UIImage");
    Class imgViewCls = G.objc_getClass("UIImageView");
    if (imgCls && imgViewCls && appCls2) {
        id app = msg0((id)appCls2, "sharedApplication");
        id wins = app ? msg0(app, "windows") : NULL;
        NSUInteger cnt = wins ? (NSUInteger)msg0_int(wins, "count") : 0;
        id wpImg = msg1_id((id)imgCls, "imageWithContentsOfFile:",
                           nsstring("/Library/Wallpaper/iPhone/100.MountainStars@2x~iphone.png"));
        if (wpImg) {
            id targetWin = NULL;
            for (NSUInteger i = 0; i < cnt; i++) {
                id w = ((id (*)(id, SEL, NSUInteger))G.msgSend)(wins, G.sel_registerName("objectAtIndex:"), i);
                if (!w || !G.object_getClassName) continue;
                const char* cn = G.object_getClassName(w);
                if (cn && (strcmp(cn, "SBWallpaperWindow") == 0 || strcmp(cn, "_SBWallpaperWindow") == 0)) {
                    targetWin = w;
                    break;
                }
            }
            if (!targetWin) {
                g_wallWindow = msg1_rect(msg0((id)winCls, "alloc"), "initWithFrame:", bounds);
                msg1_v_f(g_wallWindow, "setWindowLevel:", -1.5);
                msg1_v_bool(g_wallWindow, "setUserInteractionEnabled:", NO);
                msg1_v_bool(g_wallWindow, "setHidden:", NO);
                targetWin = g_wallWindow;
            }
            id iv = msg1_rect(msg0((id)imgViewCls, "alloc"), "initWithFrame:", bounds);
            msg1_v_id(iv, "setImage:", wpImg);
            msg1_v_int(iv, "setContentMode:", 2 /* UIViewContentModeScaleAspectFill */);
            msg1_v_int(iv, "setAutoresizingMask:", 18 /* FlexibleWidth | FlexibleHeight */);
            msg1_v_bool(iv, "setClipsToBounds:", YES);
            msg1_v_bool(iv, "setUserInteractionEnabled:", NO);
            msg1_v_id(targetWin, "addSubview:", iv);
        }
    }

    // Immediate + delayed icon rounding sweeps
    sweep_all_icons_on_main(NULL);
    if (G.dispatch_after_f && G.dispatch_time && G.main_q) {
        G.dispatch_after_f(G.dispatch_time(0, 2000000000LL), G.main_q, NULL, sweep_all_icons_on_main);
        G.dispatch_after_f(G.dispatch_time(0, 5000000000LL), G.main_q, NULL, sweep_all_icons_on_main);
    }

    // 5. Gesture handler target
    Class hCls = G.objc_allocateClassPair(nsObjCls, "GreenishGestureHandler", 0);
    if (hCls) {
        G.class_addMethod(hCls, G.sel_registerName("handleHomePan:"), (IMP)on_home_pan, "v@:@");
        G.class_addMethod(hCls, G.sel_registerName("handleCCPan:"), (IMP)on_cc_pan, "v@:@");
        G.class_addMethod(hCls, G.sel_registerName("handleNCPan:"), (IMP)on_nc_pan, "v@:@");
        G.objc_registerClassPair(hCls);
        g_handler = msg0(msg0((id)hCls, "alloc"), "init");
    }
    if (!g_handler) return;

    // 6. Bottom Home Indicator window (bottom 38pt, pill cleanly above bottom corners)
    CGFloat barZoneH = 38.0;
    CGRect homeWinRect = {{0.0, H - barZoneH}, {W, barZoneH}};
    g_homeWindow = msg1_rect(msg0((id)winCls, "alloc"), "initWithFrame:", homeWinRect);
    msg1_v_f(g_homeWindow, "setWindowLevel:", 2050.0);
    msg1_v_id(g_homeWindow, "setBackgroundColor:", color_rgba(0.0, 0.0, 0.0, 0.0));
    msg1_v_bool(g_homeWindow, "setOpaque:", NO);
    msg1_v_bool(g_homeWindow, "setHidden:", NO);

    CGFloat pillW = W * 0.34;
    if (pillW < 110.0) pillW = 110.0;
    if (pillW > 148.0) pillW = 148.0;
    CGFloat pillH = 5.0;
    g_pillRestFrame = (CGRect){{(W - pillW) * 0.5, barZoneH - pillH - 9.0}, {pillW, pillH}};
    g_pillView = msg1_rect(msg0((id)viewCls, "alloc"), "initWithFrame:", g_pillRestFrame);
    msg1_v_id(g_pillView, "setBackgroundColor:", color_rgba(1.0, 1.0, 1.0, 0.88));
    id layer = msg0(g_pillView, "layer");
    if (layer) {
        msg1_v_f(layer, "setCornerRadius:", pillH * 0.5);
        id darkBorder = msg0(color_rgba(0.0, 0.0, 0.0, 0.22), "CGColor");
        if (darkBorder) msg1_v_id(layer, "setBorderColor:", darkBorder);
        msg1_v_f(layer, "setBorderWidth:", 0.5);
        id shadowCol = msg0(color_rgba(0.0, 0.0, 0.0, 0.45), "CGColor");
        if (shadowCol) msg1_v_id(layer, "setShadowColor:", shadowCol);
        ((void (*)(id, SEL, float))G.msgSend)(layer, G.sel_registerName("setShadowOpacity:"), 0.45f);
        msg1_v_f(layer, "setShadowRadius:", 2.0);
    }
    msg1_v_id(g_homeWindow, "addSubview:", g_pillView);

    id homePan = msg2_id_sel(msg0((id)panCls, "alloc"), "initWithTarget:action:",
                             g_handler, G.sel_registerName("handleHomePan:"));
    msg1_v_id(g_homeWindow, "addGestureRecognizer:", homePan);

    // 7. Top-right Control Center swipe-down zone (below Dynamic Island: y = 44..94pt)
    CGFloat topY = H > 750.0 ? 44.0 : 0.0;
    CGFloat zoneH = 50.0;
    CGFloat ccW = W * 0.42;
    CGRect ccWinRect = {{W - ccW, topY}, {ccW, zoneH}};
    g_ccWindow = msg1_rect(msg0((id)winCls, "alloc"), "initWithFrame:", ccWinRect);
    msg1_v_f(g_ccWindow, "setWindowLevel:", 2050.0);
    msg1_v_id(g_ccWindow, "setBackgroundColor:", color_rgba(0.0, 0.0, 0.0, 0.0));
    msg1_v_bool(g_ccWindow, "setOpaque:", NO);
    msg1_v_bool(g_ccWindow, "setHidden:", NO);
    id ccPan = msg2_id_sel(msg0((id)panCls, "alloc"), "initWithTarget:action:",
                           g_handler, G.sel_registerName("handleCCPan:"));
    msg1_v_id(g_ccWindow, "addGestureRecognizer:", ccPan);

    // 8. Top-left Notification Center swipe-down zone (below Dynamic Island: y = 44..94pt)
    CGFloat ncW = W * 0.45;
    CGRect ncWinRect = {{0.0, topY}, {ncW, zoneH}};
    g_ncWindow = msg1_rect(msg0((id)winCls, "alloc"), "initWithFrame:", ncWinRect);
    msg1_v_f(g_ncWindow, "setWindowLevel:", 2050.0);
    msg1_v_id(g_ncWindow, "setBackgroundColor:", color_rgba(0.0, 0.0, 0.0, 0.0));
    msg1_v_bool(g_ncWindow, "setOpaque:", NO);
    msg1_v_bool(g_ncWindow, "setHidden:", NO);
    id ncPan = msg2_id_sel(msg0((id)panCls, "alloc"), "initWithTarget:action:",
                           g_handler, G.sel_registerName("handleNCPan:"));
    msg1_v_id(g_ncWindow, "addGestureRecognizer:", ncPan);

    glog("[greenish_ui] native iOS 8 gesture bar + rounded icons + Dynamic Island safe zones installed!\n");
}

static void* init_thread(void* arg) {
    (void)arg;
    void* objc = dlopen("/usr/lib/libobjc.A.dylib", 1);
    void* sys = dlopen("/usr/lib/libSystem.B.dylib", 1);
    if (!objc || !sys) return NULL;

    *(void**)&G.objc_getClass = dlsym(objc, "objc_getClass");
    *(void**)&G.object_getClassName = dlsym(objc, "object_getClassName");
    *(void**)&G.objc_allocateClassPair = dlsym(objc, "objc_allocateClassPair");
    *(void**)&G.objc_registerClassPair = dlsym(objc, "objc_registerClassPair");
    *(void**)&G.class_addMethod = dlsym(objc, "class_addMethod");
    *(void**)&G.sel_registerName = dlsym(objc, "sel_registerName");
    *(void**)&G.class_getInstanceMethod = dlsym(objc, "class_getInstanceMethod");
    *(void**)&G.method_setImplementation = dlsym(objc, "method_setImplementation");
    G.msgSend = dlsym(objc, "objc_msgSend");
    G.main_q = dlsym(sys, "_dispatch_main_q");
    *(void**)&G.dispatch_async_f = dlsym(sys, "dispatch_async_f");
    *(void**)&G.dispatch_after_f = dlsym(sys, "dispatch_after_f");
    *(void**)&G.dispatch_time = dlsym(sys, "dispatch_time");

    if (!G.objc_getClass || !G.msgSend || !G.dispatch_async_f || !G.main_q) return NULL;

    for (int i = 0; i < 120; i++) {
        usleep(500000);
        Class appCls = G.objc_getClass("UIApplication");
        Class sbuiCls = G.objc_getClass("SBUIController");
        if (appCls && sbuiCls) {
            id app = msg0((id)appCls, "sharedApplication");
            id sbui = msg0((id)sbuiCls, "sharedInstanceIfExists");
            if (app && sbui) {
                usleep(500000);
                G.dispatch_async_f(G.main_q, NULL, setup_gesture_bar_on_main);
                return NULL;
            }
        }
    }
    return NULL;
}

__attribute__((constructor))
static void greenish_ui_init(void) {
    const char* prog = getprogname();
    if (!prog || strcmp(prog, "SpringBoard") != 0) return;
    void* tid = NULL;
    pthread_create(&tid, NULL, init_thread, NULL);
}
