"""Async UDP listener for status heartbeat datagrams (source 0/1)."""
from __future__ import annotations

import asyncio
import logging

from server.ingest.pipeline import IngestPipeline

log = logging.getLogger("probe.udp")


class _UdpProtocol(asyncio.DatagramProtocol):
    def __init__(self, pipeline: IngestPipeline) -> None:
        self.pipeline = pipeline

    def datagram_received(self, data: bytes, addr: tuple[str, int]) -> None:
        try:
            self.pipeline.ingest_bytes(data, device="default", source_ip=addr[0])
        except Exception as exc:
            log.debug("Rejected UDP datagram from %s: %s", addr[0], exc)


class UdpListener:
    def __init__(self, host: str, port: int, pipeline: IngestPipeline) -> None:
        self.host = host
        self.port = port
        self.pipeline = pipeline
        self._transport: asyncio.DatagramTransport | None = None

    async def start(self) -> None:
        loop = asyncio.get_running_loop()
        try:
            self._transport, _ = await loop.create_datagram_endpoint(
                lambda: _UdpProtocol(self.pipeline),
                local_addr=(self.host, self.port),
            )
            log.info("UDP listener bound on %s:%d", self.host, self.port)
        except OSError as exc:
            log.warning("UDP listener bind failed on %s:%d: %s", self.host, self.port, exc)

    def stop(self) -> None:
        if self._transport is not None:
            self._transport.close()
            self._transport = None
