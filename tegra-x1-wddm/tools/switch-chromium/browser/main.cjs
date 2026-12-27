'use strict';
const {app,BrowserWindow,WebContentsView,ipcMain,Menu,session,nativeTheme,shell,clipboard}=require('electron');
const fs=require('node:fs'),path=require('node:path'),{pathToFileURL}=require('node:url');
const {resolveInput,httpURL}=require('./navigation.cjs');
const web=require('./web-main.cjs');
const name='Switch Chromium';
const trial=app.commandLine.getSwitchValue('switch-media-acceptance');
const test=/^trial-[a-z0-9]+$/.test(trial)&&fs.existsSync(path.join(__dirname,'web-test.html'));
const local=pathToFileURL(path.join(__dirname,'index.html')).href;
const fixture=test?pathToFileURL(path.join(__dirname,'web-test.html')).href:null;
app.setName(name);app.setAppUserModelId('SwitchWOA.Chromium');
const profile=path.join(app.getPath('appData'),test?'SwitchChromium-'+trial:'SwitchChromium');
app.setPath('userData',profile);
app.disableHardwareAcceleration();
for(const flag of ['disable-webgl','disable-webgl2','disable-webgpu','disable-accelerated-2d-canvas'])app.commandLine.appendSwitch(flag);
app.commandLine.appendSwitch('enable-blink-features','AudioVideoTracks');
const locked={sandbox:true,contextIsolation:true,nodeIntegration:false,webSecurity:true,webgl:false,webviewTag:false};
const partition=test?'isolated-check':'persist:web';
const tabs=new Map(),closed=[],downloads=new Set();
let win,active,serial=0,finding=false,fullPage=false,matches='',done=false,ready=false;
const config=path.join(profile,'bookmarks.json');
let prefs={pins:[],engine:'bing',preferAVC:true};
function save(){
  try{
    fs.writeFileSync(config+'.tmp',JSON.stringify(prefs));
    fs.renameSync(config+'.tmp',config);
  }catch{if(active){active.error='无法保存书签，请检查存储空间。';update();}}
}
const report={chromium:process.versions.chrome,arch:process.arch};
function finish(info){
  if(!test||done)return;done=true;
  const data={...report,...info,webgl:app.getGPUFeatureStatus().webgl,compositing:app.getGPUFeatureStatus().gpu_compositing};
  fs.writeFileSync(path.join(__dirname,'result.json'),JSON.stringify(data));
  setTimeout(()=>app.quit(),250);
}
const title=s=>String(s||'').replace(/[\u0000-\u001f\u202a-\u202e\u2066-\u2069]/g,'').slice(0,144);
function publish(){
  if(!active||!win||win.isDestroyed()||!ready)return;
  const wc=active.view?.webContents,h=wc?.navigationHistory;
  win.webContents.send('ui-state',{items:[...tabs.values()].map(t=>({id:t.id,title:t.title,url:t.url})),
    id:active.id,loading:!!wc?.isLoadingMainFrame(),star:prefs.pins.some(i=>i.url===active.url),
    back:!!h?.canGoBack(),next:!!h?.canGoForward(),find:finding,hw:active.hw,error:active.error,matches});
  win.setTitle(active.title+' - '+name);
}
function update(){
  if(!win||win.isDestroyed()||!active)return;
  const v=active.view;
  if(v){
    const [width,height]=win.getContentSize(),y=fullPage?0:finding?128:86;
    v.setBounds({x:0,y,width,height:Math.max(1,height-y)});
    v.setVisible(!active.error);
  }
  publish();
}
function field(key='address'){
  win.webContents.focus();win.webContents.send('ui-focus',key);
}
function hideFind(){if(finding){active?.view?.webContents.stopFindInPage('clearSelection');finding=false;matches='';}}
function select(tab){
  if(!tab||!tabs.has(tab.id))return;
  if(active!==tab){
    hideFind();
    active?.view?.setVisible(false);active=tab;fullPage=false;
    update();
  }
  if(tab.view&&!tab.error)tab.view.webContents.focus();else if(ready)field();
}
function add(url='',background=false){
  const tab={id:++serial,url:'',title:'新标签页',hw:false,error:'',view:null};
  tabs.set(tab.id,tab);
  if(!background||!active)select(tab);
  if(url)open(tab,url);else update();
  return tab;
}
function dispose(t){
  if(!t.view)return;
  const v=t.view;t.view=null;
  win.contentView.removeChildView(v);
  if(!v.webContents.isDestroyed())v.webContents.close();
}
function remove(t){
  if(!t)return;
  if(tabs.size===1){win.close();return;}
  if(httpURL(t.url)){closed.unshift(t.url);closed.length=Math.min(10,closed.length);}
  if(t===active){
    const list=[...tabs.values()],i=list.indexOf(t);select(list[i+1]||list[i-1]);
  }
  tabs.delete(t.id);dispose(t);publish();
}
function popup(items){Menu.buildFromTemplate(items).popup({window:win});}
const sep={type:'separator'};
function attach(t){
  const v=new WebContentsView({webPreferences:{...locked,partition,
    additionalArguments:prefs.preferAVC?['--switch-prefer-avc']:[],
    preload:path.join(__dirname,'web-preload.cjs')}});
  const wc=v.webContents;t.view=v;win.contentView.addChildView(v);v.setVisible(false);
  const valid=url=>!!httpURL(url)||(test&&url===fixture);
  const check=(e,url)=>{if(!valid(url))e.preventDefault();};
  wc.on('will-navigate',check);wc.on('will-redirect',check);
  wc.on('will-attach-webview',e=>e.preventDefault());
  wc.setWindowOpenHandler(({url,disposition})=>{
    if(httpURL(url)&&['foreground-tab','background-tab','new-window','default'].includes(disposition)){
      setImmediate(()=>{if(win&&!win.isDestroyed()&&tabs.has(t.id))add(url,disposition==='background-tab');});
    }
    return {action:'deny'};
  });
  web.link(wc,fixture,test?async stats=>{
    if(report.finish)return;
    Object.assign(report,stats);
    if(stats.finish&&!done){
      const img=await wc.capturePage();fs.writeFileSync(path.join(__dirname,'capture.png'),img.toPNG());
      finish({view:v.getBounds(),closed:closed.length});
    }
  }:null,hw=>{t.hw=hw;if(active===t)publish();});
  wc.on('did-start-navigation',(_e,d)=>{
    if(!d.isMainFrame||d.isSameDocument)return;
    t.error='';t.hw=false;
    if(valid(d.url)){t.url=d.url;t.title=test&&d.url===fixture?'网页测试':new URL(d.url).hostname;}
    if(t===active){hideFind();update();}
  });
  wc.on('did-navigate',(_e,url)=>{if(valid(url)){t.url=url;t.error='';}update();});
  wc.on('did-navigate-in-page',(_e,url,main)=>{if(main&&valid(url)){t.url=url;publish();}});
  wc.on('page-title-updated',(_e,name)=>{if(name)t.title=title(name);publish();});
  for(const event of ['did-start-loading','did-stop-loading'])wc.on(event,publish);
  wc.on('did-fail-load',(_e,code,msg,url,main)=>{
    if(!main||code===-3||!tabs.has(t.id))return;
    if(valid(url))t.url=url;
    t.error=title(msg)+' ('+code+')';t.title='无法打开网页';t.hw=false;
    if(active===t)update();
  });
  wc.on('render-process-gone',()=>{if(tabs.has(t.id)){t.error='标签页已停止响应，可以重新加载。';t.hw=false;update();}});
  wc.on('found-in-page',(_e,r)=>{if(t===active&&finding){matches=r.activeMatchOrdinal+' / '+r.matches;publish();}});
  wc.on('enter-html-full-screen',()=>{if(active===t){hideFind();fullPage=true;update();}});
  wc.on('leave-html-full-screen',()=>{if(active===t){fullPage=false;update();}});
  wc.on('before-input-event',keys);
  wc.on('context-menu',(_e,p)=>{
    const items=[];
    const url=httpURL(p.linkURL);
    if(url)items.push({label:'在新标签页中打开',click:()=>add(url)},{label:'复制链接',click:()=>clipboard.writeText(url)},sep);
    if(p.isEditable)items.push({role:'cut',label:'剪切'},{role:'copy',label:'复制'},{role:'paste',label:'粘贴'},{role:'selectAll',label:'全选'},sep);
    else if(p.selectionText)items.push({role:'copy',label:'复制'},sep);
    popup([...items,{label:'后退',enabled:wc.navigationHistory.canGoBack(),click:()=>act('back')},{label:'重新加载',click:()=>act('reload')}]);
  });
  return v;
}
function open(t,url){
  if(!(test&&url===fixture))url=httpURL(url);
  if(!url)return;
  t.url=url;t.title=test&&url===fixture?'网页测试':new URL(url).hostname;t.error='';t.hw=false;
  const wc=(t.view||attach(t)).webContents;
  if(active===t){update();wc.focus();}else publish();
  wc.loadURL(url).catch(e=>{
    if(e.code==='ERR_ABORTED'||e.errno===-3||!tabs.has(t.id)||url!==t.url)return;
    t.error=title(e.code||'网页加载失败');update();
  });
}
function menu(){
  const pins=prefs.pins.map(p=>({label:p.title.replaceAll('&','&&'),click:()=>add(p.url)}));
  const engines=[['bing','必应'],['baidu','百度']].map(([engine,label])=>({type:'radio',label,
    checked:engine===prefs.engine,click:()=>{prefs.engine=engine;save();}}));
  const wc=active.view?.webContents;
  popup([{label:'新建标签页',accelerator:'Ctrl+T',click:()=>add()},
    {label:'重新打开关闭的标签页',accelerator:'Ctrl+Shift+T',enabled:!!closed.length,click:()=>act('restore')},
    {label:'书签',submenu:pins.length?pins:[{label:'还没有书签',enabled:false}]},
    {label:'在页面中查找',accelerator:'Ctrl+F',enabled:!!wc,click:()=>act('find')},
    {label:downloads.size?'正在下载 '+downloads.size+' 项':'打开下载文件夹',accelerator:'Ctrl+J',click:()=>act('downloads')},sep,
    {label:'默认搜索引擎',submenu:engines},
    {label:'新标签页优先 H.264 硬解',type:'checkbox',checked:prefs.preferAVC,
      click:item=>{prefs.preferAVC=item.checked;save();}},
    {label:'网页缩放',enabled:!!wc,submenu:[75,90,100,110,125,150,175,200].map(n=>({type:'radio',label:n+'%',checked:Math.round(100*(wc?.getZoomFactor()||1))===n,click:()=>wc.setZoomFactor(n/100)}))},
    {label:'全屏',accelerator:'F11',click:()=>act('fullscreen')},sep,{label:'退出',click:()=>win.close()}]);
}
function act(op,v){
  if(!active||win.isDestroyed())return;
  const wc=active.view?.webContents,h=wc?.navigationHistory;
  switch(op){
    case 'go':{const u=resolveInput(v,prefs.engine);if(u)open(active,u);else field();break;}
    case 'new':add();break;
    case 'restore':if(closed.length)add(closed.shift());break;
    case 'select':select(tabs.get(v));break;
    case 'close':remove(tabs.get(v??active.id));break;
    case 'back':if(h?.canGoBack())h.goBack();break;
    case 'next':if(h?.canGoForward())h.goForward();break;
    case 'reload':if(active.error)open(active,active.url);else if(wc?.isLoadingMainFrame())wc.stop();else wc?.reload();break;
    case 'page':wc?.focus();break;
    case 'star':{
      const url=httpURL(active.url);if(!url||active.error)return;
      const i=prefs.pins.findIndex(p=>p.url===url);
      if(i<0)prefs.pins.unshift({title:active.title,url});else prefs.pins.splice(i,1);
      save();publish();break;
    }
    case 'find':if(!wc||active.error)return;finding=true;update();field('query');break;
    case 'hideFind':hideFind();update();wc?.focus();break;
    case 'findText':
      if(!wc||typeof v!=='string'||v.length>1024)return;
      active.query=v;matches='';wc.stopFindInPage('clearSelection');if(v)wc.findInPage(v);publish();break;
    case 'prevMatch':case 'nextMatch':if(active.query)wc?.findInPage(active.query,{findNext:true,forward:op==='nextMatch'});break;
    case 'downloads':shell.openPath(app.getPath('downloads'));break;
    case 'menu':menu();break;
    case 'fullscreen':win.setFullScreen(!win.isFullScreen());break;
  }
}
function keys(e,i){
  if(i.type!=='keyDown'||i.isComposing||i.isAutoRepeat||!active)return;
  const key=i.key.toLowerCase(),ctrl=i.control||i.meta;
  let op;
  if(ctrl&&!i.alt)op=({l:'address',t:i.shift?'restore':'new',w:'close',r:'reload',f:'find',d:'star',j:'downloads',tab:'cycle'})[key];
  else if(i.alt)op=({arrowleft:'back',arrowright:'next'})[key];
  else if(key==='f11')op='fullscreen';
  else if(key==='f5')op='reload';
  else if(key==='escape'&&finding)op='hideFind';
  if(!op||fullPage&&key!=='f11')return;
  e.preventDefault();
  if(op==='address')field();
  else if(op==='cycle'){const a=[...tabs.values()];select(a[(a.indexOf(active)+(i.shift?-1:1)+a.length)%a.length]);}
  else act(op);
}
ipcMain.on('ui-action',(e,op,value)=>{
  if(!win||win.isDestroyed()||e.sender!==win.webContents||!e.senderFrame||e.senderFrame!==e.sender.mainFrame||e.senderFrame.url!==local)return;
  if(op==='ready'){ready=true;update();return;}
  act(op,value);
});
function overlay(){
  return nativeTheme.shouldUseDarkColors?{color:'#12161c',symbolColor:'#e5e8ee',height:39}:{color:'#dce6f5',symbolColor:'#232831',height:39};
}
async function probe(){
  await new Promise(r=>setTimeout(r,650));
  report.shellReady=ready;
  const ui=win.webContents;
  report.home=await ui.executeJavaScript('({tabs:document.querySelectorAll(".tab").length,shortcuts:document.querySelectorAll("#links button").length,video:!!document.querySelector("video"),node:typeof process,visible:!document.querySelector("main").hidden})');
  const shot=await ui.capturePage();fs.writeFileSync(path.join(__dirname,'home.png'),shot.toPNG());
  const first=active;
  await ui.executeJavaScript('document.querySelector("[data-action=new]").click()');
  await new Promise(r=>setTimeout(r,190));
  report.tabsOK=tabs.size===2&&active!==first;
  if(active!==first)act('close');
  report.closeOK=active===first&&tabs.size===1;
  if(trial.endsWith('nav')){
    await ui.executeJavaScript('document.querySelector("#links button").click()');
    await new Promise(r=>setTimeout(r,13500));
    const wc=first.view?.webContents;
    if(!wc)return finish({error:'未打开网页'});
    const img=await wc.capturePage();
    fs.writeFileSync(path.join(__dirname,'capture.png'),img.toPNG());
    return finish({hostname:new URL(wc.getURL()).hostname,path:new URL(wc.getURL()).pathname,ua:wc.getUserAgent(),title:title(wc.getTitle()),error:first.error,loading:wc.isLoadingMainFrame()});
  }
  open(first,fixture);
}
async function start(){
  if(test)setTimeout(()=>finish({error:'超时'}),34000).unref();
  try{
    const x=JSON.parse(fs.readFileSync(config,'utf8'));
    if(Array.isArray(x.pins))prefs.pins=x.pins.filter(v=>typeof v?.title==='string'&&httpURL(v.url));
    if(x.engine==='baidu')prefs.engine='baidu';
    if(x.preferAVC===false)prefs.preferAVC=false;
  }catch{}
  const ses=session.fromPartition(partition);
  // Publish the runtime Chromium major. A shell product with its own
  // version (0.x) can be mistaken for the browser engine by sites.
  const major=process.versions.chrome.split('.')[0];
  ses.setUserAgent('Mozilla/5.0 (Windows NT 10.0; Win64; ARM64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/'+major+'.0.0.0 Safari/537.36');
  ses.setPermissionRequestHandler((_wc,p,reply)=>reply(p==='fullscreen'));
  ses.setPermissionCheckHandler((_wc,p)=>p==='fullscreen');
  ses.on('will-download',(event,item,wc)=>{
    if(test||![...tabs.values()].some(t=>t.view?.webContents===wc)){event.preventDefault();return;}
    downloads.add(item);item.once('done',()=>downloads.delete(item));
  });
  Menu.setApplicationMenu(null);
  win=new BrowserWindow({width:1130,height:694,minWidth:480,minHeight:335,show:false,backgroundColor:overlay().color,
    icon:path.join(__dirname,'mark.ico'),titleBarStyle:'hidden',titleBarOverlay:overlay(),title:name,
    webPreferences:{...locked,preload:path.join(__dirname,'shell.cjs')}});
  nativeTheme.on('updated',()=>{if(win&&!win.isDestroyed())win.setTitleBarOverlay(overlay());});
  win.webContents.setWindowOpenHandler(()=>({action:'deny'}));
  win.webContents.on('will-navigate',e=>e.preventDefault());
  win.webContents.on('before-input-event',keys);
  win.webContents.on('render-process-gone',()=>{if(test)finish({error:'界面进程已退出'});else win.close();});
  win.on('resize',update);
  win.on('close',()=>{ready=false;for(const t of tabs.values())dispose(t);tabs.clear();active=null;});
  add();
  await win.loadURL(local);
  if(!test)win.maximize();
  win.show();update();field();
  if(test)await probe();
}
if(!app.requestSingleInstanceLock())app.quit();
else{
  app.on('second-instance',()=>{if(win&&!win.isDestroyed()){if(win.isMinimized())win.restore();win.show();win.focus();}});
  app.whenReady().then(start).catch(err=>{if(test)finish({error:String(err)});else{console.error(err);app.quit();}});
}
app.on('window-all-closed',()=>app.quit());
