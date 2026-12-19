"""Headless regression. Without a port, use synthetic buckets only for scoring."""
import sys
from pathlib import Path
from threading import Thread
from playwright.sync_api import sync_playwright
import serial

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from local_ui import create

port = serial.Serial(timeout=3, write_timeout=3)
port.dtr = port.rts = False
if len(sys.argv) > 1:
    port.port = sys.argv[1]
    port.open()
with create(0, port) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    browser = pw.chromium.launch(channel="msedge", headless=True)
    page = browser.new_page(viewport={"width": 1366, "height": 900})
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    page.goto(server.origin)
    if port.is_open:
        page.click("#connect")
        page.select_option("#method", "bridge")
        page.fill("#key", server.key)
        port.reset_input_buffer()
        page.click("#open")
        page.wait_for_selector("#dialog", state="hidden", timeout=60000)
        assert page.evaluate("caps.summaryJobs===1")
        page.click('[data-act="go:5"]')
        page.click('[data-act="wSrc:history"]')
        page.select_option('[data-analysis="range"]', 'custom')
        page.fill('[data-analysis="from"]', '2026-12-01T12:00')
        page.fill('[data-analysis="until"]', '2026-12-19T12:00')
        page.select_option('[data-analysis="range"]', 'all')
        page.select_option('[data-analysis="protocol"]', '4')
        page.click('[data-act="summaryRun"]')
        page.click('[data-act="summaryCancel"]')
        page.wait_for_function("!analysisTask && analysisNote.includes('取消')", timeout=10000)
        page.wait_for_timeout(500)
        page.click('[data-act="summaryRun"]')
        page.wait_for_function("!analysisTask", timeout=320000)
        print(page.evaluate("JSON.stringify({groups:spectrum?.rows.length,device:spectrum?.meta.ms,elapsed:spectrum?.elapsedMs,render:spectrum?.renderMs})"), flush=True)
        assert page.evaluate("spectrum && spectrum.rows.some(r=>r.energy)")
        for i in range(4):
            page.click(f'[data-act="wTab:{i}"]')
        page.set_viewport_size({"width": 390, "height": 844})
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
        print("PASS USB cancellation, filtering, ED, desktop and mobile", flush=True)
    else:
        report = page.evaluate("""() => {
          wifiBand=5; wifiSource="history"; channelPlan={36:5,40:5,44:5,48:5,52:5};
          const row=(channel,fps,valid=5)=>({protocol:1,type:8,band:5,channel,valid,
            planned:2e6,listen:2e6,frames:fps*2,fps,airUs:fps*1000,estimated:fps*2,
            rateUs:Array.from({length:12},(_,i)=>i===7&&fps>64?2e6:0),windows:5,
            rejected:0,first:1e6,last:2e6,bucket:0,boot:"1",snapshots:0,records:5});
          const score=()=>renderChannelRating(summarizedWifi()).split("</div>")[0];
          spectrum={query:{utc:true},meta:{overflow:0},rows:[row(36,200),row(40,0),row(44,0,1),row(48,20),row(52,0)]};
          const initial=score();
          spectrum.rows[2].valid=5;
          const wide=score();
          spectrum.rows.push({protocol:1,type:1,band:5,primary:40,width:40,center0:38,
            identity:"112233445566",revision:1,boot:"1",signal:[1,-35,-35,-35],changes:0,last:1e6});
          const overlap=score();
          spectrum.meta.overflow=1;
          const partial=score();
          return {initial,wide,overlap,partial};
        }""")
        assert "20 MHz：</b>40, 48, 36" in report["initial"], report
        assert "80 MHz（中心）：</b>—" in report["initial"]
        assert "80 MHz（中心）：</b>42" in report["wide"]
        assert "20 MHz：</b>44, 48" in report["overlap"]
        assert "覆盖不足" in report["partial"]
        print("PASS sparse, busy, adjacent, overflow, DFS and 80 MHz")
    assert not errors, errors
    browser.close()
    server.shutdown()
    port.close()
