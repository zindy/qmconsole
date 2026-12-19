// src/display_drm.hpp
//
// Presentation layer for qmconsole with no libraries beyond libc: the guest
// framebuffer is scaled in software into a KMS/DRM "dumb buffer" that is put
// on the screen with plain ioctls. That keeps the binary fully static and
// independent of SDL, libdrm, GBM and Mesa.
//
// A "null" backend renders into ordinary memory instead (optionally dumped as
// a PPM on quit) so the scaling and blitting can be tested without a GPU.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rfb_transport.hpp"

namespace qmconsole {

struct DisplayOptions {
    enum class Backend { Drm, Null };
    Backend backend = Backend::Drm;

    std::string device;          // DRM node; empty = first card with a connected output
    int null_width = 1024;       // Null backend: screen size
    int null_height = 768;
    std::string dump_path;       // Null backend: write the final screen here as PPM

    // 0 = fit (letterbox), 1 = fill, 2 = 1:1: a larger guest is shown through a
    // viewport that pans when the pointer is pushed past the screen edge, a
    // smaller one is centred with a black border.
    int scale_mode = 0;
    bool cursor_visible = false; // reserved; the guest draws its own cursor
    bool verbose = false;        // trace display set-up decisions on stderr
};

// What the display hardware offers, for `--query`.
struct OutputMode {
    int width = 0, height = 0, refresh = 0;
    bool preferred = false;
};
struct OutputInfo {
    std::string connector;          // e.g. "HDMI-A-1", "VGA-1"
    bool connected = false;
    std::vector<OutputMode> modes;  // as the kernel lists them (preferred first, usually)
    bool has_current = false;       // the output is being driven right now
    OutputMode current;
    bool selected = false;          // the output qmconsole would use
    OutputMode used;                // ...and the mode it would set (the preferred one)
};
struct CardInfo {
    std::string path;               // e.g. "/dev/dri/card0"
    std::vector<OutputInfo> outputs;
};

class DrmDisplay {
public:
    DrmDisplay();
    ~DrmDisplay();
    DrmDisplay(const DrmDisplay&) = delete;
    DrmDisplay& operator=(const DrmDisplay&) = delete;

    // Brings up the output. For DRM this takes over the screen (and puts the
    // VT in graphics mode so the kernel console stops drawing and blanking).
    bool init(const DisplayOptions& opt, std::string* err);

    // Lists the outputs of the DRM device(s) and which one init() would pick,
    // without taking anything over: no DRM master, no mode set, no VT change.
    // `device` empty = every /dev/dri/cardN. False (with *err) if none can be read.
    static bool query_outputs(const std::string& device, std::vector<CardInfo>* cards,
                              std::string* err);

    // Gives the screen back: restores the previous mode and VT state.
    void quit();

    // New guest geometry. Clears the screen; the caller then requests a full
    // update from the guest.
    void set_framebuffer(int width, int height);

    // Copies one dirty rectangle (w*h ARGB8888 pixels, row major) into the
    // retained guest image and repaints the affected part of the screen.
    void present_region(const Update& u, const std::vector<uint32_t>& pixels);

    // Repaints everything from the retained guest image.
    void invalidate();

    // Shows the retained guest image at a quarter of its brightness, as a
    // wordless "disconnected" indicator, or normally again. Repaints at once.
    void set_dimmed(bool dimmed);
    bool dimmed() const { return dim_; }

    // Draws colour bars and a grey border straight onto the screen, with no
    // guest involved: if you can see them, the display path works. The next
    // set_framebuffer()/invalidate() paints over them.
    void show_test_pattern();

    // One line describing what was set up (card, connector, mode), for -v.
    const std::string& info() const { return info_; }

    void request_close() { close_requested_ = true; }
    bool close_requested() const { return close_requested_; }

    // Screen position -> guest framebuffer coordinates. False outside the
    // area the guest occupies (the letterbox bars).
    bool window_to_guest(int win_x, int win_y, int& gx, int& gy) const;

    // Keeps a pointer position inside the area the guest occupies.
    void clamp_pointer(int& x, int& y) const;

    // Moves the host pointer by a relative amount. It stays inside the area the
    // guest occupies; in 1:1 mode, whatever part of the move went past the
    // edge pans the viewport over the guest instead (if there is more guest
    // that way). Call commit_view() once after a batch of moves.
    void move_pointer(int& x, int& y, int dx, int dy);

    // Scrolls the 1:1 viewport by (dx, dy) guest pixels, clamped to the
    // guest. Returns true if it moved. The repaint waits for commit_view().
    bool pan(int dx, int dy);

    // Repaints if the viewport moved since the last call. True if it did.
    bool commit_view();

    // Top-left guest pixel currently at the top-left of the guest area.
    int view_x() const { return vx_; }
    int view_y() const { return vy_; }

    int fb_width() const { return fb_w_; }
    int fb_height() const { return fb_h_; }
    int win_width() const { return win_w_; }
    int win_height() const { return win_h_; }
    uint64_t frame_count() const { return frames_; }

private:
    struct DrmImpl;  // kernel UAPI types stay out of this header

    bool init_null(std::string* err);
    bool init_drm(std::string* err);
    bool open_drm_card(const std::string& path, std::string* err);
    void teardown_drm();
    void enter_graphics_tty();
    void leave_graphics_tty();

    // Tells the driver that a screen rectangle was written. Drivers with a
    // shadow buffer (most server VGA, simpledrm, virtio, vmwgfx, ...) only
    // copy to the display when told; without this the screen keeps showing
    // whatever was there at mode-set time. A no-op on the null backend and
    // where the driver does not need it.
    void flush(int x1, int y1, int x2, int y2);

    void recompute_layout();
    void clear_screen();
    void render(int gx, int gy, int gw, int gh);  // guest-space rect -> screen
    void write_dump();

    DisplayOptions opt_;
    std::unique_ptr<DrmImpl> drm_;

    // The screen, as seen by the renderer (a DRM dumb buffer mapping, or the
    // Null backend's memory).
    uint8_t* screen_ = nullptr;
    size_t screen_stride_ = 0;  // bytes per row
    std::vector<uint32_t> null_screen_;

    int win_w_ = 0, win_h_ = 0;          // screen size in pixels
    int fb_w_ = 0, fb_h_ = 0;            // guest size
    int dst_x_ = 0, dst_y_ = 0;          // where the guest sits on the screen
    int dst_w_ = 0, dst_h_ = 0;          // and how large it is drawn
    bool native_ = false;                // 1:1 (viewport onto the guest) rather than scaled
    int vx_ = 0, vy_ = 0;                // 1:1: guest pixel at the top-left of the guest area
    bool view_dirty_ = false;            // viewport moved, repaint pending
    void rebuild_maps();
    std::vector<int> xmap_, ymap_;       // screen offset within the guest area -> guest pixel

    std::vector<uint32_t> guest_;        // retained guest image, fb_w_ * fb_h_
    std::string info_;
    bool dim_ = false;
    bool close_requested_ = false;
    bool initialised_ = false;
    bool dirty_failed_ = false;    // driver has no DIRTYFB: stop asking
    bool dirty_reported_ = false;  // verbose: say once whether DIRTYFB works
    uint64_t frames_ = 0;
};

}  // namespace qmconsole
