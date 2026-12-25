'use strict';
// Execute the actual admission UI with deterministic DOM, HTTP and timer seams.
// No Bluetooth, network interface, device or credential store is touched.
const assert=require('node:assert/strict'),fs=require('node:fs'),vm=require('node:vm'),crypto=require('node:crypto');
class Element {
 constructor(tag,document){this.tag=tag;this.document=document;this.children=[];this.parent=null;this.listeners={};this.dataset={};this.attributes={};this._text='';this.value='';this.hidden=false;this.disabled=false;this.open=false;}
 set textContent(value){this._text=String(value);this.children=[];}
 get textContent(){return this._text+this.children.map(child=>child.textContent).join('');}
 append(...items){for(const child of items){child.parent=this;this.children.push(child);}}
 replaceChildren(...items){for(const child of this.children)child.parent=null;this.children=[];this._text='';this.append(...items);}
 get childNodes(){return this.children;}
 isEqualNode(other){return JSON.stringify([this.tag,this._text,this.className,this.hidden,this.disabled,this.value,this.dataset,this.attributes])===JSON.stringify([other.tag,other._text,other.className,other.hidden,other.disabled,other.value,other.dataset,other.attributes])&&this.children.length===other.children.length&&this.children.every((child,index)=>child.isEqualNode(other.children[index]));}
 addEventListener(type,listener){(this.listeners[type]??=[]).push(listener);}
 async dispatch(type){for(const listener of this.listeners[type]||[])await listener({target:this});}
 setAttribute(name,value){this.attributes[name]=String(value);}
 get isConnected(){return this===this.document.body||!!this.parent?.isConnected;}
 showModal(){this.open=true;}
 close(){if(!this.open)return;this.open=false;for(const listener of this.listeners.close||[])void listener({target:this});}
 remove(){if(this.parent){this.parent.children=this.parent.children.filter(child=>child!==this);this.parent=null;}}
 focus(){this.document.activeElement=this;}
 reportValidity(){return (!this.required||!!this.value)&&(!this.maxLength||this.value.length<=this.maxLength)&&(!this.pattern||new RegExp('^(?:'+this.pattern+')$').test(this.value));}
}
const walk=node=>[node,...node.children.flatMap(walk)];
// system.js renders through these app.js helpers; run the shipped definitions.
const app=fs.readFileSync(require.resolve('../components/web_admin/assets/app.js'),'utf8'),appHelpers=['setText','replaceChanged'].map(name=>{const start=app.indexOf('function '+name+'(');assert.ok(start>=0,name+' not found');return app.slice(start,app.indexOf('\n',start));}).join('\n')+app.slice(app.indexOf('function firmwareTargetText('),app.indexOf('function renderFirmwareTarget('));
const flush=async()=>{for(let n=0;n<8;n++)await new Promise(resolve=>setImmediate(resolve));};
function fixture(options={}){
 const document={createElement(tag){return new Element(tag,this);}};document.body=new Element('body',document);const addButton=document.createElement('button');addButton.id='addAmity';document.body.append(addButton);
 let now=0,nextTimer=0;const timers=new Map(),posts=[],messages=[],errors=[],held=[],heldScans=[];
 const state={scan_id:null,phase:'idle',error:'',candidates:options.candidates??[{token:'opaque-one',label:'Amity A1B2'}],candidate_id:null};
 let operationStage='admitted',operationId=null,holdStatus=!!options.holdStatus,admissionReads=0;
 const main='1'.repeat(32),member='2'.repeat(32),management=document.createElement('div');management.id='managedAmityList';document.body.append(management);
 const peers=[{octopus_id:member,hostname:'amity-office',enrolled:true,ready:true,supported_tentacles:1}],updates={image_bytes:'1000',targets:[],automatic_failures:[]};
 const request=async(path,data)=>{
  if(data!==undefined)posts.push([path,structuredClone(data)]);
  if(path==='config')return {controller_octopus_id:main,octopuses:[{octopus_id:main,supported_tentacles:1}]};
  if(path==='system')return {octopus_id:main,hostname:'amity-main',membership:{peers}};
  if(path==='updates/cohort')return structuredClone(updates);
  if(path==='membership/scan'&&options.failScan)throw Object.assign(Error(options.failScan),{status:409});
  if(path==='membership/scan'){const activate=()=>{state.scan_id=data.request_id;state.phase=options.scanning?'scanning':'found';return {operation_id:data.request_id,stage:'complete'};};if(options.holdScanStart)return new Promise(resolve=>heldScans.push(()=>resolve(activate())));return activate();}
  if(path==='membership/admission'){admissionReads++;if(options.drop){await options.drop;throw Error('Amity could not be reached.');}const copy=structuredClone(state);if(holdStatus)return new Promise(resolve=>held.push(()=>resolve(copy)));return copy;}
  if(path==='membership/cancel'){if(data.scan_id!==state.scan_id)throw Object.assign(Error('This search is no longer active.'),{status:409});state.phase='cancelled';return {stage:'complete'};}
  if(path==='membership/add'){if(options.failAdd&&await options.failAdd)throw Object.assign(Error('Adding this Amity could not start.'),{status:409});state.phase='connecting';operationId=data.request_id;return {operation_id:operationId,stage:'admitted'};}
  if(path==='operations/'+operationId)return {operation_id:operationId,stage:operationStage,status:operationStage,message:state.error};
  throw Error('Unexpected HTTP request '+path);
 };
 const context={window:{},document,crypto:crypto.webcrypto,structuredClone,Response,readResponseJSON:response=>response.json(),token:'fixture-session',console,
  Date:class extends Date{static now(){return now;}},
  $:id=>walk(document.body).find(node=>node.id===id),message:(value,error)=>messages.push([value,!!error]),request,
  setTimeout:(callback,delay)=>{const id=++nextTimer;timers.set(id,{callback,at:now+delay});return id;},clearTimeout:id=>timers.delete(id),
  run:action=>async event=>{try{await action(event);}catch(error){errors.push(error.message);}},
 };
 context.button=(title,action)=>{const button=document.createElement('button');button.textContent=title;button.addEventListener('click',context.run(action));return button;};
 vm.createContext(context);vm.runInContext(appHelpers,context);vm.runInContext(fs.readFileSync(require.resolve('../components/web_admin/assets/system.js'),'utf8'),context);
 const click=async node=>{if(!node.disabled)await node.dispatch('click');await flush();};
 const fill=async(node,value)=>{node.value=value;await node.dispatch('input');await flush();};
 const dialog=()=>walk(document.body).find(node=>node.tag==='dialog'&&node.open);
 const label=title=>walk(dialog()).find(node=>node.tag==='label'&&node._text===title);
 const input=title=>label(title).children.find(node=>node.tag==='input');
 const button=title=>walk(dialog()).find(node=>node.tag==='button'&&node.textContent===title);
 const tick=async()=>{now+=400;const due=[...timers].filter(([,timer])=>timer.at<=now);for(const [id,timer] of due){timers.delete(id);await timer.callback();}await flush();};
 return {context,document,state,peers,updates,posts,messages,errors,held,dialog,label,input,button,click,fill,tick,clock:()=>now,sleep:ms=>{now+=ms;},pollCount:()=>admissionReads,open:async()=>{await click(addButton);return dialog();},setStage:value=>operationStage=value,releaseScanStart:()=>{for(const resolve of heldScans.splice(0))resolve();},releaseStatus:()=>{holdStatus=false;for(const resolve of held.splice(0))resolve();}};
}
(async()=>{
 const normal=fixture();await normal.open();assert.match(normal.dialog().textContent,/Hold the Reset button on the new Amity for 3 seconds\./);
 const scan=normal.posts[0][1].request_id;assert.equal(normal.posts[0][0],'membership/scan');assert.equal(scan.length,32);assert.equal(normal.label('Name').hidden,false);
 for(const bad of ['', 'bad name','-bad','bad-','café']){await normal.fill(normal.input('Name'),bad);await normal.click(normal.button('Add'));assert.equal(normal.posts.filter(([path])=>path.endsWith('/add')).length,0);}
 await normal.fill(normal.input('Name'),'  AMITY-OFFICE  ');await normal.click(normal.button('Add'));
 const addition=normal.posts.find(([path])=>path.endsWith('/add'))[1];assert.equal(addition.scan_id,scan);assert.equal(addition.candidate_token,'opaque-one');assert.equal(addition.name,'amity-office');assert.deepEqual(Object.keys(addition).sort(),['candidate_token','name','request_id','scan_id']);
 assert.notEqual(addition.request_id,scan);normal.state.phase='finishing';await normal.tick();assert.match(normal.dialog().textContent,/Finishing setup/);assert.equal(normal.button('Add').disabled,true);
 normal.state.phase='complete';normal.setStage('complete');await normal.tick();assert.equal(normal.dialog(),undefined);assert.equal(normal.posts.filter(([path])=>path.endsWith('/cancel')).length,0);assert.equal(normal.messages.at(-1)[0],'Amity added.');
 const admitted=fixture();await admitted.open();
 await admitted.fill(admitted.input('Name'),'bedroom');await admitted.click(admitted.button('Add'));await admitted.click(admitted.button('Close'));
 assert.equal(admitted.posts.filter(([path])=>path.endsWith('/cancel')).length,0);assert.match(admitted.messages.at(-1)[0],/continues/);
 const refused=fixture({failAdd:true});await refused.open();await refused.fill(refused.input('Name'),'office');await refused.click(refused.button('Add'));assert.deepEqual(refused.errors,[]);assert.deepEqual(refused.messages.at(-1),['Adding this Amity could not start.',true]);assert.equal(refused.button('Add').disabled,false);
 const multiple=fixture({candidates:[{token:'first-token',label:'Amity A1B2'},{token:'second-token',label:'Amity C3D4'}]});await multiple.open();assert.equal(multiple.button('Add').disabled,true);assert.equal(multiple.label('Name').hidden,true);
 const select=walk(multiple.dialog()).find(node=>node.tag==='select');assert.deepEqual(select.children.map(option=>option.textContent),['Choose an Amity','Amity A1B2','Amity C3D4']);select.value='second-token';await select.dispatch('change');await multiple.fill(multiple.input('Name'),'den');await multiple.click(multiple.button('Add'));assert.equal(multiple.posts.find(([path])=>path.endsWith('/add'))[1].candidate_token,'second-token');
 const cancel=fixture({scanning:true});await cancel.open();const cancelled=cancel.state.scan_id;await cancel.click(cancel.button('Cancel'));assert.equal(cancel.posts.find(([path])=>path.endsWith('/cancel'))[1].scan_id,cancelled);await cancel.tick();assert.equal(cancel.dialog(),undefined);
 const lateScan=fixture({holdScanStart:true});await lateScan.open();const lateId=lateScan.posts[0][1].request_id;await lateScan.click(lateScan.button('Cancel'));assert.equal(lateScan.state.scan_id,null);lateScan.releaseScanStart();await flush();assert.equal(lateScan.state.phase,'cancelled');assert.equal(lateScan.posts.filter(([path])=>path.endsWith('/cancel')).length,2);assert.ok(lateScan.posts.filter(([path])=>path.endsWith('/cancel')).every(([,body])=>body.scan_id===lateId));
 const stale=fixture({holdStatus:true});await stale.open();const old=stale.state.scan_id;await stale.click(stale.button('Cancel'));await stale.open();const current=stale.state.scan_id;assert.notEqual(old,current);stale.releaseStatus();await flush();assert.ok(stale.dialog());assert.equal(stale.state.scan_id,current);assert.equal(stale.label('Name').hidden,false);assert.equal(stale.posts.filter(([path])=>path.endsWith('/add')).length,0);
 stale.state.scan_id='f'.repeat(32);await stale.tick();assert.match(stale.messages.at(-1)[0],/search changed/);assert.equal(stale.messages.at(-1)[1],true);assert.equal(stale.button('Add').disabled,true);
 // The board ends a search that nobody asks about. A page that was away, for example on a locked phone, starts
 // another one once it is in view, and keeps the name.
 const scans=f=>f.posts.filter(([path])=>path==='membership/scan').map(([,data])=>data.request_id),stopped={phase:'cancelled',error:'The search stopped.'};
 for(const refused of ['', 'The search could not start. Close this window and try again.']){
  const options={},away=fixture(options);await away.open();await away.fill(away.input('Name'),'office');
  away.document.hidden=true;away.sleep(20000);Object.assign(away.state,stopped);for(let n=0;n<3;n++)await away.tick();
  assert.equal(scans(away).length,1);assert.deepEqual(away.messages,[]);assert.equal(away.button('Add').disabled,true);
  away.document.hidden=false;options.failScan=refused;await away.tick();
  assert.equal(scans(away).length,2);const [first,second]=scans(away);assert.notEqual(first,second);
  if(refused){
   assert.deepEqual(away.messages,[[refused,true]]);const reads=away.pollCount();await away.tick();assert.equal(away.pollCount(),reads);assert.equal(scans(away).length,2);assert.equal(away.button('Add').disabled,true);continue;
  }
  assert.equal(away.state.scan_id,second);away.state.candidates=[{token:'opaque-two',label:'Amity A1B2'}];await away.tick();
  assert.equal(away.input('Name').value,'office');await away.click(away.button('Add'));
  const chosen=away.posts.at(-1);assert.deepEqual([chosen[0],chosen[1].scan_id,chosen[1].candidate_token,chosen[1].name],['membership/add',second,'opaque-two','office']);
  assert.deepEqual([away.messages,away.errors],[[],[]]);
 }
 // The question that was on its way when the phone locked can be lost. It is asked once more.
 for(const back of [true,false]){
  let drop;const options={},locked=fixture(options);await locked.open();options.drop=new Promise(resolve=>{drop=resolve;});const asking=locked.tick();await flush();
  locked.sleep(60000);Object.assign(locked.state,stopped);drop();await asking;assert.deepEqual(locked.messages,[]);
  if(back)options.drop=null;await locked.tick();
  if(back){assert.equal(scans(locked).length,2);assert.deepEqual(locked.messages,[]);assert.equal(locked.button('Add').disabled,true);await locked.tick();assert.equal(locked.label('Name').hidden,false);}
  else{assert.equal(scans(locked).length,1);assert.deepEqual(locked.messages,[['Amity could not be reached.',true]]);}
 }
 // Without a pause, a failed question ends the search at once.
 const broken={},unreachable=fixture(broken);await unreachable.open();broken.drop=Promise.resolve();await unreachable.tick();
 assert.deepEqual(unreachable.messages,[['Amity could not be reached.',true]]);assert.equal(unreachable.button('Add').disabled,true);
 // Add was pressed before the page learned that its search had ended.
 let refuse;const early=fixture({failAdd:new Promise(resolve=>{refuse=resolve;})});await early.open();await early.fill(early.input('Name'),'office');early.sleep(60000);Object.assign(early.state,stopped);
 const adding=early.click(early.button('Add'));await flush();await early.tick();assert.equal(scans(early).length,1);assert.deepEqual(early.messages,[]);
 refuse(true);await adding;assert.deepEqual(early.messages,[['Adding this Amity could not start.',true]]);await early.tick();await early.tick();
 assert.equal(scans(early).length,2);assert.equal(early.button('Add').disabled,false);assert.equal(early.input('Name').value,'office');
 // A window that was closed meanwhile leaves no search behind.
 const closing=fixture({holdScanStart:true});await closing.open();closing.releaseScanStart();await flush();closing.sleep(60000);Object.assign(closing.state,stopped);const searching=closing.tick();await flush();
 assert.equal(scans(closing).length,2);await closing.click(closing.button('Cancel'));closing.releaseScanStart();await searching;
 assert.equal(closing.state.phase,'cancelled');assert.equal(closing.posts.at(-1)[0],'membership/cancel');assert.equal(closing.posts.at(-1)[1].scan_id,scans(closing)[1]);
 // A search that something else ended, without a pause between the questions, is not started again.
 const ended=fixture();await ended.open();Object.assign(ended.state,stopped);await ended.tick();
 assert.deepEqual(ended.messages,[['The search stopped.',true]]);assert.equal(ended.button('Add').disabled,true);const endedReads=ended.pollCount();ended.sleep(60000);await ended.tick();
 assert.equal(ended.pollCount(),endedReads);assert.equal(scans(ended).length,1);await ended.click(ended.button('Cancel'));assert.equal(ended.messages.length,1);assert.deepEqual(ended.errors,[]);
 const unknown=fixture();await unknown.open();await unknown.fill(unknown.input('Name'),'office');await unknown.click(unknown.button('Add'));unknown.state.scan_id='e'.repeat(32);unknown.setStage('unknown');await unknown.tick();assert.match(unknown.messages.at(-1)[0],/Check the Amity devices list/);assert.equal(unknown.messages.at(-1)[1],true);assert.equal(unknown.button('Add').disabled,true);assert.equal(unknown.posts.filter(([path])=>path.endsWith('/add')).length,1);
 for(const error of ['The new Amity reported that its setup security check failed. Restart it and try again.','This Amity failed its setup security check. Restart it and try again.'])for(const stage of ['admitted','failed']){
  const security=fixture();await security.open();await security.fill(security.input('Name'),'office');await security.click(security.button('Add'));
  security.state.phase='failed';security.state.error=error;security.setStage(stage);await security.tick();
  assert.deepEqual(security.messages.at(-1),[error,true]);assert.ok(!security.dialog().textContent.includes(error));assert.equal(security.button('Add').disabled,true);
  assert.equal(security.posts.filter(([path])=>path==='membership/add').length,1);assert.deepEqual(security.errors,[]);
 }
 // A join that takes long is explained in the dialog. It can still complete,
 // unless the new Amity is removed on another page.
 const waiting='office has not finished joining. Remove it from the Amity devices list.';
 for(const end of ['joined','closed','removed']){
  const slow=fixture();await slow.open();await slow.fill(slow.input('Name'),'office');await slow.click(slow.button('Add'));
  slow.state.phase='finishing';await slow.tick();assert.match(slow.dialog().textContent,/Finishing setup/);
  slow.state.error=waiting;for(let n=0;n<3;n++){const reads=slow.pollCount();await slow.tick();assert.ok(slow.pollCount()>reads);assert.ok(slow.dialog().textContent.includes(waiting)&&!/Finishing setup/.test(slow.dialog().textContent));}
  assert.equal(slow.button('Add').disabled,true);assert.deepEqual(slow.messages,[]);
  if(end==='joined'){
   slow.state.error='';await slow.tick();assert.match(slow.dialog().textContent,/Finishing setup/);
   slow.state.phase='complete';slow.setStage('complete');await slow.tick();assert.equal(slow.dialog(),undefined);assert.deepEqual(slow.messages.at(-1),['Amity added.',false]);
  }else if(end==='removed'){
   slow.state.phase='cancelled';slow.state.error='This Amity was removed.';await slow.tick();assert.deepEqual(slow.messages,[['This Amity was removed.',true]]);
   assert.ok(!slow.dialog().textContent.includes(waiting)&&!/Finishing setup/.test(slow.dialog().textContent));
   const reads=slow.pollCount();await slow.tick();assert.equal(slow.pollCount(),reads);await slow.click(slow.button('Close'));assert.equal(slow.messages.length,1);
  }else{await slow.click(slow.button('Close'));assert.deepEqual(slow.messages.at(-1),[waiting,false]);}
  assert.equal(slow.posts.filter(([path])=>path.endsWith('/cancel')).length,0);assert.deepEqual(slow.errors,[]);
 }
 // An Amity with other firmware is added first and updated after that. The
 // dialog says so, in the words of the device list, and can be closed.
 const added='Amity was added. It will be ready once its firmware is updated.',joining='3'.repeat(32);
 for(const end of ['ready','closed','removed']){
  const other=fixture(),api=other.context.window.amityInterface,peer={octopus_id:joining,hostname:'bedroom',enrolled:false,provisional:true,ready:false,management_ready:false};
  const poll=async()=>{await api.refresh();await other.tick();},shows=(...texts)=>{for(const value of texts)assert.ok(other.dialog().textContent.includes(value),value+' is missing in: '+other.dialog().textContent);assert.ok(!/Finishing setup/.test(other.dialog().textContent));};
  const row=()=>other.context.$('managedAmityList').children.find(node=>node.dataset.octopusId===joining).textContent;
  api.project({version:1,device_choices:[],activities:[]});await other.open();await other.fill(other.input('Name'),'bedroom');await other.click(other.button('Add'));
  Object.assign(other.state,{phase:'finishing',candidate_id:joining});other.peers.push(peer);await poll();assert.match(other.dialog().textContent,/Finishing setup/);assert.ok(!other.dialog().textContent.includes(added));
  Object.assign(peer,{enrolled:true,provisional:false,management_ready:true});
  for(const [target,failures,value] of [[null,[],'Updating firmware automatically'],[{phase:'uploading',offset:'340'},[],'Uploading: 34%'],
   [{phase:'failed',offset:'1000'},[{octopus_id:joining,phase:'skipped'}],'Could not update now; will retry when available'],
   [{phase:'failed',offset:'1000'},[{octopus_id:joining,phase:'failed'}],'Firmware update failed. Upload the update again.'],
   [{phase:'activating',offset:'1000'},[],'Restarting']]){
   other.updates.targets=target?[{octopus_id:joining,...target}]:[];other.updates.automatic_failures=failures;
   await poll();shows(added,value);assert.ok(row().includes(value));assert.equal(other.button('Add').disabled,true);
  }
  if(end==='removed'){
   other.peers.pop();Object.assign(other.state,{phase:'cancelled',error:'This Amity was removed.'});other.setStage('cancelled');await poll();
   assert.deepEqual(other.messages,[['This Amity was removed.',true]]);assert.ok(!other.dialog().textContent.includes(added));
   assert.ok(walk(other.dialog()).filter(node=>node.tag==='p'&&/Restarting/.test(node.textContent)).every(node=>node.hidden));continue;
  }
  // It restarts with the new firmware.
  Object.assign(peer,{management_ready:false});await poll();shows(added);assert.ok(!other.dialog().textContent.includes('Restarting'));assert.deepEqual(other.messages,[]);
  if(end==='ready'){peer.ready=true;other.state.phase='complete';other.setStage('complete');await poll();assert.equal(other.dialog(),undefined);assert.deepEqual(other.messages.at(-1),['Amity added.',false]);}
  else{await other.click(other.button('Close'));assert.equal(other.dialog(),undefined);assert.deepEqual(other.messages,[[added,false]]);}
  assert.equal(other.posts.filter(([path])=>path.endsWith('/cancel')).length,0);assert.deepEqual(other.errors,[]);
 }
 const blocked=fixture({failScan:waiting});await blocked.open();assert.deepEqual(blocked.messages.at(-1),[waiting,true]);assert.equal(blocked.button('Add').disabled,true);assert.equal(blocked.pollCount(),0);assert.deepEqual(blocked.errors,[]);
 const listed=fixture();listed.context.window.amityInterface.project({version:1,device_choices:[],activities:[]});await listed.context.window.amityInterface.refresh();assert.equal(listed.document.body.children.find(node=>node.id==='managedAmityList').children.length,2);assert.match(listed.document.body.textContent,/amity-office/);
 const collecting=fixture({scanning:true});await collecting.open();assert.equal(collecting.button('Add').disabled,true);collecting.state.phase='found';await collecting.tick();assert.equal(collecting.label('Name').hidden,false);
 const liveChoices=fixture({scanning:true,candidates:[]});await liveChoices.open();assert.equal(liveChoices.button('Add').disabled,true);
 liveChoices.state.phase='found';liveChoices.state.candidates=[{token:'early-board',label:'Amity A1B2'}];await liveChoices.tick();await liveChoices.fill(liveChoices.input('Name'),'office');assert.equal(liveChoices.button('Add').disabled,false);assert.ok(liveChoices.clock()<20000);
 liveChoices.state.candidates.push({token:'later-board',label:'Amity C3D4'});await liveChoices.tick();
 const liveSelect=walk(liveChoices.dialog()).find(node=>node.tag==='select');assert.deepEqual(liveSelect.children.map(option=>option.value),['','early-board','later-board']);assert.equal(liveSelect.value,'early-board');assert.equal(liveChoices.input('Name').value,'office');
 liveSelect.value='later-board';await liveSelect.dispatch('change');await liveChoices.click(liveChoices.button('Add'));assert.equal(liveChoices.posts.find(([path])=>path==='membership/add')[1].candidate_token,'later-board');assert.ok(liveChoices.clock()<20000);
 const ongoing=fixture({scanning:true,candidates:[]});await ongoing.open();ongoing.state.phase='found';ongoing.state.candidates=[{token:'first',label:'Amity A1B2'}];await ongoing.tick();const initialPolls=ongoing.pollCount();for(let n=0;n<51;n++)await ongoing.tick();assert.ok(ongoing.pollCount()>initialPolls+49);assert.equal(ongoing.dialog().open,true);
 ongoing.state.candidates.push({token:'second',label:'Amity C3D4'});await ongoing.tick();assert.equal(walk(ongoing.dialog()).find(node=>node.tag==='select').children.length,3);await ongoing.click(ongoing.button('Cancel'));ongoing.state.phase='found';ongoing.state.candidates.push({token:'late-after-close',label:'Amity E5F6'});await ongoing.tick();assert.equal(ongoing.dialog(),undefined);assert.equal(ongoing.posts.filter(([path])=>path==='membership/add').length,0);assert.equal(ongoing.posts.filter(([path])=>path==='membership/cancel').length,1);
 assert.deepEqual([...normal.errors,...admitted.errors,...multiple.errors,...cancel.errors,...stale.errors,...collecting.errors,...unknown.errors,...listed.errors,...lateScan.errors,...liveChoices.errors,...ongoing.errors],[]);
 console.log('PASS actual admission UI: immediate scan/early selection, live later candidates throughout the bounded search, validated names, scoped cancel, late/stale dialogs, and admitted connection cleanup');
})().catch(error=>{console.error(error);process.exitCode=1;});
