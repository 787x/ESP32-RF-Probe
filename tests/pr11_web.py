"""Headless regression. Without a port, exercise scoring and adaptive queries offline."""
import json
import sys
from pathlib import Path
from threading import Thread
from playwright.sync_api import sync_playwright
import serial

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from local_ui import create

def check_country_export(page):
    with page.expect_download() as download:
        page.click('[data-act="wCcExport:json"]')
    data = json.loads(download.value.path().read_text(encoding="utf8"))
    dominant = data["dominant"]
    assert dominant and dominant == next(g for g in data["groups"] if g["code"] == dominant["code"])
    assert isinstance(dominant["ssids"], list) and dominant["channels"] and "chs" not in dominant
    print("PASS country JSON download", data["totalAps"], flush=True)
    for mode in ("byCountry", "byChannel"):
        page.click(f'[data-act="wCcDist:{mode}"]')
        chip = page.locator('[data-act^="wCcDrill:"]').first if port.is_open else page.locator('[data-act="wCcDrill:CN:52"]')
        _, code, channel = chip.get_attribute("data-act").split(":")
        group = next(g for g in data["groups"] if g["code"] == code)
        expected = next(c["aps"] for c in group["channels"] if c["ch"] == int(channel))
        chip.click()
        assert page.evaluate("[wifiCountryFilter,wifiCountryChFilter]") == [code, int(channel)]
        assert page.locator("#wifiAnalyzer .apCard").count() == expected
        page.click('[data-act="wCcClear"]')
        assert page.locator("#wifiAnalyzer .apCard").count() == 0
        print("PASS drill", mode, code, channel, expected, flush=True)
    if not port.is_open:
        page.click('[data-act="wCcDrill:CN:36"]')
        card = page.locator("#wifiAnalyzer .apCard").inner_text()
        assert "5 GHz" in card and "冲突国家码 CNI, US" in card
        page.click('[data-act="wCcClear"]')
        detail = page.locator("#wifiAnalyzer").inner_text()
        assert "UNII-2:1" in detail and "10 / 5.0" in detail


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
        print(page.evaluate("""async ()=>{
          await loadDeviceTable(1);
          events=[];
          let q={types:3};
          for(let i=0;i<10;i++){
            const r=await rpc("live",q);
            events.push(...r.events);
            if (!r.events.length) break;
            q={types:3,after:r.after,streamGen:r.streamGen};
          }
          const rows=[...liveDevices,...events].filter(r=>r.bssid && (r.primary||r.ch) &&
            (r.type===1 || (r.frame===0 && [5,8].includes(r.subtype))) &&
            !/^(0{12}|f{12})$/i.test(r.bssid) && Number.isFinite(r.rssi));
          const keys=new Set(rows.map(r=>[r.boot,r.bssid,r.us].join("/")));
          wifiSource="live";
          const actual=computeCountryStats(wifiAnalyze(0).apList).totalSamples;
          if (actual!==keys.size) throw Error(JSON.stringify([rows.length,keys.size,actual]));
          return {raw:rows.length,events:events.length,unique:actual,duplicates:rows.length-actual};
        }"""),flush=True)
        page.click('[data-act="wTab:4"]')
        page.click('[data-act="wCcScope:all"]')
        check_country_export(page)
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
        for i in range(5):
            page.click(f'[data-act="wTab:{i}"]')
        page.set_viewport_size({"width": 390, "height": 844})
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
        print("PASS USB cancellation, filtering, ED, desktop and mobile", flush=True)
    else:
        report = page.evaluate("""() => {
          wifiBand=5; wifiSource="history"; channelPlan={36:5,40:5,44:5,48:5,52:5};
          const row=(channel,fps,valid=5)=>({protocol:1,type:8,band:5,channel,valid,
            scopes:2,planned:2e6,listen:2e6,frames:fps*2,fps,airUs:fps*1000,estimated:fps*2,
            rateUs:Array.from({length:12},(_,i)=>i===7&&fps>64?2e6:0),windows:5,
            rejected:0,first:1e6,last:2e6,bucket:0,boot:"1",snapshots:0,records:5});
          const score=()=>renderChannelRating(summarizedWifi()).split("</div>")[0];
          spectrum={query:{utc:true},meta:{overflow:0},rows:[row(36,200),row(40,0),row(44,0,1),row(48,20),row(52,0)]};
          const initial=score();
          spectrum.rows.push({...row(44,0,0),listen:0,scopes:0,rejected:1});
          if (score()!==initial) throw Error("empty candidate suppressed eligible channels");
          spectrum.rows.pop();
          analysis.preset="recent";
          spectrum.query.since="1000000";
          spectrum.query.until="86400000000";
          spectrum.rows[0].last=86399000000;
          if (!score().includes("20 MHz：</b>36<")) throw Error("stale channel recommended");
          spectrum.rows[0].last=2000000;
          analysis.preset="mean";
          spectrum.rows[2].valid=5;
          const wide=score();
          spectrum.rows.push({protocol:1,type:1,band:5,primary:40,width:40,center0:38,
            identity:"112233445566",revision:1,boot:"1",signal:[1,-35,-35,-35],changes:0,last:1e6});
          const overlap=score();
          spectrum.rows.push({...spectrum.rows.at(-1),primary:48,center0:48,width:20,last:3e6});
          const moved=summarizedWifi();
          if(moved.apList[0].footprints.length!==2 || !score().includes("44, 40, 48")) throw Error("AP movement");
          spectrum.rows[0].scopes=128;
          if(!score().includes("覆盖不足")) throw Error("mixed scope");
          spectrum.rows[0].scopes=2;
          spectrum.meta.overflow=1;
          const partial=score();
          spectrum.query.bucket=1;
          spectrum.rows=[{...row(40,0),protocol:4,energy:[3,-40,-30,-20]}];
          if(!summaryDetails().includes("-30.00 dBm") || !summaryDetails().includes("hsl(0 ")) throw Error("ED");
          wifiTimeMode="channel";
          spectrum.rows=[row(40,0),{...row(40,10),bucket:3000000,last:5000000}];
          const graph=renderTimeSvg(summarizedWifi());
          if(graph.includes('<line stroke=') || graph.split('<circle').length!==3) throw Error("gap");
          spectrum.rows[1].bucket=1000000;
          if(!renderTimeSvg(summarizedWifi()).includes('<line stroke=')) throw Error("adjacent");
          return {initial,wide,overlap,partial};
        }""")
        assert "20 MHz：</b>40, 48, 36" in report["initial"], report
        assert "80 MHz（中心）：</b>—" in report["initial"]
        assert "80 MHz（中心）：</b>42" in report["wide"]
        assert "20 MHz：</b>44, 48" in report["overlap"]
        assert "覆盖不足" in report["partial"]
        print("PASS sparse, busy, adjacent, overflow, DFS and 80 MHz")
        cc_report = page.evaluate("""() => {
          state = { firmware: "test", effectiveCountry: "CN", driverCountry: "CN" };
          analysis.country = "";
          wifiSource = "live";
          wifiBand = 5;
          wifiCountryScope = "all";
          wifiCountrySort = "aps";
          wifiCountryFilter = "";
          wifiCountryChFilter = 0;
          wifiCountryDistMode = "byCountry";
          channelPlan = {1:5, 6:5, 13:5, 36:5, 40:5, 52:5, 149:5};
          liveDevices = [
            {bssid:"aa0000000001", ssid:"434e31", primary:36, center0:38, width:40, rssi:-48, gen:6, sec:8, country:"CNI", bssLoad:51, stations:4},
            {bssid:"aa0000000002", ssid:"434e32", primary:52, center0:52, width:20, rssi:-68, gen:5, sec:4, country:"CNO", bssLoad:102, stations:6},
            {bssid:"aa0000000003", ssid:"555331", primary:149, center0:155, width:80, rssi:-78, gen:6, sec:4, country:"US"},
            {bssid:"aa0000000004", ssid:"4a5031", primary:13, center0:13, width:20, rssi:-55, gen:4, sec:4, country:"JP"},
            {bssid:"aa0000000005", ssid:"", hidden:1, primary:6, center0:6, width:20, rssi:-82, gen:4, sec:2, country:""},
          ];
          events = [
            {type:1, bssid:"aa0000000001", primary:36, center0:38, width:40, rssi:-52, country:"US"},
          ];
          const allData = wifiAnalyze(0);
          const stats = computeCountryStats(allData.apList);
          if (stats.totalAps !== 5 || stats.withCountry !== 4 || stats.withoutCountry !== 1) throw Error("counts");
          if (stats.distinctCount !== 3 || stats.matchCount !== 2 || stats.foreignCount !== 2) throw Error("region match");
          if (stats.dfsTotal !== 1 || stats.edge24Total !== 1 || stats.conflicts.length !== 1) throw Error("dfs/edge/conflict");
          if (stats.envTotal.I !== 1 || stats.envTotal.O !== 1) throw Error("env");
          const cn = stats.groups.find(g => g.code === "CN");
          if (!cn || cn.aps !== 2 || cn.avgLoad == null || cn.channelCount !== 2) throw Error("CN group");
          const ch36 = stats.byChannel.find(c => c.ch === 36);
          if (!ch36 || ch36.totalAps !== 1 || ch36.countries[0].code !== "CN") throw Error("byChannel");
          const htmlCountry = renderCountryStats(allData);
          if (!htmlCountry.includes("按国家码看信道") || !htmlCountry.includes("检测到 1 个广播多国家码的 BSSID")) throw Error("html byCountry");
          wifiCountryDistMode = "byChannel";
          const htmlChannel = renderCountryStats(allData);
          if (!htmlChannel.includes("信道 52 DFS")) throw Error("html byChannel");
          wifiCountryFilter = "CN"; wifiCountryChFilter = 52;
          const htmlDrill = renderCountryStats(allData);
          if (!htmlDrill.includes("钻取结果：CN · 信道 52（1 AP）")) throw Error("html drill");
          wifiCountryFilter = ""; wifiCountryChFilter = 0;
          // Snapshot, paired events and a distinct older sample.
          const snap = {...liveDevices[0], us:"1000000", boot:"1", rssi:-50};
          const saved = [liveDevices,events];
          liveDevices=[snap];
          events=[{...snap,type:0,frame:0,subtype:8}, {...snap,type:1}, {...snap,type:1,us:"900000",rssi:-70},
            {...snap,type:0,frame:0,subtype:4,us:"800000"}, {...snap,type:0,frame:2,subtype:8,us:"700000"},
            {...snap,type:1,bssid:"ffffffffffff"}, {...snap,type:1,bssid:"000000000000"}];
          const unique = wifiObservations([snap, ...events]);
          if (unique.length!==2 || wifiObservations([...unique,{...snap,boot:"2"}]).length!==3)
            throw Error("observation identity");
          const ap=wifiAnalyze(0).apList[0];
          if (ap.count!==2 || ap.avgRssi!==-60) throw Error("snapshot and paired events");
          spectrum=null;
          const old={...snap,type:1,us:"900000",country:"US",sec:4,bssLoad:51,stations:2,rssi:-70};
          const latest={...snap,type:1,country:"CN",sec:21,bssLoad:102,stations:8};
          for (const mode of ["snapshot","events","history"]) {
            wifiSource=mode==="history"?"history":"live";
            longRows=[latest,old]; liveDevices=mode==="snapshot"?[latest]:[];
            events=[old,latest];
            const a=wifiAnalyze(0).apList[0];
            if (a.country!=="CN" || a.sec!==21 || a.bssLoad!==102 || a.stations!==8 ||
                a.countries.size!==2 || a.count!==2 || a.avgRssi!==-60) throw Error(mode);
          }
          wifiSource="live";
          [liveDevices,events]=saved;
          // Test history filter
          wifiSource = "history"; spectrum = null;
          longRows=[{...snap,snapshot:1}, {...snap,rssi:null}, {...snap,rssi_valid:0}];
          if (wifiAnalyze(0).apList.length) throw Error("invalid history signal");
          longRows.push({...snap,rssi:0,rssi_valid:1});
          if (wifiAnalyze(0).apList[0]?.avgRssi!==0) throw Error("valid zero signal");
          longRows = [
            {type:1, bssid:"bb0000000001", primary:36, rssi:-50, country:"CN"},
            {type:1, bssid:"bb0000000002", primary:149, rssi:-60, country:"US"},
            {type:1, bssid:"bb0000000003", primary:40, rssi:-70, country:""},
          ];
          analysis.country = "cn";
          if (wifiAnalyze(5).apList.length !== 1) throw Error("longRows filter CN");
          analysis.country = "NONE";
          if (wifiAnalyze(5).apList.length !== 1) throw Error("longRows filter NONE");
          analysis.country = "";
          // Test spectrumRows filter & channel rating suppression
          spectrum = {
            query: { utc: true, country: "US" },
            meta: { overflow: 0 },
            rows: [
              {protocol:1, type:1, band:5, primary:36, center0:36, width:20, identity:"cc0000000001", revision:1, boot:"1", signal:[1,-50,-50,-50], country:"CN", last:1e6},
              {protocol:1, type:1, band:5, primary:149, center0:149, width:20, identity:"cc0000000002", revision:1, boot:"1", signal:[1,-60,-60,-60], country:"US", last:2e6},
            ]
          };
          analysis.country = "US";
          if (summarizedWifi(5).apList.length !== 1) throw Error("spectrumRows filter US");
          analysis.country = "";
          Object.assign(spectrum.rows[0], {countries:"USX,CN", sec:21, codesTruncated:1});
          const mixed = computeCountryStats(summarizedWifi(5).apList);
          const sec = mixed.groups.find(g=>g.code==="CN").secs;
          if (sec.OWE!==1 || sec.WPA2 || mixed.conflicts.length!==1 ||
              !mixed.conflicts[0].truncated || !mixed.conflicts[0].countries.includes("USX"))
            throw Error("OWE or within-bucket conflicts");
          delete spectrum.query.country;
          spectrum.rows[0].mixedMissing=1;
          delete spectrum.rows[0].countries;
          for (const code of ["NONE","CN"]) {
            analysis.country=code;
            if (spectrumRows().length || !summaryPanel().includes("样本无法拆分"))
              throw Error("missing IE mixed with valid country");
          }
          delete spectrum.rows[0].mixedMissing;
          spectrum.rows[0].countries="USX,CN";
          spectrum.rows[0].codesTruncated=0;
          if (!knownCountries().includes("USX")) throw Error("missing secondary code");
          for (const code of ["USX","CN"]) {
            analysis.country=code;
            if (spectrumRows().length || !summaryPanel().includes("样本无法拆分"))
              throw Error("mixed samples attributed to "+code);
          }
          spectrum.rows[0].countries="CN,CNI";
          if (spectrumRows().length!==1) throw Error("shared country prefix");
          spectrum.rows[0].codesTruncated=1;
          if (spectrumRows().length) throw Error("truncated bucket");
          analysis.country="";
          const row = {...spectrum.rows[0], country:"CN", countries:"", codesTruncated:0};
          spectrum.rows=[{...row,load:[1,51,51,51],clients:[1,8,8,8]}, {...row,last:3e6}];
          analysis.country="CN";
          const retained = summarizedWifi(5);
          if (retained.apList[0].bssLoad!==51 || retained.apList[0].stations!==8 ||
              !renderChannelRating(retained).includes("已暂停全网空闲信道推荐")) throw Error("load or recommendation");
          spectrum.rows.push({...row,last:4e6,load:[1,0,0,0],clients:[1,0,0,0]});
          const zero = summarizedWifi(5).apList[0];
          if (zero.bssLoad!==0 || zero.stations!==0) throw Error("zero load");
          analysis.country="";
          // Test DOM render & mobile width
          wifiSource = "live";
          page = 5;
          render();
          return { total: stats.totalAps, distinct: stats.distinctCount, conflicts: stats.conflicts.length };
        }""")
        page.click('[data-act="wTab:4"]')
        page.wait_for_selector('[data-act="wCcScope:all"]', timeout=5000)
        page.set_viewport_size({"width": 390, "height": 844})
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth"), "mobile overflow on wTab:4"
        page.click('[data-act="wCcDist:byChannel"]')
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth"), "mobile overflow on byChannel"
        toggle = page.locator('[data-act="wCcExpand"]')
        assert toggle.count() == 0
        page.evaluate("""() => {
          window.savedCountryRows = [liveDevices, events];
          events = [];
          liveDevices = "CN US FR DE GB JP KR TW HK SG AU CA NZ".split(" ").map((country,i) =>
            ({...window.savedCountryRows[0][0], bssid:String(100000000000+i), country}));
          refreshAnalysis();
        }""")
        for step, expected in enumerate((12, 13, 12)):
            if step:
                toggle.click()
            assert toggle.get_attribute("aria-expanded") == ("true" if expected == 13 else "false")
            assert page.locator("#countryCharts svg").evaluate_all(
                """charts => charts.map(svg => svg.querySelectorAll('text[text-anchor="end"]').length)"""
            ) == [expected, expected]
            assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
        page.evaluate("""() => {
          [liveDevices, events] = window.savedCountryRows;
          delete window.savedCountryRows;
          refreshAnalysis();
        }""")
        page.set_viewport_size({"width": 1366, "height": 900})
        page.click('[data-act="wTab:4"]')
        page.click('[data-act="wCcScope:all"]')
        check_country_export(page)
        page.click('[data-act="wSrc:history"]')
        field = page.locator('[data-analysis="country"]')
        for code in ("CNI", "NONE", "USX", ""):
            field.click()
            page.keyboard.press("Control+a")
            page.keyboard.press("Backspace")
            page.keyboard.type(code)
            assert field.input_value() == code and field.evaluate("e=>e===document.activeElement")
        page.click('[data-act="wSrc:live"]')
        print(f"PASS country stats & history filter {cc_report}")
        page.evaluate("""async () => {
          channelPlan=Object.fromEntries(Array.from({length:13},(_,i)=>[i+1,5]));
          const q={capacity:1024,protocol:1,band:24,since:"0",until:"86400000000"};
          const width=autoSummaryBucket(q);
          if (13*(Math.ceil(86400/width)+1)>1024) throw Error("13 channels exceed capacity");
          liveDevices=Array(20).fill({});
          if (autoSummaryBucket(q)<=width) throw Error("missing device budget");
          liveDevices=[];
          Object.assign(analysis,{range:"86400",bucket:"auto",protocol:"1",band:"24"});
          const realRpc=rpc;
          let starts=[], always=false;
          try {
            rpc=async (cmd,p)=>{
              if(cmd==="channels") return {plan:channelPlan};
              if(cmd!=="history.summary") throw Error(cmd);
              if(!p.job) starts.push(p);
              const job=starts.length, overflow=always || job===1 ? 81 : 0;
              if(p.job && ((!always && overflow) || p.job!==job || p.offset!==1)) throw Error("wrong page");
              return {state:"ready",job,overflow,high:String(job),total:2,next:p.job?2:1,
                rows:[{boot:"1",job,type:5}],ms:1,skipped:0,gaps:"0"};
            };
            await runSummary();
            if(starts.length!==2 || starts[1].bucket!==4*starts[0].bucket ||
               starts[1].since!==starts[0].since || starts[1].until!==starts[0].until ||
               spectrum.rows.length!==2 || spectrum.rows.some(r=>r.job!==2) ||
               spectrum.meta.overflow || spectrum.meta.high!=="2") throw Error(analysisNote);
            always=true; starts=[];
            await runSummary();
            if(starts.length!==3 || !spectrum.meta.overflow || spectrum.meta.retries!==2)
              throw Error("retry bound");
            analysis.bucket="60"; starts=[];
            await runSummary();
            if(starts.length!==1 || spectrum.query.bucket!==60 || spectrum.meta.retries!==0)
              throw Error("manual bucket changed");
          } finally { rpc=realRpc; }
        }""")
        print("PASS 13-channel budget, device sizing, fresh pagination, bounded retries, manual bucket")
    assert not errors, errors
    browser.close()
    server.shutdown()
    port.close()
