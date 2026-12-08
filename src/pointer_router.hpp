// src/pointer_router.hpp
//
// Turns the host mouse (relative motion, buttons, wheel) into RFB pointer
// messages for the guest, in whichever way the guest's pointing device needs:
//
//   absolute guest (USB tablet): the message carries where the pointer is on
//     the guest screen. The host pointer is tracked here, clamped to the
//     screen, and mapped to guest coordinates; at the screen edge the guest
//     pointer is exactly at the guest's edge.
//
//   relative guest (plain mouse): the guest only understands movement, and
//     applies its own pointer acceleration to it, so its cursor does not stay
//     where any viewer thinks it is. The raw movement is therefore forwarded
//     untouched, including movement "past" the edge that the tracked host
//     pointer has already stopped at. That keeps pushing the cursor into the
//     guest's own edge, so the two cannot get stuck apart.
//
// The tracked host pointer is still maintained in relative mode: it drives the
// 1:1 viewport's edge panning.
#pragma once

#include <cstdint>
#include <functional>

#include "display_drm.hpp"
#include "input_evdev.hpp"

namespace qmconsole {

class PointerRouter {
public:
    // send(button_mask, x, y): an RFB PointerEvent.
    using SendFn = std::function<void(uint8_t, uint16_t, uint16_t)>;

    PointerRouter(DrmDisplay& display, SendFn send);

    // Whether the guest has a relative pointer (see RfbTransport::pointer_mode).
    void set_relative(bool relative);
    bool relative() const { return relative_; }

    // Puts the tracked host pointer in the middle of the screen.
    void center();

    // Handles Motion, Button and Wheel events; anything else is ignored.
    void handle(const InputEvent& ev);

    // The centre value of a relative pointer message: QEMU subtracts it from
    // x and y to recover the movement.
    static constexpr uint16_t kRelativeCentre = 0x7FFF;

private:
    void send_position();                 // absolute: where we are now
    void send_relative(int dx, int dy);   // relative: movement only

    DrmDisplay& display_;
    SendFn send_;
    bool relative_ = false;
    uint8_t buttons_ = 0;
    int px_ = 0, py_ = 0;                 // tracked host pointer, screen coordinates
    int last_gx_ = -1, last_gy_ = -1;     // last guest position sent (absolute)
};

}  // namespace qmconsole
