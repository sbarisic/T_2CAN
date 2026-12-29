"""Provision a new board through its USB console. Run with IDF's Python."""
import argparse
import getpass
import json
import re
import time
import sys
import serial
p=argparse.ArgumentParser()
p.add_argument('port')
p.add_argument('--join',metavar='SSID')
p.add_argument('--key',action='store_true',help='show the USB setup key locally')
args=p.parse_args()
with serial.Serial(args.port,115200,timeout=.15,write_timeout=2) as dev:
    dev.rts=dev.dtr=False
    time.sleep(.5)
    if args.key:
        dev.write(b'\nsetup\n')
        data=dev.read(4096)
        k=re.search(rb'T2CAN setup key ([A-F0-9]{24})',data)
        if not k:
            dev.write(b'\nsetup\n')
            time.sleep(.4)
            k=re.search(rb'T2CAN setup key ([A-F0-9]{24})',dev.read(4096))
        if not k:sys.exit('No reply. Check port and firmware.')
        print('Setup key',k[1].decode())
        dev.write(b'\nfingerprint\n')
        time.sleep(.2)
        match=re.search(rb'TLS SHA256 ([a-f0-9]{64})',dev.read(4096))
        if match: print("TLS SHA256",match[1].decode())
    if args.join:
        pw=getpass.getpass('Network password: ') if sys.stdin.isatty() else sys.stdin.readline().rstrip('\r\n')
        if len(pw.encode())>63 or len(args.join.encode())>32:sys.exit('Invalid SSID or password length')
        message=json.dumps({'ssid':args.join,'pass':pw},ensure_ascii=False).encode()
        dev.write(b'\njoin '+message+b'\n')
        end=time.time()+24
        pending=b''
        while time.time()<end:
            pending+=dev.read(4096)
            while b'\n' in pending:
                line,pending=pending.split(b'\n',1)
                if b'T2CAN join' in line or b'net: ' in line or b'station https://' in line or b'fallback T2CAN-' in line:
                    print(line.decode(errors='replace').strip().replace(pw,'[redacted]') if pw else line.decode(errors='replace'))
                if b'station https://' in line:sys.exit(0)
        sys.exit('No station address reported. Check network settings or the fallback AP.')
