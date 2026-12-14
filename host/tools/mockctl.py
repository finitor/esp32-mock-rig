#!/usr/bin/env python3
"""Read and change the mock radio's own settings over its CAT serial port.

The settings are CI-V frames sent to address F0, which the mock keeps for
itself (see components/mock_ctl/include/mock_ctl.h). No radio is involved.

    mockctl.py -p PORT                        show every setting and the status
    mockctl.py -p PORT noise=on snr=-12.5     change settings, then show them
    mockctl.py -p PORT reset                  back to the power-up settings
    mockctl.py -p PORT vox=on keep            make the settings as they now are
                                              the power-up settings, in flash
    mockctl.py -p PORT forget                 power up with the build's settings again
    mockctl.py -p PORT replay                 play the parrot's recording again

    mockctl.py -p PORT rig=g90                become a Xiegu G90 (or ic705, ft991a)
    mockctl.py -p PORT clip-save=1            keep the parrot's recording as clip 1
    mockctl.py -p PORT clip-play=1            replay clip 1 as receive audio
    mockctl.py -p PORT clip-erase=1           empty clip 1

Clips are recordings kept in the board's flash. Saving a long one takes many
seconds and disturbs audio while it lasts; show says when it is done.

The radio imitated:
    rig=ic705|g90|ft991a  Icom IC-705 (Hamlib model 3085), Xiegu G90 (3088) or
                          Yaesu FT-991A (1035, as an FT-991).
                          The new radio starts from its power-up state, and
                          the board remembers the choice. Programs using the
                          port must be set to the same radio.

Settings:
    route=monitor|radio|parrot|link
                          monitor: loopback, PTT ignored
                          radio: mute while keyed, nothing to hear but noise
                          parrot: like radio, and each transmission is
                          recorded and played back after it
                          link: like radio, and what a second board
                          transmits is heard, as this one is there
    noise=on|off          add noise and hold the signal at the SNR
    snr=DB                -60 to 80, in steps of 0.1
    bw=HZ                 bandwidth the SNR is quoted in, 100 to 24000
    floor=DBFS            noise floor, -90 to -12
    atten=DB              extra attenuation, 0 to 120
    turnaround=MS         receive mute after unkeying, 0 to 5000 (not in monitor)
    fade=off|mpg|mpp|mpd|mps|nvis-d|lowlat-d|hilat-m|hilat-d|custom
                          fading as on an HF path: two paths that fade apart.
                          mpg good, mpp poor, mpd disturbed, mps slow and
                          selective; the next four are severe ITU-R F.1487
                          conditions; custom takes doppler= and fadedelay=
    doppler=HZ            custom fading: Doppler spread, 0.01 to 30
    fadedelay=MS          custom fading: delay of the second path, 0 to 10
    offset=HZ             frequency offset of the receive audio, -200 to 200
    delay=S               parrot: seconds from unkeying to the replay, 0 to 60
    period=S              parrot: start the replay a whole number of these
                          after key-on (15 for FT8, 7.5 for FT4); 0 = off
    linkbuffer=MS         link: audio held before it is played, 10 to 200
    match=on|off          link: strict frequencies, hear the other board only
                          when it transmits on this radio's receive frequency
                          (shared by linked boards, as below)
    share=on|off          link: two linked boards keep one set of channel
                          settings (noise, snr, bw, floor, atten, fade,
                          doppler, fadedelay, match) and fade alike
    line=off|rts|dtr      the serial control line that keys the radio, if any
    vox=on|off            transmit audio keys the radio
    voxlevel=DBFS         a sample this large opens the VOX, -80 to -6
    voxhang=MS            the VOX stays open this long after, 0 to 5000

CAT keying (1C 00) always works; line and vox add to it.

PORT can also come from the MOCK_PORT environment variable. Only one program
should use the port at a time: a reply read by another program is lost here
and confuses it there.

Needs Python 3 only. Uses pyserial if it is installed (required on Windows).
"""
import argparse
import os
import sys
import time

ADDR = 0xF0        # the mock's own address
CONTROLLER = 0xE0
OK, NG = 0xFB, 0xFA

CMD_ID, CMD_RESET, CMD_STATUS = 0x00, 0x01, 0x20
CMD_KEEP, CMD_FORGET, CMD_KEPT = 0x02, 0x03, 0x04
CMD_CLIP_STATUS = 0x37
# word before "=": command
CLIP_COMMANDS = {"clip-play": 0x31, "clip-save": 0x35, "clip-erase": 0x36}
CLIP_FLAG_BUSY, CLIP_FLAG_FAILED = 0x01, 0x02
CMD_REPLAY, CMD_PARROT_STATUS, CMD_PTT_STATUS = 0x30, 0x34, 0x54
CMD_RIG = 0x60
CMD_BOARD_STATUS = 0x70
BOARD_WIFI_JOINED, BOARD_WIFI_HOSTING, BOARD_LINK_PEER = 0x01, 0x02, 0x04
# ESP-IDF's wifi_err_reason_t (components/esp_wifi/include/esp_wifi_types_generic.h, v5.5.6), the common ones
WIFI_REASONS = {2: "authentication expired", 8: "left", 15: "4-way handshake timeout", 200: "beacon timeout",
                201: "no network found", 202: "authentication failed", 203: "association failed",
                204: "handshake timeout", 205: "connection failed", 210: "no network with a compatible security",
                211: "no network in the auth mode threshold", 212: "no network in the RSSI threshold"}
# name: (Hamlib model, what to call it)
RIGS = {"ic705": (3085, "Icom IC-705"), "g90": (3088, "Xiegu G90"),
        "ft991a": (1035, "Yaesu FT-991A")}
PTT_SOURCES = ((0x01, "CAT"), (0x02, "control line"), (0x04, "VOX"), (0x08, "front panel"))
FLAG_RX_MUTED, FLAG_GAIN_LIMITED = 0x01, 0x02
PARROT_STATES = ("idle", "recording", "waiting to replay", "playing")
PARROT_FLAG_TRUNCATED = 0x01

# name: (command, BCD bytes, signed, wire units per unit)
NUMBERS = {
    "snr": (0x12, 2, True, 10),
    "bw": (0x13, 3, False, 1),
    "floor": (0x14, 2, False, -10),   # sent as dB below full scale
    "atten": (0x15, 2, False, 10),
    "turnaround": (0x16, 2, False, 1),
    "doppler": (0x18, 2, False, 100),   # hundredths of a hertz
    "fadedelay": (0x19, 2, False, 10),  # tenths of a millisecond
    "offset": (0x1A, 2, True, 10),      # tenths of a hertz
    "delay": (0x32, 2, False, 10),    # tenths of a second
    "period": (0x33, 2, False, 10),
    "linkbuffer": (0x40, 2, False, 1),
    "voxlevel": (0x52, 2, False, -10),  # sent as dB below full scale
    "voxhang": (0x53, 2, False, 1),
}
# name: (command, the words for 00, 01, ...)
CHOICES = {
    "route": (0x10, ("monitor", "radio", "parrot", "link")),
    "noise": (0x11, ("off", "on")),
    "fade": (0x17, ("off", "mpg", "mpp", "mpd", "mps", "nvis-d", "lowlat-d", "hilat-m", "hilat-d", "custom")),
    "match": (0x41, ("off", "on")),
    "share": (0x42, ("off", "on")),
    "line": (0x50, ("off", "rts", "dtr")),
    "vox": (0x51, ("off", "on")),
}
# What a refusal most likely means, where "out of range" is not it.
REFUSALS = {
    "replay": "needs route=parrot, a recording and PTT off",
    "route=parrot": "this mock has no parrot buffer",
    "keep": "this mock has nowhere to keep settings, or its flash failed",
    "forget": "this mock has nowhere to keep settings, or its flash failed",
    "clip-save": "no such clip, nothing recorded, still recording, or another clip operation under way",
    "clip-play": "no such clip, clip empty, route not parrot, PTT on, or another clip operation under way",
    "clip-erase": "no such clip, or another clip operation under way",
    "route=link": "this mock was built without the link",
    "rig=ic705": "this mock has no IC-705 personality",
    "rig=g90": "this mock has no G90 personality: is its firmware older than this tool?",
    "rig=ft991a": "this mock has no FT-991A personality: is its firmware older than this tool?",
}


class Refused(Exception):
    pass


def to_bcd(value, nbytes):
    digits = "%0*d" % (nbytes * 2, value)
    if len(digits) != nbytes * 2:
        raise ValueError("%d does not fit in %d BCD bytes" % (value, nbytes))
    return bytes.fromhex(digits)


def from_bcd(data):
    return int(data.hex())


def encode_number(name, text):
    cmd, nbytes, signed, scale = NUMBERS[name]
    wire = round(float(text) * scale)
    if wire < 0 and not signed:
        raise ValueError("%s=%s has the wrong sign" % (name, text))
    data = to_bcd(abs(wire), nbytes)
    if signed:
        data += b"\x01" if wire < 0 else b"\x00"
    return cmd, data


def decode_number(name, data):
    _, nbytes, signed, scale = NUMBERS[name]
    if len(data) != nbytes + (1 if signed else 0):
        raise ValueError("unexpected reply length for %s" % name)
    wire = from_bcd(data[:nbytes])
    if signed and data[nbytes]:
        wire = -wire
    return wire / scale


def frame(cmd, data=b""):
    return bytes([0xFE, 0xFE, ADDR, CONTROLLER, cmd]) + data + b"\xFD"


class Port:
    """A raw serial port: pyserial when there is one, termios otherwise."""

    def __init__(self, path):
        self.fd = None
        self.ser = None
        try:
            import serial
        except ImportError:
            serial = None
        if serial is not None:
            self.ser = serial.Serial(path, 115200, timeout=0.05)
            return
        import termios
        import tty
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(self.fd)
        attrs = termios.tcgetattr(self.fd)
        attrs[2] |= termios.CLOCAL | termios.CREAD
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)

    def write(self, data):
        if self.ser is not None:
            self.ser.write(data)
            return
        while data:
            try:
                data = data[os.write(self.fd, data):]
            except BlockingIOError:
                time.sleep(0.005)

    def read(self):
        """Whatever has arrived, waiting up to 50 ms for the first byte."""
        if self.ser is not None:
            return self.ser.read(256)
        import select
        ready, _, _ = select.select([self.fd], [], [], 0.05)
        if not ready:
            return b""
        try:
            return os.read(self.fd, 256)
        except BlockingIOError:
            return b""

    def close(self):
        if self.ser is not None:
            self.ser.close()
        else:
            os.close(self.fd)


def frames_in(buf):
    """Split complete CI-V frames off the front of buf: (frames, the rest)."""
    out = []
    while True:
        start = buf.find(b"\xFE\xFE")
        if start < 0:
            return out, buf[-1:]
        end = buf.find(b"\xFD", start)
        if end < 0:
            return out, buf[start:]
        out.append(buf[start + 2:end].lstrip(b"\xFE"))
        buf = buf[end + 1:]


def ask(port, cmd, data=b"", timeout=1.0):
    """Send one command. Returns the reply's data bytes, b"" for a plain OK."""
    port.write(frame(cmd, data))
    buf = b""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        buf += port.read()
        found, buf = frames_in(buf)
        for body in found:
            # body: <to> <from> <cmd or FB/FA> <data...>; skip anyone else's traffic
            if len(body) < 3 or body[0] != CONTROLLER or body[1] != ADDR:
                continue
            if body[2] == OK:
                return b""
            if body[2] == NG:
                raise Refused()
            if body[2] == cmd:
                return body[3:]
    raise TimeoutError("no reply: is this the mock radio's CAT port?")


def show(port):
    ident = ask(port, CMD_ID)
    if len(ident) != 3:
        raise ValueError("unexpected identity reply")
    model = from_bcd(ident[1:])
    known = [text for number, text in RIGS.values() if number == model]
    print("mock radio, control protocol %d, personality: %sHamlib model %d" % (
        ident[0], known[0] + ", " if known else "", model))

    values = {}
    for name, (cmd, words) in CHOICES.items():
        reply = ask(port, cmd)
        if len(reply) != 1 or reply[0] >= len(words):
            raise ValueError("unexpected reply for %s" % name)
        values[name] = words[reply[0]]
    for name, (cmd, _, _, _) in NUMBERS.items():
        values[name] = decode_number(name, ask(port, cmd))
    print("  route       %s" % values["route"])
    print("  noise       %s" % values["noise"])
    print("  snr         %+.1f dB in %d Hz" % (values["snr"], values["bw"]))
    print("  floor       %.1f dBFS" % values["floor"])
    print("  atten       %.1f dB" % values["atten"])
    print("  turnaround  %d ms" % values["turnaround"])
    fade = values["fade"]
    if fade == "custom":
        fade = "custom: %.2f Hz, %.1f ms" % (values["doppler"], values["fadedelay"])
    print("  fade        %s; frequency offset %+.1f Hz" % (fade, values["offset"]))

    st = ask(port, CMD_STATUS)
    if len(st) != 6:
        raise ValueError("unexpected status reply")
    level = from_bcd(st[1:3])
    gain = from_bcd(st[3:5]) / 10 * (-1 if st[5] else 1)
    notes = []
    if st[0] & FLAG_RX_MUTED:
        notes.append("receive muted")
    if st[0] & FLAG_GAIN_LIMITED:
        notes.append("gain limited: the source is too quiet to reach this SNR")
    source = "nothing measured yet" if level == 9999 else "%.1f dBFS" % (-level / 10)
    print("  status      source %s, gain %+.1f dB%s" % (source, gain, "".join("; " + n for n in notes)))

    par = ask(port, CMD_PARROT_STATUS)
    if len(par) != 6 or par[0] >= len(PARROT_STATES):
        raise ValueError("unexpected parrot status reply")
    period = "%.1f s" % values["period"] if values["period"] else "off"
    capacity = from_bcd(par[4:6]) / 10
    if capacity:
        state = "%s, %.1f s recorded of %.1f s" % (PARROT_STATES[par[0]], from_bcd(par[2:4]) / 10, capacity)
        if par[1] & PARROT_FLAG_TRUNCATED:
            state += "; cut short: the buffer filled"
    else:
        state = "no buffer"
    print("  parrot      delay %.1f s, period %s; %s" % (values["delay"], period, state))

    print("  link        buffer %d ms, strict frequencies %s, shared channel %s" % (
        values["linkbuffer"], values["match"], values["share"]))

    clips = ask(port, CMD_CLIP_STATUS)
    if len(clips) < 2 or len(clips) != 2 + 2 * clips[1]:
        raise ValueError("unexpected clip status reply")
    if clips[1]:
        lengths = [from_bcd(clips[2 + 2 * i:4 + 2 * i]) / 10 for i in range(clips[1])]
        text = ", ".join("%d: %s" % (i + 1, "%.1f s" % n if n else "empty") for i, n in enumerate(lengths))
        if clips[0] & CLIP_FLAG_BUSY:
            text += "; working"
        elif clips[0] & CLIP_FLAG_FAILED:
            text += "; the last operation failed"
    else:
        text = "none on this mock"
    print("  clips       %s" % text)

    kept = ask(port, CMD_KEPT)
    if len(kept) != 1:
        raise ValueError("unexpected reply about kept settings")
    print("  power-up    %s" % ("the settings kept in flash" if kept[0] else "the build's settings"))

    try:
        board = ask(port, CMD_BOARD_STATUS)
    except Refused:
        board = None
    if board is None:
        print("  board       not reported by this mock")
    elif len(board) not in (13, 26):
        raise ValueError("unexpected board status reply")
    else:
        reason, fails, restarts, drops, down, uptime = (from_bcd(board[1 + 2 * i:3 + 2 * i]) for i in range(6))
        flags = board[0]
        # Firmware since Nov 28, 2026 adds the channel and the access point:
        # two boards joined to one network name can be on different ones,
        # and then the link between them does not pass.
        where = ""
        if len(board) == 26:
            channel, digits = from_bcd(board[13:14]), board[14:26]
            if any(d > 0x0F for d in digits):
                raise ValueError("unexpected access point address in the board status")
            ap = ":".join("%x%x" % (digits[i], digits[i + 1]) for i in range(0, 12, 2))
            if channel:
                where = " on channel %d" % channel + (", access point " + ap if any(digits) else "")
        if flags & BOARD_WIFI_HOSTING:
            wifi = "Wi-Fi hosting its own network" + where
        elif flags & BOARD_WIFI_JOINED:
            wifi = "Wi-Fi joined" + where
        else:
            wifi = "Wi-Fi NOT joined for %d s, %d attempts failed" % (down, fails)
        why = ""
        if reason:
            why = ", last reason %d (%s)" % (reason, WIFI_REASONS.get(reason, "see ESP-IDF's wifi_err_reason_t"))
        print("  board       %s%s; %d drops, %d Wi-Fi restarts; link %s; up %d min" % (
            wifi, why, drops, restarts, "hears the other board" if flags & BOARD_LINK_PEER else "hears no board",
            uptime))

    ptt = ask(port, CMD_PTT_STATUS)
    if len(ptt) != 1:
        raise ValueError("unexpected PTT status reply")
    keyed = [name for bit, name in PTT_SOURCES if ptt[0] & bit]
    print("  ptt         line %s, vox %s at %.1f dBFS with %d ms hang; %s" % (
        values["line"], values["vox"], values["voxlevel"], values["voxhang"],
        "transmitting (%s)" % ", ".join(keyed) if keyed else "receiving"))


def apply(port, word):
    if word == "reset":
        ask(port, CMD_RESET)
        return
    if word == "replay":
        ask(port, CMD_REPLAY)
        return
    if word == "keep":
        ask(port, CMD_KEEP)
        return
    if word == "forget":
        ask(port, CMD_FORGET)
        return
    name, sep, value = word.partition("=")
    if not sep:
        raise ValueError("%r is not name=value, 'show', 'reset', 'replay', 'keep' or 'forget'" % word)
    if name in CLIP_COMMANDS:
        if not value.isdigit() or not 1 <= int(value) <= 99:
            raise ValueError("%s takes a clip number, like %s=1" % (name, name))
        ask(port, CLIP_COMMANDS[name], to_bcd(int(value), 1))
        return
    if name == "rig":
        if value not in RIGS:
            raise ValueError("rig is %s" % " or ".join(RIGS))
        ask(port, CMD_RIG, to_bcd(RIGS[value][0], 2))
    elif name in CHOICES:
        cmd, words = CHOICES[name]
        if value not in words:
            raise ValueError("%s is %s or %s" % (name, ", ".join(words[:-1]), words[-1]))
        ask(port, cmd, bytes([words.index(value)]))
    elif name in NUMBERS:
        cmd, data = encode_number(name, value)
        ask(port, cmd, data)
    else:
        raise ValueError("no setting called %r" % name)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-p", "--port", default=os.environ.get("MOCK_PORT"), help="the mock radio's CAT serial port")
    parser.add_argument("words", nargs="*", metavar="name=value | show | reset | replay | keep | forget")
    args = parser.parse_args()
    if not args.port:
        parser.error("no port: give -p PORT or set MOCK_PORT")

    try:
        port = Port(args.port)
    except Exception as e:  # pyserial and os raise different types
        sys.exit("cannot open %s: %s" % (args.port, e))
    try:
        for word in args.words:
            if word == "show":
                continue
            try:
                apply(port, word)
            except Refused:
                why = REFUSALS.get(word) or REFUSALS.get(word.partition("=")[0], "out of range?")
                sys.exit("%s: refused by the mock (%s)" % (word, why))
            except ValueError as e:
                sys.exit(str(e))
        show(port)
    except Refused:
        sys.exit("the device refused a read: is its firmware older than this tool?")
    except (TimeoutError, ValueError) as e:
        sys.exit(str(e))
    finally:
        port.close()


if __name__ == "__main__":
    main()
