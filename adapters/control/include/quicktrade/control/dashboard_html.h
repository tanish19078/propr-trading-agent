#pragma once

#include <string_view>

namespace quicktrade::control {

// Self-contained zero-CDN one-click trading control dashboard served at GET /.
inline constexpr std::string_view kDashboardHtml = R"QUICKTRADE_HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>QuickTrade — One-Click Control Terminal</title>
<style>
  :root{--bg:#0b0f14;--card:#121822;--card2:#0e141d;--bd:#222c3a;--fg:#e6edf5;--mut:#8b9bb0;--acc:#3b82f6;--ok:#10b981;--warn:#f59e0b;--bad:#ef4444;--r:10px;--mono:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}
  *{box-sizing:border-box}
  body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif}
  .wrap{max-width:1160px;margin:0 auto;padding:18px;display:flex;flex-direction:column;gap:14px}
  .top{display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:12px}
  .brand{display:flex;align-items:center;gap:10px}
  .brand h1{margin:0;font-size:18px;letter-spacing:-.01em}
  .pill{display:inline-flex;align-items:center;gap:6px;padding:3px 10px;border-radius:999px;font:600 11px var(--mono);border:1px solid var(--bd);background:var(--card)}
  .dot{width:8px;height:8px;border-radius:50%;background:var(--mut)}
  .dot.live{background:var(--ok);box-shadow:0 0 8px var(--ok)}
  .dot.blind{background:var(--warn)}
  .dot.halt{background:var(--bad)}
  .card{background:var(--card);border:1px solid var(--bd);border-radius:var(--r);padding:15px}
  .grid4{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:10px}
  .grid2{display:grid;grid-template-columns:1.35fr 1fr;gap:14px}
  @media(max-width:820px){.grid4{grid-template-columns:repeat(2,1fr)}.grid2{grid-template-columns:1fr}}
  .k-lbl{font:600 10.5px var(--mono);text-transform:uppercase;letter-spacing:.06em;color:var(--mut)}
  .k-val{font:700 22px var(--mono);margin-top:4px}
  .k-sub{font:11.5px var(--mono);color:var(--mut);margin-top:2px}
  .ok{color:var(--ok)}.bad{color:var(--bad)}.warn{color:var(--warn)}.acc{color:var(--acc)}
  .controls{display:flex;flex-wrap:wrap;gap:10px;align-items:flex-end}
  .field{display:flex;flex-direction:column;gap:4px}
  .field label{font:600 10.5px var(--mono);text-transform:uppercase;color:var(--mut)}
  select,input[type=text],input[type=number]{background:var(--card2);color:var(--fg);border:1px solid var(--bd);border-radius:7px;padding:7px 10px;font:13px var(--mono);min-width:130px}
  .chk{display:flex;align-items:center;gap:6px;padding:7px 10px;border:1px solid var(--bd);border-radius:7px;background:var(--card2);font:12px var(--mono);cursor:pointer}
  button{border:1px solid var(--bd);border-radius:7px;padding:8px 14px;font:600 12.5px var(--mono);cursor:pointer;color:var(--fg);background:#1b2433;transition:filter 120ms}
  button:hover:not(:disabled){filter:brightness(1.15)}
  button:disabled{opacity:.45;cursor:not-allowed}
  .btn-start{background:#059669;border-color:#10b981;color:#fff}
  .btn-stop{background:#334155;border-color:#475569}
  .btn-kill{background:#b91c1c;border-color:#ef4444;color:#fff}
  .btn-util{background:#1e3a8a;border-color:#3b82f6;color:#fff}
  .sec-h{display:flex;align-items:center;justify-content:space-between;margin-bottom:10px;gap:8px;flex-wrap:wrap}
  .sec-h h2{margin:0;font-size:13.5px;font-weight:600}
  #eq-svg{width:100%;height:190px;display:block;background:var(--card2);border:1px solid var(--bd);border-radius:8px}
  .log{height:190px;overflow-y:auto;background:var(--card2);border:1px solid var(--bd);border-radius:8px;padding:10px;font:11.5px/1.55 var(--mono)}
  .log div{white-space:pre-wrap;word-break:break-word}
  table{width:100%;border-collapse:collapse;font:12px var(--mono)}
  th{text-align:left;font-size:10.5px;text-transform:uppercase;color:var(--mut);padding:6px 8px;border-bottom:1px solid var(--bd)}
  td{padding:7px 8px;border-bottom:1px solid var(--bd)}
  tr:last-child td{border-bottom:none}
  .num{text-align:right}
  .msg{font:12px var(--mono);min-height:18px;color:var(--mut)}
</style>
</head>
<body>
<div class="wrap">
  <div class="top">
    <div class="brand">
      <h1>QuickTrade</h1>
      <span class="pill"><span id="st-dot" class="dot"></span><span id="st-txt">IDLE</span></span>
      <span class="pill" id="net-pill">LOOPBACK · 127.0.0.1</span>
    </div>
    <button id="btn-kill" class="btn-kill" onclick="doKill()">EMERGENCY KILL &amp; FLATTEN</button>
  </div>

  <div class="card">
    <div class="controls">
      <div class="field">
        <label>Mode</label>
        <select id="sel-mode">
          <option value="sim">Offline Simulator</option>
          <option value="hyperliquid">Hyperliquid Testnet (WS)</option>
        </select>
      </div>
      <div class="field">
        <label>Strategy</label>
        <select id="sel-strat">
          <option value="adaptive">adaptive</option>
          <option value="momentum">momentum</option>
          <option value="range_mr">range_mr</option>
          <option value="donchian_breakout">donchian_breakout</option>
          <option value="ma_cross">ma_cross</option>
        </select>
      </div>
      <div class="field">
        <label>Assets (CSV)</label>
        <input id="inp-asset" type="text" value="BTC,ETH,SOL" style="width:140px;min-width:120px">
      </div>
      <div class="field">
        <label>Sim Ticks</label>
        <input id="inp-ticks" type="number" value="4000" min="200" max="50000" style="width:105px;min-width:90px">
      </div>
      <label class="chk"><input id="chk-dry" type="checkbox" checked> Dry-Run (Safe)</label>
      <button id="btn-start" class="btn-start" onclick="doStart()">One-Click Start</button>
      <button id="btn-stop" class="btn-stop" onclick="doStop()">Stop</button>
      <button class="btn-util" onclick="doBench()">50k Bench</button>
      <button class="btn-util" onclick="doHlCheck()">Testnet Ping</button>
    </div>
    <div id="ticker-strip" style="display:flex;flex-wrap:wrap;gap:8px;margin-top:10px"></div>
    <div id="banner" class="msg" style="margin-top:8px"></div>
  </div>

  <div class="grid4">
    <div class="card">
      <div class="k-lbl">Account Equity</div>
      <div id="k-eq" class="k-val">$5,000.00</div>
      <div id="k-pnl" class="k-sub">Net PnL: $0.00</div>
    </div>
    <div class="card">
      <div class="k-lbl">Mark Price</div>
      <div id="k-px" class="k-val">—</div>
      <div id="k-ticks" class="k-sub">Ticks: 0</div>
    </div>
    <div class="card">
      <div class="k-lbl">Trades / Risk</div>
      <div id="k-trades" class="k-val">0 fills</div>
      <div id="k-wl" class="k-sub">W/L: 0/0 · BE locks: 0</div>
    </div>
    <div class="card">
      <div class="k-lbl">HWM / Max DD</div>
      <div id="k-hwm" class="k-val">$5,000.00</div>
      <div id="k-dd" class="k-sub">Max DD: $0.00</div>
    </div>
  </div>

  <div class="grid2">
    <div class="card">
      <div class="sec-h">
        <h2>Live Equity Curve</h2>
        <span id="ws-pill" class="pill">WS: —</span>
      </div>
      <svg id="eq-svg" viewBox="0 0 600 190" preserveAspectRatio="none"></svg>
    </div>
    <div class="card">
      <div class="sec-h">
        <h2>Live Engine Events</h2>
        <span id="key-pill" class="pill">HL Key: checking...</span>
      </div>
      <div id="ev-log" class="log"></div>
    </div>
  </div>

  <div class="grid2">
    <div class="card">
      <div class="sec-h"><h2>Open Positions</h2></div>
      <div style="overflow-x:auto">
        <table>
          <thead><tr><th>Asset</th><th>Side</th><th class="num">Qty</th><th class="num">Entry</th><th class="num">Mark</th><th class="num">uPnL</th></tr></thead>
          <tbody id="pos-body"><tr><td colspan="6" style="color:var(--mut)">Flat (no open positions)</td></tr></tbody>
        </table>
      </div>
    </div>
    <div class="card">
      <div class="sec-h"><h2>Diagnostics (Bench / Hyperliquid Testnet)</h2></div>
      <div id="diag-box" class="log">Click "50k Bench" or "Testnet Ping" to run live diagnostics.</div>
    </div>
  </div>
</div>

<script>
const $=id=>document.getElementById(id);
const fmtUsd=(v,d=2)=>'$'+Number(v||0).toLocaleString(undefined,{minimumFractionDigits:d,maximumFractionDigits:d});
const setBanner=(t,cls='')=>{const b=$('banner');b.textContent=t;b.className='msg '+cls;};

async function api(path,method='GET',body=null){
  const opt={method,headers:{'Content-Type':'application/json'}};
  if(body!==null)opt.body=JSON.stringify(body);
  const r=await fetch(path,opt);
  return r.json();
}

function drawEquity(hist){
  const svg=$('eq-svg');
  if(!hist||hist.length<2){
    svg.innerHTML='<text x="300" y="98" text-anchor="middle" fill="#64748b" font-family="monospace" font-size="12">Start a session to stream live equity</text>';
    return;
  }
  const vals=hist.map(p=>p.eq);
  let mn=Math.min(...vals),mx=Math.max(...vals);
  if(mx-mn<0.01){mn-=0.5;mx+=0.5;}
  const W=600,H=190,P=14;
  const pts=hist.map((p,i)=>{
    const x=P+(i/(hist.length-1))*(W-2*P);
    const y=H-P-((p.eq-mn)/(mx-mn))*(H-2*P);
    return x.toFixed(1)+','+y.toFixed(1);
  }).join(' ');
  const up=vals[vals.length-1]>=vals[0];
  const col=up?'#10b981':'#ef4444';
  const area=P+','+(H-P)+' '+pts+' '+(W-P)+','+(H-P);
  svg.innerHTML=`<polygon points="${area}" fill="${col}" fill-opacity="0.12"/>
    <polyline fill="none" stroke="${col}" stroke-width="2.2" points="${pts}"/>
    <text x="12" y="18" fill="#8b9bb0" font-family="monospace" font-size="10.5">max ${fmtUsd(mx)}</text>
    <text x="12" y="${H-6}" fill="#8b9bb0" font-family="monospace" font-size="10.5">min ${fmtUsd(mn)}</text>`;
}

function renderStatus(s){
  if(!s||!s.ok)return;
  $('st-txt').textContent=s.app_state+(s.running?' ('+s.mode.toUpperCase()+')':'');
  const dot=$('st-dot');
  dot.className='dot '+(s.app_state==='LIVE'?'live':(s.app_state==='BLIND'?'blind':(s.app_state==='HALTED'?'halt':'')));
  $('btn-start').disabled=s.running;
  $('btn-stop').disabled=!s.running;
  $('k-eq').textContent=fmtUsd(s.equity_usd);
  const pnl=s.net_pnl_usd||0;
  const pnlEl=$('k-pnl');
  pnlEl.textContent='Net PnL: '+(pnl>=0?'+':'')+fmtUsd(pnl);
  pnlEl.className='k-sub '+(pnl>0?'ok':(pnl<0?'bad':''));
  $('k-px').textContent=s.last_price_usd>0?fmtUsd(s.last_price_usd):'—';
  $('k-ticks').textContent='Ticks: '+s.ticks+(s.total_ticks>0?' / '+s.total_ticks:'');
  const ts=$('ticker-strip');
  const pxEntries=Object.entries(s.asset_prices||{});
  ts.innerHTML=pxEntries.map(([sym,px])=>`<span class="pill"><strong>${sym}</strong>&nbsp;${fmtUsd(px,px<10?4:2)}</span>`).join('');
  $('k-trades').textContent=s.fills+' fills';
  $('k-wl').textContent=`W/L: ${s.wins}/${s.losses} · BE locks: ${s.breakeven_moves}`;
  $('k-hwm').textContent=fmtUsd(s.hwm_usd);
  $('k-dd').textContent='Max DD: '+fmtUsd(s.max_dd_usd);
  $('ws-pill').textContent=s.mode==='hyperliquid'?('WS: '+(s.ws_connected?'CONNECTED':'DOWN')+' (rc='+s.ws_reconnects+')'):('Mode: '+s.mode.toUpperCase());
  $('net-pill').textContent=s.mainnet?'MAINNET (UNLOCKED)':'TESTNET-FIRST · MAINNET LOCKED';
  drawEquity(s.equity_history);

  const pb=$('pos-body');
  if(!s.open_positions||!s.open_positions.length){
    pb.innerHTML='<tr><td colspan="6" style="color:var(--mut)">Flat (no open positions)</td></tr>';
  }else{
    pb.innerHTML=s.open_positions.map(p=>`<tr>
      <td><strong>${p.asset}</strong></td>
      <td class="${p.side==='long'?'ok':'bad'}">${p.side.toUpperCase()}</td>
      <td class="num">${p.qty}</td>
      <td class="num">${fmtUsd(p.entry_usd)}</td>
      <td class="num">${fmtUsd(p.mark_usd)}</td>
      <td class="num ${p.upnl_usd>=0?'ok':'bad'}">${(p.upnl_usd>=0?'+':'')+fmtUsd(p.upnl_usd)}</td>
    </tr>`).join('');
  }
  $('ev-log').innerHTML=(s.recent_events||[]).map(e=>{
    const c=e.level==='error'?'bad':(e.level==='ok'?'ok':(e.level==='warn'?'warn':''));
    return `<div class="${c}">[${new Date(e.ts*1000).toISOString().slice(11,19)}] ${e.msg}</div>`;
  }).join('');
}

async function doStart(){
  setBanner('Starting session...');
  const res=await api('/api/start','POST',{
    mode:$('sel-mode').value,
    strategy:$('sel-strat').value,
    asset:$('inp-asset').value.trim().toUpperCase()||'BTC',
    dry_run:$('chk-dry').checked,
    ticks:parseInt($('inp-ticks').value,10)||4000,
    ticks_per_step:25,
    step_delay_ms:35
  });
  if(!res.ok){setBanner('Error: '+res.error,'bad');return;}
  setBanner('Session started cleanly.','ok');
  renderStatus(res);
}

async function doStop(){
  const res=await api('/api/stop','POST',{});
  setBanner('Session stopped.','warn');
  renderStatus(res);
}

async function doKill(){
  const res=await api('/api/kill','POST',{});
  setBanner('EMERGENCY KILL & FLATTEN SENT!','bad');
  renderStatus(res);
}

async function doBench(){
  $('diag-box').textContent='Running 50,000-tick full-stack benchmark across all 5 strategies...';
  const res=await api('/api/bench','POST',{});
  if(!res.ok){$('diag-box').textContent='Benchmark error: '+res.error;return;}
  $('diag-box').textContent=res.results.map(r=>
    `${r.strategy.padEnd(18)} ${r.ms.toFixed(1).padStart(5)} ms  (${r.m_ticks_per_sec.toFixed(1).padStart(5)} M/s, ${r.ns_per_tick.toFixed(1).padStart(5)} ns/tick, trades=${r.trades})`
  ).join('\n');
}

async function doHlCheck(){
  $('diag-box').textContent='Querying https://api.hyperliquid-testnet.xyz/info ...';
  const res=await api('/api/hl-check','GET');
  if(!res.ok){$('diag-box').textContent='Hyperliquid check error: '+res.error;return;}
  const lines=[`Network: ${res.network} | Assets: ${res.universe_assets} | Live Mids: ${res.live_mids}`];
  (res.coins||[]).forEach(c=>lines.push(`  ${c.coin.padEnd(5)} id=${c.asset_id} szDec=${c.sz_decimals} maxLev=${c.max_leverage}x  mid=${fmtUsd(c.mid_usd,4)}`));
  $('diag-box').textContent=lines.join('\n');
}

async function init(){
  try{
    const meta=await api('/api/strategies');
    if(meta.ok){
      $('key-pill').textContent='HL Key: '+(meta.hyperliquid_key_configured?'LOADED':'NOT SET (Sim ready)');
    }
  }catch(_){}
  const poll=async()=>{try{renderStatus(await api('/api/status'));}catch(_){}};
  await poll();
  setInterval(poll,450);
}
init();
</script>
</body>
</html>
)QUICKTRADE_HTML";

}  // namespace quicktrade::control
