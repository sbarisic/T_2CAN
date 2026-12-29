"""Physical CAN A regression for an isolated H784 and CANable 2 gs_usb."""
import argparse
from contextlib import contextmanager
import getpass
import http.client
import json
from pathlib import Path
import socket
import ssl
import sys
import time

import libusb_package
import usb.core
import usb.util
from gs_usb.gs_usb import GsUsb
from gs_usb.gs_usb_frame import GsUsbFrame

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from update import Gateway


def check(ok, detail):
    if not ok:
        raise RuntimeError(detail)


class Peer:
    def __init__(self):
        devices = list(libusb_package.find(find_all=True, idVendor=0x1D50, idProduct=0x606F))
        check(len(devices) == 1, "Connect exactly one CANable gs_usb adapter")
        self.device = devices[0]
        self.bus = GsUsb(self.device)
        check(self.bus.device_capability.fclk_can == 170_000_000, "Expected 170 MHz CANable 2")
        print(self.device.product, "gs_usb device info", vars(self.bus.device_info))

    def configure(self, rate, silent=False):
        self.bus.stop()
        # 85 quanta, sample point 68/85. The gs_usb preset table omits this clock.
        self.bus.set_timing(1, 66, 17, 1, {500000: 4, 250000: 8}[rate])
        self.bus.start(1 if silent else 0)

    def read(self, timeout=1000):
        # gs_usb.read swallows all USB errors. Distinguish an idle bus from a broken USB link.
        buf = self.device.read(0x81, 32, timeout)
        frame = GsUsbFrame()
        GsUsbFrame.unpack_into(frame, buf, False)
        check(not (frame.is_error_frame or frame.is_remote_frame), str(frame))
        return frame

    def idle(self, rate):
        self.configure(rate, silent=True)
        try:
            frame = self.read(400)
        except usb.core.USBTimeoutError:
            return
        raise RuntimeError(f"Unexpected traffic on isolated bus: {frame}")

    def expect(self, can_id, data, echo=False):
        frame = self.read()
        actual = bytes(frame.data[:frame.can_dlc]).hex().upper()
        check(frame.echo_id == (1 if echo else 0xFFFFFFFF)
              and frame.is_extended_id == (can_id > 0x7FF)
              and frame.arbitration_id == can_id and data == actual,
              f"Expected {can_id:X}#{data} echo={echo}, got {frame} echo_id={frame.echo_id}")

    def send(self, can_id, data):
        frame = GsUsbFrame(can_id | (0x80000000 if can_id > 0x7FF else 0), bytes.fromhex(data))
        frame.echo_id = 1
        self.bus.send(frame)
        self.expect(can_id, data, echo=True)


class Elm:
    def __init__(self, sock):
        self.sock = sock

    def issue(self, command):
        self.sock.sendall(command.encode("ascii") + b"\r")

    def reply(self):
        data = bytearray()
        while not data.endswith(b">"):
            buf = self.sock.recv(4096)
            check(buf and len(data) < 65536, "Missing ELM prompt")
            data.extend(buf)
        return data[:-1].decode("ascii").strip().splitlines()

    def command(self, command, expected="OK"):
        self.issue(command)
        rows = self.reply()
        if rows and rows[0] == command:
            rows.pop(0)
        check(rows == [expected], (command, rows, expected))


class Bench:
    def __init__(self, args, peer, password):
        self.peer = peer
        self.client = Gateway(args.address, args.cert)
        self.password = password
        self.errors = []
        self.warnings = []
        self.path = args.output / time.strftime("canable-%Y%m%d-%H%M%S")
        self.path.mkdir(parents=True)
        print("Results", self.path)

    def log(self, name, **detail):
        with (self.path / "results.jsonl").open("a", encoding="utf-8") as file:
            print(json.dumps(dict(test=name, **detail)), file=file)

    def api(self, name, **params):
        return self.client.request(name, params)

    def online(self):
        for _ in range(15):
            try:
                self.client.login(self.password)
                return self.api("status")
            except ssl.SSLError:
                raise
            except (OSError, http.client.HTTPException):
                time.sleep(2)
        raise RuntimeError("Gateway failed to reconnect")

    def reboot(self, rate, listen):
        print("CAN A", rate, "listen-only" if listen else "active")
        self.api("settings", rateA=rate, listenA=listen)
        time.sleep(5)
        status = self.online()
        a, b = status["buses"]
        check(a["ready"] and a["listen"] == listen and a["rate"] == rate and b["listen"], status["buses"])
        check(status["revision"] == self.before["revision"], "Project changed during bench run")

    def restore(self):
        time.sleep(1)
        status = self.online()
        original = self.before["buses"][0]
        a = status["buses"][0]
        if not a["listen"] or a["rate"] != original["rate"]:
            self.reboot(original["rate"], True)
        status = self.api("status")
        if any(status["elm"][k] != v for k, v in self.saved.items()):
            self.api("elm", **self.saved)
            status = self.api("status")
        check(all(status["elm"][k] == v for k, v in self.saved.items()), "ELM restore failed")
        for key in ("running", "revision", "active", "draft", "previous", "external"):
            check(status[key] == self.before[key], f"{key} changed")
        for old, new in zip(self.before["buses"], status["buses"]):
            check(new["ready"] and new["listen"] and new["rate"] == old["rate"], new)
        self.log("restored", revision=status["revision"], buses=status["buses"])
        print("Restored both buses, project state and ELM settings")

    @contextmanager
    def session(self, protocol):
        with socket.create_connection((self.client.address, 35000), timeout=5) as sock:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            elm = Elm(sock)
            for cmd in ("ATE0", "ATM0", f"ATTP{protocol}", "ATH1", "ATS0", "ATST64"):
                elm.command(cmd)
            elm.command("ATDPN", str(protocol))
            yield elm
        time.sleep(.3)

    def mode(self, mode):
        self.api("elm", enabled=True, mode=mode, bus=0, version=3, base=0x600, ttl=250,
                 wifi=True, ble=False, lua=False, dbc=False, persist=False,
                 allowPhysical=mode == "physical")
        time.sleep(.6)

    def basic(self):
        self.api("send", bus=0, id=0x321, data="12345678C0DEFACE")
        self.peer.expect(0x321, "12345678C0DEFACE")
        self.peer.send(0x456, "87654321")
        events = self.api("events", bus=0, id=0x456)["events"]
        check(any(e["kind"] == "rx" and e["data"] == "87654321" for e in events), events)
        self.mode("virtual")
        with self.session(6) as elm:
            elm.command("010C", "NO DATA")
            for rpm in (1500, 3275, 6200):
                self.peer.send(0x600, (rpm.to_bytes(2, "little") + bytes(6)).hex().upper())
                time.sleep(.025)
                elm.command("010C", f"7E804410C{4 * rpm:04X}")
            time.sleep(.35)
            elm.command("010C", "NO DATA")
            for cmd in ("ATCAF0", "ATD1", "ATCRA60X"):
                elm.command(cmd)
            elm.issue("ATMA")
            time.sleep(.2)
            for i in (0x610, 0x601, 0x602, 0x5FF, 0x60F):
                self.peer.send(i, "12345678")
                time.sleep(.03)
            time.sleep(.15)
            elm.issue("")
            rows = elm.reply()
            check(rows == ["601412345678", "602412345678", "60F412345678", "STOPPED"], rows)
        self.log("bidirectional, virtual RPM, freshness, filter", passed=True)
        print("Bidirectional, virtual RPM, freshness and filter passed")

    def cases(self, n):
        if n % 2:
            func, addr, resp, other = 0x18DB33F1, 0x18DA10F1, 0x18DAF110, 0x18DAF118
        else:
            func, addr, resp, other = 0x7DF, 0x7E0, 0x7E8, 0x7E9

        def case(query, frames, target=func):
            elm.issue(query)
            request = f"{len(query)//2:02X}{query}".ljust(16, "0")
            self.peer.expect(target, request)
            wire = [[target, request]]
            expected = []
            for source, data in frames:
                self.peer.send(source, data.ljust(16, "0"))
                wire.append([source, data.ljust(16, "0")])
                expected.append(f"{source:X}{data}")
                if data.startswith("10"):
                    self.peer.expect(addr, "3000000000000000")
                    wire.append([addr, "3000000000000000"])
                time.sleep(.003)
            rows = elm.reply()
            self.log(query, protocol=n, wire=wire, reply=rows)
            check(rows == (expected or ["NO DATA"]), (query, expected, rows))

        with self.session(n) as elm:
            case("0100", [(resp, "06410008180000")])
            case("010C", [(resp, "04410C2EE0")])
            case("010D", [(resp, "03410D58")])
            case("0105", [(resp, "03410582")])
            case("010C", [(resp, "04410C1770"), (other, "04410C1F40")])
            case("0902", [(resp, d) for d in ("1014490201314847", "21434D3832363333", "2241303034333532")])
            case("010F", [])
            elm.command(f"ATSH{addr:X}")
            case("010C", [(resp, "04410C2EE0")], addr)
        print(f"Protocol {n} passed 8/8")

    def poll(self, n, stage):
        start = self.api("status")["buses"][0]
        results = []
        with self.session(n) as elm:
            elm.command("ATSH7E0")
            elm.command("ATAT1")
            elm.command("ATC1")
            for i in range(50):
                elm.issue("010C" if i % 2 == 0 else "")
                self.peer.expect(0x7E0, "02010C0000000000")
                data = f"04410C{(1420 + 13*i)*4:04X}"
                self.peer.send(0x7E8, data + "000000")
                results.append(elm.reply())
            elm.issue("ATCS")
            counters = elm.reply()
        end = self.api("status")["buses"][0]
        correct = sum(row == [f"7E804410C{(1420 + 13*i)*4:04X}"] for i, row in enumerate(results))
        self.log(stage, protocol=n, start=start, end=end, counters=counters, correct=correct, replies=results)
        print(f"Protocol {n} {stage} {correct}/50, {counters}, {end}")
        if correct != 50 or any(end[k] - start[k] != 50 for k in ("rx", "tx")) or end["errors"] != start["errors"]:
            self.errors.append(f"protocol {n} {stage}")
            self.log("TX events", events=self.api("events", bus=0, id=0x7E0)["events"])

    def monitor(self, n):
        start = self.api("status")["buses"][0]
        with self.session(n) as elm:
            elm.command("ATCAF0")
            elm.command("ATCRA5XX")
            elm.issue("ATMA")
            time.sleep(.25)
            expected = []
            t0 = time.monotonic()
            for i in range(1000):
                target = 0x500 + i % 256
                data = f"{i:016X}"
                expected.append(f"{target:X}{data}")
                self.peer.send(target, data)
                time.sleep(max(.001, t0 + .005 * (i+1) - time.monotonic()))
            elapsed = time.monotonic() - t0
            time.sleep(.25)
            elm.issue("")
            rows = elm.reply()
        end = self.api("status")["buses"][0]
        exact = rows == expected + ["STOPPED"]
        self.log("monitor", protocol=n, start=start, end=end, seconds=elapsed, exact=exact, rows=rows)
        print(f"Monitor {n} exact={exact} in {elapsed:.2f}s, {end}")
        if end["errors"] != start["errors"]:
            warning = f'Protocol {n} monitor recorded {end["errors"] - start["errors"]} controller errors'
            print("WARNING", warning)
            self.warnings.append(warning)
        if not exact or end["rx"] - start["rx"] != 1000 or elapsed > 6:
            self.errors.append(f"protocol {n} monitor")

    def missing_ack(self, rate):
        # With CANable stopped the only other node cannot acknowledge.
        # The gateway uses one-shot TX. A single failure must not poison
        # the next send after the peer rejoins.
        self.peer.bus.stop()
        try:
            failed = self.api("send", bus=0, id=0x323, data="0102")["command"]
            time.sleep(.1)
            self.expect_event(failed, "failed")
        finally:
            self.peer.configure(rate)
        recovered = self.api("send", bus=0, id=0x323, data="0304")["command"]
        self.peer.expect(0x323, "0304")
        self.expect_event(recovered, "tx")
        self.log("missing ACK and recovery", rate=rate, passed=True)
        print("Missing ACK detected and next transmission confirmed")

    def expect_event(self, command, kind):
        rows = self.api("events", bus=0, id=0x323)["events"]
        matches = [r["kind"] for r in rows if r["command"] == command]
        check(matches == [kind], (command, kind, rows))

    def run(self, rates):
        s = self.before = self.online()
        elm = s["elm"]
        fw = self.client.request("firmware")
        check(fw["phase"] == "idle" and not s["preview"] and not s["capture"]["streaming"], "Gateway busy")
        check(not elm["tcpClient"] and not elm["bleClient"], "Disconnect ELM clients")
        check(not elm["enabled"] or elm["persist"], "Finish temporary ELM sessions first")
        check(all(b["ready"] and b["listen"] for b in s["buses"]), "Start with both buses listen-only")
        if s["running"]:
            files = self.api("project", slot=s["active"])["files"]
            check(files == json.loads((ROOT / "examples/monitor/project.json").read_text()),
                  "Stop custom Lua projects before enabling bench TX")
        check(not s["fault"], "Resolve project fault before testing")
        keys = "enabled mode bus base version ttl wifi ble persist lua dbc"
        self.saved = {k: elm[k] for k in keys.split()} if elm["enabled"] else {"enabled": False}
        self.log("before", firmware=fw["running"], buses=s["buses"], elm=self.saved, revision=s["revision"])
        print("Testing", fw["running"]["version"])
        self.peer.idle(rates[0])
        try:
            for rate in rates:
                n = {500000: 6, 250000: 8}[rate]
                self.peer.configure(rate)
                self.reboot(rate, False)
                if n == 6:
                    self.basic()
                self.mode("physical")
                self.cases(n)
                self.cases(n+1)
                self.poll(n, "before monitor")
                self.monitor(n)
                self.poll(n, "after monitor")
                a = self.api("status")["buses"][0]
                if not a["ready"] or any(a[k] for k in ("lost", "overruns", "bus_off")):
                    self.errors.append(f"controller {rate}: {a}")
                self.missing_ack(rate)
        finally:
            self.restore()
        self.log("summary", failures=self.errors, warnings=self.warnings)
        check(not self.errors, self.errors)
        print("PASS with warnings" if self.warnings else "PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("--cert", type=Path, default=ROOT / ".local/cert.pem")
    parser.add_argument("--output", type=Path, default=ROOT / ".local")
    parser.add_argument("--rate", type=int, choices=[500000, 250000])
    parser.add_argument("--isolated-bench", action="store_true", required=True,
                        help="Confirm CAN A is connected only to the CANable. Enables TX and reboots the gateway.")
    args = parser.parse_args()
    password = getpass.getpass("Administrator password: ")
    peer = Peer()
    try:
        bench = Bench(args, peer, password)
        try:
            bench.run([args.rate] if args.rate else [500000, 250000])
        finally:
            if bench.client.token:
                bench.api("logout")
    finally:
        peer.bus.stop()
        usb.util.dispose_resources(peer.device)


if __name__ == "__main__":
    main()
