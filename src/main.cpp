// src/main.cpp
//
// qmconsole <vmid> - local console for a Proxmox VM without touching the
// guest configuration.
//
//   qm vncproxy <vmid>  streams raw RFB for a running VM on stdin/stdout.
//   This binary spawns it over a socketpair, decodes Raw/CopyRect updates and
//   paints them straight onto the KMS/DRM display (raw ioctls, no libraries),
//   reading the keyboard and mouse from evdev, so the host TTY turns into a
//   console and the binary can be linked fully static. No Proxmox VM
//   configuration is ever read or written; the only thing this binary does is
//   exec the local proxy and speak RFB.
//
// Escape chord: Right-Ctrl + F12 detaches and reaps the child.

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <getopt.h>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#include "display_drm.hpp"
#include "input_evdev.hpp"
#include "pointer_router.hpp"
#include "rfb_transport.hpp"

namespace {

// ---------------------------------------------------------------- signals ---

volatile sig_atomic_t g_signal = 0;

extern "C" void on_signal(int sig) { g_signal = sig; }

void install_signal_handlers() {
    // SIGPIPE must not kill us: a proxy that dies mid-session has to surface as
    // a write error we can report, not as a silent termination.
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGHUP, on_signal);
    // SIGCHLD is deliberately left alone so RfbTransport::reap_child() can
    // collect the real exit status instead of the kernel auto-reaping it.
}

// ------------------------------------------------------------------- state ---

// Everything the I/O thread is allowed to touch. The callbacks fire on the
// proxy thread, so display work is deferred to the main loop.
struct AppState {
    std::mutex mu;
    bool geometry_pending = false;
    int geom_w = 0, geom_h = 0;
    bool proxy_gone = false;
    int raw_status = 0;
};

void logf(bool verbose, const char* fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[qmconsole] ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    va_end(ap);
}

int parse_scale(const char* s, int& out) {
    if (!s) return 0;
    if (!std::strcmp(s, "fit") || !std::strcmp(s, "letterbox")) {
        out = 0;
        return 1;
    }
    if (!std::strcmp(s, "fill") || !std::strcmp(s, "stretch")) {
        out = 1;
        return 1;
    }
    if (!std::strcmp(s, "native") || !std::strcmp(s, "1:1")) {
        out = 2;
        return 1;
    }
    return 0;
}

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s [options] <vmid>\n"
                 "\n"
                 "Local console for a Proxmox VM via `qm vncproxy`; the guest\n"
                 "configuration is never modified.\n"
                 "\n"
                 "options:\n"
                 "  -f, --fullscreen     accepted for compatibility (always fullscreen)\n"
                 "  -w, --windowed       accepted for compatibility (ignored)\n"
                 "  -s, --scale MODE     fit (letterbox, default) | fill | native (alias 1:1)\n"
                 "                       native shows the guest pixel for pixel: a larger guest is\n"
                 "                       panned by pushing the mouse past the screen edge, a smaller\n"
                 "                       one is centred with a black border\n"
                 "      --qm PATH        qm binary to exec (default: qm)\n"
                 "      --device PATH    DRM node (default: first card with a connected output)\n"
                 "      --refresh HZ     accepted for compatibility (ignored)\n"
                 "      --cursor         accepted for compatibility (the guest draws its cursor)\n"
                 "      --no-cursor      (default)\n"
                 "      --display WHAT   drm (default) | null[:WxH]  null renders to memory, for\n"
                 "                       tests; it never touches the screen or the input devices\n"
                 "      --dump FILE      with --display null: write the final screen as a PPM\n"
                 "      --test-pattern   show colour bars for 2 s before the guest (proves the\n"
                 "                       display path works, independent of the VM)\n"
                 "      --query          print the local display's size and, if a <vmid> is given, the\n"
                 "                       size of that VM's console; does not take over the screen\n"
                 "      --kiosk          never leave: the escape chord goes to the guest, and when\n"
                 "                       the connection to the VM ends (reboot, stop, proxy exit)\n"
                 "                       the last picture stays, dimmed, while it reconnects.\n"
                 "                       Stop it with SIGTERM or SIGINT from another login.\n"
                 "      --retry-max SEC  kiosk: longest wait between reconnect attempts (default 15)\n"
                 "  -v, --verbose        trace handshake and child lifecycle\n"
                 "  -h, --help           this text\n"
                 "  -V, --version        version\n"
                 "\n"
                 "Escape chord: Right-Ctrl+F12 detaches and reaps the proxy.\n",
                 prog);
}

}  // namespace

int main(int argc, char** argv) {
    using namespace qmconsole;

    const char* prog = "qmconsole";
    DisplayOptions dopt;
    TransportOptions topt;
    long vmid = 0;
    bool show_cursor = false;
    bool test_pattern = false;
    bool kiosk = false;
    bool query = false;
    bool have_vmid = true;
    int retry_max_ms = 15000;
    topt.handshake_timeout_ms = 15000;

    static const option long_opts[] = {
        {"fullscreen", no_argument, nullptr, 'f'},
        {"windowed", no_argument, nullptr, 'w'},
        {"scale", required_argument, nullptr, 's'},
        {"qm", required_argument, nullptr, 1},
        {"refresh", required_argument, nullptr, 2},
        {"cursor", no_argument, nullptr, 3},
        {"no-cursor", no_argument, nullptr, 4},
        {"device", required_argument, nullptr, 5},
        {"display", required_argument, nullptr, 6},
        {"dump", required_argument, nullptr, 7},
        {"test-pattern", no_argument, nullptr, 8},
        {"kiosk", no_argument, nullptr, 9},
        {"query", no_argument, nullptr, 11},
        {"retry-max", required_argument, nullptr, 10},
        {"verbose", no_argument, nullptr, 'v'},
        {"help", no_argument, nullptr, 'h'},
        {"version", no_argument, nullptr, 'V'},
        {nullptr, 0, nullptr, 0},
    };

    int c;
    while ((c = getopt_long(argc, argv, "fw:s:vVh", long_opts, nullptr)) != -1) {
        switch (c) {
            case 'f':
            case 'w':
                break;  // there is no window system: always fullscreen
            case 's':
                if (!parse_scale(optarg, dopt.scale_mode)) {
                    std::fprintf(stderr, "%s: unknown scale mode '%s'\n", prog,
                                 optarg ? optarg : "");
                    return 2;
                }
                break;
            case 1:
                topt.qm_path = optarg ? optarg : "qm";
                break;
            case 2:
                break;  // --refresh: accepted and ignored
            case 3:
                show_cursor = true;
                break;
            case 4:
                show_cursor = false;
                break;
            case 5:
                dopt.device = optarg;
                break;
            case 6:
                if (!std::strcmp(optarg, "drm")) {
                    dopt.backend = DisplayOptions::Backend::Drm;
                } else if (!std::strncmp(optarg, "null", 4)) {
                    dopt.backend = DisplayOptions::Backend::Null;
                    if (optarg[4] == ':') {
                        int w = 0, h = 0;
                        if (std::sscanf(optarg + 5, "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0) {
                            std::fprintf(stderr, "%s: bad null display size '%s'\n", prog,
                                         optarg + 5);
                            return 2;
                        }
                        dopt.null_width = w;
                        dopt.null_height = h;
                    } else if (optarg[4] != '\0') {
                        std::fprintf(stderr, "%s: unknown display '%s'\n", prog, optarg);
                        return 2;
                    }
                } else {
                    std::fprintf(stderr, "%s: unknown display '%s'\n", prog, optarg);
                    return 2;
                }
                break;
            case 7:
                dopt.dump_path = optarg;
                break;
            case 8:
                test_pattern = true;
                break;
            case 9:
                kiosk = true;
                break;
            case 11:
                query = true;
                break;
            case 10:
                retry_max_ms = std::atoi(optarg) * 1000;
                if (retry_max_ms < 1000) retry_max_ms = 1000;
                break;
            case 'v':
                topt.verbose = true;
                break;
            case 'V':
                std::printf("qmconsole 1.0\n");
                return 0;
            case 'h':
                print_usage(prog);
                return 0;
            default:
                print_usage(prog);
                return 2;
        }
    }

    const char* vmid_arg = nullptr;
    if (optind < argc) {
        vmid_arg = argv[optind++];
    } else if (query) {
        have_vmid = false;  // --query on its own: just the local display
    } else {
        std::fprintf(stderr, "%s: missing <vmid>\n", prog);
        print_usage(prog);
        return 2;
    }
    if (optind < argc) {
        std::fprintf(stderr, "%s: unexpected argument '%s'\n", prog, argv[optind]);
        return 2;
    }
    if (have_vmid) {
        if (vmid_arg[0] == '\0') {
            std::fprintf(stderr, "%s: empty <vmid>\n", prog);
            return 2;
        }
        for (const char* p = vmid_arg; *p; ++p) {
            if (*p < '0' || *p > '9') {
                std::fprintf(stderr, "%s: <vmid> must be numeric, got '%s'\n", prog,
                             vmid_arg);
                return 2;
            }
        }
        errno = 0;
        const long parsed = std::strtol(vmid_arg, nullptr, 10);
        if (errno != 0 || parsed <= 0 || parsed > 2147483647L) {
            std::fprintf(stderr, "%s: <vmid> out of range: '%s'\n", prog, vmid_arg);
            return 2;
        }
        vmid = parsed;
    }
    install_signal_handlers();
    dopt.cursor_visible = show_cursor;

    AppState state;
    std::unique_ptr<RfbTransport> rfb_owner;
    RfbTransport* rfb = nullptr;  // the current session; null while a kiosk is disconnected
    DrmDisplay display;
    EvdevInput input;

    // The proxy I/O thread only records geometry and liveness here. Every
    // display call stays on the main thread.
    auto on_framebuffer = [&](const FramebufferInfo& fi) {
        if (!fi.valid()) return;
        std::lock_guard<std::mutex> lk(state.mu);
        state.geometry_pending = true;
        state.geom_w = fi.width;
        state.geom_h = fi.height;
    };
    auto on_resize = [&](int w, int h) {
        if (w <= 0 || h <= 0) return;
        std::lock_guard<std::mutex> lk(state.mu);
        state.geometry_pending = true;
        state.geom_w = w;
        state.geom_h = h;
    };
    auto on_close = [&](int raw_status) {
        std::lock_guard<std::mutex> lk(state.mu);
        state.proxy_gone = true;
        state.raw_status = raw_status;
    };

    std::string err;

    // Starts a brand-new proxy session (a fresh transport each time, so nothing
    // of a dead one can leak into the next) and waits for its handshake. On
    // success `rfb` points at it.
    auto connect_session = [&](std::string* why) -> bool {
        auto t = std::make_unique<RfbTransport>();
        {
            std::lock_guard<std::mutex> lk(state.mu);
            state.proxy_gone = false;
            state.raw_status = 0;
            state.geometry_pending = false;
        }
        if (!t->start(vmid, topt, on_framebuffer, on_resize, on_close, why)) return false;
        logf(topt.verbose, "attached to vm %ld via `qm vncproxy` (pid %d)", vmid,
             t->child_pid());

        FramebufferInfo fi;
        std::vector<uint32_t> px;
        const int budget_ms = topt.handshake_timeout_ms + 2000;
        for (int waited = 0; waited < budget_ms && g_signal == 0 && t->running() &&
                             !t->snapshot(fi, px);
             waited += 10) {
            usleep(10 * 1000);
        }
        if (g_signal != 0 || !t->snapshot(fi, px)) {
            *why = "could not attach to vm " + std::to_string(vmid) +
                   " (see the message above)";
            t->stop();
            for (int i = 0; i < 50 && !t->reap_child(); ++i) usleep(10 * 1000);
            return false;
        }
        rfb_owner = std::move(t);
        rfb = rfb_owner.get();
        return true;
    };

    // --query: report sizes and leave; nothing is taken over.
    if (query) {
        int rc = 0;
        int disp_w = 0, disp_h = 0;  // the output qmconsole would use

        auto mode_str = [](const OutputMode& m) {
            char b[40];
            std::snprintf(b, sizeof(b), "%dx%d@%dHz", m.width, m.height, m.refresh);
            return std::string(b);
        };

        if (dopt.backend == DisplayOptions::Backend::Null) {
            disp_w = dopt.null_width;
            disp_h = dopt.null_height;
            std::printf("local display: null display %dx%d\n", disp_w, disp_h);
        } else {
            std::vector<CardInfo> cards;
            std::string qerr;
            if (!DrmDisplay::query_outputs(dopt.device, &cards, &qerr)) {
                std::fprintf(stderr, "%s: local display: %s\n", prog, qerr.c_str());
                if (!have_vmid) return 1;
                rc = 1;
            } else {
                for (const CardInfo& card : cards) {
                    std::printf("local display %s:\n", card.path.c_str());
                    for (const OutputInfo& out : card.outputs) {
                        std::printf("  %s: %s", out.connector.c_str(),
                                    out.connected ? "connected" : "not connected");
                        if (out.connected && !out.modes.empty()) {
                            const OutputMode* pref = &out.modes[0];
                            for (const OutputMode& m : out.modes) {
                                if (m.preferred) {
                                    pref = &m;
                                    break;
                                }
                            }
                            std::printf(", preferred %s", mode_str(*pref).c_str());
                            if (out.has_current) {
                                std::printf(", showing %s", mode_str(out.current).c_str());
                            }
                            std::printf(", %zu mode%s", out.modes.size(),
                                        out.modes.size() == 1 ? "" : "s");
                        }
                        if (out.selected) std::printf("   <- qmconsole would use this");
                        std::printf("\n");
                        if (topt.verbose && out.connected) {
                            std::printf("      modes:");
                            for (const OutputMode& m : out.modes) {
                                std::printf(" %s", mode_str(m).c_str());
                            }
                            std::printf("\n");
                        }
                        if (out.selected) {
                            disp_w = out.used.width;
                            disp_h = out.used.height;
                        }
                    }
                }
            }
        }

        if (have_vmid) {
            std::string why;
            if (!connect_session(&why)) {
                std::fprintf(stderr, "%s: %s\n", prog, why.c_str());
                return 1;
            }
            const FramebufferInfo fi = rfb->info();
            std::printf("vm %ld console: %dx%d", vmid, fi.width, fi.height);
            if (!fi.name.empty()) std::printf("  (\"%s\")", fi.name.c_str());
            std::printf("\n");
            if (disp_w > 0 && disp_h > 0) {
                const char* how =
                    (fi.width == disp_w && fi.height == disp_h)
                        ? "the same size as the display: --scale native shows it 1:1, nothing "
                          "cropped or bordered"
                    : (fi.width <= disp_w && fi.height <= disp_h)
                        ? "smaller than the display: --scale native centres it with a black "
                          "border; fit and fill scale it up"
                    : (fi.width >= disp_w && fi.height >= disp_h)
                        ? "larger than the display: --scale native shows part of it and pans at "
                          "the screen edges; fit scales it down"
                        : "a different shape from the display: fit letterboxes it; native "
                          "centres one direction and pans the other";
                std::printf("  %s\n", how);
            }
            rfb->stop();
            for (int i = 0; i < 50 && !rfb->reap_child(); ++i) usleep(10 * 1000);
        }
        std::fflush(stdout);
        return rc;
    }

    // Take over the screen only once the proxy handshake has succeeded. A proxy
    // that fails to start (VM not running, bad credentials, qm missing) then
    // leaves its error on the text console and a non-zero exit status, rather
    // than a black flash and a silent exit 0. (A kiosk instead has to wait for
    // its VM, so it takes the screen first and retries below.)
    if (!kiosk) {
        std::string why;
        if (!connect_session(&why)) {
            if (g_signal == 0) std::fprintf(stderr, "%s: %s\n", prog, why.c_str());
            return 1;
        }
    }

    dopt.verbose = topt.verbose;
    if (!display.init(dopt, &err)) {
        std::fprintf(stderr, "%s: %s\n", prog, err.c_str());
        if (rfb) rfb->stop();
        return 1;
    }

    logf(topt.verbose, "display: %s", display.info().c_str());
    if (test_pattern) {
        // Independent of the guest: colour bars straight onto the screen.
        display.show_test_pattern();
        for (int i = 0; i < 200 && g_signal == 0; ++i) usleep(10 * 1000);
    }

    // The null display is for tests: never grab the machine's real keyboard
    // for it.
    const bool use_input = dopt.backend == DisplayOptions::Backend::Drm;
    if (use_input) {
        if (!input.init(topt.verbose, &err)) {
            std::fprintf(stderr, "%s: %s\n", prog, err.c_str());
            display.quit();
            if (rfb) rfb->stop();
            return 1;
        }
        // A kiosk has no way out from the keyboard: the chord is just keys.
        input.set_escape_chord(!kiosk);
        if (input.keyboard_count() == 0) {
            std::fprintf(stderr,
                         "%s: warning: no keyboard found under /dev/input (will pick one up "
                         "when it appears)\n",
                         prog);
        }
        if (input.mouse_count() == 0) {
            std::fprintf(stderr,
                         "%s: warning: no mouse found under /dev/input; only relative mice "
                         "are supported (tablets and touchscreens are ignored)\n",
                         prog);
        }
        logf(topt.verbose, "input: %zu keyboard(s), %zu mouse/mice", input.keyboard_count(),
             input.mouse_count());
    }

    // Host mouse -> RFB pointer messages, in the way the guest's pointing
    // device needs (absolute for a tablet, raw movement for a plain mouse).
    PointerRouter pointer(display, [&rfb](uint8_t mask, uint16_t x, uint16_t y) {
        if (rfb) rfb->send_pointer(mask, x, y);
    });
    pointer.center();
    int last_pointer_mode = -2;  // forces the first log line
    std::vector<InputEvent> events;

    // Paints the new session's picture straight away, so the console is never
    // left black (or dimmed) while the guest settles into its final mode.
    auto adopt_session = [&]() {
        FramebufferInfo fi;
        std::vector<uint32_t> pixels;
        if (rfb && rfb->snapshot(fi, pixels)) {
            display.set_framebuffer(fi.width, fi.height);
            const Update u{0, 0, fi.width, fi.height};
            display.present_region(u, pixels);
        } else {
            logf(topt.verbose, "no framebuffer yet at startup");
        }
        display.set_dimmed(false);
        last_pointer_mode = -2;  // the new guest announces its pointer type again
    };

    // Uploads whatever the I/O thread produced. One update per dirty rect;
    // pixels come straight out of the mirrored framebuffer.
    std::vector<uint32_t> rect;  // reused: a full 4K update is 33 MB
    auto paint_pending = [&]() -> bool {
        bool painted = false;
        Update u;
        while (rfb && rfb->take_update(u)) {
            if (u.empty()) continue;
            if (!rfb->copy_region(u.x, u.y, u.w, u.h, rect)) break;
            display.present_region(u, rect);
            painted = true;
        }
        return painted;
    };

    // A wait that stays responsive: input is read and thrown away (there is no
    // guest to give it to) and a signal ends the wait at once.
    auto pause_ms = [&](int ms) {
        for (int waited = 0; waited < ms && g_signal == 0; waited += 20) {
            if (use_input) {
                input.wait(20);
                events.clear();
                input.poll(events);
            } else {
                usleep(20 * 1000);
            }
        }
        events.clear();
    };

    // Kiosk: keeps trying until the VM answers. Waits 1 s, then doubles up to
    // --retry-max between attempts. Returns false only if a signal arrived.
    int retry_ms = 1000;
    auto kiosk_connect = [&](bool wait_first) -> bool {
        bool first = true;
        while (g_signal == 0) {
            if (!first || wait_first) {
                pause_ms(retry_ms);
                retry_ms = std::min(retry_ms * 2, retry_max_ms);
                if (g_signal != 0) break;
            }
            first = false;
            std::string why;
            if (connect_session(&why)) {
                retry_ms = 1000;
                adopt_session();
                return true;
            }
            if (g_signal != 0) break;
            std::fprintf(stderr, "%s: %s; retrying\n", prog, why.c_str());
        }
        return false;
    };

    if (kiosk) {
        display.invalidate();  // a black screen while the first connection is made
        kiosk_connect(false);
    } else {
        adopt_session();
    }

    while (!display.close_requested() && g_signal == 0) {
        // The guest tells us (and may change its mind, e.g. when a tablet
        // driver loads) whether its pointer is absolute or relative.
        if (rfb) {
            const int pm = rfb->pointer_mode();
            if (pm != last_pointer_mode) {
                last_pointer_mode = pm;
                pointer.set_relative(pm == 0);
                logf(topt.verbose, "guest pointer: %s",
                     pm == 1 ? "absolute (tablet): sending positions"
                             : pm == 0 ? "relative (mouse): sending raw movement"
                                       : "not reported: sending positions");
            }
        }

        events.clear();
        if (use_input) input.poll(events);
        for (const InputEvent& ev : events) {
            switch (ev.type) {
                case InputEvent::Type::Detach:
                    logf(topt.verbose, "escape chord: detaching");
                    display.request_close();
                    break;

                case InputEvent::Type::Key:
                    if (rfb) rfb->send_key(ev.keysym, ev.down);
                    break;

                case InputEvent::Type::Motion:
                case InputEvent::Type::Button:
                case InputEvent::Type::Wheel:
                    // In 1:1 mode, pushing past the screen edge pans the
                    // viewport (the repaint is batched after the loop).
                    pointer.handle(ev);
                    break;
            }
        }

        // Apply a guest resolution change (DesktopSize) if the proxy thread
        // announced one, then ask for a clean full repaint.
        bool geo_changed = false;
        {
            std::lock_guard<std::mutex> lk(state.mu);
            if (state.geometry_pending) {
                state.geometry_pending = false;
                geo_changed = (display.fb_width() != state.geom_w ||
                               display.fb_height() != state.geom_h);
                if (geo_changed) {
                    logf(topt.verbose, "guest resolution %dx%d", state.geom_w,
                         state.geom_h);
                    display.set_framebuffer(state.geom_w, state.geom_h);
                }
            }
        }
        if (geo_changed && rfb) rfb->request_full_update();

        bool painted = display.commit_view();  // a pan from the events above
        if (paint_pending()) painted = true;

        bool over = (rfb == nullptr) || !rfb->running();
        if (!over) {
            std::lock_guard<std::mutex> lk(state.mu);
            over = state.proxy_gone;
        }
        if (over) {
            paint_pending();  // the last frame the guest sent
            if (g_signal == 0 && rfb) {
                int raw_status = 0;
                {
                    std::lock_guard<std::mutex> lk(state.mu);
                    raw_status = state.raw_status;
                }
                for (int i = 0; i < 20 && !rfb->reap_child(); ++i) usleep(10 * 1000);
                if (raw_status != 0) {
                    std::fprintf(stderr, "%s: proxy died on signal %d\n", prog, raw_status);
                } else {
                    std::fprintf(stderr, "%s: proxy exited (status %d); guest stopped?\n",
                                 prog, rfb->exit_status());
                }
            }
            if (!kiosk || g_signal != 0) break;

            // Kiosk: keep the last picture, dimmed, and reconnect.
            std::fprintf(stderr, "%s: connection to vm %ld lost; reconnecting\n", prog, vmid);
            display.set_dimmed(true);
            if (rfb) {
                rfb->stop();
                for (int i = 0; i < 50 && !rfb->reap_child(); ++i) usleep(10 * 1000);
            }
            rfb = nullptr;
            rfb_owner.reset();
            retry_ms = 1000;
            kiosk_connect(true);
            continue;
        }

        if (topt.verbose && rfb) {
            // Every few seconds: is data still flowing? Distinguishes a stalled
            // session from a static (or black) guest screen.
            static auto last_beat = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            if (now - last_beat >= std::chrono::seconds(3)) {
                last_beat = now;
                const RfbTransport::SessionStats st = rfb->stats();
                logf(true, "alive: %llu updates so far, %llu frames painted",
                     static_cast<unsigned long long>(st.updates),
                     static_cast<unsigned long long>(display.frame_count()));
            }
        }

        // Idle pacing: sleep until input arrives or a few ms pass.
        if (!painted) {
            const int ms = topt.verbose ? 2 : 8;
            if (use_input) {
                input.wait(ms);
            } else {
                usleep(static_cast<useconds_t>(ms) * 1000);
            }
        }
    }

    // The loop can end (proxy EOF, signal) with updates already received but
    // not yet painted; show them so the last frame on screen is the guest's
    // last frame, not a stale one.
    paint_pending();

    if (topt.verbose && rfb) {
        // Tells "the guest sent black" apart from "we failed to paint": what
        // arrived, and how much of the mirrored guest image is not black.
        const RfbTransport::SessionStats st = rfb->stats();
        FramebufferInfo fi;
        std::vector<uint32_t> image;
        size_t lit = 0;
        if (rfb->snapshot(fi, image)) {
            for (uint32_t p : image) lit += (p & 0x00FFFFFFu) != 0 ? 1 : 0;
        }
        logf(true,
             "session summary: %llu updates, %llu rects (%llu raw = %llu px, %llu copy), %llu "
             "resizes; guest image %zu of %zu pixels non-black; %llu frames painted",
             static_cast<unsigned long long>(st.updates),
             static_cast<unsigned long long>(st.rects),
             static_cast<unsigned long long>(st.raw_rects),
             static_cast<unsigned long long>(st.raw_pixels),
             static_cast<unsigned long long>(st.copy_rects),
             static_cast<unsigned long long>(st.resizes), lit, image.size(),
             static_cast<unsigned long long>(display.frame_count()));
    }

    // Deterministic teardown: release the keyboard, then the display state so
    // the host console comes back on the TTY instead of staying blank, then
    // shut the proxy down.
    input.close_all();
    display.quit();
    if (rfb) {
        rfb->stop();
        for (int i = 0; i < 50 && !rfb->reap_child(); ++i) usleep(10 * 1000);
    }

    logf(topt.verbose, "detached from vm %ld", vmid);

    if (g_signal != 0) return 128 + static_cast<int>(g_signal);
    return 0;
}
