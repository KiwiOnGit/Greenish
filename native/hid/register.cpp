// Glue into the iokit server. Built only into the main ios-user target (needs kern/iokit/registry.cpp).
#include <string>

#include "hid.h"
#include "profile/profile.h"

#include <cstdlib>

namespace hid {

// Registry properties per CONTRACTS.md section 2. IOHIDEventSystem matches
// {IOProviderClass=IOService, IOPropertyMatch={HIDServiceSupport=true}}; the class only picks our factory.
static std::string props(int page, int usage, const char* product, bool display = false) {
    auto num = [](int v) { return "<integer size=\"32\">" + std::to_string(v) + "</integer>"; };
    std::string x = "<dict>";
    x += "<key>HIDServiceSupport</key><true/>";
    x += "<key>IOCFPlugInTypes</key><dict><key>0516B563-B15B-11DA-96EB-0014519758EF</key>"
         "<string>IOHIDFamily.kext/PlugIns/IOHIDLib.plugin</string></dict>";
    x += "<key>PrimaryUsagePage</key>" + num(page);
    x += "<key>PrimaryUsage</key>" + num(usage);
    x += "<key>DeviceUsagePairs</key><array><dict><key>DeviceUsagePage</key>" + num(page) +
         "<key>DeviceUsage</key>" + num(usage) + "</dict></array>";
    x += "<key>Transport</key><string>SPI</string>";
    x += "<key>Manufacturer</key><string>Apple</string>";
    x += std::string("<key>Product</key><string>") + product + "</string>";
    x += "<key>SerialNumber</key><string></string>";
    for (const char* k : {"VendorID", "ProductID", "VersionNumber", "CountryCode", "LocationID"})
        x += std::string("<key>") + k + "</key>" + num(0);
    // iOS 7 backboardd asks every service for Built-In / DisplayIntegrated (IOHIDEventService::start sets them on
    // hardware); iOS 6 never does, so its registry stays as it was.
    if (atoi(profile::os().version) >= 7) {
        x += "<key>Built-In</key><true/>";
        if (display) x += "<key>DisplayIntegrated</key><true/>";
    }
    x += "</dict>";
    return x;
}

void registerUserClients(std::shared_ptr<Hid> h, bool sensors, bool compass) {
    using kern::iokit::register_user_client;
    using kern::iokit::register_service;
    // iOS 13 backboardd (0x10008dc40) routes PrimaryUsage 0x0c to BKTouchPadManager (trackpad) and requires
    // PrimaryUsage 0x04 (kHIDUsage_Dig_TouchScreen) + Built-In=true for the built-in touchscreen.
    const int touch_usage = atoi(profile::os().version) >= 13 ? 0x04 : 0x0c;
    register_service(kTouchscreenClass, {kTouchscreenClass, "IOHIDEventService"}, props(0x0d, touch_usage, "Multitouch", true));
    register_service(kButtonsClass, {kButtonsClass, "IOHIDEventService"}, props(0x0c, 0x01, "Buttons"));
    register_user_client(kTouchscreenClass, [h](const std::string&, uint32_t) { return makeTouchscreenClient(h); });
    register_user_client(kButtonsClass, [h](const std::string&, uint32_t) { return makeButtonsClient(h); });
    if (sensors) {   // iOS 4+ (SENSORS-PLAN.md); events come from Hid::motion
        register_service(kAccelClass, {kAccelClass, "IOHIDEventService"}, props(0xff00, 3, "Accelerometer"));
        register_service(kGyroClass, {kGyroClass, "IOHIDEventService"}, props(0xff00, 9, "Gyro"));
        register_user_client(kAccelClass, [h](const std::string&, uint32_t) { return makeSensorClient(h, Sensor::Accel); });
        register_user_client(kGyroClass, [h](const std::string&, uint32_t) { return makeSensorClient(h, Sensor::Gyro); });
    }
    if (compass) {   // iOS 6 locationd: CLMagnetometer (0xFF00/10, event type 21), heading for Maps and Compass
        register_service(kCompassClass, {kCompassClass, "IOHIDEventService"}, props(0xff00, 10, "Compass"));
        register_user_client(kCompassClass, [h](const std::string&, uint32_t) { return makeSensorClient(h, Sensor::Compass); });
    }
    // Touch ID: MobileGestalt's Mesa answer (key "askfjhasfk", which Settings' PSSupportsMesa asks) is whether the
    // event system has a service with DeviceUsagePage 0x20 (sensor) / DeviceUsage 0x10 (biometric), libMobileGestalt 11D257.
    if (profile::dev().touch_id) {
        register_service(kMesaClass, {kMesaClass, "IOHIDEventService"}, props(0x20, 0x10, "Mesa"));
        register_user_client(kMesaClass, [h](const std::string&, uint32_t) { return makeMesaClient(h); });
    }
}

}  // namespace hid
