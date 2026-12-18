// src/input_evdev.hpp
//
// Keyboard and mouse for qmconsole, straight from /dev/input/event* (evdev).
// No libinput, no udev, no SDL: just open(), ioctl() and read(), so the whole
// binary can be linked statically.
//
// Devices are grabbed exclusively (EVIOCGRAB) so keystrokes meant for the
// guest do not also reach the host's login prompt behind the console.
//
// Only relative pointers (mice, trackballs, touchpads in mouse mode) are
// handled. Absolute devices (tablets, touchscreens) are ignored.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct input_event;  // <linux/input.h>

namespace qmconsole {

// One decoded input action, already in the units RFB wants.
struct InputEvent {
    enum class Type {
        Key,     // keysym + down
        Motion,  // dx, dy in host pixels (relative)
        Button,  // button = RFB mask bit (0x01 left, 0x02 middle, 0x04 right) + down
        Wheel,   // dy = +1 scroll up, -1 scroll down (one event per notch)
        Detach   // escape chord pressed
    };
    Type type = Type::Key;
    uint32_t keysym = 0;
    bool down = false;
    int dx = 0, dy = 0;
    uint8_t button = 0;
};

// Relative motion is reported by the kernel as separate REL_X / REL_Y events
// followed by a SYN_REPORT; this holds one device's partial sum.
struct PendingMotion {
    int dx = 0, dy = 0;
};

// X11 keysym for a Linux evdev key code, or 0 when there is none.
uint32_t keysym_for_keycode(unsigned code);

class EvdevInput {
public:
    EvdevInput() = default;
    ~EvdevInput();
    EvdevInput(const EvdevInput&) = delete;
    EvdevInput& operator=(const EvdevInput&) = delete;

    // Scans /dev/input. Finding no devices is not an error (they may be
    // hot-plugged later); an unreadable /dev/input is.
    bool init(bool verbose, std::string* err);
    void close_all();

    // Sleeps up to timeout_ms, waking early when a device has data.
    void wait(int timeout_ms);

    // Reads everything pending (non-blocking) and appends decoded events.
    void poll(std::vector<InputEvent>& out);

    // Translates one kernel event. Public so tests can drive it without
    // real hardware. `pend` is the per-device motion accumulator.
    void translate(const input_event& ev, PendingMotion& pend,
                   std::vector<InputEvent>& out);

    // Right-Ctrl + F12 normally produces a Detach event. A kiosk turns that off:
    // the chord then goes to the guest like any other keys.
    void set_escape_chord(bool enabled) { escape_chord_ = enabled; }

    // Caps Lock as the guest should see it. Seeded from the keyboard's LED when
    // it is first opened, then toggled by each Caps Lock press. Public so
    // tests can set it.
    void set_caps_lock(bool on) { caps_ = on; caps_seeded_ = true; }
    bool caps_lock() const { return caps_; }

    size_t keyboard_count() const;
    size_t mouse_count() const;

private:
    struct Device {
        int fd = -1;
        std::string path;
        bool keyboard = false;
        bool mouse = false;
        PendingMotion pend;
    };

    void rescan();
    void maybe_rescan();
    void drop_device(size_t index);
    bool already_open(const std::string& path) const;

    std::vector<Device> devs_;
    // Keys we have seen go down; releases for anything else (for example the
    // Enter that launched us) are not forwarded to the guest.
    std::vector<bool> down_ = std::vector<bool>(0x300, false);
    // The keysym sent when each key went down, so its release sends the same
    // one even if Shift or Caps Lock changed in between (else: stuck keys).
    std::vector<uint32_t> sym_down_ = std::vector<uint32_t>(0x300, 0);
    bool caps_ = false;
    bool caps_seeded_ = false;
    bool escape_chord_ = true;
    int64_t last_scan_ms_ = 0;
    bool verbose_ = false;
};

}  // namespace qmconsole
