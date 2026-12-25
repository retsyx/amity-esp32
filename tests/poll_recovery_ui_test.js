'use strict';
// Execute the shipping UI with deterministic DOM, HTTP and timer boundaries.
const assert=require('node:assert/strict'),fs=require('node:fs'),vm=require('node:vm'),crypto=require('node:crypto');
class Element {
 constructor(tag='div'){
  this.tag=tag;this.children=[];this.listeners={};this.dataset={};this.attributes={};this.hidden=false;this.disabled=false;this.open=false;this.textContent='';this.value='';this.className='';
  this.classList={contains:name=>this.className.split(/\s+/).includes(name),toggle:(name,on)=>{const names=new Set(this.className.split(/\s+/).filter(Boolean));if(on??!names.has(name))names.add(name);else names.delete(name);this.className=[...names].join(' ');}};
 }
 append(...items){this.children.push(...items);}
 replaceChildren(...items){this.children=[];this.append(...items);}
 get childNodes(){return this.children;}
 get parentElement(){return this.parent??=new Element();}
 get isConnected(){return true;}
 isEqualNode(other){return JSON.stringify([this.tag,this.textContent,this.className,this.hidden,this.disabled,this.value,this.dataset,this.attributes])===JSON.stringify([other.tag,other.textContent,other.className,other.hidden,other.disabled,other.value,other.dataset,other.attributes])&&this.children.length===other.children.length&&this.children.every((child,index)=>child.isEqualNode(other.children[index]));}
 addEventListener(name,callback){(this.listeners[name]??=[]).push(callback);}
 querySelector(){return null;}
 querySelectorAll(){return [];}
 setAttribute(name,value){this.attributes[name]=String(value);}
 removeAttribute(name){delete this.attributes[name];}
 hasAttribute(name){return Object.hasOwn(this.attributes,name);}
 close(){this.open=false;}
 focus(){}
 reset(){}
}
const flush=async()=>{for(let n=0;n<10;n++)await new Promise(resolve=>setImmediate(resolve));};
function fixture({adapter=false,faults:initial=[]}={}){
 const elements=new Map(),calls=[],intervals=[],storage=new Map(),faults=new Map(initial),timers=new Map(),requestOptions=[],confirmed=[];
 let now=0,nextTimer=0;
 const get=id=>{if(!elements.has(id))elements.set(id,new Element());return elements.get(id);};
 const document={getElementById:get,querySelectorAll:()=>[],querySelector:()=>null,createElement:tag=>new Element(tag),createElementNS:(_ns,tag)=>new Element(tag),addEventListener(){},activeElement:null};
 const response=(value,status=200)=>new Response(JSON.stringify(value),{status,headers:{'Content-Type':'application/json'}});
 const status={hostname:'amity',boot_id:'a'.repeat(32),state_revision:'1',current_activity:-1,devices:[],activity_error:'',wifi_connected:true};
 const values={setup:{required:false,hostname:'amity'},'activity-editor/status':status,remotes:{},matter:{fabrics:[]},homekit:{available:true},'activity-editor/activity':{ok:true}};
 if(adapter){
  values['activity-editor']={version:1,expected_config_revision:'1',expected_presentation_revision:'1',device_choices:[],activities:[{activity_id:'1'.repeat(32),name:'Watch',display:'',source:'',audio:''}]};
  values['activity-editor/status']={...status,expected_boot_id:status.boot_id,expected_state_revision:'1',expected_config_revision:'1'};
 }
 const fetch=async(url,options)=>{
  const route=url.replace('/api/','');calls.push({route,method:options.method});requestOptions.push(options);
  if(faults.has(route)){const fault=faults.get(route);faults.delete(route);return fault(options);}
  assert.ok(Object.hasOwn(values,route),'Unexpected HTTP route '+route);return response(values[route]);
 };
 const location={origin:'https://amity.local',href:'https://amity.local/',replace(){},reload(){}};
 // Without the shipping system.js, status passes through unprojected.
 const window={location,addEventListener(){},amityInterface:{projectStatus:value=>value,wait:async result=>result,close(){},async refresh(){}}};
 const context={window,document,location,console,Response,URL,Headers,TypeError,Error,SyntaxError,TextEncoder,TextDecoder,Uint8Array,DataView,AbortController,DOMException,structuredClone,fetch,confirm:text=>{confirmed.push(text);return true;},crypto:crypto.webcrypto,performance:{now:()=>now},
  sessionStorage:{getItem:key=>storage.get(key)??null,setItem:(key,value)=>storage.set(key,String(value)),removeItem:key=>storage.delete(key)},
  setInterval:(callback,delay)=>{intervals.push({callback,delay});return intervals.length;},clearInterval(){},
  setTimeout:(callback,delay)=>{const id=++nextTimer;timers.set(id,{callback,at:now+delay});return id;},clearTimeout:id=>timers.delete(id),requestAnimationFrame(){},cancelAnimationFrame(){}};
 vm.createContext(context);vm.runInContext(fs.readFileSync(require.resolve('../components/web_admin/assets/app.js'),'utf8'),context);
 if(adapter)vm.runInContext(fs.readFileSync(require.resolve('../components/web_admin/assets/system.js'),'utf8'),context);
 const evaluate=source=>vm.runInContext(source,context);
 const initialize=async()=>{await flush();assert.equal(get('message').textContent,'');get('homekit').hidden=true;get('amityDevices').hidden=true;evaluate("token='session';");if(adapter)await evaluate("(async()=>{config=await readActivities();rememberSaved();state=await readStatus();})()");calls.length=0;requestOptions.length=0;};
 const tick=async()=>{const timer=intervals.find(timer=>timer.delay===4000);assert.ok(timer);timer.callback();await flush();};
 const fail=(route,kind='transport')=>faults.set(route,()=>{
  if(kind==='transport')throw new TypeError('Failed to fetch');
  if(kind==='http')return response({error:'Request rejected.'},503);
  if(kind==='json')return {ok:true,status:200,json:async()=>{throw new SyntaxError('Invalid response JSON');}};
  if(kind==='json-type')return {ok:true,status:200,json:async()=>{throw new TypeError('Invalid decoded response');}};
  throw Error('Unknown fault');
 });
 const message=()=>({text:get('message').textContent,error:get('message').classList.contains('error')});
 const advance=async milliseconds=>{
  const target=now+milliseconds;await flush();
  for(;;){const next=[...timers].filter(([,timer])=>timer.at<=target).sort((a,b)=>a[1].at-b[1].at)[0];if(!next)break;const [id,timer]=next;timers.delete(id);now=timer.at;timer.callback();await flush();}
  now=target;await flush();
 };
 return {get,calls,window,status,values,faults,evaluate,initialize,tick,fail,message,response,advance,requestOptions,confirmed,clock:()=>now,timers};
}
(async()=>{
 const recovered=fixture();await recovered.initialize();recovered.fail('activity-editor/status');await recovered.tick();
 assert.equal(recovered.message().error,true);assert.match(recovered.message().text,/Connection interrupted/);
 assert.deepEqual(recovered.calls,[{route:'activity-editor/status',method:'GET'}],'A failed poll must not retry immediately or replay an action');
 await recovered.tick();assert.deepEqual(recovered.message(),{text:'',error:false});
 assert.deepEqual(recovered.calls.slice(1),['activity-editor/status','remotes','matter'].map(route=>({route,method:'GET'})));

 // Remote and Matter state is read only while a tab shows it.
 const quiet=fixture();await quiet.initialize();for(const id of ['remotes','matter','advanced'])quiet.get(id).hidden=true;
 await quiet.tick();assert.deepEqual(quiet.calls.map(call=>call.route),['activity-editor/status']);
 quiet.get('advanced').hidden=false;await quiet.tick();assert.deepEqual(quiet.calls.slice(1).map(call=>call.route),['activity-editor/status','remotes']);
 quiet.get('advanced').hidden=true;quiet.get('matter').hidden=false;await quiet.tick();assert.deepEqual(quiet.calls.slice(3).map(call=>call.route),['activity-editor/status','matter']);

 // Reading status alone does not prove that the complete refresh recovered.
 const partial=fixture();await partial.initialize();partial.fail('activity-editor/status');await partial.tick();
 partial.fail('remotes');await partial.tick();assert.equal(partial.message().error,true);
 partial.fail('matter');await partial.tick();assert.equal(partial.message().error,true);
 partial.get('homekit').hidden=false;partial.fail('homekit');await partial.tick();assert.equal(partial.message().error,true);
 partial.get('amityDevices').hidden=false;partial.window.amityInterface.refresh=async()=>{throw Error('Device status invalid');};
 await partial.tick();assert.equal(partial.message().text,'Device status invalid');
 partial.window.amityInterface.refresh=async()=>{};await partial.tick();assert.equal(partial.message().text,'Device status invalid','A nontransport refresh error must stay visible');

 for(const kind of ['http','json','json-type']){
  const invalid=fixture();await invalid.initialize();invalid.fail('activity-editor/status',kind);await invalid.tick();
  const original=invalid.message();assert.equal(original.error,true);assert.doesNotMatch(original.text,/Connection interrupted/);
  await invalid.tick();assert.deepEqual(invalid.message(),original,'A successful poll must preserve HTTP and decode failures');
 }
 const decode=fixture();await decode.initialize();decode.window.amityInterface.projectStatus=()=>{throw new TypeError('Invalid activity status');};
 await decode.tick();assert.equal(decode.message().text,'Invalid activity status');
 decode.window.amityInterface.projectStatus=value=>value;await decode.tick();assert.equal(decode.message().text,'Invalid activity status');

 // Action errors retain their ownership, including the same fetch TypeError
 // which is recoverable only when it originated in background polling.
 for(const kind of ['http','transport']){
  const action=fixture();await action.initialize();action.fail('activity-editor/status');await action.tick();action.fail('activity-editor/activity',kind);
  await action.evaluate("run(async()=>{await request('activity-editor/activity',{request_id:requestId()});})({})");
  const original=action.message();assert.equal(original.error,true);await action.tick();assert.deepEqual(action.message(),original);
  assert.equal(action.calls.filter(call=>call.method==='POST').length,1,'Polling recovery must never replay an action');
  action.fail('activity-editor/status');await action.tick();assert.deepEqual(action.message(),original,'A later network interruption must not replace an action error');
 }
 const activity=fixture();await activity.initialize();activity.fail('activity-editor/status');await activity.tick();activity.status.activity_error='Activity could not start';
 await activity.tick();assert.deepEqual(activity.message(),{text:'Activity could not start',error:true});
 activity.status.activity_error='';await activity.tick();assert.equal(activity.message().text,'Activity could not start');

 // Closing a polling error keeps it closed while that failure continues.
 const close=ui=>ui.get('dismissMessage').listeners.click[0]();
 activity.status.activity_error='Activity could not start';await activity.tick();assert.equal(activity.message().error,true);
 close(activity);await activity.tick();assert.deepEqual(activity.message(),{text:'',error:false},'A closed activity error stays closed');
 const closed=fixture();await closed.initialize();
 for(const kind of ['transport','http']){
  closed.fail('activity-editor/status',kind);await closed.tick();const reported=closed.message();assert.equal(reported.error,true);
  close(closed);closed.fail('activity-editor/status',kind);await closed.tick();assert.deepEqual(closed.message(),{text:'',error:false},'A closed polling error stays closed');
  await closed.tick();closed.fail('activity-editor/status',kind);await closed.tick();assert.deepEqual(closed.message(),reported,'A failure after recovery is reported again');
  close(closed);await closed.tick();
 }

 for(const replacement of ["message('Saved.');","reportError(Error('New action failed'));","message('Reconnecting to the new address…');hostnameReconnect={};","message('Waiting for firmware…');firmwareUpdating=true;","message('Signed out.');token='';"]){
  const newer=fixture();await newer.initialize();newer.fail('activity-editor/status');await newer.tick();
  let finish;newer.faults.set('activity-editor/status',()=>new Promise(resolve=>{finish=resolve;}));await newer.tick();assert.ok(finish);
  newer.evaluate(replacement);const original=newer.message();finish(newer.response(newer.status));await flush();assert.deepEqual(newer.message(),original,'Late successful polls must preserve newer messages');
 }
 const lateFailure=fixture();await lateFailure.initialize();let reject;
 lateFailure.faults.set('activity-editor/status',()=>new Promise((_resolve,fail)=>{reject=fail;}));await lateFailure.tick();
 lateFailure.evaluate("message('Saved.');");reject(new TypeError('Failed to fetch'));await flush();assert.deepEqual(lateFailure.message(),{text:'Saved.',error:false},'Late failed polls must preserve newer messages too');

 const skipped=fixture();await skipped.initialize();skipped.fail('activity-editor/status');await skipped.tick();
 skipped.evaluate('polling=true;');const original=skipped.message();await skipped.tick();assert.deepEqual(skipped.message(),original,'A skipped poll is not successful recovery');
 assert.equal(skipped.calls.length,1);

 // Execute the real activity handler through both shipping scripts. The POST
 // has already admitted a change when a later read of its receipt is lost.
 const operationId='b'.repeat(32),operationRoute='operations/'+operationId;
 const operationFixture=async()=>{
  const ui=fixture({adapter:true});await ui.initialize();
  ui.values['activity-editor/activity']={operation_id:operationId,stage:'admitted',status:'admitted',message:''};
  ui.values[operationRoute]={operation_id:operationId,stage:'complete',status:'complete',message:''};
  ui.values['activity-editor/status'].current_activity=0;
  return ui;
 };
 const select=ui=>ui.evaluate('run(()=>startActivity(config.activities[0]))({})');
 const receiptCalls=ui=>ui.calls.filter(call=>call.route.startsWith('operations/'));
 const onePost=ui=>assert.equal(ui.calls.filter(call=>call.method==='POST').length,1,'An admitted activity must never be posted again');
 const resumed=await operationFixture();resumed.fail(operationRoute);
 const pending=select(resumed);await resumed.advance(250);
 assert.equal(resumed.evaluate('activityActionPending'),true);onePost(resumed);
 assert.equal(receiptCalls(resumed).length,1);assert.equal(resumed.message().error,false);
 resumed.fail(operationRoute);await resumed.advance(250);await resumed.advance(250);await pending;
 assert.equal(receiptCalls(resumed).length,3);assert.ok(receiptCalls(resumed).every(call=>call.route===operationRoute&&call.method==='GET'));
 assert.deepEqual(resumed.message(),{text:'',error:false});assert.equal(resumed.evaluate('activityActionPending'),false);
 assert.equal(resumed.evaluate('state.current_activity'),0);onePost(resumed);
 assert.ok(resumed.requestOptions.filter((_,index)=>resumed.calls[index].route.startsWith('operations/')).every(options=>options.signal instanceof AbortSignal));
 assert.ok(resumed.requestOptions.filter((_,index)=>!resumed.calls[index].route.startsWith('operations/')).every(options=>!Object.hasOwn(options,'signal')),'Ordinary callers retain their original HTTP options');
 const bodyInterrupted=await operationFixture();
 const interruptedBody=()=>new Response(new ReadableStream({start(controller){
  controller.enqueue(new TextEncoder().encode('{"operation_id":'));
  controller.error(new TypeError('Network stream interrupted'));
 }}),{status:200,headers:{'Content-Type':'application/json'}});
 bodyInterrupted.faults.set(operationRoute,interruptedBody);
 const bodyInterruptedAction=select(bodyInterrupted);await bodyInterrupted.advance(250);
 assert.equal(bodyInterrupted.evaluate('activityActionPending'),true);assert.equal(bodyInterrupted.message().error,false);
 await bodyInterrupted.advance(250);await bodyInterruptedAction;
 assert.equal(receiptCalls(bodyInterrupted).length,2);onePost(bodyInterrupted);
 assert.deepEqual(bodyInterrupted.message(),{text:'',error:false});
 // The adapter reads transport bodies before projecting status/config. A
 // failed body read is recoverable; a transformation's TypeError is not.
 const statusStream=await operationFixture();statusStream.faults.set('activity-editor/status',interruptedBody);
 await statusStream.tick();assert.equal(statusStream.message().error,true);assert.match(statusStream.message().text,/Connection interrupted/);
 await statusStream.tick();assert.deepEqual(statusStream.message(),{text:'',error:false});
 const configStream=await operationFixture();configStream.faults.set('activity-editor',interruptedBody);
 assert.equal(await configStream.evaluate("readActivities().catch(error=>transportErrors.has(error))"),true);
 const transformation=await operationFixture();const validStatus=transformation.values['activity-editor/status'];transformation.values['activity-editor/status']=null;
 await transformation.tick();const transformationError=transformation.message();
 assert.equal(transformationError.error,true);assert.doesNotMatch(transformationError.text,/Connection interrupted/);
 transformation.values['activity-editor/status']=validStatus;await transformation.tick();assert.deepEqual(transformation.message(),transformationError);

 // Many immediate failures consume the original 40-second budget; neither
 // retry nor an outstanding request can restart that budget or run forever.
 const exhausted=await operationFixture();
 const unavailable=()=>{exhausted.faults.set(operationRoute,unavailable);throw new TypeError('Failed to fetch');};
 exhausted.faults.set(operationRoute,unavailable);const exhaustedAction=select(exhausted);
 await exhausted.advance(40000);await exhaustedAction;onePost(exhausted);
 assert.equal(exhausted.clock(),40000);assert.equal(receiptCalls(exhausted).length,159);
 assert.match(exhausted.message().text,/still applying the change/);assert.equal(exhausted.message().error,true);
 const exhaustedCount=exhausted.calls.length;await exhausted.advance(60000);assert.equal(exhausted.calls.length,exhaustedCount);
 const blocked=await operationFixture();blocked.fail(operationRoute);let pendingSignal;
 const blockedAction=select(blocked);await blocked.advance(250);
 blocked.faults.set(operationRoute,options=>new Promise((_resolve,reject)=>{
  pendingSignal=options.signal;pendingSignal.addEventListener('abort',()=>reject(new DOMException('Timed out','AbortError')));
 }));
 await blocked.advance(39749);assert.ok(pendingSignal&&!pendingSignal.aborted);
 assert.equal(blocked.evaluate('activityActionPending'),true);
 await blocked.advance(1);await blockedAction;
 assert.equal(pendingSignal.aborted,true);assert.equal(blocked.clock(),40000);
 assert.equal(receiptCalls(blocked).length,2);assert.equal(blocked.timers.size,0);onePost(blocked);
 assert.match(blocked.message().text,/still applying the change/);
 const blockedBody=await operationFixture();let bodySignal,bodyRead=false;
 blockedBody.faults.set(operationRoute,options=>{
  bodySignal=options.signal;
  return new Response(new ReadableStream({start(controller){
   controller.enqueue(new TextEncoder().encode('{"operation_id":'));bodyRead=true;
   bodySignal.addEventListener('abort',()=>controller.error(new DOMException('Timed out','AbortError')));
  }}),{status:200});
 });
 const blockedBodyAction=select(blockedBody);await blockedBody.advance(39999);
 assert.ok(bodyRead&&bodySignal&&!bodySignal.aborted);assert.equal(blockedBody.evaluate('activityActionPending'),true);
 await blockedBody.advance(1);await blockedBodyAction;
 assert.equal(bodySignal.aborted,true);assert.equal(receiptCalls(blockedBody).length,1);onePost(blockedBody);
 assert.equal(blockedBody.timers.size,0);assert.match(blockedBody.message().text,/still applying the change/);

 // Only branded fetch errors recover. HTTP/auth, malformed JSON, foreign
 // aborts and explicit terminal failures keep their original meanings.
 for(const kind of ['http','json','json-type']){
  const invalid=await operationFixture();invalid.fail(operationRoute,kind);const action=select(invalid);
  await invalid.advance(250);await action;onePost(invalid);assert.equal(receiptCalls(invalid).length,1);
  const original=invalid.message();assert.equal(original.error,true);assert.doesNotMatch(original.text,/still applying|Connection interrupted/);
  await invalid.tick();assert.deepEqual(invalid.message(),original);
 }
 for(const kind of ['malformed','used','locked']){
  const invalid=await operationFixture();
  if(kind==='malformed')invalid.faults.set(operationRoute,()=>new Response('{"operation_id":',{status:200}));
  else if(kind==='used')invalid.faults.set(operationRoute,async()=>{const reply=invalid.response(invalid.values[operationRoute]);await reply.text();return reply;});
  else invalid.faults.set(operationRoute,()=>{const reply=invalid.response(invalid.values[operationRoute]);reply.body.getReader();return reply;});
  const action=select(invalid);await invalid.advance(250);await action;
  assert.equal(receiptCalls(invalid).length,1);onePost(invalid);assert.equal(invalid.message().error,true);
  assert.doesNotMatch(invalid.message().text,/still applying|Connection interrupted/);
 }
 const cancelled=await operationFixture();cancelled.faults.set(operationRoute,()=>({ok:true,status:200,json:async()=>{throw new DOMException('Unrelated cancellation','AbortError');}}));
 const cancelledAction=select(cancelled);await cancelled.advance(250);await cancelledAction;
 assert.equal(cancelled.message().text,'Unrelated cancellation');assert.equal(receiptCalls(cancelled).length,1);onePost(cancelled);
 const signedOut=await operationFixture();signedOut.faults.set(operationRoute,()=>signedOut.response({error:'Login required'},401));
 const signedOutAction=select(signedOut);await signedOut.advance(250);await signedOutAction;
 assert.equal(signedOut.evaluate('token'),'');assert.equal(signedOut.get('login').hidden,false);
 assert.equal(receiptCalls(signedOut).length,1);onePost(signedOut);assert.equal(signedOut.timers.size,0);
 for(const stage of ['failed','rejected','cancelled']){
  const refused=await operationFixture();refused.values[operationRoute]={operation_id:operationId,stage,status:stage,message:'The receiver refused the change.'};
  const action=select(refused);await refused.advance(250);await action;
  assert.equal(refused.message().text,'The receiver refused the change.');assert.equal(receiptCalls(refused).length,1);onePost(refused);
 }
 for(const terminal of [null,{},[],{operation_id:operationId,stage:'unknown'},{operation_id:'c'.repeat(32),stage:'complete'},
  {operation_id:operationId,stage:'complete',status:'failed'}]){
  const invalid=await operationFixture();invalid.values[operationRoute]=terminal;const action=select(invalid);
  await invalid.advance(250);await action;onePost(invalid);assert.equal(receiptCalls(invalid).length,1);
  assert.match(invalid.message().text,/could not confirm the change/);assert.equal(invalid.message().error,true);
 }
 const lostPost=await operationFixture();lostPost.fail('activity-editor/activity');const lostPostAction=select(lostPost);
 await flush();await lostPostAction;onePost(lostPost);assert.equal(receiptCalls(lostPost).length,0);
 const uncertain=lostPost.message();assert.equal(uncertain.error,true);await lostPost.tick();assert.deepEqual(lostPost.message(),uncertain,'A lost mutation response remains an action error');

 // Diagnostics read other Amity devices' Wi-Fi signals only while visible.
 const signals=fixture();await signals.initialize();Object.assign(signals.window.amityInterface,{enabled:true,deviceNames:()=>[]});signals.get('advanced').hidden=true;
 Object.assign(signals.status,{version:'1.0',wifi_rssi:-50,wifi_channel:6,wifi_ssid:'Home'});
 signals.values.system={membership:{peers:[{octopus_id:'1'.repeat(32),enrolled:true,hostname:'den',wifi_rssi:-72,wifi_channel:1},
  {octopus_id:'2'.repeat(32),enrolled:true,hostname:'kitchen'},{octopus_id:'3'.repeat(32),enrolled:false,hostname:'pending'}]}};
 await signals.tick();assert.ok(!signals.calls.some(call=>call.route==='system'),'Hidden diagnostics must not read other devices');
 const rows=()=>signals.get('diagnostics').children.map(child=>child.className==='diagnostic-fields'?child.children.map(cell=>cell.textContent):child.textContent);
 assert.deepEqual(rows().filter((_,index)=>index%2===0),['Firmware ','Wi-Fi ','Remote ']);
 signals.get('advanced').hidden=false;await signals.tick();
 assert.deepEqual(rows().slice(0,8),['Firmware ','1.0','Wi-Fi ',['Home',' · ','RSSI -50 dBm',' · ','channel 6'],'den Wi-Fi ',['','','RSSI -72 dBm',' · ','channel 1'],'kitchen Wi-Fi ','unavailable']);
 const peerRssi=signals.get('diagnostics').children[5].children[2];
 signals.values.system.membership.peers[0].wifi_rssi=-58;await signals.tick();assert.deepEqual(rows()[5],['','','RSSI -58 dBm',' · ','channel 1']);
 assert.equal(signals.get('diagnostics').children[5].children[2],peerRssi,'A changed value updates its existing cell');
 assert.equal(rows()[9],'Not paired');
 signals.values.remotes={max_remotes:2,remotes:[{address:'F0:1D:BC:12:34:56',connected:true,rssi:-61,name:'Siri Remote, Gen 3',battery:80,charging:null}]};await signals.tick();
 assert.deepEqual(rows()[9],['Siri Remote, Gen 3',' · ','RSSI -61 dBm',' · ','80% battery'],'A connected remote shows its name, signal and battery');
 signals.values.remotes.remotes[0].rssi=null;await signals.tick();assert.deepEqual(rows()[9],['Siri Remote, Gen 3',' · ','','','80% battery']);
 signals.fail('system');await signals.tick();assert.deepEqual(rows().filter((_,index)=>index%2===0),['Firmware ','Wi-Fi ','Remote ']);
 assert.deepEqual(signals.message(),{text:'',error:false},'A diagnostics read failure is not a polling failure');
 // A reply belongs to the session that sent the request. Once that session has
 // ended, it neither replaces what the page says nor leads to more requests.
 const reset='Factory reset started. Add the device to your home again using its original Matter code.';
 const refusal=status=>ui=>ui.response(status===401?{error:'Login required'}:{error:'Factory reset is pending. Restarting.'},status);
 const settled=ui=>ui.response(ui.status);
 for(const [id,event,route,text] of [['reboot','click','reboot','Restarting Amity.'],['changePassword','submit','password','Password changed.'],['factoryReset','click','factory-reset',reset]]){
  for(const reply of [settled,refusal(401),refusal(503)]){
   const ending=fixture();await ending.initialize();ending.values[route]={ok:true};
   let answer;ending.faults.set('activity-editor/status',()=>new Promise(resolve=>{answer=resolve;}));await ending.tick();
   await ending.get(id).listeners[event][0]({preventDefault(){}});assert.deepEqual(ending.message(),{text,error:false});
   const sent=ending.calls.length;answer(reply(ending));await flush();
   assert.deepEqual(ending.message(),{text,error:false},'A late reply must not replace: '+text);
   assert.equal(ending.get('login').hidden,id==='factoryReset');
   assert.equal(ending.calls.length,sent,'An ended session sends no more requests');
  }
 }
 // The poll can also be refused before the page has read the reply that ends
 // the session. The login form it asks for then arrives after that reply.
 const crossed=fixture();await crossed.initialize();let accepted,described;
 crossed.faults.set('password',()=>new Promise(resolve=>{accepted=resolve;}));crossed.faults.set('setup',()=>new Promise(resolve=>{described=resolve;}));
 crossed.faults.set('activity-editor/status',()=>refusal(401)(crossed));
 const changing=crossed.get('changePassword').listeners.submit[0]({preventDefault(){}});await crossed.tick();assert.ok(described);
 accepted(crossed.response({ok:true}));await changing;described(crossed.response(crossed.values.setup));await flush();
 assert.deepEqual(crossed.message(),{text:'Password changed.',error:false});assert.equal(crossed.get('login').hidden,false);
 // Nor does it end the session that has begun since. Its own refusal does.
 const again=fixture();await again.initialize();let old;
 again.faults.set('activity-editor/status',()=>new Promise(resolve=>{old=resolve;}));await again.tick();
 again.evaluate("showLogin();token='next';$('login').hidden=true;$('admin').hidden=false;message('Saved.');");
 old(refusal(401)(again));await flush();
 assert.equal(again.evaluate('token'),'next');assert.equal(again.get('admin').hidden,false);assert.deepEqual(again.message(),{text:'Saved.',error:false});
 again.faults.set('activity-editor/status',()=>refusal(401)(again));await again.tick();
 assert.equal(again.evaluate('token'),'');assert.equal(again.get('login').hidden,false);assert.deepEqual(again.message(),{text:'',error:false});

 // A lost connection and a file that is not a backup are explained in plain
 // words, not in the browser's own.
 const unreachable='Amity could not be reached. Check its power and Wi-Fi connection.';
 const offline=fixture();await offline.initialize();offline.fail('reboot');await offline.get('reboot').listeners.click[0]({});
 assert.deepEqual(offline.message(),{text:unreachable,error:true});
 const cutOff=fixture();await cutOff.initialize();cutOff.faults.set('logs',()=>new Response(interruptedBody().body,{status:200}));
 await cutOff.get('logs').listeners.click[0]({});assert.deepEqual(cutOff.message(),{text:unreachable,error:true});
 for(const [reply,text] of [[()=>{throw new TypeError('Failed to fetch');},unreachable+' Reload to try again.'],
  [()=>new Response('{"error":"Out of memory"}',{status:503}),'Out of memory. Reload to try again.']]){
  const opening=fixture({faults:[['setup',reply]]});await flush();assert.deepEqual(opening.message(),{text,error:true});
 }
 for(const contents of ['hello, not json','','null','[]','{"name":"another program"}']){
  const wrong=fixture();await wrong.initialize();const target={files:[new Blob([contents])],value:'chosen'};
  await wrong.get('restore').listeners.change[0]({target});
  assert.deepEqual(wrong.message(),{text:'This file is not an Amity backup.',error:true},contents);
  assert.deepEqual(wrong.confirmed,[],'Only an Amity backup may ask to replace the saved configuration');
  assert.deepEqual(wrong.calls,[]);assert.equal(target.value,'');
 }
 console.log('PASS shipped polling recovery UI:full-cycle recovery; bounded same-receipt GET recovery with cancelled timeout and no POST replay; HTTP/auth/schema/terminal errors and message ownership');
})().catch(error=>{console.error(error);process.exitCode=1;});
