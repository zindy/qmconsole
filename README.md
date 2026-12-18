# qmconsole

**A tiny, dependency-free console for Proxmox VMs: shows a guest on the host's own monitor, with its own keyboard and mouse, straight over KMS/DRM. No X, no desktop, no SDL, one static binary.**

Plug a monitor, keyboard and mouse into your Proxmox host, log in on the text console, and run:

```
qmconsole 101
```

The screen turns into VM 101's display. Press **Right-Ctrl + F12** and you are back at the shell.

## Why

Proxmox's built-in console lives in the web UI, which is no help when the host is the only machine in the room, or when the network is the thing you are fixing. The usual local options (an X server plus a browser, or a VNC viewer) mean installing a desktop on your hypervisor. qmconsole keeps the host minimal: it speaks to the local `qm vncproxy` and draws directly onto the display, using nothing but the Linux kernel's own interfaces.

## Features

- **One static binary** (about 1.3 MB). No runtime dependencies: no SDL, libdrm, Mesa, X11 or udev. Build it anywhere, copy it to the host.
- **Draws directly via KMS/DRM** with a dumb buffer and raw ioctls, and notifies the driver of every repaint (`DIRTYFB`), so it also works on shadow-buffer drivers, such as the ASPEED `ast` driver found on many server boards, which only refresh the screen when told a buffer changed.
- **Keyboard and mouse from evdev**, grabbed exclusively so keystrokes meant for the guest don't also reach the host's login prompt. **Hot-plug works**: connect a keyboard or mouse after starting and it is picked up within a couple of seconds.
- **Three scaling modes**:
  - `fit`: scaled to fit, keeping the aspect ratio (letterboxed).
  - `fill`: stretched to the whole screen.
  - `native` (alias `1:1`): pixel for pixel. A guest larger than the screen is shown through a viewport that **pans when you push the mouse past the screen edge**; a smaller guest is **centred with a black border**.
- **Pointer that stays in sync with the guest.** qmconsole asks QEMU what kind of pointing device the guest has and adapts: with a USB tablet (absolute) it sends exact positions, so the guest's edges and corners are reachable at any scale; with a plain mouse (relative) it forwards the raw movement, so the guest cursor can't be left stranded short of an edge by the guest's pointer acceleration.
- **Authenticates to `qm vncproxy` by itself** with a random, one-shot, per-session ticket. Nothing to configure, nothing stored, nothing logged.
- **Never touches the VM configuration.** It only runs `qm vncproxy <vmid>` and speaks RFB to it.
- **Kiosk mode** (`--kiosk`) for a screen that should just show the VM: no way out from the keyboard, and it reconnects by itself whenever the VM reboots, stops or comes back.
- **Restores the host console on exit**: the previous video mode and the VT state come back, including after Ctrl-C or `kill`.
- **Tested without hardware**: a stub proxy, an in-memory display and synthetic input events cover the protocol, authentication, rendering, scaling, panning and keymap (see [Testing](#testing)).

## How it works

```
 local monitor  <--  KMS/DRM dumb buffer  <--  qmconsole  <--  socketpair  <--  qm vncproxy <vmid>  <--  QEMU VNC
 keyboard/mouse -->  evdev (/dev/input)   -->  (RFB 3.8 client)                       (local, no network)
```

qmconsole starts `qm vncproxy` as a child process connected over a socketpair, completes the RFB handshake (including VNC authentication with a ticket it generates and passes in `LC_PVE_TICKET`), decodes the screen updates, and paints them into a buffer on the display. Input events from `/dev/input/event*` are translated to RFB key and pointer messages.

## Requirements

**To run**
- A Proxmox VE host (it needs the `qm` command) with a monitor attached, and a Linux KMS/DRM driver for it (any ordinary graphics driver).
- **root**, from the local text console (a normal login on a VT). It needs DRM master, `/dev/input` and `/dev/tty0`, and it will not work while an X or Wayland session owns the display.
- A keyboard, and for pointer control a **relative** mouse (see [Limitations](#limitations)).

**To build**
- `g++` with C++17, static `libc` and `libstdc++`, and the Linux kernel headers. On Debian/Proxmox: `apt install build-essential` (already includes everything).

There is no other dependency.

**Tested on** a Proxmox VE host whose display is an ASPEED BMC graphics adapter (`ast` driver), with a 1280x800 guest, a USB keyboard, and a USB mouse plugged in after start. Other graphics drivers should work, since only generic KMS/DRM interfaces are used, but have not been tried yet; reports are welcome.

## Build and install

```
make
make install            # installs to /usr/local/bin (PREFIX=... to change)
```

The result is a fully static executable. Build it on any x86-64 Linux machine and copy `qmconsole` to the Proxmox host; it does not depend on the host's libraries.

## Usage

```
qmconsole [options] <vmid>
```

```
qmconsole 101                  # fit the VM's screen to the monitor
qmconsole -s 1:1 101           # pixel for pixel, pan with the mouse at the edges
qmconsole -s fill 101          # stretch to the whole screen
qmconsole -v --test-pattern 101   # diagnostics, see Troubleshooting
```

### Controls

| Action | Result |
| --- | --- |
| **Right-Ctrl + F12** | Detach: restores the console and exits |
| Mouse past the screen edge (`native` mode, guest larger than the screen) | Pans the viewport |
| Everything else | Goes to the guest |

Keys are sent as the US-layout keysym of the physical key, with Shift and Caps Lock applied to letters (QEMU's VNC server expects the keysym of the character that should appear), so the guest's own keyboard layout decides the rest. Left-Ctrl + F12 and F12 alone go to the guest.

Holding a key repeats it. Nothing repeats on the guest side over VNC, so the host kernel's autorepeat is forwarded as repeated key-downs (as QEMU expects), and the delay and rate follow the host's keyboard repeat settings. Modifier and lock keys (Shift, Ctrl, Alt, Super, Caps/Num/Scroll Lock) don't repeat.

### Options

| Option | Meaning |
| --- | --- |
| `-s, --scale MODE` | `fit` (default), `fill`, or `native` / `1:1` |
| `--qm PATH` | `qm` binary to run (default: `qm` from `PATH`) |
| `--kiosk` | Never leave: the escape chord is passed to the guest, and a lost connection is retried (see [Kiosk mode](#kiosk-mode)) |
| `--retry-max SEC` | Kiosk: longest wait between reconnect attempts (default 15) |
| `--device PATH` | DRM device, e.g. `/dev/dri/card1` (default: first card with a connected output) |
| `-v, --verbose` | Trace the handshake, the chosen display mode, input devices, and a summary of what the guest sent |
| `--test-pattern` | Show colour bars for 2 s before the guest, to check the display path independently of the VM |
| `--display null[:WxH]` | Render to memory instead of the screen (for tests; never touches the display or input devices) |
| `--dump FILE` | With `--display null`: write the final screen as a PPM |
| `-f`, `-w`, `--refresh`, `--cursor`, `--no-cursor` | Accepted for compatibility, no effect (always fullscreen; the guest draws its own cursor) |
| `-h`, `-V` | Help, version |

## Kiosk mode

```
qmconsole --kiosk 101
```

For a monitor that should always show the VM, such as a console on a rack or a workshop screen.

- **No way out from the keyboard.** Right-Ctrl + F12 is not intercepted: it goes to the guest like any other keys, so applications there can use it. The keyboard stays grabbed for as long as qmconsole runs.
- **It never quits because of the VM.** If the connection ends for any reason (the VM reboots, is stopped, crashes, or the proxy exits), qmconsole keeps the last picture on screen **dimmed** as a wordless "disconnected" sign and reconnects: first after 1 s, then with a doubling delay up to `--retry-max` (15 s by default). When the VM answers, the picture returns at full brightness. The same retrying applies if the VM isn't running yet when qmconsole starts (the screen stays black until it is).
- **It stops on a signal.** From another login (for example over SSH) use `kill -TERM $(pidof qmconsole)`, or stop the service that runs it. The console is then restored as usual. Without such a way in, a kiosk can only be left by power-cycling the host, so make sure you can reach the machine another way before starting one.
- **Messages go to stderr**, which you can't see on the screen it has taken over. When running it from a service or a script, send them somewhere you can read, for example `qmconsole --kiosk 101 2>>/var/log/qmconsole.log` (add `-v` for more detail). Every lost connection and failed attempt is logged there with its reason.

## Troubleshooting

Run with `-v` first. It prints the display that was set up, the input devices found, and, on exit, how many updates arrived and how much of the guest image was non-black.

- **Black screen.** On shadow-buffer drivers like `ast` this is what you get if the driver is never told about repaints; qmconsole does that automatically (look for `DIRTYFB accepted` in the `-v` output), so a black screen on another driver is worth reporting. Run `qmconsole -v --test-pattern <vmid>`. If you see the colour bars, the display path works and the log's summary line tells you whether the guest sent black pixels. If you don't, include the `display:` and `vt:` lines when reporting it.
- **Guest cursor stops short of the screen edge, or drifts from where you expect.** This happens with a guest that has a plain (relative) mouse, because the guest accelerates the movement it is sent. qmconsole detects that and sends raw movement (`-v` prints `guest pointer: relative`), which keeps the cursor from sticking. For the most exact result give the VM a tablet pointer: in the Proxmox web UI, VM → Options → *Use tablet for pointer* (the `tablet` option, on by default). With a tablet, positions are absolute and the guest cursor sits exactly where it should.
- **The picture is dimmed** (kiosk mode). The connection to the VM was lost and qmconsole is retrying; look at the log for the reason (VM stopped, proxy exited, or `qm` failing).
- **`no mouse found`.** Only relative pointing devices (mice, trackballs) are handled. Touchpads, tablets and touchscreens are ignored.
- **`could not attach to vm`.** The error just above it comes from `qm` itself: usually the VM isn't running, or the command is not being run on the Proxmox node that hosts it.
- **`not DRM master`** or SETCRTC errors: something else owns the display (an X/Wayland session, or another program), or you aren't root.
- **Console left in a strange state** after a hard kill (`kill -9`, a crash): switch virtual terminals (Ctrl-Alt-F2, then back) or run `reset`. Normal exits, Ctrl-C and `kill` restore everything.

## Security notes

- qmconsole runs as root and holds the keyboard exclusively while attached. Use it on a console you trust; Right-Ctrl + F12 always releases it.
- The ticket is 8 random characters, generated per session from the kernel's random source, handed to `qm vncproxy` in its environment, and used to answer the VNC challenge. It never appears in logs or on disk. VNC authentication uses DES, which is weak, but here it only runs over a private socketpair to a local process.
- The program never reads or writes Proxmox configuration files.

## Limitations

- RFB 3.8 only, and only the **Raw**, **CopyRect** and **DesktopSize** encodings. That is plenty on a local socket, but it means no compression.
- Relative mice only. No clipboard, audio, USB redirection or multi-monitor guests.
- No local cursor is drawn; the guest's own cursor is what you see. With a relative (mouse-type) guest pointer the guest cursor's position is whatever the guest's acceleration makes it, so 1:1 edge panning, which follows qmconsole's own idea of where the pointer is, can drift slightly from it. A tablet pointer in the VM (the Proxmox default) avoids this.
- Single buffer: very fast redraws can show tearing.
- The keyboard is grabbed while attached, so its Caps Lock light normally doesn't follow the key; qmconsole tracks Caps Lock itself (starting from the light's state when it attaches).
- Developed for x86-64 Linux. Other architectures should build, since it only uses Linux UAPI headers, but are untested.

## Testing

```
make test
```

runs, without any graphics hardware or Proxmox install:

- `tests/test_input`: the keymap, Shift/Caps Lock handling and key repeat (checked against a model of QEMU's lock-key logic), escape chord, mouse buttons, wheel and motion batching, driven by synthetic kernel input events.
- `tests/test_vnc_auth`: DES and the VNC authentication response against published test vectors and values from OpenSSL.
- `tests/test_display`: the colour-bar pattern, letterbox mapping, the 1:1 viewport, panning and centring, and the dimmed look.
- `tests/test_pointer`: the pointer logic for absolute and relative guests: exact guest corners at any scale, raw movement forwarded while pinned at the screen edge, buttons, wheel, and switching between modes.
- `tests/run_session_test.sh`: the real binary against a stub `qm vncproxy` (`tests/stub_qm_vncproxy.py`) that behaves like the real one, including requiring the ticket and VNC authentication. Checks the handshake, kiosk mode (reconnecting after a proxy death and while the VM is down, and that normal mode still exits), the guest pointer type announcement, Raw and CopyRect rendering pixel for pixel (including overlapping copies), scaling modes, authentication failure, a proxy that dies early, and that the binary is fully static.

The stub's authentication check uses an independent DES implementation (python-cryptography, or the `openssl` command) so the client isn't checked against itself. `make debug` builds with AddressSanitizer and UBSan.

## Source layout

| File | Purpose |
| --- | --- |
| `src/main.cpp` | Command line, main loop, signal handling |
| `src/rfb_transport.*` | Child process, RFB 3.8 client, screen update decoding |
| `src/vnc_auth.*` | VNC authentication (DES) |
| `src/display_drm.*` | KMS/DRM output, scaling, 1:1 viewport and panning |
| `src/input_evdev.*` | Keyboard and mouse from `/dev/input`, keymap |
| `src/pointer_router.*` | Host mouse to RFB pointer messages (absolute or relative guest) |
| `tests/` | Unit tests, stub proxy, session test |

## License

Add a `LICENSE` file of your choice.
