#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
智慧寝室 —— 浏览器实时看板（单文件，零外部依赖）
============================================================
作用：直接读取网关生成的 gateway.db，在浏览器里实时显示
      3 个房间(room1/room2/room3)的温湿度/烟雾/报警状态。
特点：
  - 不修改 gateway.c / protocol.h，网关代码一行不用动
  - 纯 Python 标准库（http.server + sqlite3），无需 pip 安装任何包；
    前端纯原生 HTML/CSS/JS，无 CDN（离线可用）
  - 每 2 秒自动刷新，与节点上报节奏一致

用法：
  python3 web_dashboard.py                # 默认读同目录 gateway.db，端口 5000
  python3 web_dashboard.py gateway.db 5000
  浏览器打开： http://127.0.0.1:5000 （虚拟机内）
          或 http://<虚拟机IP>:5000 （Windows 主机，如 10.217.38.95:5000）
"""

import os
import sys
import json
import sqlite3
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# ---------- 配置 ----------
DB_PATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    os.path.dirname(os.path.abspath(__file__)), 'gateway.db')
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 5000

TEMP_THRESHOLD = 30.0   # 与 gateway.c 的 TEMP_THRESHOLD_X10=300 一致
SMOKE_THRESHOLD = 600   # 与 gateway.c 的 SMOKE_THRESHOLD=600 一致
ONLINE_TIMEOUT = 15     # 超过 15 秒无数据判离线（与心跳超时一致）
ROOMS = ['room1', 'room2', 'room3']
ROOM_COLORS = {'room1': '#38bdf8', 'room2': '#a78bfa', 'room3': '#fbbf24'}


def parse_ts(s):
    """把 SQLite 的 CURRENT_TIMESTAMP(UTC) 字符串解析为 datetime"""
    if not s:
        return None
    for fmt in ('%Y-%m-%d %H:%M:%S', '%Y-%m-%d %H:%M:%S.%f'):
        try:
            return datetime.strptime(s, fmt)
        except ValueError:
            pass
    return None


def is_online(ts):
    dt = parse_ts(ts)
    if dt is None:
        return False
    return (datetime.utcnow() - dt).total_seconds() <= ONLINE_TIMEOUT


def build_data():
    rooms = []
    total = 0
    try:
        conn = sqlite3.connect(DB_PATH)
        conn.row_factory = sqlite3.Row
        try:
            total = conn.execute('SELECT COUNT(*) FROM sensor_data').fetchone()[0]
            for rid in ROOMS:
                row = conn.execute(
                    'SELECT temp,humidity,smoke,alarm,ts FROM sensor_data '
                    'WHERE dev_id=? ORDER BY id DESC LIMIT 1', (rid,)).fetchone()
                hist = conn.execute(
                    'SELECT temp,humidity,smoke,ts FROM sensor_data '
                    'WHERE dev_id=? ORDER BY id DESC LIMIT 40', (rid,)).fetchall()
                hist = list(reversed(hist))
                cnt = conn.execute(
                    'SELECT COUNT(*) FROM sensor_data WHERE dev_id=?', (rid,)).fetchone()[0]
                if row:
                    t = row['temp'] if row['temp'] is not None else 0.0
                    h = row['humidity'] if row['humidity'] is not None else 0.0
                    s = row['smoke'] if row['smoke'] is not None else 0
                    latest = {'temp': round(t, 1), 'humidity': round(h, 1),
                              'smoke': s, 'alarm': row['alarm'], 'ts': row['ts']}
                    online = is_online(row['ts'])
                else:
                    latest = None
                    online = False
                rooms.append({
                    'dev_id': rid,
                    'color': ROOM_COLORS[rid],
                    'online': online,
                    'total': cnt,
                    'alarm_temp': bool(latest and latest['temp'] > TEMP_THRESHOLD),
                    'alarm_smoke': bool(latest and latest['smoke'] > SMOKE_THRESHOLD),
                    'latest': latest,
                    'history': [{'temp': x['temp'], 'humidity': x['humidity'],
                                 'smoke': x['smoke'], 'ts': x['ts']} for x in hist],
                })
        finally:
            conn.close()
    except sqlite3.Error as e:
        return {'error': '数据库读取失败: %s' % e, 'rooms': rooms,
                'total': total, 'server_time': datetime.now().isoformat(timespec='seconds')}, 500

    return {
        'server_time': datetime.now().strftime('%Y-%m-%d %H:%M:%S'),
        'threshold': {'temp': TEMP_THRESHOLD, 'smoke': SMOKE_THRESHOLD},
        'rooms': rooms,
        'total': total,
        'refresh_ms': 2000,
    }, 200


HTML = r'''<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>智慧寝室 · 多房间实时监测</title>
<style>
  :root{
    --bg:#0b1220; --panel:#16233a; --panel2:#1d2e4a; --line:#2b3f61;
    --text:#e8eef7; --muted:#93a4bf; --red:#ef4444; --green:#22c55e;
    --amber:#f59e0b; --cyan:#38bdf8;
  }
  *{box-sizing:border-box;margin:0;padding:0}
  body{background:radial-gradient(1200px 600px at 50% -10%,#1a2c4d 0%,var(--bg) 60%);
       color:var(--text);font-family:-apple-system,"Segoe UI","Microsoft YaHei",sans-serif;
       min-height:100vh;padding:22px 28px 40px}
  .head{display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:12px;margin-bottom:20px}
  .title{font-size:24px;font-weight:750;letter-spacing:.5px}
  .title small{font-size:13px;color:var(--muted);font-weight:400;margin-left:10px}
  .status{display:flex;align-items:center;gap:18px;font-size:13px;color:var(--muted)}
  .status b{color:var(--text);font-size:15px}
  .dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:var(--green);
       margin-right:6px;box-shadow:0 0 8px var(--green);animation:pulse 2s infinite}
  @keyframes pulse{50%{opacity:.4}}
  .summary{display:grid;grid-template-columns:repeat(4,1fr);gap:14px;margin-bottom:20px}
  .card{background:linear-gradient(145deg,var(--panel),var(--panel2));
        border:1px solid var(--line);border-radius:14px;padding:16px 18px}
  .kpi .k{font-size:12px;color:var(--muted);margin-bottom:8px}
  .kpi .v{font-size:30px;font-weight:750;line-height:1}
  .kpi .u{font-size:13px;color:var(--muted);margin-left:4px}
  .rooms{display:grid;grid-template-columns:repeat(3,1fr);gap:16px;margin-bottom:18px}
  .room{position:relative;overflow:hidden}
  .room.alert{border-color:var(--red);box-shadow:0 0 0 1px var(--red),0 8px 30px rgba(239,68,68,.15)}
  .room .bar{position:absolute;top:0;left:0;right:0;height:3px}
  .rh{display:flex;align-items:center;justify-content:space-between;margin-bottom:14px}
  .rname{font-size:18px;font-weight:700}
  .badge{font-size:11px;padding:4px 10px;border-radius:20px;font-weight:600}
  .badge.on{background:rgba(34,197,94,.15);color:var(--green);border:1px solid rgba(34,197,94,.35)}
  .badge.off{background:rgba(147,164,191,.12);color:var(--muted);border:1px solid var(--line)}
  .badge.alarm{background:rgba(239,68,68,.15);color:var(--red);border:1px solid rgba(239,68,68,.4)}
  .metrics{display:grid;grid-template-columns:repeat(3,1fr);gap:10px;margin-bottom:12px}
  .metric .lab{font-size:11px;color:var(--muted);margin-bottom:5px}
  .metric .num{font-size:24px;font-weight:700}
  .metric .num small{font-size:12px;color:var(--muted);font-weight:400}
  .metric.hot .num{color:var(--red)}
  canvas.spark{width:100%;height:56px;display:block}
  .foot{font-size:11px;color:var(--muted);margin-top:8px;display:flex;justify-content:space-between}
  .chart{background:linear-gradient(145deg,var(--panel),var(--panel2));
        border:1px solid var(--line);border-radius:14px;padding:16px 18px}
  .chart h3{font-size:15px;font-weight:650;margin-bottom:12px;display:flex;justify-content:space-between;align-items:center}
  .legend{font-size:12px;color:var(--muted);font-weight:400}
  .legend i{display:inline-block;width:10px;height:10px;border-radius:2px;margin:0 5px 0 12px}
  canvas#main{width:100%;height:240px;display:block}
  .empty{color:var(--muted);text-align:center;padding:40px;font-size:14px}
  @media(max-width:900px){.summary{grid-template-columns:repeat(2,1fr)}
    .rooms{grid-template-columns:1fr}}
</style>
</head>
<body>
  <div class="head">
    <div class="title">智慧寝室 · 多房间实时监测 <small>温湿度 / 烟雾 / 报警闭环</small></div>
    <div class="status">
      <span><span class="dot"></span>自动刷新 <b id="sec">2</b>s</span>
      <span>更新于 <b id="upd">--:--:--</b></span>
    </div>
  </div>

  <div class="summary">
    <div class="card kpi"><div class="k">在线节点</div><div class="v" id="kpi-online">-<small>/3</small></div></div>
    <div class="card kpi"><div class="k">报警房间</div><div class="v" id="kpi-alarm">-</div></div>
    <div class="card kpi"><div class="k">数据总条数</div><div class="v" id="kpi-total">-</div></div>
    <div class="card kpi"><div class="k">系统状态</div><div class="v" id="kpi-sys" style="font-size:20px">-</div></div>
  </div>

  <div class="rooms" id="rooms"></div>

  <div class="chart">
    <h3>温度趋势对比
      <span class="legend">
        <i style="background:#38bdf8"></i>room1
        <i style="background:#a78bfa"></i>room2
        <i style="background:#fbbf24"></i>room3
        <i style="background:#ef4444"></i>阈值30℃
      </span>
    </h3>
    <canvas id="main"></canvas>
  </div>

<script>
const TH = {temp:30, smoke:600};
let lastData = null;

function fmtTs(s){
  if(!s) return '等待上报';
  const m=String(s).match(/(\d{4})-(\d{2})-(\d{2}) (\d{2}):(\d{2}):(\d{2})/);
  if(!m) return s;
  const d=new Date(Date.UTC(+m[1],+m[2]-1,+m[3],+m[4]+8,+m[5],+m[6]));
  const p=n=>String(n).padStart(2,'0');
  return p(d.getUTCMonth()+1)+'-'+p(d.getUTCDate())+' '+p(d.getUTCHours())+':'+p(d.getUTCMinutes())+':'+p(d.getUTCSeconds());
}

function badge(room){
  if(room.alarm_temp || room.alarm_smoke)
    return '<span class="badge alarm">报警</span>';
  return room.online
    ? '<span class="badge on">● 在线</span>'
    : '<span class="badge off">● 离线</span>';
}

function renderRooms(d){
  const box = document.getElementById('rooms');
  if(!d.rooms || !d.rooms.length){box.innerHTML='<div class="empty">暂无数据</div>';return;}
  box.innerHTML = d.rooms.map(r=>{
    const l = r.latest;
    const t = l?l.temp:null, h=l?l.humidity:null, s=l?l.smoke:null;
    const alarm = r.alarm_temp||r.alarm_smoke;
    return `<div class="card room ${alarm?'alert':''}">
      <div class="bar" style="background:${r.color}"></div>
      <div class="rh"><span class="rname">${r.dev_id}</span>${badge(r)}</div>
      <div class="metrics">
        <div class="metric ${r.alarm_temp?'hot':''}"><div class="lab">温度</div>
          <div class="num">${t===null?'--':t.toFixed(1)}<small>℃</small></div></div>
        <div class="metric"><div class="lab">湿度</div>
          <div class="num">${h===null?'--':h.toFixed(1)}<small>%</small></div></div>
        <div class="metric ${r.alarm_smoke?'hot':''}"><div class="lab">烟雾</div>
          <div class="num">${s===null?'--':s}</div></div>
      </div>
      <canvas class="spark" id="sp-${r.dev_id}"></canvas>
      <div class="foot"><span>累计 ${r.total} 条</span><span>${fmtTs(l?l.ts:null)}</span></div>
    </div>`;
  }).join('');

  d.rooms.forEach(r=>{
    drawSpark('sp-'+r.dev_id, (r.history||[]).map(x=>x.temp), r.color, TH.temp);
  });
}

function fitCanvas(c){
  const ratio = window.devicePixelRatio||1;
  const w=c.clientWidth, h=c.clientHeight;
  c.width=w*ratio; c.height=h*ratio;
  const ctx=c.getContext('2d'); ctx.setTransform(ratio,0,0,ratio,0,0);
  return {ctx,w,h};
}

function drawSpark(id, vals, color, th){
  const c=document.getElementById(id); if(!c||!vals.length)return;
  const {ctx,w,h}=fitCanvas(c);
  const lo=20, hi=Math.max(40, Math.max.apply(null,vals)*1.1);
  const y=v=>h-4-(v-lo)/(hi-lo)*(h-10);
  ctx.clearRect(0,0,w,h);
  ctx.strokeStyle='rgba(239,68,68,.3)';ctx.setLineDash([4,4]);
  ctx.beginPath();ctx.moveTo(0,y(th));ctx.lineTo(w,y(th));ctx.stroke();ctx.setLineDash([]);
  ctx.strokeStyle=color;ctx.lineWidth=2;ctx.beginPath();
  vals.forEach((v,i)=>{const x=i/(vals.length-1||1)*w; i?ctx.lineTo(x,y(v)):ctx.moveTo(x,y(v));});
  ctx.stroke();
}

function drawMain(d){
  const c=document.getElementById('main');
  const {ctx,w,h}=fitCanvas(c);
  ctx.clearRect(0,0,w,h);
  const pad=30, top=12, bot=h-24;
  let all=[];
  d.rooms.forEach(r=>(r.history||[]).forEach(x=>all.push(x.temp)));
  const lo=20, hi=Math.max(40,Math.max.apply(null,all.concat([TH.temp]))*1.05);
  const Y=v=>bot-(v-lo)/(hi-lo)*(bot-top);
  ctx.strokeStyle='rgba(147,164,191,.15)';ctx.lineWidth=1;
  [0,.25,.5,.75,1].forEach(p=>{const yy=top+p*(bot-top);ctx.beginPath();ctx.moveTo(pad,yy);ctx.lineTo(w,yy);ctx.stroke();});
  ctx.fillStyle='#93a4bf';ctx.font='11px sans-serif';ctx.fillText(hi.toFixed(0)+'℃',4,top+10);
  ctx.fillText(lo+'℃',4,bot);
  ctx.strokeStyle='rgba(239,68,68,.55)';ctx.setLineDash([6,5]);ctx.beginPath();
  ctx.moveTo(pad,Y(TH.temp));ctx.lineTo(w,Y(TH.temp));ctx.stroke();ctx.setLineDash([]);
  ctx.fillStyle='#ef4444';ctx.fillText('阈值 '+TH.temp+'℃',w-80,Y(TH.temp)-6);
  d.rooms.forEach(r=>{
    const vals=(r.history||[]).map(x=>x.temp); if(!vals.length)return;
    ctx.strokeStyle=r.color;ctx.lineWidth=2;ctx.beginPath();
    vals.forEach((v,i)=>{
      const x=pad+i/((vals.length-1)||1)*(w-pad-8);
      i?ctx.lineTo(x,Y(v)):ctx.moveTo(x,Y(v));
    });
    ctx.stroke();
  });
}

function updateKpi(d){
  const rooms=d.rooms||[];
  const on=rooms.filter(r=>r.online).length;
  const al=rooms.filter(r=>r.alarm_temp||r.alarm_smoke).length;
  document.getElementById('kpi-online').innerHTML=on+'<small>/3</small>';
  document.getElementById('kpi-alarm').textContent=al;
  document.getElementById('kpi-alarm').style.color=al?'var(--red)':'var(--text)';
  document.getElementById('kpi-total').textContent=d.total||0;
  const sys=document.getElementById('kpi-sys');
  sys.textContent=al?'报警中':'正常';
  sys.style.color=al?'var(--red)':'var(--green)';
  document.getElementById('upd').textContent=d.server_time||'--:--:--';
}

async function fetchData(){
  try{
    const res=await fetch('/api/data',{cache:'no-store'});
    const d=await res.json();
    if(d.error){document.getElementById('rooms').innerHTML='<div class="empty">'+d.error+'</div>';return;}
    lastData=d;
    TH.temp=(d.threshold&&d.threshold.temp)||TH.temp;
    TH.smoke=(d.threshold&&d.threshold.smoke)||TH.smoke;
    updateKpi(d);renderRooms(d);drawMain(d);
  }catch(e){console.error(e);}
}

fetchData();
setInterval(fetchData, 2000);
window.addEventListener('resize',()=>{if(lastData){renderRooms(lastData);drawMain(lastData);}});
</script>
</body>
</html>'''


class DashboardHandler(BaseHTTPRequestHandler):
    """标准库 HTTP 请求处理器：/ 返回网页，/api/data 返回 JSON"""

    def _send(self, status, body, content_type):
        if isinstance(body, str):
            body = body.encode('utf-8')
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split('?', 1)[0]
        if path == '/api/data':
            data, status = build_data()
            self._send(status, json.dumps(data, ensure_ascii=False),
                       'application/json; charset=utf-8')
        elif path == '/' or path == '/index.html':
            self._send(200, HTML, 'text/html; charset=utf-8')
        else:
            self._send(404, 'Not Found', 'text/plain; charset=utf-8')

    def log_message(self, fmt, *args):
        # 静默访问日志，避免每 2 秒刷屏；需要调试可注释掉此方法
        pass


if __name__ == '__main__':
    print('=' * 60)
    print('  智慧寝室浏览器实时看板（纯标准库版，无需安装任何包）')
    print('  数据库:', DB_PATH)
    print('  本机打开: http://127.0.0.1:%d' % PORT)
    print('  外部打开: http://<虚拟机IP>:%d' % PORT)
    print('  按 Ctrl+C 停止')
    print('=' * 60)
    server = ThreadingHTTPServer(('0.0.0.0', PORT), DashboardHandler)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print('\n看板已停止')
        server.shutdown()
