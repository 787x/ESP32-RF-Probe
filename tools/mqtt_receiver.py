"""MQTTS archive subscriber. Use a dedicated topic/ACL per device and archive client."""
import argparse
import json
import os
import sqlite3
import ssl
import struct
import threading

from receiver import ingest, verify_prefix


def archive(db, packet, device, client):
    if len(packet) > 16512:
        raise ValueError("oversize")
    header, raw = packet.split(b"\n", 1)
    parts = header.decode("ascii").split(" ")
    if len(parts) == 6 and parts[0] == "RP1-VERIFY":
        _, source, generation, logical, tx, expected = parts
        if (source, logical) != (device, str(client)):
            raise ValueError("wrong device or client")
        result = verify_prefix(db, device, generation, client, tx, expected)
        return json.dumps(result, separators=(",", ":")).encode()
    version, source, generation, logical, tx = parts
    if (version, source, logical) != ("RP1", device, str(client)):
        raise ValueError("wrong device or client")
    result = ingest(db, raw, device, client, tx=tx, expected_generation=generation)
    if "ack" not in result:
        raise ValueError("missing durable prefix from " + result["missingFrom"])
    return json.dumps(result, separators=(",", ":")).encode()


def subscriber(args):
    import paho.mqtt.client as mqtt
    ready = threading.Event()
    sub_id = None

    def on_connect(c, userdata, flags, reason, properties):
        nonlocal sub_id
        ready.clear()
        if reason.is_failure:
            return
        error, sub_id = c.subscribe(args.topic, qos=1)
        if error:
            raise RuntimeError("subscribe failed")

    def on_subscribe(c, userdata, mid, codes, properties):
        if mid == sub_id and codes and all(not code.is_failure for code in codes):
            ready.set()

    def on_message(c, userdata, message):
        if message.topic != args.topic or message.retain or not ready.is_set():
            return
        try:
            response = archive(args.db, message.payload, args.device, args.client)
        except (ValueError, IndexError, TypeError, KeyError, struct.error, sqlite3.Error) as exc:
            print("archive rejected", type(exc).__name__, flush=True)
            return
        if c.publish(args.ack_topic, response, qos=1, retain=False).rc:
            print("ACK lost, awaiting redelivery", flush=True)

    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    client.on_connect = on_connect
    client.on_subscribe = on_subscribe
    client.on_message = on_message
    client.on_disconnect = lambda *_: ready.clear()
    client.max_queued_messages_set(32)
    client.max_inflight_messages_set(4)
    if args.username:
        client.username_pw_set(args.username, os.environ["MQTT_PASSWORD"])
    if not args.local_test:
        client.tls_set_context(ssl.create_default_context(cafile=args.ca))
    elif args.host != "127.0.0.1":
        raise ValueError("plaintext broker tests require loopback")
    client.connect(args.host, args.port, 30)
    return client, ready


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("host")
    p.add_argument("device")
    p.add_argument("client", type=int, choices=range(4))
    p.add_argument("topic")
    p.add_argument("ack_topic")
    p.add_argument("--db", default="probe.sqlite")
    p.add_argument("--username")
    p.add_argument("--ca")
    p.add_argument("--port", type=int, default=8883)
    p.add_argument("--local-test", action="store_true")
    options = p.parse_args()
    if options.ack_topic == options.topic or set("+#") & set(options.topic + options.ack_topic):
        p.error("use distinct, exact topics")
    subscriber(options)[0].loop_forever()
