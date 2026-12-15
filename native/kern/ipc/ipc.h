// Mach IPC core: ports, rights, port sets, per-task name spaces, messages.
//
// Own implementation (not XNU's osfmk/ipc): XNU's code is tied to zalloc, waitqs, turnstiles,
// continuations and vm_map_copy, which darlingserver has to shim heavily. Here a port is a
// refcounted host object, a name space is a map, and blocking is a condition variable.
//
// Locking: every function in this file expects the caller to hold Ipc::mu (the kernel IPC
// lock). Blocking receives wait on Ipc::cv, which drops the lock.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "kern/ipc/wait.h"
#include <unordered_map>
#include <vector>

namespace kern {
struct Task; struct Thread; class Kernel;
// Trace switch: on for everything (--trace), or only for guest threads of tasks whose exe path
// contains IOSUSER_TRACE_EXE (one daemon traced at near full speed). Reads like a bool.
struct TraceFlag {
    bool all = false;
    TraceFlag(bool b = false) : all(b) {}
    TraceFlag& operator=(bool b) { all = b; return *this; }
    operator bool() const;
};
}

namespace kern::ipc {

// mach/message.h dispositions and carried right types.
enum : uint8_t {
    MOVE_RECEIVE = 16, MOVE_SEND = 17, MOVE_SEND_ONCE = 18, COPY_SEND = 19, MAKE_SEND = 20, MAKE_SEND_ONCE = 21,
    PORT_RECEIVE = 16, PORT_SEND = 17, PORT_SEND_ONCE = 18,
};
// mach/port.h type bits.
enum : uint32_t {
    TYPE_SEND = 1u << 16, TYPE_RECEIVE = 1u << 17, TYPE_SEND_ONCE = 1u << 18, TYPE_PORT_SET = 1u << 19,
    TYPE_DEAD_NAME = 1u << 20, TYPE_DNREQUEST = 0x80000000u,
};
// Right selectors for mach_port_allocate / mod_refs / get_refs.
enum : uint32_t { RIGHT_SEND = 0, RIGHT_RECEIVE = 1, RIGHT_SEND_ONCE = 2, RIGHT_PORT_SET = 3, RIGHT_DEAD_NAME = 4 };

constexpr uint32_t NAME_NULL = 0, NAME_DEAD = 0xffffffffu;

// kern_return_t / mach_msg_return_t values used here.
enum : int32_t {
    KERN_SUCCESS = 0, KERN_INVALID_ADDRESS = 1, KERN_NO_SPACE = 3, KERN_INVALID_ARGUMENT = 4, KERN_FAILURE = 5,
    KERN_INVALID_NAME = 15, KERN_INVALID_TASK = 16, KERN_INVALID_RIGHT = 17, KERN_INVALID_VALUE = 18,
    KERN_UREFS_OVERFLOW = 19, KERN_INVALID_CAPABILITY = 20, KERN_NAME_EXISTS = 13, KERN_ABORTED = 14,
    KERN_NOT_SUPPORTED = 46, KERN_RIGHT_EXISTS_COMPAT = 23, KERN_ALREADY_IN_SET_COMPAT = 11, KERN_OPERATION_TIMED_OUT = 49, KERN_NOT_IN_SET = 12,
    MIG_BAD_ID = -303, MIG_BAD_ARGUMENTS = -304,
    SEND_INVALID_DATA = 0x10000002, SEND_INVALID_DEST = 0x10000003, SEND_TIMED_OUT = 0x10000004,
    SEND_INTERRUPTED = 0x10000007, SEND_MSG_TOO_SMALL = 0x10000008, SEND_INVALID_REPLY = 0x10000009,
    SEND_INVALID_RIGHT = 0x1000000a, SEND_INVALID_MEMORY = 0x1000000c, SEND_INVALID_TYPE = 0x1000000f,
    SEND_INVALID_HEADER = 0x10000010,
    RCV_INVALID_NAME = 0x10004002, RCV_TIMED_OUT = 0x10004003, RCV_TOO_LARGE = 0x10004004,
    RCV_INTERRUPTED = 0x10004005, RCV_PORT_CHANGED = 0x10004006, RCV_PORT_DIED = 0x10004009,
};

struct Port;
struct PortSet;
struct Message;
using PortRef = std::shared_ptr<Port>;

// Host-side server behind a kernel-object port (task, thread, host, semaphore, IOKit object,
// the bootstrap stand-in...). handle() runs synchronously on the sending guest thread with
// Ipc::mu held; it consumes the request and normally delivers a reply via Ipc::deliver().
struct KObject {
    virtual ~KObject() = default;
    virtual const char* kind() const = 0;
    virtual void handle(Kernel& k, Task& sender, std::unique_ptr<Message> msg) = 0;
};

struct Port {
    uint64_t serial = 0;
    std::shared_ptr<KObject> kobj;     // kernel object: messages go to kobj->handle()
    Task* receiver = nullptr;          // task holding the receive right (null: kobject or in transit)
    bool dead = false;
    std::deque<std::unique_ptr<Message>> queue;
    uint32_t qlimit = 5, seqno = 0, mscount = 0, srights = 0, sorights = 0;
    uint64_t context = 0;
    PortSet* pset = nullptr;           // first set holding the port (= sets.front(), or null)
    std::vector<PortSet*> sets;        // every set holding it: like xnu, a port may be in several
                                       // sets (CFRunLoop adds a common-modes source to each mode's set)
    PortRef nsrequest;                // no-senders notification (send-once right)
    PortRef pdrequest;                // port-destroyed notification (send-once right): when the
                                      // receive right is destroyed it goes back in a notification
    uint32_t nsrequest_sync = 0;
    std::string label;                 // debug name ("bootstrap", "task", "reply"...)
    std::string reply_target;          // debug: last dest sent to with this port as reply
    std::function<void()> on_destroy;  // e.g. mk_timer cleanup
};

struct PortSet {
    std::vector<Port*> members;
};
inline void port_set_leave(Port* p, PortSet* s) {
    auto& m = s->members;
    m.erase(std::remove(m.begin(), m.end(), p), m.end());
    p->sets.erase(std::remove(p->sets.begin(), p->sets.end(), s), p->sets.end());
    p->pset = p->sets.empty() ? nullptr : p->sets.front();
}
inline void port_set_leave_all(Port* p) {
    while (!p->sets.empty()) port_set_leave(p, p->sets.back());
}
inline void port_set_join(Port* p, PortSet* s) {
    if (std::find(p->sets.begin(), p->sets.end(), s) != p->sets.end()) return;
    s->members.push_back(p);
    p->sets.push_back(s);
    p->pset = p->sets.front();
}

// A right travelling in a message (kernel form).
struct Right {
    PortRef port;           // null = MACH_PORT_NULL
    uint8_t type = 0;       // PORT_RECEIVE / PORT_SEND / PORT_SEND_ONCE; 0 with null port
    bool dead = false;      // MACH_PORT_DEAD
    explicit operator bool() const { return port != nullptr; }
};

struct Desc {
    uint8_t type = 0;       // 0 port, 1 OOL, 2 OOL ports, 3 OOL volatile
    uint32_t off = 0;       // offset of the 12-byte descriptor in Message::data
    Right right;            // port descriptor
    std::vector<uint8_t> ool;
    std::vector<Right> ports;
    uint8_t ports_type = 0; // carried type of each OOL port
};

struct Message {
    uint32_t bits = 0;      // MACH_MSGH_BITS_COMPLEX + whatever; port types are in dest/reply
    int32_t id = 0;
    std::vector<uint8_t> data;   // whole message (header + body), size = msgh_size
    Right dest, reply;
    std::vector<Desc> descs;
    int32_t sender_pid = 0;
    uint32_t sender_uid = 0, sender_euid = 0, sender_gid = 0, sender_egid = 0;   // sender credentials for the receive trailer (security + audit token); 0 = kernel
    uint32_t u32(size_t off) const { uint32_t v = 0; if (off + 4 <= data.size()) memcpy(&v, data.data() + off, 4); return v; }
    bool complex() const { return bits & 0x80000000u; }
};

struct Entry {
    PortRef port;                       // receive / send / send-once / dead name
    std::shared_ptr<PortSet> pset;      // port set
    uint32_t type = 0;                  // TYPE_* bits
    uint32_t urefs = 0;                 // send or dead-name user refs
    PortRef dnrequest;                  // dead-name notification (send-once right)
};

// Per-task port name space.
struct Space {
    std::map<uint32_t, Entry> names;
    std::unordered_map<Port*, uint32_t> rev;   // port -> name holding send and/or receive right
    uint32_t next_index = 1;
    uint32_t alloc_name();
    Entry* find(uint32_t name) { auto it = names.find(name); return it == names.end() ? nullptr : &it->second; }
};

// The kernel IPC state for all tasks.
class Ipc {
public:
    explicit Ipc(Kernel& k) : k_(k) {}
    std::mutex mu;
    WaitHub cv;   // broadcast (notify_all) plus keyed wakeups (notify_key), see wait.h

    PortRef new_port(const char* label, std::shared_ptr<KObject> kobj = nullptr);

    // Name space operations (task-relative). Return KERN_* codes.
    uint32_t insert(Task& t, Right r);                    // install a carried right, returns its name
    int32_t copyin(Task& t, uint32_t name, uint8_t disp, Right& out);
    // Drop a carried right. A send-once right destroyed unused (`used` false) sends
    // MACH_NOTIFY_SEND_ONCE to its port, like xnu: a MIG client waiting on that reply port then
    // gets MIG_SERVER_DIED instead of hanging. `used`: the right was consumed by delivery.
    void release(Right& r, bool used = false);
    void destroy_port(const PortRef& p);                  // receive right destroyed
    void drop_entry(Task& t, uint32_t name);              // remove the name entirely (mach_port_destroy)
    int32_t mod_refs(Task& t, uint32_t name, uint32_t right, int32_t delta);
    int32_t allocate(Task& t, uint32_t right, uint32_t& name, uint32_t want = 0);

    // Messages.
    // lk (Ipc::mu, held): lets a send to a full port wait for room (MACH_SEND_TIMEOUT honoured).
    int32_t send(Task& t, uint32_t msg_addr, uint32_t option, uint32_t send_size, uint32_t timeout, std::unique_lock<std::mutex>* lk = nullptr);
    int32_t receive(Task& t, uint32_t msg_addr, uint32_t option, uint32_t rcv_size, uint32_t rcv_name, uint32_t timeout,
                    std::unique_lock<std::mutex>& lk);
    void deliver(std::unique_ptr<Message> m);             // to m->dest (kobject or queue)
    void destroy_message(std::unique_ptr<Message> m);
    // Simple (non-complex) message from host code: no guest thread needed, callable from any
    // host thread (e.g. a vsync thread posting IOKit async notifications). Takes mu itself.
    // `dest` gets a copy of the right (dest_type PORT_SEND or PORT_SEND_ONCE); `body` follows
    // the 24-byte header. Returns false if the port is null or dead.
    bool send_from_host(const PortRef& dest, uint32_t dest_type, int32_t msgh_id, const void* body, size_t n);
    // Darwin notify_post from host code (a kernel extension posting, e.g. AppleKeyStore's
    // com.apple.mobile.keybagd.lock_status): libnotify's _notify_server_post_4 simpleroutine to notifyd.
    // notifyd's server port is learnt from the first notify_ipc request any task sends it. Returns
    // false until then. Takes mu itself.
    bool notify_post(const char* name);
    bool notify_post_held(const char* name);   // same, Ipc::mu already held (e.g. in a user client method)
    std::weak_ptr<Port> notifyd;   // notifyd's server port (see notify_post)

    // Notifications.
    void notify_no_senders(Port& p);
    void send_dead_name(PortRef notify, uint32_t name, int msgid = 72);   // 66 = MACH_NOTIFY_SEND_POSSIBLE (same body)
    void send_port_deleted(PortRef notify, uint32_t name);      // MACH_NOTIFY_PORT_DELETED (65)
    void send_send_once(PortRef port);                          // MACH_NOTIFY_SEND_ONCE (71)
    void send_port_destroyed(PortRef notify, PortRef port);     // MACH_NOTIFY_PORT_DESTROYED (69)

    uint64_t serial = 0;
    TraceFlag trace;
    // kqueue wakeup hook (called with mu held): a message was queued on `port` (receive right in port->receiver's
    // space), or nullptr: something else (a task exiting, ...), so every kqueue is looked at.
    std::function<void(Port*)> on_enqueue;

private:
    Port* pick(Task& t, uint32_t rcv_name, int32_t& err);
    int32_t copyout(Task& t, Message& m, uint32_t msg_addr, uint32_t rcv_size, uint32_t option, Port* from);
    Kernel& k_;
};

}  // namespace kern::ipc
