'use strict';
const assert=require('node:assert/strict');
const fs=require('node:fs'), vm=require('node:vm'), path=require('node:path');
const code=fs.readFileSync(path.join(__dirname,'../browser/web-preload.cjs'),'utf8');
const test={require:()=>({}),location:{protocol:'file:',pathname:''},Uint8Array,ArrayBuffer,DataView};
vm.runInNewContext(code+'\nthis.Parser=Segments;',test);
function run(chunks) {
  const parser=new test.Parser(),out=[];
  for(const part of chunks)parser.push(new Uint8Array(part),0,m=>out.push(m));
  return out;
}
const b=fs.readFileSync(process.argv[2]);
const chunks=run([b]);
assert.equal(chunks.length,2);
const split=[];
for(let i=0;i<b.length;i+=4001)split.push(b.subarray(i,i+4001));
assert.deepEqual(run(split),chunks);
assert.throws(()=>run([Buffer.from([0,0,0,1,109,111,111,118])]));
assert.throws(()=>run([Buffer.from([0,0,0,8,112,115,115,104])]));
const pos=b.indexOf('avc1');
assert.ok(pos>0);
for(const [w,h] of [[360,490],[360,489],[854,480],[640,360],[1920,800],
  [1280,720],[1920,1080],[1080,1920],[2560,1440],[3840,2160],[7680,4320]]) {
  const variant=Buffer.from(b);
  variant.writeUInt16BE(w,pos+28);variant.writeUInt16BE(h,pos+30);
  assert.equal(run([variant]).length,2);
}
const empty=Buffer.from(b);empty.writeUInt16BE(0,pos+28);
assert.throws(()=>run([empty]));
const encrypted=Buffer.from(b);encrypted.write('encv',pos);
assert.throws(()=>run([encrypted]));
console.log('PASS MSE fragment assembly, arbitrary geometry, encrypted and malformed input');
