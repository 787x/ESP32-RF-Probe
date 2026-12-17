"""Local HTTPS receiver identity checks. Requires cryptography."""
import json
import ssl
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from tls_identity import generate
from receiver import Post, ThreadingHTTPServer


def test():
    with TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1",0),Post) as server:
        cert,key=generate("127.0.0.1")
        other,different=generate("127.0.0.1")
        assert key!=different and cert!=other
        pub=Path(tmp)/"public.pem"
        priv=Path(tmp)/"key.pem"
        pub.write_text(cert)
        priv.write_text(key)
        context=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(pub,priv)
        server.socket=context.wrap_socket(server.socket,server_side=True)
        server.token="test-only"
        server.device="001122334455"
        server.path=Path(tmp)/"db"
        Thread(target=server.serve_forever,daemon=True).start()
        try:
            def send(ca,device):
                ctx=ssl.create_default_context(cadata=ca)
                req=Request("https://127.0.0.1:%d/"%server.server_port,b'{"v":1}',{
                    "Authorization":"Bearer test-only","X-Probe-Device":device})
                with urlopen(req,context=ctx,timeout=5) as response:
                    return json.load(response)
            try:
                send(other,server.device)
            except URLError as e:
                assert isinstance(e.reason,ssl.SSLCertVerificationError)
            else:
                raise AssertionError("accepted wrong TLS identity")
            try:
                send(cert,"wrong")
            except HTTPError as e:
                assert e.code==400
            else:
                raise AssertionError("accepted wrong device")
            assert "stored" in send(cert,server.device)
            print("PASS independent generated keys, verified HTTPS, wrong certificate and device rejected")
        finally:
            server.shutdown()


if __name__=="__main__":
    test()
