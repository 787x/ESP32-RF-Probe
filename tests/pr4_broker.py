"""Local broker test. Requires amqtt 0.11 and paho-mqtt 2.x."""
import asyncio
import json
from pathlib import Path
import queue
import socket
import sys
import threading
from types import SimpleNamespace

from amqtt.broker import Broker
import paho.mqtt.client as mqtt

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from history_decode import decode
from mqtt_receiver import subscriber
from receiver import query_progress


def exchange(path, port):
    data = path.read_bytes()
    wire = data[:32 + int.from_bytes(data[20:22], "little")]
    gen = str(decode(wire)["generation"])
    args = SimpleNamespace(host="127.0.0.1", port=port, device="001122334455", client=2,
                           db=path.parent/"mqtt.db", topic="test/data", ack_topic="test/ack",
                           username=None, local_test=True)
    sender = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    inbox = queue.Queue()
    ready = threading.Event()
    sender.on_message = lambda c,u,m: inbox.put((m.topic,json.loads(m.payload)))
    sender.on_subscribe = lambda c,u,mid,codes,p: ready.set()
    sender.connect(args.host,port)
    sender.loop_start()
    sender.subscribe(args.ack_topic,1)
    assert ready.wait(5)
    for i in range(2):
        receiver, subscribed = subscriber(args)
        receiver.loop_start()
        try:
            assert subscribed.wait(5)
            tx = str(i)*32
            msg = f"RP1 {args.device} {gen} 2 {tx}\n".encode()+wire
            for topic,packet in (("test/wrong",msg),(args.topic,msg[:-1]),(args.topic,msg)):
                sender.publish(topic,packet,qos=1).wait_for_publish(5)
            topic, response = inbox.get(timeout=5)
            assert topic==args.ack_topic and response["ack"] == {
                "generation":gen, "client":2, "device":args.device, "tx":tx,
                "through":"1","confirm":"DURABLE PREFIX"}
            assert query_progress(args.db)["total"]==1
        finally:
            receiver.disconnect()
            receiver.loop_stop()
    sender.disconnect()
    sender.loop_stop()
    print("PASS local MQTT broker, SUBACK, topic filtering, malformed record, receiver restart, replay")


async def run(path):
    with socket.socket() as s:
        s.bind(("127.0.0.1",0))
        port = s.getsockname()[1]
    broker = Broker({"listeners":{"default":{"type":"tcp","bind":f"127.0.0.1:{port}"}},
                     "plugins":{"amqtt.plugins.authentication.AnonymousAuthPlugin":{"allow_anonymous":True}}})
    await broker.start()
    try:
        await asyncio.to_thread(exchange,path,port)
    finally:
        await broker.shutdown()


if __name__=="__main__":
    asyncio.run(run(Path(sys.argv[1])))
