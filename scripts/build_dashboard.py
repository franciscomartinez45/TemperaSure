"""Embed the editable dashboard template and wire its read-only data queries."""
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FLOW = ROOT / "nodered/flows.json"
TEMPLATE = (ROOT / "nodered/dashboard/temperasure.html").read_text().strip()
nodes = json.loads(FLOW.read_text())
by_id = {n["id"]: n for n in nodes}
preview = "--preview" in sys.argv
z = "7e5a0c1d2e3b0001"
db = "6838c7b04898a9d7"
widget = "ts_v2_widget"

def add(node):
    if node["id"] in by_id:
        by_id[node["id"]].update(node)
    else:
        nodes.append(node)
        by_id[node["id"]] = node

def wire(source, target, output=0):
    wires = by_id[source]["wires"]
    while len(wires) <= output:
        wires.append([])
    if target not in wires[output]:
        wires[output].append(target)

def function(id, name, code, targets, y):
    add(dict(id=id, type="function", z=z, name=name, func=code, outputs=len(targets),
             timeout=0, noerr=0, initialize="", finalize="", libs=[], x=1850, y=y, wires=targets))

def query(id, name, sql, target, y):
    add(dict(id=id, type="sqlite", z=z, name=name, mydb=db, sqlquery="prepared",
             sql=sql, x=1650, y=y, wires=[[target]]))

old_page = by_id["7e5a0c1d2e3b0012"]
old_page["path"] = "/temperasure" if preview else "/temperasure-legacy"
old_page["visible"] = "true" if preview else "false"
add(dict(id="ts_v2_theme", type="ui-theme", name="TemperaSure warm",
         colors=dict(surface="#FFFEFC", primary="#AA563A", bgPage="#F7F5F1",
                     groupBg="#FFFEFC", groupOutline="#DED9D1"),
         sizes=dict(density="default", pagePadding="0px", groupGap="0px",
                    groupBorderRadius="0px", widgetGap="0px")))
add(dict(id="ts_v2_page", type="ui-page", name="TemperaSure preview" if preview else "TemperaSure",
         ui="a5f0c1d2e3b40010", path="/temperasure-preview" if preview else "/temperasure",
         icon="thermometer", layout="grid", theme="ts_v2_theme",
         breakpoints=[dict(name=n, px=p, cols=c) for n,p,c in
                      [("Default",0,3),("Tablet",576,6),("Small Desktop",768,9),("Desktop",1024,12)]],
         order=1, className="ts-v2-page", visible="true", disabled="false"))
add(dict(id=widget, type="ui-template", z=z, page="ts_v2_page", name="TemperaSure dashboard v2",
         templateScope="widget:page", order=1, width=0, height=0, storeOutMessages=False,
         passthru=False, resendOnRefresh=False, format=TEMPLATE, x=2150, y=740,
         wires=[["ts_v2_router"]]))
function("ts_v2_router", "Route dashboard v2 requests", """
if (msg.topic === 'dashboard-init') return [
  {payload:null},{payload:null},{payload:null},null,
  {topic:'temperature-unit',payload:flow.get('temperatureUnit') || 'F'},
  {topic:'history-range',payload:flow.get('historyRange') || '24h'}
];
if (msg.topic === 'history-range') return [{topic:'history-range',payload:msg.payload},null,null,null,null,null];
if (msg.topic === 'temperature-unit') return [null,null,null,{topic:'temperature-unit',payload:msg.payload},null,null];
return null;
""".strip(), [["39eccacdf6c6005d"],["71e5c4a0f8b25013"],["71e5c4a0f8b25006"],
            ["71e5c4a0f8b25011"],[widget],[widget]], 760)
function("ts_v2_live","Dashboard v2 live reading", """
const d=msg.reading;if (!d) return null;
return {topic:'live',payload:{temp_c:d.temp_c,status:d.status,low_c:d.limits_c?.[0],
 high_c:d.limits_c?.[1],ts:d.ts,rssi:d.rssi,seq:d.seq,dropped:d.dropped,uptime_s:d.uptime_s}};
""".strip(),[[widget]],780)
function("ts_v2_stored","Dashboard v2 stored reading", """
const r=msg.payload?.[0];if(!r)return null;
return {topic:'live',payload:{temp_c:r.status==='fault'?null:r.temp_c,status:r.status,low_c:r.low_c,
 high_c:r.high_c,ts:r.ts,rssi:r.rssi,seq:r.seq,dropped:r.dropped,uptime_s:r.uptime_s}};
""".strip(),[[widget]],800)
function("ts_v2_connection","Dashboard v2 connection",
         "return {topic:'connection',payload:msg.payload?.[0]||null};",[[widget]],820)
function("ts_v2_range","Dashboard v2 selected range",
         "return {topic:'history-range',payload:msg.historyRange};",[[widget]],840)
function("ts_v2_points","Dashboard v2 chart points",
         "return {topic:'history',payload:(msg.payload||[]).map(r=>({ts_ms:r.ts_ms,temp_c:r.temp_c,segment:r.segment}))};",[[widget]],860)
function("ts_v2_stats_format","Dashboard v2 summary",
         "return {topic:'stats',payload:msg.payload?.[0]||{samples:0,within_count:0,min_c:null,max_c:null,avg_c:null}};",[[widget]],880)
function("ts_v2_events","Dashboard v2 events",
         "return {topic:'events',payload:msg.payload||[]};",[[widget]],900)
where = "device_id='ts-01' AND temp_c IS NOT NULL AND sim=0 AND ($since IS NULL OR julianday(COALESCE(sample_ts,received_ts)) >= julianday($since))"
query("ts_v2_chart_sql","Read dashboard v2 chart", """
WITH base AS (
 SELECT id,CAST(strftime('%s',COALESCE(sample_ts,received_ts)) AS INTEGER)*1000 AS ts_ms,temp_c
 FROM readings WHERE """ + where + """
), intervals AS (
 SELECT *,ts_ms-LAG(ts_ms) OVER (ORDER BY ts_ms,id) AS prev_gap,
 LEAD(ts_ms) OVER (ORDER BY ts_ms,id)-ts_ms AS next_gap FROM base
), cadence AS (
 SELECT *,CASE WHEN prev_gap IS NULL THEN next_gap WHEN next_gap IS NULL THEN prev_gap
 ELSE MIN(prev_gap,next_gap) END AS local_gap FROM intervals
), gaps AS (
 SELECT *,CASE WHEN prev_gap>MIN(1200000,MAX(60000,2*local_gap)) THEN 1 ELSE 0 END AS gap_start FROM cadence
), segments AS (
 SELECT *,SUM(gap_start) OVER (ORDER BY ts_ms,id) AS segment FROM gaps
), buckets AS (
 SELECT *,NTILE(300) OVER (ORDER BY ts_ms,id) AS bucket FROM segments
), ranked AS (
 SELECT *,ROW_NUMBER() OVER (PARTITION BY bucket ORDER BY ts_ms,id) AS first_n,
 ROW_NUMBER() OVER (PARTITION BY bucket ORDER BY ts_ms DESC,id DESC) AS last_n,
 ROW_NUMBER() OVER (PARTITION BY bucket ORDER BY temp_c,id) AS min_n,
 ROW_NUMBER() OVER (PARTITION BY bucket ORDER BY temp_c DESC,id DESC) AS max_n FROM buckets
)
SELECT ts_ms,temp_c,segment FROM ranked
WHERE first_n=1 OR last_n=1 OR min_n=1 OR max_n=1 ORDER BY ts_ms,id
""".strip(),"ts_v2_points",920)
query("ts_v2_stats_sql","Read dashboard v2 statistics", """
SELECT COUNT(*) AS samples,MIN(temp_c) AS min_c,MAX(temp_c) AS max_c,AVG(temp_c) AS avg_c,
SUM(CASE WHEN temp_c>=low_c AND temp_c<high_c THEN 1 ELSE 0 END) AS within_count
FROM readings WHERE """ + where,"ts_v2_stats_format",940)
for source,target in [
 ("19d32ea1ce3dc03a","ts_v2_live"),("71e5c4a0f8b25013","ts_v2_stored"),
 ("71e5c4a0f8b25006","ts_v2_connection"),("39eccacdf6c6005d","ts_v2_chart_sql"),
 ("39eccacdf6c6005d","ts_v2_stats_sql"),("39eccacdf6c6005d","ts_v2_range"),
 ("19455455732c0d23","ts_v2_events"),("71e5c4a0f8b25011",widget)]:
    wire(source,target)
if preview:
    old_header = by_id.get("71e5c4a0f8b25010")
    if old_header:
        old_header["templateScope"] = "widget:ui"
        old_header["group"] = ""
        wire("71e5c4a0f8b25011", old_header["id"])
else:
    old_header = by_id.pop("71e5c4a0f8b25010", None)
    if old_header:
        nodes.remove(old_header)
    by_id["71e5c4a0f8b25011"]["wires"][0] = [
        id for id in by_id["71e5c4a0f8b25011"]["wires"][0] if id != "71e5c4a0f8b25010"]
    by_id["39eccacdf6c6005d"]["wires"][0] = [
        id for id in by_id["39eccacdf6c6005d"]["wires"][0] if id != "cdc7ee8566e267db"]
content = json.dumps(nodes,ensure_ascii=False,indent=2) + "\n"
if "--check" in sys.argv:
    if FLOW.read_text() != content:
        sys.exit("Dashboard flow differs from generated source; run python3 scripts/build_dashboard.py --write")
elif "--output" in sys.argv:
    Path(sys.argv[sys.argv.index("--output")+1]).write_text(content)
elif "--write" in sys.argv:
    FLOW.write_text(content)
else:
    print(content)
