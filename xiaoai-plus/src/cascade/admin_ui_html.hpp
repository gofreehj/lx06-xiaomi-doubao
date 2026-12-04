#pragma once

namespace xiaoai_plus::cascade {

inline constexpr const char* kAdminUiHtml = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>小爱豆包控制台 · AX5</title>
<style>
:root{--bg:#f4f6f9;--card:#fff;--fg:#1a1d24;--muted:#6b7280;--bd:#e5e7eb;--pri:#2563eb;--ok:#16a34a;--warn:#d97706;--err:#dc2626;--chip:#eef2ff;--sw:#d1d5db}
@media(prefers-color-scheme:dark){:root{--bg:#0f1117;--card:#181c24;--fg:#f3f4f6;--muted:#9ca3af;--bd:#2a303c;--pri:#3b82f6;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444;--chip:#1e293b;--sw:#374151}}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--fg);padding:12px;max-width:780px;margin:0 auto;line-height:1.45}
header{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px;gap:8px}
h1{font-size:17px;font-weight:700}
.hdr-r{display:flex;align-items:center;gap:6px}
.badge{display:inline-flex;align-items:center;gap:5px;padding:3px 9px;border-radius:999px;font-size:12px;font-weight:600;background:var(--chip)}
.dot{width:8px;height:8px;border-radius:50%;background:var(--muted)}
.dot.ok{background:var(--ok)}.dot.err{background:var(--err)}
.tabs{display:flex;gap:6px;background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:4px;margin-bottom:12px}
.tab{flex:1;border:none;background:transparent;color:var(--muted);padding:8px 6px;border-radius:9px;font-size:13px;font-weight:700;cursor:pointer;text-align:center}
.tab.active{background:var(--pri);color:#fff}
.card{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:14px;margin-bottom:12px}
.card h2{font-size:14px;font-weight:700;margin-bottom:10px;display:flex;justify-content:space-between;align-items:center;gap:8px}
.grid{display:grid;grid-template-columns:repeat(2,1fr);gap:8px}
@media(min-width:560px){.grid.g4{grid-template-columns:repeat(4,1fr)}}
.stat{background:var(--bg);border-radius:8px;padding:8px 10px}
.stat .k{font-size:11px;color:var(--muted)}.stat .v{font-size:15px;font-weight:700;margin-top:2px}
.row{display:flex;gap:8px;flex-wrap:wrap;margin-top:10px;align-items:center}
button{border:1px solid var(--bd);background:var(--card);color:var(--fg);padding:7px 12px;border-radius:8px;font-size:13px;font-weight:600;cursor:pointer}
button.pri{background:var(--pri);border-color:var(--pri);color:#fff}
button.warn{background:var(--warn);border-color:var(--warn);color:#fff}
button.sm{padding:4px 9px;font-size:12px}
button.pill{border-radius:999px;padding:5px 12px;font-size:12px;background:var(--bg)}
button.pill.active{background:var(--pri);border-color:var(--pri);color:#fff}
label.fl{display:flex;justify-content:space-between;align-items:center;font-size:12px;color:var(--muted);margin:9px 0 4px}
input,select,textarea{width:100%;padding:8px 10px;border:1px solid var(--bd);border-radius:8px;background:var(--bg);color:var(--fg);font-size:13px}
input.dirty,select.dirty,textarea.dirty{border-color:var(--pri);box-shadow:0 0 0 1px var(--pri)}
textarea{min-height:70px;resize:vertical}
.split{display:grid;grid-template-columns:1fr;gap:8px}
@media(min-width:520px){.split{grid-template-columns:1fr 1fr}}
.tag{font-size:10px;padding:1px 6px;border-radius:999px;font-weight:600;flex-shrink:0}
.tag.hot{background:rgba(22,163,74,.14);color:var(--ok)}
.tag.rst{background:rgba(217,119,6,.14);color:var(--warn)}
details.grp{border:1px solid var(--bd);border-radius:10px;padding:9px 11px;margin-bottom:8px;background:var(--bg)}
details.grp summary{cursor:pointer;list-style:none;display:flex;justify-content:space-between;align-items:center;gap:8px;font-size:13px;font-weight:700}
details.grp summary::-webkit-details-marker{display:none}
details.grp .sum{font-size:11px;font-weight:500;color:var(--muted);overflow:hidden;text-overflow:ellipsis;white-space:nowrap;max-width:54%}
.kvlist{margin-top:8px;padding-top:6px;border-top:1px solid var(--bd)}
.sw-row{display:flex;align-items:center;justify-content:space-between;gap:10px;padding:8px 2px;border-bottom:1px solid var(--bd)}
.sw-left{display:flex;align-items:center;gap:6px;font-size:13px;font-weight:500;text-align:left;flex:1}
.switch{position:relative;display:inline-block;width:44px;height:24px;flex-shrink:0;cursor:pointer}
.switch input{opacity:0;width:0;height:0;position:absolute}
.slider{position:absolute;inset:0;background:var(--sw);border-radius:999px;transition:.2s}
.slider:before{content:"";position:absolute;height:18px;width:18px;left:3px;bottom:3px;background:#fff;border-radius:50%;transition:.2s;box-shadow:0 1px 3px rgba(0,0,0,.25)}
.switch input:checked+.slider{background:var(--pri)}
.switch input:checked+.slider:before{transform:translateX(20px)}
.u-row{display:flex;justify-content:space-between;font-size:12px;padding:5px 0;border-top:1px solid var(--bd);color:var(--muted)}
.u-row b{color:var(--fg)}
.turn{border-top:1px solid var(--bd);padding:8px 0;font-size:12px}
.turn:first-child{border-top:none;padding-top:0}
.turn .q{font-weight:600}.turn .a{color:var(--muted);margin-top:2px}
.turn .m{font-size:11px;color:var(--muted);margin-top:3px;font-family:monospace}
pre{background:var(--bg);border:1px solid var(--bd);border-radius:8px;padding:8px;font-size:11px;max-height:240px;overflow:auto;white-space:pre-wrap;word-break:break-all}
.toast{position:fixed;bottom:16px;left:50%;transform:translateX(-50%);background:#111827;color:#fff;padding:8px 14px;border-radius:8px;font-size:13px;display:none;z-index:99}
.modal{position:fixed;inset:0;background:rgba(0,0,0,.6);display:none;align-items:center;justify-content:center;padding:16px;z-index:100}
.modal .box{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:18px;width:100%;max-width:340px}
.errtxt{color:var(--err);font-size:12px;margin-top:6px;min-height:16px}
.hide{display:none!important}
</style>
</head>
<body>
<header>
  <h1>小爱豆包 · AX5</h1>
  <div class="hdr-r">
    <span class="badge"><span id="lxDot" class="dot"></span><span id="lxTxt">未登录</span></span>
    <button id="logoutBtn" class="sm hide" onclick="logout()">退出</button>
  </div>
</header>

<div id="mainApp" class="hide">
  <div class="tabs">
    <button class="tab active" data-t="overview" onclick="switchTab('overview')">概览</button>
    <button class="tab" data-t="config" onclick="switchTab('config')">配置</button>
    <button class="tab" data-t="logs" onclick="switchTab('logs')">对话与日志</button>
  </div>

  <!-- Tab 1: 概览 -->
  <div id="tab_overview">
    <div class="card">
      <h2><span>运行状态</span><span id="fsmBadge" class="badge">IDLE</span></h2>
      <div class="grid">
        <div class="stat"><div class="k">AX5 净可用内存</div><div class="v" id="sMem">-</div></div>
        <div class="stat"><div class="k">服务内存 (VmRSS)</div><div class="v" id="sRss">-</div></div>
      </div>
      <div class="row">
        <button onclick="doAction('clear_history')">清空对话记忆</button>
        <button class="warn" onclick="doAction('restart')">重启服务</button>
        <button class="sm" style="margin-left:auto" onclick="loadStatus()">刷新</button>
      </div>
    </div>

    <div class="card">
      <h2><span>用量统计</span><span id="uDate" style="font-size:11px;color:var(--muted)">今日</span></h2>
      <div class="grid g4">
        <div class="stat"><div class="k">今日对话</div><div class="v" id="uTurns">-</div></div>
        <div class="stat"><div class="k">ASR 录音</div><div class="v" id="uAsr">-</div></div>
        <div class="stat"><div class="k">LLM Token</div><div class="v" id="uTok">-</div></div>
        <div class="stat"><div class="k">TTS 字数</div><div class="v" id="uTts">-</div></div>
      </div>
      <details style="margin-top:9px">
        <summary style="cursor:pointer;font-size:12px;font-weight:600;color:var(--pri)">查看近 7 天每日用量（断电前保留于内存盘）</summary>
        <div id="recentUsageBox" style="margin-top:6px"></div>
      </details>
    </div>

    <div class="card">
      <h2><span>角色设定</span><span class="tag hot">0 秒热生效 · 无需重启</span></h2>
      <div class="row" style="margin-top:0" id="presetBar">
        <button class="pill" data-p="daily" onclick="setPreset('daily')">日常助手</button>
        <button class="pill" data-p="english" onclick="setPreset('english')">儿童英语陪练</button>
        <button class="pill" data-p="story" onclick="setPreset('story')">睡前故事大王</button>
        <button class="pill" data-p="wiki" onclick="setPreset('wiki')">百科小博士</button>
      </div>
      <label class="fl"><span>系统人设 (system_prompt)</span><span class="tag hot">热生效</span></label>
      <textarea id="q_prompt" oninput="syncQuick('llm','system_prompt',this.value)"></textarea>
      <div class="split">
        <div>
          <label class="fl"><span>播报音量增益 playback_gain</span><span class="tag hot">热生效</span></label>
          <input id="q_gain" type="number" step="0.1" min="0.5" max="4.0" oninput="syncQuick('tts','playback_gain',+this.value)">
        </div>
        <div>
          <label class="fl"><span>静默退出 idle_seconds (秒)</span><span class="tag hot">热生效</span></label>
          <input id="q_idle" type="number" min="3" max="300" oninput="syncQuick('conversation','idle_seconds',parseInt(this.value,10))">
        </div>
      </div>
      <div class="row">
        <button class="pri" onclick="saveAll(false)">保存热生效 <span class="dirtyBadge"></span></button>
      </div>
    </div>
  </div>

  <!-- Tab 2: 配置 -->
  <div id="tab_config" class="hide">
    <div class="card">
      <h2><span>完整配置中心（cascade.ini 全分组 KV）</span><span style="font-size:11px;color:var(--muted)">密钥自动脱敏</span></h2>
      <div id="groupsBox"></div>
      <div class="row">
        <button class="pri" onclick="saveAll(false)">保存修改 <span class="dirtyBadge"></span></button>
        <button onclick="saveAll(true)">保存并重启生效</button>
      </div>
    </div>
  </div>

  <!-- Tab 3: 对话与日志 -->
  <div id="tab_logs" class="hide">
    <div class="card">
      <h2><span>最近 20 轮对话与分段耗时</span><button class="sm" onclick="loadTurns()">刷新</button></h2>
      <div id="turnsBox" style="color:var(--muted);font-size:12px">暂无记录</div>
    </div>
    <div class="card">
      <h2><span>AX5 实时日志（最近 80 行）</span><button class="sm" onclick="loadTurns()">刷新</button></h2>
      <pre id="logBox"></pre>
    </div>
  </div>
</div>

<div id="toast" class="toast"></div>
<div id="authModal" class="modal">
  <div class="box">
    <h2 style="margin-bottom:10px">输入 AX5 控制台口令</h2>
    <input id="authPwd" type="password" placeholder="请输入口令" onkeydown="if(event.key==='Enter')submitAuth()">
    <div id="authErr" class="errtxt"></div>
    <div class="row"><button class="pri" style="width:100%" onclick="submitAuth()">登录</button></div>
  </div>
</div>

<script>
const PRESETS={
  daily:'你是小爱音箱上的语音助手，请用自然、简洁、口语化的中文回答，通常1到3句话，不要使用Markdown或列表。',
  english:'你是孩子的英语口语陪练老师。先用简单地道的英文回应，再用简短中文解释或鼓励，每次1到3句话，口语化，不要使用Markdown。',
  story:'你是温柔幽默的睡前故事大王，用生动口语化的中文给小朋友讲简短有趣的故事，节奏舒缓，不要使用Markdown或列表。',
  wiki:'你是博学耐心的百科小博士，用通俗易懂、像给孩子讲道理一样的口语化中文解答问题，每次2到4句话，不要使用Markdown。'
};
let tok=localStorage.getItem('ax5_admin_tok')||'';
let curTab=localStorage.getItem('ax5_admin_tab')||'overview';
let authed=false, pollTimer=null, origMap={}, dirtyMap={};

function toast(m){const t=document.getElementById('toast');t.textContent=m;t.style.display='block';clearTimeout(t._tm);t._tm=setTimeout(()=>t.style.display='none',2400);}
function esc(s){return String(s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));}

function stopPoll(){if(pollTimer){clearInterval(pollTimer);pollTimer=null;}}
function startPoll(){
  stopPoll();
  pollTimer=setInterval(()=>{if(authed && document.visibilityState==='visible')loadStatus().catch(()=>{});},5000);
}
document.addEventListener('visibilitychange',()=>{
  if(authed && document.visibilityState==='visible') loadStatus().catch(()=>{});
});

function switchTab(t){
  curTab=t;
  localStorage.setItem('ax5_admin_tab',t);
  document.querySelectorAll('.tab').forEach(b=>b.classList.toggle('active',b.dataset.t===t));
  ['overview','config','logs'].forEach(k=>{
    document.getElementById('tab_'+k).classList.toggle('hide',k!==t);
  });
  if(authed && t==='logs') loadTurns().catch(()=>{});
}

function requireAuth(msg){
  authed=false;
  stopPoll();
  document.getElementById('mainApp').classList.add('hide');
  document.getElementById('logoutBtn').classList.add('hide');
  document.getElementById('lxDot').className='dot err';
  document.getElementById('lxTxt').textContent='未认证';
  document.getElementById('authErr').textContent=msg||'';
  document.getElementById('authModal').style.display='flex';
  setTimeout(()=>document.getElementById('authPwd').focus(),50);
}

async function api(p,opt={}){
  opt.headers=Object.assign({'Content-Type':'application/json','X-Admin-Token':tok},opt.headers||{});
  const r=await fetch(p,opt);
  if(r.status===401){requireAuth('口令错误或已过期，请重新输入');throw new Error('unauthorized');}
  return r.json();
}

async function bootstrap(){
  if(!tok){requireAuth('');return;}
  try{
    await loadStatus();
    authed=true;
    document.getElementById('authModal').style.display='none';
    document.getElementById('mainApp').classList.remove('hide');
    document.getElementById('logoutBtn').classList.remove('hide');
    switchTab(curTab);
    await loadCfg();
    startPoll();
  }catch(e){}
}

async function submitAuth(){
  const v=document.getElementById('authPwd').value.trim();
  if(!v){document.getElementById('authErr').textContent='请输入口令';return;}
  tok=v;
  localStorage.setItem('ax5_admin_tok',tok);
  await bootstrap();
}

function logout(){
  tok='';
  localStorage.removeItem('ax5_admin_tok');
  document.getElementById('authPwd').value='';
  requireAuth('已退出登录');
}

async function loadStatus(){
  const d=await api('/api/status');
  document.getElementById('lxDot').className='dot '+(d.client_connected?'ok':'err');
  document.getElementById('lxTxt').textContent=d.client_connected?('LX06 在线 · shift='+d.s32_shift):'LX06 未连接';
  document.getElementById('fsmBadge').textContent=d.state;
  document.getElementById('sMem').textContent=d.mem_avail_mb+' MB';
  document.getElementById('sRss').textContent=d.vm_rss_mb+' MB';
  document.getElementById('uDate').textContent=d.usage.date||'今日';
  document.getElementById('uTurns').textContent=d.usage.turns+' 轮';
  document.getElementById('uAsr').textContent=Math.round(d.usage.asr_audio_ms/1000)+'s';
  document.getElementById('uTok').textContent=(d.usage.llm_prompt_tokens+d.usage.llm_completion_tokens);
  document.getElementById('uTts').textContent=d.usage.tts_chars+' 字';
  const rbox=document.getElementById('recentUsageBox');
  const days=d.recent_usage||[];
  rbox.innerHTML=days.length?days.map(x=>`<div class="u-row"><span>${esc(x.date)}</span><span><b>${x.turns}轮</b> · ASR ${Math.round(x.asr_audio_ms/1000)}s · Tok ${x.llm_prompt_tokens+x.llm_completion_tokens} · TTS ${x.tts_chars}字</span></div>`).join(''):'<div class="u-row">暂无记录</div>';
}

function fieldId(g,k){return 'f_'+g+'_'+k;}
function updateDirtyBadge(){
  const n=Object.keys(dirtyMap).length;
  document.querySelectorAll('.dirtyBadge').forEach(el=>el.textContent=n?('('+n+'项)'):'');
}
function markField(g,k,val,el){
  const id=g+'.'+k;
  if(String(val)===String(origMap[id])){delete dirtyMap[id];if(el)el.classList.remove('dirty');}
  else{dirtyMap[id]={g,k,val};if(el)el.classList.add('dirty');}
  updateDirtyBadge();
}
function highlightPreset(prompt){
  document.querySelectorAll('#presetBar .pill').forEach(b=>b.classList.toggle('active',PRESETS[b.dataset.p]===prompt));
}
function syncQuick(g,k,val){
  const el=document.getElementById(fieldId(g,k));
  if(el)el.value=val;
  markField(g,k,val,el);
  if(g==='llm'&&k==='system_prompt') highlightPreset(val);
}
function setPreset(k){
  const v=PRESETS[k];
  document.getElementById('q_prompt').value=v;
  syncQuick('llm','system_prompt',v);
  toast('已切换角色预设，点击「保存热生效」立即生效');
}

async function loadCfg(){
  const c=await api('/api/config');
  origMap={}; dirtyMap={}; updateDirtyBadge();
  document.getElementById('q_prompt').value=c.llm.system_prompt||'';
  document.getElementById('q_gain').value=c.tts.playback_gain;
  document.getElementById('q_idle').value=c.conversation.idle_seconds;
  highlightPreset(c.llm.system_prompt||'');

  const box=document.getElementById('groupsBox');
  box.innerHTML=(c.groups||[]).map(g=>{
    const items=g.fields.map(f=>{
      const id=fieldId(g.id,f.key);
      origMap[g.id+'.'+f.key]=f.value;
      const badge=f.hot?'<span class="tag hot">热生效</span>':'<span class="tag rst">需重启</span>';
      if(f.type==='bool'){
        return `<div class="sw-row"><div class="sw-left"><span>${esc(f.label)}</span>${badge}</div><label class="switch"><input id="${id}" type="checkbox" ${f.value?'checked':''} onchange="onField('${g.id}','${f.key}','bool',this)"><span class="slider"></span></label></div>`;
      }
      let ctrl='';
      if(f.type==='select'){
        const opts=(f.options||[]).map(o=>`<option value="${esc(o.v)}" ${String(o.v)===String(f.value)?'selected':''}>${esc(o.l)}</option>`).join('');
        ctrl=`<select id="${id}" onchange="onField('${g.id}','${f.key}','${typeof f.value==='number'?'int':'text'}',this)">${opts}</select>`;
      }else if(f.type==='textarea'){
        ctrl=`<textarea id="${id}" oninput="onField('${g.id}','${f.key}','text',this)">${esc(f.value||'')}</textarea>`;
      }else{
        const itype=(f.type==='int'||f.type==='number')?'number':'text';
        const step=f.type==='number'?' step="any"':'';
        const ph=f.type==='secret'?' placeholder="留空或 **** 不修改"':'';
        ctrl=`<input id="${id}" type="${itype}"${step}${ph} value="${esc(f.value??'')}" oninput="onField('${g.id}','${f.key}','${f.type}',this)">`;
      }
      return `<div><label class="fl"><span>${esc(f.label)}</span>${badge}</label>${ctrl}</div>`;
    }).join('');
    return `<details class="grp"><summary><span>${esc(g.title)}</span><span class="sum">${esc(g.summary||'')}</span></summary><div class="kvlist">${items}</div></details>`;
  }).join('');
}

function onField(g,k,t,el){
  let val=el.value;
  if(t==='bool') val=!!el.checked;
  else if(t==='int') val=parseInt(val,10);
  else if(t==='number') val=parseFloat(val);
  markField(g,k,val,el);
  if(g==='llm'&&k==='system_prompt'){document.getElementById('q_prompt').value=val;highlightPreset(val);}
  if(g==='tts'&&k==='playback_gain') document.getElementById('q_gain').value=val;
  if(g==='conversation'&&k==='idle_seconds') document.getElementById('q_idle').value=val;
}

async function saveAll(andRestart){
  const payload={};
  for(const id in dirtyMap){
    const {g,k,val}=dirtyMap[id];
    if(!payload[g]) payload[g]={};
    payload[g][k]=val;
  }
  if(!Object.keys(payload).length){
    if(andRestart){await doAction('restart');return;}
    toast('没有需要保存的改动');return;
  }
  const r=await api('/api/config',{method:'POST',body:JSON.stringify(payload)});
  if(!r.ok){toast('保存失败: '+(r.error||''));return;}
  if(payload.admin && payload.admin.password && !payload.admin.password.startsWith('****')){
    tok=payload.admin.password;
    localStorage.setItem('ax5_admin_tok',tok);
  }
  if(andRestart){toast('已保存，正在重启服务...');await doAction('restart');return;}
  toast(r.restart_required?'已保存（含需重启项，可点重启生效）':'已保存并 0 秒热生效！');
  await Promise.all([loadStatus(),loadCfg()]);
}

async function loadTurns(){
  const d=await api('/api/turns');
  const box=document.getElementById('turnsBox');
  if(!d.turns||!d.turns.length){box.textContent='暂无对话记录';}
  else{
    box.innerHTML=d.turns.slice().reverse().map(t=>`<div class="turn"><div class="q">#${t.turn_id} ${esc(t.asr_text||'(空)')}</div><div class="a">${esc(t.llm_text||t.local_intent||t.error||'')}</div><div class="m">ASR ${t.asr_final_ms}ms | R0 ${t.llm_r0_ttft_ms}ms | Tool ${t.tool_name||'none'}(${t.tool_ms}ms) | 1stPCM ${t.e2e_first_pcm_ms}ms | PCM ${t.audio_duration_ms}ms</div></div>`).join('');
  }
  document.getElementById('logBox').textContent=d.logs||'';
}

async function doAction(a){
  if(a==='restart'&&!confirm('确认重启 AX5 语音服务（约 5 秒恢复）？'))return;
  const r=await api('/api/action',{method:'POST',body:JSON.stringify({action:a})});
  toast(r.message||'已执行');
  if(a==='restart') setTimeout(()=>{if(authed){loadStatus().catch(()=>{});loadCfg().catch(()=>{});}},6500);
}

bootstrap();
</script>
</body>
</html>
)HTML";

}  // namespace xiaoai_plus::cascade
