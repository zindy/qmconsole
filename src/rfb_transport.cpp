// src/rfb_transport.cpp
//
// RFB (Raw + CopyRect) client over a socketpair wired to `qm vncproxy <vmid>`.
//
// The VM configuration is never touched: Proxmox's own `qm vncproxy` performs
// the local API authentication, enables the VM's VNC server and relays raw
// RFB traffic over stdio. We just decode it.
//
// Threading: a single I/O thread owns the socket and mutates the mirrored
// framebuffer; the SDL thread only pulls coherent snapshots under fb_mutex_, so
// no lock is ever held across a blocking read and frames can never tear.

#include "rfb_transport.hpp"

#include "vnc_auth.hpp"

#include <algorithm>
#include <cstdarg>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace qmconsole {
namespace {

constexpr int32_t ENC_RAW = 0;
constexpr uint32_t ENC_COPY_RECT = 1u;              // RFC 6143: CopyRect = 1
constexpr uint32_t ENC_DESKTOP_SIZE = 0xFFFFFF21u;  // -223
constexpr uint32_t ENC_BELL = 0xFFFFFF19u;          // -231
constexpr uint32_t ENC_XCURSOR = 0xFFFFFF20u;       // -224
constexpr uint32_t ENC_POINTER_TYPE = 0xFFFFFEFFu;  // -257, QEMU: absolute/relative pointer

constexpr size_t MAX_MSG_BYTES = 64u * 1024u * 1024u;

void put_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

void put_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

uint16_t get_u16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t get_u32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

int32_t get_i32(const uint8_t* p) { return static_cast<int32_t>(get_u32(p)); }

int set_cloexec(int fd, bool on) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0) return -1;
    flags = on ? (flags | FD_CLOEXEC) : (flags & ~FD_CLOEXEC);
    return fcntl(fd, F_SETFD, flags);
}

uint32_t scale_component(uint32_t v, uint32_t max) {
    if (max == 0) return 0;
    if (max == 255) return (v << 24) & 0xFF000000u;
    // Scale an arbitrary-depth component up to 8 bits.
    return ((v * 255 + max / 2) / max) << 24;
}

// 8 random alphanumerics. VNC authentication only ever uses the first 8 bytes
// of the password, so a longer ticket would add nothing. Rejection sampling
// keeps the characters uniform.
bool make_ticket(std::string* out) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    out->clear();
    while (out->size() < 8) {
        uint8_t buf[32];
        ssize_t n = getrandom(buf, sizeof(buf), 0);
        if (n <= 0) {
            if (errno == EINTR) continue;
            return false;
        }
        for (ssize_t i = 0; i < n && out->size() < 8; ++i) {
            if (buf[i] < 248) out->push_back(kAlphabet[buf[i] % 62]);  // 248 = 62 * 4
        }
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

RfbTransport::~RfbTransport() { stop(); }

bool RfbTransport::spawn_child(long vmid, const TransportOptions& opt, int sv[2],
                               std::string* err) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        *err = std::string("socketpair(AF_UNIX) failed: ") + strerror(errno);
        return false;
    }
    for (int i = 0; i < 2; ++i) set_cloexec(sv[i], true);

    // Child stderr goes into a pipe we drain, so `qm` diagnostics (e.g. "VM
    // does not exist") surface instead of being silently swallowed.
    int err_pipe[2] = {-1, -1};
    if (pipe(err_pipe) == 0) {
        set_cloexec(err_pipe[0], true);
        set_cloexec(err_pipe[1], false);  // inherited by child
    }

    pid_t pid = fork();
    if (pid < 0) {
        *err = std::string("fork() failed: ") + strerror(errno);
        if (sv[0] >= 0) close(sv[0]);
        if (sv[1] >= 0) close(sv[1]);
        if (err_pipe[0] >= 0) close(err_pipe[0]);
        if (err_pipe[1] >= 0) close(err_pipe[1]);
        return false;
    }

    if (pid == 0) {
        // Child: stdin AND stdout -> the same socketpair end (sv[0]); the parent
        // keeps sv[1]. Using both ends here would loop the child's output back
        // into its own stdin and the parent would never see a byte.
        dup2(sv[0], STDIN_FILENO);
        dup2(sv[0], STDOUT_FILENO);
        if (err_pipe[1] >= 0) dup2(err_pipe[1], STDERR_FILENO);
        if (sv[0] > 2) close(sv[0]);
        if (sv[1] > 2) close(sv[1]);
        if (err_pipe[0] >= 0) close(err_pipe[0]);
        if (err_pipe[1] >= 0) close(err_pipe[1]);

        std::string vmid_str = std::to_string(vmid);
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(opt.qm_path.c_str()));
        argv.push_back(const_cast<char*>("vncproxy"));
        argv.push_back(const_cast<char*>(vmid_str.c_str()));
        argv.push_back(nullptr);

        // `qm vncproxy` refuses to run without a ticket ("VNC proxy without
        // password is forbidden"): it sets it as the VM's VNC password, and we
        // answer the resulting VNC-auth challenge with the same string. Plain
        // setenv() is fine here: this is the child between fork and exec, and
        // the process has no other threads yet.
        setenv("LC_PVE_TICKET", ticket_.c_str(), 1);

        execvp(argv[0], argv.data());
        _exit(127);  // execvp failed (qm not installed / not on PATH)
    }

    // Parent
    close(sv[0]);
    sv[0] = -1;
    if (err_pipe[1] >= 0) close(err_pipe[1]);
    err_fd_ = (err_pipe[0] >= 0) ? err_pipe[0] : -1;
    child_pid_ = static_cast<int>(pid);
    sock_ = sv[1];

    if (verbose_) {
        fprintf(stderr, "[qmconsole] spawned %s vncproxy %ld (pid %d)\n", opt.qm_path.c_str(),
                vmid, child_pid_);
    }
    return true;
}

bool RfbTransport::start(long vmid, const TransportOptions& opt, FramebufferCallback on_fb,
                         ResizeCallback on_resize, CloseCallback on_close, std::string* err) {
    if (running_.load()) {
        *err = "transport already started";
        return false;
    }
    qm_path_ = opt.qm_path;
    verbose_ = opt.verbose;
    on_resize_ = std::move(on_resize);
    on_close_ = std::move(on_close);

    if (!make_ticket(&ticket_)) {
        *err = std::string("cannot get random bytes for the session ticket: ") + strerror(errno);
        return false;
    }

    int sv[2] = {-1, -1};
    if (!spawn_child(vmid, opt, sv, err)) return false;

    running_.store(true, std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);

    io_ = std::thread([this, vmid, opt, on_fb]() { io_thread(vmid, opt, on_fb); });
    return true;
}

void RfbTransport::stop() {
    stop_requested_.store(true, std::memory_order_release);

    // Unblock the I/O thread's blocking poll()/read() immediately.
    if (sock_ >= 0) {
        shutdown(sock_, SHUT_RDWR);
    }

    if (io_.joinable()) io_.join();
    running_.store(false, std::memory_order_release);

    if (sock_ >= 0) {
        close(sock_);
        sock_ = -1;
    }

    // Bounded reaping so a wedged proxy can never hang shutdown.
    if (child_pid_ > 0 && !child_exited_) {
        for (int i = 0; i < 20 && !reap_child(); ++i) {
            usleep(50 * 1000);
            if (i == 9) {
                fprintf(stderr, "[qmconsole] proxy pid %d not exiting, sending SIGTERM\n",
                        child_pid_);
                kill(static_cast<pid_t>(child_pid_), SIGTERM);
            }
        }
        if (!child_exited_) {
            kill(static_cast<pid_t>(child_pid_), SIGKILL);
            int status = 0;
            waitpid(static_cast<pid_t>(child_pid_), &status, 0);
            child_exited_ = true;
        }
    }

    if (err_fd_ >= 0) {
        close(err_fd_);
        err_fd_ = -1;
    }
}

bool RfbTransport::reap_child() {
    if (child_pid_ <= 0 || child_exited_) return child_exited_;
    int status = 0;
    pid_t r = waitpid(static_cast<pid_t>(child_pid_), &status, WNOHANG);
    if (r == static_cast<pid_t>(child_pid_)) {
        child_exited_ = true;
        exit_status_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        return true;
    }
    if (r < 0 && errno != EINTR && errno != EAGAIN) {
        child_exited_ = true;
        exit_status_ = 0;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cross-thread state
// ---------------------------------------------------------------------------

bool RfbTransport::take_update(Update& out) {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    if (pending_.empty()) return false;
    out = pending_;
    pending_ = Update{};
    return true;
}

RfbTransport::SessionStats RfbTransport::stats() const {
    SessionStats s;
    s.updates = stat_updates_.load(std::memory_order_relaxed);
    s.rects = stat_rects_.load(std::memory_order_relaxed);
    s.raw_rects = stat_raw_.load(std::memory_order_relaxed);
    s.copy_rects = stat_copy_.load(std::memory_order_relaxed);
    s.raw_pixels = stat_raw_pixels_.load(std::memory_order_relaxed);
    s.resizes = stat_resizes_.load(std::memory_order_relaxed);
    return s;
}

bool RfbTransport::snapshot(FramebufferInfo& info, std::vector<uint32_t>& pixels) {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    if (!fi_.valid() || fb_.empty()) return false;
    info = fi_;
    pixels = fb_;
    return true;
}

bool RfbTransport::copy_region(int x, int y, int w, int h, std::vector<uint32_t>& out) {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    if (!fi_.valid() || fb_.empty()) return false;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (w <= 0 || h <= 0) return false;
    if (x + w > fi_.width) w = fi_.width - x;
    if (y + h > fi_.height) h = fi_.height - y;
    if (w <= 0 || h <= 0) return false;

    const size_t wu = static_cast<size_t>(w);
    const size_t hu = static_cast<size_t>(h);
    const size_t fwu = static_cast<size_t>(fi_.width);
    const size_t xu = static_cast<size_t>(x);
    const size_t yu = static_cast<size_t>(y);
    out.resize(wu * hu);  // every pixel is written below; no need to pre-fill
    for (size_t row = 0; row < hu; ++row) {
        const size_t src = (yu + row) * fwu + xu;
        const size_t dst = row * wu;
        std::copy(fb_.data() + src, fb_.data() + src + wu, out.data() + dst);
    }
    return true;
}

void RfbTransport::request_full_update() {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    if (!fi_.valid()) return;
    pending_ = Update{0, 0, fi_.width, fi_.height};
}

// ---------------------------------------------------------------------------
// Wire plumbing
// ---------------------------------------------------------------------------

bool RfbTransport::send_all(const void* data, size_t len) {
    if (sock_ < 0) return false;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(sock_, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;  // EPIPE/ESHUTDOWN: the proxy is gone
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

Rd RfbTransport::read_all(void* data, size_t len, int timeout_ms) {
    if (sock_ < 0) return Rd::Error;
    uint8_t* p = static_cast<uint8_t*>(data);
    size_t got = 0;
    while (got < len) {
        if (stop_requested_.load(std::memory_order_acquire)) return Rd::Error;

        struct pollfd pfd { sock_, POLLIN, 0 };
        int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return Rd::Error;
        }
        if (pr == 0) return Rd::Timeout;

        ssize_t n = ::read(sock_, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return Rd::Error;
        }
        if (n == 0) return Rd::Eof;  // proxy closed
        got += static_cast<size_t>(n);
    }
    return Rd::Ok;
}

// ---------------------------------------------------------------------------
// Outbound RFB messages
// ---------------------------------------------------------------------------

void RfbTransport::send_key(uint32_t keysym, bool down) {
    // A zero keysym means "no X11 keysym for this scancode"; dropping it here keeps
    // unknown keys off the wire instead of forwarding a bogus 0 to the guest.
    if (keysym == 0) return;

    // MessageType::RawKeyEvent, fixed length 8:
    //   UINT8 message-type = 4, CARD8 down, CARD8 padding, CARD16 padding, CARD32 key
    uint8_t msg[8];
    memset(msg, 0, sizeof(msg));
    msg[0] = 4;
    msg[1] = down ? 1 : 0;
    put_u32(msg + 4, keysym);

    std::lock_guard<std::mutex> lk(send_mutex_);
    if (!send_all(msg, sizeof(msg)) && verbose_) {
        fprintf(stderr, "[qmconsole] lost proxy connection while sending key\n");
    }
}

void RfbTransport::send_pointer(uint8_t button_mask, uint16_t x, uint16_t y) {
    uint8_t msg[6];
    msg[0] = 5;  // PointerEvent
    msg[1] = button_mask;
    put_u16(msg + 2, x);
    put_u16(msg + 4, y);

    std::lock_guard<std::mutex> lk(send_mutex_);
    send_all(msg, sizeof(msg));
}

bool RfbTransport::send_set_pixel_format() {
    // RFB SetPixelFormat: type(1) + padding(3) + 16-byte PIXEL_FORMAT = 20 bytes.
    // We normalise the guest console to 32bpp ARGB8888 so the SDL path is a
    // straight memcpy and 8/16bpp guests do not cost extra decoding per frame.
    uint8_t msg[20];
    memset(msg, 0, sizeof(msg));
    msg[0] = 0;  // MessageType::SetPixelFormat
    msg[4] = 32;             // bits-per-pixel
    msg[5] = 24;             // depth
    msg[6] = 0;              // big-endian: false (host order)
    msg[7] = 1;              // true-flag
    put_u16(msg + 8, 255);   // red-max
    put_u16(msg + 10, 255);  // green-max
    put_u16(msg + 12, 255);  // blue-max
    msg[14] = 16;            // red-shift
    msg[15] = 8;             // green-shift
    msg[16] = 0;             // blue-shift
    return send_all(msg, sizeof(msg));
}

bool RfbTransport::send_set_encodings() {
    // Raw + CopyRect only: everything moves over a local AF_UNIX socketpair, so
    // the extra codecs (Tight/ZRLE/Hextile) buy nothing and cost a lot of code.
    const int32_t encs[] = {ENC_RAW,
                            static_cast<int32_t>(ENC_COPY_RECT),
                            static_cast<int32_t>(ENC_DESKTOP_SIZE),
                            static_cast<int32_t>(ENC_POINTER_TYPE)};
    uint8_t head[4];  // type(1) padding(1) number-of-encodings(2)
    head[0] = 2;  // MessageType::SetEncodings (6 is ClientCutText)
    head[1] = 0;
    put_u16(head + 2, static_cast<uint16_t>(sizeof(encs) / sizeof(encs[0])));

    std::lock_guard<std::mutex> lk(send_mutex_);
    if (!send_all(head, sizeof(head))) return false;
    uint8_t body[4];
    for (int32_t e : encs) {
        put_u32(body, static_cast<uint32_t>(e));
        if (!send_all(body, sizeof(body))) return false;
    }
    return true;
}

bool RfbTransport::send_fb_request(int x, int y, int w, int h, uint8_t incremental) {
    // type(1) incremental(1) x(2) y(2) width(2) height(2) = 10 bytes.
    uint8_t msg[10];
    msg[0] = 3;  // MessageType::FramebufferUpdateRequest
    msg[1] = incremental;
    put_u16(msg + 2, static_cast<uint16_t>(x));
    put_u16(msg + 4, static_cast<uint16_t>(y));
    put_u16(msg + 6, static_cast<uint16_t>(w));
    put_u16(msg + 8, static_cast<uint16_t>(h));
    std::lock_guard<std::mutex> lk(send_mutex_);
    return send_all(msg, sizeof(msg));
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------

void RfbTransport::pump_stderr() {
    if (err_fd_ < 0) return;
    char buf[1024];
    for (;;) {
        struct pollfd pfd{err_fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 0);
        if (pr <= 0) return;
        ssize_t n = ::read(err_fd_, buf, sizeof(buf));
        if (n <= 0) return;
        fwrite(buf, 1, static_cast<size_t>(n), stderr);
        fflush(stderr);
    }
}

// ---------------------------------------------------------------------------
// RFB handshake
// ---------------------------------------------------------------------------

bool RfbTransport::handshake(const TransportOptions& opt, std::string* err) {
    const int t = opt.handshake_timeout_ms;

    // 1. Protocol version: "RFB ddd.ddd\n"
    char ver[13] = {0};  // 12 banner bytes + NUL for the verbose print below
    if (read_all(ver, 12, t) != Rd::Ok) {
        pump_stderr();
        *err = "`qm vncproxy` produced no RFB banner (is the VM running? "
               "does the local PVE API answer?)";
        return false;
    }
    if (memcmp(ver, "RFB ", 4) != 0) {
        pump_stderr();
        *err = std::string("unexpected proxy banner: ") + ver;
        return false;
    }
    if (!send_all(ver, 12)) {
        *err = "failed to echo RFB version banner";
        return false;
    }
    if (verbose_) fprintf(stderr, "[qmconsole] RFB %.7s\n", ver + 4);

    // 2. Security handshakes. With LC_PVE_TICKET set, `qm vncproxy` has put a
    //    one-shot password on the VM's VNC server, so it offers VNC
    //    authentication (type 2); "None" (type 1) is taken if ever offered.
    // RFB 3.7/3.8: number-of-security-types is a single U8 (not a U32).
    uint8_t cnt = 0;
    if (read_all(&cnt, 1, t) != Rd::Ok) {
        pump_stderr();
        *err = "proxy closed during security negotiation";
        return false;
    }
    uint32_t n_types = cnt;
    if (n_types == 0) {
        uint8_t len[4];
        std::string reason;
        if (read_all(len, sizeof(len), t) == Rd::Ok) {
            uint32_t rl = get_u32(len);
            if (rl > 0 && rl < 4096) {
                reason.resize(rl, '\0');
                read_all(&reason[0], rl, t);
            }
        }
        *err = "VNC security negotiation failed" + (reason.empty() ? std::string() : ": " + reason);
        return false;
    }
    std::vector<uint8_t> types(n_types, 0);
    if (read_all(types.data(), n_types, t) != Rd::Ok) {
        *err = "proxy closed while reading security types";
        return false;
    }

    uint8_t chosen = 0;
    for (uint8_t ty : types) {
        if (ty == 1) { chosen = 1; break; }  // None
    }
    if (!chosen) {
        for (uint8_t ty : types) {
            if (ty == 2) { chosen = 2; break; }  // VNC authentication
        }
    }
    if (!chosen) {
        *err = "no supported VNC security type offered (only None/VNC-auth)";
        return false;
    }
    if (!send_all(&chosen, 1)) {
        *err = "failed to select security type";
        return false;
    }
    if (verbose_) fprintf(stderr, "[qmconsole] security type %u\n", chosen);

    if (chosen == 2) {
        uint8_t challenge[16] = {0};
        if (read_all(challenge, sizeof(challenge), t) != Rd::Ok) {
            *err = "proxy closed while reading VNC challenge";
            return false;
        }
        if (ticket_.empty()) {
            *err = "server wants a VNC password but no session ticket was generated";
            return false;
        }
        uint8_t response[16] = {0};
        vnc_auth_response(ticket_, challenge, response);
        if (!send_all(response, sizeof(response))) {
            *err = "failed to answer VNC challenge";
            return false;
        }
    }

    uint8_t sec_result[4];
    if (read_all(sec_result, sizeof(sec_result), t) != Rd::Ok) {
        pump_stderr();
        *err = "proxy closed while awaiting security result";
        return false;
    }
    if (get_u32(sec_result) != 0) {
        // RFB 3.8: a failed SecurityResult is followed by a reason string.
        std::string reason;
        uint8_t len[4];
        if (read_all(len, sizeof(len), 1000) == Rd::Ok) {
            const uint32_t rl = get_u32(len);
            if (rl > 0 && rl < 4096) {
                reason.resize(rl, '\0');
                if (read_all(&reason[0], rl, 1000) != Rd::Ok) reason.clear();
            }
        }
        pump_stderr();
        *err = std::string(chosen == 2 ? "VNC authentication failed" : "VNC security handshake refused") +
               (reason.empty() ? std::string() : ": " + reason);
        return false;
    }

    // 3. ClientInit. shared=false: we are the only viewer of this console.
    const uint8_t client_init = 0;
    if (!send_all(&client_init, sizeof(client_init))) {
        *err = "failed to send ClientInit";
        return false;
    }

    // 4. ServerInit, in wire order: width u16, height u16, a 16-byte
    //    PIXEL_FORMAT (bpp, depth, big-endian, true-colour, red/green/blue max
    //    u16 each, red/green/blue shift u8 each, 3 pad bytes), then
    //    name-length u32 and the name.
    //
    //   @0  width        u16      @8  red-max    u16
    //   @2  height       u16      @10 green-max  u16
    //   @4  bpp          u8       @12 blue-max   u16
    //   @5  depth        u8       @14 red-shift  u8
    //   @6  big-endian   u8       @15 green-shift u8
    //   @7  true-colour  u8       @16 blue-shift u8   (@17..19 padding)
    uint8_t sinit[20];
    if (read_all(sinit, sizeof(sinit), t) != Rd::Ok) {
        pump_stderr();
        *err = "proxy closed during ServerInit framebuffer description";
        return false;
    }
    // name-length u32 + name follow the 20-byte description. Consume them now
    // so nothing of ServerInit is left in the stream when we start talking.
    uint8_t nl[4] = {0};
    if (read_all(nl, sizeof(nl), t) != Rd::Ok) {
        pump_stderr();
        *err = "proxy closed before ServerInit name";
        return false;
    }
    const uint32_t name_len = get_u32(nl);
    if (name_len > 4096) {
        *err = "implausible ServerInit name length";
        return false;
    }
    std::string server_name;
    if (name_len > 0) {
        server_name.assign(name_len, '\0');
        if (read_all(&server_name[0], name_len, t) != Rd::Ok) {
            *err = "proxy closed during ServerInit name";
            return false;
        }
        if (verbose_) fprintf(stderr, "[qmconsole] guest VNC name: %s\n", server_name.c_str());
    }
    const int sw = get_u16(sinit);
    const int sh = get_u16(sinit + 2);
    const uint8_t sbpp = sinit[4];
    const uint8_t sdepth = sinit[5];
    const bool sbigend = sinit[6] != 0;
    const bool strue = sinit[7] != 0;
    const uint32_t sred_max = get_u16(sinit + 8);
    const uint32_t sgreen_max = get_u16(sinit + 10);
    const uint32_t sblue_max = get_u16(sinit + 12);
    const uint8_t sred_shift = sinit[14];
    const uint8_t sgreen_shift = sinit[15];
    const uint8_t sblue_shift = sinit[16];
    if (verbose_) {
        fprintf(stderr,
                "[qmconsole] guest framebuffer %dx%d bpp=%u depth=%u endian=%s true=%s "
                "rgbmax=(%u,%u,%u) rgbshift=(%u,%u,%u)\n",
                sw, sh, sbpp, sdepth, sbigend ? "msb" : "lsb", strue ? "yes" : "no",
                sred_max, sgreen_max, sblue_max,
                sred_shift, sgreen_shift, sblue_shift);
    }
    if (sw <= 0 || sh <= 0 || sw > 16384 || sh > 16384) {
        *err = "guest reports an implausible framebuffer geometry";
        return false;
    }
    // The guest's own format is advisory only: step 5 below replaces it with the
    // ARGB8888 layout we advertise, so bpp/endianness/shifts are logged, not acted on.

    // 5. Negotiate our own pixel format and the encodings we can decode.
    if (!send_set_pixel_format()) {
        *err = "SetPixelFormat failed";
        return false;
    }
    if (!send_set_encodings()) {
        *err = "SetEncodings failed";
        return false;
    }

    // 6. Adopt the *negotiated* geometry and format, then request the first
    // full frame. From here on every pixel arrives as 32bpp ARGB8888 with the
    // shifts/maxima we just advertised, whatever the guest itself used.
    {
        std::lock_guard<std::mutex> lk(fb_mutex_);
        fi_.name = server_name;
        fi_.width = sw;
        fi_.height = sh;
        fi_.bpp = 32;
        fi_.depth = 24;
        fi_.big_endian = false;
        fi_.true_colour = true;
        fi_.red_max = 255;
        fi_.green_max = 255;
        fi_.blue_max = 255;
        fi_.red_shift = 16;
        fi_.green_shift = 8;
        fi_.blue_shift = 0;
        palette_.clear();
        ensure_framebuffer_locked();
        pending_ = Update{0, 0, fi_.width, fi_.height};
    }
    if (!send_fb_request(0, 0, sw, sh, 0)) {
        *err = "initial FramebufferUpdateRequest failed";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// I/O thread: handshake, then pump RFB messages until the proxy goes away.
// ---------------------------------------------------------------------------

void RfbTransport::io_thread(long vmid, const TransportOptions& opt,
                             FramebufferCallback on_fb) {
    (void)vmid;  // kept for diagnostics; the proxy carries its own VM identity
    const int t = opt.handshake_timeout_ms > 0 ? opt.handshake_timeout_ms : 15000;

    std::string err;
    if (!handshake(opt, &err)) {
        pump_stderr();
        if (!err.empty()) fprintf(stderr, "[qmconsole] %s\n", err.c_str());
        reap_child();
        running_.store(false, std::memory_order_release);
        if (on_close_) on_close_(exit_status_);
        return;
    }

    {
        FramebufferInfo info;
        {
            std::lock_guard<std::mutex> lk(fb_mutex_);
            info = fi_;
        }
        if (on_fb && info.valid()) on_fb(info);
    }

    // Reads one FramebufferUpdate message (header + every rect). Returns false
    // only when the socket dies; a mid-message failure is caught on the next
    // read_all() at the top of the loop, which ends the session anyway.
    auto read_fb_update = [&](int timeout) -> bool {
        uint8_t hdr[3] = {0};
        if (read_all(hdr, sizeof(hdr), timeout) != Rd::Ok) return false;
        const uint16_t nrect = get_u16(hdr + 1);
        for (uint16_t i = 0; i < nrect; ++i) {
            uint8_t rh[12];
            if (read_all(rh, sizeof(rh), timeout) != Rd::Ok) return false;
            const uint16_t rx = get_u16(rh);
            const uint16_t ry = get_u16(rh + 2);
            const uint16_t rw = get_u16(rh + 4);
            const uint16_t rg = get_u16(rh + 6);
            const int32_t enc = get_i32(rh + 8);
            if (enc == static_cast<int32_t>(ENC_POINTER_TYPE)) {
                // No payload; the rectangle's x field says which kind of
                // pointer the guest has (1 = absolute, 0 = relative).
                pointer_mode_.store(rx != 0 ? 1 : 0, std::memory_order_relaxed);
                continue;
            }
            if (rw == 0 || rg == 0) continue;
            stat_rects_.fetch_add(1, std::memory_order_relaxed);
            handle_fb_update(rx, ry, rw, rg, enc);
        }
        stat_updates_.fetch_add(1, std::memory_order_relaxed);
        // A server sends exactly one FramebufferUpdate per request, so ask for
        // the next one now (incremental: only what changed). Without this the
        // console paints the first frame and then never updates again.
        int fw = 0, fh = 0;
        {
            std::lock_guard<std::mutex> lk(fb_mutex_);
            fw = fi_.width;
            fh = fi_.height;
        }
        return send_fb_request(0, 0, fw, fh, 1);
    };

    bool stream_ok = true;
    while (stream_ok && !stop_requested_.load(std::memory_order_acquire)) {
        uint8_t type = 0;
        const Rd r = read_all(&type, 1, t);
        if (r == Rd::Timeout) {
            // Idle console (or a paused/stopped guest). Keep watching the child
            // so a dead proxy is noticed promptly even with no traffic.
            reap_child();
            continue;
        }
        if (r != Rd::Ok) break;  // EOF or socket error

        switch (type) {
            case 0:  // FramebufferUpdate
                stream_ok = read_fb_update(t);
                break;

            case 1: {  // SetColourMapEntries: 6-byte header + 6 bytes per entry
                uint8_t hdr[6];
                if (read_all(hdr, sizeof(hdr), t) != Rd::Ok) {
                    stream_ok = false;
                    break;
                }
                const uint16_t n = get_u16(hdr + 4);
                if (n == 0) break;
                std::vector<uint8_t> body(6 + static_cast<size_t>(n) * 6);
                memcpy(body.data(), hdr, sizeof(hdr));
                if (read_all(body.data() + sizeof(hdr), body.size() - sizeof(hdr), t) != Rd::Ok) {
                    stream_ok = false;
                    break;
                }
                handle_palette(body.data(), body.size());
                break;
            }

            case 2:  // Bell: the message is the type byte alone, no payload
                break;

            default:
                // We never advertise encodings that produce other messages, so
                // anything else means the stream desynchronised. Bailing out is
                // safer than painting garbage on the physical display.
                fprintf(stderr, "[qmconsole] unexpected RFB message type %u; closing\n", type);
                stream_ok = false;
                break;
        }
    }

    pump_stderr();
    reap_child();
    running_.store(false, std::memory_order_release);
    if (on_close_) on_close_(exit_status_);
}

// ---------------------------------------------------------------------------
// RFB decoders
// ---------------------------------------------------------------------------


// Bytes per pixel on the wire for the negotiated format.
static inline int wire_bytes_per_pixel(const FramebufferInfo& fi) {
    const int b = fi.bpp > 0 ? fi.bpp : 32;
    return (b + 7) / 8;
}

// VGA 6x6x6 palette, used only until the server sends real colour-map entries.
static uint32_t vga_palette_entry(int i) {
    static const int levels[6] = {0, 95, 135, 175, 215, 255};
    const int r = levels[(i / 36) % 6];
    const int g = levels[(i / 6) % 6];
    const int b = levels[i % 6];
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
}

uint32_t RfbTransport::expand_pixel(const uint8_t* px) const {
    // Read the raw pixel in the order the server emits it (server native byte
    // order), then reinterpret it through the negotiated bit layout.
    uint32_t raw = 0;
    switch (wire_bytes_per_pixel(fi_)) {
        case 1:
            raw = px[0];
            break;
        case 2:
            raw = fi_.big_endian ? get_u16(px)
                                 : (static_cast<uint32_t>(px[0]) |
                                    (static_cast<uint32_t>(px[1]) << 8));
            break;
        default:
            raw = fi_.big_endian
                      ? get_u32(px)
                      : (static_cast<uint32_t>(px[0]) |
                         (static_cast<uint32_t>(px[1]) << 8) |
                         (static_cast<uint32_t>(px[2]) << 16) |
                         (static_cast<uint32_t>(px[3]) << 24));
            break;
    }

    if (!fi_.true_colour) {
        // Indexed/palette mode: the wire value is a palette index.
        const uint32_t idx = raw & ((fi_.bpp >= 8) ? 0xFFu : 0x3Fu);
        if (!palette_.empty() && idx < palette_.size()) return palette_[idx];
        return vga_palette_entry(static_cast<int>(idx % 216));
    }

    uint32_t rmax = fi_.red_max ? fi_.red_max : 255;
    uint32_t gmax = fi_.green_max ? fi_.green_max : 255;
    uint32_t bmax = fi_.blue_max ? fi_.blue_max : 255;

    const uint32_t r = (raw >> fi_.red_shift) & rmax;
    const uint32_t g = (raw >> fi_.green_shift) & gmax;
    const uint32_t b = (raw >> fi_.blue_shift) & bmax;

    // scale_component() returns the 8-bit component in the top byte (bits
    // 24..31); move each one down into its ARGB8888 slot: R 16..23, G 8..15,
    // B 0..7.
    return 0xFF000000u | (scale_component(r, rmax) >> 8) |
           (scale_component(g, gmax) >> 16) | (scale_component(b, bmax) >> 24);
}

void RfbTransport::ensure_framebuffer_locked() {
    if (!fi_.valid()) {
        fb_.clear();
        return;
    }
    const size_t need = static_cast<size_t>(fi_.width) * static_cast<size_t>(fi_.height);
    if (fb_.size() != need) fb_.assign(need, 0xFF000000u);

    if (!fi_.true_colour && palette_.empty()) palette_.assign(216, 0xFF000000u);
    for (size_t i = 0; i < palette_.size(); ++i) {
        if (palette_[i] == 0) palette_[i] = vga_palette_entry(static_cast<int>(i));
    }
}

void RfbTransport::store_raw(const uint8_t* px, size_t px_bytes, int w, int h, int x, int y) {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    if (!fi_.valid() || w <= 0 || h <= 0) return;
    ensure_framebuffer_locked();

    const int nb = wire_bytes_per_pixel(fi_);
    const size_t want = static_cast<size_t>(w) * static_cast<size_t>(h) *
                        static_cast<size_t>(nb);
    if (px_bytes < want) return;  // truncated rect: drop rather than paint junk

    // Clip to the framebuffer.
    int cx = x, cy = y, cw = w, ch = h;
    if (cx < 0) { cw += cx; cx = 0; }
    if (cy < 0) { ch += cy; cy = 0; }
    if (cx + cw > fi_.width) cw = fi_.width - cx;
    if (cy + ch > fi_.height) ch = fi_.height - cy;
    if (cw <= 0 || ch <= 0) return;

    // `px` holds the rect as sent: w pixels per row, starting at its own (x, y).
    // After clipping, the first visible pixel is (cx - x, cy - y) within it.
    const size_t nbu = static_cast<size_t>(nb);
    const size_t wu = static_cast<size_t>(w);
    const size_t skip_x = static_cast<size_t>(cx - x);
    const size_t skip_y = static_cast<size_t>(cy - y);

    // The format we ask the server for (see send_set_pixel_format) is 32-bit
    // little-endian xRGB, which is exactly our ARGB8888 mirror but for the
    // unused top byte: a row copy and a forced alpha, which the compiler turns
    // into a few vector instructions. The general per-pixel conversion below
    // is about 20x slower and only there for any other format.
    const bool xrgb8888 =
        __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && nb == 4 && !fi_.big_endian &&
        fi_.true_colour && fi_.red_max == 255 && fi_.green_max == 255 &&
        fi_.blue_max == 255 && fi_.red_shift == 16 && fi_.green_shift == 8 &&
        fi_.blue_shift == 0;

    for (int row = 0; row < ch; ++row) {
        const size_t row_off = ((skip_y + static_cast<size_t>(row)) * wu + skip_x) * nbu;
        const uint8_t* src = px + row_off;
        uint32_t* dst = fb_.data() + (static_cast<size_t>(cy + row) *
                                      static_cast<size_t>(fi_.width) +
                                      static_cast<size_t>(cx));
        if (xrgb8888) {
            std::memcpy(dst, src, static_cast<size_t>(cw) * sizeof(uint32_t));
            for (int col = 0; col < cw; ++col) dst[col] |= 0xFF000000u;
        } else {
            for (int col = 0; col < cw; ++col) {
                dst[col] = expand_pixel(src + static_cast<size_t>(col) * nbu);
            }
        }
    }
    mark_dirty_locked(cx, cy, cw, ch);
}

void RfbTransport::apply_copy_rect(uint16_t sx, uint16_t sy, int x, int y, int w, int h) {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    if (!fi_.valid() || w <= 0 || h <= 0) return;
    ensure_framebuffer_locked();

    const int fw = fi_.width, fh = fi_.height;
    if (static_cast<int>(sx) + w > fw || static_cast<int>(sy) + h > fh) return;

    int cx = x, cy = y, cw = w, ch = h;
    if (cx < 0) { cw += cx; cx = 0; }
    if (cy < 0) { ch += cy; cy = 0; }
    if (cx + cw > fw) cw = fw - cx;
    if (cy + ch > fh) ch = fh - cy;
    if (cw <= 0 || ch <= 0) return;

    // Every offset below is computed in size_t. Mixing signed row counters with
    // size_t indices is exactly where sign-conversion bugs hide in blitters.
    const size_t fws = static_cast<size_t>(fw);
    const size_t sxu = static_cast<size_t>(sx), syu = static_cast<size_t>(sy);
    const size_t cxu = static_cast<size_t>(cx), cyu = static_cast<size_t>(cy);
    const size_t cwu = static_cast<size_t>(cw), chv = static_cast<size_t>(ch);

    // Source and destination may overlap (scrolling is a CopyRect a few rows
    // down). Walk the rows in the direction that never overwrites a row that
    // is still to be read, and use memmove so a same-row overlap is safe too.
    const bool downwards = cyu > syu;  // destination below source: go bottom-up
    for (size_t i = 0; i < chv; ++i) {
        const size_t row = downwards ? chv - 1 - i : i;
        const uint32_t* src = fb_.data() + (syu + row) * fws + sxu;
        uint32_t* dst = fb_.data() + (cyu + row) * fws + cxu;
        std::memmove(dst, src, cwu * sizeof(uint32_t));
    }
    mark_dirty_locked(cx, cy, cw, ch);
}

void RfbTransport::mark_dirty_locked(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (pending_.empty()) {
        pending_ = Update{x, y, w, h};
        return;
    }
    const int x2 = std::max(pending_.x + pending_.w, x + w);
    const int y2 = std::max(pending_.y + pending_.h, y + h);
    const int x1 = std::min(pending_.x, x);
    const int y1 = std::min(pending_.y, y);
    pending_ = Update{x1, y1, x2 - x1, y2 - y1};
}

void RfbTransport::mark_dirty(int x, int y, int w, int h) {
    std::lock_guard<std::mutex> lk(fb_mutex_);
    mark_dirty_locked(x, y, w, h);
}

void RfbTransport::handle_palette(const uint8_t* body, size_t body_len) {
    if (body_len < 6) return;
    const uint16_t first = get_u16(body);
    const uint16_t count = get_u16(body + 4);
    if (count == 0) return;

    const size_t avail = (body_len - 6) / 6;
    const uint16_t n = static_cast<uint16_t>(std::min<uint16_t>(count,
                                                                static_cast<uint16_t>(avail)));
    {
        std::lock_guard<std::mutex> lk(fb_mutex_);
        fi_.true_colour = false;
        if (palette_.size() < 256) palette_.assign(256, 0);
        for (uint16_t i = 0; i < n; ++i) {
            const uint8_t* e = body + 6 + static_cast<size_t>(i) * 6;
            const uint8_t r = static_cast<uint8_t>(get_u16(e) >> 8);
            const uint8_t g = static_cast<uint8_t>(get_u16(e + 2) >> 8);
            const uint8_t b = static_cast<uint8_t>(get_u16(e + 4) >> 8);
            const size_t idx = static_cast<size_t>(first) + i;
            if (idx < palette_.size()) {
                palette_[idx] = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                                (static_cast<uint32_t>(g) << 8) |
                                static_cast<uint32_t>(b);
            }
        }
    }
    // Pixels already decoded were interpreted with the previous palette, so
    // force the server to repaint everything.
    request_full_update();
    send_fb_request(0, 0, fi_.width, fi_.height, 0);
}

void RfbTransport::handle_desktop_size(int nw, int nh) {
    // DesktopSize (-223) has no payload: the new geometry is the rectangle's
    // own width/height, which the caller passes in.
    if (nw <= 0 || nh <= 0 || nw > 8192 || nh > 8192) return;

    {
        std::lock_guard<std::mutex> lk(fb_mutex_);
        if (fi_.width == nw && fi_.height == nh) return;
        fi_.width = nw;
        fi_.height = nh;
        ensure_framebuffer_locked();
        pending_ = Update{0, 0, nw, nh};
    }
    if (verbose_) fprintf(stderr, "[qmconsole] guest resolution changed to %dx%d\n", nw, nh);
    if (on_resize_) on_resize_(nw, nh);
    send_fb_request(0, 0, nw, nh, 0);
}

void RfbTransport::handle_fb_update(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                    int32_t encoding) {
    const int nb = wire_bytes_per_pixel(fi_);

    switch (encoding) {
        case ENC_RAW: {
            const size_t need = static_cast<size_t>(w) * h * static_cast<size_t>(nb);
            if (raw_buf_.size() < need) raw_buf_.resize(need);  // only ever grows
            if (read_all(raw_buf_.data(), need, 30000) != Rd::Ok) return;
            store_raw(raw_buf_.data(), need, w, h, x, y);
            stat_raw_.fetch_add(1, std::memory_order_relaxed);
            stat_raw_pixels_.fetch_add(static_cast<uint64_t>(w) * h, std::memory_order_relaxed);
            break;
        }
        case static_cast<int32_t>(ENC_COPY_RECT): {
            uint8_t b[4];
            if (read_all(b, sizeof(b), 30000) != Rd::Ok) return;
            apply_copy_rect(get_u16(b), get_u16(b + 2), x, y, w, h);
            stat_copy_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case static_cast<int32_t>(ENC_DESKTOP_SIZE):
            handle_desktop_size(w, h);
            stat_resizes_.fetch_add(1, std::memory_order_relaxed);
            break;
        case static_cast<int32_t>(ENC_XCURSOR): {
            uint8_t b[4];  // hardware cursor position; irrelevant on a console
            read_all(b, sizeof(b), 1000);
            break;
        }
        case static_cast<int32_t>(ENC_BELL):
        case -240:  // LastRect
            break;
        default:
            fprintf(stderr,
                    "[qmconsole] unsupported rectangle encoding %d; the stream cannot be "
                    "resynchronised, closing session\n",
                    encoding);
            stop_requested_.store(true, std::memory_order_release);
            break;
    }
}

}  // namespace qmconsole
