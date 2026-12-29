"""HTTPS checks on an isolated, listen-only H784. --interrupt deliberately pauses service."""
import argparse
import getpass
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from update import Gateway

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("address")
p.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
p.add_argument("--password-file", type=Path)
p.add_argument("--interrupt", type=Path, metavar="APP.bin")
args = p.parse_args()
client = Gateway(args.address, args.cert)
setup = client.request("setup")
assert list(setup) == ["setup_required"]
client.request("firmware", expected=401)
client.request("firmware/rollback", {}, 401)
client.request("firmware", b"", 401)
if setup["setup_required"]:
    client.request("status", {}, 401)
    print("New board setup gate PASS. This check does not claim the gateway.")
    sys.exit()

password = args.password_file.read_text().rstrip("\r\n") if args.password_file else getpass.getpass()
client.login(password)
before = client.request("firmware")
status = client.request("status", {})
assert all(b["ready"] and b["listen"] for b in status["buses"])
assert not status["preview"] and before["phase"] == "idle"
client.request("setup", {}, 409)
client.request("firmware/rollback", {"build": "outdated"}, 409)
client.request("firmware", b"", 422)
client.request("firmware", {}, 415)
print("Authentication, duplicate enrollment and header guards PASS")

if args.interrupt:
    app = args.interrupt.read_bytes()
    assert len(app) > 32768
    client.request("firmware", bytes(4096), 422)
    client.request("firmware", app[:8192], 422)
    # Force an incorrect appended hash without changing the app code.
    client.request("firmware", app[:-1] + bytes([app[-1] ^ 1]), 422)
    c = client.connect()
    try:
        c.putrequest("POST", "/api/v1/firmware")
        c.putheader("Authorization", "Bearer " + client.token)
        c.putheader("Content-Type", "application/octet-stream")
        c.putheader("Content-Length", str(len(app)))
        c.endheaders()
        c.send(app[:32768])
        time.sleep(0.25)
        assert client.request("firmware")["phase"] == "uploading"
        client.request("firmware/rollback", {}, 409)
        client.request("send", {"bus": 0, "id": 123, "data": "FF"}, 409)
    finally:
        c.close()
    time.sleep(5)
    after = client.request("firmware")
    assert after["running"] == before["running"] and after["previous"] == before["previous"]
    assert after["phase"] == "idle" and after["last_result"] == "upload_interrupted"
    current = client.request("status", {})
    for key in ["running", "revision", "active", "draft", "previous", "ssid"]:
        assert current[key] == status[key], key
    print("Malformed, truncated, corrupt and interrupted uploads PASS")
client.request("logout", {})
client.request("firmware", expected=401)
print("Session revocation PASS")
