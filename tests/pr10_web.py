"""USB bridge smoke test for an isolated PR10 device. Restores the original block target."""
from pathlib import Path
import sys
from threading import Thread

from playwright.sync_api import sync_playwright
import serial

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from local_ui import create

port = serial.Serial(timeout=5, write_timeout=5)
port.dtr = port.rts = False
port.port = sys.argv[1]
with port, create(0, port) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    browser = pw.chromium.launch(channel="msedge", headless=True)
    page = browser.new_page(viewport={"width": 1366, "height": 900})
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    page.goto(server.origin)
    page.click("#connect")
    page.select_option("#method", "bridge")
    page.fill("#key", server.key)
    port.reset_input_buffer()
    page.click("#open")
    page.wait_for_selector("#dialog", state="hidden", timeout=60000)
    assert page.evaluate("caps.historyFormatMax===4 && caps.historyBlockMax===16384")
    assert page.evaluate("state.indexBytes>0 && state.blockCache>0 && state.blockTarget!==undefined")
    assert page.evaluate("storage().includes('数据扇区') && !storage().includes('NaN')")
    print("PASS PR10 status and capabilities", flush=True)
    assert page.evaluate("schema.some(f => f.key==='storage.block_bytes')")
    generation = page.evaluate("state.generation")
    original = page.evaluate("base['storage.block_bytes']")
    page.click('[data-act="go:9"]')
    for value in ("4096" if original != "4096" else "8192", original):
        page.fill("#search", "storage.block_bytes")
        page.fill("#matches input", value)
        page.click('[data-act="review"]')
        page.click("#save")
        page.wait_for_selector("#review", state="hidden")
        page.wait_for_function("v=>base['storage.block_bytes']===v && !busy", arg=value)
        assert page.evaluate("state.generation") == generation
    print("PASS PR10 target live switch, generation and restore", flush=True)
    page.click('[data-act="go:0"]')
    page.set_viewport_size({"width": 390, "height": 844})
    assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
    assert not errors, errors
    print("PASS PR10 mobile width and page exceptions", flush=True)
    browser.close()
    server.shutdown()
