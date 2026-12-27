// Dedicated video-only entry point. No file or URL API in the message protocol.
'use strict';
const media=require('./nvdec.node'), parent=process.parentPort;
let active=false,base=0,number=0,idle;
function finish(skipped,discarded=false) {
  active=false;
  idle=setTimeout(()=>{if(!active)media.close();},1800);
  parent.postMessage({type:'done',number,skipped,discarded});
}
parent.on('message',({data:m})=>{
  try {
    if(m.op==='end'){media.close();process.exit(0);}
    if(m.op==='reset') {
      clearTimeout(idle);
      if(active) {
        try{media.discard();}catch{media.close();}
      }
      active=false;number=0;
      idle=setTimeout(()=>{if(!active)media.close();},1800);
      parent.postMessage({type:'reset',id:m.id});
      return;
    }
    if(m.op==='fragment') {
      if(active || !(m.input instanceof ArrayBuffer) || m.input.byteLength>16777216)
        throw Error('无效的视频分段');
      clearTimeout(idle);
      const info=media.segment(m.input);
      if(info.audio)throw Error('需要独立视频轨');
      base=info.start+Math.round(m.offset*1e6);
      number=0;active=true;
      parent.postMessage({type:'ready',base,reused:info.reused,bytes:Math.ceil(info.width/16)*Math.ceil(info.height/16)*384});
    } else if(m.op==='pull' && active) {
      // Decode references even when playback has moved on. Avoid sending
      // obsolete NV12 images through two IPC hops during initial catch-up.
      const cutoff=m.at*1e6-80000;
      let skipped=0;
      for(;;) {
        const f=media.next();
        if(!f) {
          finish(skipped);
          break;
        }
        if(!f.pixels || ++number>1800)throw Error('不支持的视频分段');
        f.timestamp+=base;
        // During cold startup let the page keep playing the old GOP.
        // Prepare the next buffered fragment before taking over the image.
        if(m.canSkip && f.timestamp<m.at*1e6-1200000) {
          media.discard();
          finish(skipped+1,true);
          break;
        }
        if(f.timestamp<cutoff && skipped<8){skipped++;continue;}
        parent.postMessage({type:'frame',frame:f,skipped});
        break;
      }
    }
  } catch(err){active=false;media.close();parent.postMessage({type:'error',message:String(err.message).slice(0,160)});}
});
