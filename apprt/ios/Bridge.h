// Swift bridging header: host-app and emulator C functions the SwiftUI layer (ui/Sources, Bridge.swift) calls.
#import <UIKit/UIKit.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

UIView* purplish_make_screen_view(void);        // native/host/display_ios.mm
void purplish_button(int b, bool down);         // 0 home, 1 power, 2 vol+, 3 vol-, 4 ringer (true = ring), 5 Home press with no finger (Touch ID)
void purplish_touch_id_known(bool known);   // Touch ID: the finger on the sensor is an enrolled one (native/bio/mesa.h)
void purplish_set_upscale(int mode, float stops); // native/host/upscale.mm: 0 smooth, 1 FSR; stops 0 = sharpest
uint64_t purplish_frames_presented(void);
uint64_t purplish_gl_frames(void);              // native/host/display_*.mm: guest GL frames presented (Show FPS)
bool purplish_frame_lit(void);                  // native/host/display_ios.mm: first non-black frame presented
CGImageRef purplish_copy_frame_image(void) CF_RETURNS_RETAINED; // latest frame (3D phone), NULL before a display
bool purplish_frame_to_texture(void* tex, uint64_t* serial); // latest frame into an id<MTLTexture> (BGRA8, frame size) if newer
bool purplish_frame_size(int* w, int* h);       // guest screen size in pixels; false before a display
void purplish_set_screen_shown(bool on);        // false: 2D screen view hidden under the 3D phone, not drawn
bool purplish_package_dir(const char* profile, char* buf, int n);   // a profile's iOS package dir (may not exist)
int purplish_delete_package(const char* profile, bool user_only);   // another (not picked) iOS: user data or all; 1 = done
void purplish_touch(int phase, int x, int y);   // one finger, screen pixels: 0 began, 1 moved, 2 ended
typedef struct { uint64_t id; int32_t phase, x, y; } PurplishTouch;   // one finger; id stable while it is down
void purplish_touches(const PurplishTouch* t, int n);   // multitouch: the changed fingers of one event, one HID frame
int purplish_ui_poll(char* buf, size_t n);      // apprt/ios/main.mm: phase + last status line
void purplish_open_jit_helper(void);            // apprt/ios/main.mm: stikdebug://enable-jit
void purplish_builtin_jit_done(bool ok, const char* msg); // apprt/ios/main.mm: built-in StikJIT result (BuiltInJIT.swift)
void purplish_builtin_jit_log(const char* msg);           // apprt/ios/main.mm: run.log line
void purplish_rootfs_build(void);              // apprt/ios/main.mm: build the iOS package (phase 6 = waiting for this)
double purplish_rootfs_progress(void);          // 0...1 while phase 7 (building) and phase 8 (first boot)
int purplish_erase_device(void);                // deletes the downloaded iOS (asks to download it again); 1 = iOS powers off first
int purplish_erase_ios(void);                   // apprt/ios/main.mm: fresh iOS overlay, never boots; 1 = iOS powers off now
int purplish_shut_down(bool force);            // Menu > Shut Down (iOS shuts down itself) / Force Shut Down (host ends it); 1 = asked
bool purplish_set_profile(const char* profile);  // apprt/ios/main.mm: device picked (ios6.1.3:n41ap), before boot only
void purplish_start(void);                      // apprt/ios/main.mm: boot iOS (phase 5 = waiting for this)
bool purplish_install_ipa(const char* path);    // apprt/ios/main.mm: queue an IPA (moved from path) for guest installd
bool purplish_install_refusal(char* buf, size_t n); // why the last purplish_install_ipa said no (false: no reason)
void purplish_jailbreak(void);                  // apprt/ios/main.mm: Settings > Jailbreak (Cydia bootstrap into the overlay)
int purplish_jailbreak_poll(double* progress, char* buf, size_t n);   // -1 failed (buf = why), 0 no, 1 downloading, 2 pending, 3 installing, 4 done
void purplish_safe_mode(void);                 // Settings > Restart in Safe Mode: Substrate loads no tweaks in SpringBoard at the next start
bool purplish_safe_mode_pending(void);         // queued, iOS not started since
int purplish_install_poll(char* buf, size_t n);// IPAs waiting; buf = guest status line (state\tpercent\tfile\tdetail)
void purplish_pcache_set_enabled(bool on);      // apprt/ios/main.mm: precompiled system code (iOS 8+) on/off from the next start
int64_t purplish_pcache_info(int* state);       // bytes on disk; state 0 none, 1 ready, 2 recording now
void purplish_pcache_reset(void);               // deletes it (a recording stops); the next start records it again
void greenish_set_screen(uint32_t w, uint32_t h, uint32_t scale, uint32_t ppi); // native host screen resolution
void greenish_trigger_control_center(void);     // top-right gesture -> open iOS 8 Control Center
