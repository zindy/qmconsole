// tests/test_input.cpp
//
// Feeds synthetic kernel input_events through EvdevInput::translate(), so the
// keymap, modifier handling, escape chord, wheel bits and motion batching are
// checked without a keyboard, a mouse or /dev/input.
#include <cstdio>
#include <cstring>
#include <vector>

#include <linux/input.h>

#include "input_evdev.hpp"

using namespace qmconsole;

static int failures = 0;

#define EXPECT(cond, what)                                              \
    do {                                                                \
        if (cond) {                                                     \
            std::printf("  ok   %s\n", what);                           \
        } else {                                                        \
            std::printf("  FAIL %s  (%s:%d)\n", what, __FILE__, __LINE__); \
            failures = 1;                                               \
        }                                                               \
    } while (0)

static input_event ev(unsigned type, unsigned code, int value) {
    input_event e;
    std::memset(&e, 0, sizeof(e));
    e.type = static_cast<__u16>(type);
    e.code = static_cast<__u16>(code);
    e.value = value;
    return e;
}

struct Rig {
    EvdevInput in;
    PendingMotion pend;
    std::vector<InputEvent> out;
    void feed(unsigned type, unsigned code, int value) {
        in.translate(ev(type, code, value), pend, out);
    }
    void key(unsigned code, int value) { feed(EV_KEY, code, value); }
    void syn() { feed(EV_SYN, SYN_REPORT, 0); }
};

int main() {
    std::printf("== keymap ==\n");
    EXPECT(keysym_for_keycode(KEY_A) == 'a', "KEY_A -> a");
    EXPECT(keysym_for_keycode(KEY_0) == '0', "KEY_0 -> 0");
    EXPECT(keysym_for_keycode(KEY_ENTER) == 0xff0d, "Enter -> Return (0xff0d, not 0x0d)");
    EXPECT(keysym_for_keycode(KEY_ESC) == 0xff1b, "Esc -> Escape (0xff1b, not 0x1b)");
    EXPECT(keysym_for_keycode(KEY_LEFTSHIFT) == 0xffe1, "Left Shift -> Shift_L");
    EXPECT(keysym_for_keycode(KEY_RIGHTCTRL) == 0xffe4, "Right Ctrl -> Control_R");
    EXPECT(keysym_for_keycode(KEY_LEFTALT) == 0xffe9, "Left Alt -> Alt_L");
    EXPECT(keysym_for_keycode(KEY_LEFTMETA) == 0xffeb, "Left Meta -> Super_L");
    EXPECT(keysym_for_keycode(KEY_F1) == 0xffbe, "F1");
    EXPECT(keysym_for_keycode(KEY_F12) == 0xffc9, "F12");
    EXPECT(keysym_for_keycode(KEY_F13) == 0xffca, "F13");
    EXPECT(keysym_for_keycode(KEY_KP0) == 0xffb0 && keysym_for_keycode(KEY_KP9) == 0xffb9,
           "keypad digits");
    EXPECT(keysym_for_keycode(KEY_UP) == 0xff52 && keysym_for_keycode(KEY_PAGEDOWN) == 0xff56,
           "navigation keys");
    EXPECT(keysym_for_keycode(KEY_DELETE) == 0xffff, "Delete");
    EXPECT(keysym_for_keycode(KEY_102ND) == '<', "ISO extra key -> less");
    EXPECT(keysym_for_keycode(KEY_VOLUMEUP) == 0, "unmapped key -> 0");

    std::printf("== keys ==\n");
    {
        Rig r;
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_A, 1);
        r.key(KEY_A, 2);  // autorepeat must be dropped
        r.key(KEY_A, 0);
        r.key(KEY_LEFTSHIFT, 0);
        EXPECT(r.out.size() == 4, "press/release pairs only, autorepeat dropped");
        EXPECT(r.out.size() == 4 && r.out[0].keysym == 0xffe1 && r.out[0].down &&
                   r.out[1].keysym == 'a' && r.out[1].down && !r.out[2].down &&
                   r.out[3].keysym == 0xffe1 && !r.out[3].down,
               "Shift+A order and states");
    }
    {
        Rig r;
        r.key(KEY_ENTER, 0);  // the Enter that started us is released after the grab
        EXPECT(r.out.empty(), "release of a key never seen down is not forwarded");
    }

    std::printf("== escape chord ==\n");
    {
        Rig r;
        r.key(KEY_RIGHTCTRL, 1);
        r.key(KEY_F12, 1);
        EXPECT(r.out.size() == 2 && r.out[1].type == InputEvent::Type::Detach,
               "Right-Ctrl + F12 detaches");
    }
    {
        Rig r;
        r.key(KEY_LEFTCTRL, 1);
        r.key(KEY_F12, 1);
        EXPECT(r.out.size() == 2 && r.out[1].type == InputEvent::Type::Key &&
                   r.out[1].keysym == 0xffc9,
               "Left-Ctrl + F12 goes to the guest");
    }
    {
        Rig r;
        r.key(KEY_F12, 1);
        EXPECT(r.out.size() == 1 && r.out[0].type == InputEvent::Type::Key,
               "F12 alone goes to the guest");
    }

    std::printf("== mouse ==\n");
    {
        Rig r;
        r.feed(EV_REL, REL_X, 3);
        r.feed(EV_REL, REL_Y, -2);
        EXPECT(r.out.empty(), "motion is held until SYN_REPORT");
        r.feed(EV_REL, REL_X, 2);
        r.syn();
        EXPECT(r.out.size() == 1 && r.out[0].type == InputEvent::Type::Motion &&
                   r.out[0].dx == 5 && r.out[0].dy == -2,
               "REL_X/REL_Y batched into one Motion (5,-2)");
        r.syn();
        EXPECT(r.out.size() == 1, "an empty SYN_REPORT emits nothing");
    }
    {
        Rig r;
        r.key(BTN_LEFT, 1);
        r.key(BTN_RIGHT, 1);
        r.key(BTN_MIDDLE, 1);
        r.key(BTN_RIGHT, 0);
        EXPECT(r.out.size() == 4 && r.out[0].button == 0x01 && r.out[1].button == 0x04 &&
                   r.out[2].button == 0x02 && r.out[3].button == 0x04 && !r.out[3].down,
               "button bits: left 1, middle 2, right 4");
    }
    {
        Rig r;
        r.feed(EV_REL, REL_WHEEL, 1);
        r.feed(EV_REL, REL_WHEEL, -2);
        EXPECT(r.out.size() == 3 && r.out[0].dy == 1 && r.out[1].dy == -1 && r.out[2].dy == -1,
               "wheel: +1 up, one event per notch down");
    }
    {
        Rig r;
        r.feed(EV_REL, REL_X, 7);
        r.feed(EV_SYN, SYN_DROPPED, 0);
        r.syn();
        EXPECT(r.out.empty(), "SYN_DROPPED discards the partial motion sum");
    }

    std::printf("\n%s\n", failures ? "FAIL" : "PASS");
    return failures;
}
