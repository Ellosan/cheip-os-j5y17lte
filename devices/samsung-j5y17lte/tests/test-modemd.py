#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""SIM PIN, carriers, SMS and calls of j5-modemd, with a pretend modem. Needs no phone.

The modem's side follows libsamsung-ipc (sec.h, sms.h, gprs.h), the computer's
side the MBIM 1.0 tables of libmbim.
Usage: python3 test-modemd.py [test name]
"""
import importlib.machinery, importlib.util, json, os, select, socket, struct, sys, tempfile, threading, traceback
sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
PATH = os.path.join(HERE, "../pmaports/device-samsung-j5y17lte/j5-modemd")

BASIC = bytes.fromhex("a289cc33bcbb8b4fb6b0133ec2aae6df")
SMS = bytes.fromhex("533fbeeb14fe44679f9033a223e56c3f")
INTERNET = bytes.fromhex("7e5e2a7e4e6f7272736b656e7e5e2a7e")
EXEC, GET, SET, RESP, NOTI = 1, 2, 3, 2, 3

XML = """<serviceproviders><country code="us"><provider><name>T-Mobile</name><gsm>
<network-id mcc="310" mnc="260"/></gsm></provider></country><country code="gr"><provider>
<name>Vodafone</name><gsm><network-id mcc="202" mnc="05"/></gsm></provider></country></serviceproviders>"""

def load():
    loader = importlib.machinery.SourceFileLoader("modemd", PATH)
    m = importlib.util.module_from_spec(importlib.util.spec_from_loader("modemd", loader))
    loader.exec_module(m)
    m.STATE = tempfile.mkdtemp()
    m.PROVIDERS = m.STATE + "/providers.xml"
    m.SMS_STORE = m.STATE + "/sms.json"
    with open(m.PROVIDERS, "w") as f:
        f.write(XML)
    m.said = []
    m.say = lambda *a: m.said.append(" ".join(map(str, a)))
    return m

class Bench:
    def __init__(self, m=None, sim=b"\x82\0", imsi="202050000000001"):
        self.m = m or load()
        pair = lambda: socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        a, self.modem = pair(); b, self.rfs = pair(); c, self.host = pair()
        self.tid, self.notes, self.imsi = 0, [], imsi
        door = self.m.STATE + "/calls"
        t = self.t = self.m.Translator(a.detach(), b.detach(), c.detach(), self.m.open_door(door))
        threading.Thread(target=t.run, daemon=True).start()
        self.host.send(struct.pack("<IIII", 1, 16, 1, 4096))
        self.get_host()
        self.out(0x0101, NOTI, b"\0")
        self.out(0x0501, NOTI, sim)
        self.shell, self.lines = socket.socket(socket.AF_UNIX), b""
        self.shell.connect(door)
        self.calls = self.hear()

    def hear(self, wait=3):
        """The next line the shell gets."""
        while b"\n" not in self.lines:
            assert select.select([self.shell], [], [], wait)[0], "nothing told to the shell"
            self.lines += self.shell.recv(4096)
        line, self.lines = self.lines.split(b"\n", 1)
        self.calls = json.loads(line)
        return self.calls

    def until(self, *states, wait=5):
        """Until the shell is told these states of the calls."""
        while [c["state"] for c in self.calls["calls"]] != list(states):
            self.hear(wait)
        return self.calls["calls"]

    def order(self, do, **more):
        self.shell.send(json.dumps(dict(more, do=do)).encode() + b"\n")
        while "error" not in self.hear():
            pass
        return self.calls["error"]

    def listing(self, *calls):
        """Answers what calls there are: (id, 1 outgoing, state, number, type)."""
        self.asked(0x0206)
        self.out(0x0206, RESP, bytes([len(calls)]) + b"".join(
            struct.pack("<HBBBBBB", kind, i, way, state, 0, len(n), 0x81) + n.encode()
            for i, way, state, n, kind in calls))

    def out(self, cmd, kind, d):
        self.modem.send(struct.pack("<HBBBBB", 7 + len(d), 1, 0, cmd >> 8, cmd & 255, kind) + d)

    def result(self, cmd, kind, code):
        self.out(0x8001, RESP, struct.pack("<BBBH", cmd >> 8, cmd & 255, kind, code))

    def asked(self, *want, wait=3):
        """The next request of that kind; the identity questions are answered on the way."""
        while select.select([self.modem], [], [], wait)[0]:
            r = self.modem.recv(4096)
            cmd, kind, d = r[4] << 8 | r[5], r[6], r[7:]
            assert len(r) == struct.unpack_from("<H", r)[0], "wrong length"
            if cmd == 0x0a02:
                self.out(cmd, RESP, b"\x0f" + self.imsi.encode())
            if cmd in want:
                return cmd, kind, d
        raise AssertionError("the modem was not asked %s" % ["%04x" % w for w in want])

    def quiet(self, *cmds, wait=.4):
        while select.select([self.modem], [], [], wait)[0]:
            r = self.modem.recv(4096)
            assert (r[4] << 8 | r[5]) not in cmds, "unexpected %02x%02x" % (r[4], r[5])
            if (r[4] << 8 | r[5]) == 0x0a02:
                self.out(0x0a02, RESP, b"\x0f" + self.imsi.encode())

    def get_host(self, wait=3):
        assert select.select([self.host], [], [], wait)[0], "no answer to the computer"
        return self.host.recv(65536)

    def ask(self, cid, change, d=b"", service=BASIC):
        self.tid += 1
        self.host.send(struct.pack("<IIIII16sIII", 3, 48 + len(d), self.tid, 1, 0, service, cid,
                                   change, len(d)) + d)
        return self.tid

    def answer(self, tid, wait=3):
        while True:
            r = self.get_host(wait)
            kind, size, got = struct.unpack_from("<III", r)
            assert size == len(r)
            if kind == 0x80000007:
                self.notes.append((r[20:36], struct.unpack_from("<I", r, 36)[0], r[44:]))
            elif got == tid:
                status, n = struct.unpack_from("<II", r, 40)
                assert n == len(r) - 48
                return status, r[48:]

    def do(self, *a, **k):
        return self.answer(self.ask(*a, **k))

    def note(self, service, cid, wait=3):
        while True:
            for i, (s, c, d) in enumerate(self.notes):
                if (s, c) == (service, cid):
                    del self.notes[i]
                    return d
            r = self.get_host(wait)
            if struct.unpack_from("<I", r)[0] == 0x80000007:
                self.notes.append((r[20:36], struct.unpack_from("<I", r, 36)[0], r[44:]))

    def online(self):
        self.do(3, 1, struct.pack("<I", 1))
        self.asked(0x0107); self.out(0x0107, NOTI, b"\x02")
        self.asked(0x0d14); self.out(0x0805, NOTI, b"\x21\x01\x02" + bytes(16))
        self.asked(0x0803); self.out(0x0803, RESP, b"\x05\x02\x2120205#" + bytes(16))

def refs(fixed, *texts):
    """Fixed words, then texts as offset and size, then the texts."""
    at, head, tail = len(fixed) + 8 * len(texts), fixed, b""
    for t in texts:
        b = t.encode("utf-16-le")
        head += struct.pack("<II", at + len(tail) if b else 0, len(b))
        tail += b + bytes(-len(b) % 4)
    return head, tail

def pin_request(kind, operation, pin, new=""):
    return b"".join(refs(struct.pack("<II", kind, operation), pin, new))

def text(d, at):
    o, n = struct.unpack_from("<II", d, at)
    return d[o:o + n].decode("utf-16-le")

# --- SIM PIN

def test_pin_is_asked_for():
    b = Bench(sim=b"\x01\x01")
    cmd, kind, d = b.asked(0x0508)
    assert kind == GET and d == b"\x01\x03", d
    b.out(0x0508, RESP, b"\x00\x03\x01\x03")
    b.quiet(0x0501)                                 # never a PIN nobody typed
    status, d = b.do(4, 0)
    assert (status, struct.unpack("<III", d)) == (0, (2, 1, 3)), d

def test_pin_right():
    b = Bench(sim=b"\x01\x01")
    tid = b.ask(4, 1, pin_request(2, 0, "1234"))
    cmd, kind, d = b.asked(0x0501)
    assert kind == SET and d == b"\x03\x04\x00" + b"1234".ljust(8, b"\0") + bytes(8), d
    b.result(0x0501, SET, 0x8000)
    b.out(0x0501, NOTI, b"\x82\0")
    status, d = b.answer(tid)
    assert status == 0 and struct.unpack("<III", d)[:2] == (0, 0), d
    b.quiet()
    assert struct.unpack_from("<I", b.do(2, 0)[1])[0] == 1, "SIM not ready"
    assert not any("1234" in s for s in b.m.said), "the PIN is in the log"

def test_pin_wrong():
    b = Bench(sim=b"\x01\x01")
    b.asked(0x0508); b.out(0x0508, RESP, b"\x00\x03\x01\x03")
    tid = b.ask(4, 1, pin_request(2, 0, "1111"))
    b.asked(0x0501)
    b.result(0x0501, SET, 0x8010)
    b.asked(0x0508); b.out(0x0508, RESP, b"\x00\x03\x01\x02")
    status, d = b.answer(tid)
    assert (status, struct.unpack("<III", d)) == (5, (2, 1, 2)), (status, d)
    b.quiet(0x0501)                                 # and never tried again by itself

def test_puk():
    b = Bench(sim=b"\x01\x02")
    b.asked(0x0508)
    assert struct.unpack("<III", b.do(4, 0)[1])[:2] == (11, 1)
    tid = b.ask(4, 1, pin_request(11, 0, "12345678", "4321"))
    cmd, kind, d = b.asked(0x0501)
    assert kind == SET and d == b"\x03\x08\x04" + b"12345678" + b"4321".ljust(8, b"\0"), d
    b.result(0x0501, SET, 0x8000); b.out(0x0501, NOTI, b"\x82\0")
    assert b.answer(tid)[0] == 0

def test_pin_nonsense_never_reaches_the_sim():
    b = Bench(sim=b"\x01\x01")
    for p in (pin_request(2, 0, ""), pin_request(2, 0, "12a4"), pin_request(2, 0, "123"),
              pin_request(2, 0, "123456789"), pin_request(11, 0, "1234", "1234"),
              pin_request(11, 0, "12345678", ""), pin_request(2, 0, "\u0661\u0662\u0663\u0664")):
        assert b.do(4, 1, p)[0] == 21, p
    b.quiet(0x0501)

# --- carriers

def connect(ip, apn="internet", user="", password="", auth=0):
    head, tail = refs(struct.pack("<II", 0, 1), apn, user, password)
    move = 12 + 16                                  # the words that follow the texts' places
    head = head[:8] + b"".join(struct.pack("<II", o + move if n else 0, n)
                               for o, n in struct.iter_unpack("<II", head[8:]))
    return head + struct.pack("<III", 0, auth, ip) + INTERNET + tail

def test_connect_ipv4_and_login():
    b = Bench(); b.online()
    tid = b.ask(12, 1, connect(1, "gint.b-online.gr", "web", "web", 1))
    d = b.asked(0x0d01)[2]
    assert len(d) == 127 and d[:3] == b"\x01\x01\x02" and d[126] == 0
    assert d[3:].startswith(b"gint.b-online.gr\0")
    d = b.asked(0x0d04)[2]
    assert len(d) == 105 and d[6:38].rstrip(b"\0") == b"web" == d[38:70].rstrip(b"\0") and d[102] == 1
    b.out(0x0d09, NOTI, b"\x01\x07\0" + bytes([10, 1, 2, 3, 10, 0, 0, 1, 10, 0, 0, 2]) + bytes(12))
    b.out(0x0d10, NOTI, b"\x01\x01\0\0")
    assert b.answer(tid)[0] == 0
    w = struct.unpack_from("<15I", b.do(15, 0)[1])
    assert w[1] & 1 and not w[2] and w[3] == 1 and w[5] == 0

V6, DNS6 = bytes.fromhex("20010db8000000000000000000000001"), bytes.fromhex("20010db8000000000000000000000053")
def v6_frame(v4):
    d = bytearray(131)
    d[0], d[1] = 1, 7 if v4 else 6
    if v4:
        d[3:7], d[7:11] = bytes([10, 1, 2, 3]), bytes([10, 0, 0, 1])
    d[35:51], d[99:115] = V6, DNS6
    return bytes(d)

def ipv6(v4, ip):
    b = Bench(); b.online()
    tid = b.ask(12, 1, connect(ip))
    d = b.asked(0x0d01)[2]
    assert d[2] == 2 and d[126] == 3, "IPv6 not asked for"
    b.asked(0x0d04)
    b.out(0x0d09, NOTI, v6_frame(v4)); b.out(0x0d10, NOTI, b"\x01\x01\0\0")
    assert b.answer(tid)[0] == 0
    i = b.do(15, 0)[1]
    w = struct.unpack_from("<15I", i)
    assert bool(w[1] & 1) == v4 and w[2] & 1 and w[5] == 1, w
    assert struct.unpack_from("<I", i, w[6])[0] == 64 and i[w[6] + 4:w[6] + 20] == V6
    assert w[11] == 1 and i[w[12]:w[12] + 16] == DNS6 and w[14] >= 1280

def test_connect_ipv6_only_carrier():
    ipv6(False, 2)

def test_connect_both():
    ipv6(True, 3)

def test_carrier_that_refuses_ipv6():
    b = Bench(); b.online()
    tid = b.ask(12, 1, connect(3))
    assert b.asked(0x0d01)[2][126] == 3
    b.asked(0x0d04); b.out(0x0d10, NOTI, b"\x01\x03\x1c\0")
    assert b.asked(0x0d01)[2][126] == 0, "IPv4 not tried"
    b.asked(0x0d04)
    b.out(0x0d09, NOTI, b"\x01\x07\0" + bytes([10, 1, 2, 3, 10, 0, 0, 1, 10, 0, 0, 2]) + bytes(12))
    b.out(0x0d10, NOTI, b"\x01\x01\0\0")
    status, d = b.answer(tid)
    assert status == 0 and struct.unpack_from("<4I", d)[3] == 1
    b.out(0x0d10, NOTI, b"\x01\x03\0\0")            # the next one goes straight to what worked
    b.ask(12, 1, connect(3))
    assert b.asked(0x0d01)[2][126] == 0

def test_connect_refused_is_reported():
    b = Bench(); b.online()
    tid = b.ask(12, 1, connect(1))
    b.asked(0x0d04); b.out(0x0d10, NOTI, b"\x01\x03\x1b\0")
    assert b.answer(tid)[0] != 0

def test_no_redial_without_a_network():
    b = Bench(); b.online()
    tid = b.ask(12, 1, connect(3))
    b.asked(0x0d04); b.out(0x0107, NOTI, b"\x01")  # the radio goes off meanwhile
    assert b.answer(tid)[0] != 0
    b.quiet(0x0d01, 0x0d04)

def test_connect_without_an_answer():
    m = load(); m.CALL_TIME = .5
    b = Bench(m); b.online()
    tid = b.ask(12, 1, connect(1))
    b.asked(0x0d04)
    assert b.answer(tid)[0] != 0
    b.ask(12, 1, connect(1))
    b.asked(0x0d04)                                 # not stuck until the next start

def test_late_sms_answer_is_not_the_next_ones():
    m = load(); m.SMS_TIME = .5
    b = Bench(m)
    tid = b.ask(3, 1, send_request(bytes([len(SMSC)]) + SMSC + SUBMIT), service=SMS)
    b.asked(0x0401); assert b.answer(tid)[0] != 0
    tid = b.ask(3, 1, send_request(b"\0" + SUBMIT), service=SMS)
    b.asked(0x040a)
    b.out(0x0401, RESP, struct.pack("<BHBB", 2, 0, 1, 0))
    b.out(0x040a, RESP, bytes([len(SMSC)]) + SMSC)
    b.asked(0x0401); b.out(0x0401, RESP, struct.pack("<BHBB", 2, 0, 2, 0))
    assert b.answer(tid) == (0, struct.pack("<I", 2))

def test_carrier_code_length():
    for imsi, want in (("310260000000001", "310260"), ("202050000000001", "20205"), ("999990000000001", "99999")):
        b = Bench(imsi=imsi); b.quiet()
        assert text(b.do(6, 0)[1], 0) == want, imsi

# --- calls (the numbers are made up)

def dialled(b, number="6900000001", kind=1, **sos):
    """A call placed and ringing at the other side."""
    assert b.order("dial", number=number) == ""
    cmd, how, d = b.asked(0x0201)
    assert how == EXEC and len(d) == 92
    b.out(0x0205, NOTI, bytes([0, kind, 1, 1, 0, 0]))
    b.listing((1, 1, 4, number, kind << 8))
    b.until("ringing-out")
    return d

def on_network():
    b = Bench()
    b.online()
    return b

def test_call_out():
    b = on_network()
    d = dialled(b, "+306900000001")
    assert d[:5] == bytes([0, 1, 0, 13, 0x11]) and d[5:18] == b"+306900000001" and not any(d[18:])
    # the modem's own voice link, then where the voice goes, its volume, microphone on
    b.out(0x0909, NOTI, b"\1")
    got = [b.asked(0x0903, 0x0901, 0x0902) for _ in range(3)]
    assert [g[2] for g in got] == [b"\0\0", b"\0\4", b"\0"], got
    b.out(0x0205, NOTI, bytes([0, 1, 1, 3, 0, 0]))
    b.listing((1, 1, 1, "306900000001", 0x100))
    assert b.until("active")[0]["number"] == "306900000001"
    assert b.order("tone", tone="5") == "" and b.asked(0x0207)[2][:3] == b"\1\0015"
    assert b.order("sound", path="speaker", muted=True) == ""
    got = [b.asked(0x0903, 0x0901, 0x0902)[2] for _ in range(3)]
    assert got == [b"\2\0", b"\1\4", b"\1"], got
    assert b.order("hangup") == "" and b.asked(0x0203)[1] == EXEC
    b.out(0x0205, NOTI, bytes([0, 1, 1, 4, 0, 5]))
    b.listing()
    assert b.asked(0x0909)[1:] == (EXEC, b"\0")
    b.until()
    assert b.calls["path"] == "earpiece" and not b.calls["muted"]

def test_call_in():
    b = on_network()
    b.out(0x0202, NOTI, b"\0\1\1")
    b.listing((1, 2, 5, "2100000001", 0x100))
    c = b.until("ringing-in")[0]
    assert c["incoming"] and c["number"] == "2100000001" and not c["sos"]
    assert b.order("answer") == "" and b.asked(0x0204)[1] == EXEC
    b.listing((1, 2, 1, "2100000001", 0x100))
    b.until("active")
    # a second one: taking it holds the first
    b.out(0x0209, NOTI, b"\0\1\2")
    b.listing((1, 2, 1, "2100000001", 0x100), (2, 2, 6, "2100000002", 0x100))
    b.until("active", "waiting")
    assert b.order("answer") == "" and b.asked(0x0c07)[1:] == (SET, b"\4\xff" + bytes(83))
    assert b.order("decline") == "" and b.asked(0x0c07)[2][:2] == b"\1\xff"
    assert b.order("hangup") == "" and b.asked(0x0c07)[2][:2] == b"\3\1"
    b.listing((1, 2, 2, "2100000001", 0x100), (2, 2, 1, "2100000002", 0x100))
    b.until("held", "active")
    assert b.order("hangup") == "" and b.asked(0x0c07)[2][:2] == b"\2\xff"

def test_call_in_hidden_number_declined():
    b = on_network()
    b.out(0x0202, NOTI, b"\0\1\1")
    b.listing((1, 2, 5, "", 0x100))
    assert b.until("ringing-in")[0]["number"] == ""
    assert b.order("hangup") == "" and b.asked(0x0203)

def test_call_refused():
    b = on_network()
    assert b.order("dial", number="6900000001") == ""
    b.asked(0x0201)
    b.result(0x0201, EXEC, 0x8001)
    while not b.calls["failed"]:
        b.hear()
    assert b.calls["failed"] == "refused" and not b.calls["calls"]

def test_call_hung_up_at_once():
    b = on_network()
    assert b.order("dial", number="6900000001") == ""
    b.asked(0x0201)
    assert b.order("hangup") == "" and b.asked(0x0203)
    # the modem had not begun with it yet
    b.out(0x0205, NOTI, bytes([0, 1, 1, 1, 0, 0]))
    b.listing((1, 1, 3, "6900000001", 0x100))
    assert b.asked(0x0203)

def test_call_nonsense():
    b = on_network()
    for n, why in (("", "bad"), ("+", "bad"), ("1" * 83, "bad"), ("12+3", "bad"), ("*100#", "codes")):
        assert b.order("dial", number=n) == why, n
    b.shell.send(b"[1]\nnonsense\n{}\n")
    assert [b.hear()["error"] for _ in range(3)] == ["bad"] * 3
    for o in ("answer", "hangup", "hold"):
        assert b.order(o) == "no-call"
    b.quiet(0x0201, 0x0203, 0x0204, 0x0c07)

def test_call_without_a_network():
    b = Bench()
    assert b.order("dial", number="6900000001") == "no-network"
    b.quiet(0x0201)

def test_emergency_on_the_network():
    b = on_network()
    d = dialled(b, "112", 7)
    assert d[:5] == bytes([0, 7, 0, 3, 0x21]) and d[5:8] == b"112" and d[91] == 0
    assert b.calls["calls"][0]["sos"]

def test_national_number_on_the_network():
    d = dialled(on_network(), "166")
    assert d[:2] == b"\0\1" and d[91] == 0

def test_emergency_with_a_locked_sim_and_the_radio_off():
    b = Bench(sim=b"\3\1")
    assert b.order("dial", number="166") == ""
    assert b.asked(0x0107)[2] == b"\2\2"
    b.quiet(0x0201)
    b.out(0x0107, NOTI, b"\2\2")
    b.quiet(0x0201)
    # some network lets it camp for emergencies only
    b.out(0x0805, NOTI, bytes([3, 2, 4]) + bytes(8))
    d = b.asked(0x0201)[2]
    assert d[:2] == b"\0\7" and d[5:8] == b"166" and d[91] == 2
    # airplane mode, or ModemManager stopping it, waits until it is over
    b.ask(3, 1, struct.pack("<I", 0))
    b.quiet(0x0107)

def test_emergency_is_tried_again():
    b = on_network()
    assert b.order("dial", number="112") == ""
    for _ in range(3):
        b.asked(0x0201, wait=5)
        b.result(0x0201, EXEC, 0x8001)
    while not b.calls["failed"]:
        b.hear()
    b.quiet(0x0201, wait=2.5)

def test_emergency_that_rang_is_not_repeated():
    b = on_network()
    dialled(b, "112", 7)
    b.out(0x0205, NOTI, bytes([0, 7, 1, 4, 0, 5]))
    b.listing()
    b.until()
    b.quiet(0x0201, wait=2.5)

def test_emergency_goes_before_another_call():
    b = on_network()
    dialled(b)
    assert b.order("dial", number="6900000002") == "busy"
    assert b.order("dial", number="112") == ""
    assert b.asked(0x0203)
    b.listing()
    assert b.asked(0x0201)[2][5:8] == b"112"

def test_shell_that_leaves_and_comes_back():
    b = on_network()
    dialled(b)
    b.shell.close()
    again = socket.socket(socket.AF_UNIX)
    again.connect(b.m.STATE + "/calls")
    b.shell, b.lines = again, b""
    assert b.hear()["calls"][0]["state"] == "ringing-out"

# --- SMS (the numbers are made up)

SMSC = bytes.fromhex("9103690000000000")[:7]
SUBMIT = bytes.fromhex("11000c9103960000000000000004") + b"test"
GREEK = "Καλημέρα".encode("utf-16-be")
def deliver(user, dcs=8, udhi=False):
    return bytes([len(SMSC)]) + SMSC + bytes([0x44 if udhi else 0x04]) + bytes.fromhex("0c91039600000000") + \
        bytes([0, dcs]) + bytes.fromhex("62215221000000") + bytes([len(user)]) + user

def incoming(b, pdu, ident, kind=1):
    b.out(0x0402, NOTI, struct.pack("<BBHBB", 2, kind, 0xffff, ident, len(pdu)) + pdu)

def read(b, flag=0, index=0):
    status, d = b.do(2, 0, struct.pack("<III", 0, flag, index), service=SMS)
    assert status == 0, status
    form, n = struct.unpack_from("<II", d)
    out = []
    for i in range(n):
        o, size = struct.unpack_from("<II", d, 8 + 8 * i)
        r = d[o:o + size]; assert len(r) == size and o % 4 == 0
        index, state, at, length = struct.unpack_from("<IIII", r)
        out.append((index, state, r[at:at + length])); assert len(out[-1][2]) == length
    return out

def send_request(pdu):
    return struct.pack("<III", 0, 8, len(pdu)) + pdu + bytes(-len(pdu) % 4)

def test_sms_is_offered():
    d = Bench().do(16, 0)[1]
    n = struct.unpack_from("<I", d)[0]
    found = {}
    for i in range(n):
        o, size = struct.unpack_from("<II", d, 8 + 8 * i)
        e = d[o:o + size]
        found[e[:16]] = struct.unpack_from("<%dI" % struct.unpack_from("<I", e, 24)[0], e, 28)
    assert BASIC in found and set(found.get(SMS, ())) == {1, 2, 3, 4, 5}, found.keys()

def test_sms_is_declared():
    # ModemManager leaves messages out without both: receive 1, send 2
    assert struct.unpack_from("<8I", Bench().do(1, 0)[1])[5] == 3

def test_sms_receive():
    b = Bench()
    pdu = deliver(GREEK)
    incoming(b, pdu, 7)
    cmd, kind, d = b.asked(0x0406)
    # Another answer than the type it came with crashes this modem
    assert kind == EXEC and d == struct.pack("<BHBB", 1, 0, 7, 0), d
    flag, index = struct.unpack("<II", b.note(SMS, 5))
    assert flag == 2
    assert read(b, 1, index) == [(index, 0, pdu)]
    assert read(b, 1, index) == [(index, 1, pdu)], "still new after reading"
    assert os.stat(b.m.SMS_STORE).st_mode & 0o77 == 0, "others can read the messages"
    assert not any(GREEK.hex() in s for s in b.m.said)

def test_sms_long_and_restart():
    b = Bench()
    parts = [deliver(bytes([5, 0, 3, 9, 2, n]) + GREEK * 8, udhi=True) for n in (1, 2)]
    for n, p in enumerate(parts):
        incoming(b, p, n); b.asked(0x0406)
    again = Bench(b.m)                              # the phone was switched off and on
    assert [p for _, _, p in read(again)] == parts
    status, _ = again.do(4, 1, struct.pack("<II", 1, read(again)[0][0]), service=SMS)
    assert status == 0 and [p for _, _, p in read(again)] == parts[1:]
    assert again.do(4, 1, struct.pack("<II", 0, 0), service=SMS)[0] == 0 and read(again) == []

def test_sms_repeated_by_the_network():
    b = Bench()
    for n in (3, 4):
        incoming(b, deliver(GREEK), n)
        assert b.asked(0x0406)[2][3] == n
    assert len(read(b)) == 1

def test_sms_not_acknowledged_unless_saved():
    b = Bench()
    b.m.SMS_STORE = b.m.STATE + "/missing/sms.json"
    incoming(b, deliver(GREEK), 5)
    assert struct.unpack_from("<H", b.asked(0x0406)[2], 1)[0] == 0x8080
    assert read(b) == []

def test_sms_damaged_store():
    m = load()
    with open(m.SMS_STORE, "w") as f:
        f.write("{broken")
    assert read(Bench(m)) == []

def test_sms_send():
    b = Bench()
    b.out(0x0407, NOTI, b"\0")
    assert b.asked(0x040a)[1] == GET
    b.out(0x040a, RESP, bytes([len(SMSC)]) + SMSC)
    tid = b.ask(3, 1, send_request(b"\0" + SUBMIT), service=SMS)
    cmd, kind, d = b.asked(0x0401)
    whole = bytes([len(SMSC)]) + SMSC + SUBMIT
    assert kind == EXEC and d == bytes([2, 2, 0, len(whole)]) + whole, d
    b.result(0x0401, EXEC, 0x8000)                  # taken, not sent yet
    b.out(0x0401, RESP, struct.pack("<BHBB", 2, 0, 42, 0))
    status, d = b.answer(tid)
    assert (status, d) == (0, struct.pack("<I", 42)), (status, d)

def test_sms_send_waits_for_the_centre():
    b = Bench()
    tid = b.ask(3, 1, send_request(b"\0" + SUBMIT), service=SMS)
    b.asked(0x040a); b.out(0x040a, RESP, bytes([len(SMSC)]) + SMSC)
    b.asked(0x0401); b.out(0x0401, RESP, struct.pack("<BHBB", 2, 0, 1, 0))
    assert b.answer(tid)[0] == 0

def test_sms_send_fails():
    b = Bench()
    own = bytes([len(SMSC)]) + SMSC + SUBMIT        # with its own centre
    tid = b.ask(3, 1, send_request(own), service=SMS)
    assert b.asked(0x0401)[2][4:] == own
    b.out(0x0401, RESP, struct.pack("<BHBB", 2, 0x806f, 1, 0))
    assert b.answer(tid)[0] != 0
    tid = b.ask(3, 1, send_request(own), service=SMS)
    b.asked(0x0401); b.result(0x0401, EXEC, 0x8001)
    assert b.answer(tid)[0] != 0
    assert b.do(3, 1, struct.pack("<III", 0, 8, 900), service=SMS)[0] == 21

def test_sms_send_without_an_answer():
    m = load(); m.SMS_TIME = .5
    b = Bench(m)
    own = bytes([len(SMSC)]) + SMSC + SUBMIT
    tid = b.ask(3, 1, send_request(own), service=SMS)
    b.asked(0x0401)
    assert b.answer(tid)[0] != 0
    tid = b.ask(3, 1, send_request(own), service=SMS)
    b.asked(0x0401); b.out(0x0401, RESP, struct.pack("<BHBB", 2, 0, 9, 0))
    assert b.answer(tid) == (0, struct.pack("<I", 9))

def test_sms_configuration():
    status, d = Bench().do(1, 0, service=SMS)
    assert status == 0 and struct.unpack_from("<III", d)[:2] == (1, 0) and struct.unpack_from("<I", d, 8)[0] > 0
    status, d = Bench().do(1, 1, struct.pack("<III", 0, 0, 0), service=SMS)
    assert status == 0

if __name__ == "__main__":
    bad = 0
    for name, f in list(globals().items()):
        if name.startswith("test_") and (len(sys.argv) < 2 or sys.argv[1] == name):
            try:
                f(); print("ok  ", name, flush=True)
            except Exception as e:
                bad += 1
                at = traceback.extract_tb(e.__traceback__)[-1]
                print("FAIL", name, "line %d:" % at.lineno, type(e).__name__, str(e)[:110], flush=True)
    print("%d failed" % bad, flush=True)
    os._exit(bool(bad))
