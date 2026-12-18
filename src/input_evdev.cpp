// src/input_evdev.cpp
#include "input_evdev.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/input.h>

namespace qmconsole {

namespace {

// ---------------------------------------------------------------- keysyms ---

constexpr uint32_t XK_BackSpace = 0xff08, XK_Tab = 0xff09, XK_Return = 0xff0d;
constexpr uint32_t XK_Escape = 0xff1b;
constexpr uint32_t XK_Home = 0xff50, XK_Left = 0xff51, XK_Up = 0xff52;
constexpr uint32_t XK_Right = 0xff53, XK_Down = 0xff54;
constexpr uint32_t XK_Page_Up = 0xff55, XK_Page_Down = 0xff56, XK_End = 0xff57;
constexpr uint32_t XK_Print = 0xff61, XK_Insert = 0xff63, XK_Menu = 0xff67;
constexpr uint32_t XK_Pause = 0xff13, XK_Scroll_Lock = 0xff14, XK_Sys_Req = 0xff15;
constexpr uint32_t XK_Num_Lock = 0xff7f, XK_Caps_Lock = 0xffe5;
constexpr uint32_t XK_Delete = 0xffff;
constexpr uint32_t XK_KP_Enter = 0xff8d, XK_KP_Multiply = 0xffaa, XK_KP_Add = 0xffab;
constexpr uint32_t XK_KP_Subtract = 0xffad, XK_KP_Decimal = 0xffae;
constexpr uint32_t XK_KP_Divide = 0xffaf, XK_KP_0 = 0xffb0;
constexpr uint32_t XK_F1 = 0xffbe;
constexpr uint32_t XK_Shift_L = 0xffe1, XK_Shift_R = 0xffe2;
constexpr uint32_t XK_Control_L = 0xffe3, XK_Control_R = 0xffe4;
constexpr uint32_t XK_Alt_L = 0xffe9, XK_Alt_R = 0xffea;
constexpr uint32_t XK_Super_L = 0xffeb, XK_Super_R = 0xffec;

struct KeyMap {
    unsigned code;
    uint32_t sym;
};

// Physical keys, US-layout keysyms: the guest's own keyboard layout does the
// rest. Letters are lower case; Shift (sent as its own key) makes them upper.
const KeyMap kKeys[] = {
    {KEY_ESC, XK_Escape},
    {KEY_1, '1'}, {KEY_2, '2'}, {KEY_3, '3'}, {KEY_4, '4'}, {KEY_5, '5'},
    {KEY_6, '6'}, {KEY_7, '7'}, {KEY_8, '8'}, {KEY_9, '9'}, {KEY_0, '0'},
    {KEY_MINUS, '-'}, {KEY_EQUAL, '='},
    {KEY_BACKSPACE, XK_BackSpace}, {KEY_TAB, XK_Tab},
    {KEY_Q, 'q'}, {KEY_W, 'w'}, {KEY_E, 'e'}, {KEY_R, 'r'}, {KEY_T, 't'},
    {KEY_Y, 'y'}, {KEY_U, 'u'}, {KEY_I, 'i'}, {KEY_O, 'o'}, {KEY_P, 'p'},
    {KEY_LEFTBRACE, '['}, {KEY_RIGHTBRACE, ']'},
    {KEY_ENTER, XK_Return},
    {KEY_LEFTCTRL, XK_Control_L},
    {KEY_A, 'a'}, {KEY_S, 's'}, {KEY_D, 'd'}, {KEY_F, 'f'}, {KEY_G, 'g'},
    {KEY_H, 'h'}, {KEY_J, 'j'}, {KEY_K, 'k'}, {KEY_L, 'l'},
    {KEY_SEMICOLON, ';'}, {KEY_APOSTROPHE, '\''}, {KEY_GRAVE, '`'},
    {KEY_LEFTSHIFT, XK_Shift_L},
    {KEY_BACKSLASH, '\\'},
    {KEY_Z, 'z'}, {KEY_X, 'x'}, {KEY_C, 'c'}, {KEY_V, 'v'}, {KEY_B, 'b'},
    {KEY_N, 'n'}, {KEY_M, 'm'},
    {KEY_COMMA, ','}, {KEY_DOT, '.'}, {KEY_SLASH, '/'},
    {KEY_RIGHTSHIFT, XK_Shift_R},
    {KEY_KPASTERISK, XK_KP_Multiply},
    {KEY_LEFTALT, XK_Alt_L},
    {KEY_SPACE, ' '},
    {KEY_CAPSLOCK, XK_Caps_Lock},
    {KEY_NUMLOCK, XK_Num_Lock},
    {KEY_SCROLLLOCK, XK_Scroll_Lock},
    {KEY_KP7, XK_KP_0 + 7}, {KEY_KP8, XK_KP_0 + 8}, {KEY_KP9, XK_KP_0 + 9},
    {KEY_KPMINUS, XK_KP_Subtract},
    {KEY_KP4, XK_KP_0 + 4}, {KEY_KP5, XK_KP_0 + 5}, {KEY_KP6, XK_KP_0 + 6},
    {KEY_KPPLUS, XK_KP_Add},
    {KEY_KP1, XK_KP_0 + 1}, {KEY_KP2, XK_KP_0 + 2}, {KEY_KP3, XK_KP_0 + 3},
    {KEY_KP0, XK_KP_0}, {KEY_KPDOT, XK_KP_Decimal},
    {KEY_102ND, '<'},
    {KEY_KPENTER, XK_KP_Enter},
    {KEY_RIGHTCTRL, XK_Control_R},
    {KEY_KPSLASH, XK_KP_Divide},
    {KEY_SYSRQ, XK_Print},  // the PrtSc key; Alt+it is Sys_Req on the guest side
    {KEY_RIGHTALT, XK_Alt_R},
    {KEY_HOME, XK_Home}, {KEY_UP, XK_Up}, {KEY_PAGEUP, XK_Page_Up},
    {KEY_LEFT, XK_Left}, {KEY_RIGHT, XK_Right},
    {KEY_END, XK_End}, {KEY_DOWN, XK_Down}, {KEY_PAGEDOWN, XK_Page_Down},
    {KEY_INSERT, XK_Insert}, {KEY_DELETE, XK_Delete},
    {KEY_PAUSE, XK_Pause},
    {KEY_LEFTMETA, XK_Super_L}, {KEY_RIGHTMETA, XK_Super_R},
    {KEY_COMPOSE, XK_Menu}, {KEY_MENU, XK_Menu},
};

// ------------------------------------------------------------------ utils ---

int64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

constexpr size_t kBitsPerLong = sizeof(unsigned long) * CHAR_BIT;

bool test_bit(unsigned bit, const unsigned long* arr) {
    return (arr[bit / kBitsPerLong] >> (bit % kBitsPerLong)) & 1UL;
}

}  // namespace

uint32_t keysym_for_keycode(unsigned code) {
    if (code >= KEY_F1 && code <= KEY_F10) return XK_F1 + (code - KEY_F1);
    if (code == KEY_F11) return XK_F1 + 10;
    if (code == KEY_F12) return XK_F1 + 11;
    if (code >= KEY_F13 && code <= KEY_F24) return XK_F1 + 12 + (code - KEY_F13);
    for (const KeyMap& k : kKeys) {
        if (k.code == code) return k.sym;
    }
    return 0;
}

// ------------------------------------------------------------ translation ---

void EvdevInput::translate(const input_event& ev, PendingMotion& pend,
                           std::vector<InputEvent>& out) {
    switch (ev.type) {
        case EV_KEY: {
            const unsigned code = ev.code;

            if (ev.value == 2) {
                // The kernel's autorepeat. Nothing repeats on the guest side:
                // QEMU treats a key-down on an already-pressed key as typematic
                // repeat and passes it on, so we send another key-down (no
                // key-up between), as an X11 VNC client would.
                // Not for modifiers and lock keys: QEMU toggles Caps/Num Lock
                // on every key-down, and repeating Shift/Ctrl/Alt means nothing.
                // And only for keys we saw go down (we hold their release too).
                if (code >= BTN_MISC || code >= down_.size() || !down_[code]) return;
                switch (code) {
                    case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT:
                    case KEY_LEFTCTRL:  case KEY_RIGHTCTRL:
                    case KEY_LEFTALT:   case KEY_RIGHTALT:
                    case KEY_LEFTMETA:  case KEY_RIGHTMETA:
                    case KEY_CAPSLOCK:  case KEY_NUMLOCK: case KEY_SCROLLLOCK:
                        return;
                    default:
                        break;
                }
                if (sym_down_[code] == 0) return;
                InputEvent e;
                e.type = InputEvent::Type::Key;
                e.keysym = sym_down_[code];  // same keysym as the press, whatever Shift did since
                e.down = true;
                out.push_back(e);
                return;
            }

            const bool down = ev.value != 0;

            if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MIDDLE) {
                InputEvent e;
                e.type = InputEvent::Type::Button;
                e.down = down;
                e.button = code == BTN_LEFT ? 0x01 : code == BTN_MIDDLE ? 0x02 : 0x04;
                out.push_back(e);
                return;
            }
            if (code >= BTN_MISC || code >= down_.size()) return;  // other buttons

            // Escape chord: Right-Ctrl + F12. Left-Ctrl is a normal guest key.
            if (escape_chord_ && down && code == KEY_F12 && down_[KEY_RIGHTCTRL]) {
                InputEvent e;
                e.type = InputEvent::Type::Detach;
                out.push_back(e);
                return;
            }

            if (!down && !down_[code]) return;  // release of a key we never saw go down
            down_[code] = down;

            uint32_t sym;
            if (down) {
                sym = keysym_for_keycode(code);
                if (code == KEY_CAPSLOCK) caps_ = !caps_;
                // A VNC client sends the keysym of the character that should
                // appear, not of the bare key. QEMU compares a letter's case
                // with its Shift state and "repairs" a mismatch by pressing
                // Caps Lock itself: lowercase 'a' while Shift is held would
                // come out lowercase. So letters follow Shift XOR Caps Lock.
                if (sym >= 'a' && sym <= 'z') {
                    const bool shift = down_[KEY_LEFTSHIFT] || down_[KEY_RIGHTSHIFT];
                    if (shift != caps_) sym -= 'a' - 'A';
                }
                sym_down_[code] = sym;
            } else {
                sym = sym_down_[code];  // release exactly what was pressed
                sym_down_[code] = 0;
            }
            if (sym == 0) return;  // no X11 keysym: keep it off the wire
            InputEvent e;
            e.type = InputEvent::Type::Key;
            e.keysym = sym;
            e.down = down;
            out.push_back(e);
            return;
        }

        case EV_REL:
            if (ev.code == REL_X) {
                pend.dx += ev.value;
            } else if (ev.code == REL_Y) {
                pend.dy += ev.value;
            } else if (ev.code == REL_WHEEL && ev.value != 0) {
                // Positive = scrolled away from the user = up. One event per
                // notch, capped so a corrupt value cannot flood the guest.
                const int n = std::min(ev.value < 0 ? -ev.value : ev.value, 8);
                for (int i = 0; i < n; ++i) {
                    InputEvent e;
                    e.type = InputEvent::Type::Wheel;
                    e.dy = ev.value > 0 ? 1 : -1;
                    out.push_back(e);
                }
            }
            return;

        case EV_SYN:
            if (ev.code == SYN_REPORT) {
                if (pend.dx != 0 || pend.dy != 0) {
                    InputEvent e;
                    e.type = InputEvent::Type::Motion;
                    e.dx = pend.dx;
                    e.dy = pend.dy;
                    out.push_back(e);
                }
                pend = PendingMotion{};
            } else if (ev.code == SYN_DROPPED) {
                pend = PendingMotion{};  // the kernel lost events; start the sum afresh
            }
            return;

        default:
            return;
    }
}

// ---------------------------------------------------------------- devices ---

EvdevInput::~EvdevInput() { close_all(); }

void EvdevInput::close_all() {
    for (Device& d : devs_) {
        if (d.fd >= 0) ::close(d.fd);  // closing also releases the grab
    }
    devs_.clear();
}

bool EvdevInput::already_open(const std::string& path) const {
    for (const Device& d : devs_) {
        if (d.path == path) return true;
    }
    return false;
}

void EvdevInput::drop_device(size_t index) {
    if (index >= devs_.size()) return;
    if (verbose_) std::fprintf(stderr, "[qmconsole] input: lost %s\n", devs_[index].path.c_str());
    if (devs_[index].fd >= 0) ::close(devs_[index].fd);
    devs_.erase(devs_.begin() + static_cast<std::ptrdiff_t>(index));
}

void EvdevInput::rescan() {
    last_scan_ms_ = now_ms();
    DIR* dir = ::opendir("/dev/input");
    if (!dir) return;

    while (const dirent* de = ::readdir(dir)) {
        if (std::strncmp(de->d_name, "event", 5) != 0) continue;
        const std::string path = std::string("/dev/input/") + de->d_name;
        if (already_open(path)) continue;

        const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        unsigned long evbits[(EV_MAX + kBitsPerLong) / kBitsPerLong] = {0};
        unsigned long keybits[(KEY_MAX + kBitsPerLong) / kBitsPerLong] = {0};
        unsigned long relbits[(REL_MAX + kBitsPerLong) / kBitsPerLong] = {0};
        ::ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);
        if (test_bit(EV_KEY, evbits)) ::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
        if (test_bit(EV_REL, evbits)) ::ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits);

        // A real keyboard has letters; the extra "consumer control" and
        // power-button nodes many USB keyboards expose do not.
        const bool kbd = test_bit(EV_KEY, evbits) && test_bit(KEY_A, keybits) &&
                         test_bit(KEY_ENTER, keybits);
        const bool mouse = test_bit(EV_REL, evbits) && test_bit(REL_X, relbits) &&
                           test_bit(REL_Y, relbits) && test_bit(BTN_LEFT, keybits);
        if (!kbd && !mouse) {
            ::close(fd);
            continue;
        }

        if (kbd && !caps_seeded_) {
            // Start from the keyboard's own Caps Lock state, so the first letters
            // typed match the light on the keyboard.
            unsigned long leds[(LED_MAX + kBitsPerLong) / kBitsPerLong] = {0};
            if (::ioctl(fd, EVIOCGLED(sizeof(leds)), leds) >= 0) {
                caps_ = test_bit(LED_CAPSL, leds);
                caps_seeded_ = true;
            }
        }

        if (::ioctl(fd, EVIOCGRAB, 1) != 0 && verbose_) {
            std::fprintf(stderr,
                         "[qmconsole] input: could not grab %s (%s); keys may also reach "
                         "the host console\n",
                         path.c_str(), std::strerror(errno));
        }

        Device d;
        d.fd = fd;
        d.path = path;
        d.keyboard = kbd;
        d.mouse = mouse;
        devs_.push_back(d);
        if (verbose_) {
            std::fprintf(stderr, "[qmconsole] input: %s (%s%s%s)\n", path.c_str(),
                         kbd ? "keyboard" : "", kbd && mouse ? "+" : "", mouse ? "mouse" : "");
        }
    }
    ::closedir(dir);
}

void EvdevInput::maybe_rescan() {
    if (now_ms() - last_scan_ms_ >= 2000) rescan();
}

bool EvdevInput::init(bool verbose, std::string* err) {
    verbose_ = verbose;
    DIR* dir = ::opendir("/dev/input");
    if (!dir) {
        if (err) *err = std::string("cannot open /dev/input: ") + std::strerror(errno);
        return false;
    }
    ::closedir(dir);
    rescan();
    return true;
}

size_t EvdevInput::keyboard_count() const {
    size_t n = 0;
    for (const Device& d : devs_) n += d.keyboard ? 1 : 0;
    return n;
}

size_t EvdevInput::mouse_count() const {
    size_t n = 0;
    for (const Device& d : devs_) n += d.mouse ? 1 : 0;
    return n;
}

void EvdevInput::wait(int timeout_ms) {
    maybe_rescan();
    std::vector<pollfd> pfds;
    pfds.reserve(devs_.size());
    for (const Device& d : devs_) pfds.push_back(pollfd{d.fd, POLLIN, 0});
    // With no devices this is just a sleep.
    ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout_ms);
}

void EvdevInput::poll(std::vector<InputEvent>& out) {
    maybe_rescan();
    for (size_t i = 0; i < devs_.size();) {
        bool dead = false;
        for (;;) {
            struct input_event evs[64];
            const ssize_t n = ::read(devs_[i].fd, evs, sizeof(evs));
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN) dead = true;  // ENODEV: unplugged
                break;
            }
            if (n == 0) {
                dead = true;
                break;
            }
            const size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
            for (size_t k = 0; k < count; ++k) translate(evs[k], devs_[i].pend, out);
        }
        if (dead) {
            drop_device(i);
        } else {
            ++i;
        }
    }
}

}  // namespace qmconsole
