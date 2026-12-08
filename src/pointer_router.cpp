// src/pointer_router.cpp
#include "pointer_router.hpp"

#include <algorithm>

namespace qmconsole {

PointerRouter::PointerRouter(DrmDisplay& display, SendFn send)
    : display_(display), send_(std::move(send)) {}

void PointerRouter::set_relative(bool relative) {
    if (relative == relative_) return;
    relative_ = relative;
    // After a switch to absolute, the next movement must be sent even if it
    // lands on the coordinates last sent (they meant something else then).
    last_gx_ = last_gy_ = -1;
}

void PointerRouter::center() {
    px_ = display_.win_width() / 2;
    py_ = display_.win_height() / 2;
    display_.clamp_pointer(px_, py_);
    last_gx_ = last_gy_ = -1;
}

void PointerRouter::send_position() {
    int gx = 0, gy = 0;
    if (!display_.window_to_guest(px_, py_, gx, gy)) return;
    last_gx_ = gx;
    last_gy_ = gy;
    send_(buttons_, static_cast<uint16_t>(gx), static_cast<uint16_t>(gy));
}

void PointerRouter::send_relative(int dx, int dy) {
    const int lim = kRelativeCentre;  // keep centre + delta inside 16 bits
    dx = std::clamp(dx, -lim, lim);
    dy = std::clamp(dy, -lim, lim);
    send_(buttons_, static_cast<uint16_t>(kRelativeCentre + dx),
          static_cast<uint16_t>(kRelativeCentre + dy));
}

void PointerRouter::handle(const InputEvent& ev) {
    switch (ev.type) {
        case InputEvent::Type::Motion: {
            // Always track: it clamps to the screen and pans a 1:1 viewport
            // when the pointer is pushed past the edge.
            display_.move_pointer(px_, py_, ev.dx, ev.dy);
            if (relative_) {
                send_relative(ev.dx, ev.dy);  // the raw movement, edge or not
            } else {
                int gx = 0, gy = 0;
                if (display_.window_to_guest(px_, py_, gx, gy) &&
                    (gx != last_gx_ || gy != last_gy_)) {
                    send_position();
                }
            }
            break;
        }

        case InputEvent::Type::Button:
            buttons_ = ev.down ? static_cast<uint8_t>(buttons_ | ev.button)
                               : static_cast<uint8_t>(buttons_ & ~ev.button);
            if (relative_) {
                send_relative(0, 0);
            } else {
                send_position();
            }
            break;

        case InputEvent::Type::Wheel: {
            // RFB buttons 4 and 5 are mask bits 3 and 4: press, then release.
            const uint8_t wheel = ev.dy > 0 ? 0x08 : 0x10;
            const uint8_t held = buttons_;
            buttons_ = static_cast<uint8_t>(held | wheel);
            if (relative_) {
                send_relative(0, 0);
            } else {
                send_position();
            }
            buttons_ = held;
            if (relative_) {
                send_relative(0, 0);
            } else {
                send_position();
            }
            break;
        }

        default:
            break;
    }
}

}  // namespace qmconsole
