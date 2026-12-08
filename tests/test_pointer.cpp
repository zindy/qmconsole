// tests/test_pointer.cpp
//
// PointerRouter: how host mouse movement becomes RFB pointer messages, for an
// absolute guest (tablet) and a relative one (plain mouse), including the
// case that motivated it: the guest cursor getting stuck short of an edge.
#include <cstdio>
#include <string>
#include <vector>

#include "display_drm.hpp"
#include "input_evdev.hpp"
#include "pointer_router.hpp"

using namespace qmconsole;

static int failures = 0;

static void expect(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures = 1;
}

struct Msg {
    unsigned mask, x, y;
};

struct Rig {
    DrmDisplay display;
    std::vector<Msg> sent;
    PointerRouter router;

    Rig(int screen_w, int screen_h, int mode, int guest_w, int guest_h)
        : router(display, [this](uint8_t m, uint16_t x, uint16_t y) { sent.push_back({m, x, y}); }) {
        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = screen_w;
        opt.null_height = screen_h;
        opt.scale_mode = mode;
        std::string err;
        display.init(opt, &err);
        display.set_framebuffer(guest_w, guest_h);
        router.center();
    }

    void move(int dx, int dy) {
        InputEvent e;
        e.type = InputEvent::Type::Motion;
        e.dx = dx;
        e.dy = dy;
        router.handle(e);
    }
    void button(uint8_t b, bool down) {
        InputEvent e;
        e.type = InputEvent::Type::Button;
        e.button = b;
        e.down = down;
        router.handle(e);
    }
    void wheel(int dy) {
        InputEvent e;
        e.type = InputEvent::Type::Wheel;
        e.dy = dy;
        router.handle(e);
    }
};

int main() {
    std::printf("== absolute guest (tablet) ==\n");
    {
        // 1920x1080 guest fitted to a 1280x800 screen: scaled down by 1.5, with
        // bars top and bottom. The corners of the guest must be reachable.
        Rig r(1280, 800, 0, 1920, 1080);
        r.move(5000, 5000);
        expect(!r.sent.empty() && r.sent.back().x == 1919 && r.sent.back().y == 1079,
               "bottom-right of the screen is exactly the guest's last pixel (1919,1079)");
        r.move(-9000, -9000);
        expect(r.sent.back().x == 0 && r.sent.back().y == 0, "top-left is exactly (0,0)");
        const size_t n = r.sent.size();
        r.move(-10, -10);
        expect(r.sent.size() == n, "no message when the guest position does not change");
        r.move(300, 0);
        expect(r.sent.size() == n + 1 && r.sent.back().x > 0, "movement is reported as a position");
    }
    {
        Rig r(1280, 800, 1, 640, 480);  // fill: scaled UP, stretched
        r.move(5000, 5000);
        expect(r.sent.back().x == 639 && r.sent.back().y == 479, "fill mode: far corner is (639,479)");
    }
    {
        Rig r(800, 600, 0, 1280, 800);
        r.button(0x01, true);
        expect(r.sent.back().mask == 0x01, "left button down carries the mask");
        r.button(0x01, false);
        expect(r.sent.back().mask == 0x00, "and release clears it");
        r.wheel(1);
        const size_t n = r.sent.size();
        expect(n >= 2 && r.sent[n - 2].mask == 0x08 && r.sent[n - 1].mask == 0x00,
               "wheel up is button 4 (0x08), pressed then released");
        r.wheel(-1);
        const size_t m = r.sent.size();
        expect(r.sent[m - 2].mask == 0x10 && r.sent[m - 1].mask == 0x00,
               "wheel down is button 5 (0x10), pressed then released");
    }

    std::printf("== relative guest (plain mouse) ==\n");
    {
        Rig r(1280, 800, 0, 1920, 1080);
        r.router.set_relative(true);
        r.move(5, -3);
        expect(r.sent.size() == 1 && r.sent[0].x == 0x7FFF + 5 && r.sent[0].y == 0x7FFF - 3,
               "movement is sent as 0x7FFF + delta");

        // The bug: with acceleration the guest cursor lags our tracked pointer.
        // Pushing into the edge must keep forwarding the movement, so the guest
        // cursor is driven all the way into ITS edge, not left short of it.
        r.sent.clear();
        r.move(5000, 5000);  // the tracked pointer is now pinned at the corner
        const size_t before = r.sent.size();
        for (int i = 0; i < 50; ++i) r.move(7, 7);
        bool all = r.sent.size() == before + 50;
        for (size_t i = before; i < r.sent.size(); ++i) {
            all = all && r.sent[i].x == 0x7FFF + 7 && r.sent[i].y == 0x7FFF + 7;
        }
        expect(all, "movement keeps being forwarded while the tracked pointer sits at the edge");

        r.sent.clear();
        r.move(100000, -100000);
        expect(r.sent.back().x == 0xFFFE && r.sent.back().y == 0x0000,
               "huge deltas are clamped to what fits in the message");

        r.sent.clear();
        r.button(0x04, true);
        expect(r.sent.back().mask == 0x04 && r.sent.back().x == 0x7FFF && r.sent.back().y == 0x7FFF,
               "a button press sends no movement (centre value)");
        r.button(0x04, false);
        r.wheel(1);
        const size_t n = r.sent.size();
        expect(r.sent[n - 2].mask == 0x08 && r.sent[n - 2].x == 0x7FFF && r.sent[n - 1].mask == 0,
               "wheel in relative mode also sends the centre value");
    }

    std::printf("== switching ==\n");
    {
        Rig r(800, 600, 0, 800, 600);
        r.move(10, 10);
        const size_t n = r.sent.size();
        r.router.set_relative(true);
        r.router.set_relative(false);
        r.move(0, 0);  // same screen position as before
        expect(r.sent.size() == n + 1, "after returning to absolute the position is sent again");
    }

    std::printf("== panning still works with a relative guest ==\n");
    {
        // 1:1, guest bigger than the screen: the tracked pointer drives panning
        // even though the messages are raw movement.
        Rig r(800, 600, 2, 1280, 800);
        r.router.set_relative(true);
        r.move(399, 0);  // from the centre (400) to the right edge (799)
        expect(r.display.view_x() == 0, "reaching the edge does not pan yet");
        r.move(100, 0);
        expect(r.display.view_x() == 100, "pushing past the edge pans the viewport");
        expect(r.sent.back().x == 0x7FFF + 100, "while the guest still receives the raw movement");
    }

    std::printf("\n%s\n", failures ? "FAIL" : "PASS");
    return failures;
}
