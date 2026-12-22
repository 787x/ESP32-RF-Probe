"""Revision-checked, credential-free RP1 settings bundles. Each object commits separately."""
import json

FIELDS = {
    "jobs": ("id name endMinute cooldownS conflict priority missPolicy graceMin maxRetries retryS",
             "enabled mask durationS periodS minute days trigger threshold holdS rounds action targetId"),
    "targets": ("id name ackTopic types protocol band channel",
                "enabled url topic port timeoutMs periodS retryS batch format source client ackMode"),
}
PROFILE_KEYS = {"id", "name", "ssid", "country", "note", "enabled", "hidden", "rsn", "channel", "seconds"}
VALID_CHANNELS = set(range(1, 12)) | {36, 40, 44, 48}
SECRET_KEYS = ("net.key", "net.key2", "net.apkey")


async def checked(client, cmd, **params):
    result = await client.call(cmd, **params)
    if result["error"]:
        raise RuntimeError(f"{cmd}: {result['message']}. Read settings before retrying.")
    return result


def editable(group, item):
    common, secondary = FIELDS[group]
    keys = common.split() + (secondary.split() if item["id"] else [])
    row = {k: item[k] for k in keys}
    if "enabled" in row:
        row["enabled"] = bool(row["enabled"])
    return row


def parse_config_text(text):
    if not isinstance(text, str) or not text.strip():
        raise ValueError("invalid config text")
    out = {}
    for line in text.splitlines():
        if not line:
            continue
        if "=" not in line:
            raise ValueError(f"malformed config line: {line!r}")
        k, v = line.split("=", 1)
        if k in out:
            raise ValueError(f"duplicate config key: {k}")
        out[k] = v
    return out


def validate_profile(row):
    if not isinstance(row, dict) or set(row.keys()) != PROFILE_KEYS:
        raise ValueError("invalid profile keys")
    if type(row["id"]) is not int or not 0 <= row["id"] < 32:
        raise ValueError("invalid profile id")
    for key, mn, mx in [("name", 1, 16), ("ssid", 1, 32), ("note", 0, 32)]:
        val = row[key]
        if not isinstance(val, str):
            raise ValueError(f"profile {key} must be string")
        raw = val.encode("utf8")
        if not mn <= len(raw) <= mx or any(b < 32 or b == 127 for b in raw):
            raise ValueError(f"invalid profile {key}")
    cc = row["country"]
    if (not isinstance(cc, str) or len(cc) != 3 or not cc[:2].isascii() or
            not cc[:2].isalpha() or not cc[:2].isupper() or cc[2] not in " IO"):
        raise ValueError("invalid profile country IE")
    if type(row["channel"]) is not int or row["channel"] not in VALID_CHANNELS:
        raise ValueError("invalid profile channel")
    if type(row["seconds"]) is not int or not 1 <= row["seconds"] <= 120:
        raise ValueError("invalid profile seconds")
    for key in ("enabled", "hidden", "rsn"):
        if type(row[key]) is not bool:
            raise ValueError(f"profile {key} must be boolean")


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
    if not isinstance(rows, list):
        raise ValueError("expected list")
    result = {}
    for row in rows:
        if not isinstance(row, dict) or "id" not in row:
            raise ValueError("invalid slot object")
        i = row["id"]
        if type(i) is not int or not 0 <= i < limit or i in result:
            raise ValueError("invalid slot ID")
        result[i] = row
    return result


def validate_target_row(i, row):
    if not isinstance(row.get("name"), str) or len(row["name"].encode("utf8")) > 24:
        raise ValueError(f"invalid targets[{i}].name")
    if not isinstance(row.get("ackTopic"), str) or len(row["ackTopic"].encode("utf8")) > 64:
        raise ValueError(f"invalid targets[{i}].ackTopic")
    if i > 0:
        if type(row.get("enabled")) is not bool:
            raise ValueError(f"invalid targets[{i}].enabled")
        if not isinstance(row.get("url"), str) or len(row["url"].encode("utf8")) > 160:
            raise ValueError(f"invalid targets[{i}].url")
        if type(row.get("port")) is not int or not 1 <= row["port"] <= 65535:
            raise ValueError(f"invalid targets[{i}].port")
        if type(row.get("timeoutMs")) is not int or not 500 <= row["timeoutMs"] <= 30000:
            raise ValueError(f"invalid targets[{i}].timeoutMs")
        if type(row.get("periodS")) is not int or not 1 <= row["periodS"] <= 86400:
            raise ValueError(f"invalid targets[{i}].periodS")
        if type(row.get("retryS")) is not int or not 1 <= row["retryS"] <= 3600:
            raise ValueError(f"invalid targets[{i}].retryS")
        if type(row.get("batch")) is not int or not 1 <= row["batch"] <= 32:
            raise ValueError(f"invalid targets[{i}].batch")
        if type(row.get("client")) is not int or not 0 <= row["client"] <= 3:
            raise ValueError(f"invalid targets[{i}].client")


def validate_job_row(i, row):
    if not isinstance(row.get("name"), str) or len(row["name"].encode("utf8")) > 24:
        raise ValueError(f"invalid jobs[{i}].name")
    if type(row.get("endMinute")) is not int or not 0 <= row["endMinute"] <= 1440:
        raise ValueError(f"invalid jobs[{i}].endMinute")
    if type(row.get("priority")) is not int or not 0 <= row["priority"] <= 255:
        raise ValueError(f"invalid jobs[{i}].priority")
    if i > 0:
        if type(row.get("enabled")) is not bool:
            raise ValueError(f"invalid jobs[{i}].enabled")
        if type(row.get("mask")) is not int or not 1 <= row["mask"] <= 7:
            raise ValueError(f"invalid jobs[{i}].mask")
        if type(row.get("minute")) is not int or not 0 <= row["minute"] <= 1439:
            raise ValueError(f"invalid jobs[{i}].minute")
        if type(row.get("days")) is not int or not 0 <= row["days"] <= 127:
            raise ValueError(f"invalid jobs[{i}].days")


def normalize_bundle(bundle):
    return {
        "format": bundle["format"],
        "text": parse_config_text(bundle["text"]),
        "jobs": sorted(bundle["jobs"], key=lambda r: r["id"]),
        "targets": sorted(bundle["targets"], key=lambda r: r["id"]),
        "profiles": sorted(bundle["profiles"], key=lambda r: r["id"]),
        "tokenSlots": sorted(bundle["tokenSlots"]),
    }


def changes(current, wanted):
    if not isinstance(wanted, dict) or wanted.keys() != current.keys() or wanted["format"] != "RP1-settings-1":
        raise ValueError("invalid settings bundle")
    if (not isinstance(wanted["tokenSlots"], list) or
            any(type(i) is not int or not 0 <= i < 4 for i in wanted["tokenSlots"])):
        raise ValueError("invalid tokenSlots")
    if sorted(set(wanted["tokenSlots"])) != wanted["tokenSlots"]:
        raise ValueError("duplicate or unsorted tokenSlots")
    if current["tokenSlots"] != wanted["tokenSlots"]:
        raise ValueError("provision target credentials separately before restoring")
    now, new = parse_config_text(current["text"]), parse_config_text(wanted["text"])
    for k, ssid in [("net.key", "net.ssid"), ("net.key2", "net.backup"), ("net.apkey", "net.ap")]:
        if new.get(k):
            raise ValueError(f"refusing to restore bundle containing secret key {k}")
        if now.get(ssid) and new.get(ssid) != now[ssid]:
            raise ValueError("configure SSIDs and credentials together before restoring")
    profiles = indexed(wanted["profiles"], 32)
    for row in profiles.values():
        validate_profile(row)

    old_targets, new_targets = indexed(current["targets"], 4), indexed(wanted["targets"], 4)
    old_jobs, new_jobs = indexed(current["jobs"], 8), indexed(wanted["jobs"], 8)
    if 0 not in new_targets or 0 not in new_jobs:
        raise ValueError("missing primary slot")

    for i in current["tokenSlots"]:
        if i == 0:
            changed = any(now.get(k) != new.get(k) for k in ("target.url", "target.port"))
        else:
            changed = i not in new_targets or any(old_targets[i][k] != new_targets[i][k] for k in ("url", "port"))
        if changed:
            raise ValueError("refusing to reuse a token for a different endpoint")

    for group, rows in [("targets", new_targets), ("jobs", new_jobs)]:
        for i, row in rows.items():
            try:
                if editable(group, row) != row:
                    raise ValueError(f"unexpected fields in {group}[{i}]")
            except KeyError as exc:
                raise ValueError(f"missing field {exc} in {group}[{i}]") from exc
            if group == "targets":
                validate_target_row(i, row)
            else:
                validate_job_row(i, row)
    for i, row in new_jobs.items():
        if i > 0 and row.get("action") == 1 and row.get("targetId", -1) >= 0:
            if row["targetId"] not in new_targets:
                raise ValueError(f"job {i} references missing target {row['targetId']}")

    # Dependency-safe commit order:
    # 1. targets.set (add/update targets before jobs reference them)
    # 2. jobs.set / jobs.delete (update jobs before deleting obsolete targets)
    # 3. targets.delete (remove deleted targets)
    # 4. beacon.replace
    # 5. import (primary config with keepSecrets=True)
    for i in sorted(new_targets):
        if new_targets[i] != old_targets.get(i):
            yield "targets.set", new_targets[i]
    for i in sorted(new_jobs):
        if new_jobs[i] != old_jobs.get(i):
            yield "jobs.set", new_jobs[i]
    for i in sorted(old_jobs.keys() - new_jobs.keys()):
        yield "jobs.delete", dict(id=i)
    for i in sorted(old_targets.keys() - new_targets.keys()):
        yield "targets.delete", dict(id=i)
    if current["profiles"] != wanted["profiles"]:
        yield "beacon.replace", {"profiles": wanted["profiles"]}
    if current["text"] != wanted["text"]:
        yield "import", dict(text=wanted["text"], keepSecrets=True)


async def backup(client, path):
    rev, data = await snapshot(client)
    cfg = parse_config_text(data["text"])
    for k in SECRET_KEYS:
        if cfg.get(k):
            raise ValueError(f"refusing to write secret {k} into backup")
    with path.open("x", encoding="utf8") as f:
        json.dump(data, f, ensure_ascii=False, indent=2)
    return dict(error=0, rev=rev, profiles=len(data["profiles"]), secrets=False)


async def restore(client, path, *, before_commit=None):
    wanted = json.loads(path.read_text("utf8"))
    rev, current = await snapshot(client)
    plan = list(changes(current, wanted))
    if plan:
        await checked(client, "validateImport", text=wanted["text"], keepSecrets=True, rev=rev)
    committed = []
    for idx, (cmd, params) in enumerate(plan):
        try:
            if before_commit:
                before_commit()
            rev = (await checked(client, cmd, rev=rev, **params))["rev"]
            committed.append(cmd)
        except Exception as exc:
            remaining = [c for c, _ in plan[idx:]]
            try:
                rb_rev, _ = await snapshot(client)
                rb_info = f"readback rev={rb_rev}"
            except Exception as rb_exc:
                rb_info = f"readback failed: {rb_exc}"
            raise RuntimeError(
                f"restore stopped at {cmd} ({exc}); committed={committed}; "
                f"remaining={remaining}; {rb_info}. Inspect device settings and retry from latest rev."
            ) from exc
    final, actual = await snapshot(client)
    if final != rev or normalize_bundle(actual) != normalize_bundle(wanted):
        raise ValueError("readback differs. Inspect device and retry from the latest revision.")
    return dict(error=0, rev=rev, commits=len(plan), verified=True)
