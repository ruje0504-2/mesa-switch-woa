'use strict';
const {ipcRenderer:ipc,contextBridge}=require('electron');
const fixture=location.protocol==='file:' && location.pathname.endsWith('/web-test.html');
const allowed=location.protocol==='https:' && /(^|\.)(youtube\.com|bilibili\.com)$/.test(location.hostname);
// The main world transports only bytes being appended by this page to its
// own clear AVC MSE buffers. No network observer, cookies, keys or login data.
function installMse(preferAVC) {
  const mse=globalThis.MediaSource;
  if(!mse)return;
  const add=mse.prototype.addSourceBuffer, append=SourceBuffer.prototype.appendBuffer;
  const create=URL.createObjectURL,urls=new WeakMap(),buffers=new WeakMap();
  // Request an AVC rendition without setting a width, a height or a
  // quality ID. This preference can be disabled for non-AVC-only sites.
  if(preferAVC) {
    const other=type=>/^\s*video\//i.test(type) && /\b(vp0?9|av01|hev1|hvc1|vp0?8)\b/i.test(type);
    const supported=mse.isTypeSupported, canPlay=HTMLMediaElement.prototype.canPlayType;
    mse.isTypeSupported=function(type){return !other(type) && supported.call(this,type);};
    HTMLMediaElement.prototype.canPlayType=function(type){return other(type)?'':canPlay.call(this,type);};
  }
  URL.createObjectURL=function(obj) {
    const url=create.call(this,obj);
    if(obj instanceof mse)urls.set(obj,url);
    return url;
  };
  function setup(sb,ms,type) {
    if(/^\s*video\/mp4/i.test(type) && /\bavc[13]\b/i.test(type) && !/mp4a|opus/i.test(type))
      buffers.set(sb,ms);
    else buffers.delete(sb);
  }
  mse.prototype.addSourceBuffer=function(type){
    const sb=add.call(this,type);setup(sb,this,type);return sb;
  };
  const change=SourceBuffer.prototype.changeType;
  if(change)SourceBuffer.prototype.changeType=function(type){
    const ms=buffers.get(this);const out=change.call(this,type);
    if(ms)setup(this,ms,type);
    return out;
  };
  SourceBuffer.prototype.appendBuffer=function(input) {
    const result=append.call(this,input);
    try {
      const ms=buffers.get(this),url=ms && urls.get(ms);
      if(url && input.byteLength>0 && input.byteLength<=16*1024*1024) {
        const b=ArrayBuffer.isView(input)?new Uint8Array(input.buffer,input.byteOffset,input.byteLength):new Uint8Array(input);
        const data=b.slice().buffer;
        window.postMessage({type:'sw-avc-append',url,data,offset:this.timestampOffset},'*',[data]);
      }
    } catch {}
    return result;
  };
}
function join(...parts) {
  const out=new Uint8Array(parts.reduce((n,p)=>n+p.length,0));
  let i=0;for(const p of parts){out.set(p,i);i+=p.length;}
  return out;
}
const tag=(data,i)=>String.fromCharCode(data[i],data[i+1],data[i+2],data[i+3]);
function find(data,key) {
  for(let i=4;i+4<=data.length;i++)if(data[i]===key.charCodeAt(0)&&tag(data,i)===key)return i;
  return -1;
}
class Segments {
  constructor(){this.rest=new Uint8Array();this.init=null;this.video=null;this.file=null;}
  push(chunk,offset,emit) {
    const buf=this.rest.length?join(this.rest,chunk):chunk;
    if(buf.length>20*1024*1024)throw Error('分段超过上限');
    const u=new DataView(buf.buffer,buf.byteOffset,buf.length);
    let p=0;
    while(p+8<=buf.length){
      const len=u.getUint32(p),name=tag(buf,p+4);
      if(len<8 || len>16*1024*1024)throw Error('不支持的 MP4 结构');
      if(p+len>buf.length)break;
      const box=buf.slice(p,p+len);p+=len;
      if(name==='ftyp'){this.file=box;this.init=null;this.video=null;}
      if(name==='pssh')throw Error('受保护的视频');
      if(name==='moov') {
        if(!this.file || this.file.length>4096 || len>1048576)throw Error('初始化数据不完整');
        if(['pssh','sinf','encv','enca','tenc'].some(x=>find(box,x)>=0))throw Error('受保护的视频');
        const avc=Math.max(find(box,'avc1'),find(box,'avc3'));
        if(avc<0 || avc+32>box.length || find(box,'avcC')<0 || find(box,'soun')>=0)throw Error('需要独立 AVC 轨');
        const d=new DataView(box.buffer),w=d.getUint16(avc+28),h=d.getUint16(avc+30);
        if(!w || !h)throw Error('视频尺寸无效');
        this.init=join(this.file,box);
      }
      if(name==='moof') {
        if(!this.init || len>1048576 || ['senc','saiz','saio'].some(x=>find(box,x)>=0))throw Error('不支持的分段');
        this.video=box;this.offset=offset;
      }
      if(name==='mdat' && this.video) {
        if(this.init.length+this.video.length+len>16777216)throw Error('分段过大');
        emit({op:'fragment',input:join(this.init,this.video,box).buffer,offset:this.offset});this.video=null;
      }
    }
    this.rest=buf.slice(p);
  }
}
if((allowed || fixture) && process.isMainFrame) {
  const diag={packets:0,segments:0,opened:0,decoded:0,drawn:0,late:0,versions:[],fixture};
  const send=data=>ipc.send('nv-web',data);
  const report=(finish=false)=>{
    if(!fixture)return;
    send({op:'stats',stats:{...diag,finish,at:video?.currentTime,selected:track?.selected,
      browserDecoded:video?.webkitDecodedFrameCount,audioTracks:video?.audioTracks?.length,
      selectedCount:video?.videoTracks?.length,ready:video?.readyState,mediaError:video?.error?.code}});
  };
  let parser=new Segments(),url='',chunks=[],queue=[],cached=0,video,track,canvas,ctx;
  let originalOpacity='',busy=false,stopped=false,credits=0,opened=false,lastRequest=0;
  let lastTime=0,ended=false,firstDisplay=0,lastPlace=0;
  const fixtureStamp=()=>performance.now();
  function restore(reason) {
    if(stopped)return;
    diag.reason=reason;diag.showing=false;
    stopped=true;
    if(canvas)canvas.remove();
    if(track)track.selected=true;
    if(video && canvas)video.style.opacity=originalOpacity;
    send({op:'end'});chunks=[];queue=[];parser=new Segments();cached=0;busy=false;
    report();
  }
  function take(m) {
    if(cached+m.input.byteLength>48*1024*1024 || chunks.length>=20)throw Error('网页缓冲区已满');
    chunks.push(m);cached+=m.input.byteLength;diag.segments++;
  }
  window.addEventListener('message',event=>{
    const m=event.data;
    if(event.source!==window || m?.type!=='sw-avc-append'||!(m.data instanceof ArrayBuffer) ||
       m.data.byteLength>16777216 || !Number.isFinite(m.offset) || typeof m.url!=='string' ||
       !m.url.startsWith('blob:') || m.url.length>2048)return;
    if(url!==m.url){
      if(url)restore('切换视频');
      url=m.url;stopped=false;delete diag.reason;video=null;track=null;canvas=null;
      ended=false;credits=0;opened=false;firstDisplay=0;lastTime=0;delete diag.last;
      schedule();
    }
    if(stopped)return;
    try{diag.packets++;parser.push(new Uint8Array(m.data),m.offset,take);advance();}
    catch(err){restore(err.message);}
  });
  // Limit queued NV12 memory, never the resolution offered by the site.
  let depth=2;
  function advance() {
    if(stopped||!url)return;
    if(!video) {
      video=Array.from(document.querySelectorAll('video')).find(v=>v.src===url || v.currentSrc===url);
      if(!video)return;
      const owner=video;
      owner.addEventListener('encrypted',()=>{if(owner===video)restore('加密视频');});
      owner.addEventListener('ended',()=>{if(owner===video){
        ended=true;
        while(queue.length && queue[0].timestamp/1e6<=video.duration+.05)draw(queue.shift());
        report(true);if(!fixture)restore('播放结束');
      }});
    }
    if(!video.isConnected || video.mediaKeys || (video.currentSrc && video.currentSrc!==url))return restore('视频已更换');
    if(!video.audioTracks?.length || !video.videoTracks?.length)return;
    if(!busy && chunks.length && queue.length<depth) {
      const msg=chunks.shift();cached-=msg.input.byteLength;
      busy=true;opened=false;lastRequest=performance.now();send(msg);
    }
    while(busy && opened && credits<Math.min(4,depth) && credits+queue.length<depth){
      if(credits===0)lastRequest=performance.now();
      credits++;send({op:'pull',at:track?0:video.currentTime,canSkip:!track&&!fixture&&chunks.length>0});
    }
  }
  function place() {
    const rect=video.getBoundingClientRect(),p=canvas.offsetParent?.getBoundingClientRect();
    if(!p || rect.width<1 || rect.height<1)return false;
    Object.assign(canvas.style,{left:(rect.left-p.left)+'px',top:(rect.top-p.top)+'px',
      width:rect.width+'px',height:rect.height+'px'});
    return true;
  }
  function overlay() {
    if(canvas)return true;
    const selected=Array.from(video.videoTracks).find(t=>t.selected);
    if(!selected || !Array.from(video.audioTracks).some(t=>t.enabled))return false;
    const c=document.createElement('canvas');
    c.style.cssText='pointer-events:none;position:absolute;display:block;object-fit:contain;background:black;margin:0;max-width:none;max-height:none;';
    c.style.zIndex=getComputedStyle(video).zIndex;
    video.insertAdjacentElement('afterend',c);canvas=c;
    if(!place()){c.remove();canvas=null;return false;}
    ctx=c.getContext('2d',{alpha:false});
    originalOpacity=video.style.opacity;video.style.opacity='0';
    track=selected;track.selected=false;diag.swBefore=video.webkitDecodedFrameCount;
    if(track.selected){restore('网页视频轨仍启用');return false;}

    firstDisplay=fixtureStamp();
    return true;
  }
  function draw(f) {
    if(!overlay())return;
    if(canvas.width!==f.width||canvas.height!==f.height){canvas.width=f.width;canvas.height=f.height;}
    const frame=new VideoFrame(f.pixels,{format:'NV12',codedWidth:f.width,codedHeight:f.height,timestamp:f.timestamp,
      colorSpace:{primaries:'bt709',transfer:'bt709',matrix:f.matrix===6?'smpte170m':'bt709',fullRange:f.range===2}});
    try{ctx.drawImage(frame,0,0);}finally{frame.close();}
    if(!diag.drawn || !diag.showing) {
      diag.showing=true;send({op:'shown'});
    }
    diag.drawn++;
    if(fixture && diag.drawn===1)diag.pixel=Array.from(ctx.getImageData(60,60,1,1).data);
  }
  function present() {
    if(stopped||ended)return;
    advance();
    if(!video)return;
    if(busy && (!opened||credits) && performance.now()-lastRequest>5500)return restore('硬解超时');
    if(track && (track.selected || !canvas.isConnected || video.seeking || video.playbackRate>1.5))return restore('恢复原播放');
    const now=video.currentTime;
    if(track && (now<lastTime-0.2 || now>lastTime+1.25))return restore('进度跳转');
    lastTime=now;
    if(track && fixtureStamp()-firstDisplay>1000) {
      if(video.webkitDecodedFrameCount>diag.swBefore+6)return restore('浏览器仍在解码');
      if(fixtureStamp()-lastPlace>250) {
        lastPlace=fixtureStamp();
        if(!place())return restore('视频区域已隐藏');
      }
    }
    let f;
    while(queue.length && queue[0].timestamp/1e6<=now+.018) {
      if(f)diag.late++;
      f=queue.shift();
    }
    if(f && now-f.timestamp/1e6<.30 && video.readyState>=2) {
      const before=diag.drawn;draw(f);
      if(diag.drawn>before)diag.last=f.timestamp/1e6;
    }
    // Compare the media clock with the last displayed image, after trying
    // this tick's fresh frame. Never time out on a discarded preroll frame.
    if(track && !video.paused && now-(diag.last??now)>.7)return restore('视频帧不足');
    advance();
  }
  let scheduled=false;
  function schedule(){if(!scheduled){scheduled=true;requestAnimationFrame(tick);}}
  function tick() {
    scheduled=false;
    try{present();}catch(e){restore(e.message);}
    if(!stopped&&!ended&&url)schedule();
  }
  ipc.on('nv-reply',(_,m)=>{
    if(stopped)return;
    if(m.type==='error')return restore(m.message);
    if(m.type==='ready'){
      if(!Number.isSafeInteger(m.bytes)||m.bytes<1)return restore('无效的解码表面');
      if(m.reused)diag.reused=(diag.reused||0)+1;
      depth=Math.min(18,Math.max(1,Math.floor(24*1024*1024/m.bytes)));
      credits=0;opened=true;diag.opened++;if(fixture)diag.versions.push(m.base);}
    if(m.type==='frame'){
      credits--;lastRequest=performance.now();diag.decoded+=1+(m.skipped||0);
      diag.catchUp=(diag.catchUp||0)+(m.skipped||0);
      diag.backend=m.frame.native?'NVDEC/KMT':'D3D11VA';
      diag.output=[m.frame.width,m.frame.height];
      if(queue.length>=18)return restore('视频缓冲异常');
      queue.push(m.frame);
    }
    if(m.type==='done'){
      if(m.discarded)diag.discarded=(diag.discarded||0)+1;
      diag.decoded+=m.skipped||0;diag.catchUp=(diag.catchUp||0)+(m.skipped||0);
      busy=false;opened=false;credits=0;
    }
    advance();
  });
  window.addEventListener('pagehide',()=>restore('网页已关闭'),{once:true});
  try{contextBridge.executeInMainWorld({func:installMse,args:[process.argv.includes('--switch-prefer-avc')]});}catch(e){diag.bootError=e.message;}
  if(fixture){
    setInterval(()=>report(false),400);
    setTimeout(()=>report(true),10000);
  }
}
