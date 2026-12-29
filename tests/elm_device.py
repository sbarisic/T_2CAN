"""Read-only CAN bench check. Temporarily opens virtual ELM on both radios. Requires bleak."""
import argparse
import asyncio
import getpass
from pathlib import Path
import socket
import sys
import time
from bleak import BleakClient, BleakScanner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from update import Gateway

parser = argparse.ArgumentParser()
parser.add_argument("address")
parser.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
args = parser.parse_args()
gateway = Gateway(args.address, args.cert)
service = "0000fff0-0000-1000-8000-00805f9b34fb"
notify = service.replace("fff0", "fff1")
write = service.replace("fff0", "fff2")


def status():
    return gateway.request("status", {})


def tcp_read(sock, expected):
    reply = b""
    while reply.count(b">") < expected.count(b">"):
        chunk = sock.recv(4096)
        assert chunk, "TCP closed early"
        reply += chunk
    assert reply == expected, repr(reply[:200])


def tcp(sock):
    sock.sendall(b"ATZ\rATE0\rATL0\rATSP0\r")
    tcp_read(sock, b"ATZ\rELM327 v1.5\r\r>ATE0\rOK\r\r>OK\r\r>OK\r\r>")
    sock.sendall(b"01 ")
    time.sleep(.04)
    sock.sendall(b"00 1\rATDPN\r")
    tcp_read(sock, b"41 00 08 3E 80 01\r\r>A6\r\r>")
    sock.sendall(b"ATS0\rATH1\r0100\r010C\r221001\r04\r")
    tcp_read(sock, b"OK\r\r>OK\r\r>7E8064100083E8001\r\r>NO DATA\r\r>NO DATA\r\r>NO DATA\r\r>")
    print("TCP 35000 initialization, partial and batched commands, discovery, headers and stale readings passed")


async def bluetooth(sock):
    devices = await BleakScanner.discover(timeout=6, return_adv=True)
    matches = [d for d, ad in devices.values() if ad.local_name == "T2CAN-OBD" and service in ad.service_uuids]
    assert len(matches) == 1, f"Expected one T2CAN-OBD advertiser with service FFF0, got {len(matches)}"
    print("BLE FFF0 advertisement detected")
    async with BleakClient(matches[0], timeout=15) as client:
        inbox = asyncio.Queue()
        await client.start_notify(notify, lambda _, data: inbox.put_nowait(bytes(data)))

        async def test(parts, expected, response=False):
            for part in parts:
                await client.write_gatt_char(write, part, response=response)
            data = b""
            while data.count(b">") < expected.count(b">"):
                data += await asyncio.wait_for(inbox.get(), 5)
            assert data == expected, repr(data[:180])

        await test([b"AT", b"Z\r"], b"ATZ\rELM327 v1.5\r\r>", True)
        await test([b"ATE0\rATL0\r"], b"ATE0\rOK\r\r>OK\r\r>")
        await test([b"ATSP6\rATDPN\r"], b"OK\r\r>6\r\r>")
        await test([b"ATH1\r0100\r"], b"OK\r\r>7E8 06 41 00 08 3E 80 01\r\r>")
        await test([b"ATH0\r01", b"20\r0140\r"], b"OK\r\r>41 20 00 00 20 01\r\r>41 40 50 80 40 10\r\r>")
        await test([b"010C\r221001\r04\r"], b"NO DATA\r\r>NO DATA\r\r>NO DATA\r\r>")
        for _ in range(10):
            sock.sendall(b"0100\r")
            await test([b"0100\r"], b"41 00 08 3E 80 01\r\r>")
            tcp_read(sock, b"7E8064100083E8001\r\r>")
        current = status()
        assert current["elm"]["tcpClient"] and current["elm"]["bleClient"]
        print("BLE writes with and without response, FFF1 notifications, multi-chunk reads and concurrent TCP passed")
        print("Commands", current["elm"]["commands"], "free internal memory", current["internal"])
        await client.stop_notify(notify)


def run():
    before = status()
    assert not before["elm"]["enabled"] and not before["elm"]["persist"], "Turn off ELM first"
    assert all(b["ready"] and b["listen"] and b["rx"] == 0 for b in before["buses"]), "Isolate both buses first"
    assert not before["preview"] and not before["capture"]["streaming"]
    for bad in [{"mode": "physical", "allowPhysical": True}, {"mode": "hybrid", "allowPhysical": True},
                {"base": 2041}, {"wifi": False, "ble": False}, {"persist": True, "lua": True}]:
        gateway.request("elm", {"enabled": True, **bad}, 400)
    assert not status()["elm"]["enabled"]
    csv = gateway.request("elm-sensors", {})
    assert csv.replace("\r\n", "\n").strip() == Path("examples/car-scanner/emu-black.csv").read_text().strip()
    print("Listen-only guards, invalid settings and embedded sensor CSV passed")
    try:
        gateway.request("elm", {"enabled": True, "mode": "virtual", "wifi": True, "ble": True})
        time.sleep(1)
        print("ELM status", status()["elm"])
        with socket.create_connection((args.address, 35000), timeout=5) as conn:
            tcp(conn)
            asyncio.run(bluetooth(conn))
    finally:
        gateway.request("elm", {"enabled": False})
        time.sleep(1)
        after = status()
        print("Adapter off", after["elm"])
        assert not any(after["elm"][k] for k in ("enabled", "advertising", "listening", "bleClient", "tcpClient"))
        assert [b["tx"] for b in before["buses"]] == [b["tx"] for b in after["buses"]]
        assert all(b["ready"] and b["listen"] for b in after["buses"])
        assert before["revision"] == after["revision"] and before["running"] == after["running"]
        print("Both buses still listen-only, TX unchanged, Lua project preserved")


if __name__ == "__main__":
    gateway.login(getpass.getpass())
    try:
        run()
    finally:
        gateway.request("logout", {})
