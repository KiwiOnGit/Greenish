#include <cstddef>
// BSD file syscalls. Guest fds are host fds (pass-through); paths go through the Vfs.
// Struct layouts are translated by hand: ILP32 armv7 with 4-byte aligned 64-bit fields.
#include <dirent.h>
#include <fcntl.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <vector>
#include <map>
#include <mutex>
#include <set>
#include <algorithm>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <termios.h>
#include "profile/profile.h"
#include <cstring>
#include <thread>
#include <chrono>
#include <sys/time.h>
#ifdef __APPLE__
#include <sys/xattr.h>
#endif

#include "kern/abi64.h"
#include "hid/gps.h"
#include "kern/kernel.h"
#include "net/net.h"
#include "kern/stats.h"
#include "kern/hostio.h"
#include "kern/pty.h"
#include "kern/guest_abi.h"
#include "kern/vfsops.h"

namespace kern {
bool conninfo_ioctl(Kernel& k, int hfd, uint32_t req, uint32_t arg, Ret& r);   // kern/bsd_net.cpp
std::string open_write_path(Kernel& k, const std::string& g, const std::string& cwd, int flags);
namespace {

#pragma pack(push, 4)
struct gtimespec { int32_t sec, nsec; };
struct gstat {  // struct stat (32-bit ino), 96 bytes
    int32_t dev; uint32_t ino; uint16_t mode, nlink; uint32_t uid, gid; int32_t rdev;
    gtimespec at, mt, ct;
    int64_t size, blocks; int32_t blksize; uint32_t flags, gen; int32_t lspare; int64_t qspare[2];
};
struct gstat64 {  // struct stat64, 108 bytes
    int32_t dev; uint16_t mode, nlink; uint64_t ino; uint32_t uid, gid; int32_t rdev;
    gtimespec at, mt, ct, bt;
    int64_t size, blocks; int32_t blksize; uint32_t flags, gen; int32_t lspare; int64_t qspare[2];
};
#pragma pack(pop)
static_assert(sizeof(gstat) == 96);
static_assert(sizeof(gstat64) == 108);

#pragma pack(push, 4)
struct gflock { int64_t start, len; int32_t pid; int16_t type, whence; };   // struct flock (24 bytes)
struct gfstore { uint32_t flags; int32_t posmode; int64_t offset, length, bytesalloc; };   // fstore_t (32)
struct glog2phys { uint32_t flags; int64_t contigbytes, devoffset; };       // struct log2phys (20)
struct gtermios { uint32_t iflag, oflag, cflag, lflag; uint8_t cc[20]; uint32_t ispeed, ospeed; };   // armv7 (44)
#pragma pack(pop)
static_assert(sizeof(gflock) == 24 && sizeof(gfstore) == 32 && sizeof(glog2phys) == 20 && sizeof(gtermios) == 44);

// A vnode-backed fd (xnu fp_getfvp): not a socket, pipe-less psem/net object or kqueue. Fills `st`.
bool is_vnode(HostFile& f, struct stat* st = nullptr) {
    struct stat tmp;
    if (f.fd < 0 || f.net || f.psem || f.kqueue) return false;
    if (hostio::fstat(f.fd, st ? st : &tmp) < 0) return false;
    return !S_ISSOCK((st ? st : &tmp)->st_mode);
}

// Data-protection class per host file (st_dev, st_ino), see fcntl F_SETPROTECTIONCLASS.
static std::mutex prot_mu;
static std::map<std::pair<dev_t, ino_t>, int> prot_class;

// Guest owner and mode of an overlay file. The host user owns every host file and honours the mode bits;
// guest root owns what it likes and ignores them (dpkg creates dirs and files with mode 0 and fills them
// before chmod). So the host file always carries owner rw (rwx for dirs) on top of the guest mode, and the
// guest values live in a host xattr (it follows the inode: rename, link, rootfs copy-up keep it). A file
// without the xattr is root:root with its host mode. Rootfs files never have one.
struct GAttr { uint32_t uid = 0, gid = 0, mode = 0; };
static constexpr const char* kAttrXattr = "com.purplish.attr";
static mode_t host_mode(uint32_t m, bool dir) { return (mode_t)((m & 07777) | (dir ? 0700 : 0600)); }
static bool attr_needed(const GAttr& a, bool dir) {   // does the host file not say it all?
    const uint32_t need = dir ? 0700 : 0600;
    return a.uid != 0 || a.gid != 0 || (a.mode & need) != need;
}
#ifdef __APPLE__
static bool attr_read(const std::string& h, int fd, GAttr& a) {
    uint32_t v[3];
    ssize_t r = fd >= 0 ? fgetxattr(fd, kAttrXattr, v, sizeof v, 0, 0) : getxattr(h.c_str(), kAttrXattr, v, sizeof v, 0, XATTR_NOFOLLOW);
    if (r != (ssize_t)sizeof v) return false;
    a.uid = v[0]; a.gid = v[1]; a.mode = v[2];
    return true;
}
static void attr_store(const std::string& h, int fd, const GAttr& a, bool dir, bool had) {
    if (attr_needed(a, dir)) {
        uint32_t v[3] = {a.uid, a.gid, a.mode};
        if (fd >= 0) fsetxattr(fd, kAttrXattr, v, sizeof v, 0, 0); else setxattr(h.c_str(), kAttrXattr, v, sizeof v, 0, XATTR_NOFOLLOW);
    } else if (had) {
        if (fd >= 0) fremovexattr(fd, kAttrXattr, 0); else removexattr(h.c_str(), kAttrXattr, XATTR_NOFOLLOW);
    }
}
#else
static bool attr_read(const std::string&, int, GAttr&) { return false; }
static void attr_store(const std::string&, int, const GAttr&, bool, bool) {}
#endif
// A file the guest just created (host file `h` or open fd) with `mode`: owner is the caller.
static void attr_created(Kernel& k, const std::string& h, int fd, uint32_t mode, bool dir) {
    GAttr a{k.task().euid, k.task().egid, mode & 07777};
    attr_store(h, fd, a, dir, false);
}
// chmod / chown on an overlay file (path `h`, or fd >= 0). uid/gid of -1 keep the value.
static void attr_change(const std::string& h, int fd, int64_t mode, int64_t uid, int64_t gid, bool follow = true) {
    struct stat st;
    if ((fd >= 0 ? fstat(fd, &st) : follow ? stat(h.c_str(), &st) : lstat(h.c_str(), &st)) != 0) return;
    bool dir = S_ISDIR(st.st_mode);
    GAttr a;
    bool had = attr_read(h, fd, a);
    if (!had) a.mode = st.st_mode & 07777;
    if (mode >= 0) a.mode = (uint32_t)mode & 07777;
    if (uid >= 0) a.uid = (uint32_t)uid;
    if (gid >= 0) a.gid = (uint32_t)gid;
    if (mode >= 0 && !S_ISLNK(st.st_mode)) {
        if (fd >= 0) fchmod(fd, host_mode(a.mode, dir)); else chmod(h.c_str(), host_mode(a.mode, dir));
    }
    attr_store(h, fd, a, dir, had);
}

template <typename T>
void fill_common(T& g, const struct stat& s, const GAttr* ga = nullptr) {
    g.dev = (int32_t)s.st_dev; g.mode = s.st_mode; g.nlink = (uint16_t)s.st_nlink;
    // The rootfs is mounted with ownership ignored (files show as the host user): report root.
    g.uid = s.st_uid == getuid() ? 0 : s.st_uid; g.gid = s.st_uid == getuid() ? 0 : s.st_gid; g.rdev = (int32_t)s.st_rdev;
    if (ga) { g.uid = ga->uid; g.gid = ga->gid; g.mode = (uint16_t)((s.st_mode & ~07777) | (ga->mode & 07777)); }
    g.at = {(int32_t)s.st_atimespec.tv_sec, (int32_t)s.st_atimespec.tv_nsec};
    g.mt = {(int32_t)s.st_mtimespec.tv_sec, (int32_t)s.st_mtimespec.tv_nsec};
    g.ct = {(int32_t)s.st_ctimespec.tv_sec, (int32_t)s.st_ctimespec.tv_nsec};
    g.size = s.st_size; g.blocks = s.st_blocks; g.blksize = s.st_blksize; g.flags = IOS_USER_ST_FLAGS(s); g.gen = 0;
}

// arm64 layouts (natural alignment, 16-byte timespec): struct stat64 144 bytes, struct stat (32-bit ino) 120 bytes.
struct gts64 { int64_t sec, nsec; };
struct gstat64_a64 {
    int32_t dev; uint16_t mode, nlink; uint64_t ino; uint32_t uid, gid; int32_t rdev;
    gts64 at, mt, ct, bt;
    int64_t size, blocks; int32_t blksize; uint32_t flags, gen; int32_t lspare; int64_t qspare[2];
};
struct gstat_a64 {
    int32_t dev; uint32_t ino; uint16_t mode, nlink; uint32_t uid, gid; int32_t rdev;
    gts64 at, mt, ct;
    int64_t size, blocks; int32_t blksize; uint32_t flags, gen; int32_t lspare; int64_t qspare[2];
};
static_assert(sizeof(gstat64_a64) == 144 && offsetof(gstat64_a64, at) == 32 && offsetof(gstat64_a64, size) == 96);
static_assert(sizeof(gstat_a64) == 120 && offsetof(gstat_a64, at) == 24);

template <typename T>
static void fill_a64(T& g, const struct stat& s, const GAttr* ga = nullptr) {
    g.dev = (int32_t)s.st_dev; g.mode = s.st_mode; g.nlink = (uint16_t)s.st_nlink;
    g.uid = s.st_uid == getuid() ? 0 : s.st_uid; g.gid = s.st_uid == getuid() ? 0 : s.st_gid; g.rdev = (int32_t)s.st_rdev;
    g.at = {s.st_atimespec.tv_sec, s.st_atimespec.tv_nsec};
    g.mt = {s.st_mtimespec.tv_sec, s.st_mtimespec.tv_nsec};
    g.ct = {s.st_ctimespec.tv_sec, s.st_ctimespec.tv_nsec};
    g.size = s.st_size; g.blocks = s.st_blocks; g.blksize = s.st_blksize; g.flags = IOS_USER_ST_FLAGS(s); g.gen = 0;
    if (ga) { g.uid = ga->uid; g.gid = ga->gid; g.mode = (uint16_t)((s.st_mode & ~07777) | (ga->mode & 07777)); }
}

Ret put_stat(Kernel& k, uint32_t buf, const struct stat& s, bool is64, const GAttr* ga = nullptr) {
    if (k.mem().is64) {   // 64-bit task (kern/abi64.h)
        if (is64) {
            gstat64_a64 g{}; fill_a64(g, s, ga); g.ino = s.st_ino;
            g.bt = {s.st_birthtimespec.tv_sec, s.st_birthtimespec.tv_nsec};
            if (!k.mem().write(buf, &g, sizeof g)) return Ret::fail(EFAULT);
        } else {
            gstat_a64 g{}; fill_a64(g, s, ga); g.ino = (uint32_t)s.st_ino;
            if (!k.mem().write(buf, &g, sizeof g)) return Ret::fail(EFAULT);
        }
        return Ret::ok(0);
    }
    if (is64) {
        gstat64 g{}; fill_common(g, s, ga); g.ino = s.st_ino;
        g.bt = {(int32_t)s.st_birthtimespec.tv_sec, (int32_t)s.st_birthtimespec.tv_nsec};
        if (!k.mem().write(buf, &g, sizeof g)) return Ret::fail(EFAULT);
    } else {
        gstat g{}; fill_common(g, s, ga); g.ino = (uint32_t)s.st_ino;
        if (!k.mem().write(buf, &g, sizeof g)) return Ret::fail(EFAULT);
    }
    return Ret::ok(0);
}

Ret sys_read(Kernel& k, const uint32_t* a) {
    if (!k.mem().is_mapped(a[1]) && a[2]) return Ret::fail(EFAULT);
    mem::GuestSpan buf(k.mem(), a[1], a[2], false, true);
    ssize_t n = hostio::read(k.hfd(a[0]), buf.data(), a[2]);
    buf.done(n);
    if (stats::on && n > 0) stats::fd_read(k.hfd(a[0]), -1, n);
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
Ret sys_write(Kernel& k, const uint32_t* a) {
    if (!k.mem().is_mapped(a[1]) && a[2]) return Ret::fail(EFAULT);
    if (Ret r; net::write_hook(k, a[0], a[1], a[2], r)) return r;   // PF_ROUTE / PF_SYSTEM (net/)
    mem::GuestSpan buf(k.mem(), a[1], a[2], true, false);
    if (auto f = k.task().fds.get((int)a[0]); f && f->pty) {   // pty line discipline (kern/pty.cpp)
        Ret r;
        pty::write_hook(k, *f, buf.data(), a[2], r);
        return r;
    }
    ssize_t n = hostio::write(k.hfd(a[0]), buf.data(), a[2]);
    // Debug knob: IOSUSER_ECHO_STDERR=1 copies every guest write to fd 2 to host stderr (daemons'
    // stderr is usually a launchd pipe or /dev/null, which hides assertion messages).
    static const bool echo = getenv("IOSUSER_ECHO_STDERR") != nullptr;
    static const bool aslEcho = getenv("IOSUSER_ECHO_ASL") != nullptr;   // asl_input messages; README debug aids
    if (aslEcho && n > 16 && memmem(buf.data(), (size_t)n, "[Sender ", 8))
        fprintf(stderr, "[asl %d] %.*s\n", k.task().pid, (int)std::min<ssize_t>(n, 1024), (const char*)buf.data());
    if (echo && a[0] == 2 && n > 0)
        fprintf(stderr, "[stderr %d] %.*s\n", k.task().pid, (int)std::min<ssize_t>(n, 1024), (const char*)buf.data());
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
Ret sys_pread(Kernel& k, const uint32_t* a) {
    int64_t off = (int64_t)((uint64_t)a[3] | ((uint64_t)a[4] << 32));
    mem::GuestSpan buf(k.mem(), a[1], a[2], false, true);
    ssize_t n = hostio::pread(k.hfd(a[0]), buf.data(), a[2], off);
    buf.done(n);
    if (stats::on && n > 0) stats::fd_read(k.hfd(a[0]), off, n);
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
Ret sys_pwrite(Kernel& k, const uint32_t* a) {
    int64_t off = (int64_t)((uint64_t)a[3] | ((uint64_t)a[4] << 32));
    mem::GuestSpan buf(k.mem(), a[1], a[2], true, false);
    ssize_t n = hostio::pwrite(k.hfd(a[0]), buf.data(), a[2], off);
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
Ret sys_writev(Kernel& k, const uint32_t* a) {
    if ((int32_t)a[2] < 0 || a[2] > 1024 /* UIO_MAXIOV */) return Ret::fail(EINVAL);
    std::vector<iovec> iov(a[2]);
    std::vector<mem::GuestSpan> sp;
    sp.reserve(a[2]);
    for (uint32_t i = 0; i < a[2]; i++) {
        uint32_t b, l;
        abi64::iov_at(k.mem(), a[1], i, b, l);
        sp.emplace_back(k.mem(), b, l, true, false);
        iov[i] = {sp.back().data(), l};
    }
    if (auto f = k.task().fds.get((int)a[0]); f && f->pty) {   // pty: one gathered write through the line discipline
        std::string all;
        for (auto& v : iov) all.append((const char*)v.iov_base, v.iov_len);
        Ret r;
        pty::write_hook(k, *f, all.data(), all.size(), r);
        return r;
    }
    ssize_t n = hostio::writev(k.hfd(a[0]), iov.data(), (int)a[2]);
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
Ret sys_readv(Kernel& k, const uint32_t* a) {
    if ((int32_t)a[2] < 0 || a[2] > 1024 /* UIO_MAXIOV */) return Ret::fail(EINVAL);
    std::vector<iovec> iov(a[2]);
    std::vector<mem::GuestSpan> sp;
    sp.reserve(a[2]);
    for (uint32_t i = 0; i < a[2]; i++) {
        uint32_t b, l;
        abi64::iov_at(k.mem(), a[1], i, b, l);
        sp.emplace_back(k.mem(), b, l, false, true);
        iov[i] = {sp.back().data(), l};
    }
    ssize_t n = hostio::readv(k.hfd(a[0]), iov.data(), (int)a[2]);
    for (size_t i = 0, left = n > 0 ? (size_t)n : 0; i < sp.size(); i++) { size_t c = std::min(left, iov[i].iov_len); sp[i].done((long)c); left -= c; }
    if (stats::on && n > 0) stats::fd_read(k.hfd(a[0]), -1, n);
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
// /dev/fsevents (xnu bsd/vfs/vfs_fsevents.c). fseventsd opens it, FSEVENTS_CLONE makes a watcher fd and
// its reader thread blocks in read() on that fd. At shutdown its SIGTERM handler closes the clone fd;
// xnu's fseventsf_drain then sets WATCHER_CLOSING and fmod_watch returns 0, so the reader wakes, sees the
// flag and exits. Without the device the reader thread gives up at start and fseventsd never exits
// (launchd's 20 s exit timeout, then SIGKILL). No events are generated yet: a clone is a host pipe
// whose write end the host holds, and closing the clone (last reference) closes the write end, which
// wakes a blocked read() with EOF (0 bytes, as fmod_watch returns for a closing watcher).
static const char kFseventsDev[] = "/dev/fsevents";
static bool fsevents_open(Kernel& k, const std::string& g, int flags, Ret& r) {
    if (k.vfs.normalize(g, k.task().cwd) != kFseventsDev) return false;
    int fd = open("/dev/null", O_RDONLY);
    if (fd < 0) { r = Ret::fail(errno); return true; }
    auto f = std::make_shared<HostFile>(fd);
    f->gpath = kFseventsDev;
    int gfd = k.task().fds.install(f, 0, (flags & O_CLOEXEC) != 0);
    r = gfd < 0 ? Ret::fail(EMFILE) : Ret::ok(gfd);
    return true;
}
static bool fsevents_ioctl(Kernel& k, HostFile& f, uint32_t cmd, uint32_t arg, Ret& r) {
    if (f.gpath != kFseventsDev) return false;
    if (!f.fsev) {
        // The device itself: only FSEVENTS_CLONE _IOW('s', 1, fsevent_clone_args {int8_t* event_list;
        // int32_t num_events, event_queue_depth; int32_t* fd}).
        // LP64 (64-bit fseventsd): 24 bytes {event_list @0, num_events @8, depth @12, fd @16}, so the command
        // number is 0x80187301.
        uint32_t nev, depth, pfd;
        if (cmd == 0x80107301) { nev = k.mem().r32(arg + 4); depth = k.mem().r32(arg + 8); pfd = k.mem().r32(arg + 12); }
        else if (cmd == 0x80187301 && k.mem().is64) { nev = k.mem().r32(arg + 8); depth = k.mem().r32(arg + 12); pfd = (uint32_t)abi64::win(k.mem().r64(arg + 16)); }
        else { r = Ret::fail(EINVAL); return true; }
        if ((int32_t)nev < 0 || nev > 4096) { r = Ret::fail(EINVAL); return true; }
        int p[2];
        if (hostio::pipe(p) < 0) { r = Ret::fail(errno); return true; }   // as sys_pipe
        auto c = std::make_shared<HostFile>(p[0]);
        c->gpath = kFseventsDev;
        int w = p[1];
        c->fsev = std::shared_ptr<void>(new int(w), [](void* q) { int* pw = (int*)q; hostio::close(*pw); delete pw; });
        int gfd = k.task().fds.install(c);
        if (gfd < 0) { r = Ret::fail(EMFILE); return true; }
        if (!k.mem().write(pfd, &gfd, 4)) { k.task().fds.close(gfd); r = Ret::fail(EFAULT); return true; }
        if (k.trace) fprintf(stderr, "[fsevents] %d clone -> fd %d (%u event types, depth %u)\n", k.task().pid, gfd, nev, depth);
        r = Ret::ok(0);
        return true;
    }
    // A clone (fseventsf_ioctl): FSEVENTS_GET_CURRENT_ID _IOR('s', 103, uint64_t) gets the last event id;
    // WANT_COMPACT_EVENTS (101), WANT_EXTENDED_INFO (102), DEVICE_FILTER (100), UNMOUNT_PENDING_ACK (104)
    // only change what later events look like. FIONBIO / FIONREAD were handled above.
    switch (cmd) {
    case 0x40087367: { uint64_t id = 0; r = k.mem().write(arg, &id, 8) ? Ret::ok(0) : Ret::fail(EFAULT); return true; }
    case 0x20007365: case 0x20007366: case 0x80047368: r = Ret::ok(0); return true;
    }
    if (((cmd >> 8) & 0xff) == 's' && (cmd & 0xff) == 100) { r = Ret::ok(0); return true; }   // DEVICE_FILTER
    r = Ret::fail(EINVAL);
    return true;
}

// /dev/pf and /dev/pfm (iOS 8+, xnu bsd/net/pf_ioctl.c): pfd opens /dev/pfm and exits 2 without it, and
// misd's PFUserDeleteRules then waits on pfd forever, so wifid, mediaserverd, backboardd and SpringBoard
// wait behind it (no first frame). No packet filter here: every ioctl succeeds and output-only (_IOR)
// arguments read back zeroed; _IOWR arguments keep what the caller passed.
static bool pf_dev(const std::string& g) { return g == "/dev/pf" || g == "/dev/pfm"; }
static bool pf_open(Kernel& k, const std::string& g, int flags, Ret& r) {
    if (!profile::ios8plus()) return false;
    std::string n = k.vfs.normalize(g, k.task().cwd);
    if (!pf_dev(n)) return false;
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) { r = Ret::fail(errno); return true; }
    auto f = std::make_shared<HostFile>(fd);
    f->gpath = n;
    int gfd = k.task().fds.install(f, 0, (flags & O_CLOEXEC) != 0);
    r = gfd < 0 ? Ret::fail(EMFILE) : Ret::ok(gfd);
    return true;
}
static bool pf_ioctl(Kernel& k, HostFile& f, uint32_t cmd, uint32_t arg, Ret& r) {
    if (!pf_dev(f.gpath)) return false;
    uint32_t len = (cmd >> 16) & 0x1fff;
    if ((cmd & 0xc0000000u) == 0x40000000u && len && arg) {   // IOC_OUT only
        std::vector<uint8_t> z(len, 0);
        if (!k.mem().write(arg, z.data(), len)) { r = Ret::fail(EFAULT); return true; }
    }
    if (k.trace) fprintf(stderr, "[pf] %d ioctl 0x%08x -> 0\n", k.task().pid, cmd);
    r = Ret::ok(0);
    return true;
}

static bool in_overlay(Kernel& k, const std::string& h);
Ret sys_open(Kernel& k, const uint32_t* a) {
    std::string g = k.gpath(a[0]);
    int flags = (int)a[1];
    if (Ret r; net::open_hook(k, g, flags, r)) return r;   // /dev/bpf* (net/)
    if (Ret r; fsevents_open(k, g, flags, r)) return r;
    if (Ret r; pf_open(k, g, flags, r)) return r;
    if (Ret r; pty::open_hook(k, g, flags, r)) return r;   // /dev/ptmx, /dev/ttysNNN, /dev/tty (kern/pty.cpp)
    if (Ret r; gps::open_hook(k, g, flags, r)) return r;   // host location as NMEA for locationd (hid/gps.h)
    bool wr = (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
    bool nofollow = flags & O_NOFOLLOW;
    std::string h = wr ? open_write_path(k, g, k.task().cwd, flags) : k.vfs.resolve(g, k.task().cwd, !nofollow);
    int fd = Vfs::open_bt_uart(h);
    bool fresh = false;
    if (fd == -2) {
        if (flags & O_CREAT) { struct stat ex; fresh = lstat(h.c_str(), &ex) != 0; }
        fd = open(h.c_str(), flags & ~O_CLOEXEC, (mode_t)((a[2] & ~k.task().umask) | 0600));
        if (fd >= 0 && fresh) attr_created(k, h, fd, a[2] & ~k.task().umask, false);
    }   // owner rw: guest root ignores mode bits (dpkg creates with 0)
    else if (fd >= 0) fcntl(fd, F_SETFL, flags & O_NONBLOCK);   // dups share one description: set it per open
    // Root ignores mode bits (xnu vnode_authorize: suser passes DAC). The host user does not: open with the owner
    // bits added, then put the mode back. backupd (root) creates /tmp/RestoreFromBackupLock with open(O_CREAT) and no
    // mode, so the file gets stack junk (e.g. 0140); every later backupd then died on "Permission denied".
    if (fd < 0 && errno == EACCES && k.task().euid == 0) {
        struct stat st;
        if (stat(h.c_str(), &st) == 0 && st.st_uid == getuid() && !S_ISDIR(st.st_mode) && in_overlay(k, h)) {
            mode_t m = st.st_mode & 07777;
            chmod(h.c_str(), m | 0600);
            fd = open(h.c_str(), flags & ~O_CLOEXEC, (mode_t)(a[2] & ~k.task().umask));
            int e = errno;
            chmod(h.c_str(), m);
            errno = e;
        }
    }
    // /dev/console -> host /dev/stderr: reopening it O_RDWR fails when stderr is a write-only file (a log redirect);
    // the guest console is ours to give, so hand out the host stderr itself (iPhone OS 1.0 launchd opens it O_RDWR).
    // In the iOS app sandbox /dev/stderr does not open at all (ENOENT): same fallback, /dev/null as the last resort.
    if (fd < 0 && (errno == EACCES || errno == ENOENT || errno == EPERM) && h == "/dev/stderr") {
        fd = dup(STDERR_FILENO);
        if (fd < 0) fd = open("/dev/null", O_RDWR);
    }
    // No controlling terminal: xnu says ENXIO. The host's /dev/tty says EPERM in the iOS app sandbox.
    if (fd < 0 && errno == EPERM && g == "/dev/tty") errno = ENXIO;
    if (k.trace || fd < 0) fprintf(stderr, "[vfs] %d open %s -> %s = %d%s\n", k.task().pid, g.c_str(), h.c_str(), fd, fd < 0 ? strerror(errno) : "");
    if (fd < 0) return Ret::fail(errno);
    auto f = std::make_shared<HostFile>(fd);
    f->gpath = k.vfs.canonical(g, k.task().cwd);
    int gfd = k.task().fds.install(f, 0, (flags & O_CLOEXEC) != 0);
    if (gfd < 0) return Ret::fail(EMFILE);   // f closes the host fd
    return Ret::ok(gfd);
}
// POSIX shm objects live as files under the overlay's /private/var/shm; MAP_SHARED maps the
// host file shared, so every task mapping it sees the same pages.
static std::string shm_path(Kernel& k, uint32_t name) {
    std::string n = k.str(name);
    for (char& c : n) if (c == '/') c = '_';
    std::string h = k.vfs.resolve_write("/private/var/shm/" + n);
    // xnu's shm namespace is not in the filesystem: make the backing dir if this overlay lacks it.
    if (size_t sl = h.rfind('/'); sl != std::string::npos) mkdir(h.substr(0, sl).c_str(), 0755);
    return h;
}
Ret sys_shm_open(Kernel& k, const uint32_t* a) {
    std::string h = shm_path(k, a[0]);
    int fd = open(h.c_str(), (int)a[1], (mode_t)a[2]);
    if (k.trace || fd < 0) {
        static std::atomic<int> nfail{0};
        if (k.trace || fd >= 0 || nfail++ < 3) fprintf(stderr, "[vfs] shm_open %s -> %d (flags 0x%x, lr 0x%x)\n", h.c_str(), fd, a[1], k.cpu().reg(14));
    }
    if (fd < 0) return Ret::fail(errno);
    int gfd = k.new_fd(fd);
    if (gfd < 0) return Ret::fail(EMFILE);   // new_fd's HostFile closed the host fd
    return Ret::ok(gfd);
}
Ret sys_shm_unlink(Kernel& k, const uint32_t* a) {
    return unlink(shm_path(k, a[0]).c_str()) < 0 ? Ret::fail(errno) : Ret::ok(0);
}
Ret sys_ftruncate(Kernel& k, const uint32_t* a) {
    int64_t len = (int64_t)((uint64_t)a[1] | ((uint64_t)a[2] << 32));
    return hostio::ftruncate(k.hfd(a[0]), len) < 0 ? Ret::fail(errno) : Ret::ok(0);
}
Ret sys_close(Kernel& k, const uint32_t* a) {
    return k.task().fds.close((int)a[0]) ? Ret::ok(0) : Ret::fail(EBADF);
}
Ret sys_access(Kernel& k, const uint32_t* a) {
    std::string h = k.hpath(a[0]);
    int amode = (int)a[1] & ~W_OK;  // rootfs is read-only on the host; pretend writable
    // iPhone OS 3.0 on the 2G/3G (S5L8900, MBX): QuartzCore's M2Display picks its window server by context probe
    // (7A341 CA::WindowServer::M2Display ctor): an ES 2.0 context gives EAGLServer, else MBXServer, which renders
    // and swaps through the MBX 2D unit (MBX2D.framework, AppleMBXDevice; not emulated: jump to NULL in
    // RenderMBX2D::fill_opaque, abort in add_swap_token). The guest GL override grants ES 2.0 only where
    // OpenGLES.framework/GLEngine.bundle exists (the SGX boards), so here it exists for SpringBoard alone, the
    // process that hosts the 3.x window server; apps still see the 3G's ES 1.1.
    if (!strncmp(profile::os().version, "3.0", 3) && k.gpath(a[0]) == "/System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle" &&
        k.task().exe.find("/SpringBoard.app/SpringBoard") != std::string::npos)
        return Ret::ok(0);
    // X_OK from the mode bits: the iOS app sandbox answers access(X_OK) with EPERM, and
    // MobileTerminal then finds no login or shell it can run.
    if (amode & X_OK) {
        struct stat st;
        if (stat(h.c_str(), &st) < 0) return Ret::fail(errno);
        if (!S_ISDIR(st.st_mode) && !(st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH))) return Ret::fail(EACCES);
        amode &= ~X_OK;
        if (!amode) return Ret::ok(0);
    }
    return access(h.c_str(), amode) < 0 ? Ret::fail(errno) : Ret::ok(0);
}
// What the guest sees for a path it reached: one st_dev per fake mount, and the fake disk
// nodes as block (disk0sN) / char (rdisk0sN) devices, major 14 as on the device.
static void guest_stat(Kernel& k, const std::string& g, struct stat& s) {
    if (g.empty()) return;
    if (int d = Vfs::disk_dev(g)) {
        s.st_mode = ((d & 0x10) ? S_IFCHR : S_IFBLK) | 0640;
        s.st_rdev = makedev(14, d & 0xf);
        s.st_size = 0; s.st_blocks = 0; s.st_nlink = 1;
        s.st_dev = k.vfs.guest_dev("/dev");
        return;
    }
    s.st_dev = k.vfs.guest_dev(g);
}
Ret do_stat(Kernel& k, const uint32_t* a, bool is64, bool l) {
    if (struct stat ps; pty::stat_hook(k, k.str(a[0]), ps)) return put_stat(k, a[1], ps, is64);
    std::string g;
    std::string h = k.vfs.resolve(k.str(a[0]), k.task().cwd, !l, &g);
    struct stat s;
    if ((l ? lstat(h.c_str(), &s) : stat(h.c_str(), &s)) < 0) {
        if (k.trace) fprintf(stderr, "[vfs] %d %sstat %s -> %s\n", k.task().pid, l ? "l" : "", g.c_str(), strerror(errno));
        return Ret::fail(errno);
    }
    if (k.trace) fprintf(stderr, "[vfs] %d %sstat %s\n", k.task().pid, l ? "l" : "", g.c_str());
    if (h[0] == '/' && (h.rfind(k.vfs.root, 0) == 0 || (!k.vfs.overlay.empty() && h.rfind(k.vfs.overlay, 0) == 0))) guest_stat(k, g, s);
    GAttr ga;
    bool has = !k.vfs.overlay.empty() && h.rfind(k.vfs.overlay + "/", 0) == 0 && attr_read(h, -1, ga);
    return put_stat(k, a[1], s, is64, has ? &ga : nullptr);
}
Ret sys_stat(Kernel& k, const uint32_t* a) { return do_stat(k, a, false, false); }
Ret sys_lstat(Kernel& k, const uint32_t* a) { return do_stat(k, a, false, true); }
Ret sys_stat64(Kernel& k, const uint32_t* a) { return do_stat(k, a, true, false); }
Ret sys_lstat64(Kernel& k, const uint32_t* a) { return do_stat(k, a, true, true); }
Ret do_fstat(Kernel& k, const uint32_t* a, bool is64) {
    struct stat s;
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (hostio::fstat(f->fd, &s) < 0) return Ret::fail(errno);
    if (S_ISREG(s.st_mode) || S_ISDIR(s.st_mode)) guest_stat(k, f->gpath, s);
    pty::fstat_hook(*f, s);
    GAttr ga;
    bool has = f->fd >= 0 && !f->pty && (S_ISREG(s.st_mode) || S_ISDIR(s.st_mode) || S_ISFIFO(s.st_mode)) && attr_read("", f->fd, ga);
    return put_stat(k, a[1], s, is64, has ? &ga : nullptr);
}
Ret sys_fstat(Kernel& k, const uint32_t* a) { return do_fstat(k, a, false); }
Ret sys_fstat64(Kernel& k, const uint32_t* a) { return do_fstat(k, a, true); }
// stat64_extended / lstat64_extended / fstat64_extended(path|fd, ub, xsecurity, xsecurity_size):
// stat64 plus an ACL buffer; no ACLs here, so the size is 0 (the media library stats its files
// this way).
Ret no_acl(Kernel& k, uint32_t sizep, Ret r) { if (!r.err && sizep) k.mem().w32(sizep, 0); return r; }
Ret sys_stat64_ext(Kernel& k, const uint32_t* a) { return no_acl(k, a[3], do_stat(k, a, true, false)); }
Ret sys_lstat64_ext(Kernel& k, const uint32_t* a) { return no_acl(k, a[3], do_stat(k, a, true, true)); }
Ret sys_fstat64_ext(Kernel& k, const uint32_t* a) { return no_acl(k, a[3], do_fstat(k, a, true)); }
Ret sys_lseek(Kernel& k, const uint32_t* a) {
    int64_t off = (int64_t)((uint64_t)a[1] | ((uint64_t)a[2] << 32));
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (f->listed) {   // directory listing: the offset is an index into the snapshot
        if (a[3] == SEEK_SET && off == 0) { f->listed = false; f->ents.clear(); f->dpos = 0; return Ret::ok64(0); }   // rewinddir: relist
        int64_t np = a[3] == SEEK_SET ? off : a[3] == SEEK_CUR ? (int64_t)f->dpos + off : a[3] == SEEK_END ? (int64_t)f->ents.size() + off : -1;
        if (np < 0) return Ret::fail(EINVAL);
        f->dpos = (size_t)np;
        return Ret::ok64(np);
    }
    off_t r = hostio::lseek(f->fd, off, (int)a[3]);
    return r < 0 ? Ret::fail(errno) : Ret::ok64(r);
}
Ret sys_readlink(Kernel& k, const uint32_t* a) {
    std::string h = k.hpath(a[0], false);
    mem::GuestSpan buf(k.mem(), a[1], a[2], false, true);
    ssize_t n = readlink(h.c_str(), (char*)buf.data(), a[2]);
    buf.done(n);
    return n < 0 ? Ret::fail(errno) : Ret::ok(n);
}
// fcntl F_SETLK / F_SETLKW (wait) on the shared record-lock table (kern/fd.cpp).
static bool flock_range(Kernel& k, HostFile& f, const struct stat& st, const gflock& fl, int64_t& start, int64_t& end) {
    int64_t base = 0;
    if (fl.whence == SEEK_CUR) { off_t c = hostio::lseek(f.fd, 0, SEEK_CUR); base = c < 0 ? 0 : c; }
    else if (fl.whence == SEEK_END) base = st.st_size;
    else if (fl.whence != SEEK_SET) return false;
    start = base + fl.start;
    if (fl.len > 0) end = start + fl.len - 1;
    else if (fl.len == 0) end = INT64_MAX;
    else { end = start - 1; start += fl.len; }
    return start >= 0 && end >= start - 1;
}
// wait_ms: 0 = F_SETLK; < 0 = F_SETLKW; > 0 = F_SETLKWTIMEOUT (ETIMEDOUT when it runs out, as xnu).
static Ret do_setlk(Kernel& k, HostFile& f, uint32_t arg, int64_t wait_ms) {
    const bool wait = wait_ms != 0;
    struct stat st;
    if (!is_vnode(f, &st)) return Ret::fail(EBADF);
    gflock fl;
    if (!k.mem().read(arg, &fl, sizeof fl)) return Ret::fail(EFAULT);
    int acc = hostio::fcntl(f.fd, F_GETFL) & O_ACCMODE;
    if (fl.type == 1 /* F_RDLCK */) { if (acc == O_WRONLY) return Ret::fail(EBADF); }
    else if (fl.type == 3 /* F_WRLCK */) { if (acc == O_RDONLY) return Ret::fail(EBADF); }
    else if (fl.type != 2 /* F_UNLCK */) return Ret::fail(EINVAL);
    int64_t start, end;
    if (!flock_range(k, f, st, fl, start, end)) return Ret::fail(EINVAL);
    FdTable* ft = &k.task().fds;
#ifndef IOS_USER_COOPERATIVE
    // F_SETLKW: poll (no wait queue); gives up after ~10 s with EAGAIN rather than hang a thread forever.
    for (int tries = 0;; tries++) {
        int r = reclock_set(ft, k.task().pid, (uint64_t)st.st_dev, (uint64_t)st.st_ino, fl.type, start, end);
        if (r == 0) return Ret::ok(0);
        if (!wait) return Ret::fail(r);
        if (wait_ms > 0 && tries * 2 >= wait_ms) return Ret::fail(ETIMEDOUT);
        if (wait_ms < 0 && tries >= 5000) return Ret::fail(r);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
#else
    (void)wait;
    int r = reclock_set(ft, k.task().pid, (uint64_t)st.st_dev, (uint64_t)st.st_ino, fl.type, start, end);
    return r ? Ret::fail(r) : Ret::ok(0);
#endif
}
static Ret do_getlk(Kernel& k, HostFile& f, uint32_t arg) {
    struct stat st;
    if (!is_vnode(f, &st)) return Ret::fail(EBADF);
    gflock fl;
    if (!k.mem().read(arg, &fl, sizeof fl)) return Ret::fail(EFAULT);
    if (fl.type != 1 && fl.type != 2 && fl.type != 3) return Ret::fail(EINVAL);
    if (fl.whence != SEEK_SET && fl.whence != SEEK_CUR && fl.whence != SEEK_END) return Ret::fail(EINVAL);
    if (fl.whence == SEEK_SET && fl.start < 0) return Ret::fail(EINVAL);
    int64_t start, end;
    if (!flock_range(k, f, st, fl, start, end)) return Ret::fail(EINVAL);
    RecLock c;
    if (reclock_get(&k.task().fds, (uint64_t)st.st_dev, (uint64_t)st.st_ino, fl.type, start, end, &c)) {
        fl.type = c.type; fl.whence = SEEK_SET; fl.start = c.start;
        fl.len = c.end == INT64_MAX ? 0 : c.end - c.start + 1; fl.pid = c.pid;
    } else {
        fl.type = 2;   // F_UNLCK: nothing blocks it
    }
    return k.mem().write(arg, &fl, sizeof fl) ? Ret::ok(0) : Ret::fail(EFAULT);
}
Ret sys_fcntl(Kernel& k, const uint32_t* a) {
    int cmd = (int)a[1];
    FdTable& ft = k.task().fds;
    auto f = ft.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    switch (cmd) {
    case F_DUPFD: case gabi::F_DUPFD_CLOEXEC_: {
        int min = (int)a[2];
        if (min < 0 || (uint32_t)min >= ft.nofile_cur) return Ret::fail(EINVAL);
        int r = ft.install(f, min, cmd == gabi::F_DUPFD_CLOEXEC_);
        return r < 0 ? Ret::fail(EMFILE) : Ret::ok(r);
    }
    case F_GETFD: {
        std::lock_guard<std::mutex> g(ft.mu);
        return Ret::ok(ft.v[a[0]].cloexec ? FD_CLOEXEC : 0);
    }
    case F_SETFD: {
        std::lock_guard<std::mutex> g(ft.mu);
        ft.v[a[0]].cloexec = (a[2] & FD_CLOEXEC) != 0;
        return Ret::ok(0);
    }
    case F_GETFL: case F_SETFL: case gabi::F_GETOWN_: case gabi::F_SETOWN_: {
        int r = hostio::fcntl(f->fd, cmd, (int)a[2]);
        return r < 0 ? Ret::fail(errno) : Ret::ok(r);
    }
    case gabi::F_GETLK_: case 66 /* F_GETLKPID (CONFIG_EMBEDDED: same as F_GETLK) */: case 92 /* F_OFD_GETLK */:
        return do_getlk(k, *f, a[2]);
    case gabi::F_SETLK_: case 90 /* F_OFD_SETLK */: return do_setlk(k, *f, a[2], 0);
    case gabi::F_SETLKW_: case 91 /* F_OFD_SETLKW */: return do_setlk(k, *f, a[2], -1);
    case 10: case 93 /* F_OFD_SETLKWTIMEOUT */: {   // F_SETLKWTIMEOUT (xnu-2423, iOS 7+ SQLite)
        int32_t ts[2] = {};
        if (!abi64::read_tvs(k.mem(), a[2] + sizeof(gflock), ts, 1)) return Ret::fail(EFAULT);
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return Ret::fail(EINVAL);
        int64_t ms = (int64_t)ts[0] * 1000 + ts[1] / 1000000;
        return do_setlk(k, *f, a[2], ms > 0 ? ms : 0);
    }
    case 73: /* F_SETNOSIGPIPE */ case 74: /* F_GETNOSIGPIPE */ {
        struct stat st;
        bool sock = f->fd >= 0 && hostio::fstat(f->fd, &st) == 0 && S_ISSOCK(st.st_mode);
        if (sock && !f->net) {   // socket: SO_NOSIGPIPE of the host socket
            int r = cmd == 73 ? hostio::fcntl(f->fd, cmd, (int)a[2]) : hostio::fcntl(f->fd, cmd);
            return r < 0 ? Ret::fail(errno) : Ret::ok(r);
        }
        if (cmd == 73) { f->nosigpipe = a[2] != 0; return Ret::ok(0); }
        return Ret::ok(f->nosigpipe ? 1 : 0);
    }
    case 42: {  // F_PREALLOCATE: nothing is really reserved; report the whole request as allocated
        if (!is_vnode(*f)) return Ret::fail(EBADF);
        if ((hostio::fcntl(f->fd, F_GETFL) & O_ACCMODE) == O_RDONLY) return Ret::fail(EBADF);
        gfstore fs;
        if (!k.mem().read(a[2], &fs, sizeof fs)) return Ret::fail(EFAULT);
        fs.bytesalloc = 0;
        if (fs.posmode == 3 /* F_PEOFPOSMODE */) { if (fs.offset != 0) return Ret::fail(EINVAL); }
        else if (fs.posmode == 4 /* F_VOLPOSMODE */) { if (fs.offset <= 0) return Ret::fail(EINVAL); }
        else return Ret::fail(EINVAL);
        fs.bytesalloc = fs.length > 0 ? fs.length : 0;
        return k.mem().write(a[2], &fs, sizeof fs) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 43: {  // F_SETSIZE: set the file size without zero fill (root only; the guest is root)
        if (!is_vnode(*f)) return Ret::fail(EBADF);
        int64_t len;
        if (!k.mem().read(a[2], &len, 8)) return Ret::fail(EFAULT);
        return hostio::ftruncate(f->fd, len) < 0 ? Ret::fail(errno) : Ret::ok(0);
    }
    case 40: case 41: case 53: case 54:   // F_FLUSH_DATA, F_CHKCLEAN, F_FREEZE_FS, F_THAW_FS (vnode only)
        return is_vnode(*f) ? Ret::ok(0) : Ret::fail(EBADF);
    case 55: /* F_GLOBAL_NOCACHE: returns the previous state (never set) */ case 58: /* F_CHECK_OPENEVT */
    case 76: /* F_SINGLE_WRITER */ case 52: /* F_PATHPKG_CHECK: not inside a package */
        return is_vnode(*f) ? Ret::ok(0) : Ret::fail(EBADF);
    case 77: /* F_GETPROTECTIONLEVEL: no data protection */
        return is_vnode(*f) ? Ret::ok(0) : Ret::fail(EBADF);
    case 68: {  // F_SETSTATICCONTENT: needs write access
        if (!is_vnode(*f)) return Ret::fail(EBADF);
        return (hostio::fcntl(f->fd, F_GETFL) & O_ACCMODE) == O_RDONLY ? Ret::fail(EBADF) : Ret::ok(0);
    }
    case 60: /* F_MARKDEPENDENCY: only for P_DEPENDENCY_CAPABLE processes (none here) */
        return is_vnode(*f) ? Ret::fail(EPERM) : Ret::fail(EBADF);
    case 49: case 65: {  // F_LOG2PHYS / _EXT: the fake disk offset is the file offset
        struct stat st;
        if (!is_vnode(*f, &st)) return Ret::fail(EBADF);
        glog2phys l2p{};
        int64_t off;
        if (cmd == 65) {
            if (!k.mem().read(a[2], &l2p, sizeof l2p)) return Ret::fail(EFAULT);
            off = l2p.devoffset;
        } else {
            off_t c = hostio::lseek(f->fd, 0, SEEK_CUR);
            off = c < 0 ? 0 : c;
        }
        l2p.flags = 0;
        l2p.devoffset = off;
        l2p.contigbytes = cmd == 65 ? std::max<int64_t>(0, st.st_size - off) : 0;
        return k.mem().write(a[2], &l2p, sizeof l2p) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case F_NOCACHE: case F_RDAHEAD: case F_FULLFSYNC: case 61 /* F_ADDFILESIGS */: case 59 /* F_ADDSIGS */:
    case 85 /* F_BARRIERFSYNC */: case 95: case 98 /* F_CHECK_LV */: case 99 /* F_PUNCHHOLE */:
    case 100 /* F_TRIM_ACTIVE_FILE */: case 101 /* F_SPECULATIVE_READ */:
        return Ret::ok(0);
    case 97 /* F_ADDFILESIGS_RETURN */: {
        // dyld checks fs_file_start on return to confirm the code signature covers the whole file.
        struct stat st{};
        if (a[2] && hostio::fstat(f->fd, &st) == 0) {
            int64_t end = (int64_t)st.st_size;
            k.mem().write(a[2], &end, 8);
        }
        return Ret::ok(0);
    }
    // F_RDADVISE (44), F_NODIRECT (62; SpringBoard's CPBitmap cache reader gives up on EINVAL and its
    // folder linen image list stays empty): hints, accepted.
    case 44: case 62:
        return Ret::ok(0);
    // F_SETPROTECTIONCLASS / F_GETPROTECTIONCLASS (xnu kern_descrip.c, CONFIG_PROTECT): the class lives on the
    // file (cp_vnode_setclass / getclass). Kept per host inode for this run; unset files read class D (4).
    // GET must not claim support while SET fails: Apple's SQLite treats that SET failure as fatal for
    // SQLITE_OPEN_FILEPROTECTION_* opens (Cut the Rope's Core Data store: "no persistent stores").
    case 64: {
        struct stat st;
        if (!is_vnode(*f, &st)) return Ret::fail(EBADF);
        // xnu checks write permission on the vnode (vnode_authorize WRITE_DATA), not the fd's open mode. A directory
        // fd is always O_RDONLY: iOS 8 installd / containermanagerd set class 4 on new dirs (else no app containers).
        if (!S_ISDIR(st.st_mode) && (hostio::fcntl(f->fd, F_GETFL) & O_ACCMODE) == O_RDONLY) return Ret::fail(EBADF);
        uint32_t cls = a[2];
        // PROTECTION_CLASS_A..D; directories may also be DIR_NONE (0) (xnu cp_is_valid_class)
        if (cls < (S_ISDIR(st.st_mode) ? 0u : 1u) || cls > 4) return Ret::fail(EINVAL);
        std::lock_guard<std::mutex> g(prot_mu);
        prot_class[{st.st_dev, st.st_ino}] = int(cls);
        return Ret::ok(0);
    }
    case 63: {
        struct stat st;
        if (!is_vnode(*f, &st)) return Ret::fail(EBADF);
        std::lock_guard<std::mutex> g(prot_mu);
        auto it = prot_class.find({st.st_dev, st.st_ino});
        return Ret::ok(it == prot_class.end() ? 4 : it->second);
    }
    case gabi::F_GETPATH_: case 102 /* F_GETPATH_NOFIRMLINK */: {
        std::string s = f->gpath;
        if (s.empty()) {
            char p[MAXPATHLEN];
            if (hostio::fcntl(f->fd, gabi::F_GETPATH_, p) < 0) return Ret::fail(errno);
            s = k.vfs.to_guest(p);
        }
        k.mem().write(a[2], s.c_str(), s.size() + 1);
        return Ret::ok(0);
    }
    default:
        fprintf(stderr, "[bsd] fcntl cmd %d unhandled -> EINVAL\n", cmd);
        return Ret::fail(EINVAL);
    }
}
// A terminal for the guest: a host tty, or the guest's /dev/console and /dev/tty (host stderr / tty).
static bool guest_tty(const HostFile& f) {
    return f.fd >= 0 && (isatty(f.fd) || f.gpath == "/dev/console" || f.gpath == "/dev/tty" || Vfs::is_bt_uart(f.gpath));
}
static void default_termios(gtermios& t) {
    memset(&t, 0, sizeof t);
    t.iflag = 0x2b02;   // BRKINT | ICRNL | IXON | IXANY | IMAXBEL
    t.oflag = 0x3;      // OPOST | ONLCR
    t.cflag = 0x4b00;   // CREAD | CS8 | HUPCL
    t.lflag = 0x5cf;    // ECHOKE | ECHOE | ECHOK | ECHO | ECHOCTL | ISIG | ICANON | IEXTEN
    static const uint8_t cc[20] = {4, 0xff, 0xff, 0x7f, 23, 21, 18, 0xff, 3, 28, 26, 25, 17, 19, 22, 15, 1, 0, 20, 0xff};
    memcpy(t.cc, cc, sizeof cc);
    t.ispeed = t.ospeed = 9600;
}
Ret sys_ioctl(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (Ret r; pty::ioctl_hook(k, *f, a[1], a[2], r)) return r;   // termios / ptmx ioctls (kern/pty.cpp)
    switch (a[1]) {
    case 0x8004667e: {  // FIONBIO
        int on = (int)k.mem().r32(a[2]);
        int fl = hostio::fcntl(f->fd, F_GETFL);
        hostio::fcntl(f->fd, F_SETFL, on ? (fl | gabi::O_NONBLOCK_) : (fl & ~gabi::O_NONBLOCK_));
        return Ret::ok(0);
    }
    case 0x8004667d: return Ret::ok(0);  // FIOASYNC
    case 0x4004667f: {  // FIONREAD
        int n = 0;
        if (hostio::ioctl(f->fd, gabi::FIONREAD_, &n) < 0) return Ret::fail(errno);
        k.mem().w32(a[2], (uint32_t)n);
        return Ret::ok(0);
    }
    case 0x20006601: case 0x20006602: {  // FIOCLEX / FIONCLEX
        std::lock_guard<std::mutex> g(k.task().fds.mu);
        k.task().fds.v[a[0]].cloexec = a[1] == 0x20006601;
        return Ret::ok(0);
    }
    case 0x40087468: {  // TIOCGWINSZ
        struct winsize w;
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        if (!isatty(f->fd) || hostio::ioctl(f->fd, gabi::TIOCGWINSZ_, &w) < 0) w = {24, 80, 0, 0};
        return k.mem().write(a[2], &w, 8) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    }
    if (Ret r; fsevents_ioctl(k, *f, a[1], a[2], r)) return r;
    if (Ret r; pf_ioctl(k, *f, a[1], a[2], r)) return r;
    // Fake disk nodes (kern/vfs.h disk_dev): the disk(4) ioctls fsck_hfs / mount_hfs ask.
    if (int d = Vfs::disk_dev(f->gpath)) {
        uint64_t blocks = (d & 0xf) == 1 ? root_disk_bytes() / 512 : kDataDiskBytes / 512;
        switch (a[1]) {
        case 0x40046418: k.mem().w32(a[2], 512); return Ret::ok(0);              // DKIOCGETBLOCKSIZE
        case 0x40086419: k.mem().w32(a[2], (uint32_t)blocks); k.mem().w32(a[2] + 4, (uint32_t)(blocks >> 32)); return Ret::ok(0);  // DKIOCGETBLOCKCOUNT
        case 0x4004644d: k.mem().w32(a[2], 512); return Ret::ok(0);              // DKIOCGETPHYSICALBLOCKSIZE
        case 0x4004641d: k.mem().w32(a[2], (d & 0xf) == 2); return Ret::ok(0);   // DKIOCISWRITABLE
        case 0x40046448: case 0x4004641c: k.mem().w32(a[2], 0); return Ret::ok(0); // DKIOCISVIRTUAL, DKIOCISFORMATTED-ish
        case 0x20006416: return Ret::ok(0);                                      // DKIOCSYNCHRONIZECACHE
        case 0x40086440: case 0x40086441: case 0x40086446: case 0x40086447:      // max block counts / byte counts
            k.mem().w32(a[2], 2048); k.mem().w32(a[2] + 4, 0); return Ret::ok(0);
        case 0x40046442: case 0x40046443: k.mem().w32(a[2], 256); return Ret::ok(0); // max segment counts
        }
        fprintf(stderr, "[bsd] disk ioctl %s req=0x%08x -> ENOTTY\n", f->gpath.c_str(), a[1]);
        return Ret::fail(ENOTTY);
    }
    if (Ret r; conninfo_ioctl(k, f->fd, a[1], a[2], r)) return r;   // SIOCGCONNINFO (kern/bsd_net.cpp)
    if (Ret r; net::ioctl_hook(k, *f, a[1], a[2], r)) return r;   // interfaces, kernel events, 802.11 (net/)
    // _IOC(inout, group, num, len): the BSD ioctl encoding
    switch (a[1]) {
    case 0x8004667c: case 0x4004667b: {   // FIOSETOWN / FIOGETOWN: sockets and pipes only (xnu: files say ENOTTY)
        struct stat st;
        if (f->fd < 0 || hostio::fstat(f->fd, &st) < 0 || !(S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode))) return Ret::fail(ENOTTY);
        int v = 0;
        if (a[1] == 0x8004667c) {
            if (!k.mem().read(a[2], &v, 4)) return Ret::fail(EFAULT);
            if (hostio::ioctl(f->fd, (unsigned long)FIOSETOWN, &v) < 0) return Ret::fail(errno);
            return Ret::ok(0);
        }
        if (hostio::ioctl(f->fd, (unsigned long)FIOGETOWN, &v) < 0) return Ret::fail(errno);
        return k.mem().write(a[2], &v, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 0x402c7413: {   // TIOCGETA (struct termios is 44 bytes on armv7: 4-byte tcflag_t / speed_t)
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        gtermios t;
        struct termios h;
        if (isatty(f->fd) && tcgetattr(f->fd, &h) == 0) {
            t.iflag = (uint32_t)h.c_iflag; t.oflag = (uint32_t)h.c_oflag; t.cflag = (uint32_t)h.c_cflag; t.lflag = (uint32_t)h.c_lflag;
            memcpy(t.cc, h.c_cc, 20); t.ispeed = (uint32_t)h.c_ispeed; t.ospeed = (uint32_t)h.c_ospeed;
        } else default_termios(t);
        return k.mem().write(a[2], &t, sizeof t) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 0x802c7414: case 0x802c7415: case 0x802c7416: {   // TIOCSETA / SETAW / SETAF: accepted, the host tty is left alone
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        gtermios t;
        return k.mem().read(a[2], &t, sizeof t) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 0x80087467: {   // TIOCSWINSZ
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        uint8_t w[8];
        return k.mem().read(a[2], w, 8) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 0x40047477: {   // TIOCGPGRP
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        int32_t pg = k.task().pgid ? k.task().pgid : k.task().pid;
        return k.mem().write(a[2], &pg, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 0x80047476: {   // TIOCSPGRP
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        int32_t pg;
        return k.mem().read(a[2], &pg, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 0x20007461:     // TIOCSCTTY
        return guest_tty(*f) ? Ret::ok(0) : Ret::fail(ENOTTY);
    case 0x40047473: {   // TIOCOUTQ: nothing queued
        if (!guest_tty(*f)) return Ret::fail(ENOTTY);
        int32_t n = 0;
        return k.mem().write(a[2], &n, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    }
    // The serial-port ioctls of the 1.x Bluetooth UART (Vfs::start_bt_uart): drained at once, any speed.
    if (Vfs::is_bt_uart(f->gpath)) switch (a[1]) {
        case 0x2000745e:                                    // TIOCDRAIN (tcdrain)
        case 0x80047410:                                    // TIOCFLUSH (tcflush)
        case 0x2000740d: case 0x2000740e:                   // TIOCEXCL / TIOCNXCL
        case 0x20007479: case 0x20007478:                   // TIOCSDTR / TIOCCDTR
        case 0x8004746d: case 0x8004746c: case 0x8004746b:  // TIOCMSET / TIOCMBIS / TIOCMBIC
            return Ret::ok(0);
        case 0x80045402: {                                  // IOSSIOSPEED
            uint32_t sp;
            return k.mem().read(a[2], &sp, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        }
        case 0x4004746a: {                                  // TIOCMGET: DTR, RTS, CTS, DSR
            uint32_t bits = 0x2 | 0x4 | 0x20 | 0x100;
            return k.mem().write(a[2], &bits, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        }
    }
    if (k.trace) fprintf(stderr, "[bsd] ioctl fd=%u req=0x%08x -> ENOTTY\n", a[0], a[1]);
    return Ret::fail(ENOTTY);
}
Ret sys_dup(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    int r = k.task().fds.install(f);
    return r < 0 ? Ret::fail(EMFILE) : Ret::ok(r);
}
Ret sys_dup2(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if ((int)a[1] < 0 || a[1] >= k.task().fds.nofile_cur) return Ret::fail(EBADF);
    if (a[0] == a[1]) return Ret::ok(a[1]);
    return k.task().fds.install_at((int)a[1], f) ? Ret::ok(a[1]) : Ret::fail(EBADF);
}
Ret sys_chdir(Kernel& k, const uint32_t* a) {
    std::string n = k.vfs.canonical(k.str(a[0]), k.task().cwd);
    struct stat s;
    if (stat(k.vfs.resolve(n).c_str(), &s) < 0) return Ret::fail(errno);
    if (!S_ISDIR(s.st_mode)) return Ret::fail(ENOTDIR);
    k.task().cwd = n;
    return Ret::ok(0);
}
// chroot(path): root only. The caller's "/" becomes the directory; the walk and ".." clamp live in Vfs::canonical.
Ret sys_chroot(Kernel& k, const uint32_t* a) {
    if (k.task().euid != 0) return Ret::fail(EPERM);
    std::string n = k.vfs.canonical(k.str(a[0]), k.task().cwd);
    struct stat s;
    if (stat(k.vfs.resolve(n).c_str(), &s) < 0) return Ret::fail(errno);
    if (!S_ISDIR(s.st_mode)) return Ret::fail(ENOTDIR);
    k.task().chroot_root = n == "/" ? "" : n;
    return Ret::ok(0);
}
Ret sys_fchdir(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    struct stat st;
    if (f->gpath.empty() || f->fd < 0 || hostio::fstat(f->fd, &st) < 0 || !S_ISDIR(st.st_mode)) return Ret::fail(ENOTDIR);
    k.task().cwd = f->gpath;
    return Ret::ok(0);
}
// Directory listing for getdirentries: the union of the overlay and rootfs directories.
static bool list_dir(Kernel& k, HostFile& f) {
    if (f.listed) return true;
    std::vector<std::string> hosts;
    bool union_dir = !f.gpath.empty();
    if (union_dir) {
        if (!k.vfs.overlay.empty()) hosts.push_back(k.vfs.overlay + f.gpath);
        // An opaque overlay dir (re-created over a deleted rootfs dir) hides the rootfs listing.
        if (k.vfs.overlay.empty() || (!k.vfs.is_opaque(f.gpath) && k.vfs.lower_visible(f.gpath))) hosts.push_back(k.vfs.root + f.gpath);
    } else {
        char p[MAXPATHLEN];
        if (hostio::fcntl(f.fd, gabi::F_GETPATH_, p) < 0) return false;
        hosts.push_back(p);
    }
    std::set<std::string> seen;
    bool root_dir = f.gpath == "/";
    for (size_t hi = 0; hi < hosts.size(); hi++) {
        DIR* d = opendir(hosts[hi].c_str());
        if (!d) continue;
        bool lower = union_dir && !k.vfs.overlay.empty() && hi == hosts.size() - 1 && hosts.size() > 1;
        while (dirent* e = readdir(d)) {
            if (root_dir && hi == 0 && !k.vfs.overlay.empty() && !strncmp(e->d_name, ".ios-user-", 10)) continue;   // vfs logs
            if (lower && k.vfs.is_whiteout((root_dir ? "" : f.gpath) + "/" + e->d_name)) continue;   // deleted by the guest
            std::string nm = vfs_guest_name(e->d_name);
            if (seen.insert(nm).second) f.ents.push_back({nm, e->d_type, e->d_ino});
        }
        closedir(d);
    }
    // iOS volumes are HFS+: entries come back in catalog key order (case-insensitive name order), not the host's
    // APFS hash order. iOS 8 datamigrator runs DataClassMigrators in directory order ("00LaunchServicesMigrator",
    // "0AppMigrator" sort first by design); in hash order MobileSlideShow ran before Accounts and deadlocked on
    // accountsd, which holds clients until Accounts.migrator posts ACMigrationDidFinish.
    if (profile::ios8plus() && f.gpath != "/dev") {
        auto dot = [](const std::string& n) { return n == "." || n == ".."; };
        auto it = std::stable_partition(f.ents.begin(), f.ents.end(), [&](const auto& e) { return dot(e.name); });
        std::sort(it, f.ents.end(), [](const auto& x, const auto& y) {
            int c = strcasecmp(x.name.c_str(), y.name.c_str());
            return c ? c < 0 : x.name < y.name;
        });
    }
    if (f.gpath == "/dev")   // ptmx and the live ttysNNN (ttyname walks /dev for the slave's st_rdev)
        for (auto& n : pty::dev_names())
            if (seen.insert(n).second) f.ents.push_back({n, DT_CHR, 0x7000000u + (uint64_t)f.ents.size()});
    f.listed = true;
    f.dpos = 0;
    return true;
}
// getdirentries(fd, buf, nbytes, long* basep): struct dirent (32-bit ino)
// { u32 ino; u16 reclen; u8 type; u8 namlen; char name[namlen + 1] } padded to 4.
// xnu getdirentries_common: EBADF if the fd is not open for reading, EINVAL if it is not a directory.
static Ret dir_fd_check(HostFile& f) {
    struct stat st;
    if (f.fd < 0 || hostio::fstat(f.fd, &st) < 0) return Ret::fail(EBADF);
    if ((hostio::fcntl(f.fd, F_GETFL) & O_ACCMODE) == O_WRONLY) return Ret::fail(EBADF);
    if (!S_ISDIR(st.st_mode)) return Ret::fail(EINVAL);
    return Ret::ok(0);
}
Ret sys_getdirentries(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (Ret r = dir_fd_check(*f); r.err) return r;
    if (!list_dir(k, *f)) return Ret::fail(ENOTDIR);
    uint32_t buf = a[1], cap = a[2], used = 0;
    if (a[3]) k.mem().w32(a[3], (uint32_t)f->dpos);
    while (f->dpos < f->ents.size()) {
        auto& e = f->ents[f->dpos];
        uint16_t namlen = (uint16_t)std::min<size_t>(e.name.size(), 255);
        uint16_t reclen = (uint16_t)((8 + namlen + 1 + 3) & ~3);
        if (used + reclen > cap) { if (!used) return Ret::fail(EINVAL); break; }   // not even one entry fits
        uint8_t rec[512] = {};
        uint32_t ino = (uint32_t)e.ino;
        memcpy(rec, &ino, 4); memcpy(rec + 4, &reclen, 2); rec[6] = e.type; rec[7] = (uint8_t)namlen;
        memcpy(rec + 8, e.name.data(), namlen);
        k.mem().write(buf + used, rec, reclen);
        used += reclen;
        f->dpos++;
    }
    return Ret::ok(used);
}
// getdirentries64(fd, buf, bufsize, off_t* position): struct direntry
// { u64 ino; u64 seekoff; u16 reclen; u16 namlen; u8 type; char name[namlen + 1] } padded to 8.
Ret sys_getdirentries64(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (Ret r = dir_fd_check(*f); r.err) return r;
    if (!list_dir(k, *f)) return Ret::fail(ENOTDIR);
    uint32_t buf = a[1], cap = a[2], used = 0;
    if (a[3]) { uint64_t pos = f->dpos; k.mem().write(a[3], &pos, 8); }
    while (f->dpos < f->ents.size()) {
        auto& e = f->ents[f->dpos];
        uint16_t namlen = (uint16_t)std::min<size_t>(e.name.size(), 1023);
        uint16_t reclen = (uint16_t)((21 + namlen + 1 + 7) & ~7);
        if (used + reclen > cap) { if (!used) return Ret::fail(EINVAL); break; }
        uint8_t rec[1100] = {};
        uint64_t ino = e.ino, seek = f->dpos + 1;
        memcpy(rec, &ino, 8); memcpy(rec + 8, &seek, 8); memcpy(rec + 16, &reclen, 2); memcpy(rec + 18, &namlen, 2); rec[20] = e.type;
        memcpy(rec + 21, e.name.data(), namlen);
        k.mem().write(buf + used, rec, reclen);
        used += reclen;
        f->dpos++;
    }
    return Ret::ok(used);
}

// --- path operations on the overlay ---
static bool in_overlay(Kernel& k, const std::string& h) { return !k.vfs.overlay.empty() && h.rfind(k.vfs.overlay, 0) == 0; }
static bool in_root(Kernel& k, const std::string& h) { return h.rfind(k.vfs.root, 0) == 0; }

// Copy a rootfs-only regular file (canonical guest path) into the overlay, as open() for writing does.
// Returns the overlay host path, or "" when there is nothing to copy (not a regular file, too big, no
// overlay). `max_bytes` keeps attribute-only operations from copying huge files.
static std::string copy_up(Kernel& k, const std::string& canon, uint64_t max_bytes = UINT64_MAX) {
    if (k.vfs.overlay.empty()) return "";
    std::string r = k.vfs.root + canon;
    struct stat sr;
    if (stat(r.c_str(), &sr) != 0 || !S_ISREG(sr.st_mode) || (uint64_t)sr.st_size > max_bytes) return "";
    std::string o = k.vfs.resolve_write(canon);
    int in = open(r.c_str(), O_RDONLY), out = open(o.c_str(), O_WRONLY | O_CREAT | O_EXCL, host_mode(sr.st_mode, false) & 0777);
    bool ok = in >= 0 && out >= 0;
    if (ok) {   // the rootfs mode may lack the owner bits the host copy needs: keep the guest's in the xattr
        GAttr ga{0, 0, (uint32_t)(sr.st_mode & 07777)};
        attr_store(o, out, ga, false, false);
    }
    char buf[65536];
    ssize_t n;
    while (ok && (n = hostio::read(in, buf, sizeof buf)) > 0)
        if (hostio::write(out, buf, n) != n) ok = false;
    if (in >= 0) hostio::close(in);
    if (out >= 0) hostio::close(out);
    if (!ok) { unlink(o.c_str()); return ""; }
    return o;
}
static const uint64_t kAttrCopyUpMax = 256ull << 20;   // utimes/chflags/setattrlist copy up files up to this size

// True when every rootfs entry of the directory (canonical guest path) has been deleted by the guest.
static bool lower_all_whited(Kernel& k, const std::string& dir) {
    DIR* d = opendir((k.vfs.root + dir).c_str());
    if (!d) return true;
    bool all = true;
    while (dirent* e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!k.vfs.is_whiteout((dir == "/" ? "" : dir) + "/" + e->d_name)) { all = false; break; }
    }
    closedir(d);
    return all;
}
// The data partition's /var/run: launchctl empties it at boot and the iOS 3 image ships
// /private/var/run/.scratch; deleting those rootfs entries is accepted without a whiteout (no-op).
static bool var_run_path(const std::string& canon) { return canon.rfind("/private/var/run/", 0) == 0; }

Ret sys_mkdir(Kernel& k, const uint32_t* a) {
    struct stat st;
    if (lstat(k.hpath(a[0], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
    std::string h = k.hpath_w(a[0], false);
    // Guest root ignores permission bits, the host user does not: dpkg mkdir()s with mode 0 and fills the dir before chmod.
    int r = mkdir(h.c_str(), (mode_t)((a[1] & ~k.task().umask & 07777) | 0700));
    int e = errno;
    if (r == 0) attr_created(k, h, -1, a[1] & ~k.task().umask, true);
    if (k.trace) fprintf(stderr, "[vfs] %d mkdir %s -> %d%s\n", k.task().pid, k.gpath(a[0]).c_str(), r, r < 0 ? strerror(e) : "");
    return r < 0 ? Ret::fail(e) : Ret::ok(0);
}
Ret sys_rmdir(Kernel& k, const uint32_t* a) {
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.task().cwd, false, &g);
    struct stat st;
    if (lstat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (!S_ISDIR(st.st_mode)) return Ret::fail(ENOTDIR);
    bool ov = in_overlay(k, h);
    if (!ov && !in_root(k, h)) return Ret::fail(EROFS);
    if (k.vfs.overlay.empty()) return Ret::fail(EROFS);
    // A rootfs dir of the same name shows through unless the overlay dir is opaque; it must be empty
    // (every entry deleted) for the directory to go.
    struct stat ls;
    bool lower = k.vfs.lower_exists(g, &ls) && S_ISDIR(ls.st_mode);
    if (lower && !k.vfs.is_opaque(g) && !lower_all_whited(k, g)) return Ret::fail(ENOTEMPTY);
    if (ov && rmdir(h.c_str()) < 0) return Ret::fail(errno);
    if (lower) k.vfs.add_whiteout(g);
    k.vfs.remove_opaque(g);
    return Ret::ok(0);
}
Ret sys_unlink(Kernel& k, const uint32_t* a) {
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.task().cwd, false, &g);
    struct stat st;
    if (lstat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (S_ISDIR(st.st_mode)) return Ret::fail(EPERM);
    bool ov = in_overlay(k, h);
    if (!ov) {
        if (!in_root(k, h) || k.vfs.overlay.empty()) return Ret::fail(EROFS);
        if (var_run_path(g)) return Ret::ok(0);
        k.vfs.add_whiteout(g);   // rootfs-only file: hide it
        if (k.trace) fprintf(stderr, "[vfs] %d unlink %s -> whiteout\n", k.task().pid, g.c_str());
        return Ret::ok(0);
    }
    int r = unlink(h.c_str());
    if (k.trace) fprintf(stderr, "[vfs] %d unlink %s -> %d\n", k.task().pid, h.c_str(), r);
    if (r < 0) return Ret::fail(errno);
    // The overlay file may have shadowed a rootfs one: keep that from coming back.
    if (!var_run_path(g) && k.vfs.lower_exists(g)) k.vfs.add_whiteout(g);
    return Ret::ok(0);
}
Ret sys_rename(Kernel& k, const uint32_t* a) {
    if (k.str(a[0]).empty() || k.str(a[1]).empty()) return Ret::fail(ENOENT);   // xnu namei: empty path
    std::string gf, hf = k.vfs.resolve(k.str(a[0]), k.task().cwd, false, &gf);
    std::string gt, ht0 = k.vfs.resolve(k.str(a[1]), k.task().cwd, false, &gt);
    struct stat sf, tst;
    if (lstat(hf.c_str(), &sf) < 0) return Ret::fail(errno);
    if (gf == gt) return Ret::ok(0);
    if (gt.rfind(gf + "/", 0) == 0) return Ret::fail(EINVAL);
    bool from_ov = in_overlay(k, hf);
    if (!from_ov && (!in_root(k, hf) || k.vfs.overlay.empty())) return Ret::fail(EROFS);
    bool tex = lstat(ht0.c_str(), &tst) == 0;
    if (tex) {
        bool fd_ = S_ISDIR(sf.st_mode), td = S_ISDIR(tst.st_mode);
        if (fd_ && !td) return Ret::fail(ENOTDIR);
        if (!fd_ && td) return Ret::fail(EISDIR);
        struct stat lt;
        if (td && k.vfs.lower_exists(gt, &lt) && S_ISDIR(lt.st_mode) && !k.vfs.is_opaque(gt) && !lower_all_whited(k, gt)) return Ret::fail(ENOTEMPTY);
    }
    struct stat lf;
    bool lower = k.vfs.lower_exists(gf, &lf);   // a rootfs object at the source path (shadowed or not)
    if (S_ISDIR(sf.st_mode) && lower && S_ISDIR(lf.st_mode) && !k.vfs.is_opaque(gf) && !lower_all_whited(k, gf))
        return Ret::fail(EXDEV);   // moving a dir that merges with rootfs contents would lose them: callers copy instead
    if (!from_ov) {   // rootfs-only source: copy it up, then move the copy
        if (S_ISLNK(sf.st_mode)) {
            char buf[1024];
            ssize_t n = readlink(hf.c_str(), buf, sizeof buf - 1);
            if (n < 0) return Ret::fail(errno);
            buf[n] = 0;
            std::string o = k.vfs.resolve_write(gf, "/", false);
            if (symlink(buf, o.c_str()) < 0) return Ret::fail(errno);
            hf = o;
        } else if (S_ISREG(sf.st_mode)) {
            hf = copy_up(k, gf);
            if (hf.empty()) return Ret::fail(EIO);
        } else return Ret::fail(EXDEV);
    }
    std::string ht = k.vfs.resolve_write(k.str(a[1]), k.task().cwd, false);
    if (rename(hf.c_str(), ht.c_str()) < 0) {
        int e = errno;
        if (!from_ov) unlink(hf.c_str());   // undo the copy-up
        return Ret::fail(e);
    }
    if (lower && !var_run_path(gf)) k.vfs.add_whiteout(gf);   // the rootfs object at the old name stays hidden
    if (k.vfs.is_opaque(gf)) { k.vfs.remove_opaque(gf); k.vfs.add_opaque(gt); }
    else if (S_ISDIR(sf.st_mode)) {   // a dir moved over a rootfs dir of the target name replaces it
        struct stat lt;
        if (k.vfs.lower_exists(gt, &lt) && S_ISDIR(lt.st_mode)) k.vfs.add_opaque(gt);
    }
    return Ret::ok(0);
}
Ret sys_symlink(Kernel& k, const uint32_t* a) {
    std::string target = k.str(a[0]);
    struct stat st;
    if (lstat(k.hpath(a[1], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
    std::string h = k.hpath_w(a[1], false);
    if (symlink(target.c_str(), h.c_str()) < 0) return Ret::fail(errno);
    attr_created(k, h, -1, 0755, false);
    return Ret::ok(0);
}
Ret sys_link(Kernel& k, const uint32_t* a) {
    std::string gf, from = k.vfs.resolve(k.str(a[0]), k.task().cwd, true, &gf);
    struct stat st;
    if (stat(from.c_str(), &st) < 0) return Ret::fail(errno);
    if (lstat(k.hpath(a[1], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
    if (!in_overlay(k, from) && in_root(k, from) && !k.vfs.overlay.empty()) {   // rootfs-only source: link the copy
        stat(from.c_str(), &st);
        if (!S_ISREG(st.st_mode)) return Ret::fail(EPERM);
        from = copy_up(k, gf);
        if (from.empty()) return Ret::fail(EIO);
    }
    std::string to = k.hpath_w(a[1], false);
    return link(from.c_str(), to.c_str()) < 0 ? Ret::fail(errno) : Ret::ok(0);
}
static Ret do_mkfifo(Kernel& k, uint32_t path, uint32_t mode) {
    struct stat st;
    if (lstat(k.hpath(path, false).c_str(), &st) == 0) return Ret::fail(EEXIST);
    std::string h = k.hpath_w(path, false);
    uint32_t m = mode & 07777 & ~k.task().umask;
    if (mkfifo(h.c_str(), host_mode(m, false)) < 0) return Ret::fail(errno);
    attr_created(k, h, -1, m, false);
    return Ret::ok(0);
}
// mknod(path, mode, dev) as xnu: FIFOs are mkfifo; anything else needs root, EEXIST first, then only
// device nodes are valid (EINVAL otherwise, regular files included). Device nodes cannot be made on
// the host (EPERM).
Ret sys_mknod(Kernel& k, const uint32_t* a) {
    mode_t type = (mode_t)a[1] & S_IFMT;
    if (type == S_IFIFO) return do_mkfifo(k, a[0], a[1]);
    struct stat st;
    if (lstat(k.hpath(a[0], false).c_str(), &st) == 0) return Ret::fail(EEXIST);
    if (type == S_IFCHR || type == S_IFBLK) return Ret::fail(EPERM);
    return Ret::fail(EINVAL);
}

Ret sys_mkfifo(Kernel& k, const uint32_t* a) { return do_mkfifo(k, a[0], a[1]); }
// Mode and owner of overlay files live in the GAttr xattr; changes to rootfs files are accepted and dropped
// (chown copies small regular files up, as utimes does).
Ret sys_chmod(Kernel& k, const uint32_t* a) {
    std::string h = k.hpath(a[0]);
    if (access(h.c_str(), F_OK) < 0) return Ret::fail(ENOENT);
    if (in_overlay(k, h)) { attr_change(h, -1, a[1] & 07777, -1, -1); k.vfs.note_mode(h, -1, a[1]); }
    return Ret::ok(0);
}
// fd-based attribute calls follow their path twins and never change the rootfs: the host fd itself is
// touched only when it is an overlay file. In the apps the rootfs is a plain host dir owned by the user,
// so fchmod/futimens/fchflags on a read-only rootfs fd would succeed and survive Erase iPhone.
static bool fd_in_overlay(Kernel& k, int fd) {
    char p[MAXPATHLEN];
    return !k.vfs.overlay.empty() && hostio::fcntl(fd, gabi::F_GETPATH_, p) == 0 && std::string(p).rfind(k.vfs.overlay + "/", 0) == 0;
}
static std::string attr_target(Kernel& k, const std::string& g, const std::string& h);
// Overlay host path standing in for a non-overlay fd (its rootfs file copied up, as utimes does), "" = none.
static std::string fd_attr_path(Kernel& k, const HostFile& f) {
    if (f.gpath.empty() || f.gpath[0] != '/') return "";
    std::string g, h = k.vfs.resolve(f.gpath, "/", true, &g);
    return attr_target(k, g, h);
}
Ret sys_fchmod(Kernel& k, const uint32_t* a) {
    int fd = k.hfd(a[0]);
    if (fd < 0) return Ret::fail(EBADF);
    if (!fd_in_overlay(k, fd)) return Ret::ok(0);   // rootfs file: accepted, as chmod does
    attr_change("", fd, a[1] & 07777, -1, -1);
    k.vfs.note_mode("", fd, a[1]);
    return Ret::ok(0);
}
// chown follows guest links (vfs.resolve); lchown must not: a host access() would follow the link itself,
// and a dangling or guest-absolute target gave ENOENT (dpkg lchown()s every unpacked symlink, e.g.
// coreutils' /usr/bin/chown.dpkg-new). The owner is stored in the GAttr xattr of overlay files; a small
// rootfs file is copied up first. uid/gid of -1 keep the value.
static Ret chown_path(Kernel& k, uint32_t path, bool follow, uint32_t uid, uint32_t gid) {
    std::string g, h = k.vfs.resolve(k.str(path), k.task().cwd, follow, &g);
    struct stat st;
    if (lstat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (!in_overlay(k, h) && S_ISREG(st.st_mode) && !k.vfs.overlay.empty() && h.rfind(k.vfs.root, 0) == 0) h = copy_up(k, g, kAttrCopyUpMax);
    if (!h.empty() && in_overlay(k, h)) attr_change(h, -1, -1, (int32_t)uid, (int32_t)gid, follow);
    return Ret::ok(0);
}
Ret sys_chown(Kernel& k, const uint32_t* a) { return chown_path(k, a[0], true, a[1], a[2]); }
Ret sys_lchown(Kernel& k, const uint32_t* a) { return chown_path(k, a[0], false, a[1], a[2]); }
Ret sys_fchown(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f || f->fd < 0) return Ret::fail(EBADF);
    if (fd_in_overlay(k, f->fd)) attr_change("", f->fd, -1, (int32_t)a[1], (int32_t)a[2]);
    return Ret::ok(0);
}
Ret sys_fd_ok(Kernel& k, const uint32_t* a) { return k.hfd(a[0]) < 0 ? Ret::fail(EBADF) : Ret::ok(0); }   // fsync
// flock(fd, op): whole-file locks per open file description, which is exactly what the host's flock
// does (every guest open() is its own host description). Blocking requests poll LOCK_NB.
Ret sys_flock(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    int op = (int)a[1], base = op & ~4 /* LOCK_NB */;
    if ((op & ~(1 | 2 | 4 | 8)) || (base != 1 && base != 2 && base != 8)) return Ret::fail(EINVAL);
    if (!is_vnode(*f)) return Ret::fail(EOPNOTSUPP);
#ifdef IOS_USER_VFS_EXTERN
    return Ret::ok(0);
#else
    for (int tries = 0;; tries++) {
        if (flock(f->fd, base | LOCK_NB) == 0) return Ret::ok(0);
        if (errno != EWOULDBLOCK) return Ret::ok(0);   // host cannot lock this file (e.g. read-only image): lenient
        if (op & 4 /* LOCK_NB */) return Ret::fail(EWOULDBLOCK);
#ifdef IOS_USER_COOPERATIVE
        return Ret::fail(EWOULDBLOCK);
#else
        if (tries >= 5000) return Ret::fail(EWOULDBLOCK);   // ~10 s, then give up instead of hanging
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
#endif
    }
#endif
}
// utimes/futimes(tvp: struct timeval[2] or NULL = now). Applied to overlay files; a rootfs-only
// regular file is copied up first (up to kAttrCopyUpMax). Host failures are not reported.
static int read_times(Kernel& k, uint32_t tvp, struct timespec ts[2]) {
    if (!tvp) { ts[0].tv_sec = ts[1].tv_sec = 0; ts[0].tv_nsec = ts[1].tv_nsec = UTIME_NOW; return 0; }
    int32_t tv[4];
    if (!abi64::read_tvs(k.mem(), tvp, tv, 2)) return EFAULT;
    for (int i = 0; i < 2; i++) {
        if (tv[2 * i + 1] < 0 || tv[2 * i + 1] >= 1000000) return EINVAL;
        ts[i].tv_sec = tv[2 * i]; ts[i].tv_nsec = (long)tv[2 * i + 1] * 1000;
    }
    return 0;
}
// Host path to modify for an attribute change on guest path `g` (resolved to `h`): the overlay file,
// a fresh copy-up of a small rootfs file, or "" when nothing can be changed (accepted silently).
static std::string attr_target(Kernel& k, const std::string& g, const std::string& h) {
    if (in_overlay(k, h)) return h;
    if (!in_root(k, h)) return "";
    return copy_up(k, g, kAttrCopyUpMax);
}
Ret sys_utimes(Kernel& k, const uint32_t* a) {
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.task().cwd, true, &g);
    struct stat st;
    if (stat(h.c_str(), &st) < 0) return Ret::fail(errno);
    struct timespec ts[2];
    if (int e = read_times(k, a[1], ts)) return Ret::fail(e);
    std::string t = attr_target(k, g, h);
    if (!t.empty()) utimensat(AT_FDCWD, t.c_str(), ts, 0);
    return Ret::ok(0);
}
Ret sys_futimes(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    struct timespec ts[2];
    if (int e = read_times(k, a[1], ts)) return Ret::fail(e);
    if (f->fd < 0) return Ret::ok(0);
    if (fd_in_overlay(k, f->fd)) futimens(f->fd, ts);
    else if (std::string t = fd_attr_path(k, *f); !t.empty()) utimensat(AT_FDCWD, t.c_str(), ts, 0);
    return Ret::ok(0);
}
// chflags / fchflags: only UF_NODUMP and UF_HIDDEN reach the host file (UF_IMMUTABLE, UF_APPEND would
// make the host file undeletable); they show up in st_flags. The rest is accepted and dropped.
static void host_chflags(const std::string& h, uint32_t want, bool follow, int fd = -1) {
#ifdef __APPLE__
    const uint32_t safe = UF_NODUMP | UF_HIDDEN;
    struct stat st;
    if (fd >= 0 ? fstat(fd, &st) < 0 : (follow ? stat(h.c_str(), &st) : lstat(h.c_str(), &st)) < 0) return;
    uint32_t nf = (st.st_flags & ~safe) | (want & safe);
    if (fd >= 0) fchflags(fd, nf); else if (follow) chflags(h.c_str(), nf); else lchflags(h.c_str(), nf);
#else
    (void)h; (void)want; (void)follow; (void)fd;
#endif
}
Ret sys_chflags(Kernel& k, const uint32_t* a) {
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.task().cwd, true, &g);
    struct stat st;
    if (stat(h.c_str(), &st) < 0) return Ret::fail(errno);
    std::string t = attr_target(k, g, h);
    if (!t.empty()) host_chflags(t, a[1], true);
    return Ret::ok(0);
}
Ret sys_fchflags(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (f->fd < 0) return Ret::ok(0);
    if (fd_in_overlay(k, f->fd)) host_chflags("", a[1], true, f->fd);
    else if (std::string t = fd_attr_path(k, *f); !t.empty()) host_chflags(t, a[1], true);
    return Ret::ok(0);
}
Ret sys_truncate(Kernel& k, const uint32_t* a) {
    int64_t len = (int64_t)((uint64_t)a[1] | ((uint64_t)a[2] << 32));
    if (len < 0) return Ret::fail(EINVAL);
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.task().cwd, true, &g);
    struct stat st;
    if (stat(h.c_str(), &st) < 0) return Ret::fail(errno);
    if (S_ISDIR(st.st_mode)) return Ret::fail(EISDIR);
    if (!in_overlay(k, h)) {   // rootfs-only file: copy it up, then truncate the copy
        if (!in_root(k, h) || !S_ISREG(st.st_mode)) return Ret::fail(EROFS);
        h = copy_up(k, g);
        if (h.empty()) return Ret::fail(EROFS);
    }
    int r = truncate(h.c_str(), len);
    if (r < 0 && errno == EACCES) {   // copied mode may lack write: the guest is root
        mode_t m = st.st_mode & 07777;
        chmod(h.c_str(), m | 0200);
        r = truncate(h.c_str(), len);
        chmod(h.c_str(), m);
    }
    return r < 0 ? Ret::fail(errno) : Ret::ok(0);
}
// pathconf / fpathconf with HFS+ answers (hfs_vnop_pathconf, vn_pathconf).
static Ret pathconf_value(uint32_t name) {
    switch (name) {
    case 1: return Ret::ok(32767);      // _PC_LINK_MAX (HFS_LINK_MAX)
    case 4: return Ret::ok(255);        // _PC_NAME_MAX
    case 5: return Ret::ok(1024);       // _PC_PATH_MAX
    case 6: return Ret::ok(512);        // _PC_PIPE_BUF
    case 7: return Ret::ok(200112);     // _PC_CHOWN_RESTRICTED
    case 8: return Ret::ok(200112);     // _PC_NO_TRUNC
    case 9: return Ret::ok(0xff);       // _PC_VDISABLE
    case 10: return Ret::ok(255);       // _PC_NAME_CHARS_MAX
    case 11: return Ret::ok(0);         // _PC_CASE_SENSITIVE (HFS+ default volume)
    case 12: return Ret::ok(1);         // _PC_CASE_PRESERVING
    case 13: return Ret::ok(1);         // _PC_EXTENDED_SECURITY_NP
    case 14: return Ret::ok(0);         // _PC_AUTH_OPAQUE_NP
    case 15: return Ret::ok(1);         // _PC_2_SYMLINKS
    case 16: return Ret::ok(1);         // _PC_ALLOC_SIZE_MIN
    case 17: return Ret::ok(1);         // _PC_ASYNC_IO
    case 18: return Ret::ok(64);        // _PC_FILESIZEBITS
    case 19: return Ret::ok(0);         // _PC_PRIO_IO
    case 20: case 22: case 23: return Ret::ok(4096);   // _PC_REC_INCR_XFER_SIZE, _MIN_, _XFER_ALIGN
    case 21: return Ret::ok(65536);     // _PC_REC_MAX_XFER_SIZE
    case 24: return Ret::ok(255);       // _PC_SYMLINK_MAX
    case 25: return Ret::ok(0);         // _PC_SYNC_IO
    case 26: return Ret::ok(31);        // _PC_XATTR_SIZE_BITS
    default: return Ret::fail(EINVAL);  // incl. _PC_MAX_CANON / _PC_MAX_INPUT (tty only)
    }
}
Ret sys_pathconf(Kernel& k, const uint32_t* a) {
    struct stat st;
    if (stat(k.hpath(a[0]).c_str(), &st) < 0) return Ret::fail(errno);
    return pathconf_value(a[1]);
}
Ret sys_fpathconf(Kernel& k, const uint32_t* a) {
    if (!k.task().fds.get((int)a[0])) return Ret::fail(EBADF);
    return pathconf_value(a[1]);
}
// getattrlist(path, attrlist*, buf, size, options) / fgetattrlist(fd, ...): packed from host
// stat in the xnu-1504 layout for armv7 (timespec 8 bytes, attrreference {i32 off, u32 len}
// relative to itself, variable data after the fixed part, 4-byte padding). LaunchServices
// (lsd) registers bundles only through this; with ENOTSUP its store had no apps and every
// Home screen icon fell back to the blank default.
// attrlist: {u16 bitmapcount, u16 reserved, u32 common, vol, dir, file, fork}.
void fake_root_statfs(Kernel& k, struct statfs& f);
// stat of a guest path (parent ids): host stat natively, vfsops in the web build.
void stat_guest(Kernel& k, const std::string& g, struct stat* s) {
#ifdef IOS_USER_VFS_EXTERN
    vfsops::GStat v;
    if (vfsops::stat(g, "/", true, &v) < 0) return;
    s->st_ino = v.ino;
#else
    stat(k.vfs.resolve(g).c_str(), s);
#endif
}
struct AttrPacker {
    std::vector<uint8_t> fixed, var;
    void put(const void* p, size_t n) { const uint8_t* b = (const uint8_t*)p; fixed.insert(fixed.end(), b, b + n); }
    void u32(uint32_t v) { put(&v, 4); }
    void u64(uint64_t v) { put(&v, 8); }
    bool lp64 = false;   // 64-bit task: times are user64_timespec {i64 sec, i64 nsec} (xnu attr_pack_time)
    void ts(const struct timespec& t) {
        if (lp64) { int64_t v[2] = {(int64_t)t.tv_sec, (int64_t)t.tv_nsec}; put(v, 16); }
        else { int32_t v[2] = {(int32_t)t.tv_sec, (int32_t)t.tv_nsec}; put(v, 8); }
    }
    void zero(size_t n) { fixed.insert(fixed.end(), n, 0); }
    // attrreference: offset is from the reference itself; fixed up in finish() once the fixed size is known.
    std::vector<std::pair<size_t, size_t>> refs;   // (fixed offset of ref, var offset)
    void ref(const std::string& s) {
        refs.push_back({fixed.size(), var.size()});
        int32_t r[2] = {0, (int32_t)(s.size() + 1)};
        put(r, 8);
        var.insert(var.end(), s.begin(), s.end());
        var.push_back(0);
        while (var.size() & 3) var.push_back(0);
    }
};
// Packs one object's attributes (u32 length, fixed part, variable part; length left 0) into `out`.
static Ret build_attrs(Kernel& k, const struct stat& s, const std::string& gpath, const uint32_t* al, std::vector<uint8_t>& out, uint32_t opts = 0) {
    uint32_t cmn = al[1], vol = al[2], dir = al[3], file = al[4], fork = al[5];
    uint32_t ext_ret = (opts & 0x20) ? (fork & 0x20) : 0;   // FSOPT_ATTR_CMN_EXTENDED -> ATTR_CMNEXT_RELPATH
    bool isdir = S_ISDIR(s.st_mode);
    if (isdir) file = 0; else dir = 0;   // xnu: file attrs only for files, dir attrs only for dirs
    if (vol && !(vol & 0x80000000)) return Ret::fail(EINVAL);   // ATTR_VOL_INFO required
    AttrPacker p;
    p.lp64 = k.mem().is64;
    auto host_uid = [&](uint32_t u) { return u == getuid() ? 0u : u; };
    GAttr ga;
    bool has_ga = false;
    if (!gpath.empty() && gpath[0] == '/' && !k.vfs.overlay.empty()) {
        std::string h = k.vfs.resolve(gpath, "/", true);
        has_ga = h.rfind(k.vfs.overlay + "/", 0) == 0 && attr_read(h, -1, ga);
    }
    std::string name = gpath == "/" || gpath.empty() ? "/" : gpath.substr(gpath.find_last_of('/') + 1);
    constexpr uint32_t kCmnSupported = 0x7fffffffu;
    constexpr uint32_t kVolSupported = 0xc003ffffu;
    constexpr uint32_t kDirSupported = 0x7u;
    constexpr uint32_t kFileSupported = 0x7fffu;
    if (cmn & 0x80000000) { uint32_t r[5] = {cmn & kCmnSupported, vol & kVolSupported, dir & kDirSupported, file & kFileSupported, ext_ret}; p.put(r, 20); }   // ATTR_CMN_RETURNED_ATTRS
    if (cmn & 0x20000000) p.u32(0);                                  // ERROR (right after RETURNED_ATTRS)
    if (cmn & 0x1) p.ref(name);                                      // NAME
    if (cmn & 0x2) p.u32((uint32_t)s.st_dev);                        // DEVID
    if (cmn & 0x4) { p.u32((uint32_t)s.st_dev); p.u32(0x11); }       // FSID
    if (cmn & 0x8) {                                                  // OBJTYPE
        uint32_t t = S_ISREG(s.st_mode) ? 1 : S_ISDIR(s.st_mode) ? 2 : S_ISBLK(s.st_mode) ? 3 : S_ISCHR(s.st_mode) ? 4
                   : S_ISLNK(s.st_mode) ? 5 : S_ISSOCK(s.st_mode) ? 6 : S_ISFIFO(s.st_mode) ? 7 : 0;
        p.u32(t);
    }
    if (cmn & 0x10) p.u32(16);                                       // OBJTAG (VT_HFS)
    if (cmn & 0x20) { p.u32((uint32_t)s.st_ino); p.u32(0); }         // OBJID
    if (cmn & 0x40) { p.u32((uint32_t)s.st_ino); p.u32(0); }         // OBJPERMANENTID
    if (cmn & 0x80) {                                                 // PAROBJID
        struct stat ps{};
        std::string par = gpath.size() > 1 ? gpath.substr(0, std::max<size_t>(1, gpath.find_last_of('/'))) : "/";
        stat_guest(k, par, &ps);
        p.u32((uint32_t)ps.st_ino); p.u32(0);
    }
    if (cmn & 0x100) p.u32(0);                                       // SCRIPT
    if (cmn & 0x200) p.ts(s.st_birthtimespec);                       // CRTIME
    if (cmn & 0x400) p.ts(s.st_mtimespec);                           // MODTIME
    if (cmn & 0x800) p.ts(s.st_ctimespec);                           // CHGTIME
    if (cmn & 0x1000) p.ts(s.st_atimespec);                          // ACCTIME
    if (cmn & 0x2000) p.zero(p.lp64 ? 16 : 8);                       // BKUPTIME
    if (cmn & 0x4000) p.zero(32);                                    // FNDRINFO
    if (cmn & 0x8000) p.u32(has_ga ? ga.uid : host_uid(s.st_uid));                      // OWNERID
    if (cmn & 0x10000) p.u32(has_ga ? ga.gid : s.st_uid == getuid() ? 0 : s.st_gid);   // GRPID
    if (cmn & 0x20000) p.u32(has_ga ? (s.st_mode & ~07777u) | (ga.mode & 07777) : s.st_mode);   // ACCESSMASK
    if (cmn & 0x40000) p.u32(0);                                     // FLAGS
    if (cmn & 0x80000) p.u32(0);                                     // GEN_COUNT
    if (cmn & 0x100000) p.u32(0);                                    // DOCUMENT_ID
    if (cmn & 0x200000) p.u32(7);                                    // USERACCESS (rwx)
    if (cmn & 0x400000) p.ref("");                                   // EXTENDED_SECURITY
    if (cmn & 0x800000) p.zero(16);                                  // UUID
    if (cmn & 0x1000000) p.zero(16);                                 // GRPUUID
    if (cmn & 0x2000000) p.u64(s.st_ino);                            // FILEID
    if (cmn & 0x4000000) {                                            // PARENTID
        struct stat ps{};
        std::string par = gpath.size() > 1 ? gpath.substr(0, std::max<size_t>(1, gpath.find_last_of('/'))) : "/";
        stat_guest(k, par, &ps);
        p.u64(ps.st_ino);
    }
    // FULLPATH (iOS 6: CFURLEnumerator asks for it and strlcpy's the reference; without it the
    // reader took garbage and mobileassetd/passd faulted in strlen).
    if (cmn & 0x8000000) p.ref(k.vfs.normalize(gpath, k.task().cwd));
    if (cmn & 0x10000000) p.ts(s.st_birthtimespec);                  // ADDEDTIME
    if (cmn & 0x40000000) p.u32(4);                                  // DATA_PROTECT_FLAGS (NSFileProtectionNone)
    if (vol) {
        struct statfs f{};
        fake_root_statfs(k, f);
        if (vol & 0x1) p.u32(0x11);                                  // FSTYPE
        if (vol & 0x2) p.u32(0x482b);                                // SIGNATURE ('H+')
        if (vol & 0x4) p.u64((uint64_t)f.f_blocks * f.f_bsize);      // SIZE
        if (vol & 0x8) p.u64((uint64_t)f.f_bfree * f.f_bsize);       // SPACEFREE
        if (vol & 0x10) p.u64((uint64_t)f.f_bavail * f.f_bsize);     // SPACEAVAIL
        if (vol & 0x20) p.u64(f.f_bsize);                            // MINALLOCATION
        if (vol & 0x40) p.u64(f.f_bsize);                            // ALLOCATIONCLUMP
        if (vol & 0x80) p.u32(f.f_iosize);                           // IOBLOCKSIZE
        if (vol & 0x100) p.u32((uint32_t)f.f_files);                 // OBJCOUNT
        if (vol & 0x200) p.u32((uint32_t)f.f_files);                 // FILECOUNT
        if (vol & 0x400) p.u32(0);                                   // DIRCOUNT
        if (vol & 0x800) p.u32(0xffffffff);                          // MAXOBJCOUNT
        if (vol & 0x1000) p.ref("/");                                // MOUNTPOINT
        if (vol & 0x2000) p.ref("System");                           // NAME
        if (vol & 0x4000) p.u32(f.f_flags);                          // MOUNTFLAGS
        if (vol & 0x8000) p.ref("/dev/disk0s1");                     // MOUNTEDDEVICE
        if (vol & 0x10000) p.u64(0);                                 // ENCODINGSUSED
        if (vol & 0x20000) p.zero(32);                               // CAPABILITIES
        if (vol & 0x40000000) p.zero(40);                            // ATTRIBUTES
    }
    if (dir) {
        if (dir & 0x1) p.u32((uint32_t)s.st_nlink);                  // LINKCOUNT
        if (dir & 0x2) p.u32(s.st_nlink > 2 ? (uint32_t)s.st_nlink - 2 : 0);   // ENTRYCOUNT (approx.)
        if (dir & 0x4) p.u32(gpath == "/" ? 1 : 0);                  // MOUNTSTATUS
    }
    if (file) {
        if (file & 0x1) p.u32((uint32_t)s.st_nlink);                 // LINKCOUNT
        if (file & 0x2) p.u64(s.st_size);                            // TOTALSIZE
        if (file & 0x4) p.u64((uint64_t)s.st_blocks * 512);          // ALLOCSIZE
        if (file & 0x8) p.u32(s.st_blksize);                         // IOBLOCKSIZE
        if (file & 0x10) p.u32(s.st_blksize);                        // CLUMPSIZE
        if (file & 0x20) p.u32((uint32_t)s.st_rdev);                 // DEVTYPE
        if (file & 0x40) p.u32(0);                                   // FILETYPE
        if (file & 0x80) p.u32(1);                                   // FORKCOUNT
        if (file & 0x100) p.ref("");                                 // FORKLIST
        if (file & 0x200) p.u64(s.st_size);                          // DATALENGTH
        if (file & 0x400) p.u64((uint64_t)s.st_blocks * 512);        // DATAALLOCSIZE
        if (file & 0x800) p.zero(64);                                // DATAEXTENTS
        if (file & 0x1000) p.u64(0);                                 // RSRCLENGTH
        if (file & 0x2000) p.u64(0);                                 // RSRCALLOCSIZE
        if (file & 0x4000) p.zero(64);                               // RSRCEXTENTS
    }
    if (ext_ret & 0x20) {                                             // ATTR_CMNEXT_RELPATH
        std::string rel = k.vfs.normalize(gpath, k.task().cwd);
        if (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        p.ref(rel);
    }
    // Assemble: u32 length, fixed part, variable part.
    size_t fixed_end = 4 + p.fixed.size();
    for (auto& [fo, vo] : p.refs) {
        int32_t off = (int32_t)(fixed_end + vo - (4 + fo));
        memcpy(p.fixed.data() + fo, &off, 4);
    }
    out.assign(4, 0);
    out.insert(out.end(), p.fixed.begin(), p.fixed.end());
    out.insert(out.end(), p.var.begin(), p.var.end());
    if (k.trace) fprintf(stderr, "[bsd] %d getattrlist(%s, cmn 0x%x vol 0x%x dir 0x%x file 0x%x) = %zu bytes\n", k.task().pid, gpath.c_str(), cmn, vol, dir, file, out.size());
    return Ret::ok(0);
}
Ret do_getattrlist(Kernel& k, const struct stat& s, const std::string& gpath, uint32_t alp, uint32_t buf, uint32_t size, uint32_t opts) {
    uint32_t al[6] = {};
    if (!k.mem().read(alp, al, sizeof al)) return Ret::fail(EFAULT);
    if ((al[0] & 0xffff) != 5) return Ret::fail(EINVAL);   // ATTR_BIT_MAP_COUNT
    std::vector<uint8_t> out;
    if (Ret r = build_attrs(k, s, gpath, al, out, opts); r.err) return r;
    uint32_t full = (uint32_t)out.size();
    uint32_t n = std::min<uint32_t>(full, size);
    uint32_t len = (opts & 0x4) ? full : n;   // FSOPT_REPORT_FULLSIZE
    memcpy(out.data(), &len, 4);
    if (n && !k.mem().write(buf, out.data(), n)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}
// getattrlistbulk(dirfd, attrlist*, buf, bufsize, u64 options) (xnu-2782, syscall 461): attributes of the next
// directory entries ("." and ".." never), one record each {u32 length; ...}, records padded to 8 bytes.
// ATTR_CMN_RETURNED_ATTRS is required, volume attributes are refused. Returns the record count, 0 at the end.
// iOS 8 CFURLEnumerator / NSFileManager enumerate directories with it.
Ret sys_getattrlistbulk(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    if (Ret r = dir_fd_check(*f); r.err) return r;
    uint32_t al[6] = {};
    if (!k.mem().read(a[1], al, sizeof al)) return Ret::fail(EFAULT);
    if ((al[0] & 0xffff) != 5 || !(al[1] & 0x80000000) || al[2]) return Ret::fail(EINVAL);
    if (!list_dir(k, *f)) return Ret::fail(ENOTDIR);
    uint32_t used = 0, count = 0;
    std::string base = f->gpath == "/" ? "" : f->gpath;
    while (f->dpos < f->ents.size()) {
        auto& e = f->ents[f->dpos];
        if (e.name == "." || e.name == "..") { f->dpos++; continue; }
        std::string g = base + "/" + e.name;
        struct stat st;
        if (lstat(k.vfs.resolve(g, "/", false).c_str(), &st) < 0) { f->dpos++; continue; }
        std::vector<uint8_t> rec;
        if (Ret r = build_attrs(k, st, g, al, rec); r.err) return r;
        while (rec.size() & 7) rec.push_back(0);
        uint32_t len = (uint32_t)rec.size();
        if (used + len > a[3]) { if (!count) return Ret::fail(ERANGE); break; }
        memcpy(rec.data(), &len, 4);
        if (!k.mem().write(a[2] + used, rec.data(), len)) return Ret::fail(EFAULT);
        used += len;
        count++;
        f->dpos++;
    }
    return Ret::ok(count);
}
Ret sys_getattrlist(Kernel& k, const uint32_t* a) {
    std::string g = k.gpath(a[0]);
    std::string h = k.hpath(a[0], !(a[4] & 1));   // FSOPT_NOFOLLOW
    struct stat s;
    if (((a[4] & 1) ? lstat(h.c_str(), &s) : stat(h.c_str(), &s)) < 0) return Ret::fail(errno);
    return do_getattrlist(k, s, g, a[1], a[2], a[3], a[4]);
}
// setattrlist(path, attrlist*, buf, size, options): stores times (access / modification), the mode and
// the safe chflags subset on the host file (rootfs-only regular files are copied up first). Creation
// time, Finder info, owner and group are accepted and dropped; any other attribute group is accepted
// untouched, as before.
Ret sys_setattrlist(Kernel& k, const uint32_t* a) {
    struct stat s;
    bool nofollow = a[4] & 1;   // FSOPT_NOFOLLOW (lchflags): a dangling symlink still exists
    std::string g, h = k.vfs.resolve(k.str(a[0]), k.task().cwd, !nofollow, &g);
    if ((nofollow ? lstat(h.c_str(), &s) : stat(h.c_str(), &s)) < 0) return Ret::fail(errno);
    uint32_t al[6] = {};
    if (!k.mem().read(a[1], al, sizeof al)) return Ret::fail(EFAULT);
    if ((al[0] & 0xffff) != 5) return Ret::fail(EINVAL);
    uint32_t cmn = al[1];
    const uint32_t known = 0x100 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000 | 0x40000;
    if (al[2] | al[3] | al[4] | al[5] || (cmn & ~known) || !cmn) return Ret::ok(0);
    uint8_t buf[128];
    size_t need = 0;   // values come in bit order
    static const struct { uint32_t bit; size_t sz; } layout[] = {{0x100, 4}, {0x200, 8}, {0x400, 8}, {0x800, 8}, {0x1000, 8}, {0x2000, 8},
                                                                  {0x4000, 32}, {0x8000, 4}, {0x10000, 4}, {0x20000, 4}, {0x40000, 4}};
    for (auto& l : layout) if (cmn & l.bit) need += l.sz;
    if (a[3] < need || need > sizeof buf) return Ret::fail(EINVAL);
    if (!k.mem().read(a[2], buf, need)) return Ret::fail(EFAULT);
    struct timespec ts[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    uint32_t mode = 0, flags = 0;
    bool hmode = false, hflags = false;
    size_t off = 0;
    for (auto& l : layout) {
        if (!(cmn & l.bit)) continue;
        const uint8_t* p = buf + off;
        off += l.sz;
        int32_t t[2];
        switch (l.bit) {
        case 0x400: memcpy(t, p, 8); ts[1] = {t[0], t[1]}; break;   // MODTIME
        case 0x1000: memcpy(t, p, 8); ts[0] = {t[0], t[1]}; break;  // ACCTIME
        case 0x20000: memcpy(&mode, p, 4); hmode = true; break;
        case 0x40000: memcpy(&flags, p, 4); hflags = true; break;
        default: break;
        }
    }
    std::string t = attr_target(k, g, h);
    if (t.empty()) return Ret::ok(0);
    if (ts[0].tv_nsec != UTIME_OMIT || ts[1].tv_nsec != UTIME_OMIT) utimensat(AT_FDCWD, t.c_str(), ts, nofollow ? AT_SYMLINK_NOFOLLOW : 0);
    if (hmode && !nofollow) chmod(t.c_str(), (mode_t)(mode & 07777));
    if (hflags) host_chflags(t, flags, !nofollow);
    return Ret::ok(0);
}
Ret sys_fgetattrlist(Kernel& k, const uint32_t* a) {
    auto f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(EBADF);
    struct stat s;
    if (hostio::fstat(f->fd, &s) < 0) return Ret::fail(errno);
    std::string g = f->gpath;
    if (g.empty()) {
        char p[MAXPATHLEN];
        if (hostio::fcntl(f->fd, gabi::F_GETPATH_, p) == 0) g = k.vfs.to_guest(p);
    }
    return do_getattrlist(k, s, g, a[1], a[2], a[3], a[4]);
}

// struct statfs64 has no pointer-size or 64-bit-alignment differences between armv7 and
// the arm64 host (u32,u32 then u64s), so the host struct is copied as is (2168 bytes).
static_assert(sizeof(struct statfs) == 2168);
void fake_root_statfs(Kernel& k, struct statfs& f) {
    statfs(k.vfs.root.c_str(), &f);
    strlcpy(f.f_mntonname, "/", sizeof f.f_mntonname);
    strlcpy(f.f_mntfromname, "/dev/disk0s1", sizeof f.f_mntfromname);
    strlcpy(f.f_fstypename, "hfs", sizeof f.f_fstypename);
    f.f_flags = MNT_RDONLY | MNT_ROOTFS | MNT_LOCAL;
}
// The data partition (/private/var) is the overlay: a writable mount with the host's free space.
// With only the full read-only rootfs (0 bytes free), Camera refused to start ("Cannot Take
// Photo: not enough disk space").
// Sizes are a 16 GB iPhone 4's (14 GiB formatted = root + data; About shows the data partition,
// ~13.2 GB, and "Available" ~12.7 GB), with free space
// capped by the host's real free space so the guest never promises more than the disk has.
void fake_data_statfs(Kernel& k, struct statfs& f) {
    statfs(k.vfs.overlay.empty() ? "/" : k.vfs.overlay.c_str(), &f);
    {
        struct statfs r{};
        statfs(k.vfs.root.c_str(), &r);
        const uint64_t bs = 4096, total = 14ull << 30;
        uint64_t root = (uint64_t)r.f_blocks * r.f_bsize;
        uint64_t data = (total > root + (1ull << 30) ? total - root : 13ull << 30) / bs;
        uint64_t used = (300ull << 20) / bs;   // a fresh phone's /private/var
        uint64_t host_free = (uint64_t)f.f_bavail * f.f_bsize / bs;
        uint64_t free = std::min<uint64_t>(data - used, host_free);
        f.f_bsize = (uint32_t)bs;
        f.f_iosize = 1 << 20;
        f.f_blocks = data;
        f.f_bfree = f.f_bavail = free;
    }
    strlcpy(f.f_mntonname, "/private/var", sizeof f.f_mntonname);
    strlcpy(f.f_mntfromname, "/dev/disk0s2", sizeof f.f_mntfromname);
    strlcpy(f.f_fstypename, "hfs", sizeof f.f_fstypename);
    f.f_flags = MNT_LOCAL | MNT_NOSUID | MNT_NODEV;
}
bool is_data_path(const std::string& g) {
    return g == "/var" || g.rfind("/var/", 0) == 0 || g == "/private/var" || g.rfind("/private/var/", 0) == 0;
}
Ret sys_getfsstat64(Kernel& k, const uint32_t* a) {
    // Root (the rootfs) and the data partition (the overlay). (buf, bufsize, flags)
    if (!a[0]) return Ret::ok(2);
    uint32_t n = std::min<uint32_t>(2, a[1] / sizeof(struct statfs));
    for (uint32_t i = 0; i < n; i++) {
        struct statfs f;
        if (i == 0) fake_root_statfs(k, f); else fake_data_statfs(k, f);
        k.mem().write(a[0] + i * sizeof f, &f, sizeof f);
    }
    return Ret::ok(n);
}
Ret sys_fstatfs64(Kernel& k, const uint32_t* a) {
    int h = k.hfd(a[0]);
    if (h < 0) return Ret::fail(EBADF);
    char path[MAXPATHLEN] = {};
    auto file = k.task().fds.get((int)a[0]);
    bool data = file && !file->gpath.empty() ? is_data_path(file->gpath)
              : !k.vfs.overlay.empty() && hostio::fcntl(h, gabi::F_GETPATH_, path) == 0 && std::string(path).rfind(k.vfs.overlay + "/", 0) == 0;
    struct statfs f;
    if (data) fake_data_statfs(k, f); else fake_root_statfs(k, f);
    k.mem().write(a[1], &f, sizeof f);
    return Ret::ok(0);
}
Ret sys_statfs64(Kernel& k, const uint32_t* a) {
    struct statfs f;
    if (is_data_path(k.vfs.canonical(k.gpath(a[0]), "/"))) fake_data_statfs(k, f); else fake_root_statfs(k, f);
    k.mem().write(a[1], &f, sizeof f);
    return Ret::ok(0);
}

// iPhone OS 1.x (xnu-933) libSystem has no statfs64 calls: statfs 157, fstatfs 158 and getfsstat 18 take the old
// struct statfs (no 64-bit inodes; MFSNAMELEN 15, MNAMELEN 90), 272 bytes, all 32-bit fields.
struct StatfsOld {
    int16_t f_otype, f_oflags;
    int32_t f_bsize, f_iosize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    uint32_t f_owner;
    int16_t f_reserved1, f_type;
    int32_t f_flags;
    int32_t f_reserved2[2];
    char f_fstypename[15], f_mntonname[90], f_mntfromname[90];
    char f_reserved3;
    int32_t f_reserved4[4];
};
static_assert(sizeof(StatfsOld) == 272);
static void put_statfs_old(Kernel& k, uint32_t addr, const struct statfs& f) {
    StatfsOld o{};
    auto c = [](uint64_t v) { return (int32_t)std::min<uint64_t>(v, 0x7fffffff); };
    o.f_bsize = c(f.f_bsize);
    o.f_iosize = c(f.f_iosize);
    o.f_blocks = c(f.f_blocks);
    o.f_bfree = c(f.f_bfree);
    o.f_bavail = c(f.f_bavail);
    o.f_files = c(f.f_files);
    o.f_ffree = c(f.f_ffree);
    memcpy(o.f_fsid, &f.f_fsid, 8);
    o.f_owner = f.f_owner;
    o.f_type = (int16_t)f.f_type;
    o.f_flags = (int32_t)f.f_flags;
    strlcpy(o.f_fstypename, f.f_fstypename, sizeof o.f_fstypename);
    strlcpy(o.f_mntonname, f.f_mntonname, sizeof o.f_mntonname);
    strlcpy(o.f_mntfromname, f.f_mntfromname, sizeof o.f_mntfromname);
    k.mem().write(addr, &o, sizeof o);
}
Ret sys_statfs_old(Kernel& k, const uint32_t* a) {
    struct statfs f;
    if (is_data_path(k.vfs.canonical(k.gpath(a[0]), "/"))) fake_data_statfs(k, f); else fake_root_statfs(k, f);
    put_statfs_old(k, a[1], f);
    return Ret::ok(0);
}
Ret sys_fstatfs_old(Kernel& k, const uint32_t* a) {
    if (k.hfd(a[0]) < 0) return Ret::fail(EBADF);
    auto file = k.task().fds.get((int)a[0]);
    struct statfs f;
    if (file && is_data_path(file->gpath)) fake_data_statfs(k, f); else fake_root_statfs(k, f);
    put_statfs_old(k, a[1], f);
    return Ret::ok(0);
}
Ret sys_getfsstat_old(Kernel& k, const uint32_t* a) {
    if (!a[0]) return Ret::ok(2);
    uint32_t n = std::min<uint32_t>(2, a[1] / sizeof(StatfsOld));
    for (uint32_t i = 0; i < n; i++) {
        struct statfs f;
        if (i == 0) fake_root_statfs(k, f); else fake_data_statfs(k, f);
        put_statfs_old(k, a[0] + i * sizeof(StatfsOld), f);
    }
    return Ret::ok(n);
}

}  // namespace

void register_bsd_ios1(SyscallTable& t) {
    t.bsd[18] = sys_getfsstat_old;
    t.bsd[157] = sys_statfs_old;
    t.bsd[158] = sys_fstatfs_old;
    t.bsd_names[18] = "getfsstat";
    t.bsd_names[157] = "statfs";
    t.bsd_names[158] = "fstatfs";
}

// Host path for a guest open() that may write (open, posix_spawn file actions): always in the overlay.
// A visible rootfs-only regular file is copied up first (O_TRUNC empties it anyway), so writes never
// reach the rootfs. A file the guest deleted (whiteout) comes back empty, not with its old contents.
std::string open_write_path(Kernel& k, const std::string& g, const std::string& cwd, int flags) {
    bool follow = !(flags & O_NOFOLLOW);
    struct stat lr;
    bool lower = !k.vfs.overlay.empty() && !(flags & O_TRUNC) &&
                 k.vfs.lower_exists(k.vfs.canonical(g, cwd, follow), &lr) && S_ISREG(lr.st_mode);
    std::string h = k.vfs.resolve_write(g, cwd, follow);   // lifts a whiteout: check `lower` first
    struct stat so;
    if (lower && in_overlay(k, h) && lstat(h.c_str(), &so) < 0) copy_up(k, k.vfs.canonical(g, cwd, follow));
    return h;
}

#ifdef IOS_USER_VFS_EXTERN
// The web glue's getattrlist/fgetattrlist (glue/vfs_glue.cpp) pack through the same code.
Ret web_do_getattrlist(Kernel& k, const struct stat& s, const std::string& gpath, uint32_t alp, uint32_t buf, uint32_t size, uint32_t opts) {
    return do_getattrlist(k, s, gpath, alp, buf, size, opts);
}
#endif

// POSIX aio (xnu bsd/kern/kern_aio.c), done synchronously: aio_read/aio_write run the I/O at
// submit time, so a request is complete by the time the guest can ask. Results wait per
// (pid, aiocb) until aio_return collects them, as XNU keeps them on the proc's done queue.
// armv7 struct aiocb (48 bytes, int64 4-byte aligned): fildes@0 offset@4 buf@12 nbytes@16
// reqprio@20 sigevent@24 (notify@24 signo@28 value@32 function@36 attributes@40) lio_opcode@44.
// Completion notification (SIGEV_SIGNAL/SIGEV_THREAD) is not delivered; pollers (aio_error,
// aio_suspend) see the request done at once.
namespace {
struct AioResult { int64_t ret; int err; };
std::mutex aio_mu;
std::map<std::pair<int, uint32_t>, AioResult> aio_done;
constexpr int kLioNop = 0, kLioRead = 1, kLioWrite = 2;
constexpr int kAioAllDone = 1;   // AIO_ALLDONE
constexpr uint32_t kAioListMax = 16;   // AIO_LISTIO_MAX

Ret aio_submit(Kernel& k, uint32_t cb, bool write) {
    if (!cb || !k.mem().is_mapped(cb) || !k.mem().is_mapped(cb + 47)) return Ret::fail(EINVAL);
    int fd = (int)k.mem().r32(cb);
    int64_t off = (int64_t)((uint64_t)k.mem().r32(cb + 4) | ((uint64_t)k.mem().r32(cb + 8) << 32));
    uint32_t buf = k.mem().r32(cb + 12), n = k.mem().r32(cb + 16);
    int hfd = k.hfd((uint32_t)fd);
    if (hfd < 0) return Ret::fail(EBADF);
    if (off < 0 || (int32_t)n < 0) return Ret::fail(EINVAL);   // aio_validate
    {
        std::lock_guard<std::mutex> g(aio_mu);
        if (aio_done.count({k.task().pid, cb})) return Ret::fail(EAGAIN);   // aiocb already queued
    }
    if (n && !k.mem().is_mapped(buf)) return Ret::fail(EFAULT);
    ssize_t r;
    {
        mem::GuestSpan s(k.mem(), buf, n, write, !write);
        r = write ? hostio::pwrite(hfd, s.data(), n, off) : hostio::pread(hfd, s.data(), n, off);
        if (!write) s.done(r);
    }
    if (!write && stats::on && r > 0) stats::fd_read(hfd, off, r);
    std::lock_guard<std::mutex> g(aio_mu);
    aio_done[{k.task().pid, cb}] = r < 0 ? AioResult{-1, errno} : AioResult{(int64_t)r, 0};
    return Ret::ok(0);
}
}  // namespace

Ret sys_aio_read(Kernel& k, const uint32_t* a) { return aio_submit(k, a[0], false); }
Ret sys_aio_write(Kernel& k, const uint32_t* a) { return aio_submit(k, a[0], true); }
Ret sys_aio_error(Kernel& k, const uint32_t* a) {   // the request's errno as the return value
    std::lock_guard<std::mutex> g(aio_mu);
    auto it = aio_done.find({k.task().pid, a[0]});
    return it == aio_done.end() ? Ret::fail(EINVAL) : Ret::ok(it->second.err);
}
Ret sys_aio_return(Kernel& k, const uint32_t* a) {   // collects (and forgets) the result
    std::lock_guard<std::mutex> g(aio_mu);
    auto it = aio_done.find({k.task().pid, a[0]});
    if (it == aio_done.end()) return Ret::fail(EINVAL);
    int64_t r = it->second.ret;
    aio_done.erase(it);
    return Ret::ok((int32_t)r);
}
Ret sys_aio_suspend(Kernel& k, const uint32_t* a) {   // (list, nent, timeout): any listed request done -> 0
    if ((int32_t)a[1] <= 0 || a[1] > kAioListMax) return Ret::fail(EINVAL);
    std::lock_guard<std::mutex> g(aio_mu);
    for (uint32_t i = 0; i < a[1]; i++) {
        uint32_t cb = k.mem().r32(a[0] + i * 4);
        if (cb && aio_done.count({k.task().pid, cb})) return Ret::ok(0);
    }
    return Ret::fail(EAGAIN);   // nothing outstanding to wait for: behave as an expired timeout
}
Ret sys_aio_cancel(Kernel&, const uint32_t*) { return Ret::ok(kAioAllDone); }
Ret sys_lio_listio(Kernel& k, const uint32_t* a) {   // (mode, list, nent, sigevent)
    if ((int32_t)a[2] <= 0 || a[2] > kAioListMax) return Ret::fail(EINVAL);
    int bad = 0;
    for (uint32_t i = 0; i < a[2]; i++) {
        uint32_t cb = k.mem().r32(a[1] + i * 4);
        if (!cb) continue;
        int op = (int)k.mem().r32(cb + 44);
        if (op == kLioNop) continue;
        if (op != kLioRead && op != kLioWrite) { bad = EINVAL; continue; }
        Ret r = aio_submit(k, cb, op == kLioWrite);
        if (r.err) bad = r.err;
    }
    return bad ? Ret::fail(EIO) : Ret::ok(0);
}

void register_bsd_file(SyscallTable& t) {
    t.bsd[314] = sys_aio_return;
    t.bsd[315] = sys_aio_suspend;
    t.bsd[316] = sys_aio_cancel;
    t.bsd[317] = sys_aio_error;
    t.bsd[318] = sys_aio_read;
    t.bsd[319] = sys_aio_write;
    t.bsd[320] = sys_lio_listio;
    t.bsd[3] = sys_read;
    t.bsd[201] = sys_ftruncate;
    t.bsd[266] = sys_shm_open;
    t.bsd[267] = sys_shm_unlink;
    t.bsd[4] = sys_write;
    t.bsd[5] = sys_open;
    t.bsd[6] = sys_close;
    t.bsd[12] = sys_chdir;
    t.bsd[61] = sys_chroot;
    t.bsd[33] = sys_access;
    t.bsd[41] = sys_dup;
    t.bsd[54] = sys_ioctl;
    t.bsd[58] = sys_readlink;
    t.bsd[90] = sys_dup2;
    t.bsd[92] = sys_fcntl;
    t.bsd[120] = sys_readv;
    t.bsd[121] = sys_writev;
    t.bsd[153] = sys_pread;
    t.bsd[154] = sys_pwrite;
    t.bsd[188] = sys_stat;
    t.bsd[189] = sys_fstat;
    t.bsd[190] = sys_lstat;
    t.bsd[196] = sys_getdirentries;
    t.bsd[199] = sys_lseek;
    t.bsd[338] = sys_stat64;
    t.bsd[339] = sys_fstat64;
    t.bsd[340] = sys_lstat64;
    t.bsd[341] = sys_stat64_ext;
    t.bsd[342] = sys_lstat64_ext;
    t.bsd[343] = sys_fstat64_ext;
    t.bsd[345] = sys_statfs64;
    t.bsd[346] = sys_fstatfs64;
    t.bsd[9] = sys_link;
    t.bsd[10] = sys_unlink;
    t.bsd[13] = sys_fchdir;
    t.bsd[15] = sys_chmod;
    t.bsd[16] = sys_chown;
    t.bsd[57] = sys_symlink;
    t.bsd[95] = sys_fd_ok;      // fsync
    t.bsd[123] = sys_fchown;
    t.bsd[124] = sys_fchmod;
    t.bsd[128] = sys_rename;
    t.bsd[131] = sys_flock;
    t.bsd[132] = sys_mkfifo;
    t.bsd[14] = sys_mknod;
    t.bsd[187] = sys_fd_ok;     // fdatasync
    t.bsd[136] = sys_mkdir;
    t.bsd[137] = sys_rmdir;
    t.bsd[138] = sys_utimes;
    t.bsd[139] = sys_futimes;
    t.bsd[191] = sys_pathconf;
    t.bsd[192] = sys_fpathconf;
    t.bsd[200] = sys_truncate;
    t.bsd[220] = sys_getattrlist;
    t.bsd[228] = sys_fgetattrlist;
    if (profile::ios8plus()) { t.bsd[461] = sys_getattrlistbulk; t.bsd_names[461] = "getattrlistbulk"; }   // xnu-2782
    t.bsd[221] = sys_setattrlist;   // times, mode, safe flags stored; Finder info / owner dropped
    t.bsd[34] = sys_chflags;    // proc.cpp's later sys_ok registration still wins until removed
    t.bsd[35] = sys_fchflags;
    t.bsd[344] = sys_getdirentries64;
    t.bsd[364] = sys_lchown;
    t.bsd[408] = sys_fd_ok;     // fsync_nocancel
    t.bsd[347] = sys_getfsstat64;
    // *_nocancel variants (xnu-1504 numbering)
    t.bsd[396] = sys_read;
    t.bsd[397] = sys_write;
    t.bsd[398] = sys_open;
    t.bsd[399] = sys_close;
    t.bsd[406] = sys_fcntl;
    t.bsd[414] = sys_pread;   // pread_nocancel
    t.bsd[415] = sys_pwrite;  // pwrite_nocancel
    t.bsd[411] = sys_readv;  // readv_nocancel
    t.bsd[412] = sys_writev; // writev_nocancel
}

}  // namespace kern
