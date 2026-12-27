'use strict';
const assert=require('node:assert/strict');
const fs=require('node:fs'), vm=require('node:vm'), path=require('node:path');
const code=fs.readFileSync(path.join(__dirname,'../browser/web-preload.cjs'),'utf8');
for(const prefer of [false,true]) {
  class SourceBuffer {appendBuffer(){}}
  class MediaSource {
    static isTypeSupported(){return true;}
    addSourceBuffer(){return new SourceBuffer();}
  }
  class HTMLMediaElement {canPlayType(){return 'probably';}}
  const ctx={require:()=>({}),location:{protocol:'file:',pathname:''},
    MediaSource,SourceBuffer,HTMLMediaElement,URL:{createObjectURL:()=>''},prefer};
  vm.runInNewContext(code+'\ninstallMse(prefer);',ctx);
  for(const codec of ['avc1.640028','avc3.640028','av01.0.05M.08','vp09.00.10.08','hvc1.1.6.L93.B0']) {
    const type='video/mp4; codecs="'+codec+'"';
    const allowed=!prefer||codec.startsWith('avc');
    assert.equal(MediaSource.isTypeSupported(type),allowed);
    assert.equal(Boolean(new HTMLMediaElement().canPlayType(type)),allowed);
  }
  assert.equal(MediaSource.isTypeSupported('audio/mp4; codecs="mp4a.40.2"'),true);
}
console.log('PASS optional AVC preference and unchanged audio negotiation');
