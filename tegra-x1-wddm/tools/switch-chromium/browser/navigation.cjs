'use strict';
function httpURL(input) {
  try {
    if(typeof input!=='string'||input.length>8192||/[\u0000-\u001f\\]/.test(input))return '';
    const u=new URL(input);
    if(!['https:','http:'].includes(u.protocol)||u.username||u.password)return '';
    return u.href;
  }catch{return '';}
}
function resolveInput(input,engine='bing'){
  if(typeof input!=='string')return '';
  const s=input.trim();
  if(!s||s.length>4096||/[\u0000-\u001f\\]/.test(s))return '';
  if(/^https?:\/\//i.test(s))return httpURL(s);
  if(/^(?:localhost|(?:[\w-]+\.)+[\w-]+|\[[\da-f:]+\])(?::\d+)?(?:[/?#]\S*)?$/i.test(s))return httpURL('https://'+s);
  if(/^[a-z][a-z\d+.-]*:|^\/\/|^\S+@\S+\.|^\S*:\S*@/i.test(s))return '';
  return (engine==='baidu'?'https://www.baidu.com/s?wd=':'https://cn.bing.com/search?q=')+encodeURIComponent(s);
}
module.exports={httpURL,resolveInput};
