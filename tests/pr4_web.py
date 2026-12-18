"""Real device UI smoke and schema coverage via localhost. Use isolated test configuration only."""
import sys
from pathlib import Path
from threading import Thread
from playwright.sync_api import sync_playwright
import serial
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from local_ui import create

port = serial.Serial(timeout=4, write_timeout=3)
port.dtr = port.rts = False
port.port = sys.argv[1]
port.open()
with create(0, port) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    browser = pw.chromium.launch(channel="msedge", headless=True)
    page = browser.new_page(viewport={"width": 1366, "height": 900})
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    page.goto(server.origin)
    page.click("#connect")
    page.select_option("#method", "bridge")
    page.fill("#key", server.key)
    page.click("#open")
    page.wait_for_selector("#dialog", state="hidden", timeout=30000)
    print("device", page.inner_text("#unit"), flush=True)
    page.screenshot(path="build-mgmt/desktop.png")
    page.click('[data-act="go:9"]')
    missing = page.evaluate("""() => schema.filter(f=>f.write && f.implemented &&
       !Array.from(document.querySelectorAll('[data-field]')).some(el=>el.dataset.field===f.key)).map(f=>f.key)""")
    assert not missing, missing
    print("Schema fields", page.evaluate("schema.length"), "missing", missing, flush=True)
    page.fill("#search", "reporting.period_s")
    page.fill("#matches input", "0")
    page.click('[data-act="review"]')
    page.click("#save")
    page.wait_for_function("document.querySelector('#diff').textContent.includes('ESP_ERR_INVALID_ARG')")
    page.click("#back")
    target = page.evaluate("base['reporting.period_s']==='75'?'76':'75'")
    page.fill("#matches input", target)
    page.click('[data-act="review"]')
    page.click("#save")
    page.wait_for_selector("#review", state="hidden")
    page.wait_for_function("value => base['reporting.period_s']===value", arg=target)
    print("invalid rejected, valid saved and read back", flush=True)
    page.click('[data-act="go:8"]')
    assert not page.evaluate("targetList.some(t=>t.id===3)")
    page.fill("#tId","3")
    page.fill("#tName","web-archive")
    page.fill("#tUrl","mqtts://broker.invalid")
    page.fill("#tTopic","test/data")
    page.fill("#tReply","test/ack")
    page.select_option("#tSrc","2")
    page.select_option("#tFmt","1")
    page.select_option("#tAck","1")
    page.fill("#tCli","3")
    page.fill("#tBatch","8")
    page.click('[data-act="saveTarget"]')
    page.wait_for_function("!busy&&targetList.some(t=>t.id===3&&!t.enabled&&t.batch===8&&t.format===1&&t.ackMode===1&&t.ackTopic==='test/ack')")
    page.click('[data-act="delTarget:3"]')
    page.wait_for_function("!targetList.some(t=>t.id===3)&&state.rev===rev")
    print("target form, persisted settings readback and versioned delete PASS",flush=True)
    page.click('[data-act="go:5"]')
    page.click('[data-act="query"]')
    page.wait_for_function("rows.length>0&&!busy")
    print("history rows", page.evaluate("rows.length"), flush=True)
    page.set_viewport_size({"width": 390, "height": 844})
    for i in range(13):
        page.click("#menu")
        page.click(f'[data-act="go:{i}"]')
        assert page.evaluate("document.documentElement.scrollWidth<=innerWidth"), i
        if i == 0:
            page.screenshot(path="build-mgmt/mobile.png")
    assert not errors, errors
    page.wait_for_selector("#labSelect")
    assert page.evaluate("lab.length===0 && !labState.enabled && !labState.autoStart")
    page.fill("#lab-ssid","RF-Test")
    page.fill("#lab-cc","DE")
    page.select_option("#lab-env","I")
    page.check("#lab-hidden")
    page.check("#lab-rsn")
    page.click('[data-act="lab:preview"]')
    page.wait_for_function("document.querySelector('#labHex').textContent.includes('0706444549')")
    assert not page.evaluate("document.documentElement.scrollWidth>innerWidth")
    assert not errors, errors
    page.screenshot(path="build-mgmt/mobile-beacon.png")
    page.click('[data-act="lab:save"]')
    page.wait_for_function("!busy && lab.length===1 && lab[0].country==='DEI' && lab[0].hidden && lab[0].rsn")
    page.click('[data-act="lab:copy"]')
    page.wait_for_function("!busy && lab.length===2 && selected===1")
    page.fill("#lab-cc","US")
    page.click('[data-act="lab:save"]')
    page.wait_for_function("!busy && lab[0].country==='DEI' && lab[1].country==='USI'")
    page.on("dialog", lambda dialog: dialog.accept())
    for i in [1,0]:
        page.select_option("#labSelect",str(i))
        page.click('[data-act="lab:delete"]')
        page.wait_for_function("n=>!busy && lab.length===n",arg=i)
    print("13 mobile pages, USB preview, save, copy, independent Country IE and delete PASS")
    browser.close()
    server.shutdown()
port.close()
