"""Read-only WSS acceptance on an idle, isolated board. Requires websocket-client."""
import argparse
from contextlib import closing
import getpass
import json
from pathlib import Path
import struct
import sys
import time
import websocket

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from update import Gateway

parser = argparse.ArgumentParser()
parser.add_argument("address")
parser.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
args = parser.parse_args()
gateway = Gateway(args.address, args.cert)
gateway.login(getpass.getpass())
header = struct.Struct("<4sHHQQQ8I")


def connect(route="capture", **opts):
    ws = websocket.create_connection(
        f"wss://{args.address}/{route}", timeout=6, suppress_origin=True,
        sslopt={"context": gateway.context, "check_hostname": False})
    if ws.sock.getpeercert(binary_form=True) != gateway.pin:
        ws.abort()
        raise RuntimeError("Device certificate mismatch")
    ws.send(json.dumps({"token": gateway.token, **opts}))
    return closing(ws)


def receive(ws):
    packet = ws.recv()
    assert isinstance(packet, bytes), repr(packet)[:80]
    magic, size, n, cursor, lost, us, boot, state, *counts = header.unpack_from(packet)
    assert magic == b"T2C1" and size == 64 and len(packet) == 64 + n * 24 and n <= 160
    assert state == 15 and not lost
    for stamp, ident, seq, dlc, flags, data in struct.iter_unpack("<QIHBB8s", packet[64:]):
        assert dlc <= 8 and flags < 64 and ident <= (0x1fffffff if flags & 2 else 0x7ff)
    print("Packet", boot, cursor, us, n, counts, flush=True)
    return boot, cursor, us


def reject(reason, **opts):
    with connect(**opts) as sock:
        assert sock.recv() == reason
    print("Rejected", reason, flush=True)


try:
    before = gateway.request("status", {})
    assert all(b["listen"] and b["ready"] for b in before["buses"])
    assert not before["capture"]["streaming"]
    reject("unauthorized", token="invalid")
    reject("invalid filter or cursor", bus=2)
    with connect() as sock:
        boot, cursor, us = receive(sock)
        assert gateway.request("status", {})["capture"]["streaming"]
        with connect("stream") as journal:
            assert "events" in json.loads(journal.recv())
        b, c, t = receive(sock)
        assert b == boot and c >= cursor and t > us
    time.sleep(.25)
    reject("reset", boot=boot ^ 1, cursor=c)
    with connect(boot=boot, cursor=c, bus=1, id=0x600) as resumed:
        assert receive(resumed)[0] == boot
        status = gateway.request("status", {})["capture"]
        assert status["bus"] == 1 and status["id"] == 0x600
        gateway.request("logout", {})
        gateway.token = ""
        deadline = time.monotonic() + 4
        try:
            while resumed.recv():
                if time.monotonic() > deadline:
                    raise RuntimeError("Stream survived session revocation")
        except websocket.WebSocketConnectionClosedException:
            pass
    print("Wireless authentication, heartbeat, JSON coexistence, resume, filters and logout passed")
finally:
    if gateway.token:
        gateway.request("logout", {})
