// src/display_drm.cpp
#include "display_drm.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

// The kernel UAPI headers are written for C and trip -Wpedantic/-Wconversion
// in C++; they are not ours to fix.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/kd.h>
#pragma GCC diagnostic pop

namespace qmconsole {

namespace {

// libdrm's DRM_MODE_CONNECTED; the kernel UAPI header only has the raw value.
constexpr uint32_t kConnectorConnected = 1;

int drm_ioctl(int fd, unsigned long request, void* arg) {
    int r;
    do {
        r = ::ioctl(fd, request, arg);
    } while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

uint64_t ptr64(const void* p) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}

// Ceiling of a/b for non-negative values.
int64_t ceil_div(int64_t a, int64_t b) { return (a + b - 1) / b; }

struct Resources {
    std::vector<uint32_t> crtcs, connectors, encoders;
};

bool get_resources(int fd, Resources& r) {
    // The kernel reports counts on the first call and fills the arrays on the
    // second. Retry if the topology changed in between (hot-plug).
    for (int attempt = 0; attempt < 4; ++attempt) {
        drm_mode_card_res res;
        std::memset(&res, 0, sizeof(res));
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) return false;

        r.crtcs.assign(res.count_crtcs, 0);
        r.connectors.assign(res.count_connectors, 0);
        r.encoders.assign(res.count_encoders, 0);
        const uint32_t nc = res.count_crtcs, nn = res.count_connectors,
                       ne = res.count_encoders;
        res.crtc_id_ptr = ptr64(r.crtcs.data());
        res.connector_id_ptr = ptr64(r.connectors.data());
        res.encoder_id_ptr = ptr64(r.encoders.data());
        res.fb_id_ptr = 0;
        res.count_fbs = 0;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) return false;
        if (res.count_crtcs <= nc && res.count_connectors <= nn && res.count_encoders <= ne) {
            r.crtcs.resize(res.count_crtcs);
            r.connectors.resize(res.count_connectors);
            r.encoders.resize(res.count_encoders);
            return true;
        }
    }
    return false;
}

struct ConnectorInfo {
    uint32_t id = 0;
    uint32_t encoder_id = 0;
    uint32_t connection = 0;
    uint32_t type = 0;
    uint32_t type_id = 0;
    std::vector<drm_mode_modeinfo> modes;
    std::vector<uint32_t> encoders;
};

bool get_connector(int fd, uint32_t id, ConnectorInfo& ci) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        // First call with zero counts also makes the kernel probe the output.
        drm_mode_get_connector c;
        std::memset(&c, 0, sizeof(c));
        c.connector_id = id;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) != 0) return false;

        ci.modes.assign(c.count_modes, drm_mode_modeinfo{});
        ci.encoders.assign(c.count_encoders, 0);
        const uint32_t nm = c.count_modes, ne = c.count_encoders;
        c.modes_ptr = ptr64(ci.modes.data());
        c.encoders_ptr = ptr64(ci.encoders.data());
        c.count_props = 0;  // not wanted; must be 0 or the null pointers would be written
        c.props_ptr = 0;
        c.prop_values_ptr = 0;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) != 0) return false;

        if (c.count_modes <= nm && c.count_encoders <= ne) {
            ci.modes.resize(c.count_modes);
            ci.encoders.resize(c.count_encoders);
            ci.id = id;
            ci.encoder_id = c.encoder_id;
            ci.connection = c.connection;
            ci.type = c.connector_type;
            ci.type_id = c.connector_type_id;
            return true;
        }
    }
    return false;
}

bool get_encoder(int fd, uint32_t id, drm_mode_get_encoder& e) {
    std::memset(&e, 0, sizeof(e));
    e.encoder_id = id;
    return drm_ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &e) == 0;
}

}  // namespace

struct DrmDisplay::DrmImpl {
    int fd = -1;
    bool master = false;
    uint32_t connector_id = 0;
    uint32_t crtc_id = 0;
    uint32_t fb_id = 0;
    uint32_t handle = 0;
    uint32_t pitch = 0;
    drm_mode_modeinfo mode{};
    drm_mode_crtc saved{};
    bool have_saved = false;
    void* map = nullptr;
    size_t map_size = 0;
    int tty_fd = -1;
};

namespace {

// "HDMI-A-1", "DP-2", "VGA-1": the connector type's name plus its index, the
// same names the kernel and tools like `modetest` use.
std::string connector_name(uint32_t type, uint32_t type_id) {
    static const char* const kNames[] = {
        "Unknown", "VGA",  "DVI-I", "DVI-D",   "DVI-A",  "Composite", "SVIDEO",
        "LVDS",    "Component", "DIN", "DP",   "HDMI-A", "HDMI-B",    "TV",
        "eDP",     "Virtual",   "DSI", "DPI",  "Writeback", "SPI",    "USB"};
    static_assert(DRM_MODE_CONNECTOR_VGA == 1 && DRM_MODE_CONNECTOR_DVII == 2 &&
                      DRM_MODE_CONNECTOR_LVDS == 7 && DRM_MODE_CONNECTOR_DisplayPort == 10 &&
                      DRM_MODE_CONNECTOR_HDMIA == 11 && DRM_MODE_CONNECTOR_eDP == 14 &&
                      DRM_MODE_CONNECTOR_VIRTUAL == 15,
                  "the name table below follows the kernel's connector numbering");
    const size_t n = sizeof(kNames) / sizeof(kNames[0]);
    return std::string(type < n ? kNames[type] : "Unknown") + "-" + std::to_string(type_id);
}

OutputMode to_output_mode(const drm_mode_modeinfo& m) {
    OutputMode o;
    o.width = m.hdisplay;
    o.height = m.vdisplay;
    o.refresh = static_cast<int>(m.vrefresh);
    o.preferred = (m.type & DRM_MODE_TYPE_PREFERRED) != 0;
    return o;
}

}  // namespace

bool DrmDisplay::query_outputs(const std::string& device, std::vector<CardInfo>* cards,
                               std::string* err) {
    cards->clear();
    std::vector<std::string> candidates;
    if (!device.empty()) {
        candidates.push_back(device);
    } else {
        for (int i = 0; i < 8; ++i) candidates.push_back("/dev/dri/card" + std::to_string(i));
    }

    std::string last_error = "no DRM device found under /dev/dri";
    bool selected_one = false;  // the first usable output overall is the one init() uses
    for (const std::string& path : candidates) {
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT) last_error = path + ": open: " + std::strerror(errno);
            continue;
        }
        Resources res;
        if (!get_resources(fd, res)) {  // not a KMS device (e.g. a render-only node)
            ::close(fd);
            continue;
        }

        CardInfo card;
        card.path = path;
        for (uint32_t id : res.connectors) {
            ConnectorInfo ci;
            if (!get_connector(fd, id, ci)) continue;
            OutputInfo out;
            out.connector = connector_name(ci.type, ci.type_id);
            out.connected = (ci.connection == kConnectorConnected);
            for (const drm_mode_modeinfo& m : ci.modes) out.modes.push_back(to_output_mode(m));

            // What is on it right now: connector -> encoder -> CRTC -> mode.
            if (ci.encoder_id != 0) {
                drm_mode_get_encoder e;
                if (get_encoder(fd, ci.encoder_id, e) && e.crtc_id != 0) {
                    drm_mode_crtc crtc;
                    std::memset(&crtc, 0, sizeof(crtc));
                    crtc.crtc_id = e.crtc_id;
                    if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) == 0 && crtc.mode_valid) {
                        out.has_current = true;
                        out.current = to_output_mode(crtc.mode);
                    }
                }
            }

            // The same rule as open_drm_card(): the first connected output with
            // a mode, set to its preferred mode (else the first listed).
            if (!selected_one && out.connected && !out.modes.empty()) {
                out.selected = true;
                out.used = out.modes[0];
                for (const OutputMode& m : out.modes) {
                    if (m.preferred) {
                        out.used = m;
                        break;
                    }
                }
                selected_one = true;
            }
            card.outputs.push_back(std::move(out));
        }
        ::close(fd);
        cards->push_back(std::move(card));
    }

    if (cards->empty()) {
        if (err) *err = last_error;
        return false;
    }
    return true;
}

DrmDisplay::DrmDisplay() = default;
DrmDisplay::~DrmDisplay() { quit(); }

// --------------------------------------------------------------------- init ---

bool DrmDisplay::init(const DisplayOptions& opt, std::string* err) {
    opt_ = opt;
    const bool ok = opt_.backend == DisplayOptions::Backend::Null ? init_null(err)
                                                                  : init_drm(err);
    if (!ok) return false;
    initialised_ = true;
    return true;
}

bool DrmDisplay::init_null(std::string* err) {
    if (opt_.null_width <= 0 || opt_.null_height <= 0 || opt_.null_width > 16384 ||
        opt_.null_height > 16384) {
        if (err) *err = "invalid null display size";
        return false;
    }
    win_w_ = opt_.null_width;
    win_h_ = opt_.null_height;
    info_ = "null display " + std::to_string(win_w_) + "x" + std::to_string(win_h_);
    null_screen_.assign(static_cast<size_t>(win_w_) * static_cast<size_t>(win_h_), 0);
    screen_ = reinterpret_cast<uint8_t*>(null_screen_.data());
    screen_stride_ = static_cast<size_t>(win_w_) * 4;
    return true;
}

bool DrmDisplay::init_drm(std::string* err) {
    std::vector<std::string> candidates;
    if (!opt_.device.empty()) {
        candidates.push_back(opt_.device);
    } else {
        for (int i = 0; i < 8; ++i) candidates.push_back("/dev/dri/card" + std::to_string(i));
    }

    std::string last_error = "no DRM device found under /dev/dri";
    for (const std::string& path : candidates) {
        std::string e;
        if (open_drm_card(path, &e)) {
            enter_graphics_tty();
            return true;
        }
        teardown_drm();
        if (!e.empty()) last_error = e;
    }
    if (err) *err = last_error;
    return false;
}

bool DrmDisplay::open_drm_card(const std::string& path, std::string* err) {
    auto fail = [&](const std::string& what) {
        if (err) *err = path + ": " + what;
        return false;
    };

    drm_ = std::make_unique<DrmImpl>();
    DrmImpl& d = *drm_;
    d.fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (d.fd < 0) {
        if (errno == ENOENT) {  // not an error worth reporting for a missing cardN
            if (err) err->clear();
            return false;
        }
        return fail(std::string("open: ") + std::strerror(errno));
    }

    // Mode setting needs DRM master. A fresh open by root on an idle console
    // normally gets it; ask explicitly in case it did not.
    d.master = (drm_ioctl(d.fd, DRM_IOCTL_SET_MASTER, nullptr) == 0);

    Resources res;
    if (!get_resources(d.fd, res)) {
        return fail(std::string("not a KMS device (GETRESOURCES: ") + std::strerror(errno) + ")");
    }

    // First connected output that has at least one mode.
    ConnectorInfo conn;
    bool found = false;
    for (uint32_t id : res.connectors) {
        ConnectorInfo ci;
        if (!get_connector(d.fd, id, ci)) continue;
        if (ci.connection != kConnectorConnected || ci.modes.empty()) continue;
        conn = std::move(ci);
        found = true;
        break;
    }
    if (!found) return fail("no connected output with a usable mode");

    d.connector_id = conn.id;
    d.mode = conn.modes[0];
    for (const drm_mode_modeinfo& m : conn.modes) {
        if (m.type & DRM_MODE_TYPE_PREFERRED) {
            d.mode = m;
            break;
        }
    }

    // CRTC: whatever is driving the connector now, else any CRTC one of its
    // encoders can reach.
    uint32_t crtc = 0;
    if (conn.encoder_id != 0) {
        drm_mode_get_encoder e;
        if (get_encoder(d.fd, conn.encoder_id, e)) crtc = e.crtc_id;
    }
    for (size_t i = 0; crtc == 0 && i < conn.encoders.size(); ++i) {
        drm_mode_get_encoder e;
        if (!get_encoder(d.fd, conn.encoders[i], e)) continue;
        for (size_t bit = 0; bit < res.crtcs.size() && bit < 32; ++bit) {
            if (e.possible_crtcs & (1u << bit)) {
                crtc = res.crtcs[bit];
                break;
            }
        }
    }
    if (crtc == 0) return fail("no CRTC available for the connected output");
    d.crtc_id = crtc;

    // Remember what was on the CRTC so quit() can put it back.
    std::memset(&d.saved, 0, sizeof(d.saved));
    d.saved.crtc_id = crtc;
    d.have_saved = (drm_ioctl(d.fd, DRM_IOCTL_MODE_GETCRTC, &d.saved) == 0);

    const uint32_t w = d.mode.hdisplay, h = d.mode.vdisplay;

    drm_mode_create_dumb cd;
    std::memset(&cd, 0, sizeof(cd));
    cd.width = w;
    cd.height = h;
    cd.bpp = 32;
    if (drm_ioctl(d.fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0) {
        return fail(std::string("CREATE_DUMB: ") + std::strerror(errno));
    }
    d.handle = cd.handle;
    d.pitch = cd.pitch;
    d.map_size = static_cast<size_t>(cd.size);

    drm_mode_fb_cmd fb;
    std::memset(&fb, 0, sizeof(fb));
    fb.width = w;
    fb.height = h;
    fb.pitch = cd.pitch;
    fb.bpp = 32;
    fb.depth = 24;  // XRGB8888
    fb.handle = cd.handle;
    if (drm_ioctl(d.fd, DRM_IOCTL_MODE_ADDFB, &fb) != 0) {
        return fail(std::string("ADDFB: ") + std::strerror(errno));
    }
    d.fb_id = fb.fb_id;

    drm_mode_map_dumb md;
    std::memset(&md, 0, sizeof(md));
    md.handle = cd.handle;
    if (drm_ioctl(d.fd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0) {
        return fail(std::string("MAP_DUMB: ") + std::strerror(errno));
    }
    d.map = ::mmap(nullptr, d.map_size, PROT_READ | PROT_WRITE, MAP_SHARED, d.fd,
                   static_cast<off_t>(md.offset));
    if (d.map == MAP_FAILED) {
        d.map = nullptr;
        return fail(std::string("mmap: ") + std::strerror(errno));
    }
    std::memset(d.map, 0, d.map_size);

    drm_mode_crtc sc;
    std::memset(&sc, 0, sizeof(sc));
    uint32_t connector = d.connector_id;
    sc.set_connectors_ptr = ptr64(&connector);
    sc.count_connectors = 1;
    sc.crtc_id = d.crtc_id;
    sc.fb_id = d.fb_id;
    sc.mode_valid = 1;
    sc.mode = d.mode;
    if (drm_ioctl(d.fd, DRM_IOCTL_MODE_SETCRTC, &sc) != 0) {
        const int e = errno;
        if (e == EACCES || e == EPERM || e == EBUSY) {
            return fail(std::string("SETCRTC: ") + std::strerror(e) +
                        " (not DRM master: run as root from the console, and make sure no "
                        "X/Wayland session owns the display)");
        }
        return fail(std::string("SETCRTC: ") + std::strerror(e));
    }

    win_w_ = static_cast<int>(w);
    win_h_ = static_cast<int>(h);
    screen_ = static_cast<uint8_t*>(d.map);
    screen_stride_ = d.pitch;

    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "%s: connector %u, crtc %u, mode %ux%u@%uHz, fb %u, pitch %u, %s",
                  path.c_str(), d.connector_id, d.crtc_id, w, h, d.mode.vrefresh, d.fb_id,
                  d.pitch, d.master ? "DRM master" : "not DRM master (SETCRTC still worked)");
    info_ = buf;
    return true;
}

void DrmDisplay::teardown_drm() {
    if (!drm_) return;
    DrmImpl& d = *drm_;

    if (d.fd >= 0 && d.have_saved && d.saved.mode_valid && d.saved.fb_id != 0) {
        uint32_t connector = d.connector_id;
        drm_mode_crtc r = d.saved;
        r.set_connectors_ptr = ptr64(&connector);
        r.count_connectors = 1;
        drm_ioctl(d.fd, DRM_IOCTL_MODE_SETCRTC, &r);
    }
    if (d.map) ::munmap(d.map, d.map_size);
    if (d.fd >= 0 && d.fb_id != 0) {
        uint32_t id = d.fb_id;
        drm_ioctl(d.fd, DRM_IOCTL_MODE_RMFB, &id);
    }
    if (d.fd >= 0 && d.handle != 0) {
        drm_mode_destroy_dumb dd;
        std::memset(&dd, 0, sizeof(dd));
        dd.handle = d.handle;
        drm_ioctl(d.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
    }
    if (d.fd >= 0) {
        if (d.master) drm_ioctl(d.fd, DRM_IOCTL_DROP_MASTER, nullptr);
        ::close(d.fd);
    }
    screen_ = nullptr;
    drm_.reset();
}

// Puts the VT in graphics mode: the kernel console stops drawing over us and,
// importantly, stops its idle blanking timer (the keyboard is grabbed, so
// the console would otherwise blank a perfectly active session).
void DrmDisplay::enter_graphics_tty() {
    if (!drm_) return;
    int fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC | O_NOCTTY);  // our own VT, if any
    int mode = 0;
    if (fd >= 0 && ::ioctl(fd, KDGETMODE, &mode) != 0) {  // e.g. an ssh pty
        ::close(fd);
        fd = -1;
    }
    const bool own_vt = fd >= 0;
    if (fd < 0) fd = ::open("/dev/tty0", O_RDWR | O_CLOEXEC | O_NOCTTY);  // active VT
    if (fd < 0) {
        if (opt_.verbose) {
            std::fprintf(stderr, "[qmconsole] vt: cannot open /dev/tty0 (%s); the kernel console "
                                 "may blank or redraw over us\n", std::strerror(errno));
        }
        return;
    }
    if (::ioctl(fd, KDSETMODE, KD_GRAPHICS) != 0) {
        if (opt_.verbose) {
            std::fprintf(stderr, "[qmconsole] vt: KDSETMODE(KD_GRAPHICS) failed (%s); the kernel "
                                 "console may blank or redraw over us\n", std::strerror(errno));
        }
        ::close(fd);
        return;
    }
    drm_->tty_fd = fd;
    if (opt_.verbose) {
        std::fprintf(stderr, "[qmconsole] vt: %s switched to graphics mode\n",
                     own_vt ? "controlling terminal" : "active VT (/dev/tty0)");
    }
}

void DrmDisplay::leave_graphics_tty() {
    if (!drm_ || drm_->tty_fd < 0) return;
    ::ioctl(drm_->tty_fd, KDSETMODE, KD_TEXT);
    ::close(drm_->tty_fd);
    drm_->tty_fd = -1;
}

void DrmDisplay::quit() {
    if (!initialised_) return;
    initialised_ = false;
    if (opt_.backend == DisplayOptions::Backend::Null) {
        write_dump();
        null_screen_.clear();
        screen_ = nullptr;
        return;
    }
    leave_graphics_tty();
    teardown_drm();
}

void DrmDisplay::write_dump() {
    if (opt_.dump_path.empty() || null_screen_.empty()) return;
    std::FILE* f = std::fopen(opt_.dump_path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "[qmconsole] cannot write %s: %s\n", opt_.dump_path.c_str(),
                     std::strerror(errno));
        return;
    }
    std::fprintf(f, "P6\n%d %d\n255\n", win_w_, win_h_);
    std::vector<uint8_t> row(static_cast<size_t>(win_w_) * 3);
    for (int y = 0; y < win_h_; ++y) {
        const uint32_t* src = null_screen_.data() + static_cast<size_t>(y) * static_cast<size_t>(win_w_);
        for (int x = 0; x < win_w_; ++x) {
            const uint32_t p = src[x];
            row[static_cast<size_t>(x) * 3 + 0] = static_cast<uint8_t>(p >> 16);
            row[static_cast<size_t>(x) * 3 + 1] = static_cast<uint8_t>(p >> 8);
            row[static_cast<size_t>(x) * 3 + 2] = static_cast<uint8_t>(p);
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

// ------------------------------------------------------------------- layout ---

void DrmDisplay::recompute_layout() {
    native_ = false;
    dst_w_ = dst_h_ = 0;
    xmap_.clear();
    ymap_.clear();
    if (fb_w_ <= 0 || fb_h_ <= 0 || win_w_ <= 0 || win_h_ <= 0) return;

    switch (opt_.scale_mode) {
        case 2:  // 1:1: as much of the guest as fits; the viewport pans over the rest
            native_ = true;
            dst_w_ = std::min(fb_w_, win_w_);
            dst_h_ = std::min(fb_h_, win_h_);
            break;
        case 1:  // fill, aspect ratio ignored
            dst_w_ = win_w_;
            dst_h_ = win_h_;
            break;
        default:  // fit inside the screen, keep the aspect ratio
            if (static_cast<int64_t>(win_w_) * fb_h_ <= static_cast<int64_t>(win_h_) * fb_w_) {
                dst_w_ = win_w_;
                dst_h_ = static_cast<int>(static_cast<int64_t>(fb_h_) * win_w_ / fb_w_);
            } else {
                dst_h_ = win_h_;
                dst_w_ = static_cast<int>(static_cast<int64_t>(fb_w_) * win_h_ / fb_h_);
            }
            break;
    }
    dst_w_ = std::max(1, dst_w_);
    dst_h_ = std::max(1, dst_h_);
    // A guest smaller than the screen (in either direction) is centred, with
    // the rest left black; a larger one fills the screen and is panned.
    dst_x_ = (win_w_ - dst_w_) / 2;
    dst_y_ = (win_h_ - dst_h_) / 2;

    if (native_) {
        vx_ = std::clamp(vx_, 0, fb_w_ - dst_w_);
        vy_ = std::clamp(vy_, 0, fb_h_ - dst_h_);
    } else {
        vx_ = vy_ = 0;
    }
    rebuild_maps();
}

// Screen offset within the guest area -> guest pixel. In 1:1 mode that is the
// viewport origin plus the offset.
void DrmDisplay::rebuild_maps() {
    xmap_.resize(static_cast<size_t>(dst_w_));
    ymap_.resize(static_cast<size_t>(dst_h_));
    for (int i = 0; i < dst_w_; ++i) {
        xmap_[static_cast<size_t>(i)] =
            native_ ? vx_ + i : static_cast<int>(static_cast<int64_t>(i) * fb_w_ / dst_w_);
    }
    for (int i = 0; i < dst_h_; ++i) {
        ymap_[static_cast<size_t>(i)] =
            native_ ? vy_ + i : static_cast<int>(static_cast<int64_t>(i) * fb_h_ / dst_h_);
    }
}

void DrmDisplay::clear_screen() {
    if (!screen_) return;
    for (int y = 0; y < win_h_; ++y) {
        std::memset(screen_ + static_cast<size_t>(y) * screen_stride_, 0,
                    static_cast<size_t>(win_w_) * 4);
    }
    flush(0, 0, win_w_, win_h_);
}

// Paints the part of the screen showing guest rect (gx, gy, gw, gh) from the
// retained guest image. Nearest-neighbour, and rows are only ever written to
// the screen, never read back (scanout memory can be very slow to read).
void DrmDisplay::render(int gx, int gy, int gw, int gh) {
    if (!screen_ || dst_w_ <= 0 || dst_h_ <= 0 || guest_.empty()) return;

    // Screen columns/rows whose source pixel lies inside the guest rect.
    auto span = [&](int g0, int gn, int fb_n, int dst_n, int view0, int& d0, int& d1) {
        if (native_) {
            d0 = g0 - view0;
            d1 = g0 + gn - view0;
        } else {
            d0 = static_cast<int>(ceil_div(static_cast<int64_t>(g0) * dst_n, fb_n));
            d1 = static_cast<int>(ceil_div(static_cast<int64_t>(g0 + gn) * dst_n, fb_n));
        }
        d0 = std::max(d0, 0);
        d1 = std::min(d1, dst_n);
    };
    int dx0, dx1, dy0, dy1;
    span(gx, gw, fb_w_, dst_w_, vx_, dx0, dx1);
    span(gy, gh, fb_h_, dst_h_, vy_, dy0, dy1);
    if (dx0 >= dx1 || dy0 >= dy1) return;

    const bool identity_x = native_ || dst_w_ == fb_w_;
    std::vector<uint32_t> dimmed_row;
    if (dim_) dimmed_row.resize(static_cast<size_t>(dx1 - dx0));
    for (int dy = dy0; dy < dy1; ++dy) {
        const uint32_t* src =
            guest_.data() + static_cast<size_t>(ymap_[static_cast<size_t>(dy)]) * static_cast<size_t>(fb_w_);
        uint32_t* dst = reinterpret_cast<uint32_t*>(
                            screen_ + static_cast<size_t>(dst_y_ + dy) * screen_stride_) +
                        dst_x_;
        if (dim_) {
            // Through a scratch row: the screen is write-only memory, so it is
            // never read back to darken it in place.
            for (int dx = dx0; dx < dx1; ++dx) {
                const uint32_t p = src[xmap_[static_cast<size_t>(dx)]];
                dimmed_row[static_cast<size_t>(dx - dx0)] = 0xFF000000u | ((p >> 2) & 0x003F3F3Fu);
            }
            std::memcpy(dst + dx0, dimmed_row.data(), dimmed_row.size() * sizeof(uint32_t));
        } else if (identity_x) {
            // xmap_ is linear here (offset 0, or the viewport origin in 1:1).
            std::memcpy(dst + dx0, src + xmap_[static_cast<size_t>(dx0)],
                        static_cast<size_t>(dx1 - dx0) * 4);
        } else {
            for (int dx = dx0; dx < dx1; ++dx) dst[dx] = src[xmap_[static_cast<size_t>(dx)]];
        }
    }
    flush(dst_x_ + dx0, dst_y_ + dy0, dst_x_ + dx1, dst_y_ + dy1);
    ++frames_;
}

// ---------------------------------------------------------------- guest side ---

void DrmDisplay::set_framebuffer(int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (width == fb_w_ && height == fb_h_) return;
    fb_w_ = width;
    fb_h_ = height;
    guest_.assign(static_cast<size_t>(fb_w_) * static_cast<size_t>(fb_h_), 0xFF000000u);
    vx_ = vy_ = 0;
    view_dirty_ = false;
    recompute_layout();
    clear_screen();
    render(0, 0, fb_w_, fb_h_);
}

void DrmDisplay::flush(int x1, int y1, int x2, int y2) {
    if (!drm_ || drm_->fd < 0 || drm_->fb_id == 0 || dirty_failed_) return;
    x1 = std::clamp(x1, 0, win_w_);
    x2 = std::clamp(x2, 0, win_w_);
    y1 = std::clamp(y1, 0, win_h_);
    y2 = std::clamp(y2, 0, win_h_);
    if (x1 >= x2 || y1 >= y2) return;

    drm_clip_rect clip;
    clip.x1 = static_cast<unsigned short>(x1);
    clip.y1 = static_cast<unsigned short>(y1);
    clip.x2 = static_cast<unsigned short>(x2);
    clip.y2 = static_cast<unsigned short>(y2);
    drm_mode_fb_dirty_cmd cmd;
    std::memset(&cmd, 0, sizeof(cmd));
    cmd.fb_id = drm_->fb_id;
    cmd.num_clips = 1;
    cmd.clips_ptr = ptr64(&clip);
    const int rc = drm_ioctl(drm_->fd, DRM_IOCTL_MODE_DIRTYFB, &cmd);
    if (rc != 0) {
        // ENOSYS/EINVAL/ENOTTY: this driver scans the buffer out directly and
        // needs no notification. Anything else: don't spam, stop asking.
        dirty_failed_ = true;
        if (opt_.verbose) {
            std::fprintf(stderr, "[qmconsole] drm: DIRTYFB not used (%s)\n", std::strerror(errno));
        }
    } else if (!dirty_reported_ && opt_.verbose) {
        dirty_reported_ = true;
        std::fprintf(stderr, "[qmconsole] drm: DIRTYFB accepted (driver needs repaint notices)\n");
    }
}

void DrmDisplay::show_test_pattern() {
    if (!screen_ || win_w_ <= 0 || win_h_ <= 0) return;
    static const uint32_t kBars[7] = {0xFFFFFFu, 0xFFFF00u, 0x00FFFFu, 0x00FF00u,
                                      0xFF00FFu, 0xFF0000u, 0x0000FFu};
    constexpr int kBorder = 4;
    std::vector<uint32_t> row(static_cast<size_t>(win_w_));
    for (int y = 0; y < win_h_; ++y) {
        const bool edge_row = y < kBorder || y >= win_h_ - kBorder;
        for (int x = 0; x < win_w_; ++x) {
            const bool edge = edge_row || x < kBorder || x >= win_w_ - kBorder;
            row[static_cast<size_t>(x)] =
                0xFF000000u | (edge ? 0x808080u : kBars[static_cast<size_t>(x) * 7 / static_cast<size_t>(win_w_)]);
        }
        std::memcpy(screen_ + static_cast<size_t>(y) * screen_stride_, row.data(),
                    row.size() * sizeof(uint32_t));
    }
    flush(0, 0, win_w_, win_h_);
}

void DrmDisplay::set_dimmed(bool dimmed) {
    if (dim_ == dimmed) return;
    dim_ = dimmed;
    if (screen_ && fb_w_ > 0 && fb_h_ > 0) render(0, 0, fb_w_, fb_h_);
}

void DrmDisplay::invalidate() {
    if (!screen_) return;
    clear_screen();
    render(0, 0, fb_w_, fb_h_);
}

void DrmDisplay::present_region(const Update& u, const std::vector<uint32_t>& pixels) {
    if (!screen_ || fb_w_ <= 0 || fb_h_ <= 0 || u.empty() || pixels.empty()) return;

    // `pixels` is the rect as returned by RfbTransport::copy_region(), i.e.
    // already clipped to the guest, w*h pixels with a row stride of w.
    int x = u.x, y = u.y, w = u.w, h = u.h;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb_w_) w = fb_w_ - x;
    if (y + h > fb_h_) h = fb_h_ - y;
    if (w <= 0 || h <= 0) return;
    if (pixels.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) return;

    for (int row = 0; row < h; ++row) {
        std::memcpy(guest_.data() + static_cast<size_t>(y + row) * static_cast<size_t>(fb_w_) +
                        static_cast<size_t>(x),
                    pixels.data() + static_cast<size_t>(row) * static_cast<size_t>(w),
                    static_cast<size_t>(w) * sizeof(uint32_t));
    }
    render(x, y, w, h);
}

bool DrmDisplay::window_to_guest(int win_x, int win_y, int& gx, int& gy) const {
    if (fb_w_ <= 0 || fb_h_ <= 0 || dst_w_ <= 0 || dst_h_ <= 0) return false;
    const int lx = win_x - dst_x_;
    const int ly = win_y - dst_y_;
    if (lx < 0 || ly < 0 || lx >= dst_w_ || ly >= dst_h_) return false;
    if (native_) {
        gx = xmap_[static_cast<size_t>(lx)];
        gy = ymap_[static_cast<size_t>(ly)];
    } else {
        // Pointer mapping, not pixel mapping: the first screen pixel is guest
        // pixel 0 and the last is exactly the guest's last pixel, so the
        // guest's edges and corners can be reached when scaling either way
        // (the rendering map can stop a pixel or two short when scaling down).
        gx = dst_w_ > 1 ? static_cast<int>(static_cast<int64_t>(lx) * (fb_w_ - 1) / (dst_w_ - 1)) : 0;
        gy = dst_h_ > 1 ? static_cast<int>(static_cast<int64_t>(ly) * (fb_h_ - 1) / (dst_h_ - 1)) : 0;
    }
    return true;
}

bool DrmDisplay::pan(int dx, int dy) {
    if (!native_ || (dx == 0 && dy == 0)) return false;
    const int nx = std::clamp(vx_ + dx, 0, fb_w_ - dst_w_);
    const int ny = std::clamp(vy_ + dy, 0, fb_h_ - dst_h_);
    if (nx == vx_ && ny == vy_) return false;
    vx_ = nx;
    vy_ = ny;
    rebuild_maps();
    view_dirty_ = true;
    return true;
}

bool DrmDisplay::commit_view() {
    if (!view_dirty_) return false;
    view_dirty_ = false;
    // The guest area is overwritten completely; the borders do not change.
    render(0, 0, fb_w_, fb_h_);
    return true;
}

void DrmDisplay::move_pointer(int& x, int& y, int dx, int dy) {
    if (dst_w_ <= 0 || dst_h_ <= 0) {
        x = std::clamp(x + dx, 0, std::max(0, win_w_ - 1));
        y = std::clamp(y + dy, 0, std::max(0, win_h_ - 1));
        return;
    }
    const int nx = x + dx, ny = y + dy;
    const int x0 = dst_x_, x1 = dst_x_ + dst_w_ - 1;
    const int y0 = dst_y_, y1 = dst_y_ + dst_h_ - 1;
    // How far the move went past the guest area, per axis (0 when inside).
    const int over_x = nx < x0 ? nx - x0 : (nx > x1 ? nx - x1 : 0);
    const int over_y = ny < y0 ? ny - y0 : (ny > y1 ? ny - y1 : 0);
    x = std::clamp(nx, x0, x1);
    y = std::clamp(ny, y0, y1);
    if (over_x != 0 || over_y != 0) pan(over_x, over_y);  // no-op unless 1:1 with more guest that way
}

void DrmDisplay::clamp_pointer(int& x, int& y) const {
    if (dst_w_ <= 0 || dst_h_ <= 0) {
        x = std::clamp(x, 0, std::max(0, win_w_ - 1));
        y = std::clamp(y, 0, std::max(0, win_h_ - 1));
        return;
    }
    x = std::clamp(x, dst_x_, dst_x_ + dst_w_ - 1);
    y = std::clamp(y, dst_y_, dst_y_ + dst_h_ - 1);
}

}  // namespace qmconsole
