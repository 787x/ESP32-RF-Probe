"""Verify one raw Beacon or a classic pcap capture against a PR5 profile."""
import argparse
import json
from pathlib import Path
import struct
import zlib


def require(condition, why):
    if not condition:
        raise ValueError(why)


def parse(frame):
    require(36 <= len(frame) <= 2346, "invalid management frame size")
    fc, = struct.unpack_from("<H", frame)
    require(fc == 0x80, "expected unprotected Beacon")
    require(frame[4:10] == b"\xff"*6 and frame[10:16] == frame[16:22]
            and not frame[10] & 1 and any(frame[10:16]), "invalid addresses")
    interval, capability = struct.unpack_from("<HH", frame, 32)
    require(interval == 100 and capability in (1, 17), "interval or capability mismatch")
    ies = {}
    offset = 36
    while offset < len(frame):
        require(offset + 2 <= len(frame), "truncated IE header")
        tag, size = frame[offset:offset+2]
        offset += 2
        require(tag not in ies and offset + size <= len(frame), "duplicate or truncated IE")
        ies[tag] = frame[offset:offset+size]
        offset += size
    secure = bool(capability & 16)
    require(len(ies.get(7,b"")) == 6, "missing or malformed Country IE")
    channel = ies[7][3]
    five = channel in (36,40,44,48)
    require(five or 1 <= channel <= 11, "unsupported test channel")
    expected = [0,1,5,7] if five else [0,1,3,5,7]
    require(list(ies) == expected + ([48] if secure else []), "unexpected IE layout")
    rates = [(x & 127, bool(x & 128)) for x in ies[1]]
    expected_rates = ([(r, r in (12,24,48)) for r in (12,18,24,36,48,72,96,108)]
                      if five else [(r,True) for r in (2,4,11,22)])
    require(len(ies[0]) <= 32 and rates == expected_rates, "SSID or rates")
    if not five:
        require(ies[3] == bytes([channel]), "invalid DS channel")
    require(ies[5] == bytes.fromhex("00010000"), "invalid TIM")
    country = ies[7][:3].decode("ascii")
    require(len(country) == 3 and country[:2].isalpha() and country[:2].isupper()
            and country[2] in " IO", "invalid country syntax")
    require(ies[7][3:] == bytes([channel, 1, 0]), "unexpected country triplet")
    if secure:
        version, group, pairs, cipher, akms, auth, caps = struct.unpack("<H4sH4sH4sH", ies[48])
        require(version == pairs == akms == 1 and caps == 0 and
                group == cipher == bytes.fromhex("000fac04") and
                auth == bytes.fromhex("000fac02"), "expected WPA2 PSK/CCMP declaration")
    return dict(ssid=ies[0].decode("utf8"), hidden=not ies[0], country=country,
                channel=channel, band=5 if five else 2.4, rsn=secure, bssid=frame[16:22].hex(":"))


def verify(frame, profile):
    got = parse(frame)
    for key in ("ssid", "country", "channel", "hidden", "rsn"):
        expected = "" if key == "ssid" and profile["hidden"] else profile[key]
        require(got[key] == expected, f"{key} mismatch")
    return got


def packets(stream):
    header = stream.read(24)
    require(len(header) == 24, "truncated pcap")
    endian = {b"\xd4\xc3\xb2\xa1":"<", b"\xa1\xb2\xc3\xd4":">",
              b"\x4d\x3c\xb2\xa1":"<", b"\xa1\xb2\x3c\x4d":">"}.get(header[:4])
    require(endian, "classic pcap required")
    link, = struct.unpack_from(endian+"I", header, 20)
    require(link in (105, 127), "expected 802.11 or radiotap")
    while record := stream.read(16):
        require(len(record) == 16, "truncated record header")
        length, original = struct.unpack_from(endian+"II", record, 8)
        require(length == original and 0 < length <= 65535, "truncated or oversized record")
        data = stream.read(length)
        require(len(data) == length, "truncated packet")
        if link == 127:
            require(len(data) >= 8 and data[0] == 0, "invalid radiotap")
            size, = struct.unpack_from("<H", data, 2)
            require(8 <= size <= len(data), "invalid radiotap length")
            data = data[size:]
        yield data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("profiles", type=Path, help="JSON array exported by the probe")
    parser.add_argument("index", type=int)
    parser.add_argument("--pcap", action="store_true")
    parser.add_argument("--bssid", help="required for capture, e.g. 02:00:00:00:00:01")
    parser.add_argument("--fcs", action="store_true", help="packets include an IEEE CRC32 trailer")
    args = parser.parse_args()
    if args.pcap and not args.bssid:
        parser.error("--pcap needs --bssid")
    selected = [p for p in json.loads(args.profiles.read_text("utf8")) if p["id"] == args.index]
    require(len(selected) == 1, "missing or duplicate index")
    count = 0
    with args.file.open("rb") as f:
        for packet in packets(f) if args.pcap else [f.read(2351)]:
            if args.pcap and packet[:1] != b"\x80":
                continue
            if args.bssid and packet[16:22].hex(":") != args.bssid.lower():
                continue
            if args.fcs:
                require(len(packet) >= 4 and zlib.crc32(packet[:-4]) ==
                        int.from_bytes(packet[-4:], "little"), "FCS mismatch")
                packet = packet[:-4]
            result = verify(packet, selected[0])
            count += 1
    require(count, "no matching Beacon")
    print(json.dumps(dict(source="pcap" if args.pcap else "raw", count=count, last=result)))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, struct.error) as exc:
        raise SystemExit(f"FAIL: {exc}")
