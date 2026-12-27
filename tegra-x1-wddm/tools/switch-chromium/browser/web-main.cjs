'use strict';
const path=require('node:path');
const {ipcMain,utilityProcess}=require('electron');
const clients=new Map();
function supportedSite(value) {
  try {
    const u=new URL(value);
    return u.protocol==='https:' && /(^|\.)(youtube\.com|bilibili\.com)$/.test(u.hostname);
  } catch {return false;}
}
function stop(c) {
  c.status?.(false);c.waiting=0;
  const w=c.worker;
  if(!w)return;
  c.worker=null;c.credits=0;c.busy=false;
  try{w.postMessage({op:'end'});}catch{}
  const timer=setTimeout(()=>{try{w.kill();}catch{}},1500);
  w.once('exit',()=>clearTimeout(timer));
}
function link(wc,fixture,observe,status) {
  const c={wc,fixture,observe,status,worker:null,credits:0,busy:false};
  clients.set(wc,c);
  wc.on('did-start-navigation',(_e,d)=>{
    if(d.isMainFrame && !d.isSameDocument)stop(c);
  });
  wc.once('destroyed',()=>{stop(c);clients.delete(wc);});
}
function post(c,msg) {
  if(!c.wc.isDestroyed())c.wc.send('nv-reply',msg);
}
function ensure(c) {
  if(c.worker)return;
  const w=c.worker=utilityProcess.fork(path.join(__dirname,'web-worker.cjs'),[],{serviceName:'Switch Web NVDEC'});
  w.once('spawn',()=>{if(w===c.worker)c.observe?.({worker:w.pid});});
  w.on('message',m=>{
    if(w!==c.worker)return;
    if(c.waiting){
      if(m.type!=='reset' || m.id!==c.waiting)return;
      c.waiting=0;
    }
    if(m.type==='frame')c.credits=Math.max(0,c.credits-1);
    if(m.type==='done'){c.credits=0;c.busy=false;}
    if(m.type==='error')stop(c);
    post(c,m);
  });
  w.once('exit',()=>{if(c.worker===w){c.status?.(false);c.worker=null;c.credits=0;c.busy=false;post(c,{type:'error',message:'解码进程退出'});}});
}
ipcMain.on('nv-web',(e,m)=>{
  const c=clients.get(e.sender);
  if(!c || e.senderFrame!==e.sender.mainFrame || !m || !e.senderFrame)return;
  if(!supportedSite(e.senderFrame.url) && (!c.fixture || e.senderFrame.url!==c.fixture))return;
  if(m.op==='reset' && Number.isSafeInteger(m.id) && m.id>0){
    c.status?.(false);c.credits=0;c.busy=false;
    if(!c.worker)return post(c,{type:'reset',id:m.id});
    c.waiting=m.id;c.worker.postMessage({op:'reset',id:m.id});return;
  }
  if(m.op==='shown' && c.worker && !c.waiting){c.status?.(true);return;}
  if(m.op==='end')return stop(c);
  if(c.fixture && m.op==='stats')return c.observe?.(m.stats);
  if(m.op==='fragment' && !c.waiting && !c.busy && m.input instanceof ArrayBuffer &&
    m.input.byteLength>=32 && m.input.byteLength<=16777216 && Number.isFinite(m.offset) && Math.abs(m.offset)<1e7) {
    ensure(c);c.busy=true;c.credits=0;
    c.worker.postMessage({op:'fragment',input:m.input,offset:m.offset});
  } else if(m.op==='pull' && c.busy && c.worker && c.credits<5) {
    c.credits++;c.worker.postMessage({op:'pull',canSkip:m.canSkip===true,at:Number.isFinite(m.at)&&m.at>0&&m.at<1e7?m.at:0});
  }
});
module.exports={link,supportedSite};
