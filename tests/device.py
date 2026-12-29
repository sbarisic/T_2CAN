"""Opt-in acceptance test for a new, isolated, listen-only gateway on a trusted LAN."""
import argparse
from pathlib import Path
import http.client
import json
import ssl
import time
import getpass
import websocket

p = argparse.ArgumentParser()
p.add_argument("address")
p.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
p.add_argument("--password-file", type=Path)
p.add_argument("--exercise", action="store_true", help="on a fresh board, replace draft and activate the Corsa example")
args = p.parse_args()
pem = args.cert.read_text()
pin = ssl.PEM_cert_to_DER_cert(pem)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.check_hostname = False
ctx.load_verify_locations(cadata=pem)
ctx.verify_flags |= ssl.VERIFY_X509_PARTIAL_CHAIN
client = http.client.HTTPSConnection(args.address, context=ctx, timeout=12)
token = ""
def post(action, body=None, code=200):
    if not client.sock:
        client.connect()
        if client.sock.getpeercert(True) != pin:
            raise RuntimeError("Device certificate mismatch")
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = "Bearer " + token
    client.request("POST", "/api/v1/" + action, json.dumps(body or {}), headers)
    r = client.getresponse()
    data = json.loads(r.read())
    if r.status != code:
        raise RuntimeError(f"{action} failed ({r.status}) {data.get('error', '')}")
    return data

post("status", code=401)
password = args.password_file.read_text().strip() if args.password_file else getpass.getpass()
token = post("login", {"password": password})["token"]
status = post("status")
print("Signed in · revision", status["revision"], "uptime", status["uptime"], flush=True)
assert all(bus["ready"] and bus["listen"] for bus in status["buses"]), "Use listen-only on both buses"
client.request("GET", "/")
page = client.getresponse().read()
assert page.rstrip(b"\0\r\n") == Path("web/index.html").read_bytes().rstrip(b"\r\n")
print("Embedded UI matches local file", len(page), "bytes", flush=True)
ws = websocket.create_connection("wss://" + args.address + "/stream", timeout=8,
        sslopt={"context":ctx, "check_hostname":False})
assert ws.sock.getpeercert(True) == pin
def poll():
    ws.send(json.dumps(dict(token=token)))
    return json.loads(ws.recv())
assert "cursor" in poll()
print("WSS authenticated",flush=True)
project = post("project")
revision = project["revision"]
post("check", {"revision": revision})
assert "listen" in post("send", {"bus":0, "id":123,"data":"AB"},400)["error"]
assert "listen" in post("request", {"bus":1, "id":0x7e0, "rx":0x7e8, "data":"010C"},400)["error"]
assert "listen" in post("functional", {"bus":0, "data":"010C", "responders":[{"tx":0x7e0,"rx":0x7e8}]},400)["error"]
print("Syntax and listen-only guards passed",flush=True)
if args.exercise:
    sample = json.loads(Path("examples/corsa/project.json").read_text())
    assert project["files"] == sample and project["active"] == -1, "Only run on an untouched project store"
    def change(action, **kw):
        global revision
        r = post(action,dict(revision=revision,**kw))
        revision = r["revision"]
        return r
    post("save",dict(revision=revision-1,files=sample),400)
    change("save", files={"main":"exports.check = function(v) return v end"})
    assert change("activate")["running"]
    assert post("invoke", dict(name="check",arg="ready"))=="ready"
    change("save",files={"main":"invalid ###"})
    post("activate",dict(revision=revision),400)
    assert post("invoke", dict(name="check",arg="survived"))=="survived"
    change("save",files={"main":"timer.every(15, function() while true do end end)"})
    change("preview")
    time.sleep(.2)
    s=post("status")
    assert s["running"] and not s["preview"]
    assert post("invoke", dict(name="check",arg="live"))=="live"
    print("Stale edits, bad activation and preview loop contained",flush=True)
    change("save",files={"main":"can.periodic(CAN_B, 0x321, 'abc', 50, false)"})
    change("preview")
    time.sleep(.2)
    data=poll()
    assert any(e.get("kind")=="would_send" and e["data"]=="616263" for e in data["events"]),data
    assert not any(e.get("kind")=="tx" for e in data["events"])
    change("end-preview")
    change("save",files=sample)
    change("activate")
    assert post("invoke",dict(name="rpm"))=="stale"
    assert change("rollback")["running"]
    assert post("invoke",dict(name="check",arg="ok"))=="ok"
    change("rollback")
    assert post("invoke",dict(name="rpm"))=="stale"
    print("Preview frames, activation and both rollbacks passed",flush=True)
print("Device status",post("status"))
ws.close()
post("logout")
post("status",code=401)
print("PASS")
