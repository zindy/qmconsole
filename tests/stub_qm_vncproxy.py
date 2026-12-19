#!/usr/bin/env python3
"""Test stub emulating `qm vncproxy <vmid>`.

`qm vncproxy` speaks raw RFB over the child's stdin/stdout, so a stub can
substitute for the real Proxmox stack entirely. Point qmconsole at it with
--qm ./tests/stub_qm_vncproxy.py to exercise the handshake, Raw + CopyRect
decoding and the key/pointer encoders without a running VM.

Every message the stub receives is appended to --log so a test harness can
assert on what the client actually put on the wire.
"""

import argparse
import os
import socket
import struct
import time
import sys

W, H = 640, 480
# QMSTUB_SIZE=WxH: a guest of another size (for benchmarking large screens).
if os.environ.get("QMSTUB_SIZE"):
    W, H = (int(v) for v in os.environ["QMSTUB_SIZE"].split("x"))
_bench_frame = None

logf = None
rect_limit = 0


def log(msg):
    if logf is not None:
        logf.write(msg + "\n")
        logf.flush()


def emit(data):
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()


def inp(n):
    """Read exactly n bytes; a short read means the client went away."""
    buf = b""
    while len(buf) < n:
        chunk = sys.stdin.buffer.read(n - len(buf))
        if not chunk:
            raise EOFError("proxy stdin closed after %d/%d bytes" % (len(buf), n))
        buf += chunk
    return buf


def u16(b, o=0):
    return struct.unpack_from(">H", b, o)[0]


def des_encrypt(key8, data):
    """DES-ECB with an independent implementation (python-cryptography, else the
    openssl CLI), so the client's own DES is not checked against itself.
    Returns None when neither is available."""
    try:
        import warnings
        warnings.simplefilter("ignore")
        from cryptography.hazmat.primitives.ciphers import Cipher, modes
        try:
            from cryptography.hazmat.decrepit.ciphers.algorithms import TripleDES
        except ImportError:
            from cryptography.hazmat.primitives.ciphers.algorithms import TripleDES
        enc = Cipher(TripleDES(key8 * 3), modes.ECB()).encryptor()  # K,K,K == single DES
        return enc.update(data) + enc.finalize()
    except Exception:
        pass
    try:
        import subprocess
        r = subprocess.run(["openssl", "enc", "-des-ecb", "-K", key8.hex(), "-nopad",
                            "-provider", "legacy", "-provider", "default"],
                           input=data, capture_output=True, timeout=10)
        if r.returncode == 0 and len(r.stdout) == len(data):
            return r.stdout
    except Exception:
        pass
    return None


def vnc_expected_response(password, challenge):
    # RFB VNC auth: key = first 8 password bytes, zero padded, each byte
    # bit-reversed; the 16-byte challenge is encrypted as two DES blocks.
    key = bytes(int("{:08b}".format(b)[::-1], 2) for b in (password + bytes(8))[:8])
    halves = [des_encrypt(key, challenge[:8]), des_encrypt(key, challenge[8:])]
    return None if None in halves else halves[0] + halves[1]


def handshake():
    # Real `qm vncproxy` insists on a ticket and exits before speaking RFB
    # without one. Behave the same, so a client that forgets it fails here too.
    ticket = os.environ.get("LC_PVE_TICKET")
    auth_none = os.environ.get("QMSTUB_AUTH") == "none"
    if ticket is None and not auth_none:
        sys.stderr.write("LC_PVE_TICKET not set, VNC proxy without password is forbidden\n")
        sys.stderr.flush()
        log("no_ticket")
        if logf is not None:
            logf.close()
        sys.exit(1)

    emit(b"RFB 003.008\n")                       # server version
    client_ver = inp(12)
    log("client_version:%r" % client_ver)

    if auth_none:
        # The None path, kept for coverage; real qm with a ticket never offers it.
        emit(struct.pack("BB", 1, 1))            # U8 count = 1, then type 1 = None
    else:
        log("ticket_len:%d" % len(ticket))       # never log the ticket itself
        emit(struct.pack("BB", 1, 2))            # U8 count = 1, then type 2 = VNC auth
    sec = inp(1)
    log("security_selected:%d" % sec[0])

    if not auth_none:
        challenge = os.urandom(16)
        emit(challenge)
        response = inp(16)
        # QMSTUB_WRONG_PASSWORD checks the rejection path with a real mismatch.
        password = ticket.encode()
        if os.environ.get("QMSTUB_WRONG_PASSWORD"):
            password = password[::-1] + b"!"
        expected = vnc_expected_response(password, challenge)
        if expected is None:
            log("auth:unverifiable")             # no DES available here; accept
            ok = True
        else:
            ok = (response == expected)
            log("auth:ok" if ok else "auth:fail")
        if not ok:
            reason = b"Authentication failed"
            emit(struct.pack(">I", 1) + struct.pack(">I", len(reason)) + reason)
            log("exit")
            if logf is not None:
                logf.close()
            sys.exit(1)

    emit(struct.pack(">I", 0))                   # SecurityResult: OK
    log("clientinit:%d" % inp(1)[0])             # ClientInit (shared flag) precedes ServerInit

    name = b"stub-vm"
    # ServerInit: w, h, then a 16-byte PixelFormat, then the desktop name.
    # Exactly 16 bytes, per the RFB PixelFormat layout: bpp, depth, bigendian,
    # true-flags, then the three colour maxima, the three shifts, and 3 pad.
    pf = struct.pack(">BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
    emit(struct.pack(">HH", W, H) + pf + struct.pack(">I", len(name)) + name)
    log("serverinit:%dx%d" % (W, H))


def send_raw():
    global _bench_frame
    if os.environ.get("QMSTUB_BENCH"):
        # Benchmark: build one frame once, then resend it as fast as asked.
        if _bench_frame is None:
            _bench_frame = (struct.pack(">BxH", 0, 1) + struct.pack(">HHHHI", 0, 0, W, H, 0)
                            + b"\xff\x80\x20\x00" * (W * H))
        emit(_bench_frame)
        return
    # 32bpp BGRX, little-endian -- the layout QEMU hands the local proxy.
    rows = []
    for y in range(H):
        row = bytearray()
        for x in range(W):
            # 32bpp BGRX, little-endian: 4 bytes per pixel, the last unused.
            if os.environ.get("QMSTUB_BLACK"):
                # A guest whose emulated display is blank (for instance a VM
                # with a passed-through GPU): every pixel zero.
                row += bytes(4)
                continue
            row += struct.pack("<BBBB", 255, 255 - (y * 255) // H,
                               (x * 255) // W, 0)
        rows.append(bytes(row))
    # FramebufferUpdate header: type 0, 1 pad byte, U16 number-of-rectangles.
    emit(struct.pack(">BxH", 0, 1))
    # Rectangle header is x:16 y:16 width:16 height:16 encoding:int32 (0 = Raw).
    emit(struct.pack(">HHHHI", 0, 0, W, H, 0))
    emit(b"".join(rows))


def send_copy_rect():
    # QMSTUB_COPY="dx,dy,w,h,sx,sy": copy the w*h rect at (sx,sy) to (dx,dy).
    # The default overlaps itself upwards; "0,8,160,120,0,0" overlaps downwards,
    # which is what scrolling produces and what a naive row copy corrupts.
    dx, dy, w, h, sx, sy = [int(v) for v in
                            os.environ.get("QMSTUB_COPY", "0,0,160,120,8,8").split(",")]
    emit(struct.pack(">BxH", 0, 1))              # FramebufferUpdate, 1 rect
    # encoding 1 = CopyRect; the payload carries only the source position.
    emit(struct.pack(">HHHHi", dx, dy, w, h, 1))
    emit(struct.pack(">HH", sx, sy))


def send_block():
    # QMSTUB_BLOCK="x,y,w,h": a partial Raw update, solid red, at that origin.
    # Partial rects at a non-zero origin are what real servers send for
    # dirty regions; a client that indexes them wrongly paints the wrong
    # pixels or reads past the end of the rect.
    x, y, w, h = [int(v) for v in os.environ["QMSTUB_BLOCK"].split(",")]
    emit(struct.pack(">BxH", 0, 1))
    emit(struct.pack(">HHHHI", x, y, w, h, 0))
    emit(struct.pack("<BBBB", 0, 0, 255, 0) * (w * h))  # B=0 G=0 R=255


def main():
    global logf, rect_limit
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument("--log", default=os.environ.get("QMSTUB_LOG"))
    # qmconsole forwards only the vmid to the proxy, so a harness cannot pass
    # test-only knobs on the command line; use the environment, like the log.
    ap.add_argument("vmid", nargs="?")
    args, _unknown = ap.parse_known_args()

    if args.log:
        # QMSTUB_APPEND: one log across several launches (a kiosk reconnecting).
        logf = open(args.log, "a" if os.environ.get("QMSTUB_APPEND") else "w")
    log("argv:%r" % sys.argv[1:])

    # Which launch is this? A kiosk starts a new proxy for every attempt, so the
    # stub keeps a counter in a file to behave differently across attempts:
    #   QMSTUB_FAIL_FIRST=k    the first k launches exit with an error at once
    #                          (like `qm` on a VM that is not running yet)
    #   QMSTUB_DIE_SESSION=s + QMSTUB_DIE_AFTER=m
    #                          launch s dies abruptly after sending m rectangles
    #                          (like a VM that reboots under the session)
    #   QMSTUB_HOLD_AFTER=h    after h rectangles, stop answering but stay connected
    global die_after, hold_after
    session = 0
    sfile = os.environ.get("QMSTUB_SESSION_FILE")
    if sfile:
        try:
            session = int(open(sfile).read().strip() or "0")
        except (OSError, ValueError):
            session = 0
        open(sfile, "w").write(str(session + 1))
    log("session:%d" % session)
    if session < int(os.environ.get("QMSTUB_FAIL_FIRST", "0")):
        sys.stderr.write("qm vncproxy: simulated failure (VM not running)\n")
        sys.stderr.flush()
        log("simulated_failure")
        sys.exit(1)
    die_after = hold_after = 0
    if session == int(os.environ.get("QMSTUB_DIE_SESSION", "-1")):
        die_after = int(os.environ.get("QMSTUB_DIE_AFTER", "0"))
    hold_after = int(os.environ.get("QMSTUB_HOLD_AFTER", "0"))

    rect_limit = int(os.environ.get("QMSTUB_RECTS", "0"))

    handshake()

    rect = 0
    limit_hit = False
    try:
        while True:
            t = inp(1)[0]

            if t == 0:            # SetPixelFormat: 3 pad + 16-byte PIXEL_FORMAT
                inp(3)
                inp(16)
                log("setpixelformat")
            elif t == 2:          # SetEncodings: 1 pad, U16 n, then n * S32
                inp(1)
                n = u16(inp(2))
                encs = struct.unpack(">%di" % n, inp(4 * n))
                log("encodings:%d" % n)
                # QEMU announces whether the guest has an absolute (tablet) or
                # a relative (mouse) pointer, if the client asked for the
                # "pointer type change" pseudo-encoding (-257). The rectangle's
                # x field carries the answer; w/h are the screen size.
                has_ptc = -257 in encs
                log("ptr_type_change:%d" % (1 if has_ptc else 0))
                mode = os.environ.get("QMSTUB_POINTER")
                if has_ptc and mode in ("absolute", "relative"):
                    emit(struct.pack(">BxH", 0, 1))
                    emit(struct.pack(">HHHHi", 1 if mode == "absolute" else 0, 0, W, H, -257))
                    log("sent_pointer_type:%s" % mode)
            elif t == 3:          # FramebufferUpdateRequest: incremental + 4 * U16
                b = inp(9)
                log("fbreq:%d,%d,%dx%d" % (u16(b, 1), u16(b, 3), u16(b, 5), u16(b, 7)))
                # Answer each request with one rectangle, alternating Raw and
                # CopyRect so both blitters get exercised in one session.
                # Once the bound is hit we stop answering but keep draining,
                # so the session ends when the *client* closes: EOF, not a kill.
                if not limit_hit:
                    if rect % 2 == 0 or os.environ.get("QMSTUB_ALL_RAW"):
                        send_raw()
                    elif "QMSTUB_BLOCK" in os.environ:
                        send_block()
                    else:
                        send_copy_rect()
                    rect += 1
                    log("sent_rect:%d" % rect)
                    if die_after and rect >= die_after:
                        log("dying_abruptly")
                        os._exit(0)
                    if hold_after and rect >= hold_after:
                        limit_hit = True  # stop answering, but stay connected
                    if rect_limit and rect >= rect_limit:
                        log("rect_limit_reached:%d" % rect)
                        limit_hit = True
                        # Half-close: tell the client the proxy is done (it
                        # sees EOF and tears down) but keep reading, so the
                        # client closing its end is what ends *us*.
                        socket.socket(fileno=os.dup(1)).shutdown(socket.SHUT_WR)
            elif t == 4:          # KeyEvent: down, 2 pad, U32 keysym
                b = inp(7)
                log("key %s keysym=0x%08x" % ("down" if b[0] else "up",
                                              struct.unpack(">I", b[3:])[0]))
            elif t == 5:          # PointerEvent: mask, U16 x, U16 y
                b = inp(5)
                log("pointer mask=0x%02x pos=%d,%d"
                    % (b[0], u16(b, 1), u16(b, 3)))
            elif t == 6:          # ClientCutText: 3 pad, U32 len, text
                inp(3)
                n = struct.unpack(">I", inp(4))[0]
                inp(n)
                log("clientcuttext")
            else:
                log("unknown_msg_type:%d" % t)
                break
    except EOFError as exc:
        log("eof:%s" % exc)

    log("stub_cpu:%.3f" % time.process_time())
    log("exit")
    if logf is not None:
        logf.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())