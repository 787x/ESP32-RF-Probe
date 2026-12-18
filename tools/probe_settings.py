"""Revision-checked, credential-free RP1 settings bundles. Each object commits separately."""
import json

FIELDS = {
    "jobs": ("id name endMinute cooldownS conflict priority missPolicy graceMin maxRetries retryS",
             "enabled mask durationS periodS minute days trigger threshold holdS rounds action targetId"),
    "targets": ("id name ackTopic types protocol band channel",
                "enabled url topic port timeoutMs periodS retryS batch format source client ackMode"),
}


async def checked(client, cmd, **params):
    result = await client.call(cmd, **params)
    if result["error"]:
        raise RuntimeError(f"{cmd}: {result['message']}. Read settings before retrying.")
    return result


def editable(group, item):
    common, secondary = FIELDS[group]
    keys = common.split() + (secondary.split() if item["id"] else [])
    row = {k:item[k] for k in keys}
    if "enabled" in row:
        row["enabled"] = bool(row["enabled"])
    return row


async def snapshot(client):
    cfg = await checked(client, "config")
    rev = cfg["rev"]
    data = dict(format="RP1-settings-1", text=cfg["text"])
    tokens = set()
    for key, cmd in [("jobs", "jobs.list"), ("targets", "targets.list"), ("profiles", "beacon.list")]:
        result = await checked(client, cmd)
        if result["rev"] != rev:
            raise ValueError("revision changed during backup")
        if key == "targets":
            tokens = {row["id"] for row in result[key] if row["hasToken"]}
        data[key] = [editable(key, row) for row in result[key]] if key in FIELDS else result[key]
    data["tokenSlots"] = sorted(tokens)
    return rev, data


def indexed(rows, limit):
    result = {}
    for row in rows:
        i = row["id"]
        if type(i) is not int or not 0 <= i < limit or i in result:
            raise ValueError("invalid slot ID")
        result[i] = row
    return result


def changes(current, wanted):
    if wanted.keys() != current.keys() or wanted["format"] != "RP1-settings-1":
        raise ValueError("invalid settings bundle")
    if current["tokenSlots"] != wanted["tokenSlots"]:
        raise ValueError("provision target credentials separately before restoring")
    def config(data):
        return dict(line.split("=", 1) for line in data["text"].splitlines())
    now, new = config(current), config(wanted)
    for k, ssid in [("net.key", "net.ssid"), ("net.key2", "net.backup"), ("net.apkey", "net.ap")]:
        if new.get(k) or (now.get(ssid) and new.get(ssid) != now[ssid]):
            raise ValueError("configure SSIDs and credentials together before restoring")
    indexed(wanted["profiles"], 32)
    if current["profiles"] != wanted["profiles"]:
        yield "beacon.replace", {"profiles":wanted["profiles"]}
    for group, limit in [("targets", 4), ("jobs", 8)]:
        old, rows = indexed(current[group], limit), indexed(wanted[group], limit)
        if 0 not in rows:
            raise ValueError("missing primary slot")
        if group == "targets":
            for i in current["tokenSlots"]:
                if i == 0:
                    changed = any(now.get(k) != new.get(k) for k in ("target.url", "target.port"))
                else:
                    changed = i not in rows or any(old[i][k] != rows[i][k] for k in ("url", "port"))
                if changed:
                    raise ValueError("refusing to reuse a token for a different endpoint")
        for i, row in rows.items():
            if editable(group, row) != row:
                raise ValueError("unexpected fields")
            if row != old.get(i):
                yield group+".set", row
        for i in sorted(old.keys() - rows.keys()):
            yield group+".delete", dict(id=i)
    if current["text"] != wanted["text"]:
        yield "import", dict(text=wanted["text"], keepSecrets=True)


async def backup(client, path):
    rev, data = await snapshot(client)
    with path.open("x", encoding="utf8") as f:
        json.dump(data, f, ensure_ascii=False, indent=2)
    return dict(error=0, rev=rev, profiles=len(data["profiles"]), secrets=False)


async def restore(client, path):
    wanted = json.loads(path.read_text("utf8"))
    rev, current = await snapshot(client)
    plan = list(changes(current, wanted))
    if plan:
        await checked(client, "validateImport", text=wanted["text"], keepSecrets=True, rev=rev)
    for cmd, params in plan:
        rev = (await checked(client, cmd, rev=rev, **params))["rev"]
    final, actual = await snapshot(client)
    if final != rev or actual != wanted:
        raise ValueError("readback differs. Inspect device and retry from the latest revision.")
    return dict(error=0, rev=rev, commits=len(plan), verified=True)
