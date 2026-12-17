"""Provision one USB device. Generated private keys never leave memory except via USB."""
import argparse
import asyncio
import datetime as dt
import hashlib
import ipaddress
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from probe import Client


def generate(host):
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, host)])
    try:
        san = x509.IPAddress(ipaddress.ip_address(host))
    except ValueError:
        san = x509.DNSName(host)
    now = dt.datetime.now(dt.timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
            .serial_number(x509.random_serial_number()).public_key(key.public_key())
            .not_valid_before(now - dt.timedelta(days=1))
            .not_valid_after(now + dt.timedelta(days=365))
            .add_extension(x509.SubjectAlternativeName([san]), critical=False)
            .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
            .sign(key, hashes.SHA256()))
    pem = serialization.Encoding.PEM
    return (cert.public_bytes(pem).decode(),
            key.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()).decode())


async def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("port")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--generate", metavar="HOST")
    group.add_argument("--import-pair", nargs=2, type=Path, metavar=("CERT", "KEY"))
    parser.add_argument("--public", type=Path, help="new public certificate output file")
    args = parser.parse_args()
    if args.port.startswith(("http:", "https:", "ble:")):
        parser.error("USB only")
    cert, key = generate(args.generate) if args.generate else [p.read_text() for p in args.import_pair]
    expected = x509.load_pem_x509_certificate(cert.encode()).fingerprint(hashes.SHA256()).hex()
    if args.public:
        with args.public.open("x") as f:
            f.write(cert)
    async with Client(args.port) as c:
        r = await c.call("tls.install", cert=cert, key=key, confirm="REPLACE TLS")
        if r.get("nextSHA256") != expected or r["error"]:
            raise RuntimeError(r.get("message", "fingerprint mismatch"))
        print("SHA-256", expected, "verified. Reboot to activate.")


if __name__ == "__main__":
    asyncio.run(main())
