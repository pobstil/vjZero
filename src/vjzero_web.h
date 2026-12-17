#pragma once
// Small nonblocking HTTP control endpoint. No threads, no external dependencies.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <poll.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <functional>
#include <algorithm>

class VjWeb {
    int listener_ = -1;
    std::string token_;
    static void reply(int fd, int code, const std::string& type, const std::string& body) {
        const char* msg = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : "Bad Request";
        std::string h = "HTTP/1.1 " + std::to_string(code) + " " + msg + "\r\nContent-Type: " + type +
            "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nContent-Security-Policy: default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        std::string out = h + body;
        // Socket has a 100ms send timeout, so no client can block the render loop indefinitely.
        size_t pos = 0;
        while (pos < out.size()) {
            ssize_t n = send(fd, out.data() + pos, out.size() - pos, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n <= 0) break;
            pos += (size_t)n;
        }
    }
    static const char* page() { return R"VJHTML(<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>vjZero | mixer</title>
<style>:root{color-scheme:dark}*{box-sizing:border-box}body{background:#070b09;color:#c4e7cb;font:14px ui-monospace,monospace;margin:0;padding:12px}header{display:flex;justify-content:space-between;align-items:center;border-bottom:2px solid #bd7e28;gap:10px;flex-wrap:wrap}h1{color:#ffc16d;font-size:23px;letter-spacing:3px}h2{font-size:15px;color:#ffc16d;letter-spacing:2px;margin:5px 0 12px}main{display:grid;grid-template-columns:minmax(230px,1fr) minmax(300px,1.4fr) minmax(240px,1fr);grid-template-areas:"mixer scenes clips" "mixer monitor clips" "transport transport clips";gap:12px;margin-top:14px;align-items:start}@media(max-width:900px){main{grid-template-columns:1fr 1fr;grid-template-areas:"scenes scenes" "mixer clips" "monitor transport"}}@media(max-width:600px){main{grid-template-columns:1fr;grid-template-areas:"scenes" "mixer" "clips" "monitor" "transport"}}section{min-width:0;border:1px solid #34543b;background:#101a14;padding:12px;min-width:0}button{font:inherit;background:#172a1d;color:#bdf3c5;border:1px solid #437a50;border-radius:2px;padding:9px;margin:3px;cursor:pointer}button.active{background:#694617;border-color:#ffc16d;color:#fff1d5}button:focus-visible,input:focus-visible{outline:2px solid #ffc16d}button:disabled{opacity:.5}label{display:block;margin:7px 0}input{accent-color:#ffc16d}input[type=range]{width:100%}input[type=password]{padding:8px;background:#071008;color:#fff;border:1px solid #437a50}#status{color:#8eeda0}#message{color:#ffc16d;min-height:18px}.grid{display:grid;grid-template-columns:repeat(5,minmax(0,1fr));gap:4px}.grid button{margin:0;min-width:0;padding:9px 2px}.strip{border:1px solid #33583b;padding:9px;margin:7px 0}.strip.selected{border-color:#ffc16d}.row{display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap}.thumb{width:100%;max-width:320px;image-rendering:pixelated;border:1px solid #437a50;background:#000;aspect-ratio:320/170;object-fit:contain}.clip{display:flex;align-items:center;text-align:left;gap:5px;width:100%;overflow:hidden}.clip img{width:58px;height:32px;image-rendering:pixelated;background:#050905}.clip span{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.muted{color:#789783;font-size:12px}.fxgrid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr))}.fxgrid button{padding:8px 1px;font-size:12px}#cliplist{max-height:510px;overflow:auto}main>section:nth-child(1){grid-area:monitor}main>section:nth-child(2){grid-area:scenes}main>section:nth-child(3){grid-area:mixer}main>section:nth-child(4){grid-area:clips}main>section:nth-child(5){grid-area:transport}header{position:sticky;top:0;background:#070b09;z-index:3;padding:4px 0}button:hover{border-color:#ffc16d;background:#25462e}#scenegrid button.active{box-shadow:inset 0 0 0 1px #ffc16d}.strip{background:#0b160e}#scenegrid{grid-template-columns:repeat(10,minmax(0,1fr))}#scenegrid button{font-size:12px}footer{color:#668d70;margin:20px 0}</style>
<header><h1>vjZero<span class="muted"> / WEB MIXER v2</span></h1><span id="status" aria-live="polite">CONNECTING</span></header>
<div class="row"><label id="auth">TOKEN <input id="token" type="password" autocomplete="off"><button id="connect" type="button">CONNECT</button></label><span id="message" aria-live="polite"></span></div>
<main><section><h2>MONITOR / LIVE + CUE</h2><div class="row"><button id="monitorToggle" type="button">PREVIEW: OFF</button><span class="muted">OPTIONAL 1 FPS</span></div><img id="monitor" class="thumb" alt="Current LCD monitor frame"><div class="row"><span id="cueinfo">NO CUE</span><button data-act="cue_live">COPY LIVE TO CUE</button></div><div class="row"><button data-act="commit">TAKE ON BAR</button><button data-act="commit_now">TAKE NOW</button><button data-act="clear_staged">CLEAR CUE</button></div><p class="muted">Monitor preview is experimental. Use the Cardputer LCD for reliable monitoring.</p></section>
<section><h2>SCENES / 01-20</h2><div id="scenegrid" class="grid"></div><div class="row"><button data-act="scene_save" id="save">SAVE SELECTED CUE TO SCENE</button><span class="muted">Select a scene first</span></div></section>
<section><h2>4-CHANNEL MIXER</h2><div id="channels"></div><h2>RANDOM / GENERATE</h2><div class="row"><button data-act="random_layer">RANDOM CLIP + FX</button><button data-act="random_fx">RANDOM FX ONLY</button><button data-act="random_all">RANDOM ALL LAYERS</button></div><h2>FX / SELECTED LAYER</h2><div id="fx" class="fxgrid"></div><div class="row"><button data-act="feedback">FEEDBACK</button><button data-act="scan">SCANLINES</button></div></section>
<section><h2>CLIP LIBRARY</h2><div class="row"><span id="setinfo">SET: DEFAULT</span><span id="bankinfo">BANK 1</span></div><div class="row"><button data-act="bank_prev" type="button">◀ BANK</button><button data-act="bank_next" type="button">BANK ▶</button></div><div id="cliplist"></div><p class="muted">Click a still to assign its loop to the selected layer (or staged cue).</p></section>
<section><h2>TEMPO / MIX TRANSPORT</h2><p class="muted">Manual: step scenes yourself. Assisted: Next/Prev steps when requested. Auto: advance by hold bars. Mode selected at launch.</p><div class="row"><button data-act="tap">TAP</button><button data-act="bpm" data-n="-1">BPM -</button><button data-act="bpm" data-n="1">BPM +</button><button data-act="mix_toggle">PLAY / PAUSE</button><button data-act="mix_prev">PREV</button><button data-act="mix_next">NEXT</button><button data-act="blackout">BLACKOUT</button></div></section></main><section><h2>KEYBOARD / BROWSER</h2><p class="muted">1–0 scenes 1–10 · Shift+1–0 scenes 11–20 · Q–P clips 1–10 · Shift+Q–P clips 11–20 · ←/→ layers · Enter take on bar · Shift+Enter take now · Space tap · Esc clear cue · Z-M effects · Shift+Z-M second effects bank · Random controls above</p><p class="muted">Keyboard shortcuts work when this page is focused, except while typing in a field. No shortcuts override Ctrl, Alt, or Meta browser commands.</p></section><footer>RETRO VJ / 4 LAYERS / NETWORK CONTROL</footer>
<script>const $=x=>document.getElementById(x);let token='',local=false,state=null,selectedScene=0,serial=0,busy=false,clipSignature='',monitorAt=0,monitorEnabled=false;function btn(text,action,n=0){let b=document.createElement('button');b.type='button';b.textContent=text;b.onclick=()=>send(action,n);return b}async function send(action,n=0){if(!local&&!token){$('message').textContent='ENTER TOKEN';return}try{const r=await fetch('/api/action?name='+encodeURIComponent(action)+'&n='+n,{method:'POST',headers:token?{'X-VJ-Token':token}:{}});$('message').textContent=r.ok?action.toUpperCase()+' -> OK':'ERROR '+r.status;await update()}catch(e){$('message').textContent='NETWORK ERROR'}}function render(s){$('status').textContent=`${s.bpm} BPM | L${s.layer} | ${(s.mix_mode||'auto').toUpperCase()} ${s.mix?'RUN':'STOP'} | MIX ${s.mix_index}/${s.mix_total} | ${s.mix_bars_left} BARS`;$('setinfo').textContent='SET: '+(s.set||'default').toUpperCase();$('bankinfo').textContent='BANK '+s.clip_bank+'/'+s.clip_banks; $('cueinfo').textContent=`LIVE ${s.live||'-'} / CUE ${s.cue||'-'}`;const grid=$('scenegrid');grid.replaceChildren();for(let i=1;i<=20;i++){let b=btn(String(i).padStart(2,'0'),'scene',i);if(i===s.cue||i===s.live)b.className='active';b.addEventListener('click',()=>selectedScene=i);grid.append(b)}const channels=$('channels');channels.replaceChildren();s.layers.forEach((l,i)=>{let row=document.createElement('div');row.className='strip'+(s.layer===i+1?' selected':'');let top=document.createElement('div');top.className='row';top.append(btn('L'+(i+1)+' '+l.name,'layer',i+1),btn(l.muted?'UNMUTE':'MUTE','mute_at',i+1));row.append(top);let label=document.createElement('label');label.textContent='OPACITY '+Math.round(l.opacity*100)+'%';let range=document.createElement('input');range.type='range';range.min=0;range.max=100;range.step=5;range.value=Math.round(l.opacity*100);range.setAttribute('aria-label','Layer '+(i+1)+' opacity');range.addEventListener('change',()=>send('opacity_set',i*101+Number(range.value)));label.append(range);row.append(label);channels.append(row)});const fx=$('fx');fx.replaceChildren();['DITHER','PIXEL','CHROMA','CYCLE','TINT','KALEIDO','GLITCH','KEY OUT','INVERT','POSTERIZE','STROBE'].forEach((name,i)=>{let b=btn(name+' '+s.effects[i],'fx',i);if(s.effects[i])b.className='active';fx.append(b)});fx.append(btn('RESET FX','fx_reset',0));const clips=$('cliplist');const sig=JSON.stringify(s.clips);if(sig!==clipSignature){clipSignature=sig;clips.replaceChildren();s.clips.forEach((name,i)=>{let b=document.createElement('button');b.className='clip';let img=document.createElement('img');img.alt='';img.loading='lazy';img.src='/api/thumb?n='+i;b.append(img);let text=document.createElement('span');text.textContent=String(i+1).padStart(2,'0')+' '+name;b.append(text);b.onclick=()=>send('clip_index',i);clips.append(b)})}}async function update(){if(busy)return;busy=true;try{let r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)throw Error('status '+r.status);let s=await r.json();local=!!s.local;state=s;$('auth').hidden=local;render(s);if(monitorEnabled&&Date.now()-monitorAt>=1000){monitorAt=Date.now();$('monitor').src='/api/monitor?t='+monitorAt}}catch(e){$('status').textContent='OFFLINE';$('message').textContent='STATUS RETRYING'}finally{busy=false}}$('monitor').hidden=true;$('monitorToggle').onclick=()=>{monitorEnabled=!monitorEnabled;$('monitor').hidden=!monitorEnabled;$('monitorToggle').textContent=monitorEnabled?'PREVIEW: ON':'PREVIEW: OFF';monitorAt=0;if(monitorEnabled)update()};$('connect').onclick=()=>{token=$('token').value.trim();$('token').value='';update()};$('save').onclick=()=>{if(!selectedScene){$('message').textContent='SELECT SCENE FIRST';return}send('scene_save',selectedScene)};document.querySelectorAll('[data-act]').forEach(b=>b.onclick=()=>send(b.dataset.act,Number(b.dataset.n||0)));const clipKeys='qwertyuiop';const fxKeys='zxcvbnm';
window.addEventListener('keydown',e=>{
 if(e.repeat||e.ctrlKey||e.altKey||e.metaKey||e.isComposing)return;
 const tag=(e.target&&e.target.tagName||'').toLowerCase();
 if(['input','textarea','select'].includes(tag)||e.target?.isContentEditable)return;
 const key=e.key.toLowerCase();let action='',n=0;
 if(/^[0-9]$/.test(key)){action='scene';n=(key==='0'?10:Number(key))+(e.shiftKey?10:0)}
 else if(clipKeys.includes(key)&&key.length===1){action='clip_slot';n=clipKeys.indexOf(key)+1+(e.shiftKey?10:0)}
 else if(fxKeys.includes(key)&&key.length===1){const i=fxKeys.indexOf(key);if(e.shiftKey){if(i<4){action='fx';n=7+i}else{action=['feedback','scan','fx_reset'][i-4]}}else{action='fx';n=i}}
 else if(key==='arrowleft'){action='layer';n=Math.max(1,(state?.layer||1)-1)}
 else if(key==='arrowright'){action='layer';n=Math.min(4,(state?.layer||1)+1)}
 else if(key==='enter'){action=e.shiftKey?'commit_now':'commit'}
 else if(e.code==='Space'){action='tap'}
 else if(key==='escape'){action='clear_staged'}
 if(action){e.preventDefault();send(action,n)}
});
setInterval(update,2000);update();</script></html>)VJHTML"; }

public:
    ~VjWeb() { if (listener_ >= 0) close(listener_); }
    bool start(int port, bool lan, const std::string& token) {
        if (port < 1024 || port > 65535 || (lan && token.size() < 12)) return false;
        token_ = token;
        listener_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (listener_ < 0) return false;
        int yes = 1; setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
        a.sin_addr.s_addr = htonl(lan ? INADDR_ANY : INADDR_LOOPBACK);
        if (bind(listener_, (sockaddr*)&a, sizeof a) != 0 || listen(listener_, 4) != 0) {
            close(listener_); listener_ = -1; return false;
        }
        return true;
    }
    bool active() const { return listener_ >= 0; }
    void poll(const std::function<std::string()>& status,
              const std::function<bool(const std::string&, int)>& action,
              const std::function<std::string(int)>& image) {
        if (listener_ < 0) return;
        // Bounded per-frame work. Slow/partial clients are closed, never held across frames.
        for (int k = 0; k < 2; ++k) {
            int fd = accept4(listener_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) break;
            // accept4 is nonblocking: HTTP bytes may arrive a moment after accept.
            // Give the socket a small bounded wait instead of dropping valid requests.
            pollfd ready{fd, POLLIN, 0};
            if (::poll(&ready, 1, 8) <= 0 || !(ready.revents & POLLIN)) { close(fd); continue; }
            char buf[4096]; ssize_t n = recv(fd, buf, sizeof(buf)-1, MSG_DONTWAIT);
            if (n <= 0) { close(fd); continue; }
            buf[n] = 0; std::string req(buf, (size_t)n);
            size_t e = req.find("\r\n");
            if (e == std::string::npos || req.size() > 4000) { reply(fd,400,"text/plain","Invalid request"); close(fd); continue; }
            std::string line = req.substr(0,e);
            bool get = line.rfind("GET ",0)==0, post=line.rfind("POST ",0)==0;
            size_t start = get ? 4 : post ? 5 : 0, stop = line.find(' ',start);
            std::string path = start && stop!=std::string::npos ? line.substr(start,stop-start) : "";
            if (get && path == "/") reply(fd,200,"text/html; charset=utf-8",page());
            else if (get && path == "/api/status") reply(fd,200,"application/json",status());
            else if (get && path.rfind("/api/thumb?n=",0)==0) {
                std::string arg=path.substr(strlen("/api/thumb?n="));
                if(arg.empty()||arg.size()>4||!std::all_of(arg.begin(),arg.end(),[](char c){return c>='0'&&c<='9';})) reply(fd,400,"text/plain","Bad index");
                else reply(fd,200,"image/bmp",image(atoi(arg.c_str())));
            }
            else if (get && path.rfind("/api/monitor",0)==0) reply(fd,200,"image/bmp",image(-1));
            else if (post && path.rfind("/api/action?name=",0)==0) {
                bool authorized = token_.empty();
                if (!authorized) {
                    // HTTP field names are case-insensitive; browser fetch commonly sends lowercase.
                    std::string lower=req;
                    std::transform(lower.begin(),lower.end(),lower.begin(),[](unsigned char c){return (char)std::tolower(c);});
                    std::string expected="\r\nx-vj-token: "+token_+"\r\n";
                    std::transform(expected.begin(),expected.end(),expected.begin(),[](unsigned char c){return (char)std::tolower(c);});
                    authorized=lower.find(expected)!=std::string::npos;
                }
                if (!authorized) reply(fd,403,"text/plain","Forbidden");
                else {
                    std::string params=path.substr(strlen("/api/action?name="));
                    size_t amp=params.find("&n=");
                    std::string name=params.substr(0,amp);
                    std::string num=amp==std::string::npos?"0":params.substr(amp+3);
                    bool valid=!num.empty() && num.size()<5 && std::all_of(num.begin(),num.end(),[](char c){return (c>='0'&&c<='9')||c=='-';});
                    int value=valid?atoi(num.c_str()):0;
                    bool ok=valid && action(name,value);
                    reply(fd,ok?200:400,"text/plain",ok?"OK":"Invalid action");
                }
            } else reply(fd,404,"text/plain","Not found");
            close(fd);
        }
    }
};
