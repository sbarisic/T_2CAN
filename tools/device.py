"""Provision a private USB identity for one H784, independent of the public app."""
import argparse
import hashlib
import struct
import datetime as dt
from pathlib import Path
import ipaddress
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID

parser = argparse.ArgumentParser()
parser.add_argument("--dir", type=Path, required=True, help="private folder for this board")
parser.add_argument("--migrate", action="store_true", help="reuse the original v1 certificate and key")
args = parser.parse_args()
root = args.dir
root.mkdir(exist_ok=True, parents=True)
cert, key = root / "cert.pem", root / "key.pem"
if args.migrate and not (key.exists() and cert.exists()):
    raise SystemExit("Migration needs the existing cert.pem and key.pem")
if not key.exists() and not cert.exists():
    k = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "T2CAN")])
    now = dt.datetime.now(dt.timezone.utc)
    c = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
         .public_key(k.public_key()).serial_number(x509.random_serial_number())
         .not_valid_before(now - dt.timedelta(days=1)).not_valid_after(now + dt.timedelta(days=3650))
         .add_extension(x509.SubjectAlternativeName([x509.DNSName("t2can.local"),
                        x509.IPAddress(ipaddress.ip_address("192.168.4.1"))]), False)
         .sign(k, hashes.SHA256()))
    key.write_bytes(k.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                   serialization.NoEncryption()))
    cert.write_bytes(c.public_bytes(serialization.Encoding.PEM))
c = x509.load_pem_x509_certificate(cert.read_bytes())
if c.public_key() != serialization.load_pem_private_key(key.read_bytes(), None).public_key():
    raise SystemExit("Key does not match certificate")
fingerprint = c.fingerprint(hashes.SHA256()).hex()
def fixed(data, n):
    if len(data) >= n:
        raise ValueError("identity exceeds field size")
    return data.ljust(n, bytes(1))

payload = (struct.pack("<II", 0x324E4143, int(args.migrate)) + fixed(cert.read_bytes(), 2048)
           + fixed(key.read_bytes(), 1024) + fixed(fingerprint.encode(), 68))
(root / "identity.bin").write_bytes(payload + hashlib.sha256(payload).digest())
print("T2CAN TLS SHA256", fingerprint)
