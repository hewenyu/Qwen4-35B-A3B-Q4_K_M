#pragma once

#include <string_view>

namespace qwen4 {

inline constexpr std::string_view kWebUiHtml = R"QWEN4_UI(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Qwen4-35B-A3B · Basalt-Ada C++20 控制台</title>
<style>
:root{--bg:#0d1117;--card:#161b22;--border:#30363d;--fg:#e6edf3;--muted:#8b949e;--accent:#58a6ff;--ok:#3fb950;--warn:#d29922;--err:#f85149;--btn:#238636;--btn2:#21262d}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.5 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,"PingFang SC","Microsoft YaHei",sans-serif}
.wrap{max-width:1120px;margin:0 auto;padding:20px}
header{display:flex;justify-content:space-between;align-items:center;gap:12px;flex-wrap:wrap;margin-bottom:18px;border-bottom:1px solid var(--border);padding-bottom:14px}
h1{margin:0;font-size:20px;display:flex;align-items:center;gap:10px}
.badge{font-size:12px;padding:3px 9px;border-radius:999px;background:#1f2937;border:1px solid var(--border);color:var(--muted)}
.badge.ok{color:var(--ok);border-color:#238636;background:#0d2818}
.badge.warn{color:var(--warn);border-color:#9e6a03;background:#2a1f08}
.badge.err{color:var(--err);border-color:#da3633;background:#2d0f12}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(340px,1fr));gap:16px}
.card{background:var(--card);border:1px solid var(--border);border-radius:10px;padding:16px}
.card h2{margin:0 0 12px;font-size:15px;color:#fff;display:flex;justify-content:space-between;align-items:center}
.metrics{display:grid;grid-template-columns:repeat(4,1fr);gap:10px;margin-bottom:16px}
.m{background:var(--card);border:1px solid var(--border);border-radius:8px;padding:12px}
.m .k{font-size:12px;color:var(--muted)}
.m .v{font-size:22px;font-weight:700;margin-top:2px;color:#fff}
label{display:block;font-size:12px;color:var(--muted);margin:8px 0 4px}
input,select,textarea{width:100%;padding:8px 10px;border-radius:6px;border:1px solid var(--border);background:#0d1117;color:var(--fg);font:inherit}
.row{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.btns{display:flex;gap:8px;flex-wrap:wrap;margin-top:12px}
button{padding:8px 14px;border-radius:6px;border:1px solid var(--border);background:var(--btn2);color:var(--fg);cursor:pointer;font-weight:600}
button.primary{background:var(--btn);border-color:#2ea043;color:#fff}
button.danger{background:#da3633;border-color:#f85149;color:#fff}
button:disabled{opacity:.5;cursor:not-allowed}
.bar-bg{height:12px;background:#0d1117;border:1px solid var(--border);border-radius:999px;overflow:hidden;margin:10px 0}
.bar-fill{height:100%;width:0;background:linear-gradient(90deg,#238636,#58a6ff);transition:width .3s}
.mono{font-family:ui-monospace,SFMono-Regular,Consolas,monospace;font-size:12px}
.box{background:#0d1117;border:1px solid var(--border);border-radius:6px;padding:10px;white-space:pre-wrap;word-break:break-word;max-height:240px;overflow:auto}
.think{color:#8b949e;border-left:2px solid #30363d;padding-left:8px;margin-bottom:8px}
@media(max-width:720px){.metrics{grid-template-columns:repeat(2,1fr)}.row{grid-template-columns:1fr}}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>Qwen4-35B-A3B · Basalt-Ada <span id="statusBadge" class="badge">检测中...</span></h1>
    <div class="mono" style="color:var(--muted)" id="hwLine">Hardware: probing...</div>
  </header>

  <div class="metrics">
    <div class="m"><div class="k">Decode 吞吐</div><div class="v" id="mDecode">--</div></div>
    <div class="m"><div class="k">Prefill 吞吐</div><div class="v" id="mPrefill">--</div></div>
    <div class="m"><div class="k">总请求 / 并发</div><div class="v" id="mReq">0 / 0</div></div>
    <div class="m"><div class="k">KV 缓存复用</div><div class="v" id="mCache">--</div></div>
  </div>

  <div class="grid">
    <div class="card">
      <h2>1. 魔搭 (ModelScope) / 镜像模型下载 <span id="dlBadge" class="badge">idle</span></h2>
      <div class="row">
        <div>
          <label>下载源 (国内推荐魔搭 / HF-Mirror)</label>
          <select id="dlSource">
            <option value="modelscope">ModelScope 魔搭 (modelscope.cn)</option>
            <option value="hf-mirror">HF-Mirror 国内镜像 (hf-mirror.com)</option>
            <option value="url">自定义直链 URL (HTTPS/HTTP)</option>
            <option value="huggingface">Hugging Face (huggingface.co)</option>
          </select>
        </div>
        <div>
          <label>模型保存路径 (.basalt)</label>
          <input id="dlDest" value="models/Qwen4-35B-A3B-Q4_K_M.basalt">
        </div>
      </div>
      <div class="row" id="dlRepoRow">
        <div>
          <label>仓库 ID (owner/repo)</label>
          <input id="dlRepo" placeholder="例如: user/Qwen4-35B-A3B-Q4_K_M-Basalt">
        </div>
        <div>
          <label>文件名</label>
          <input id="dlFile" value="Qwen4-35B-A3B-Q4_K_M.basalt">
        </div>
      </div>
      <div id="dlUrlRow" style="display:none">
        <label>直链 URL</label>
        <input id="dlUrl" placeholder="https://modelscope.cn/models/.../resolve/master/Qwen4-35B-A3B-Q4_K_M.basalt">
      </div>
      <label>可选 Token (私有魔搭/HF 仓库时填写)</label>
      <input id="dlToken" type="password" placeholder="可选: ModelScope / HF Access Token">
      <div class="bar-bg"><div id="dlBar" class="bar-fill"></div></div>
      <div class="mono" id="dlInfo" style="color:var(--muted)">等待下载任务（支持断点续传与 BASALTMF v2 校验）</div>
      <div class="btns">
        <button class="primary" id="btnDlStart" onclick="startDownload()">开始 / 续传下载</button>
        <button id="btnDlCancel" onclick="cancelDownload()">暂停 / 取消</button>
      </div>
    </div>

    <div class="card">
      <h2>2. 推理引擎控制 (零 Python C++20) <span id="modelFileBadge" class="badge">--</span></h2>
      <label>模型文件路径 (.basalt)</label>
      <input id="engModel" value="models/Qwen4-35B-A3B-Q4_K_M.basalt">
      <div class="row">
        <div>
          <label>显卡预设 (4060 Ti 16GB 自动识别)</label>
          <select id="engPreset">
            <option value="auto">auto (自动检测 GPU)</option>
            <option value="rtx4060ti-16g">rtx4060ti-16g (RTX 4060 Ti 16GB)</option>
            <option value="l4-24g">l4-24g (NVIDIA L4 24GB)</option>
            <option value="rtx4090-24g">rtx4090-24g (RTX 4090 24GB)</option>
            <option value="rtx4080-16g">rtx4080-16g (RTX 4080 16GB)</option>
            <option value="rtx4070-12g">rtx4070-12g (RTX 4070 12GB)</option>
          </select>
        </div>
        <div>
          <label>KV 缓存量化 (q4_0 启用融合高速路径)</label>
          <select id="engKv">
            <option value="q4_0">q4_0 (最快 · 推荐)</option>
            <option value="k8v4">k8v4 (高精度混合)</option>
            <option value="int8">int8 (多并发必需)</option>
          </select>
        </div>
      </div>
      <div class="row">
        <div>
          <label>并发槽位 (--parallel)</label>
          <select id="engParallel">
            <option value="1">1 (单路 DFlash2 极速)</option>
            <option value="2">2 (需 int8 KV)</option>
            <option value="4">4 (需 int8 KV)</option>
          </select>
        </div>
        <div>
          <label>最大上下文 (--max-context)</label>
          <input id="engCtx" type="number" value="262144">
        </div>
      </div>
      <div class="btns">
        <button class="primary" id="btnStart" onclick="startEngine()">启动推理服务</button>
        <button class="danger" id="btnStop" onclick="stopEngine()">停止并释放显存</button>
      </div>
      <label style="margin-top:12px">Anthropic API 接入配置 (Claude Code / 网关上游)</label>
      <div class="box mono" id="cfgBox">加载中...</div>
    </div>
  </div>

  <div class="card" style="margin-top:16px">
    <h2>3. 实时流式测速对话 (POST /v1/messages) <span id="chatSpeed" class="badge">--</span></h2>
    <div class="row">
      <div><input id="chatApiKey" placeholder="API Key (如设置了鉴权)"></div>
      <div style="display:flex;gap:8px">
        <select id="chatThink" style="width:140px"><option value="disabled">关闭思考(最快)</option><option value="enabled">开启思考</option></select>
        <input id="chatMaxTok" type="number" value="256" style="width:110px" title="max_tokens">
      </div>
    </div>
    <textarea id="chatPrompt" rows="2" style="margin-top:8px" placeholder="输入测试提示词，例如：用 C++20 写一个无锁环形队列">用 C++20 写一个高性能无锁 SPSC 环形队列并简述内存序。</textarea>
    <div class="btns"><button class="primary" id="btnChat" onclick="sendChat()">发送测速请求</button></div>
    <div class="box" id="chatOut" style="margin-top:10px;min-height:90px">等待测试...</div>
  </div>
</div>
<script>
const $=id=>document.getElementById(id);
const fmtBytes=b=>{if(!b)return'0 B';const u=['B','KB','MB','GB','TB'];let i=0,v=b;while(v>=1024&&i<u.length-1){v/=1024;i++}return v.toFixed(i>=3?2:1)+' '+u[i]};
const fmtEta=s=>s<0?'--':s<60?Math.round(s)+'s':s<3600?Math.floor(s/60)+'m '+Math.round(s%60)+'s':Math.floor(s/3600)+'h '+Math.floor((s%3600)/60)+'m';
$('dlSource').onchange=()=>{const u=$('dlSource').value==='url';$('dlUrlRow').style.display=u?'block':'none';$('dlRepoRow').style.display=u?'none':'grid'};

let initFilled=false;
async function poll(){
  try{
    const r=await fetch('/api/ui/state');if(!r.ok)return;
    const d=await r.json();
    $('hwLine').textContent=d.hardware?(d.hardware.gpu_name+' · '+d.hardware.vram_mib+' MiB VRAM · '+d.hardware.system_ram_mib+' MiB RAM · preset='+d.preset):('CPU/未检测到 GPU · preset='+d.preset);
    const sb=$('statusBadge');
    if(d.engine_state==='ready'){sb.textContent='运行中 (READY)';sb.className='badge ok'}
    else if(d.engine_state==='starting'){sb.textContent='加载模型中...';sb.className='badge warn'}
    else if(d.engine_state==='error'){sb.textContent='启动失败';sb.className='badge err'}
    else{sb.textContent='未启动';sb.className='badge'}

    $('mDecode').textContent=d.last_decode_tps>0?(d.last_decode_tps.toFixed(1)+' tok/s'):'--';
    $('mPrefill').textContent=d.last_prefill_tps>0?(d.last_prefill_tps.toFixed(0)+' tok/s'):'--';
    $('mReq').textContent=d.total_requests+' / '+d.inflight_requests;
    $('mCache').textContent=d.total_prompt_tokens>0?((100*d.total_reused_tokens/d.total_prompt_tokens).toFixed(1)+'%'):'--';

    const mf=$('modelFileBadge');
    if(d.model_exists){mf.textContent='模型已就绪 ('+fmtBytes(d.model_bytes)+')';mf.className='badge ok'}
    else{mf.textContent='未找到模型文件';mf.className='badge warn'}

    if(!initFilled){
      initFilled=true;
      if(d.model_path){$('engModel').value=d.model_path;$('dlDest').value=d.model_path}
      if(d.preset)$('engPreset').value=d.preset_config||'auto';
      if(d.kv_mode)$('engKv').value=d.kv_mode;
      if(d.parallel_slots)$('engParallel').value=String(d.parallel_slots);
      if(d.max_context)$('engCtx').value=String(d.max_context);
      if(d.api_key_hint)$('chatApiKey').placeholder='已配置密钥 ('+d.api_key_hint+')';
    }
    const base=location.origin;
    $('cfgBox').textContent='ANTHROPIC_BASE_URL='+base+'\nANTHROPIC_MODEL='+d.model_alias+'\nANTHROPIC_API_KEY='+(d.api_key_configured?(d.api_key_hint+' (见启动配置)'):'(未启用鉴权)');

    const dl=d.download||{};
    $('dlBadge').textContent=dl.state||'idle';
    $('dlBadge').className='badge '+(dl.state==='completed'?'ok':dl.state==='error'?'err':dl.state==='downloading'||dl.state==='verifying'?'warn':'');
    $('dlBar').style.width=(dl.percent||0).toFixed(1)+'%';
    if(dl.state==='downloading'){
      $('dlInfo').textContent=(dl.percent||0).toFixed(1)+'% · '+fmtBytes(dl.downloaded_bytes)+' / '+fmtBytes(dl.total_bytes)+' · '+fmtBytes(dl.speed_bps)+'/s · ETA '+fmtEta(dl.eta_seconds);
    }else if(dl.message){
      $('dlInfo').textContent=dl.message;
    }
    $('btnDlStart').disabled=(dl.state==='downloading'||dl.state==='verifying');
    $('btnStart').disabled=(d.engine_state==='starting');
  }catch(e){}
}
async function startDownload(){
  const body={source:$('dlSource').value,repo:$('dlRepo').value.trim(),filename:$('dlFile').value.trim(),direct_url:$('dlUrl').value.trim(),dest_path:$('dlDest').value.trim(),token:$('dlToken').value.trim()};
  const r=await fetch('/api/download/start',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
  const d=await r.json();if(!r.ok)alert(d.error?.message||JSON.stringify(d));
  $('engModel').value=body.dest_path;
  poll();
}
async function cancelDownload(){await fetch('/api/download/cancel',{method:'POST'});poll()}
async function startEngine(){
  const body={model_path:$('engModel').value.trim(),preset:$('engPreset').value,kv_mode:$('engKv').value,parallel_slots:parseInt($('engParallel').value,10),max_context:parseInt($('engCtx').value,10)};
  const r=await fetch('/api/engine/start',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
  const d=await r.json();if(!r.ok)alert(d.error?.message||JSON.stringify(d));
  poll();
}
async function stopEngine(){await fetch('/api/engine/stop',{method:'POST'});poll()}
async function sendChat(){
  $('btnChat').disabled=true;$('chatOut').innerHTML='请求发送中...';$('chatSpeed').textContent='生成中...';
  const hdrs={'Content-Type':'application/json','anthropic-version':'2023-06-01'};
  const k=$('chatApiKey').value.trim();if(k)hdrs['x-api-key']=k;
  const think=$('chatThink').value==='enabled'?{type:'enabled',budget_tokens:1024}:{type:'disabled'};
  const t0=performance.now();let thinkBuf='',textBuf='';
  try{
    const r=await fetch('/v1/messages',{method:'POST',headers:hdrs,body:JSON.stringify({model:'Qwen4-35B-A3B',max_tokens:parseInt($('chatMaxTok').value,10)||256,temperature:0,stream:true,thinking:think,messages:[{role:'user',content:$('chatPrompt').value}]})});
    if(!r.ok){$('chatOut').textContent=await r.text();return}
    const rd=r.body.getReader(),dec=new TextDecoder();let buf='';
    while(true){
      const {value,done}=await rd.read();if(done)break;
      buf+=dec.decode(value,{stream:true});
      let idx;while((idx=buf.indexOf('\n\n'))>=0){
        const blk=buf.slice(0,idx);buf=buf.slice(idx+2);
        const dl=blk.split('\n').find(l=>l.startsWith('data: '));if(!dl)continue;
        const ev=JSON.parse(dl.slice(6));
        if(ev.type==='content_block_delta'){
          if(ev.delta.type==='thinking_delta')thinkBuf+=ev.delta.thinking;
          if(ev.delta.type==='text_delta')textBuf+=ev.delta.text;
          $('chatOut').innerHTML=(thinkBuf?'<div class="think"></div>':'')+'<div></div>';
          if(thinkBuf)$('chatOut').firstChild.textContent=thinkBuf;
          $('chatOut').lastChild.textContent=textBuf;
        }else if(ev.type==='message_delta'&&ev.timings){
          const tps=ev.timings.predicted_per_second||0;
          $('chatSpeed').textContent=tps.toFixed(1)+' tok/s ('+((performance.now()-t0)/1000).toFixed(2)+'s)';
        }
      }
    }
  }catch(e){$('chatOut').textContent='Error: '+e}
  finally{$('btnChat').disabled=false;poll()}
}
poll();setInterval(poll,1000);
</script>
</body>
</html>
)QWEN4_UI";

}  // namespace qwen4
