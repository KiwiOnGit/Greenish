// Per-connection IOUserClient handlers. The iokit MIG server (registry.cpp) unpacks
// io_connect_method / io_connect_map_memory messages and calls these; handlers never see MIG.
// Display clients (AppleCLCD, IOCoreSurfaceRoot) are plugged in by registering a factory
// for the service class (the gfx/ module provides the real ones; stubs live in registry.cpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef IOS_USER_SOFT_MMU
namespace mem { class MemObject; }
#endif

namespace kern::iokit {

struct Value;

constexpr int kIOReturnSuccess = 0;
constexpr int kIOReturnUnsupported = (int)0xe00002c7;

// What a handler may do to the guest that opened it.
struct UserClientHost {
    std::function<bool(uint32_t addr, void* dst, size_t n)> read;         // guest memory
    std::function<bool(uint32_t addr, const void* src, size_t n)> write;
    std::function<uint32_t(uint32_t size)> map_anywhere;                  // new zeroed guest pages, returns address
    // Map existing host memory (16K aligned, e.g. an IOSurface store) into the task, shared, not
    // copied. Returns the guest address (0 on failure). The same host memory may be mapped into
    // several tasks. unmap_shared drops one task's view.
    std::function<uint32_t(void* host_ptr, uint32_t size)> map_shared;
    std::function<void(uint32_t addr, uint32_t size)> unmap_shared;
#ifdef IOS_USER_SOFT_MMU
    // ios-web: map_shared for a MemObject (contiguous frames), shared, not copied. Returns the guest address or 0.
    std::function<uint32_t(const std::shared_ptr<mem::MemObject>& obj, uint32_t size)> map_object;
#endif
    // Simple Mach message (24-byte header + body, msgh_id) to the port that
    // io_connect_set_notification_port gave for `port_type`. Never blocks and takes no lock the
    // caller could hold: the message is queued to the iokit sender thread, which drops it when the
    // port's queue is at its limit (MACH_SEND_TIMEOUT 0). Callable from any thread, also after the
    // connection is gone (then it does nothing). A port that was never set: dropped.
    std::function<void(uint32_t port_type, int32_t msgh_id, const void* body, size_t n)> send_async;
    // The opening task is 64-bit (kern/abi64.h): guest addresses handed back in structs are va = offset + 4 GB.
    bool is64 = false;
    // Set one registry property of the opened service (value as IOCFSerialize XML). Takes
    // Ipc::mu, so never call it from inside a handler call (externalMethod etc. hold it).
    std::function<void(const std::string& key, const std::string& value_xml)> set_property;
    // The same, for use inside a handler call (Ipc::mu already held by the caller).
    std::function<void(const std::string& key, const std::string& value_xml)> set_property_held;
    // A registry property of the opened service, else of its provider (parent); null when neither has it.
    // Inside a handler call only (Ipc::mu held). The value stays valid until the property is next set.
    std::function<const Value*(const std::string& key)> get_property_held;
    // IOService::messageClients on the opened service: an IOGeneralInterest notification (IOServiceAddInterestNotification)
    // with msg_type and n bytes of argument data (0: a zero argument word; at most 64 bytes). send_interest takes
    // Ipc::mu (any thread outside a handler call); send_interest_held is for use inside a handler call.
    std::function<void(uint32_t msg_type, const void* arg, size_t n)> send_interest;
    std::function<void(uint32_t msg_type, const void* arg, size_t n)> send_interest_held;
    // Tagged Mach ports for cross-process IOSurface sharing (sel 35 CreateMachPort / sel 34 LookupFromMachPort; Ipc::mu held).
    // `hold` (if non-null) is kept alive on the Mach port's KObject until the port is destroyed.
    std::function<uint32_t(uint32_t tag, std::shared_ptr<void> hold)> make_tag_port_held;
    std::function<uint32_t(uint32_t port_name)> lookup_tag_port_held;
};

struct UserClient {
    virtual ~UserClient() = default;
    virtual int externalMethod(uint32_t selector, const uint64_t* scalarIn, uint32_t nScalarIn, const void* structIn,
                               size_t structInSize, uint64_t* scalarOut, uint32_t* nScalarOut, void* structOut,
                               size_t* structOutSize) = 0;
    // Map memory type `type` into the guest: set *addr (guest address) and *size.
    virtual int mapMemory(uint32_t type, uint32_t* addr, uint32_t* size) { return kIOReturnUnsupported; }
    virtual void setNotificationPort(uint32_t type) {}
    // With the client's reference word (IOConnectSetNotificationPort's last argument, e.g. the
    // IOAudio2 HAL's device object, which its notifications must carry back). Default: drop it.
    virtual void setNotificationPort(uint32_t type, uint32_t reference) { setNotificationPort(type); }
    // iokit_user_client_trap (Mach trap -100, IOConnectTrap0-6): index and its six arguments. Ipc::mu held.
    virtual int trap(uint32_t index, const uint32_t* args) { return kIOReturnUnsupported; }
    UserClientHost* host = nullptr;
    // The task making the current externalMethod call: `host` when it is the task that opened the connection;
    // another task's host when the connection's port was handed on (IOSurfaceCreateMachPort ->
    // IOSurfaceLookupFromMachPort): methods run in the caller's context, as on XNU. Set only during a call.
    UserClientHost* caller = nullptr;
    // A caller host built for another task is being dropped (connection closed or the task's address space gone).
    virtual void hostGone(UserClientHost*) {}
};

// Extra registry services published by modules (registered before Registry::load_device_tree).
// Each becomes a child of the platform entry with the given class chain (most derived first;
// IOService/IORegistryEntry/OSObject are appended) and properties as IOCFSerialize XML <dict>.
// Drops every register_service() entry: a new run (host app device switch) registers its own device's set.
void clear_services();
// hidden_from: executable file names (e.g. "CommCenter") whose matching calls never find this service.
void register_service(const std::string& name, const std::vector<std::string>& classes, const std::string& props_xml,
                      const std::vector<std::string>& hidden_from = {});

// service class name -> factory(connect type). Later registrations win.
using UserClientFactory = std::function<std::unique_ptr<UserClient>(const std::string& service_class, uint32_t type)>;
void register_user_client(const std::string& service_class, UserClientFactory f);

// Mach trap -100 on an io_connect port's kernel object (null or another kind: kIOReturnBadArgument-like error).
int connect_trap(void* kobject, uint32_t index, const uint32_t* args);

}  // namespace kern::iokit
