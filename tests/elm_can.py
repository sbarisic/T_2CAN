"""Isolated H784 regression. Run with native virtual mode, both radios and idle 500k listen-only buses."""
import argparse
import asyncio
import getpass
import socket
import sys
import time
from pathlib import Path
from bleak import BleakClient, BleakScanner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from update import Gateway

# The initial reset and 114 observed probes. These are configuration queries,
# never a raw replay of an arbitrary user-supplied log.
sequence = """ATZ AT@1 ATSPA6 ATTPA6 ATTP6 ATSP00 ATSP6 ATAL ATNL ATAMC ATAMT20 ATRA70 ATSR70 ATAR
ATAT0 ATAT2 ATAT1 ATBD ATBRT0F ATC0 ATC1 ATCAF0 ATCAF1 ATCEA04 ATCERF1 ATCEA ATCF00000111 ATCF111
ATCFC0 ATCFC1 ATCM00000111 ATCM111 ATCP18 ATCRA7C0 ATCRA000007C0 ATCRA ATCS ATCSM0 ATCSM1 ATCTM5
ATCTM1 ATCV0000 ATD1 ATD0 ATDP ATDPN ATE0 ATE1 ATFCSD001122 ATFCSH000007B0 ATFCSH7B0 ATFCSM1
ATFCSM2 ATFCSM8 ATFCSM9 ATFCSMA ATFCSM0 ATFE ATFT10 ATFT ATH0 ATH1 ATI ATIA ATIB10 ATIB12 ATIB15 ATIB48
ATIB96 ATIFRS ATIFRH ATIFR0 ATIFR2 ATIFR1 ATIFR6 ATIFR5 ATIFR4 ATIGN ATIIA7A ATJS ATJE ATJHF0 ATJHF1
ATJTM5 ATJTM1 ATKW ATKW0 ATKW1 ATL0 ATL1 ATM1 ATM0 ATPPFFON ATPPFFOFF ATPPS ATR0 ATR1 ATRV ATS0 ATS1
ATSDFF ATRD ATSH000007E0 ATSHA848F1 ATSH7B0 ATST32 ATSWFF ATTAF9 ATV1 ATV0 ATWMC133F13E ATPC ATWS ATD ATZ""".split()
unsupported = set("""ATBRT0F ATCV0000 ATIB10 ATIB12 ATIB15 ATIB48 ATIB96 ATIFRS ATIFRH ATIFR0 ATIFR2
ATIFR1 ATIFR6 ATIFR5 ATIFR4 ATIGN ATIIA7A ATJS ATJE ATJHF0 ATJHF1 ATJTM5 ATJTM1 ATKW ATKW0 ATKW1
ATPPFFON ATPPFFOFF ATPPS ATSDFF ATRD ATSWFF ATWMC133F13E""".split())


def tcp(sock):
    def read():
        result = b""
        while not result.endswith(b">"):
            part = sock.recv(4096)
            assert part
            result += part
        return result

    def send(command, expected=None):
        sock.sendall(command.encode() + b"\r")
        value = read().decode().strip(">\r\n")
        if value.startswith(command):
            value = value[len(command):].strip()
        assert expected is None or value == expected, (command, value, expected)
        return value

    prior = send("ATDPN")
    try:
        replies = [send(command) for command in sequence]
        missing = {c for c, answer in zip(sequence, replies) if answer == "?"}
        print("Replayed", len(replies) - 1, "probes, '?' replies", len(missing),
              "unexpected", sorted(missing - unsupported), "ATCS", replies[sequence.index("ATCS")])
        assert len(replies) == 115 and missing == unsupported
        assert replies[sequence.index("ATCS")].startswith("T:")
        for c, answer in zip(sequence, replies):
            if c not in unsupported and c != "ATRV":
                assert answer and answer not in ("NO DATA", "CAN ERROR"), (c, answer)
        send("ATE0", "OK")
        send("ATM0", "OK")
        for p in (6, 7, 8, 9):
            send("ATTP" + str(p), "OK")
            send("ATDPN", str(p))
            send("ATDP", f"ISO 15765-4 (CAN {29 if p % 2 else 11}/{250 if p >= 8 else 500})")
            send("ATH1", "OK")
            send("ATS0", "OK")
            send("ATD1", "OK")
            prefix = "18DAF110" if p % 2 else "7E8"
            send("0100", prefix + "8064100083E8001")
            send("ATV1", "OK")
            send("0100", prefix + "7064100083E8001")
            send("ATV0", "OK")
            send("ATCRA111", "OK")
            send("0100", "NO DATA")
            send("ATCRA", "OK")
            send("ATCEA04", "OK")
            send("ATCER12", "OK")
            send("0100", prefix + "812064100083E8001")
            send("ATCEA", "OK")
        print("Protocols 6-9, DLC, variable length, addresses and filters passed")
        send("ATTP6", "OK")
        for cmd in (b"ATMA", b"ATMR07", b"ATMT10"):
            sock.sendall(cmd + b"\r\n")
            time.sleep(.15)
            sock.sendall(b"\r")
            assert read() == b"STOPPED\r\r>"
        print("TCP monitors entered and stopped")
    finally:
        send("ATSP00" if prior in ("A6", "A8") else "ATSP" + prior, "OK")


async def bluetooth():
    service = "0000fff0-0000-1000-8000-00805f9b34fb"
    dev = await BleakScanner.find_device_by_filter(
        lambda _, adv: adv.local_name == "T2CAN-OBD" and service in adv.service_uuids, timeout=9)
    assert dev
    async with BleakClient(dev, timeout=15) as client:
        inbox = asyncio.Queue()
        await client.start_notify(service.replace("fff0", "fff1"), lambda _, data: inbox.put_nowait(bytes(data)))
        async def send(cmd, expected):
            await client.write_gatt_char(service.replace("fff0", "fff2"), cmd, response=True)
            data = b""
            while not data.endswith(b">"):
                data += await asyncio.wait_for(inbox.get(), 4)
            assert data == expected + b"\r\r>", (cmd, data)
        await send(b"ATE0\r", b"ATE0\rOK")
        for cmd in (b"ATM0", b"ATTP7", b"ATH1", b"ATFCSH18DA10F1", b"ATFCSD300000", b"ATFCSM1"):
            await send(cmd+b"\r", b"OK")
        await send(b"0100\r", b"18 DA F1 10 06 41 00 08 3E 80 01")
        for cmd in (b"ATMA", b"ATMRF1", b"ATMT10"):
            await client.write_gatt_char(service.replace("fff0", "fff2"), cmd+b"\r", response=True)
            await asyncio.sleep(.2)
            await send(b"\r", b"STOPPED")
    print("BLE 29-bit virtual reply, flow setup and monitor controls passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
    args = parser.parse_args()
    gateway = Gateway(args.address, args.cert)
    gateway.login(getpass.getpass())
    try:
        before = gateway.request("status", {})
        e = before["elm"]
        assert e["enabled"] and e["mode"] == "virtual" and not e["lua"] and e["version"] == 3
        assert e["listening"] and e["advertising"] and not e["tcpClient"] and not e["bleClient"]
        assert all(b["ready"] and b["listen"] and not b["rx"] and b["rate"] == 500000 for b in before["buses"])
        with socket.create_connection((args.address, 35000), timeout=5) as conn:
            tcp(conn)
        asyncio.run(bluetooth())
        time.sleep(1)
        after = gateway.request("status", {})
        print(after["elm"])
        assert [b["tx"] for b in before["buses"]] == [b["tx"] for b in after["buses"]]
        assert after["elm"]["listening"] and not after["elm"]["tcpClient"]
        assert after["revision"] == before["revision"] and after["running"] == before["running"]
        print("CAN TX unchanged, project intact and TCP ready")
    finally:
        gateway.request("logout", {})


if __name__ == "__main__":
    main()
