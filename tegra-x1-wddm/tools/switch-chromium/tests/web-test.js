'use strict';
const ms=new MediaSource(),v=document.querySelector('video'),log=document.querySelector('output');
const fail=e=>log.value=String(e);
v.src=URL.createObjectURL(ms);v.muted=true;
function load(sb,base64) {
  const bytes=Uint8Array.from(atob(base64),c=>c.charCodeAt(0));
  const chunks=[bytes.slice(0,97),bytes.slice(97,75000),bytes.slice(75000)].filter(a=>a.length);
  return new Promise((resolve,reject)=>{
    sb.addEventListener('error',()=>reject(Error('MSE error')));
    const step=()=>{if(!chunks.length)return resolve();sb.appendBuffer(chunks.shift());};
    sb.addEventListener('updateend',step);step();
  });
}
ms.addEventListener('sourceopen',async()=>{
  try{
    const a=ms.addSourceBuffer('audio/mp4; codecs="mp4a.40.2"');
    const b=ms.addSourceBuffer('video/mp4; codecs="avc1.4d401f"');
    await Promise.all([load(a,fixtureAudio),load(b,fixtureVideo)]);
    ms.endOfStream();
    await new Promise(r=>setTimeout(r,1350));
    await v.play();
  }catch(e){fail(e);}
});
