'use strict';
// Exercise the actual preload/main IPC protocol with no web access or native driver.
const assert=require('node:assert/strict');
const fs=require('node:fs'),vm=require('node:vm'),path=require('node:path');
const {EventEmitter}=require('node:events');
const source=name=>fs.readFileSync(path.join(__dirname,'../browser/'+name+'.cjs'),'utf8');
const stream=fs.readFileSync(process.argv[2]);
const writes=[],events={},handlers={},url='blob:https://www.bilibili.com/trial';
const window={addEventListener(name,fn){events[name]=fn;}};
const video={src:url,currentSrc:url,currentTime:0,isConnected:true,readyState:4,
  audioTracks:[{enabled:true}],videoTracks:[{selected:true}],
  addEventListener(name,fn){handlers[name]=fn;}};
const ipc={send(name,m){assert.equal(name,'nv-web');writes.push(m);},
  on(name,fn){assert.equal(name,'nv-reply');this.receive=m=>fn(null,m);}};
let tick;
const world={process:{isMainFrame:true,argv:[]},location:{protocol:'https:',hostname:'www.bilibili.com'},
  window,document:{querySelectorAll:()=>[video]},performance,AbortController,DataView,Uint8Array,ArrayBuffer,
  requestAnimationFrame:fn=>{tick=fn;},require:()=>({ipcRenderer:ipc,contextBridge:{executeInMainWorld(){}}})};
vm.runInNewContext(source('web-preload'),world);
function append(data,offset=0){
  events.message({source:window,data:{type:'sw-avc-append',url,offset,data:new Uint8Array(data).buffer}});
}
function seek(time){
  video.seeking=true;video.currentTime=time;handlers.seeking();
  assert.equal(writes.at(-1).op,'reset');return writes.at(-1).id;
}
function ack(id){
  video.seeking=false;handlers.seeked();ipc.receive({type:'reset',id});
}
const fragments=()=>writes.filter(m=>m.op==='fragment');
append(stream);
assert.equal(fragments()[0].start,0);
const a=seek(.25),b=seek(1.12);
ipc.receive({type:'ready',bytes:4096});
ack(a);
assert.equal(fragments().length,1);
ack(b);
assert.equal(fragments().length,2);
assert.ok(Math.abs(fragments()[1].start-1)<.03);
ack(seek(.1));
assert.equal(fragments()[2].start,0);
// A jump beyond the buffered range must wait for data. Abort discards
// a partial box but must retain the current initialization segment.
ack(seek(41));
assert.equal(fragments().length,3);
append(stream.subarray(0,3));
events.message({source:window,data:{type:'sw-avc-abort',url}});
append(stream.subarray(stream.indexOf('moof')-4),41);
assert.equal(fragments()[3].start,41);
// One rejected size must not disable subsequent renditions.
ipc.receive({type:'error',message:'allocation failed'});
ack(writes.at(-1).id);
tick();
assert.equal(fragments().length,4);
const alt=Buffer.from(stream),pos=alt.indexOf('avc1');
alt.writeUInt16BE(642,pos+28);
append(alt,41);
assert.equal(fragments().length,5);
assert.ok(fragments().at(-1).size.startsWith('642x'));
events.message({source:window,data:{type:'sw-avc-stop',url}});
assert.equal(writes.at(-1).op,'end');
append(stream);
assert.equal(fragments().length,5);

const ipcMain=new EventEmitter(),wc=new EventEmitter(),worker=new EventEmitter();
const posts=[],commands=[],api={};
worker.postMessage=m=>commands.push(m);
wc.mainFrame={url:'https://www.bilibili.com/video/test'};
wc.isDestroyed=()=>false;
wc.send=(_,m)=>posts.push(m);
vm.runInNewContext(source('web-main'),{module:api,URL,__dirname,clearTimeout,setTimeout,
  ArrayBuffer,require:name=>name==='electron'?{ipcMain,utilityProcess:{fork:()=>worker}}:require(name)});
api.exports.link(wc,null);
function send(m){ipcMain.emit('nv-web',{sender:wc,senderFrame:wc.mainFrame},m);}
send(fragments()[0]);
send({op:'reset',id:1});send({op:'reset',id:2});
worker.emit('message',{type:'frame'});worker.emit('message',{type:'reset',id:1});
send(fragments()[1]);
assert.equal(posts.length,0);
assert.equal(commands.length,3);
worker.emit('message',{type:'reset',id:2});
assert.equal(posts[0].id,2);
send(fragments()[1]);
assert.equal(commands.at(-1).op,'fragment');
console.log('PASS cached seeks, stale frames, discontinuity, init reuse and recovery after rejected size');
