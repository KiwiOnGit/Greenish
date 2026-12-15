#include "kern/ipc/ipc.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>

#include "kern/kernel.h"
#include "profile/profile.h"
#include "kern/task.h"

namespace kern::ipc {

namespace {
constexpr uint32_t kComplex = 0x80000000u;
constexpr uint32_t kRcvLarge = 0x4, kRcvTimeout = 0x100;
constexpr uint32_t kSendTooLarge = 0x1000000e, kRcvInvalidData = 0x10004008;
// xnu ipc_kmsg_max_body_space: IPC_KMSG_MAX_SPACE (64MB) * 3/4 - MAX_TRAILER_SIZE
constexpr size_t kMaxMsg = (64u << 20) * 3 / 4 - 68;
// MACH_MSG_TYPE_PORT_ANY_SEND: MOVE_SEND..MAKE_SEND_ONCE (not MOVE_RECEIVE)
constexpr bool any_send(uint32_t t) { return t >= MOVE_SEND && t <= MAKE_SEND_ONCE; }

uint32_t trailer_size(uint32_t option) {
    switch ((option >> 24) & 0xf) {
    case 0: return 8;
    case 1: return 12;
    case 2: return 20;
    case 3: return 52;   // audit
    case 4: return 60;   // context
    case 5: case 6: case 7: return 64;  // av
    default: return 68;  // labels
    }
}
void put32(std::vector<uint8_t>& d, size_t off, uint32_t v) { if (off + 4 <= d.size()) memcpy(d.data() + off, &v, 4); }

// Receive trailer (xnu ipc_kmsg_add_trailer) written at `at`; `from->seqno` is already past this message.
void write_trailer(Task& t, uint32_t at, const Message& m, const Port* from, uint32_t option) {
    uint32_t tsize = trailer_size(option);
    uint32_t tr[17] = {};
    tr[0] = 0;               // MACH_MSG_TRAILER_FORMAT_0
    tr[1] = tsize;
    tr[2] = from->seqno - 1; // seqno
    // security token: sender euid, egid (xnu ipc_kmsg_add_trailer). xpcd and other servers check these.
    tr[3] = m.sender_euid; tr[4] = m.sender_egid;
    // audit token: auid euid egid ruid rgid pid asid pidversion
    tr[5] = m.sender_euid; tr[6] = m.sender_euid; tr[7] = m.sender_egid; tr[8] = m.sender_uid; tr[9] = m.sender_gid;
    tr[10] = (uint32_t)m.sender_pid; tr[11] = 0; tr[12] = m.sender_pid ? (uint32_t)m.sender_pid + 1 : 0;
    memcpy(&tr[13], &from->context, 8);
    t.mem->write(at, tr, tsize);
}
}  // namespace

uint32_t Space::alloc_name() {
    for (;;) {
        uint32_t n = (next_index++ << 8) | 3;
        if (!names.count(n)) return n;
    }
}

PortRef Ipc::new_port(const char* label, std::shared_ptr<KObject> kobj) {
    auto p = std::make_shared<Port>();
    p->serial = ++serial;
    p->kobj = std::move(kobj);
    p->label = label ? label : "";
    return p;
}

static void erase_entry(Space& s, uint32_t name) {
    auto it = s.names.find(name);
    if (it == s.names.end()) return;
    if (it->second.port) {
        auto r = s.rev.find(it->second.port.get());
        if (r != s.rev.end() && r->second == name) s.rev.erase(r);
    }
    s.names.erase(it);
}

uint32_t Ipc::insert(Task& t, Right r) {
    if (!r.port) return r.dead ? NAME_DEAD : NAME_NULL;
    Port* p = r.port.get();
    Space& s = t.space;
    if (p->dead && r.type != PORT_RECEIVE) { release(r); return NAME_DEAD; }
    switch (r.type) {
    case PORT_SEND: {
        auto it = s.rev.find(p);
        if (it != s.rev.end()) {
            Entry& e = s.names[it->second];
            if (e.type & TYPE_SEND) { e.urefs++; p->srights--; }  // merge: the name already counts as one send right
            else { e.type |= TYPE_SEND; e.urefs = 1; }
            return it->second;
        }
        uint32_t n = s.alloc_name();
        Entry& e = s.names[n];
        e.port = r.port; e.type = TYPE_SEND; e.urefs = 1;
        s.rev[p] = n;
        return n;
    }
    case PORT_SEND_ONCE: {
        uint32_t n = s.alloc_name();
        Entry& e = s.names[n];
        e.port = r.port; e.type = TYPE_SEND_ONCE;
        return n;
    }
    case PORT_RECEIVE: {
        p->receiver = &t;
        auto it = s.rev.find(p);
        if (it != s.rev.end()) { s.names[it->second].type |= TYPE_RECEIVE; return it->second; }
        uint32_t n = s.alloc_name();
        Entry& e = s.names[n];
        e.port = r.port; e.type = TYPE_RECEIVE;
        s.rev[p] = n;
        return n;
    }
    }
    return NAME_NULL;
}

int32_t Ipc::copyin(Task& t, uint32_t name, uint8_t disp, Right& out) {
    out = Right{};
    if (name == NAME_NULL) return KERN_SUCCESS;
    if (name == NAME_DEAD) { out.dead = true; return KERN_SUCCESS; }
    Space& s = t.space;
    Entry* e = s.find(name);
    if (!e) return KERN_INVALID_NAME;
    if (e->type & TYPE_DEAD_NAME) {
        if (disp == MOVE_SEND || disp == COPY_SEND || disp == MOVE_SEND_ONCE) {
            out.dead = true;
            if (disp != COPY_SEND && --e->urefs == 0) erase_entry(s, name);
            return KERN_SUCCESS;
        }
        return KERN_INVALID_RIGHT;
    }
    PortRef p = e->port;
    switch (disp) {
    case MAKE_SEND:
        if (!(e->type & TYPE_RECEIVE)) return KERN_INVALID_RIGHT;
        p->mscount++; p->srights++;
        out = Right{p, PORT_SEND};
        return KERN_SUCCESS;
    case MAKE_SEND_ONCE:
        if (!(e->type & TYPE_RECEIVE)) return KERN_INVALID_RIGHT;
        p->sorights++;
        out = Right{p, PORT_SEND_ONCE};
        return KERN_SUCCESS;
    case COPY_SEND:
        if (!(e->type & TYPE_SEND)) return KERN_INVALID_RIGHT;
        p->srights++;
        out = Right{p, PORT_SEND};
        return KERN_SUCCESS;
    case MOVE_SEND:
        if (!(e->type & TYPE_SEND)) return KERN_INVALID_RIGHT;
        if (--e->urefs == 0) {
            e->type &= ~TYPE_SEND;
            if (!(e->type & ~TYPE_DNREQUEST)) {
                if (e->dnrequest) send_port_deleted(std::move(e->dnrequest), name);
                erase_entry(s, name);
            }
        } else {
            p->srights++;  // the name keeps its send right; the message carries a new one
        }
        out = Right{p, PORT_SEND};
        return KERN_SUCCESS;
    case MOVE_SEND_ONCE:
        if (!(e->type & TYPE_SEND_ONCE)) return KERN_INVALID_RIGHT;
        if (e->dnrequest) send_port_deleted(std::move(e->dnrequest), name);
        erase_entry(s, name);
        out = Right{p, PORT_SEND_ONCE};
        return KERN_SUCCESS;
    case MOVE_RECEIVE:
        if (!(e->type & TYPE_RECEIVE)) return KERN_INVALID_RIGHT;
        port_set_leave_all(p.get());
        e->type &= ~TYPE_RECEIVE;
        p->receiver = nullptr;
        cv.notify_key(p.get());   // a blocked receive gets MACH_RCV_PORT_CHANGED
        if (!(e->type & ~TYPE_DNREQUEST)) {
            if (e->dnrequest) send_port_deleted(std::move(e->dnrequest), name);
            erase_entry(s, name);
        }
        out = Right{p, PORT_RECEIVE};
        return KERN_SUCCESS;
    }
    return KERN_INVALID_VALUE;
}

void Ipc::release(Right& r, bool used) {
    if (!r.port) { r = Right{}; return; }
    PortRef p = std::move(r.port);
    uint8_t type = r.type;
    r = Right{};
    switch (type) {
    case PORT_SEND:
        if (p->srights) p->srights--;
        if (p->srights == 0 && p->nsrequest) notify_no_senders(*p);
        break;
    case PORT_SEND_ONCE:
        if (p->sorights) p->sorights--;
        if (!used && !p->dead && !p->kobj) send_send_once(p);
        break;
    case PORT_RECEIVE:
        destroy_port(p);
        break;
    }
}

void Ipc::destroy_message(std::unique_ptr<Message> m) {
    if (!m) return;
    release(m->dest);
    release(m->reply);
    for (auto& d : m->descs) {
        release(d.right);
        for (auto& r : d.ports) release(r);
    }
}

void Ipc::destroy_port(const PortRef& pr) {
    PortRef p = pr;  // keep alive
    if (p->dead) return;
    if (p->pdrequest) {
        // xnu ipc_port_destroy: a port-destroyed request saves the port. Its receive right goes
        // (in transit, queue and send rights intact) to the requester. launchd uses this to get
        // a MachService's receive right back when the daemon holding it exits.
        PortRef notify = std::move(p->pdrequest);
        p->receiver = nullptr;
        port_set_leave_all(p.get());
        if (trace) fprintf(stderr, "[ipc] port %s#%llu destroyed: receive right returned (port-destroyed)\n", p->label.c_str(), (unsigned long long)p->serial);
        send_port_destroyed(std::move(notify), p);
        return;
    }
    p->dead = true;
    p->receiver = nullptr;
    const std::vector<PortSet*> sets0 = p->sets;   // compared as wait keys only (never dereferenced)
    port_set_leave_all(p.get());
    auto q = std::move(p->queue);
    p->queue.clear();
    for (auto& m : q) destroy_message(std::move(m));
    if (p->nsrequest) { Right r{std::move(p->nsrequest), PORT_SEND_ONCE}; release(r); }
    // Every name for this port in every task becomes a dead name.
    for (auto& tp : k_.tasks) {
        Space& s = tp->space;
        std::vector<std::pair<PortRef, uint32_t>> notes, dels;
        for (auto it = s.names.begin(); it != s.names.end();) {
            Entry& e = it->second;
            if (e.port.get() != p.get()) { ++it; continue; }
            uint32_t n = it->first;
            uint32_t keep = e.type & (TYPE_SEND | TYPE_SEND_ONCE);
            if (!keep) {
                if (e.dnrequest) dels.push_back({std::move(e.dnrequest), n});
                s.rev.erase(p.get()); it = s.names.erase(it); continue;
            }
            e.type = TYPE_DEAD_NAME;
            e.urefs = (keep & TYPE_SEND) ? e.urefs : 1;
            e.port.reset();
            // xnu ipc_right_check: the dead-name notification carries one user reference.
            if (e.dnrequest) { e.urefs++; notes.push_back({std::move(e.dnrequest), n}); }
            ++it;
        }
        s.rev.erase(p.get());
        for (auto& [np, n] : notes) send_dead_name(np, n);
        for (auto& [np, n] : dels) send_port_deleted(np, n);
    }
    // Wake the threads that wait on this port: a receive on it (MACH_RCV_PORT_DIED), a send blocked on its queue
    // limit, a receive on a set it was in. A broadcast here woke every blocked guest thread of every task for each
    // port death (reply ports die all the time): ~1000 threads during iOS 8 Setup, each then contending for Ipc::mu.
    // Kernel-object ports (on_destroy) still broadcast: their cleanup may end other waits.
    const bool kobj_cleanup = (bool)p->on_destroy;
    if (p->on_destroy) { auto f = std::move(p->on_destroy); f(); }
    if (kobj_cleanup) {
        cv.notify_all();
    } else {
        cv.notify_key(p.get());
        for (PortSet* s : sets0) cv.notify_key(s);
    }
}

void Ipc::drop_entry(Task& t, uint32_t name) {
    Space& s = t.space;
    Entry* e = s.find(name);
    if (!e) return;
    Entry copy = *e;
    erase_entry(s, name);
    if (copy.dnrequest) send_port_deleted(copy.dnrequest, name);
    if (copy.type & TYPE_PORT_SET) {
        while (!copy.pset->members.empty()) port_set_leave(copy.pset->members.back(), copy.pset.get());
        cv.notify_key(copy.pset.get());   // a blocked receive gets MACH_RCV_PORT_CHANGED
    }
    if (copy.type & TYPE_SEND) { Right r{copy.port, PORT_SEND}; release(r); }
    if (copy.type & TYPE_SEND_ONCE) { Right r{copy.port, PORT_SEND_ONCE}; release(r); }
    if (copy.type & TYPE_RECEIVE) destroy_port(copy.port);
}

int32_t Ipc::mod_refs(Task& t, uint32_t name, uint32_t right, int32_t delta) {
    Space& s = t.space;
    Entry* e = s.find(name);
    if (!e) return (name == NAME_NULL || name == NAME_DEAD) ? KERN_SUCCESS : KERN_INVALID_NAME;
    switch (right) {
    case RIGHT_SEND:
        if (e->type & TYPE_DEAD_NAME) right = RIGHT_DEAD_NAME;  // XNU: dead name refs
        else {
            if (!(e->type & TYPE_SEND)) return KERN_INVALID_RIGHT;
            if ((int64_t)e->urefs + delta < 0) return KERN_INVALID_VALUE;
            e->urefs += delta;
            if (e->urefs == 0) {
                PortRef p = e->port;
                e->type &= ~TYPE_SEND;
                if (!(e->type & ~TYPE_DNREQUEST)) {
                    if (e->dnrequest) send_port_deleted(std::move(e->dnrequest), name);
                    erase_entry(s, name);
                }
                Right r{p, PORT_SEND};
                release(r);
            }
            return KERN_SUCCESS;
        }
        [[fallthrough]];
    case RIGHT_DEAD_NAME:
        if (!(e->type & TYPE_DEAD_NAME)) return KERN_INVALID_RIGHT;
        if ((int64_t)e->urefs + delta < 0) return KERN_INVALID_VALUE;
        e->urefs += delta;
        if (e->urefs == 0) erase_entry(s, name);
        return KERN_SUCCESS;
    case RIGHT_RECEIVE: {
        if (!(e->type & TYPE_RECEIVE)) return KERN_INVALID_RIGHT;
        if (delta == 0) return KERN_SUCCESS;
        if (delta != -1) return KERN_INVALID_VALUE;
        PortRef p = e->port;
        e->type &= ~TYPE_RECEIVE;
        if (!(e->type & ~TYPE_DNREQUEST)) {
            if (e->dnrequest) send_port_deleted(std::move(e->dnrequest), name);
            erase_entry(s, name);
        }
        destroy_port(p);  // remaining send rights in this space turn into a dead name
        return KERN_SUCCESS;
    }
    case RIGHT_SEND_ONCE:
        if (!(e->type & TYPE_SEND_ONCE)) return KERN_INVALID_RIGHT;
        if (delta == -1) drop_entry(t, name);
        return KERN_SUCCESS;
    case RIGHT_PORT_SET:
        if (!(e->type & TYPE_PORT_SET)) return KERN_INVALID_RIGHT;
        if (delta == -1) drop_entry(t, name);
        return KERN_SUCCESS;
    }
    return KERN_INVALID_VALUE;
}

int32_t Ipc::allocate(Task& t, uint32_t right, uint32_t& name, uint32_t want) {
    Space& s = t.space;
    if (want) {
        if (s.names.count(want)) return KERN_NAME_EXISTS;
        name = want;
    } else {
        name = s.alloc_name();
    }
    Entry e;
    switch (right) {
    case RIGHT_RECEIVE: {
        e.port = new_port("user");
        e.port->receiver = &t;
        e.type = TYPE_RECEIVE;
        s.rev[e.port.get()] = name;
        break;
    }
    case RIGHT_PORT_SET:
        e.pset = std::make_shared<PortSet>();
        e.type = TYPE_PORT_SET;
        break;
    case RIGHT_DEAD_NAME:
        e.type = TYPE_DEAD_NAME;
        e.urefs = 1;
        break;
    default:
        return KERN_INVALID_VALUE;
    }
    s.names[name] = std::move(e);
    return KERN_SUCCESS;
}

// --- messages ---

// 64-bit task message layout <-> the 32-bit one kept in Message::data. Port descriptors are 12 bytes in both;
// OOL (1), OOL ports (2) and volatile OOL (3) are {u32 address, u32 size, u8 dealloc, copy, pad, type} on arm32
// and {u64 address, u8 dealloc, copy, pad, type, u32 size} on arm64. Addresses: window offset <-> va.
bool msg64_to_32(std::vector<uint8_t>& d) {
    if (d.size() < 28) return false;
    uint32_t cnt; memcpy(&cnt, &d[24], 4);
    std::vector<uint8_t> o(d.begin(), d.begin() + 28);
    size_t off = 28;
    for (uint32_t i = 0; i < cnt; i++) {
        if (off + 12 > d.size()) return false;
        uint8_t type = d[off + 11];
        if (type == 0) { o.insert(o.end(), d.begin() + off, d.begin() + off + 12); off += 12; continue; }
        if (off + 16 > d.size()) return false;
        uint64_t a; uint32_t size;
        memcpy(&a, &d[off], 8); memcpy(&size, &d[off + 12], 4);
        uint32_t a32 = (uint32_t)a, w[3] = {a32, size, 0};
        memcpy(&w[2], &d[off + 8], 4);
        const uint8_t* b = (const uint8_t*)w;
        o.insert(o.end(), b, b + 12);
        off += 16;
    }
    o.insert(o.end(), d.begin() + off, d.end());
    d.swap(o);
    return true;
}
std::vector<uint8_t> msg32_to_64(const std::vector<uint8_t>& d) {
    if (d.size() < 28) return d;
    uint32_t cnt; memcpy(&cnt, &d[24], 4);
    std::vector<uint8_t> o(d.begin(), d.begin() + 28);
    size_t off = 28;
    for (uint32_t i = 0; i < cnt && off + 12 <= d.size(); i++, off += 12) {
        uint8_t type = d[off + 11];
        if (type == 0) { o.insert(o.end(), d.begin() + off, d.begin() + off + 12); continue; }
        uint32_t a32, size, flags;
        memcpy(&a32, &d[off], 4); memcpy(&size, &d[off + 4], 4); memcpy(&flags, &d[off + 8], 4);
        uint64_t a = a32 ? (1ull << 32) + a32 : 0;
        uint8_t b[16];
        memcpy(b, &a, 8); memcpy(b + 8, &flags, 4); memcpy(b + 12, &size, 4);
        o.insert(o.end(), b, b + 16);
    }
    o.insert(o.end(), d.begin() + off, d.end());
    return o;
}

int32_t Ipc::send(Task& t, uint32_t addr, uint32_t option, uint32_t send_size, uint32_t timeout, std::unique_lock<std::mutex>* lk) {
    // ipc_kmsg_get
    if (send_size < 24 || (send_size & 3)) return SEND_MSG_TOO_SMALL;
    if (send_size > kMaxMsg) return (int32_t)kSendTooLarge;
    auto m = std::make_unique<Message>();
    m->data.resize(send_size);
    if (!t.mem->read(addr, m->data.data(), send_size)) return SEND_INVALID_DATA;
    if (t.mem->is64 && (m->u32(0) & kComplex)) {
        // 64-bit sender (kern/abi64.h): OOL / OOL-ports descriptors are 16 bytes {u64 address, flags, size};
        // store the message in the 32-bit layout {address, size, flags} every other path uses.
        if (!msg64_to_32(m->data)) return SEND_MSG_TOO_SMALL;
        send_size = (uint32_t)m->data.size();
    }
    uint32_t bits = m->u32(0), remote = m->u32(8), local = m->u32(12);
    m->id = (int32_t)m->u32(20);
    // xnu-2782 ipc_kmsg_copyin_header: msgh_reserved became msgh_voucher_port, its disposition in bits 16-20
    // (MOVE_SEND or COPY_SEND). Vouchers are not modeled (host_create_mach_voucher gives none): the voucher is
    // dropped, a moved send right consumed, and the message delivered without one (copyout zeroes the field).
    if (uint32_t vtype = (bits >> 16) & 0x1f; vtype && profile::ios8plus()) {
        if (vtype != MOVE_SEND && vtype != COPY_SEND) return 0x10000005;   // MACH_SEND_INVALID_VOUCHER
        if (uint32_t vname = m->u32(16); vtype == MOVE_SEND && vname && vname + 1 > 1) mod_refs(t, vname, 0, -1);
        bits &= ~0x1f0000u;
        put32(m->data, 0, bits);
        put32(m->data, 16, 0);
    }
    // ipc_kmsg_copyin_header: only user bits, a send disposition for dest and reply (none if no reply port)
    {
        uint32_t dtype = bits & 0xff, rtype = (bits >> 8) & 0xff;
        if ((bits & 0x8000ffffu) != bits || !any_send(dtype) || (rtype == 0 ? local != 0 : !any_send(rtype))) return SEND_INVALID_HEADER;
    }
    put32(m->data, 4, send_size);
    m->bits = bits & kComplex;
    m->sender_pid = t.pid;
    m->sender_uid = t.uid; m->sender_euid = t.euid; m->sender_gid = t.gid; m->sender_egid = t.egid;

#ifndef IOS_USER_COOPERATIVE
    // Queue limit (MACH_PORT_QLIMIT_DEFAULT 5): a send to a full user port waits for the receiver,
    // as xnu's ipc_mqueue_send does. Done before the rights are copied in, so a timeout or an
    // interrupt leaves the message and its rights untouched. Exempt: send-once rights, MACH_SEND_ALWAYS
    // (0x10000), kernel objects. OFF by default: with it on, the iOS 6.1.3 boot ends in a backboardd
    // reboot2 (a sender blocks on a full port whose receiver the emulator never drains). IOSUSER_QLIMIT=1 turns it on.
    using Clock = std::chrono::steady_clock;
    static const bool no_qlimit = getenv("IOSUSER_QLIMIT") == nullptr;
    if (lk && !no_qlimit && !(option & 0x10000) && (bits & 0x1f) != MOVE_SEND_ONCE && (bits & 0x1f) != MAKE_SEND_ONCE) {
        Entry* de = t.space.find(remote);
        PortRef dp = de ? de->port : nullptr;
        if (dp && !dp->kobj) {
            bool timed = (option & 0x10) != 0;
            auto deadline = Clock::now() + std::chrono::milliseconds(timeout);
            while (!dp->dead && dp->queue.size() >= std::max<uint32_t>(dp->qlimit, 1)) {
                if (timed && Clock::now() >= deadline) return SEND_TIMED_OUT;
                if (t.exiting || (Kernel::current() && Kernel::current()->kicked && (option & 0x40))) return SEND_INTERRUPTED;
                if (t.exiting) return SEND_INTERRUPTED;
                auto until = Clock::now() + std::chrono::milliseconds(100);
                if (timed && deadline < until) until = deadline;
                cv.wait_key_until(*lk, dp.get(), until, WaitPoint::MachSemaphore);
            }
        }
    }
#endif

    int32_t rc = copyin(t, remote, bits & 0x1f, m->dest);
    // libnotify requests (subsystem notify_ipc 78945668; notifyd's replies are +100) go to notifyd's
    // server port: remember it for notify_post.
    if (rc == KERN_SUCCESS && m->dest.port && !m->dest.port->kobj && m->id >= 78945668 && m->id < 78945668 + 100)
        notifyd = m->dest.port;
    if (rc != KERN_SUCCESS || !m->dest.port) {
        if (trace || rc != KERN_SUCCESS)
            fprintf(stderr, "[ipc] pid %d %s: send id %d: invalid dest 0x%x disp %u (kr %d)\n", t.pid, t.exe.c_str(), m->id, remote, bits & 0x1f, rc);
        release(m->dest);
        return SEND_INVALID_DEST;
    }
    if (local) {
        rc = copyin(t, local, (bits >> 8) & 0x1f, m->reply);
        if (rc != KERN_SUCCESS) {
            fprintf(stderr, "[ipc] send id %d: invalid reply 0x%x disp %u (kr %d)\n", m->id, local, (bits >> 8) & 0x1f, rc);
            { release(m->reply, true); destroy_message(std::move(m)); }
            return SEND_INVALID_REPLY;
        }
    }
    if (m->complex()) {
        uint32_t cnt = m->u32(24);
        uint32_t off = 28;
        for (uint32_t i = 0; i < cnt; i++, off += 12) {
            if (off + 12 > send_size) { { release(m->reply, true); destroy_message(std::move(m)); } return SEND_MSG_TOO_SMALL; }
            Desc d;
            d.off = off;
            d.type = m->data[off + 11];
            uint8_t disp = m->data[off + 10];
            if (d.type == 0) {
                // Carried type, kept for MACH_PORT_NULL too: MIG reply checks the disposition.
                d.ports_type = (disp == MAKE_SEND_ONCE || disp == MOVE_SEND_ONCE) ? PORT_SEND_ONCE : disp == MOVE_RECEIVE ? PORT_RECEIVE : PORT_SEND;
                rc = copyin(t, m->u32(off), disp, d.right);
                if (rc != KERN_SUCCESS) {
                    fprintf(stderr, "[ipc] send id %d: bad port descriptor 0x%x disp %u lr=0x%08x pc=0x%08x\n", m->id, m->u32(off), disp, k_.thread().sys_lr, k_.thread().sys_pc);
                    { uint32_t fp = k_.thread().sys_r7; for (int i = 0; i < 8 && fp; i++) { fprintf(stderr, "[ipc]   frame %d lr=0x%08x\n", i, t.mem->r32(fp + 4)); fp = t.mem->r32(fp); } }
                    { release(m->reply, true); destroy_message(std::move(m)); }
                    return SEND_INVALID_RIGHT;
                }
            } else if (d.type == 1 || d.type == 3) {
                uint32_t a = m->u32(off), size = m->u32(off + 4);
                bool dealloc = m->data[off + 8];
                // XNU vm_map_copyin fails a range that wraps or has an unmapped page (MACH_SEND_INVALID_MEMORY).
                // Check before allocating: a bogus guest size used to throw bad_alloc and abort the host app.
                bool ok = (uint64_t)a + size <= 0x100000000ull;
                for (uint64_t p = a & ~0xfffull; ok && size && p < (uint64_t)a + size; p += 0x1000) ok = t.mem->is_mapped((uint32_t)p);
                if (!ok) {
                    fprintf(stderr, "[ipc] send id %d pid %d: bad OOL 0x%08x size %u -> INVALID_MEMORY\n", m->id, t.pid, a, size);
                    { release(m->reply, true); destroy_message(std::move(m)); }
                    return SEND_INVALID_MEMORY;
                }
                try { d.ool.resize(size); } catch (const std::bad_alloc&) {
                    fprintf(stderr, "[ipc] send id %d pid %d: OOL size %u: host out of memory -> NO_BUFFER\n", m->id, t.pid, size);
                    { release(m->reply, true); destroy_message(std::move(m)); }
                    return (int32_t)0x1000000d;   // MACH_SEND_NO_BUFFER
                }
                if (size && !t.mem->read(a, d.ool.data(), size)) { { release(m->reply, true); destroy_message(std::move(m)); } return SEND_INVALID_MEMORY; }
                if (size >= 65536 && getenv("IOSUSER_OOL_STATS")) {   // debug: content of big OOL buffers (CA images)
                    size_t nz = 0;
                    for (uint8_t b : d.ool) nz += b != 0;
                    fprintf(stderr, "[ipc] ool pid %d id %d size %u at 0x%08x: %zu nonzero, first %08x %08x %08x %08x\n", t.pid, m->id, size, a, nz,
                            *(uint32_t*)&d.ool[0], *(uint32_t*)&d.ool[4], *(uint32_t*)&d.ool[8], *(uint32_t*)&d.ool[12]);
                }
                if (dealloc && size) {
                    uint32_t s0 = a & ~mem::kPageMask, e0 = (a + size + mem::kPageMask) & ~mem::kPageMask;
                    k_.check_stack_unmap(t, s0, e0 - s0, "ool dealloc");
                    t.mem->unmap(s0, e0 - s0);
                    k_.invalidate(t, s0, e0 - s0, Kernel::Inval::OolDealloc);
                }
            } else if (d.type == 2) {
                uint32_t a = m->u32(off), count = m->u32(off + 4);
                bool dealloc = m->data[off + 8];
                for (uint32_t j = 0; j < count; j++) {
                    Right r;
                    rc = copyin(t, t.mem->r32(a + 4 * j), disp, r);
                    if (rc != KERN_SUCCESS) { { release(m->reply, true); destroy_message(std::move(m)); } return SEND_INVALID_RIGHT; }
                    if (r.port) d.ports_type = r.type;
                    d.ports.push_back(std::move(r));
                }
                if (!d.ports_type) d.ports_type = (disp == MAKE_SEND_ONCE || disp == MOVE_SEND_ONCE) ? PORT_SEND_ONCE : disp == MOVE_RECEIVE ? PORT_RECEIVE : PORT_SEND;
                if (dealloc && count) {
                    uint32_t s0 = a & ~mem::kPageMask, e0 = (a + 4 * count + mem::kPageMask) & ~mem::kPageMask;
                    k_.check_stack_unmap(t, s0, e0 - s0, "ool ports dealloc");
                    t.mem->unmap(s0, e0 - s0);
                }
            } else {
                { release(m->reply, true); destroy_message(std::move(m)); }
                return SEND_INVALID_TYPE;
            }
            m->descs.push_back(std::move(d));
        }
    }
    if (m->reply && m->reply.port && m->dest.port) {
        char tb[128];
        if (m->dest.port->receiver)
            snprintf(tb, sizeof tb, "pid %d %s port#%llu id=%d", m->dest.port->receiver->pid, m->dest.port->receiver->exe.c_str(), (unsigned long long)m->dest.port->serial, m->id);
        else
            snprintf(tb, sizeof tb, "%s#%llu id=%d", m->dest.port->label.c_str(), (unsigned long long)m->dest.port->serial, m->id);
        m->reply.port->reply_target = tb;
    }
    if (trace) {
        std::string ds;
        for (auto& d : m->descs) {
            char b[64];
            if (d.type == 0) snprintf(b, sizeof b, " port:%s", d.right.port ? (d.right.port->kobj ? d.right.port->kobj->kind() : d.right.port->label.c_str()) : "null");
            else if (d.type == 2) snprintf(b, sizeof b, " ports[%zu]", d.ports.size());
            else snprintf(b, sizeof b, " ool:%zu", d.ool.size());
            ds += b;
        }
        fprintf(stderr, "[ipc] send id %d size %u to %s#%llu reply %s%s%s\n", m->id, send_size, m->dest.port->label.c_str(),
                (unsigned long long)m->dest.port->serial, m->reply ? m->reply.port->label.c_str() : "-", ds.empty() ? "" : " descs", ds.c_str());
    }
    {   // debug: IOSUSER_MSG_DUMP=<dir> [IOSUSER_MSG_DUMP_AFTER=<s>] saves every message (inline body + each OOL) at send time
        static const char* dd = getenv("IOSUSER_MSG_DUMP");
        static const double after = getenv("IOSUSER_MSG_DUMP_AFTER") ? atof(getenv("IOSUSER_MSG_DUMP_AFTER")) : 0;
        static const auto t0 = Clock::now();
        static std::atomic<int> seq{0};
        if (dd && std::chrono::duration<double>(Clock::now() - t0).count() >= after) {
            int n = seq++;
            char fn[600];
            snprintf(fn, sizeof fn, "%s/msg-%05d-pid%d-id%d-to-%s-body.bin", dd, n, t.pid, m->id, m->dest.port->label.c_str());
            if (FILE* f = fopen(fn, "wb")) { fwrite(m->data.data(), 1, std::min<size_t>(m->data.size(), send_size), f); fclose(f); }
            int k = 0;
            for (auto& d : m->descs)
                if (d.type == 1 || d.type == 3) {
                    snprintf(fn, sizeof fn, "%s/msg-%05d-pid%d-id%d-ool%d.bin", dd, n, t.pid, m->id, k++);
                    if (FILE* f = fopen(fn, "wb")) { fwrite(d.ool.data(), 1, d.ool.size(), f); fclose(f); }
                }
        }
    }
    (void)option; (void)timeout;  // queues are unbounded: sends never block
    deliver(std::move(m));
    return KERN_SUCCESS;
}

void Ipc::deliver(std::unique_ptr<Message> m) {
    PortRef p = m->dest.port;
    if (!p) { destroy_message(std::move(m)); return; }
    if (p->kobj) {
        // No current guest thread (host-originated send): attribute it to the first task.
        Thread* th = Kernel::current();
        Task* sender = th ? th->task : (k_.tasks.empty() ? nullptr : k_.tasks[0].get());
        if (!sender) { destroy_message(std::move(m)); return; }
        auto ko = p->kobj;
        ko->handle(k_, *sender, std::move(m));
        return;
    }
    if (p->dead) { destroy_message(std::move(m)); return; }
    p->queue.push_back(std::move(m));
    // Wake only receivers blocked on this port or on a set holding it (see wait.h).
    cv.notify_key(p.get());
    for (PortSet* s : p->sets) cv.notify_key(s);
    if (on_enqueue) on_enqueue(p.get());
}

Port* Ipc::pick(Task& t, uint32_t name, int32_t& err) {
    err = 0;
    Entry* e = t.space.find(name);
    if (!e) { err = RCV_INVALID_NAME; return nullptr; }
    if (e->type & TYPE_RECEIVE) return e->port->queue.empty() ? nullptr : e->port.get();
    if (e->type & TYPE_PORT_SET) {
        for (Port* p : e->pset->members)
            if (!p->queue.empty()) return p;
        return nullptr;
    }
    err = RCV_INVALID_NAME;
    return nullptr;
}

int32_t Ipc::receive(Task& t, uint32_t addr, uint32_t option, uint32_t rcv_size, uint32_t name, uint32_t timeout,
                     std::unique_lock<std::mutex>& lk) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
#ifdef IOS_USER_COOPERATIVE
    if ((option & kRcvTimeout) && Kernel::current()) deadline = coop::deadline_once(*Kernel::current(), deadline);   // restarts keep it
#endif
    int32_t err;
    Port* p;
    // What a blocked receive waits on, to report its fate on wake (ipc_mqueue_receive_results).
    PortRef wport;
    std::shared_ptr<PortSet> wset;
    bool wport_in_set = false;
    auto changed = [&]() -> int32_t {
        Entry* e = t.space.find(name);
        if (wset) return e && e->pset == wset ? 0 : RCV_PORT_CHANGED;   // set destroyed (ipc_pset_destroy)
        if (wport->dead) return RCV_PORT_DIED;                          // ipc_mqueue_destroy
        if (!e || e->port != wport || !(e->type & TYPE_RECEIVE)) return RCV_PORT_CHANGED;   // receive right moved out
        if (!wport_in_set && !wport->sets.empty()) return RCV_PORT_CHANGED;                  // moved into a set
        return 0;
    };
    for (;;) {
        p = pick(t, name, err);
        if (!p && (wport || wset)) { if (int32_t c = changed()) return c; }
        if (err) return err;
        if (p) break;
        if (t.exiting || (Kernel::current() && Kernel::current()->kicked)) return RCV_INTERRUPTED;
        // Wait key: the port or port set (deliver() wakes it); notify_all still reaches us.
        const void* key = nullptr;
        if (Entry* e = t.space.find(name)) {
            key = (e->type & TYPE_PORT_SET) ? (const void*)e->pset.get() : (const void*)e->port.get();
            if (!wport && !wset) {
                if (e->type & TYPE_PORT_SET) wset = e->pset;
                else { wport = e->port; wport_in_set = !wport->sets.empty(); }
            }
        }
        if (option & kRcvTimeout) {
            if (timeout == 0) return RCV_TIMED_OUT;
            if (cv.wait_key_until(lk, key, deadline, WaitPoint::MachMsgRecv) == std::cv_status::timeout) {
                p = pick(t, name, err);
                if (!p && (wport || wset)) { if (int32_t c = changed()) return c; }
                if (err) return err;
                if (!p) return RCV_TIMED_OUT;
                break;
            }
        } else {
            cv.wait_key(lk, key, WaitPoint::MachMsgRecv);
        }
        if (cv.parked()) return RCV_INTERRUPTED;   // cooperative: restart from the svc (value unused)
    }
    Message& m = *p->queue.front();
    uint32_t need = (uint32_t)m.data.size() + trailer_size(option);
    if (need > rcv_size) {
        // MACH_RCV_LARGE: report the size (no trailer) and leave the message queued.
        if (option & kRcvLarge) {
            t.mem->w32(addr + 4, (uint32_t)m.data.size());
            return RCV_TOO_LARGE;
        }
        // msg_receive_error: consume the message, hand back a bare header (dest name as local port, id) + trailer.
        auto dropped = std::move(p->queue.front());
        p->queue.pop_front();
        p->seqno++;
        cv.notify_key(p);
        auto rit = t.space.rev.find(p);
        uint32_t local_name = rit == t.space.rev.end() ? 0 : rit->second;
        uint32_t bits = (uint32_t)(dropped->dest.type ? dropped->dest.type : PORT_SEND) << 8;
        release(dropped->dest, true);
        Message hdr;
        hdr.data.assign(24, 0);
        put32(hdr.data, 0, bits);
        put32(hdr.data, 4, 24);
        put32(hdr.data, 12, local_name);
        put32(hdr.data, 20, (uint32_t)dropped->id);
        hdr.sender_pid = dropped->sender_pid; hdr.sender_uid = dropped->sender_uid; hdr.sender_euid = dropped->sender_euid;
        hdr.sender_gid = dropped->sender_gid; hdr.sender_egid = dropped->sender_egid;
        destroy_message(std::move(dropped));   // reply right and descriptors
        if (!t.mem->write(addr, hdr.data.data(), 24)) return (int32_t)kRcvInvalidData;
        write_trailer(t, addr + 24, hdr, p, option);
        return RCV_TOO_LARGE;
    }
    auto msg = std::move(p->queue.front());
    p->queue.pop_front();
    p->seqno++;
    cv.notify_key(p);   // a sender waiting for room (queue limit)
    return copyout(t, *msg, addr, rcv_size, option, p);
}

int32_t Ipc::copyout(Task& t, Message& m, uint32_t addr, uint32_t rcv_size, uint32_t option, Port* from) {
    auto rit = t.space.rev.find(from);
    uint32_t local_name = rit == t.space.rev.end() ? 0 : rit->second;
    uint8_t local_type = m.dest.type ? m.dest.type : PORT_SEND;
    uint8_t reply_type = m.reply.port ? m.reply.type : 0;
    release(m.dest, true);
    uint32_t reply_name = insert(t, std::move(m.reply));
    m.reply = Right{};

    for (auto& d : m.descs) {
        if (d.type == 0) {
            uint8_t ty = d.right.port ? d.right.type : d.ports_type;
            uint32_t n = insert(t, std::move(d.right));
            d.right = Right{};
            put32(m.data, d.off, n);
            m.data[d.off + 10] = ty;
        } else if (d.type == 1 || d.type == 3) {
            uint32_t size = (uint32_t)d.ool.size(), a = 0;
            if (size) {
                std::lock_guard<std::recursive_mutex> g(t.mem->mu);
                uint32_t len = (size + mem::kPageMask) & ~mem::kPageMask;
                a = t.mem->find_free(len, t.mmap_hint);
                if (a) { t.mem->map(a, len, 3); t.mem->write(a, d.ool.data(), size); }
            }
            put32(m.data, d.off, a);
            put32(m.data, d.off + 4, size);
            m.data[d.off + 8] = 0;  // deallocate
        } else if (d.type == 2) {
            uint32_t count = (uint32_t)d.ports.size(), a = 0;
            if (count) {
                std::lock_guard<std::recursive_mutex> g(t.mem->mu);
                uint32_t len = (4 * count + mem::kPageMask) & ~mem::kPageMask;
                a = t.mem->find_free(len, t.mmap_hint);
                if (a) t.mem->map(a, len, 3);
                for (uint32_t j = 0; j < count; j++) t.mem->w32(a + 4 * j, insert(t, std::move(d.ports[j])));
            }
            d.ports.clear();
            put32(m.data, d.off, a);
            put32(m.data, d.off + 4, count);
            m.data[d.off + 10] = d.ports_type;
        }
    }
    m.descs.clear();
    uint32_t bits = (m.bits & kComplex) | reply_type | ((uint32_t)local_type << 8);
    put32(m.data, 0, bits);
    put32(m.data, 4, (uint32_t)m.data.size());
    put32(m.data, 8, reply_name);
    put32(m.data, 12, local_name);
    put32(m.data, 16, 0);
    put32(m.data, 20, (uint32_t)m.id);
    if (t.mem->is64 && (bits & kComplex)) {   // 64-bit receiver: 16-byte OOL descriptors (kern/abi64.h)
        std::vector<uint8_t> w = msg32_to_64(m.data);
        put32(w, 4, (uint32_t)w.size());
        if (!t.mem->write(addr, w.data(), w.size())) return (int32_t)kRcvInvalidData;
        write_trailer(t, addr + (uint32_t)w.size(), m, from, option);
    } else {
        if (!t.mem->write(addr, m.data.data(), m.data.size())) return (int32_t)kRcvInvalidData;
        write_trailer(t, addr + (uint32_t)m.data.size(), m, from, option);
    }
    (void)rcv_size;
    if (trace) fprintf(stderr, "[ipc] recv id %d size %zu on %s#%llu pid %d tid %llu from pid %d\n", m.id, m.data.size(), from->label.c_str(), (unsigned long long)from->serial,
                       t.pid, Kernel::current() ? (unsigned long long)Kernel::current()->tid : 0ull, m.sender_pid);
    if (trace && getenv("IOSUSER_DUMP_MSG")) {
        fprintf(stderr, "[ipc]   body:");
        size_t cap = (size_t)atoi(getenv("IOSUSER_DUMP_MSG"));   // IOSUSER_DUMP_MSG=<bytes> (1 or less: 128)
        if (cap <= 1) cap = 128;
        for (size_t i = 0; i < m.data.size() && i < cap; i += 4) fprintf(stderr, " %08x", m.u32(i));
        fprintf(stderr, "\n");
    }
    return KERN_SUCCESS;
}

bool Ipc::send_from_host(const PortRef& dest, uint32_t dest_type, int32_t msgh_id, const void* body, size_t n) {
    std::lock_guard<std::mutex> g(mu);
    if (!dest || dest->dead) return false;
    auto m = std::make_unique<Message>();
    if (dest_type == PORT_SEND_ONCE) dest->sorights++;
    else { dest_type = PORT_SEND; dest->srights++; }
    m->dest = Right{dest, (uint8_t)dest_type};
    m->id = msgh_id;
    m->data.assign(24 + n, 0);
    if (n) memcpy(m->data.data() + 24, body, n);
    put32(m->data, 4, (uint32_t)m->data.size());
    put32(m->data, 20, (uint32_t)msgh_id);
    deliver(std::move(m));
    return true;
}

bool Ipc::notify_post(const char* name) {
    std::lock_guard<std::mutex> g(mu);
    return notify_post_held(name);
}

bool Ipc::notify_post_held(const char* name) {
    PortRef dest = notifyd.lock();
    if (!dest || dest->dead || !name) return false;
    // _notify_server_post_4(server, name: notify_name): complex simpleroutine, id 78945693. Body: one
    // OOL descriptor holding the name, NDR record, nameCnt. Kernel (32-bit) form;
    // copyout widens the descriptor for a 64-bit notifyd.
    size_t len = strlen(name);                // like libnotify's notify_post: no NUL
    auto m = std::make_unique<Message>();
    dest->srights++;
    m->dest = Right{dest, PORT_SEND};
    m->id = 78945693;
    m->bits = kComplex;
    m->data.assign(52, 0);
    put32(m->data, 0, kComplex);
    put32(m->data, 4, 52);
    put32(m->data, 20, (uint32_t)m->id);
    put32(m->data, 24, 1);                    // descriptor count
    put32(m->data, 32, (uint32_t)len);        // OOL size (address filled at copyout)
    m->data[38] = 1;                          // copy: virtual
    m->data[39] = 1;                          // MACH_MSG_OOL_DESCRIPTOR
    m->data[44] = 1;                          // NDR_record: int_rep little endian
    put32(m->data, 48, (uint32_t)len);        // nameCnt
    Desc d;
    d.type = 1;
    d.off = 28;
    d.ool.assign(name, name + len);
    m->descs.push_back(std::move(d));
    deliver(std::move(m));
    return true;
}

// --- notifications ---

void Ipc::notify_no_senders(Port& p) {
    auto m = std::make_unique<Message>();
    m->dest = Right{std::move(p.nsrequest), PORT_SEND_ONCE};
    p.nsrequest = nullptr;
    m->id = 70;  // MACH_NOTIFY_NO_SENDERS
    m->data.assign(36, 0);
    put32(m->data, 28, 1);  // NDR int rep (little endian)
    put32(m->data, 32, p.mscount);
    deliver(std::move(m));
}

void Ipc::send_port_deleted(PortRef notify, uint32_t name) {
    if (!notify) return;
    auto m = std::make_unique<Message>();
    m->dest = Right{std::move(notify), PORT_SEND_ONCE};
    m->id = 65;  // MACH_NOTIFY_PORT_DELETED
    m->data.assign(36, 0);
    put32(m->data, 28, 1);
    put32(m->data, 32, name);
    deliver(std::move(m));
}

void Ipc::send_send_once(PortRef port) {
    // mach_send_once_notification_t, sent on the send-once right itself. XNU (2050 and 2782 alike) sends
    // the bare 24-byte header; this used to add an NDR (32 bytes). iOS 8 libxpc's notify server checks
    // msgh_size == 24 and otherwise fails MIG_BAD_ARGUMENTS without running the reply handler, so a
    // sync XPC call whose server dropped the reply (cfprefsd for CFPreferencesFlushCaches) waited
    // forever. Kept at 32 below iOS 8 so the older devices behave exactly as before.
    port->sorights++;
    auto m = std::make_unique<Message>();
    m->dest = Right{std::move(port), PORT_SEND_ONCE};
    m->id = 71;  // MACH_NOTIFY_SEND_ONCE
    if (profile::ios8plus()) m->data.assign(24, 0);
    else { m->data.assign(32, 0); put32(m->data, 28, 1); }
    if (trace) fprintf(stderr, "[ipc] send-once notification to %s#%llu\n", m->dest.port->label.c_str(), (unsigned long long)m->dest.port->serial);
    deliver(std::move(m));
}

void Ipc::send_port_destroyed(PortRef notify, PortRef port) {
    // mach_port_destroyed_notification_t: complex, one port descriptor carrying the receive right.
    auto m = std::make_unique<Message>();
    m->dest = Right{std::move(notify), PORT_SEND_ONCE};
    m->id = 69;  // MACH_NOTIFY_PORT_DESTROYED
    m->bits = kComplex;
    m->data.assign(40, 0);
    put32(m->data, 24, 1);
    Desc d;
    d.type = 0;
    d.off = 28;
    d.ports_type = PORT_RECEIVE;
    d.right = Right{std::move(port), PORT_RECEIVE};
    m->descs.push_back(std::move(d));
    deliver(std::move(m));
}

void Ipc::send_dead_name(PortRef notify, uint32_t name, int msgid) {
    auto m = std::make_unique<Message>();
    m->dest = Right{std::move(notify), PORT_SEND_ONCE};
    m->id = msgid;  // MACH_NOTIFY_DEAD_NAME, or MACH_NOTIFY_SEND_POSSIBLE
    m->data.assign(36, 0);
    put32(m->data, 28, 1);
    put32(m->data, 32, name);
    deliver(std::move(m));
}

}  // namespace kern::ipc
