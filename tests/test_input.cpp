// tests/test_input.cpp
//
// Feeds synthetic kernel input_events through EvdevInput::translate(), so the
// keymap, modifier handling, escape chord, wheel bits and motion batching are
// checked without a keyboard, a mouse or /dev/input.
#include <cstdio>
#include <cstring>
#include <string>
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
        r.key(KEY_A, 0);
        r.key(KEY_LEFTSHIFT, 0);
        EXPECT(r.out.size() == 4, "a press and a release are one event each");
        EXPECT(r.out.size() == 4 && r.out[0].keysym == 0xffe1 && r.out[0].down &&
                   r.out[1].keysym == 'A' && r.out[1].down && !r.out[2].down &&
                   r.out[3].keysym == 0xffe1 && !r.out[3].down,
               "Shift+A order and states (sends the uppercase keysym 'A')");
    }
    {
        Rig r;
        r.key(KEY_ENTER, 0);  // the Enter that started us is released after the grab
        EXPECT(r.out.empty(), "release of a key never seen down is not forwarded");
    }

    std::printf("== letters follow Shift and Caps Lock ==\n");
    // QEMU compares a letter keysym's case with the Shift state and presses
    // Caps Lock itself on a mismatch, so we must send the case that should appear.
    {
        Rig r;
        r.key(KEY_A, 1);
        r.key(KEY_A, 0);
        EXPECT(r.out.size() == 2 && r.out[0].keysym == 'a' && r.out[1].keysym == 'a',
               "plain A -> a");
    }
    {
        Rig r;
        r.key(KEY_RIGHTSHIFT, 1);
        r.key(KEY_Z, 1);
        r.key(KEY_Z, 0);
        r.key(KEY_RIGHTSHIFT, 0);
        EXPECT(r.out.size() == 4 && r.out[1].keysym == 'Z' && r.out[2].keysym == 'Z',
               "Right-Shift + Z -> Z, and its release is Z too");
    }
    {
        Rig r;  // Shift released BEFORE the letter: the letter must still release as 'A'
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_A, 1);
        r.key(KEY_LEFTSHIFT, 0);
        r.key(KEY_A, 0);
        EXPECT(r.out.size() == 4 && r.out[1].keysym == 'A' && r.out[3].keysym == 'A' &&
                   !r.out[3].down,
               "releasing Shift first does not leave the letter stuck down");
    }
    {
        Rig r;
        r.key(KEY_CAPSLOCK, 1);
        r.key(KEY_CAPSLOCK, 0);
        EXPECT(r.out.size() == 2 && r.out[0].keysym == 0xffe5 && r.out[0].down && !r.out[1].down,
               "Caps Lock itself is still forwarded to the guest");
        r.out.clear();
        r.key(KEY_A, 1);
        r.key(KEY_A, 0);
        EXPECT(r.out[0].keysym == 'A', "Caps Lock on: A -> A");
        r.out.clear();
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_A, 1);
        r.key(KEY_A, 0);
        r.key(KEY_LEFTSHIFT, 0);
        EXPECT(r.out[1].keysym == 'a', "Caps Lock on + Shift: A -> a");
        r.out.clear();
        r.key(KEY_CAPSLOCK, 1);
        r.key(KEY_CAPSLOCK, 0);
        r.out.clear();
        r.key(KEY_A, 1);
        EXPECT(r.out.size() == 1 && r.out[0].keysym == 'a', "Caps Lock toggled off again: A -> a");
    }
    {
        Rig r;
        r.in.set_caps_lock(true);  // as seeded from the keyboard's Caps Lock light
        r.key(KEY_Q, 1);
        EXPECT(r.out.size() == 1 && r.out[0].keysym == 'Q', "a lit Caps Lock LED at start is honoured");
    }
    {
        Rig r;  // only letters change; Shift + digit / punctuation stay as they were
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_1, 1);
        r.key(KEY_COMMA, 1);
        r.key(KEY_SPACE, 1);
        EXPECT(r.out.size() == 4 && r.out[1].keysym == '1' && r.out[2].keysym == ',' &&
                   r.out[3].keysym == ' ',
               "digits, punctuation and space are unchanged");
    }
    {
        Rig r;
        r.key(KEY_CAPSLOCK, 1);  // Caps on: digits still unaffected
        r.key(KEY_5, 1);
        EXPECT(r.out[1].keysym == '5', "Caps Lock does not touch digits");
    }

    std::printf("== key repeat ==\n");
    // Nothing repeats on the guest side over VNC: QEMU forwards a key-down on
    // an already-pressed key as typematic repeat, so the kernel's autorepeat
    // must become further key-downs (and no key-up until the real release).
    {
        Rig r;
        r.key(KEY_A, 1);
        r.key(KEY_A, 2);
        r.key(KEY_A, 2);
        r.key(KEY_A, 0);
        EXPECT(r.out.size() == 4 && r.out[1].down && r.out[2].down && !r.out[3].down &&
                   r.out[1].keysym == 'a' && r.out[2].keysym == 'a',
               "held key: press, repeated key-downs, then a single release");
    }
    {
        Rig r;  // Shift let go while the letter is still held: the repeat stays 'A'
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_A, 1);
        r.key(KEY_LEFTSHIFT, 0);
        r.key(KEY_A, 2);
        r.key(KEY_A, 0);
        EXPECT(r.out.size() == 5 && r.out[3].keysym == 'A' && r.out[3].down &&
                   r.out[4].keysym == 'A' && !r.out[4].down,
               "repeat and release keep the keysym the key was pressed with");
    }
    {
        Rig r;
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_LEFTSHIFT, 2);
        r.key(KEY_RIGHTCTRL, 1);
        r.key(KEY_RIGHTCTRL, 2);
        r.key(KEY_LEFTALT, 1);
        r.key(KEY_LEFTALT, 2);
        r.key(KEY_LEFTMETA, 1);
        r.key(KEY_LEFTMETA, 2);
        EXPECT(r.out.size() == 4, "modifiers are not repeated");
    }
    {
        Rig r;  // QEMU toggles Caps Lock on every key-down, so it must not repeat
        r.key(KEY_CAPSLOCK, 1);
        r.key(KEY_CAPSLOCK, 2);
        r.key(KEY_CAPSLOCK, 2);
        r.key(KEY_CAPSLOCK, 0);
        r.key(KEY_NUMLOCK, 1);
        r.key(KEY_NUMLOCK, 2);
        r.key(KEY_NUMLOCK, 0);
        EXPECT(r.out.size() == 4 && r.in.caps_lock(),
               "Caps/Num Lock are not repeated, and Caps Lock toggles once");
    }
    {
        Rig r;  // e.g. the Enter that launched us: we never saw it go down
        r.key(KEY_ENTER, 2);
        EXPECT(r.out.empty(), "a repeat for a key we did not see go down is dropped");
    }
    {
        Rig r;
        r.key(BTN_LEFT, 2);
        r.feed(EV_REL, REL_X, 1);
        r.feed(EV_REL, REL_WHEEL, 0);
        EXPECT(r.out.empty(), "no repeat for mouse buttons");
    }

    std::printf("== end to end against a model of QEMU's lock-key sync ==\n");
    // Mirrors do_key_event() in QEMU's ui/vnc.c: for a letter keysym, if the
    // keysym's case disagrees with Shift (when Caps Lock is off) or agrees with
    // it (when Caps Lock is on), QEMU presses Caps Lock itself first. What the
    // guest then types is Shift XOR Caps Lock.
    struct QemuModel {
        bool shift = false, caps = false;  // the guest's modifier state
        std::string typed;
        void key(uint32_t sym, bool down) {
            if (sym == 0xffe1 || sym == 0xffe2) { shift = down; return; }
            if (sym == 0xffe5) { if (down) caps = !caps; return; }
            if (!down || !((sym >= 'a' && sym <= 'z') || (sym >= 'A' && sym <= 'Z'))) return;
            const bool uppercase = sym >= 'A' && sym <= 'Z';
            if (caps) {
                if (uppercase == shift) caps = false;
            } else {
                if (uppercase != shift) caps = true;
            }
            const char base = static_cast<char>((sym | 0x20));  // the lower-case letter
            typed += (shift != caps) ? static_cast<char>(base - 32) : base;
        }
        void run(const std::vector<InputEvent>& evs) {
            for (const InputEvent& e : evs)
                if (e.type == InputEvent::Type::Key) key(e.keysym, e.down);
        }
    };
    auto type_shift_a = [](Rig& r) {  // hold Shift, press and release A
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_A, 1);
        r.key(KEY_A, 0);
        r.key(KEY_LEFTSHIFT, 0);
    };
    {
        Rig r;
        type_shift_a(r);
        QemuModel q;
        q.run(r.out);
        EXPECT(q.typed == "A", "Shift+A types 'A' in the guest");
    }
    {
        // The original bug, for the record: the bare key's keysym with Shift held.
        QemuModel q;
        q.key(0xffe1, true);
        q.key('a', true);
        EXPECT(q.typed == "a", "(model check) bare 'a' with Shift held really would type 'a'");
    }
    {
        Rig r;
        r.key(KEY_CAPSLOCK, 1);
        r.key(KEY_CAPSLOCK, 0);
        r.key(KEY_A, 1);
        r.key(KEY_A, 0);
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_B, 1);
        r.key(KEY_B, 0);
        r.key(KEY_LEFTSHIFT, 0);
        r.key(KEY_C, 1);
        r.key(KEY_C, 0);
        QemuModel q;
        q.run(r.out);
        EXPECT(q.typed == "AbC", "with Caps Lock on: a -> A, Shift+b -> b, c -> C");
    }
    {
        // The guest's Caps Lock was toggled elsewhere and we do not know: QEMU
        // repairs it, because our keysym says which case is wanted.
        Rig r;
        type_shift_a(r);
        r.key(KEY_D, 1);
        r.key(KEY_D, 0);
        QemuModel q;
        q.caps = true;  // guest disagrees with us
        q.run(r.out);
        EXPECT(q.typed == "Ad", "a guest with Caps Lock already on still types what was meant");
    }

    {
        // A held key through the QEMU model: every key-down types a character.
        Rig r;
        r.key(KEY_LEFTSHIFT, 1);
        r.key(KEY_H, 1);
        r.key(KEY_H, 2);
        r.key(KEY_H, 2);
        r.key(KEY_H, 2);
        r.key(KEY_H, 0);
        r.key(KEY_LEFTSHIFT, 0);
        QemuModel q;
        q.run(r.out);
        EXPECT(q.typed == "HHHH", "holding Shift+H types HHHH (1 press + 3 repeats)");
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

    std::printf("== escape chord off (kiosk) ==\n");
    {
        Rig r;
        r.in.set_escape_chord(false);
        r.key(KEY_RIGHTCTRL, 1);
        r.key(KEY_F12, 1);
        r.key(KEY_F12, 0);
        r.key(KEY_RIGHTCTRL, 0);
        bool detach = false;
        for (const InputEvent& e : r.out) detach = detach || e.type == InputEvent::Type::Detach;
        EXPECT(!detach, "Right-Ctrl + F12 no longer detaches");
        EXPECT(r.out.size() == 4 && r.out[0].keysym == 0xffe4 && r.out[1].keysym == 0xffc9 &&
                   r.out[1].down && !r.out[2].down && r.out[3].keysym == 0xffe4 && !r.out[3].down,
               "it goes to the guest as Control_R, F12, F12 up, Control_R up");
        r.out.clear();
        r.in.set_escape_chord(true);
        r.key(KEY_RIGHTCTRL, 1);
        r.key(KEY_F12, 1);
        EXPECT(r.out.back().type == InputEvent::Type::Detach, "and switching it back on restores Detach");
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
