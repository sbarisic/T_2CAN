"""Check a running virtual ELM adapter on an isolated board without changing saved settings."""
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

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("address")
parser.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
args = parser.parse_args()
gateway = Gateway(args.address, args.cert)
service = "0000fff0-0000-1000-8000-00805f9b34fb"
notify = service.replace("fff0", "fff1")
write = service.replace("fff0", "fff2")
long_query = b"01" + b"00" * 7
commands = [
    (b"ATE0", b"ATE0\rOK"), (b"ATAT0", b"OK"), (b"ATST10", b"OK"),
    (b"ATAT1", b"OK"), (b"ATAL", b"OK"), (long_query, None),
    (b"ATNL", b"OK"), (long_query, b"?"), (b"AT AT2", b"OK"),
    (b"AT AL", b"OK"), (b"ATD", b"OK"),
]


def check(cmd, reply, expected):
    if expected is not None:
        assert reply == expected + b"\r\r>", (cmd, reply)
    else:
        lines = reply.split(b"\r")
        assert lines[0] == b"024" and lines[-2:] == [b"", b">"]
        payload = b"".join(line.split(b": ")[1].replace(b" ", b"") for line in lines[1:-2])
        assert payload == b"41" + b"00083E8001" * 7, payload


async def test_ble():
    def match(_, adv):
        return adv.local_name == "T2CAN-OBD" and service in adv.service_uuids

    dev = await BleakScanner.find_device_by_filter(match, timeout=10)
    assert dev, "No T2CAN-OBD advertiser"
    replies = []
    async with BleakClient(dev, timeout=15) as client:
        inbox = asyncio.Queue()
        await client.start_notify(notify, lambda _, data: inbox.put_nowait(bytes(data)))
        for cmd, expected in commands:
            await client.write_gatt_char(write, cmd + b"\r", response=False)
            reply = b""
            while not reply.endswith(b">"):
                reply += await asyncio.wait_for(inbox.get(), 5)
            check(cmd, reply, expected)
            replies.append(reply)
    return replies


def test_tcp():
    replies = []
    with socket.create_connection((args.address, 35000), timeout=5) as conn:
        for cmd, expected in commands:
            conn.sendall(cmd + b"\r")
            reply = b""
            while not reply.endswith(b">"):
                part = conn.recv(4096)
                assert part
                reply += part
            check(cmd, reply, expected)
            replies.append(reply)
    return replies


def test():
    before = gateway.request("status", {})
    e = before["elm"]
    assert e["enabled"] and e["mode"] == "virtual" and not e["lua"]
    assert all(b["listen"] and b["ready"] for b in before["buses"])
    gateway.request("elm-log", {"cursor": -1}, 400)
    first = gateway.request("elm-log", {})
    cursor = first["head"]
    print("Starting cursor", cursor, "BLE client", e["bleClient"], "TCP client", e["tcpClient"])
    results = {}
    if e["ble"] and not e["bleClient"]:
        results["BLE"] = asyncio.run(test_ble())
        print("BLE notifications including 36-byte PDU passed")
    if e["wifi"] and not e["tcpClient"]:
        results["TCP"] = test_tcp()
        print("TCP responses including 36-byte PDU passed")
    assert results, "Both connections busy"
    time.sleep(.25)
    rows = []
    for _ in range(4):
        page = gateway.request("elm-log", {"epoch": first["epoch"], "cursor": cursor})
        assert page["epoch"] == first["epoch"] and not page["lost"]
        rows.extend(page["rows"])
        cursor = page["cursor"]
        if cursor == page["head"]:
            break
    for radio, replies in results.items():
        log = [r for r in rows if r["transport"] == radio][:len(commands)]
        assert len(log) == len(commands) and len({r["session"] for r in log}) == 1
        for r, (cmd, _), reply in zip(log, commands, replies):
            assert bytes.fromhex(r["rxHex"]) == cmd + b"\r" and r["rxBytes"] == len(cmd) + 1
            assert r["tx"].encode() == reply and r["sent"] and r["elapsedUs"] >= 0
        assert [r["adaptive"] for r in log] == [1, 0, 0, 1, 1, 1, 1, 1, 2, 2, 1]
        assert [r["waitMs"] for r in log] == [200, 200] + [64] * 8 + [200]
        assert [i for i, r in enumerate(log) if r["allowLong"]] == [4, 5, 9]
        print(radio, len(log), "requests, exact replies, ATAT modes, ATST and AL/NL state passed")
    after = gateway.request("status", {})
    assert all(after["elm"][k] == e[k] for k in ("enabled", "persist", "wifi", "ble", "mode"))
    assert [b["tx"] for b in before["buses"]] == [b["tx"] for b in after["buses"]]
    print("TX unchanged. Adapter status", after["elm"])


if __name__ == "__main__":
    secret = getpass.getpass()
    gateway.request("elm-log", {}, 401)
    gateway.login(secret)
    try:
        test()
    finally:
        gateway.request("logout", {})
