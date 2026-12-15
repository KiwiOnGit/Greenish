// BSD calls added in the tuning stage: reboot, POSIX named semaphores, extended attributes,
// and small process calls (setpriority, getrusage, unmount, pid_suspend/resume/hibernate).
#include <fcntl.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>

#include "profile/profile.h"
#include <memory>
#include <string>
#include <vector>

#include "kern/kernel.h"
#include "kern/guest_abi.h"
#include "kern/hostio.h"

namespace kern {
namespace {

// --- reboot(howto) ---
// Superuser only, as in xnu (reboot() checks suser). iOS 4+ launchd calls it as the last step of
// "system shutdown" (SpringBoard's slide to power off is reboot2() to launchd); iPhone OS 1.x
// SpringBoard runs as root and calls reboot(RB_HALT) itself. Others get EPERM.
Ret sys_reboot(Kernel& k, const uint32_t* a) {
    int howto = (int)a[0];
    fprintf(stderr, "[proc] reboot(0x%x%s) from pid %d (%s)\n", howto, (howto & 8) ? " RB_HALT" : " RB_AUTOBOOT", k.task().pid,
            k.task().exe.c_str());
    // iPhone OS 2.0 SpringBoard runs as mobile (launchd UserName) and halts the phone with reboot(RB_HALT)
    // itself; the shipped kernel lets it (xnu-1228 source would say EPERM, and SB then just exits).
    const bool sb2 = profile::pre3() && k.task().exe.find("/SpringBoard.app/SpringBoard") != std::string::npos;
    if (k.task().euid != 0 && !sb2) return Ret::fail(EPERM);
    fflush(stdout);
    if (k.on_reboot) k.on_reboot(howto);
    return Ret::fail(ENOSYS);
}

// --- POSIX named semaphores ---
// xnu psem: sem_open returns a file descriptor (sem_t is an int), shared by fork and closed by
// sem_close/close. The name table lives in host memory (like the kernel's), so names never
// outlive the run and an O_EXCL create on a reused overlay still works. Ipc::mu guards it;
// waiters sleep on the WaitHub keyed by the semaphore, and kick / exit wake them (EINTR).
struct Psem {
    std::string name;
    int64_t count = 0;
    bool unlinked = false;
};
std::map<std::string, std::shared_ptr<Psem>> g_psems;

std::shared_ptr<Psem> psem_of(Kernel& k, uint32_t fd) {
    auto f = k.task().fds.get((int)fd);
    return f ? std::static_pointer_cast<Psem>(f->psem) : nullptr;
}

// sem_open(name, oflag, mode, value)
Ret sys_sem_open(Kernel& k, const uint32_t* a) {
    std::string name = k.str(a[0]);
    int oflag = (int)a[1];
    if (name.size() > 31) return Ret::fail(ENAMETOOLONG);   // PSEMNAMLEN
    std::shared_ptr<Psem> s;
    {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        auto it = g_psems.find(name);
        if (it != g_psems.end()) {
            if ((oflag & gabi::O_CREAT_) && (oflag & gabi::O_EXCL_)) return Ret::fail(EEXIST);
            s = it->second;
        } else {
            if (!(oflag & gabi::O_CREAT_)) {
                // iOS 13 BYSetupAssistantNeedsToRun() checks sem_open("purplebuddy.sentinel", 0) instead of reading
                // com.apple.purplebuddy.plist directly. If the overlay already has com.apple.purplebuddy.plist (setup
                // marked done), pre-seed the sentinel so SpringBoard boots directly to Lock/Home Screen.
                if (name == "purplebuddy.sentinel") {
                    std::string hp = k.vfs.resolve("/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist");
                    bool done = false;
                    if (!hp.empty()) {
                        if (FILE* f = fopen(hp.c_str(), "rb")) {
                            std::string buf(4096, '\0');
                            size_t n = fread(&buf[0], 1, buf.size(), f);
                            fclose(f);
                            buf.resize(n);
                            if (buf.find("SetupDone") != std::string::npos || buf.find("SetupFinishedAllSteps") != std::string::npos)
                                done = true;
                        }
                    }
                    if (done) {
                        s = std::make_shared<Psem>();
                        s->name = name;
                        s->count = 0;
                        g_psems[name] = s;
                        if (k.trace) fprintf(stderr, "[psem] %d pre-seeded %s\n", k.task().pid, name.c_str());
                    }
                }
                if (!s) return Ret::fail(ENOENT);
            } else {
                if (a[3] > 32767) return Ret::fail(EINVAL);   // SEM_VALUE_MAX
                s = std::make_shared<Psem>();
                s->name = name;
                s->count = a[3];
                g_psems[name] = s;
            }
        }
    }
    auto f = std::make_shared<HostFile>(-1);
    f->psem = s;
    f->gpath = "";
    int fd = k.task().fds.install(f, 0, true);
    if (k.trace) fprintf(stderr, "[psem] %d sem_open(\"%s\", 0x%x, value %u) = %d\n", k.task().pid, name.c_str(), oflag, a[3], fd);
    return Ret::ok(fd);
}
Ret sys_sem_close(Kernel& k, const uint32_t* a) {
    if (!psem_of(k, a[0])) return Ret::fail(EINVAL);
    k.task().fds.close((int)a[0]);
    return Ret::ok(0);
}
Ret sys_sem_unlink(Kernel& k, const uint32_t* a) {
    std::string name = k.str(a[0]);
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    auto it = g_psems.find(name);
    if (it == g_psems.end()) return Ret::fail(ENOENT);
    it->second->unlinked = true;   // open descriptors keep it alive
    g_psems.erase(it);
    return Ret::ok(0);
}
Ret do_sem_wait(Kernel& k, uint32_t fd, bool try_only) {
    auto s = psem_of(k, fd);
    if (!s) return Ret::fail(EINVAL);
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    while (s->count <= 0) {
        if (try_only) return Ret::fail(EAGAIN);
        if (k.task().exiting || k.thread().kicked) return Ret::fail(EINTR);
        k.ipc.cv.wait_key(lk, s.get(), ipc::WaitPoint::PosixSem);
        if (k.ipc.cv.parked()) return Ret::fail(EINTR);   // cooperative: restart (S14)
    }
    s->count--;
    return Ret::ok(0);
}
Ret sys_sem_wait(Kernel& k, const uint32_t* a) { return do_sem_wait(k, a[0], false); }
Ret sys_sem_trywait(Kernel& k, const uint32_t* a) { return do_sem_wait(k, a[0], true); }
Ret sys_sem_post(Kernel& k, const uint32_t* a) {
    auto s = psem_of(k, a[0]);
    if (!s) return Ret::fail(EINVAL);
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    s->count++;
    k.ipc.cv.notify_key(s.get());
    return Ret::ok(0);
}

// --- extended attributes ---
// Files in the overlay keep guest attributes as host xattrs under a "ios-user." prefix, so
// macOS's own attributes (quarantine, provenance, FinderInfo of the host copy) never show in
// the guest. Files read from the rootfs image keep the attributes the image has, as is.
constexpr const char* kXPrefix = "ios-user.";
constexpr int kXOptMask = XATTR_NOFOLLOW | XATTR_CREATE | XATTR_REPLACE;

struct XTarget {
    std::string host;   // path (fd < 0) or empty
    int fd = -1;
    bool overlay = false;
};
bool in_overlay(Kernel& k, const std::string& h) { return !k.vfs.overlay.empty() && h.rfind(k.vfs.overlay + "/", 0) == 0; }

// Copy-up a rootfs-only file before an attribute write (as open for writing does).
std::string writable(Kernel& k, uint32_t path, bool follow) {
    std::string g = k.gpath(path);
    std::string h = k.vfs.resolve(g, k.task().cwd, follow);
    if (in_overlay(k, h)) return h;
    struct stat sr;
    if (stat(h.c_str(), &sr) != 0) return h;
    std::string o = k.vfs.resolve_write(g, k.task().cwd, follow);
    if (S_ISDIR(sr.st_mode)) { mkdir(o.c_str(), sr.st_mode & 07777); return o; }
    int in = open(h.c_str(), O_RDONLY), out = open(o.c_str(), O_WRONLY | O_CREAT | O_EXCL, sr.st_mode & 0777);
    char buf[65536];
    ssize_t n;
    while (in >= 0 && out >= 0 && (n = hostio::read(in, buf, sizeof buf)) > 0) hostio::write(out, buf, n);
    if (in >= 0) hostio::close(in);
    if (out >= 0) hostio::close(out);
    return o;
}
XTarget xpath(Kernel& k, uint32_t path, int opts, bool write) {
    XTarget t;
    bool follow = !(opts & XATTR_NOFOLLOW);
    t.host = write ? writable(k, path, follow) : k.vfs.resolve(k.gpath(path), k.task().cwd, follow);
    t.overlay = in_overlay(k, t.host);
    return t;
}
bool xfd(Kernel& k, uint32_t fd, XTarget& t) {
    auto f = k.task().fds.get((int)fd);
    if (!f || f->fd < 0) return false;
    t.fd = f->fd;
    char p[MAXPATHLEN];
    t.overlay = hostio::fcntl(f->fd, gabi::F_GETPATH_, p) == 0 && in_overlay(k, p);
    return true;
}
std::string xname(const XTarget& t, const std::string& n) { return t.overlay ? kXPrefix + n : n; }

Ret x_get(Kernel& k, XTarget t, uint32_t name, uint32_t val, uint32_t size, uint32_t pos, int opts) {
    std::string n = xname(t, k.str(name));
    if (val && size && !k.mem().is_mapped(val)) return Ret::fail(EFAULT);
    mem::GuestSpan sp(k.mem(), val, val && size ? size : 0, false, true);
    void* buf = val && size ? sp.data() : nullptr;
    ssize_t r = t.fd >= 0 ? fgetxattr(t.fd, n.c_str(), buf, buf ? size : 0, pos, 0)
                          : getxattr(t.host.c_str(), n.c_str(), buf, buf ? size : 0, pos, opts & XATTR_NOFOLLOW);
    if (buf) sp.done(r);
    if (r < 0) return Ret::fail(errno == ENOTSUP ? ENOATTR : errno);
    return Ret::ok(r);
}
Ret x_set(Kernel& k, XTarget t, uint32_t name, uint32_t val, uint32_t size, uint32_t pos, int opts) {
    std::string n = xname(t, k.str(name));
    if (!t.overlay) return Ret::fail(EROFS);
    if (size && !k.mem().is_mapped(val)) return Ret::fail(EFAULT);
    mem::GuestSpan sp(k.mem(), val, size, true, false);
    int r = t.fd >= 0 ? fsetxattr(t.fd, n.c_str(), sp.data(), size, pos, opts & kXOptMask & ~XATTR_NOFOLLOW)
                      : setxattr(t.host.c_str(), n.c_str(), sp.data(), size, pos, opts & kXOptMask);
    return r < 0 ? Ret::fail(errno) : Ret::ok(0);
}
Ret x_remove(Kernel& k, XTarget t, uint32_t name, int opts) {
    std::string n = xname(t, k.str(name));
    if (!t.overlay) return Ret::fail(EROFS);
    int r = t.fd >= 0 ? fremovexattr(t.fd, n.c_str(), 0) : removexattr(t.host.c_str(), n.c_str(), opts & XATTR_NOFOLLOW);
    return r < 0 ? Ret::fail(errno) : Ret::ok(0);
}
Ret x_list(Kernel& k, XTarget t, uint32_t buf, uint32_t size, int opts) {
    ssize_t n = t.fd >= 0 ? flistxattr(t.fd, nullptr, 0, 0) : listxattr(t.host.c_str(), nullptr, 0, opts & XATTR_NOFOLLOW);
    if (n < 0) return Ret::fail(errno);
    std::vector<char> all((size_t)n + 1);
    if (n > 0) n = t.fd >= 0 ? flistxattr(t.fd, all.data(), all.size(), 0) : listxattr(t.host.c_str(), all.data(), all.size(), opts & XATTR_NOFOLLOW);
    if (n < 0) return Ret::fail(errno);
    std::string out;
    size_t pl = strlen(kXPrefix);
    for (ssize_t i = 0; i < n;) {
        std::string nm(&all[i]);
        i += nm.size() + 1;
        if (t.overlay) {
            if (nm.compare(0, pl, kXPrefix) == 0) out += nm.substr(pl) + '\0';
        } else if (nm != "com.apple.quarantine" && nm != "com.apple.provenance" && nm != "com.apple.macl") {
            out += nm + '\0';
        }
    }
    if (!buf || !size) return Ret::ok((int64_t)out.size());
    if (out.size() > size) return Ret::fail(ERANGE);
    if (!out.empty() && !k.mem().write(buf, out.data(), out.size())) return Ret::fail(EFAULT);
    return Ret::ok((int64_t)out.size());
}
// getxattr(path, name, value, size, position, options) ...
Ret sys_getxattr(Kernel& k, const uint32_t* a) { return x_get(k, xpath(k, a[0], (int)a[5], false), a[1], a[2], a[3], a[4], (int)a[5]); }
Ret sys_fgetxattr(Kernel& k, const uint32_t* a) {
    XTarget t; if (!xfd(k, a[0], t)) return Ret::fail(EBADF);
    return x_get(k, t, a[1], a[2], a[3], a[4], (int)a[5]);
}
Ret sys_setxattr(Kernel& k, const uint32_t* a) { return x_set(k, xpath(k, a[0], (int)a[5], true), a[1], a[2], a[3], a[4], (int)a[5]); }
Ret sys_fsetxattr(Kernel& k, const uint32_t* a) {
    XTarget t; if (!xfd(k, a[0], t)) return Ret::fail(EBADF);
    return x_set(k, t, a[1], a[2], a[3], a[4], (int)a[5]);
}
Ret sys_removexattr(Kernel& k, const uint32_t* a) { return x_remove(k, xpath(k, a[0], (int)a[2], true), a[1], (int)a[2]); }
Ret sys_fremovexattr(Kernel& k, const uint32_t* a) {
    XTarget t; if (!xfd(k, a[0], t)) return Ret::fail(EBADF);
    return x_remove(k, t, a[1], (int)a[2]);
}
Ret sys_listxattr(Kernel& k, const uint32_t* a) { return x_list(k, xpath(k, a[0], (int)a[3], false), a[1], a[2], (int)a[3]); }
Ret sys_flistxattr(Kernel& k, const uint32_t* a) {
    XTarget t; if (!xfd(k, a[0], t)) return Ret::fail(EBADF);
    return x_list(k, t, a[1], a[2], (int)a[3]);
}

// --- misc ---
// getrusage(who, struct rusage*): armv7 layout = two 8-byte timevals + 14 longs (72 bytes).
// Times are the host process's (all tasks share it); counters zero.
// unmount(path, flags): the two fake mounts cannot go away; anything else is not a mount point.
Ret sys_unmount(Kernel& k, const uint32_t* a) {
    std::string g = k.vfs.canonical(k.gpath(a[0]), "/");
    if (g == "/" || g == "/private/var") return Ret::fail(EBUSY);
    return Ret::fail(EINVAL);
}
// mount(type, dir, flags, data): `mount -vat nonfs` at boot re-mounts the fstab entries
// (disk0s1 on / read-only, disk0s2 on /private/var). Both fake mounts exist already: accept
// hfs on those two, refuse anything else.
Ret sys_mount(Kernel& k, const uint32_t* a) {
    std::string type = k.str(a[0]);
    std::string g = k.vfs.canonical(k.gpath(a[1]), "/");
    if (k.trace) fprintf(stderr, "[bsd] mount(%s, %s, 0x%x)\n", type.c_str(), g.c_str(), a[2]);
    if (type == "hfs" && (g == "/" || g == "/private/var")) return Ret::ok(0);
    return Ret::fail(EPERM);
}
Ret sys_ok(Kernel&, const uint32_t*) { return Ret::ok(0); }

// chmod_extended / fchmod_extended (path|fd, uid, gid, mode, xsecurity): the mode part goes to
// the plain chmod/fchmod (mode -1 = unchanged); owner and ACL are accepted and dropped, as
// chown and the *_extended stats already treat them (no ACLs here).
BsdFn g_chmod, g_fchmod;
Ret chmod_ext(BsdFn fn, Kernel& k, const uint32_t* a) {
    if ((int32_t)a[3] == -1 || !fn) return Ret::ok(0);
    uint32_t b[8] = {a[0], a[3] & 07777};
    return fn(k, b);
}
Ret sys_chmod_extended(Kernel& k, const uint32_t* a) { return chmod_ext(g_chmod, k, a); }
Ret sys_fchmod_extended(Kernel& k, const uint32_t* a) { return chmod_ext(g_fchmod, k, a); }

}  // namespace

void register_bsd_extra(SyscallTable& t) {
    t.bsd[55] = sys_reboot;
    t.bsd[159] = sys_unmount;
    t.bsd[167] = sys_mount;
    t.bsd[234] = sys_getxattr;
    t.bsd[235] = sys_fgetxattr;
    t.bsd[236] = sys_setxattr;
    t.bsd[237] = sys_fsetxattr;
    t.bsd[238] = sys_removexattr;
    t.bsd[239] = sys_fremovexattr;
    t.bsd[240] = sys_listxattr;
    t.bsd[241] = sys_flistxattr;
    t.bsd[268] = sys_sem_open;
    t.bsd[269] = sys_sem_close;
    t.bsd[270] = sys_sem_unlink;
    t.bsd[271] = sys_sem_wait;
    t.bsd[272] = sys_sem_trywait;
    t.bsd[273] = sys_sem_post;
    t.bsd[420] = sys_sem_wait;   // sem_wait_nocancel
    if (t.bsd.count(15)) g_chmod = t.bsd[15];
    if (t.bsd.count(124)) g_fchmod = t.bsd[124];
    t.bsd[282] = sys_chmod_extended;
    t.bsd[283] = sys_fchmod_extended;
    // SpringBoard suspends background apps and asks memory pressure questions. Accepted as
    // no-ops: suspended apps keep running (their threads mostly sit in mach_msg anyway).
    t.bsd[430] = sys_pid_suspend;
    t.bsd[431] = sys_pid_resume;
    t.bsd[434] = sys_ok;         // pid_hibernate
    t.bsd[435] = sys_ok;         // pid_shutdown_sockets
}

}  // namespace kern
