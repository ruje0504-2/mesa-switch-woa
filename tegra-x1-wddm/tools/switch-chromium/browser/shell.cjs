'use strict';
const {contextBridge,ipcRenderer}=require('electron');
contextBridge.exposeInMainWorld('browser',{
  action:(op,v)=>ipcRenderer.send('ui-action',op,v),
  onState:fn=>ipcRenderer.on('ui-state',(_,state)=>fn(state)),
  focus:fn=>ipcRenderer.on('ui-focus',(_,field)=>fn(field))
});
