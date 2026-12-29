"""Pinned HTTPS client for a commissioned T-2CAN. Run from the project root."""
import argparse
import getpass
import hashlib
import http.client
import json
from pathlib import Path
import ssl
import time


class Gateway:
    def __init__(self, address, cert):
        self.address = address
        pem = Path(cert).read_text(encoding="ascii")
        self.pin = ssl.PEM_cert_to_DER_cert(pem)
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        self.context.check_hostname = False
        self.context.load_verify_locations(cadata=pem)
        self.context.verify_flags |= ssl.VERIFY_X509_PARTIAL_CHAIN
        self.token = ""

    def connect(self):
        client = http.client.HTTPSConnection(self.address, context=self.context, timeout=180)
        client.connect()
        if client.sock.getpeercert(binary_form=True) != self.pin:
            client.close()
            raise RuntimeError("Device certificate changed")
        return client

    def request(self, name, data=None, expected=200):
        client = self.connect()
        try:
            headers = {}
            if self.token:
                headers["Authorization"] = "Bearer " + self.token
            if isinstance(data, bytes):
                headers["Content-Type"] = "application/octet-stream"
            elif data is not None:
                data = json.dumps(data).encode()
                headers["Content-Type"] = "application/json"
            client.request("GET" if data is None else "POST", "/api/v1/" + name, data, headers)
            reply = client.getresponse()
            result = json.loads(reply.read())
            if reply.status != expected:
                reason = result.get("error", "") if isinstance(result, dict) else ""
                raise RuntimeError(f"{name} returned HTTP {reply.status} {reason}")
            return result
        finally:
            client.close()

    def login(self, password):
        self.token = self.request("login", {"password": password})["token"]

    def confirm(self, pending, password):
        self.token = ""
        time.sleep(4)
        for _ in range(20):
            try:
                if self.request("setup")["setup_required"]:
                    raise RuntimeError("Unexpected password reset")
                self.login(password)
                result = self.request("firmware")
                if result["phase"] != "idle":
                    time.sleep(1)
                    continue
                print(json.dumps(result, indent=2))
                if (result["operation"] != pending["operation"]
                        or result["running"] != pending["target"]
                        or result["last_result"] not in ("installed", "restored")):
                    raise RuntimeError("The requested firmware did not start or was rolled back")
                return
            except ssl.SSLError:
                raise
            except (OSError, http.client.HTTPException):
                time.sleep(2)
        raise RuntimeError("Update unconfirmed. Check the station or fallback address before retrying.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("--cert", type=Path, default=Path(".local/cert.pem"))
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--install", type=Path, metavar="APP.bin")
    action.add_argument("--rollback", action="store_true")
    args = parser.parse_args()
    client = Gateway(args.address, args.cert)
    if client.request("setup")["setup_required"]:
        parser.error("Set the administrator password in the web interface first.")
    password = getpass.getpass("Administrator password: ")
    client.login(password)
    try:
        state = client.request("firmware")
        print(json.dumps(state, indent=2))
        if not (args.rollback or args.install):
            return
        if args.install:
            if not 4096 <= args.install.stat().st_size <= state["max_bytes"]:
                parser.error("Invalid image length")
            image = args.install.read_bytes()
            print("SHA-256", hashlib.sha256(image).hexdigest())
        elif not state["previous"]:
            parser.error("No rollback target")
        if input("CAN will pause. With the vehicle parked and power stable, type INSTALL to restart: ") != "INSTALL":
            return
        if args.install:
            pending = client.request("firmware", image, 202)
        else:
            pending = client.request("firmware/rollback", {"build": state["previous"]["build"]}, 202)
        print("Accepted", pending["operation"])
        client.confirm(pending, password)
    finally:
        if client.token:
            try:
                client.request("logout", {})
            except (OSError, http.client.HTTPException, RuntimeError):
                pass


if __name__ == "__main__":
    main()
