// src/rfb_transport.hpp
//
// Transport layer for qmconsole: spawns `qm vncproxy <vmid>` over a socketpair
// and speaks RFB (Raw + CopyRect) on the other end.
//
// The VM configuration is never touched. We only use Proxmox's intended local
// proxy command, which authenticates via the local PVE API and streams raw
// VNC/RFB traffic on stdin/stdout.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qmconsole {

// Guest framebuffer geometry / pixel format as advertised by the VNC server.
struct FramebufferInfo {
    int width = 0;
    int height = 0;
    int bpp = 32;
    int depth = 24;
    bool big_endian = false;  // true => multi-byte pixels are MSB-first
    bool true_colour = true;  // false => palette (SetColourMapEntries) mode
    uint8_t red_max = 255, green_max = 255, blue_max = 255;
    uint8_t red_shift = 16, green_shift = 8, blue_shift = 0;
    std::string name;         // the guest's desktop name from ServerInit, e.g. "QEMU (vmname)"
    bool valid() const { return width > 0 && height > 0; }
};

// A dirty region of the framebuffer. Only the bounding box crosses the thread
// boundary: the display thread pulls the pixels with copy_region() while the
// mirror is coherent under fb_mutex_, so frames can never tear.
struct Update {
    int x = 0, y = 0, w = 0, h = 0;
    bool empty() const { return w <= 0 || h <= 0; }
};

// Result of a blocking read on the proxy socket.
enum class Rd {
    Ok,       // requested bytes read
    Timeout,  // poll() expired, connection still open
    Eof,      // proxy closed its side (VM stopped / proxy exited)
    Error     // socket error
};

struct TransportOptions {
    std::string qm_path = "qm";       // override binary location
    int handshake_timeout_ms = 15000; // proxy start + RFB handshake budget
    bool verbose = false;
};

// Owns the qm vncproxy child, the socketpair, the RFB session state and a
// mirrored copy of the guest framebuffer (needed for CopyRect and for tear
// free reads by the display thread).
//
// Threading: one I/O thread does the handshake, the read loop and all
// framebuffer mutation. fb_mutex_ guards fb_/palette_/dirty so the SDL thread
// can pull updates without races or torn frames.
class RfbTransport {
public:
    using FramebufferCallback = std::function<void(const FramebufferInfo&)>;
    using CloseCallback = std::function<void(int raw_status)>;
    using ResizeCallback = std::function<void(int w, int h)>;

    RfbTransport() = default;
    ~RfbTransport();
    RfbTransport(const RfbTransport&) = delete;
    RfbTransport& operator=(const RfbTransport&) = delete;

    // Fork/exec `qm vncproxy <vmid>` and complete the RFB handshake.
    // on_fb fires once the geometry is known; on_resize fires whenever the
    // guest changes resolution (DesktopSize pseudo-encoding); on_close fires
    // from the I/O thread when the proxy goes away.
    bool start(long vmid, const TransportOptions& opt, FramebufferCallback on_fb,
               ResizeCallback on_resize, CloseCallback on_close, std::string* err);

    // Ask the child to terminate, wait (bounded), close fds.
    void stop();

    bool running() const { return running_.load(std::memory_order_acquire); }
    int child_pid() const { return child_pid_; }

    // Latest dirty region, if any. Clears pending.
    bool take_update(Update& out);

    // What has arrived from the guest so far, for diagnostics.
    struct SessionStats {
        uint64_t updates = 0;     // FramebufferUpdate messages
        uint64_t rects = 0;       // rectangles inside them
        uint64_t raw_rects = 0;
        uint64_t copy_rects = 0;
        uint64_t raw_pixels = 0;  // pixels delivered by Raw rectangles
        uint64_t resizes = 0;     // DesktopSize changes
    };
    SessionStats stats() const;

    // What the guest's pointing device is, as QEMU reports it (pseudo-encoding
    // "pointer type change"): 1 = absolute (a USB tablet), 0 = relative (a
    // plain mouse), -1 = not reported (an older server, or not yet).
    // The geometry and name the guest reported (cheap: no pixels are copied).
    FramebufferInfo info() const {
        std::lock_guard<std::mutex> lk(fb_mutex_);
        return fi_;
    }

    int pointer_mode() const { return pointer_mode_.load(std::memory_order_relaxed); }

    // Full framebuffer snapshot (used for the very first upload).
    bool snapshot(FramebufferInfo& info, std::vector<uint32_t>& pixels);

    // Copy one rectangle out of the mirror into `out` (w*h, row major).
    // Returns false when the geometry is not known yet.
    bool copy_region(int x, int y, int w, int h, std::vector<uint32_t>& out);

    // Ask for a non-incremental (full) repaint. Safe from any thread.
    void request_full_update();

    void send_key(uint32_t keysym, bool down);
    void send_pointer(uint8_t button_mask, uint16_t x, uint16_t y);

    // Non-blocking waitpid(); true once the child has been reaped.
    bool reap_child();
    int exit_status() const { return exit_status_; }

private:
    bool spawn_child(long vmid, const TransportOptions& opt, int sv[2], std::string* err);
    bool handshake(const TransportOptions& opt, std::string* err);
    void io_thread(long vmid, const TransportOptions& opt, FramebufferCallback on_fb);
    void pump_stderr();

    bool send_all(const void* data, size_t len);
    Rd read_all(void* data, size_t len, int timeout_ms);
    bool send_set_pixel_format();
    bool send_set_encodings();
    bool send_fb_request(int x, int y, int w, int h, uint8_t incremental);

    void handle_fb_update(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                          int32_t encoding);
    void handle_palette(const uint8_t* body, size_t body_len);
    void handle_desktop_size(int nw, int nh);
    void set_framebuffer_info(const uint8_t* body, std::string* err);
    void ensure_framebuffer_locked();
    void store_raw(const uint8_t* px, size_t px_bytes, int w, int h, int x, int y);
    void apply_copy_rect(uint16_t sx, uint16_t sy, int x, int y, int w, int h);
    void mark_dirty(int x, int y, int w, int h);
    void mark_dirty_locked(int x, int y, int w, int h);
    uint32_t expand_pixel(const uint8_t* px) const;

    int sock_ = -1;
    int err_fd_ = -1;  // read end of child's stderr pipe, for diagnostics
    // One-shot VNC password for this session: handed to `qm vncproxy` as
    // LC_PVE_TICKET (which sets it on the VM's VNC server) and used to answer
    // the VNC-auth challenge. Never logged, never stored.
    std::string ticket_;

    // Staging area for one Raw rectangle, kept between rectangles: a 4K frame
    // is 33 MB, and a fresh zero-filled allocation per update costs as much as
    // decoding it. Touched by the I/O thread only.
    std::vector<uint8_t> raw_buf_;

    std::atomic<int> pointer_mode_{-1};
    std::atomic<uint64_t> stat_updates_{0}, stat_rects_{0}, stat_raw_{0}, stat_copy_{0},
        stat_raw_pixels_{0}, stat_resizes_{0};
    int child_pid_ = -1;
    int exit_status_ = 0;
    bool child_exited_ = false;

    std::thread io_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};

    std::mutex send_mutex_;      // serialises write() on sock_
    mutable std::mutex fb_mutex_;  // guards fb_/palette_/pending_
    std::vector<uint32_t> fb_;   // mirrored framebuffer, ARGB8888
    FramebufferInfo fi_;
    std::vector<uint32_t> palette_;  // valid when !fi_.true_colour
    Update pending_;

    std::string qm_path_ = "qm";
    bool verbose_ = false;

    ResizeCallback on_resize_;
    CloseCallback on_close_;
};

}  // namespace qmconsole
