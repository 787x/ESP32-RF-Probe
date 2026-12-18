"""Extend the PR4 acceptance checks with PR5 counters, stronger verdicts, and a privacy-limited trace."""
import json
from pathlib import Path
import sys
from pr4_summary import summarize

path = Path(sys.argv[1])
report = summarize(path)
rows = [json.loads(line) for line in path.read_text("utf8").splitlines()]
start, end = rows[0], rows[-2]
samples = [r for r in rows if "live" in r]
expected_ver = sys.argv[3] if len(sys.argv) > 3 else start["firmware"]
assert start["firmware"] == end["firmware"] == expected_ver, f"firmware mismatch: {start['firmware']} / {end['firmware']}"
assert not any(s["beaconBusy"] for s in samples)
assert all(s["writeErrors"] == s["eraseErrors"] == 0 for s in samples)
assert end["phase"] == 0, f"final phase not idle: {end['phase']}"
assert start["generation"] == end["generation"], "history generation changed unexpectedly"
for k in ("ack0", "ack1", "ack2", "ack3"):
    assert start.get(k) == end.get(k), f"{k} changed unexpectedly during soak"
# Verify all 3 radio protocols accumulated listen time
radio_deltas = {
    r_end["protocol"]: int(r_end["listen"]) - int(r_start["listen"])
    for r_start, r_end in zip(start["radio"], end["radio"])
}
assert radio_deltas.get(1, 0) > 0, "Wi-Fi listen time did not grow"
assert radio_deltas.get(2, 0) > 0, "BLE listen time did not grow"
assert radio_deltas.get(3, 0) > 0 or radio_deltas.get(4, 0) > 0, "802.15.4/ED listen time did not grow"
assert any(1 <= ch <= 14 for ch in report["observedChannels"]), "no 2.4 GHz channels observed"
assert any(ch > 14 for ch in report["observedChannels"]), "no 5 GHz channels observed"
report["firmware"] = end["firmware"]
report["radioListenDeltaUs"] = radio_deltas
report["peaks"] = {k: max(r[k] for r in samples) for k in samples[0] if k.endswith("Peak")}
report["delta"] = {k: int(end[k]) - int(start[k]) for k in (
    "eraseErrors", "recoveryErrors", "driverAllocFailures", "releaseErrors", "partialBatches",
    "missingBatches", "usbBytesRx", "usbBytesTx", "usbRxErrors", "usbTxErrors", "usbDrops", "gattDrops")}
assert report["delta"]["recoveryErrors"] == 0, "recoveryErrors grew during soak"
assert report["delta"]["releaseErrors"] == 0, "releaseErrors grew during soak"
report["minimumInternalAtEnd"] = end["minInternal"]
report["stackAndMemoryMin"]["minInternal"] = min(end["minInternal"], report["stackAndMemoryMin"]["minInternal"])
report["stackAndMemoryMin"]["minPsram"] = min(end["minPsram"], report["stackAndMemoryMin"]["minPsram"])
report["counterReset"] = any(int(b["uptime"]) <= int(a["uptime"])
                             for a, b in zip([start] + samples, samples + [end]))
assert not report["counterReset"]
print(json.dumps(report, indent=2))
if len(sys.argv) > 2:
    keys = ("uptime phase mask managementWindow high internal minInternal internalLargest minPsram "
            "rpcStack usbStack ioStack radioStack parserStack historyStack writeErrors eraseErrors "
            "drops accepted live channels bleConnected usbDrops gattDrops").split()
    with Path(sys.argv[2]).open("w", encoding="utf8") as out:
        for r in [start] + samples + [end]:
            print(json.dumps({k: r[k] for k in keys if k in r}, separators=(",", ":")), file=out)
