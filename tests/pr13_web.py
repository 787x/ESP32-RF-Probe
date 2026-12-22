"""Offline Beacon UI regression. Run python tests/pr13_web.py with Playwright and Edge."""
from pathlib import Path

from playwright.sync_api import sync_playwright


def main():
    with sync_playwright() as w:
        browser = w.chromium.launch(channel="msedge", headless=True)
        page = browser.new_page(viewport={"width": 390, "height": 820})
        errors = []
        page.on("pageerror", lambda error: errors.append(str(error)))
        page.goto((Path(__file__).resolve().parents[1] / "components/probe/index.html").as_uri())
        js = page.evaluate
        js("""() => {
            toast = () => {};
            schema = [];
            caps = {beacon:true};
            link = null;
            window.db = [0,1].map(id => ({
                ...defaultLabSlot(id), country:'US ', ssid:'US_Test'+id, enabled:true
            }));
            window.calls = [];
            window.version = 1;
            render = () => document.body.innerHTML = labPage();
            refresh = async () => {};
            confirm = () => true;
            rpc = async (method, args) => {
                calls.push(method);
                if (method === 'beacon.replace') {
                    if (args.rev !== version) throw Error('revision');
                    db = structuredClone(args.profiles).sort((a,b) => a.id-b.id);
                    return {rev:++version};
                }
                if (method === 'beacon.preview') return {frame:'abcd'};
                if (!['beacon.status','beacon.list'].includes(method)) throw Error(method);
                return {profiles:structuredClone(db),rev:version};
            };
            return readLab().then(render);
        }""")

        def action(key, blocked=False):
            page.keyboard.press("Tab")
            before = js("calls.length")
            result = js("k => labAction(k).then(() => true, e => e.message)", key)
            if blocked:
                assert result is not True and js("calls.length") == before, (key, result)
            else:
                assert result is True, (key, result)

        js("""() => {
            page = 12;
            document.body.insertAdjacentHTML("beforeend", '<div id="side"></div>');
            window.originalRpc = rpc;
        }""")
        page.fill("#lab-note", "pending")
        js("act('go:12')")
        assert page.input_value("#lab-note") == "pending"
        js("""document.body.insertAdjacentHTML("beforeend",
            '<button id="save"></button><button id="saveReboot"></button><div id="diff"></div>')""")
        before = js("calls.length")
        js("commitSave(false)")
        assert "Beacon" in page.inner_text("#diff") and js("calls.length") == before
        assert page.input_value("#lab-note") == "pending"
        js("""() => {
            rpc = async (k,a) => {
                if (k === 'beacon.list') throw Error('timeout');
                return originalRpc(k,a);
            };
            return readLab().then(render);
        }""")
        assert js("labLoadError && labDraft[0].note==='pending'")
        for key in ("save", "copy", "delete", "saveAll", "batchSave", "start", "startAll"):
            action(key, blocked=True)
        js("rpc=originalRpc;readLab().then(render)")
        assert js("!labLoadError && db.length===2")
        js("rev=version")
        backup = js("JSON.stringify(lab)").encode()
        js("""() => {
            window.messages = [];
            toast = m => messages.push(m);
            rpc = async (k,a) => {
                if (k === 'beacon.replace') await new Promise(r => window.resumeSave = r);
                if (k === 'beacon.list') throw Error('timeout');
                return originalRpc(k,a);
            };
        }""")
        action("addOne")
        js("() => { window.saving = labAction('saveAll'); }")
        page.wait_for_function("!!window.resumeSave")
        assert all(page.is_disabled(s) for s in
                   ("#lab-note", "#labSelect", "#labB-count", ".labInSsid >> nth=0"))
        js("resumeSave(); saving")
        assert js("messages.length===1 && messages[0].includes('回读失败') && labRev===undefined")
        assert page.is_enabled("#lab-note")
        js("() => { rpc=originalRpc; }")
        assert js("async()=> (await rpc('beacon.list')).profiles.length===lab.length+1")
        page.set_input_files("#labFile", dict(name="backup.json", mimeType="application/json", buffer=backup))
        action("import")
        assert js("rev===labRev && !labLoadError")
        assert js("JSON.stringify(lab)").encode() == backup
        page.select_option("#labSelect", "0")
        js("""() => {
            rpc = async (k,a) => {
                if (k === 'beacon.status') throw Error('timeout');
                return originalRpc(k,a);
            };
        }""")
        action("copy")
        assert page.input_value("#labSelect") == "2"
        assert "状态刷新失败" in js("messages.at(-1)")
        page.fill("#lab-note", "copy only")
        action("save")
        assert js("db[2].note==='copy only' && db[0].note!=='copy only'")
        action("delete")
        assert page.input_value("#lab-note") == ""
        assert page.locator('[data-lab-row="2"]').count() == 0
        js("() => { rpc=originalRpc; }")
        page.select_option("#labSelect", "0")
        for field, low, high in [("count", 1, 32), ("start", 0, 999)]:
            selector = "#labB-" + field
            for value in ("", str(low-1), "1.5", str(high+1)):
                page.fill(selector, value)
                action("batchAdd", blocked=True)
                action("batchSave", blocked=True)
            for value in (high, low, 1):
                page.fill(selector, str(value))
                assert js("!labBatchPlan().errors.length")

        page.fill("#lab-cc", "JP")
        assert page.input_value(".labInSsid >> nth=0") == "JP_Test0"
        action("saveAll")
        assert js("db[0].ssid") == "JP_Test0"
        page.fill('[data-lab-row="1"][data-lab-col="ssid"]', "draft")
        action("start", blocked=True)
        page.fill("#lab-note", "edit")
        action("save")
        assert js("db[0].note==='edit' && db[1].ssid==='US_Test1'")
        action("copy")
        assert js("selected===2 && db.length===3 && db[1].ssid==='US_Test1'")
        action("delete")
        assert js("db.length===2 && db[1].ssid==='US_Test1' && labDraft[1].ssid==='draft'")
        page.select_option("#labSelect", "0")
        for selector, key in [("#lab-seconds", "save"), (".labInSec >> nth=0", "saveAll"),
                              ("#labB-seconds", "batchSave")]:
            for value in ["", "-1", "1.5", "256"]:
                page.fill(selector, value)
                action(key, blocked=True)
            page.fill(selector, "255")
        action("saveAll")
        assert js("db[0].seconds===255")
        js("Object.assign(labBatch,{mode:'replace',count:32,countries:'US,JP,DE,CN',ssid:'Test'})")
        for prefix, number, expected in [(False, False, "Test"), (True, False, "US_Test"),
                                         (False, True, "Test1"), (True, True, "US_Test1")]:
            assert js("([addCc,addNum]) => {Object.assign(labBatch,{addCc,addNum});"
                      "return labBatchPlan().items[0].ssid}", [prefix, number]) == expected
        js(r"labBatch.ssid='\u4e2d'.repeat(20)")
        action("batchSave")
        assert js("db.length===32 && db.every(p => utf8Len(p.ssid)<=32 && "
                  "p.country===['US ','JP ','DE ','CN '][p.id%4])")
        page.fill(".labInCc >> nth=0", "KR")
        assert page.input_value("#lab-ssid").startswith("KR_")
        assert js("labDraft[1].ssid===db[1].ssid")
        action("disableAll")
        assert js("labDraft.every(p=>!p.enabled)")
        action("enableAll")
        action("saveAll")
        assert js("db.every(p=>p.enabled) && db[0].ssid.startsWith('KR_')")
        assert js("document.documentElement.scrollWidth <= innerWidth")
        action("clearAll")
        action("saveAll")
        page.fill("#lab-ssid", "RF-Test")
        page.fill("#lab-cc", "DE")
        page.select_option("#lab-env", "I")
        page.check("#lab-hidden")
        page.check("#lab-rsn")
        page.fill("#lab-seconds", "0")
        action("preview")
        assert "abcd" in page.inner_text("#labHex")
        action("save")
        assert js("db.length===1 && db[0].country==='DEI' && db[0].hidden && db[0].rsn && db[0].seconds===0")
        assert not errors, errors
        browser.close()
        print("PASS PR13 Beacon UI (mock RPC)")


if __name__ == "__main__":
    main()
