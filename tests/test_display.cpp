// tests/test_display.cpp
//
// The display layer on the null backend: the colour-bar test pattern (what
// --test-pattern puts on a real screen) and the letterbox/pointer geometry.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "display_drm.hpp"

using namespace qmconsole;

static int failures = 0;

static void expect(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures = 1;
}

struct Ppm {
    int w = 0, h = 0;
    std::vector<unsigned char> px;
    bool load(const char* path) {
        std::FILE* f = std::fopen(path, "rb");
        if (!f) return false;
        int maxv = 0;
        const bool ok = std::fscanf(f, "P6 %d %d %d", &w, &h, &maxv) == 3 && std::fgetc(f) == '\n';
        if (ok) {
            px.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3);
            if (std::fread(px.data(), 1, px.size(), f) != px.size()) px.clear();
        }
        std::fclose(f);
        return ok && !px.empty();
    }
    unsigned rgb(int x, int y) const {
        const size_t o = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 3;
        return (static_cast<unsigned>(px[o]) << 16) | (static_cast<unsigned>(px[o + 1]) << 8) | px[o + 2];
    }
};

int main() {
    const char* path = "/tmp/qmconsole_test_display.ppm";

    std::printf("== test pattern ==\n");
    {
        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = 700;
        opt.null_height = 400;
        opt.dump_path = path;
        DrmDisplay d;
        std::string err;
        expect(d.init(opt, &err), "null display initialises");
        d.show_test_pattern();
        d.quit();

        Ppm img;
        expect(img.load(path) && img.w == 700 && img.h == 400, "dump is 700x400");
        if (!img.px.empty()) {
            // 700 px / 7 bars = 100 px each: white, yellow, cyan, green, magenta, red, blue.
            expect(img.rgb(50, 200) == 0xFFFFFF, "bar 1 white");
            expect(img.rgb(150, 200) == 0xFFFF00, "bar 2 yellow");
            expect(img.rgb(250, 200) == 0x00FFFF, "bar 3 cyan");
            expect(img.rgb(350, 200) == 0x00FF00, "bar 4 green");
            expect(img.rgb(450, 200) == 0xFF00FF, "bar 5 magenta");
            expect(img.rgb(550, 200) == 0xFF0000, "bar 6 red");
            expect(img.rgb(650, 200) == 0x0000FF, "bar 7 blue");
            expect(img.rgb(0, 200) == 0x808080 && img.rgb(699, 200) == 0x808080 &&
                       img.rgb(350, 0) == 0x808080 && img.rgb(350, 399) == 0x808080,
                   "grey border on all four edges");
        }
    }

    std::printf("== letterbox geometry ==\n");
    {
        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = 1280;
        opt.null_height = 800;
        opt.scale_mode = 0;  // fit
        DrmDisplay d;
        std::string err;
        d.init(opt, &err);
        d.set_framebuffer(640, 480);  // 4:3 into 16:10 -> 1066x800, bars left and right
        int gx = 0, gy = 0;
        expect(!d.window_to_guest(10, 400, gx, gy), "left bar is outside the guest");
        expect(d.window_to_guest(640, 400, gx, gy) && gx >= 318 && gx <= 322 && gy >= 239 && gy <= 240,
               "centre maps to the guest centre");
        // The pointer mapping must reach the guest's own corners exactly, when
        // scaling up as here (640x480 -> 1066x800) and down.
        expect(d.window_to_guest(107, 0, gx, gy) && gx == 0 && gy == 0, "first guest-area pixel is (0,0)");
        expect(d.window_to_guest(107 + 1065, 799, gx, gy) && gx == 639 && gy == 479,
               "last guest-area pixel is exactly (639,479)");
        int x = 5, y = 900;
        d.clamp_pointer(x, y);
        expect(x >= 100 && x < 1280 && y == 799, "pointer is clamped into the guest area");
        d.quit();
    }

    std::printf("== 1:1 viewport and edge panning ==\n");
    {
        // A guest image where every pixel encodes its own coordinates, so a
        // screen pixel tells exactly which guest pixel it shows.
        auto enc = [](int x, int y) -> uint32_t {
            return 0xFF000000u | (static_cast<uint32_t>(x & 255) << 16) |
                   (static_cast<uint32_t>(y & 255) << 8) |
                   static_cast<uint32_t>(((x >> 8) & 15) | (((y >> 8) & 15) << 4));
        };
        auto feed_guest = [&](DrmDisplay& d, int w, int h) {
            d.set_framebuffer(w, h);
            std::vector<uint32_t> px(static_cast<size_t>(w) * static_cast<size_t>(h));
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) px[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = enc(x, y);
            Update u;
            u.x = 0; u.y = 0; u.w = w; u.h = h;
            d.present_region(u, px);
        };

        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = 800;
        opt.null_height = 600;
        opt.scale_mode = 2;  // 1:1
        opt.dump_path = path;
        DrmDisplay d;
        std::string err;
        d.init(opt, &err);
        feed_guest(d, 1280, 800);  // bigger than the 800x600 screen

        int gx = 0, gy = 0;
        expect(d.view_x() == 0 && d.view_y() == 0, "starts at the guest's top-left");
        expect(d.window_to_guest(799, 599, gx, gy) && gx == 799 && gy == 599,
               "bottom-right of the screen is guest (799,599)");

        int px = 400, py = 300;
        d.move_pointer(px, py, 100, 0);
        expect(px == 500 && d.view_x() == 0, "moving inside the screen does not pan");
        d.move_pointer(px, py, 500, 0);  // 1000: 201 px past the right edge (799)
        expect(px == 799 && d.view_x() == 201 && d.view_y() == 0,
               "pushing past the right edge pans right by the overshoot");
        expect(d.window_to_guest(px, py, gx, gy) && gx == 201 + 799,
               "the guest pointer follows the pan");
        d.move_pointer(px, py, 5000, 0);
        expect(d.view_x() == 480, "panning stops at the guest's right edge (1280-800)");
        d.move_pointer(px, py, 100, 0);
        expect(d.view_x() == 480 && px == 799, "pushing further does nothing");
        d.move_pointer(px, py, 0, 5000);
        expect(d.view_y() == 200, "panning down stops at the bottom (800-600)");
        expect(d.commit_view(), "the pans are repainted once, in a batch");
        expect(!d.commit_view(), "nothing to repaint the second time");
        d.move_pointer(px, py, -5000, -5000);
        expect(d.view_x() == 0 && d.view_y() == 0 && px == 0 && py == 0,
               "pushing past the top-left returns to the origin");
        d.commit_view();
        d.move_pointer(px, py, 799, 599);
        d.move_pointer(px, py, 480, 200);  // bottom-right corner: pan to the far corner
        d.commit_view();
        d.quit();

        Ppm img;
        expect(img.load(path) && img.w == 800 && img.h == 600, "dump is 800x600");
        if (!img.px.empty()) {
            auto shows = [&](int sx, int sy, int gxx, int gyy) {
                return img.rgb(sx, sy) == (enc(gxx, gyy) & 0xFFFFFFu);
            };
            expect(shows(0, 0, 480, 200) && shows(799, 599, 1279, 799) && shows(123, 456, 603, 656),
                   "after panning to the corner each screen pixel shows the right guest pixel");
        }
    }
    {
        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = 800;
        opt.null_height = 600;
        opt.scale_mode = 2;
        DrmDisplay d;
        std::string err;
        d.init(opt, &err);
        d.set_framebuffer(640, 480);  // smaller than the screen: centred, black border
        int gx = 0, gy = 0;
        expect(!d.window_to_guest(79, 300, gx, gy) && d.window_to_guest(80, 300, gx, gy) &&
                   gx == 0 && gy == 240,
               "a smaller guest is centred (80 px left/right, 60 px top/bottom)");
        expect(!d.window_to_guest(400, 59, gx, gy) && d.window_to_guest(400, 60, gx, gy) && gy == 0,
               "and vertically too");
        int px = 400, py = 300;
        d.move_pointer(px, py, 5000, 5000);
        expect(px == 719 && py == 539 && d.view_x() == 0 && d.view_y() == 0 && !d.commit_view(),
               "the pointer stays inside the guest; there is nothing to pan");

        d.set_framebuffer(1280, 400);  // wider than the screen, shorter than it
        expect(d.window_to_guest(0, 99, gx, gy) == false && d.window_to_guest(0, 100, gx, gy) && gy == 0,
               "mixed: centred vertically (100 px bars)");
        px = 400; py = 300;
        d.move_pointer(px, py, 2000, 2000);
        expect(d.view_x() == 480 && d.view_y() == 0, "mixed: pans horizontally only");
        d.quit();
    }
    {
        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = 800;
        opt.null_height = 600;
        opt.scale_mode = 0;  // fit
        DrmDisplay d;
        std::string err;
        d.init(opt, &err);
        d.set_framebuffer(1280, 800);
        expect(!d.pan(50, 50) && d.view_x() == 0, "fit mode never pans");
        d.quit();
    }

    std::printf("== dimmed (disconnected) look ==\n");
    {
        DisplayOptions opt;
        opt.backend = DisplayOptions::Backend::Null;
        opt.null_width = 64;
        opt.null_height = 48;
        opt.scale_mode = 2;
        opt.dump_path = path;
        DrmDisplay d;
        std::string err;
        d.init(opt, &err);
        d.set_framebuffer(64, 48);
        std::vector<uint32_t> px(64 * 48, 0xFFC8A064u);  // R=200 G=160 B=100
        Update u;
        u.x = 0; u.y = 0; u.w = 64; u.h = 48;
        d.present_region(u, px);
        d.set_dimmed(true);
        expect(d.dimmed(), "dimmed state is reported");
        d.quit();
        Ppm dim;
        expect(dim.load(path) && dim.rgb(10, 10) == 0x322819u, "a quarter of the brightness: (200,160,100) -> (50,40,25)");

        // And back: the retained image comes back at full brightness, with
        // no loss, and updates that arrive while dimmed are dimmed too.
        DrmDisplay e;
        e.init(opt, &err);
        e.set_framebuffer(64, 48);
        e.present_region(u, px);
        e.set_dimmed(true);
        std::vector<uint32_t> white(4, 0xFFFFFFFFu);
        Update w;
        w.x = 0; w.y = 0; w.w = 2; w.h = 2;
        e.present_region(w, white);
        e.set_dimmed(false);
        e.quit();
        Ppm back;
        expect(back.load(path) && back.rgb(10, 10) == 0xC8A064u && back.rgb(0, 0) == 0xFFFFFFu,
               "undimming restores full brightness, including updates made while dimmed");
    }

    std::printf("\n%s\n", failures ? "FAIL" : "PASS");
    return failures;
}
