'use strict';
const $=s=>document.querySelector(s), action=(...args)=>window.browser.action(...args);
const paths={
  plus:'M5 12h14M12 5v14',x:'M6 6l12 12M6 18L18 6',back:'M20 12H4m7-7-7 7 7 7',next:'M4 12h16m-7-7 7 7-7 7',
  home:'M3 11l9-8 9 8M5 10v10h5v-6h4v6h5V10',reload:'M19 8a8 8 0 1 0 .5 7M19 3v5h-5',
  search:'M17 10.5a6.5 6.5 0 1 1-13 0 6.5 6.5 0 1 1 13 0ZM15.2 15.2 21 21',
  star:'M12 3l3 6 6.7 1-4.8 4.7 1.1 6.5-6-3.1-6 3.1 1.1-6.5L2.3 10 9 9Z',
  download:'M12 3v12m-5-5 5 5 5-5M4 16v4h16v-4',
  menu:'M11 5a1 1 0 1 0 2 0 1 1 0 1 0-2 0M11 12a1 1 0 1 0 2 0 1 1 0 1 0-2 0M11 19a1 1 0 1 0 2 0 1 1 0 1 0-2 0',
  up:'M6 15l6-6 6 6',down:'M6 9l6 6 6-6',globe:'M21 12a9 9 0 1 1-18 0 9 9 0 1 1 18 0M3 12h18M12 3c-5 4-5 14 0 18 5-4 5-14 0-18',
  lock:'M5 10h14v11H5zM8 10V7a4 4 0 0 1 8 0v3M12 14v3',
  bili:'M4 6h16q2 0 2 2v10q0 2-2 2H4q-2 0-2-2V8q0-2 2-2m3-4 4 4m6-4-4 4M8 11v3m8-3v3',
  youtube:'M7 5h10q5 0 5 5v4q0 5-5 5H7q-5 0-5-5v-4q0-5 5-5M10 9l5 3-5 3z',
  baidu:'M12 12c-3 0-8 5-7 7s5 0 7 0 6 2 7 0-4-7-7-7ZM3 8q-2 4 2 4 2-3-2-4ZM8 3q-2 6 2 5 2-4-2-5ZM16 3q-4 2-2 5 4 1 2-5ZM21 8q-4 1-2 4 4 0 2-4Z',
  github:'M8 7l-5 5 5 5m8-10 5 5-5 5M14 4l-4 16'
};
function icon(el,key){
  const svg=document.createElementNS('http://www.w3.org/2000/svg','svg'),path=document.createElementNS(svg.namespaceURI,'path');
  svg.setAttribute('viewBox','0 0 24 24');path.setAttribute('d',paths[key]);svg.append(path);el.replaceChildren(svg);
  if(el.title)el.setAttribute('aria-label',el.title);
}
for(const el of document.querySelectorAll('[data-icon]'))icon(el,el.dataset.icon);
for(const el of document.querySelectorAll('[data-action]'))el.onclick=()=>action(el.dataset.action);
for(const [key,label,url] of [['bili','哔哩哔哩','www.bilibili.com'],['youtube','YouTube','www.youtube.com'],['baidu','百度','www.baidu.com'],['github','GitHub','github.com']]){
  const b=document.createElement('button'),i=document.createElement('i');i.className=key;icon(i,key);b.append(i,label);b.onclick=()=>action('go',url);$('#links').append(b);
}
const addr=$('#address'),words=$('#words');
for(const [form,field] of [['#bar',addr],['#search',words]]){
  $(form).onsubmit=e=>{e.preventDefault();if(!field.value.trim())return;action('go',field.value);field.blur();};
}
let current,tabKey='';
addr.onfocus=()=>addr.select();
addr.onkeydown=e=>{if(e.key==='Escape'){addr.value=current.url;addr.blur();action('page');}};
addr.onblur=()=>{addr.value=current?.url||'';};
$('#query').oninput=e=>action('findText',e.target.value);
$('#find').onsubmit=e=>{e.preventDefault();action('nextMatch');};
window.browser.onState(s=>{
  const t=s.items.find(v=>v.id===s.id);if(!t)return;
  if(t.id!==current?.id||document.activeElement!==addr)addr.value=t.url;
  if(t.id!==current?.id||!t.url&&current?.url)words.value='';
  current=t;
  const k=JSON.stringify([s.items,s.id]);
  if(k!==tabKey){
    const wrap=$('#tabs');tabKey=k;wrap.replaceChildren();
    for(const item of s.items){
      const el=document.createElement('div'),name=document.createElement('b'),close=document.createElement('button');
      el.className='tab'+(item.id===s.id?' active':'');el.title=item.title;name.textContent=item.title;
      if(!item.url){const img=new Image();img.src='mark.svg';el.append(img);}
      else{const i=document.createElement('i');i.dataset.icon='globe';icon(i,'globe');el.append(i);}
      close.title='关闭标签页';icon(close,'x');close.onclick=e=>{e.stopPropagation();action('close',item.id);};
      el.onclick=()=>action('select',item.id);el.onauxclick=e=>{if(e.button===1)action('close',item.id);};
      el.append(name,close);wrap.append(el);
    }
    $('.active')?.scrollIntoView({block:'nearest',inline:'nearest'});
  }
  $('#back').disabled=!s.back;$('#next').disabled=!s.next;$('#star').disabled=!t.url||!!s.error;
  $('#star').classList.toggle('selected',s.star);$('#decode').hidden=!s.hw;
  icon($('#site'),!t.url?'search':t.url.startsWith('https:')?'lock':'globe');
  $('#site').classList.toggle('http',t.url.startsWith('http:'));
  $('#refresh').title=s.loading?'停止加载':'重新加载';icon($('#refresh'),s.loading?'x':'reload');
  $('#find').hidden=!s.find;$('#matches').value=s.matches;
  $('main').hidden=!!t.url&&!s.error;$('#newpage').hidden=!!t.url;$('#failure').hidden=!s.error;$('#failure p').textContent=s.error;
});
window.browser.focus(field=>{const el=field==='query'?$('#query'):addr;el.focus();el.select();});
action('ready');
