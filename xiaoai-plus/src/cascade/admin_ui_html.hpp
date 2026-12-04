#pragma once

namespace xiaoai_plus::cascade {

inline constexpr const char* kAdminUiHtml = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>小爱豆包控制台 · AX5</title>
<style>
:root{--bg:#f4f6f9;--card:#fff;--fg:#1a1d24;--muted:#6b7280;--bd:#e5e7eb;--pri:#2563eb;--ok:#16a34a;--warn:#d97706;--err:#dc2626;--chip:#eef2ff}
@media(prefers-color-scheme:dark){:root{--bg:#0f1117;--card:#181c24;--fg:#f3f4f6;--muted:#9ca3af;--bd:#2a303c;--pri:#3b82f6;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444;--chip:#1e293b}}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--fg);padding:12px;max-width:760px;margin:0 auto;line-height:1.45}
header{display:flex;justify-content:space-between;align-items:center;margin-bottom:12px}
h1{font-size:18px;font-weight:700}
.badge{display:inline-flex;align-items:center;gap:5px;padding:3px 9px;border-radius:999px;font-size:12px;font-weight:600;background:var(--chip)}
.dot{width:8px;height:8px;border-radius:50%;background:var(--muted)}
.dot.ok{background:var(--ok)}.dot.err{background:var(--err)}
.card{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:14px;margin-bottom:12px}
.card h2{font-size:14px;font-weight:700;margin-bottom:10px;display:flex;justify-content:space-between;align-items:center}
.grid{display:grid;grid-template-columns:repeat(2,1fr);gap:8px}
@media(min-width:560px){.grid.g4{grid-template-columns:repeat(4,1fr)}}
.stat{background:var(--bg);border-radius:8px;padding:8px 10px}
.stat .k{font-size:11px;color:var(--muted)}.stat .v{font-size:16px;font-weight:700;margin-top:2px}
.row{display:flex;gap:8px;flex-wrap:wrap;margin-top:10px}
button{border:1px solid var(--bd);background:var(--card);color:var(--fg);padding:7px 12px;border-radius:8px;font-size:13px;font-weight:600;cursor:pointer}
button.pri{background:var(--pri);border-color:var(--pri);color:#fff}
button.warn{background:var(--warn);border-color:var(--warn);color:#fff}
button.sm{padding:4px 9px;font-size:12px}
button.active{background:var(--pri);border-color:var(--pri);color:#fff}
label{display:block;font-size:12px;color:var(--muted);margin:8px 0 4px}
input,select,textarea{width:100%;padding:8px 10px;border:1px solid var(--bd);border-radius:8px;background:var(--bg);color:var(--fg);font-size:13px}
textarea{min-height:68px;resize:vertical}
.split{display:grid;grid-template-columns:1fr 1fr;gap:8px}
.turn{border-top:1px solid var(--bd);padding:8px 0;font-size:12px}
.turn:first-child{border-top:none;padding-top:0}
.turn .q{font-weight:600}.turn .a{color:var(--muted);margin-top:2px}
.turn .m{font-size:11px;color:var(--muted);margin-top:3px;font-family:monospace}
pre{background:var(--bg);border:1px solid var(--bd);border-radius:8px;padding:8px;font-size:11px;max-height:220px;overflow:auto;white-space:pre-wrap;word-break:break-all}
.toast{position:fixed;bottom:16px;left:50%;transform:translateX(-50%);background:#111827;color:#fff;padding:8px 14px;border-radius:8px;font-size:13px;display:none;z-index:99}
.modal{position:fixed;inset:0;background:rgba(0,0,0,.55);display:none;align-items:center;justify-content:center;padding:16px;z-index:100}
.modal .box{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:18px;width:100%;max-width:340px}
details summary{cursor:pointer;font-size:13px;font-weight:600;color:var(--pri);margin-top:6px}
</style>
</head>
<body>
<header>
  <h1>小爱豆包 · AX5 控制台</h1>
  <span class="badge"><span id="lxDot" class="dot"></span><span id="lxTxt">连接中</span></span>
</header>

<div class="card">
  <h2><span>运行状态与今日用量</span><span id="fsmBadge" class="badge">IDLE</span></h2>
  <div class="grid g4">
    <div class="stat"><div class="k">AX5 净可用内存</div><div class="v" id="sMem">-</div></div>
    <div class="stat"><div class="k">今日对话 / ASR</div><div class="v" id="sTurns">-</div></div>
    <div class="stat"><div class="k">今日 LLM Token</div><div class="v" id="sTok">-</div></div>
    <div class="stat"><div class="k">今日 TTS 字数</div><div class="v" id="sTts">-</div></div>
  </div>
  <div class="row">
    <button onclick="doAction('clear_history')">清空对话记忆</button>
    <button class="warn" onclick="doAction('restart')">重启服务</button>
    <button onclick="refreshAll()">手动刷新</button>
  </div>
</div>

<div class="card">
  <h2><span>快捷人设与灵敏度</span><span style="font-size:11px;color:var(--muted)">人设/音量 0 秒热生效</span></h2>
  <div class="row" style="margin-top:0">
    <button class="sm" onclick="setPreset('daily')">日常助手</button>
    <button class="sm" onclick="setPreset('english')">儿童英语陪练</button>
    <button class="sm" onclick="setPreset('story')">睡前故事大王</button>
  </div>
  <label>系统人设 (system_prompt)</label>
  <textarea id="c_prompt"></textarea>
  <div class="split">
    <div>
      <label>远场拾音增益 s32_shift (越小越灵敏)</label>
      <select id="c_shift"><option value="12">12 (极高灵敏度)</option><option value="13">13 (推荐灵敏度)</option><option value="14">14 (小米原厂)</option></select>
    </div>
    <div>
      <label>唤醒阈值 kws_threshold</label>
      <input id="c_kws" type="number" step="0.01" min="0.05" max="0.9">
    </div>
    <div>
      <label>播报音量增益 playback_gain</label>
      <input id="c_gain" type="number" step="0.1" min="0.5" max="4.0">
    </div>
    <div>
      <label>静默退出 idle_seconds (秒)</label>
      <input id="c_idle" type="number" min="3" max="300">
    </div>
  </div>
  <div class="row">
    <button class="pri" onclick="saveCfg(false)">保存生效</button>
    <button onclick="saveCfg(true)">保存并重启</button>
  </div>
</div>

<div class="card">
  <h2><span>模型、工具与过渡语</span><span style="font-size:11px;color:var(--muted)">修改后需重启生效</span></h2>
  <div class="split">
    <div><label>LLM 模型</label><input id="c_llm_model"></div>
    <div><label>TTS 音色</label><input id="c_tts_voice"></div>
    <div><label>唤醒回复语</label><input id="c_wake_txt"></div>
    <div><label>工具等待语</label><input id="c_tool_txt"></div>
  </div>
  <div class="row">
    <label style="display:inline-flex;align-items:center;gap:6px;margin:4px 12px 0 0"><input id="c_weather_on" type="checkbox" style="width:auto">启用和风天气</label>
    <label style="display:inline-flex;align-items:center;gap:6px;margin:4px 0 0"><input id="c_search_on" type="checkbox" style="width:auto">启用联网搜索</label>
  </div>
  <details>
    <summary>高级：接口地址与密钥（留空或 **** 保持不变）</summary>
    <div class="split">
      <div><label>LLM Base URL</label><input id="c_llm_url"></div>
      <div><label>LLM API Key</label><input id="c_llm_key" placeholder="留空不修改"></div>
      <div><label>ASR/TTS API Key</label><input id="c_volc_key" placeholder="留空不修改"></div>
      <div><label>联网搜索 API Key</label><input id="c_search_key" placeholder="留空不修改"></div>
    </div>
  </details>
  <div class="row">
    <button class="pri" onclick="saveCfg(true)">保存并重启生效</button>
  </div>
</div>

<div class="card">
  <h2><span>最近对话与分段耗时</span><button class="sm" onclick="loadTurns()">刷新</button></h2>
  <div id="turnsBox" style="color:var(--muted);font-size:12px">暂无记录</div>
  <details style="margin-top:8px">
    <summary>查看 AX5 实时日志（最近 80 行）</summary>
    <pre id="logBox" style="margin-top:6px"></pre>
  </details>
</div>

<div id="toast" class="toast"></div>
<div id="authModal" class="modal">
  <div class="box">
    <h2 style="margin-bottom:10px">输入控制台口令</h2>
    <input id="authPwd" type="password" placeholder="admin password" onkeydown="if(event.key==='Enter')submitAuth()">
    <div class="row"><button class="pri" style="width:100%" onclick="submitAuth()">登录</button></div>
  </div>
</div>

<script>
const PRESETS={
  daily:'你是小爱音箱上的语音助手，请用自然、简洁、口语化的中文回答，通常1到3句话，不要使用Markdown或列表。',
  english:'你是孩子的英语口语陪练老师。先用简单地道的英文回应，再用简短中文解释或鼓励，每次1到3句话，口语化，不要使用Markdown。',
  story:'你是温柔幽默的睡前故事大王，用生动口语化的中文给小朋友讲简短有趣的故事，节奏舒缓，不要使用Markdown或列表。'
};
let tok=localStorage.getItem('ax5_admin_tok')||'';
function toast(m){const t=document.getElementById('toast');t.textContent=m;t.style.display='block';clearTimeout(t._tm);t._tm=setTimeout(()=>t.style.display='none',2400);}
async function api(p,opt={}){
  opt.headers=Object.assign({'Content-Type':'application/json','X-Admin-Token':tok},opt.headers||{});
  const r=await fetch(p,opt);
  if(r.status===401){document.getElementById('authModal').style.display='flex';throw new Error('unauthorized');}
  return r.json();
}
function submitAuth(){
  tok=document.getElementById('authPwd').value.trim();
  localStorage.setItem('ax5_admin_tok',tok);
  document.getElementById('authModal').style.display='none';
  refreshAll();
}
function setPreset(k){document.getElementById('c_prompt').value=PRESETS[k];toast('已填入预设，点击保存生效');}
async function loadStatus(){
  const d=await api('/api/status');
  document.getElementById('lxDot').className='dot '+(d.client_connected?'ok':'err');
  document.getElementById('lxTxt').textContent=d.client_connected?('LX06 在线 · shift='+d.s32_shift):'LX06 未连接';
  document.getElementById('fsmBadge').textContent=d.state;
  document.getElementById('sMem').textContent=d.mem_avail_mb+' MB (RSS '+d.vm_rss_mb+'M)';
  document.getElementById('sTurns').textContent=d.usage.turns+' 轮 / '+Math.round(d.usage.asr_audio_ms/1000)+'s';
  document.getElementById('sTok').textContent=(d.usage.llm_prompt_tokens+d.usage.llm_completion_tokens);
  document.getElementById('sTts').textContent=d.usage.tts_chars+' 字';
}
async function loadCfg(){
  const c=await api('/api/config');
  document.getElementById('c_prompt').value=c.llm.system_prompt||'';
  document.getElementById('c_shift').value=String(c.wakeup.s32_shift||12);
  document.getElementById('c_kws').value=c.wakeup.kws_threshold;
  document.getElementById('c_gain').value=c.tts.playback_gain;
  document.getElementById('c_idle').value=c.conversation.idle_seconds;
  document.getElementById('c_llm_model').value=c.llm.model||'';
  document.getElementById('c_tts_voice').value=c.tts.voice||'';
  document.getElementById('c_wake_txt').value=c.conversation.wake_reply_text||'';
  document.getElementById('c_tool_txt').value=c.conversation.tool_wait_text||'';
  document.getElementById('c_weather_on').checked=!!c.weather.enabled;
  document.getElementById('c_search_on').checked=!!c.web_search.enabled;
  document.getElementById('c_llm_url').value=c.llm.base_url||'';
  document.getElementById('c_llm_key').value=c.llm.api_key_masked||'';
  document.getElementById('c_volc_key').value=c.tts.api_key_masked||'';
  document.getElementById('c_search_key').value=c.web_search.api_key_masked||'';
}
async function saveCfg(andRestart){
  const body={
    wakeup:{s32_shift:+document.getElementById('c_shift').value,kws_threshold:+document.getElementById('c_kws').value},
    conversation:{idle_seconds:+document.getElementById('c_idle').value,wake_reply_text:document.getElementById('c_wake_txt').value,tool_wait_text:document.getElementById('c_tool_txt').value},
    llm:{system_prompt:document.getElementById('c_prompt').value,model:document.getElementById('c_llm_model').value,base_url:document.getElementById('c_llm_url').value,api_key:document.getElementById('c_llm_key').value},
    tts:{voice:document.getElementById('c_tts_voice').value,playback_gain:+document.getElementById('c_gain').value,api_key:document.getElementById('c_volc_key').value},
    asr:{api_key:document.getElementById('c_volc_key').value},
    weather:{enabled:document.getElementById('c_weather_on').checked},
    web_search:{enabled:document.getElementById('c_search_on').checked,api_key:document.getElementById('c_search_key').value}
  };
  const r=await api('/api/config',{method:'POST',body:JSON.stringify(body)});
  if(!r.ok){toast('保存失败: '+(r.error||''));return;}
  if(andRestart){toast('已保存，正在重启服务...');await doAction('restart');return;}
  toast(r.restart_required?'已保存（部分项需重启生效）':'已保存并热生效！');
  loadStatus();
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
function esc(s){return String(s).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));}
async function doAction(a){
  if(a==='restart'&&!confirm('确认重启 AX5 语音服务（约 5 秒恢复）？'))return;
  const r=await api('/api/action',{method:'POST',body:JSON.stringify({action:a})});
  toast(r.message||'已执行');
  if(a==='restart')setTimeout(refreshAll,6000);
}
async function refreshAll(){try{await Promise.all([loadStatus(),loadCfg(),loadTurns()]);}catch(e){}}
refreshAll();
setInterval(()=>{loadStatus().catch(()=>{});},3500);
</script>
</body>
</html>
)HTML";

}  // namespace xiaoai_plus::cascade
