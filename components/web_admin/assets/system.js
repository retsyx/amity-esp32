'use strict';
// Activity editor documents carry scoped equipment identities and revisions
// privately; only friendly attachment locations enter the controls.
window.amityInterface=(()=>{
 let enabled=false,offered=[],entered=[],choices=[],componentOwners=[],componentDialogUpdate=null,replaceUpdate=null,componentPending=false,configuration=null,system=null,updates=null,openDialog=null,originalSelections=new Map();
 const roles=['display','source','audio','switch'];
 const identifier=()=>crypto.randomUUID().replaceAll('-','');
 const baseAttachment=c=>[c.title,c.location].filter(Boolean).join(' · ');
 const attachment=(c,available=choices)=>{
  const base=baseAttachment(c),side=c.qualified_name?.side;
  return side&&available.some(other=>other.value!==c.value&&baseAttachment(other)===base&&other.qualified_name?.side&&other.qualified_name.side!==side)?base+' · '+(side==='back'?'Source':'Display'):base;
 };
 function choiceFor(role,value){return choices.find(c=>(c.roles||[]).includes(role)&&c.value===value);}
 function visible(role,value){if(!value)return '';const c=choiceFor(role,value);return c?attachment(c):value;}
 function selections(document){return new Map((document.activities||[]).filter(a=>a.activity_id).map(a=>[a.activity_id,Object.fromEntries(roles.map(role=>{const value=role==='switch'?a.switch?.device:a[role];return [role,{value,visible:visible(role,value)}];}))]));}
 // Equipment added by hand is a choice on this page only. Saving an activity
 // that uses it is what saves it.
 function withEntered(offered){
  const roles=c=>[...new Set([...(c.roles||[]),...(entered.find(e=>e.value===c.value)?.roles||[])])];
  return [...offered.map(c=>({...c,roles:roles(c)})),...entered.filter(e=>!offered.some(c=>c.value===e.value))];
 }
 function updateChoices(document){
  if(Array.isArray(document.device_choices)){
   const previous=choices;offered=document.device_choices;choices=withEntered(offered);
   if(typeof relabelActivityEquipment==='function'&&previous.some(old=>choices.some(next=>next.value===old.value&&attachment(next)!==attachment(old,previous)))){
    relabelActivityEquipment((role,value,id)=>{
     const saved=originalSelections.get(id)?.[role];let selector;
     if(saved&&value===saved.visible)selector=saved.value;
     else {const matches=previous.filter(c=>c.roles.includes(role)&&(attachment(c,previous)===value||c.value===value));if(matches.length===1)selector=matches[0].value;}
     return selector&&choiceFor(role,selector)?visible(role,selector):value;
    });
    for(const current of originalSelections.values())for(const role of roles)if(choiceFor(role,current[role].value))current[role].visible=visible(role,current[role].value);
   }
  }
  if(Array.isArray(document.component_owners))componentOwners=document.component_owners;
  componentDialogUpdate?.();
 }
 // The role tells the activity editor which field to return to.
 function notListed(role){return Object.assign(Error('Choose '+role+' from the device list, including its location.'),{role});}
 function reference(role,value,previous){
  if(!value)return '';
  // Equal display text can represent different CEC sides. An unchanged field
  // keeps its saved selector; a new ambiguous choice still needs resolution.
  if(previous&&value===previous.visible){const retained=choiceFor(role,previous.value);if(retained)return retained.value;throw notListed(role);}
  const matches=choices.filter(c=>(c.roles||[]).includes(role)&&(attachment(c)===value||c.value===value));
  if(matches.length===1)return matches[0].value;
  const titles=choices.filter(c=>(c.roles||[]).includes(role)&&c.title===value);
  if(titles.length===1)return titles[0].value;
  throw notListed(role);
 }
 // The selectors that an activity's equipment is saved as.
 function equipment(a){
  const previous=originalSelections.get(a.activity_id);
  return Object.fromEntries(roles.map(role=>[role,reference(role,role==='switch'?a.switch?.device:a[role],previous?.[role])]));
 }
 function project(document){
  if(document.version!==1||!Array.isArray(document.device_choices))throw Error('Amity returned an invalid activity document. Reload before continuing.');
  enabled=true;updateChoices(document);
  const next=selections(document);
  for(const [id,current] of next){const previous=originalSelections.get(id);if(previous&&roles.some(role=>previous[role].visible===current[role].visible&&previous[role].value!==current[role].value))throw Error('Activities changed in another session. Reload the page before continuing.');}
  originalSelections=next;
  const result=structuredClone(document);
  result.activities=(result.activities||[]).map(a=>{for(const role of roles){if(role==='switch'){if(a.switch)a.switch.device=visible(role,a.switch.device);}else a[role]=visible(role,a[role]);}return a;});
  return result;
 }
 function submit(document){
  return {version:1,request_id:identifier(),expected_config_revision:document.expected_config_revision,expected_presentation_revision:document.expected_presentation_revision,
   activities:(document.activities||[]).map(a=>{let used;try{used=equipment(a);}catch(error){throw Error(a.name+': '+error.message);}const row={name:a.name,display:used.display,source:used.source,audio:used.audio};if(a.activity_id)row.activity_id=a.activity_id;if(a.switch)row.switch={device:used.switch,input:a.switch.input};return row;})};
 }
 function projectStatus(value){
  updateChoices(value);
  value.state_revision=value.expected_state_revision;value.boot_id=value.expected_boot_id;
  value.devices=(value.devices||[]).map(d=>{const c=choices.find(c=>c.value===d.name),title=d.title||c?.title||d.name,location=d.location||c?.location||'';return {...d,title,location,port:c?.qualified_name,name:c?attachment(c):[title,location].filter(Boolean).join(' · ')};});
  return value;
 }
 // A completed save makes its submitted selectors the reference for later edits.
 function accept(result,activities=[]){if(result.stage==='applied'||result.saved===true)originalSelections=selections({activities});}
 async function wait(result){
  if(result.warning)message(result.warning,true);
  if(!result.operation_id||!['admitted','preparing','executing','configuring','activating','stopping'].includes(result.stage))return result;
  const deadline=performance.now()+40000;
  for(let n=0;n<160;n++){
   await new Promise(resolve=>setTimeout(resolve,Math.min(250,Math.max(0,deadline-performance.now()))));
   const remaining=deadline-performance.now();if(remaining<=0)break;
   const controller=new AbortController();let expired=false,next;
   const timer=setTimeout(()=>{expired=true;controller.abort();},remaining);
   try{
    next=await request('operations/'+result.operation_id,undefined,false,controller.signal);
    if(performance.now()>=deadline)break;
   }catch(error){
    if(expired&&controller.signal.aborted&&error.name==='AbortError')break;
    // Admission already succeeded. Resume this read without replaying the
    // mutation, and retain the original deadline across network changes.
    if(!transportErrors.has(error))throw error;
    if(performance.now()>=deadline)break;
    continue;
   }finally{clearTimeout(timer);}
   if(!next||typeof next!=='object'||next.operation_id!==result.operation_id||('status' in next&&next.status!==next.stage))throw Error('Amity could not confirm the change. Check its status before trying again.');
   if(['failed','rejected','cancelled'].includes(next.stage))throw Error(next.message||'The operation could not complete.');
   if(['complete','applied'].includes(next.stage)){if(next.warning)message(next.warning,true);return next;}
   if(!['admitted','preparing','executing','configuring','activating','stopping'].includes(next.stage))throw Error('Amity could not confirm the change. Check its status before trying again.');
  }
  throw Error('Amity is still applying the change. Check its status before trying again.');
 }
 // Unsaved activities that outlive the session still need the equipment that they name.
 function close(keepChoices=false){enabled=false;configuration=null;system=null;if(!keepChoices){offered=[];entered=[];choices=[];}componentOwners=[];originalSelections.clear();openDialog?.close();openDialog?.remove();openDialog=null;componentDialogUpdate=null;replaceUpdate=null;componentPending=false;}
 function dialog(title){
  openDialog?.close();openDialog?.remove();const d=document.createElement('dialog');openDialog=d;const heading=document.createElement('h3');heading.id='dialogTitle';heading.textContent=title;d.setAttribute('aria-labelledby',heading.id);d.append(heading);document.body.append(d);d.showModal();d.addEventListener('close',()=>{if(openDialog===d)openDialog=null;d.remove();});return d;
 }
 function text(value){const p=document.createElement('p');p.textContent=value;return p;}
 function field(title,value=''){const l=document.createElement('label');l.textContent=title;const input=document.createElement('input');input.value=value;l.append(input);return {label:l,input};}
 // Equipment is found by the exact name it reports, which can have spaces around
 // it. Spaces typed around any other name are not part of it.
 function equipmentName(text){return choices.some(c=>c.qualified_name?.osd_name===text)?text:text.trim();}
 function addComponent(role,osdName,selected){
  if(!enabled||!roles.includes(role)||componentPending)return;
  const matching=choices.filter(c=>(c.roles||[]).includes(role)&&(attachment(c)===osdName||c.value===osdName));
  if(matching.length===1)osdName=matching[0].qualified_name?.osd_name||matching[0].title;
  const d=dialog('Add component');d.id='componentEditor';
  cancelOnBackdrop(d,()=>{if(!componentPending)d.close();});
  const form=document.createElement('form'),fields=document.createElement('div'),actions=document.createElement('div');fields.className='fields';actions.className='actions';
  const selectField=(title,id)=>{const label=document.createElement('label'),input=document.createElement('select');label.textContent=title;input.id=id;label.append(input);fields.append(label);return {label,input};};
  const owner=selectField('Amity','componentOwner'),adapter=selectField('Adapter','componentAdapter'),side=selectField('Side','componentSide'),name=field('OSD name',equipmentName(osdName));
  name.input.id='componentOsdName';name.input.required=true;name.input.maxLength=14;name.input.autocomplete='off';fields.append(name.label);
  for(const [value,title] of [['back','Source'],['front','Display']]){const option=document.createElement('option');option.value=value;option.textContent=title;side.input.append(option);}side.input.value=role==='source'?'back':'front';
  const fill=(select,values,value)=>{if(values.length!==select.options.length||values.some(([id,title],n)=>select.options[n].value!==id||select.options[n].textContent!==title)){select.replaceChildren();for(const [id,title] of values){const option=document.createElement('option');option.value=id;option.textContent=title;select.append(option);}}if(values.some(([id])=>id===value))select.value=value;};
  const update=()=>{
   if(componentPending||!d.open)return;
   const before=owner.input.value;fill(owner.input,componentOwners.map(o=>[o.octopus_id,o.name]),before);owner.label.hidden=componentOwners.length===1;
   const current=componentOwners.find(o=>o.octopus_id===owner.input.value),capacity=current?.supported_tentacles||0;
   fill(adapter.input,Array.from({length:capacity},(_,n)=>[String(n),String(n+1)]),adapter.input.value);
   add.disabled=!current||!capacity;
  };
  const cancel=button('Cancel',()=>d.close());cancel.type='button';cancel.className='quiet';
  const add=document.createElement('button');add.type='submit';add.textContent='Add';add.className='primary';actions.append(cancel,add);
  form.append(fields,actions);d.append(form);componentDialogUpdate=update;
  owner.input.addEventListener('change',update);
  name.input.addEventListener('input',()=>{dismissError(d);name.input.setCustomValidity('');});
  d.addEventListener('cancel',e=>{if(componentPending)e.preventDefault();});
  d.addEventListener('close',()=>{if(componentDialogUpdate===update)componentDialogUpdate=null;});
  form.addEventListener('submit',async e=>{
   e.preventDefault();if(componentPending)return;dismissError(d);
   name.input.value=equipmentName(name.input.value);
   if(!name.input.value.trim()||new TextEncoder().encode(name.input.value).length>14||/[\x00-\x1f\x7f]/.test(name.input.value)){message('Enter an OSD name of 1–14 bytes with no control characters.',true);return;}
   const chosen={octopus_id:owner.input.value,tentacle_id:Number(adapter.input.value),osd_name:name.input.value,side:side.input.value,role};
   componentPending=true;updateActivityButtons();form.querySelectorAll('input,select,button').forEach(c=>c.disabled=true);
   try{
    const choice=await request('activity-editor/components',chosen),before=entered.find(c=>c.value===choice.value);
    if(!d.isConnected)return;
    entered=[...entered.filter(c=>c!==before),{...choice,roles:[...new Set([...choice.roles,...(before?.roles||[])])]}];
    updateChoices({device_choices:offered});
    selected(visible(role,choice.value));renderDeviceNames();d.close();
   }catch(e){if(!e.silent&&d.open)message(e.message,true);}
   finally{componentPending=false;updateActivityButtons();if(d.open){form.querySelectorAll('input,select,button').forEach(c=>c.disabled=false);update();}}
  });
  update();name.input.focus();
 }
 async function mutation(path,data){return request(''+path,{request_id:identifier(),...data});}
 async function completed(path,data){return wait(await mutation(path,data));}
 function boardName(board,snapshot=system){
  if(!board)return 'Name unavailable';
  if(board.octopus_id===snapshot?.octopus_id)return snapshot.hostname||'Name unavailable';
  return snapshot?.named_devices?.find(device=>device.octopus_id===board.octopus_id)?.hostname||snapshot?.membership?.peers?.find(peer=>peer.octopus_id===board.octopus_id)?.hostname||'Name unavailable';
 }
 // The status sits directly below the name; the actions are beside both.
 function deviceHeader(row,title,status){
  const header=document.createElement('div'),about=document.createElement('div'),heading=document.createElement('h3'),state=text(status),actions=document.createElement('div');
  header.className='amity-device-header';about.className='amity-device-title';actions.className='amity-device-actions';heading.textContent=title;
  state.className=status==='Not responding'?'amity-device-status not-responding':'amity-device-status';
  about.append(heading,state);header.append(about,actions);row.append(header);return actions;
 }
 // An added Amity that runs other firmware is updated before it is ready.
 function updateStatus(id){
  const peer=system?.membership?.peers?.find(p=>p.octopus_id===id);if(peer?.ready||!peer?.management_ready)return '';
  const listed=targets=>targets?.find(target=>target.octopus_id===id),job=listed(updates?.targets),paused=listed(updates?.automatic_failures);
  // Amity may still repeat an update that failed; the second list says so.
  const target=job&&job.phase!=='failed'?job:paused||job;
  return target?firmwareTargetText(target,updates.image_bytes):'Updating firmware automatically';
 }
 async function refresh(){
  if(!enabled||!token)return;
  [configuration,system]=await Promise.all([request('config'),request('system')]);
  updates=(system.membership?.peers||[]).some(peer=>peer.management_ready)?await request('updates/cohort').catch(()=>null):null;
  const rows=[];
  const original=configuration.controller_octopus_id||system.octopus_id;
  const localName=system.hostname||'Name unavailable',localRow=document.createElement('article'),localActions=deviceHeader(localRow,localName,'This device');
  localRow.dataset.octopusId=system.octopus_id;localActions.append(button('Settings',()=>deviceSettings({octopus_id:system.octopus_id}),'Settings for '+localName));
  rows.push(localRow);
  const boards=[...(configuration.octopuses||[])];
  for(const peer of system.membership?.peers||[])if((peer.enrolled||peer.provisional)&&!boards.some(board=>board.octopus_id===peer.octopus_id))boards.push({octopus_id:peer.octopus_id});
  for(const known of system.named_devices||[])if(!boards.some(board=>board.octopus_id===known.octopus_id))boards.push({octopus_id:known.octopus_id});
  for(const board of boards){
   if(board.octopus_id===original)continue;
   const peer=system.membership?.peers?.find(p=>p.octopus_id===board.octopus_id),name=boardName(board),row=document.createElement('article');
   const actions=deviceHeader(row,name,peer?.ready?'Connected':updateStatus(board.octopus_id)||(peer?.enrolled?'Not responding':'Not added'));
   row.dataset.octopusId=board.octopus_id;actions.append(Object.assign(button('Remove',()=>remove(board),'Remove '+name),{className:'primary danger'}),button('Replace',()=>replace(board),'Replace '+name),button('Settings',()=>deviceSettings(board),'Settings for '+name));
   rows.push(row);
  }
  replaceChanged($('managedAmityList'),...rows);
  replaceUpdate?.();
 }
 function physicalAddress(value){
  value=value.trim().toUpperCase();if(!value)return '1.0.0.0';
  if(!/^[0-9A-F](\.[0-9A-F]){3}$/.test(value)||value==='F.F.F.F')return null;
  let zero=false;for(const digit of value.split('.')){if(digit==='0')zero=true;else if(zero)return null;}return value;
 }
 async function deviceSettings(board){
  const name=boardName(board),d=dialog(name+' settings'),status=text('Reading settings…'),addressesTitle=document.createElement('div'),rows=document.createElement('div'),hostname=field('Hostname',name==='Name unavailable'?'':name);
  d.classList.add('adapter-settings');status.setAttribute('role','status');status.setAttribute('aria-live','polite');
  addressesTitle.id='adapterAddressesTitle';addressesTitle.className='adapter-addresses-title';addressesTitle.textContent='Adapter physical addresses';
  hostname.input.maxLength=32;hostname.input.required=true;hostname.input.pattern='[A-Za-z0-9]([A-Za-z0-9-]{0,30}[A-Za-z0-9])?';hostname.input.autocomplete='off';hostname.input.spellcheck=false;hostname.input.dataset.hostname='';hostname.input.disabled=true;
  hostname.input.addEventListener('input',()=>hostname.input.setCustomValidity(''));
  d.append(hostname.label,addressesTitle,rows,text('Leave adapter addresses blank to use 1.0.0.0.'),status);
  let snapshot=null,inputs=[],busy=false,loading=false,needsReview=false;
  const path='devices/'+board.octopus_id+'/settings';
  const save=button('Save',async()=>{
   if(busy||!snapshot)return;
   const nextHostname=hostname.input.value.trim().toLowerCase();
   hostname.input.setCustomValidity(/^[a-z0-9](?:[a-z0-9-]{0,30}[a-z0-9])?$/.test(nextHostname)?'':'Use 1–32 letters, digits or hyphens, without a leading or trailing hyphen.');
   if(!hostname.input.reportValidity())return;
   const renamed=nextHostname!==snapshot.hostname;
   const changes=[];
   for(const {input,row,editable} of inputs){
    if(!editable)continue;
    const address=physicalAddress(input.value);
    input.setCustomValidity(address===null?'Use a dotted hexadecimal address such as 2.0.0.0; zeros must follow all nonzero digits.':'');
    if(!input.reportValidity())return;
    if(address!==row.default_front_physical_address)changes.push({tentacle_id:row.tentacle_id,default_front_physical_address:address});
   }
   if(!changes.length&&!renamed){status.textContent='No settings changed.';return;}
   const endsSession=renamed&&board.octopus_id===system?.octopus_id;
   if(endsSession&&dirty&&!confirm(unsavedWarning()+'Rename this Amity?'))return;
   const reviewed=snapshot;let adaptersSaved=false,completed=false;
   dismissError(d);busy=true;save.disabled=true;reload.disabled=true;hostname.input.disabled=true;inputs.forEach(({input})=>input.disabled=true);
   async function apply(data){
    let result=await request(path,{request_id:identifier(),expected_boot_id:reviewed.boot_id,...data});
    for(let n=0;result.stage==='admitted'&&n<80;n++){
     await new Promise(resolve=>setTimeout(resolve,250));if(!d.isConnected)return false;
     try{result=await request('operations/'+result.operation_id);}catch(error){error.settingsUncertain=true;throw error;}
    }
    if(!d.isConnected)return false;
    if(result.stage!=='applied'){
     const uncertain=result.stage==='unknown'||result.stage==='admitted';
     const error=Error(uncertain?'The save outcome is unknown. Refresh and check the saved values before trying again.':result.message||'Settings were not saved. Refresh and check the settings before trying again.');
     error.settingsResult=true;error.settingsUncertain=uncertain;throw error;
    }
    return true;
   }
   try{
    if(changes.length){
     status.textContent='Saving adapter addresses…';
     if(!await apply({expected_settings_revision:reviewed.settings_revision,changes}))return;
     adaptersSaved=true;
    }
    if(renamed){
     status.textContent='Saving hostname…';
     if(!await apply({expected_hostname_revision:reviewed.hostname_revision,hostname:nextHostname,changes:[]}))return;
    }
    completed=true;
    if(endsSession){dirty=false;startHostnameReconnect({hostname:nextHostname,bootId:reviewed.boot_id,deviceId:board.octopus_id});return;}
    if(await load(true))status.textContent='Settings saved.';
    if(renamed){await refresh().catch(reportError);await refreshActivityConfiguration().catch(reportError);}
   }catch(error){
    const uncertain=error.settingsUncertain||!error.settingsResult&&(!error.status||error.status>=500);
    needsReview=completed||adaptersSaved||uncertain;status.textContent='';
    throw Error(completed?'Settings saved. Refresh to read the latest values.':
     adaptersSaved?(uncertain?'Adapter addresses saved. The hostname save outcome is unknown. Refresh and check the saved values before trying again.':'Adapter addresses saved. Hostname was not saved. '+error.message+' Refresh before trying again.'):
     uncertain?'The save outcome is unknown. Reconnect, refresh and check the saved values before trying again.'+(renamed&&changes.length?' Hostname was not changed.':''):
     error.message+(renamed&&changes.length?' Hostname was not changed.':''));
   }
   finally{busy=false;reload.disabled=false;hostname.input.disabled=!snapshot||hostname.input.dataset.editable!=='true';save.disabled=needsReview||hostname.input.disabled;inputs.forEach(({input,editable})=>input.disabled=!editable);}
  });
  const reload=button('Refresh',()=>load()),cancel=button('Cancel',()=>d.close()),actions=document.createElement('div');save.disabled=true;save.className='primary';cancel.className='quiet';
  actions.className='actions';actions.append(reload,cancel,save);d.append(actions);
  cancelOnBackdrop(d,()=>d.close());
  async function load(afterSave=false){
   if(loading||(busy&&!afterSave))return;loading=true;reload.disabled=true;save.disabled=true;if(!afterSave)dismissError(d);
   try{
    let result;
    for(let n=0;n<24;n++){
     result=await request(path);if(!d.isConnected)return;
     if(result.status!=='reading')break;
     status.textContent='Reading settings…';await new Promise(resolve=>setTimeout(resolve,250));
    }
    snapshot=result.settings;needsReview=false;inputs=[];rows.replaceChildren();
    const fresh=result.status==='ready',named=!!snapshot?.hostname;
    hostname.input.value=snapshot?.hostname||name;hostname.input.disabled=!fresh||!named;hostname.input.dataset.editable=String(fresh&&named);hostname.input.setCustomValidity('');
    if(named)d.querySelector('h3').textContent=snapshot.hostname+' settings';
    status.textContent=fresh?'':result.status==='unsupported'?'Update this Amity to edit its settings.':result.status==='offline'?'This Amity is offline. Saved information is read only.':'Current settings are unavailable. Refresh after reconnecting the Amity.';
    if(snapshot?.adapters?.length){
     const table=document.createElement('table'),head=document.createElement('thead'),body=document.createElement('tbody'),headRow=document.createElement('tr');
     table.setAttribute('aria-labelledby','adapterAddressesTitle');
     for(const title of ['Adapter','Default','Detected Address','Selected Address']){const cell=document.createElement('th');cell.scope='col';cell.textContent=title;headRow.append(cell);}
     head.append(headRow);table.append(head,body);rows.append(table);
     for(const row of snapshot.adapters){
      const tr=document.createElement('tr'),adapter=document.createElement('th'),setting=document.createElement('td'),detected=document.createElement('td'),selected=document.createElement('td'),input=document.createElement('input'),editable=fresh&&named&&row.configured;
      tr.dataset.adapterId=String(row.tentacle_id);adapter.scope='row';adapter.textContent=String(row.tentacle_id+1);
      if(!row.configured){const note=document.createElement('small');note.textContent='Not configured';adapter.append(note);}
      input.value=row.default_front_physical_address;input.setAttribute('aria-label','Default address for adapter '+(row.tentacle_id+1));
      input.maxLength=7;input.placeholder='1.0.0.0';input.autocomplete='off';input.spellcheck=false;input.disabled=!editable;input.addEventListener('input',()=>input.setCustomValidity(''));
      detected.textContent=row.observed_front_physical_address||'—';selected.textContent=row.effective_front_physical_address||'—';
      setting.append(input);tr.append(adapter,setting,detected,selected);body.append(tr);inputs.push({input,row,editable});
     }
    }
    if(!inputs.length)rows.append(text('No adapter settings are available.'));
    save.disabled=hostname.input.disabled;
    return fresh;
   }catch(error){status.textContent='';throw error;}
   finally{loading=false;reload.disabled=false;}
  }
  await load();
 }
 async function remove(board){
  let review=null,name=boardName(board);
  const d=dialog('Remove '+name+'?'),warning=text(''),activities=document.createElement('ul'),status=text('Reading activities…');status.setAttribute('role','status');status.setAttribute('aria-live','polite');
  d.append(text('Removing this Amity deletes its saved equipment and settings. If it responds, it will also factory reset. If it does not respond, factory reset it using its physical button before adding it again.'),warning,activities,status);
  const close=button('Cancel',()=>d.close()),remove=button('Remove Amity',async()=>{
   if(remove.disabled||!review)return;remove.disabled=true;close.textContent='Close';let admitted=false;
   // Closing the dialog does not stop the removal, so its result can belong on the page.
   let reload='';
   const refreshLists=async()=>{await refresh().catch(reportError);if(await refreshActivityConfiguration().catch(reportError)===false)reload=' Activities changed. Reload the page before saving your edits.';};
   try{
    status.textContent='Removing '+name+'…';const started=await mutation('membership/remove',review);admitted=true;
    const result=await wait(started);
    if(result.stage!=='complete')throw Error('The removal did not complete.');
    const outcome=result.reset==='scheduled'?name+' removed. Factory reset accepted; it will restart and forget its Wi-Fi and settings.':result.reset==='not_needed'?name+' removed from this system.':name+' removed. '+(result.reset==='offline'?'It did not respond. ':'Factory reset was not confirmed. ')+'Hold its physical button for at least 10 seconds to factory reset it before adding it again.';
    status.textContent=outcome;remove.hidden=true;await refreshLists();
    if(!d.open)message(outcome+reload);
   }catch(error){
    // The session was ended by another action, which has said so on the page.
    if(error.silent&&noticeText.textContent)return;
    const unconfirmed=admitted||!error.status||error.status>=500;
    if(unconfirmed)await refreshLists();
    status.textContent='';
    message(unconfirmed?'Removal could not be confirmed. Refresh the device list. If this Amity was removed and reset was not confirmed, factory reset it using its physical button before adding it again.'+reload:error.message,true);
    // A rejected review must be reopened against fresh activities, revisions
    // and boot identity. Never replay the original destructive request.
    remove.hidden=true;
   }
  });remove.disabled=true;remove.className='primary danger';close.className='primary';
  const actions=document.createElement('div');actions.className='actions';actions.append(remove,close);d.className='remove-amity';d.append(actions);
  try{
   const [snapshot,current]=await Promise.all([request('config'),request('system')]);
   if(!d.isConnected||openDialog!==d)return;
   name=boardName(board,current);
   const peer=current.membership?.peers?.find(value=>value.octopus_id===board.octopus_id);
   if(board.octopus_id===(snapshot.controller_octopus_id||current.octopus_id))throw Error('This Amity cannot remove itself.');
   if(!(snapshot.octopuses||[]).some(value=>value.octopus_id===board.octopus_id)&&!peer?.enrolled&&!peer?.provisional&&!(current.named_devices||[]).some(value=>value.octopus_id===board.octopus_id))throw Error('This Amity is no longer in this system. Close and refresh the device list.');
   const affected=(snapshot.activities||[]).filter(activity=>equipmentOn(activity,board.octopus_id).length);
   for(const activity of affected){const item=document.createElement('li');item.textContent=activity.label||'Unnamed activity';activities.append(item);}
   activities.hidden=!affected.length;
   warning.textContent=affected.length?'The following activities will be deleted if you confirm removal:':'No saved activities reference this Amity.';
   review={octopus_id:board.octopus_id,confirm:true,expected_membership_revision:current.membership?.membership_revision,
    expected_target_boot_id:peer?.boot_id||null,expected_config_revision:snapshot.config_revision,
    expected_presentation_revision:snapshot.presentation_revision,affected_activity_ids:affected.map(activity=>activity.activity_id)};
   status.textContent='';remove.disabled=false;
  }catch(error){if(d.isConnected){status.textContent='';message(error.message,true);}}
 }
 // Replace opens Add for the Amity it replaces, with a note on where to connect
 // the new one, and continues with the added Amity once it is confirmed. The
 // same Amity can be added again after a factory reset. It keeps its entry.
 function add(options={}){
  const old=options.replacing?boardName(options.replacing):'',known=old&&old!=='Name unavailable';
  const d=dialog('Add Amity'),name=field('Name'),status=text('Searching for Amity devices…'),progress=text('');
  const selection=document.createElement('label'),select=document.createElement('select'),found=text('');selection.textContent='Amity device';selection.append(select);selection.hidden=true;
  name.input.required=true;name.input.maxLength=32;name.input.pattern='[A-Za-z0-9]((?:[A-Za-z0-9]|-){0,30}[A-Za-z0-9])?';name.input.title='Use 1–32 letters, digits or hyphens, beginning and ending with a letter or digit.';name.input.autocomplete='off';name.input.spellcheck=false;
  name.label.hidden=true;found.hidden=true;progress.hidden=true;
  if(options.note)d.append(text(options.note));
  d.append(text(`Hold the Reset button on the ${options.replacing?'Amity you are adding':'new Amity'} for 3 seconds. Keep it powered on and nearby.`),status,progress,found,selection,name.label);
  let scanId='',asked=0,away=false,lost=false,closed=false,timer=null,polling=false,candidates=[],selected='',adding=false,admitted=false,finished=false,ended=false,operationId=null,phase='scanning',updating=false,unfinished='';
  const live=()=>!closed&&openDialog===d&&d.isConnected;
  const again=()=>!!candidates.find(candidate=>candidate.token===selected)?.previous;
  const candidateLabel=candidate=>candidate.previous&&known?`${old} (${candidate.label})`:candidate.label;
  const fail=text=>{status.textContent='';progress.hidden=true;message(text,true);};
  const controls=()=>{
   const choose=phase==='found'&&!!selected&&!adding&&!ended;name.label.hidden=!selected||again()&&known;name.input.disabled=!choose||name.label.hidden;
   select.disabled=adding||ended;start.disabled=!choose;
  };
  const showCandidates=state=>{
   const next=Array.isArray(state.candidates)?state.candidates:[];
   if(JSON.stringify(next)!==JSON.stringify(candidates)){
    candidates=next;if(!candidates.some(candidate=>candidate.token===selected))selected='';
    select.replaceChildren();const empty=document.createElement('option');empty.value='';empty.textContent='Choose an Amity';select.append(empty);
    for(const candidate of candidates){const option=document.createElement('option');option.value=candidate.token;option.textContent=candidateLabel(candidate);select.append(option);}
   }
   if(phase==='found'&&candidates.length===1)selected=candidates[0].token;
   select.value=selected;selection.hidden=candidates.length<2;found.hidden=candidates.length!==1;setText(found,candidates.length===1?candidateLabel(candidates[0]):'');
  };
  const cancelSearch=async()=>{
   try{await mutation('membership/cancel',{scan_id:scanId});}
   catch(error){try{const state=await request('membership/admission');if(state.scan_id===scanId&&['connecting','finishing'].includes(state.phase))message('Adding Amity is still finishing. Check the Amity devices list shortly.');else if(state.scan_id===scanId&&state.phase==='complete')message('Amity was added. Check the Amity devices list.');}catch(ignored){}}
  };
  const search=async()=>{
   scanId=identifier();asked=Date.now();away=false;
   await request('membership/scan',{request_id:scanId,...(options.replacing?{previous_octopus_id:options.replacing.octopus_id}:{})});
   if(!live())await cancelSearch();
  };
  d.addEventListener('close',()=>{
   closed=true;if(timer!==null)clearTimeout(timer);
   if(!finished&&!admitted)void cancelSearch();
   else if(admitted&&!finished&&!ended)message(unfinished||'Adding Amity continues. Check the Amity devices list shortly.');
  });
  async function poll(){
   if(!live()||polling||ended)return;polling=true;const previous=asked;asked=Date.now();let answered=false;
   try{
    const state=await request('membership/admission');if(!live())return;answered=true;lost=false;
    if(operationId){
     const operation=await request('operations/'+operationId);if(!live())return;
     if(['failed','rejected','cancelled','unknown'].includes(operation.stage)){ended=true;adding=false;fail(operation.message||'The result could not be confirmed. Check the Amity devices list before trying again.');controls();return;}
     if(operation.stage==='complete'){
      const same=!!options.replacing&&state.candidate_id===options.replacing.octopus_id;
      finished=true;ended=true;await refresh();if(live()){d.close();message(same?`${boardName(options.replacing)} was added again. Its equipment and activities are unchanged. If you had set adapter addresses for it, enter them again in its settings.`:'Amity added.');if(options.added&&state.candidate_id&&!same)options.added(state.candidate_id);}return;
     }
    }
    if(state.scan_id!==scanId){ended=true;fail('The search changed. Check the Amity devices list before trying again.');controls();return;}
    phase=state.phase;
    showCandidates(state);
    // The search ends while nobody asks about it, for example while a phone is
    // locked. Once this page is in view again, it starts another one.
    if(state.phase==='cancelled'&&!admitted&&(away||=Date.now()-previous>5000)){controls();if(!adding&&!document.hidden)await search();return;}
    if(['failed','cancelled'].includes(state.phase)){ended=true;adding=false;fail(state.error||'The search ended. Close this window and try again.');controls();return;}
    // The device list also shows the update, so this window can be closed.
    const update=state.phase==='finishing'&&state.candidate_id?updateStatus(state.candidate_id):'';if(update)updating=true;
    setText(progress,update);progress.hidden=!update;
    // The server explains a join that takes long. It can still complete.
    unfinished=state.phase==='finishing'&&(state.error||updating&&'Amity was added. It will be ready once its firmware is updated.')||'';
    setText(status,unfinished||(state.phase==='found'?(again()?`This is ${known?old:'the same Amity'}. It keeps its ${known?'name, ':''}equipment and activities.`:candidates.length>1?'Choose the Amity you want to add, then give it a name.':candidates.length===1?'Give this Amity a name.':'No Amity was found. Close this window and try again.'):state.phase==='connecting'?'Connecting to Amity…':state.phase==='finishing'||state.phase==='complete'?'Finishing setup…':'Searching for Amity devices…'));

    controls();
   }catch(error){
    // A phone that locks can drop the question on its way. Ask once more.
    if(!answered&&!lost&&!admitted&&!error.status&&Date.now()-previous>5000){lost=true;return;}
    if(live()){ended=true;fail(error.message||'The search status is unavailable. Close this window and try again.');controls();}
   }
   finally{polling=false;if(live()&&!ended)timer=setTimeout(poll,400);}
  }
  select.addEventListener('change',()=>{selected=select.value;controls();if(selected&&!name.label.hidden)name.input.focus();});
  const start=button('Add',async()=>{
   if(adding||ended||phase!=='found'||!selected)return;
   const hostname=again()&&known?old:name.input.value.trim().toLowerCase();name.input.value=hostname;if(!name.input.reportValidity())return;
   adding=true;status.textContent='Connecting to Amity…';controls();
   try{
    const result=await mutation('membership/add',{scan_id:scanId,candidate_token:selected,name:hostname});admitted=true;operationId=result.operation_id;
    if(live()){closeButton.textContent='Close';status.textContent='Connecting to Amity…';if(timer!==null)clearTimeout(timer);void poll();}
   }catch(error){if(!live())throw error;adding=false;ended=!error.status||error.status>=500;fail(ended?'The result could not be confirmed. Check the Amity devices list before trying again.':error.message);controls();}
  });
  const closeButton=button('Cancel',()=>d.close()),actions=document.createElement('div');start.className='primary';closeButton.className='quiet';
  actions.className='actions';actions.append(closeButton,start);d.className='add-amity';d.append(actions);controls();
  void (async()=>{try{await search();await poll();}catch(error){if(live()){ended=true;fail(error.message);controls();}}})();
 }
 const sideName=side=>side==='back'?'Source':'Display';
 const portName=port=>`Adapter ${port.tentacle_id+1} · ${sideName(port.side)}`;
 // The saved names of an activity's equipment on one Amity.
 const equipmentOn=(activity,octopusId)=>['display','source','audio','switch_device'].map(role=>activity[role]).filter(name=>name?.octopus_id===octopusId);
 const samePort=(a,b)=>a.tentacle_id===b.tentacle_id&&a.side===b.side;
 const portOnly=n=>({consortium_id:n.consortium_id,octopus_id:n.octopus_id,tentacle_id:n.tentacle_id,side:n.side});
 const listNames=names=>names.length<2?names.join(''):names.slice(0,-1).join(', ')+' and '+names.at(-1);
 const node=(tag,className,value)=>{const e=document.createElement(tag);if(className)e.className=className;if(value!==undefined)e.textContent=value;return e;};
 // Replace asks what takes over the failed Amity's equipment: an Amity that's
 // already added, or a new one. With nothing else added it opens Add directly.
 // A full system has no room for a new one, only for the same one again.
 const supported=()=>system?.capabilities?.supported_octopuses||Infinity,full=()=>(system?.membership?.peers||[]).length+1>=supported();
 const noNewAmity=()=>`Up to ${supported()} Amity devices are supported, so a new one cannot be added.`;
 function replace(board){
  const candidates=(system?.membership?.peers||[]).filter(peer=>peer.enrolled&&peer.ready&&peer.octopus_id!==board.octopus_id);
  if(!candidates.length)return addReplacement(board);
  const old=boardName(board),d=dialog('Replace '+old),select=node('select'),existing=node('input'),fresh=node('input'),label=node('label'),about=node('span');d.className='replace-amity';
  select.setAttribute('aria-label','Added Amity');
  for(const peer of candidates){const option=node('option',null,boardName(peer));option.value=peer.octopus_id;select.append(option);}
  select.value=candidates[0].octopus_id;
  for(const radio of [existing,fresh]){radio.type='radio';radio.name='replace-with';radio.addEventListener('change',update);}
  existing.checked=true;existing.setAttribute('aria-label','An Amity that’s already added');fresh.setAttribute('aria-label',full()?'The same Amity':'A new Amity');
  const inline=node('div','choice-inline'),first=node('div'),second=node('div'),choices=node('div','replace-choices');
  inline.append(existing,select);first.append(inline);
  if(full())about.append(node('strong',null,'The same Amity'),node('small',null,`If you factory reset ${old}, leave it connected and add it again. ${noNewAmity()}`));
  else about.append(node('strong',null,'A new Amity'),node('small',null,`Unplug ${old} from HDMI and connect the new Amity in its place, using the same HDMI cables. Then add it. If you factory reset ${old}, leave it connected and add it again.`));
  label.append(fresh,about);second.append(label);choices.append(first,second);
  for(const type of ['focus','change'])select.addEventListener(type,()=>{existing.checked=true;fresh.checked=false;update();});
  const go=button('Replace',()=>existing.checked?review(board,select.value):addReplacement(board)),cancel=button('Cancel',()=>d.close()),actions=node('div','actions');
  go.className='primary';cancel.className='quiet';actions.append(cancel,go);
  function update(){first.className='replace-choice'+(existing.checked?' selected':'');second.className='replace-choice'+(fresh.checked?' selected':'');go.textContent=existing.checked?'Replace':'Add';}
  d.append(text(`Replace ${old} with:`),choices,actions);update();
 }
 function addReplacement(board){
  const old=boardName(board);
  const note=full()?`Factory reset ${old}, leave it connected and add it again. ${noNewAmity()}`:`Unplug ${old} from HDMI and connect the new Amity in its place, using the same HDMI cables. If you factory reset ${old}, leave it connected and add it again.`;
  add({replacing:board,note,added:id=>review(board,id)});
 }
 // Check where the replacement sees the failed Amity's equipment, then replace
 // it. Equipment is matched by name; the HDMI connection mappings the firmware
 // cross-checks are derived from the equipment rather than asked for.
 function review(board,replacementId){
  const old=boardName(board),d=dialog('Replace '+old),named=node('p','replacement'),strong=node('strong'),title=node('div','equipment-title'),list=node('div','equipment-list'),notes=node('div'),summary=node('div','summary'),check=node('label','check'),unplugged=node('input');
  d.className='replace-amity';list.setAttribute('role','table');list.setAttribute('aria-label','Equipment');
  named.append(node('span',null,'Replacement: '),strong);
  unplugged.type='checkbox';unplugged.addEventListener('change',()=>controls());check.append(unplugged,node('span',null,`${old} is unplugged from HDMI`));
  const overrides=new Map();let shown=null,busy=false,scanning=false,selects=[];
  const scan=button('Scan HDMI',async()=>{
   if(scanning)return;scanning=true;scan.textContent='Scanning…';controls();dismissError(d);
   try{
    const before=await request('activity-editor/status');await completed('activity-editor/discover',{});
    for(let n=0;n<120&&d.isConnected;n++){await new Promise(resolve=>setTimeout(resolve,500));const now=await request('activity-editor/status');if(now.discovery_generation!==before.discovery_generation&&!now.discovering)break;}
    await refresh();
   }catch(error){if(d.isConnected)message(error.message,true);}
   finally{scanning=false;scan.textContent='Scan HDMI';controls();}
  });
  title.append(node('h4',null,'Equipment'),scan);
  const back=button('Back',()=>replace(board)),cancel=button('Cancel',()=>d.close()),go=button('Replace',apply),actions=node('div','actions');
  back.className='back';cancel.className='quiet';go.className='primary';actions.append(back,cancel,go);
  d.append(named,title,list,notes,check,summary,actions);
  function plan(){
   const snapshot=configuration,current=system;if(!snapshot||!current)return null;
   const peer=(current.membership?.peers||[]).find(p=>p.octopus_id===replacementId),name=boardName({octopus_id:replacementId},current);
   const connectors=[],wired=peer?.configured_tentacles_mask??15;for(let t=0;t<4;t++)if(wired&(1<<t))for(const side of ['front','back'])connectors.push({tentacle_id:t,side});
   const available=port=>connectors.some(c=>samePort(c,port));
   const seen=(current.observations||[]).filter(o=>o.resolved&&o.qualified_name?.octopus_id===replacementId).map(o=>o.qualified_name);
   const rows=[];
   const affected=(snapshot.activities||[]).filter(activity=>equipmentOn(activity,board.octopus_id).length);
   for(const saved of affected.flatMap(activity=>equipmentOn(activity,board.octopus_id))){
    // Saved names omit their consortium, which the configuration states once.
    const previous={consortium_id:snapshot.consortium_id,...saved},key=JSON.stringify(previous),matches=seen.filter(n=>n.osd_name===previous.osd_name);
    if(!rows.some(row=>row.key===key))rows.push({key,name:previous.osd_name,previous,matches,found:matches.find(n=>samePort(n,previous))||null});
   }
   // Different equipment can share a name, so each connection stands for one of them while there are enough.
   for(const row of rows)if(!row.found)row.found=row.matches.find(n=>!rows.some(other=>other.found===n))||row.matches[0]||null;
   // Unseen equipment moves with seen equipment from its old connection, or keeps that connection.
   for(const row of rows){
    if(row.found){row.port=row.found;row.status=samePort(row.found,row.previous)?'found':'moved';continue;}
    row.status='missing';row.mate=rows.find(other=>other.found&&samePort(other.previous,row.previous))||null;
    row.reason=row.mate?'mate':'same';row.port=row.mate?.found||row.previous;
    if(!available(row.port)){row.reason='choose';row.port=connectors.find(c=>c.side===row.previous.side)||connectors[0];}
    const chosen=overrides.get(row.key);if(chosen&&available(chosen)){row.reason='chosen';row.port=chosen;}
   }
   const ports=[],targets=new Set(),groups=new Map();
   for(const row of rows){const key=JSON.stringify(portOnly(row.previous));if(!groups.has(key))groups.set(key,[]);groups.get(key).push(row);}
   for(const group of groups.values()){
    const target=group[0].port,key=target.tentacle_id+':'+target.side;
    if(group.some(row=>!samePort(row.port,target))||targets.has(key))continue;
    targets.add(key);ports.push({previous:portOnly(group[0].previous),replacement:{...portOnly(group[0].previous),octopus_id:replacementId,tentacle_id:target.tentacle_id,side:target.side}});
   }
   const activities=affected.map(activity=>activity.label||'Unnamed activity');
   const ready=!!peer?.enrolled&&!!peer?.ready;
   const proposal={expected_config_revision:snapshot.config_revision,expected_presentation_revision:snapshot.presentation_revision,expected_membership_revision:current.membership?.membership_revision,
    expected_target_boot_id:(current.membership?.peers||[]).find(p=>p.octopus_id===board.octopus_id)?.boot_id||null,previous_octopus_id:board.octopus_id,replacement_octopus_id:replacementId,old_hardware_isolated:true,ports,
    equipment:rows.map(row=>({previous:row.previous,replacement:row.found||{...row.previous,octopus_id:replacementId,tentacle_id:row.port.tentacle_id,side:row.port.side},same_equipment_confirmed:true}))};
   const signature=JSON.stringify([ready,name,connectors,activities,rows.map(row=>[row.key,row.name,row.status,row.port.tentacle_id,row.port.side,row.reason]),ports.length]);
   return {ready,name,connectors,rows,ports,activities,proposal,signature};
  }
  function show(next){
   if(!next||next.signature===shown?.signature){shown=next||shown;controls();return;}
   shown=next;strong.textContent=next.name;list.replaceChildren();notes.replaceChildren();summary.replaceChildren();selects=[];
   for(const row of next.rows){
    const line=node('div','equipment-row'),where=node('span','equipment-connection'),state=node('span','equipment-status');
    line.setAttribute('role','row');where.setAttribute('role','cell');state.setAttribute('role','cell');
    const name=node('span','equipment-name',row.name);name.setAttribute('role','rowheader');
    if(row.found){where.append(node('span',null,portName(row.found)));if(row.status==='moved')where.append(node('small',null,'was '+portName(row.previous)));}
    else{
     const select=node('select');select.setAttribute('aria-label',row.name+' connection');
     for(const port of next.connectors){const option=node('option',null,portName(port));option.value=port.tentacle_id+':'+port.side;select.append(option);}
     select.value=row.port.tentacle_id+':'+row.port.side;
     select.addEventListener('change',()=>{const [t,side]=select.value.split(':');overrides.set(row.key,{tentacle_id:Number(t),side});show(plan());});
     where.append(select);selects.push(select);
    }
    state.append(node('span',row.status,{found:'Found',moved:'Moved',missing:'Not found'}[row.status]));
    line.append(name,where,state);list.append(line);
   }
   const moved=next.rows.filter(row=>row.status==='moved').map(row=>row.name);
   if(!next.ready)notes.append(node('p','warning',`${next.name} is not connected. Check that it is powered on and wait for it to reconnect.`));
   if(!next.rows.length)notes.append(node('p','warning',`No activity uses equipment on ${old}. Use Remove instead.`));
   if(moved.length)notes.append(node('p','warning',`${listNames(moved)} ${moved.length>1?'are on different connections than they were':'is on a different connection than it was'} on ${old}. If that’s a mistake, fix the HDMI cables and press Scan HDMI.`));
   if(next.rows.length&&!next.ports.length)notes.append(node('p','warning',`Equipment that shared a connection on ${old} is on different connections now. Check the HDMI cables, then press Scan HDMI.`));
   const saved=new Map();
   for(const row of next.rows){const key=JSON.stringify([row.previous.osd_name,row.port.tentacle_id,row.port.side]);if(!saved.has(key))saved.set(key,[]);saved.get(key).push(`${row.name} (${portName(row.previous)})`);}
   for(const names of saved.values())if(names.length>1)notes.append(node('p','warning',`${listNames(names)} will become one, because they have the same name and connection on ${next.name}. If they are different devices, check that they are all connected and turned on, then press Scan HDMI.`));
   for(const row of next.rows.filter(row=>row.status==='missing'&&row.reason!=='chosen'))notes.append(node('p','note',row.reason==='mate'?`${row.name} wasn’t found. It moves with ${row.mate.name}, which shared its connection.`:row.reason==='same'?`${row.name} wasn’t found. It keeps the connection it had on ${old}. Change it if it’s connected somewhere else.`:`${row.name} wasn’t found. Choose its connection on ${next.name}.`));
   if(next.activities.length){const items=node('ul');for(const activity of next.activities)items.append(node('li',null,activity));summary.append(node('p',null,`These activities will use ${next.name}:`),items);}
   summary.append(node('p',null,`${old} will be removed from this system.`));
   controls();
  }
  function controls(){
   const ready=!!shown?.ready&&!!shown.rows.length&&!!shown.ports.length;
   go.disabled=busy||!ready||!unplugged.checked;scan.disabled=busy||scanning;back.disabled=busy;unplugged.disabled=busy;
   for(const select of selects)select.disabled=busy;
  }
  async function apply(){
   const next=plan();
   if(!next||next.signature!==shown?.signature){show(next);message('The equipment changed while this dialog was open. Check it, then press Replace again.',true);return;}
   busy=true;dismissError(d);go.textContent='Replacing…';controls();
   try{
    await completed('replacements/apply',next.proposal);
    d.close();await refresh();
    if(await refreshActivityConfiguration())message(`${next.name} replaced ${old}.`);
   }catch(error){
    if(d.isConnected)message(error.message,true);
    await refresh().catch(()=>{});
   }finally{busy=false;go.textContent='Replace';if(d.isConnected)controls();}
  }
  const update=()=>{if(d.isConnected)show(plan());};
  replaceUpdate=update;d.addEventListener('close',()=>{if(replaceUpdate===update)replaceUpdate=null;});
  update();
 }
 $('addAmity').addEventListener('click',run(()=>add()));
 return {get enabled(){return enabled;},get componentPending(){return componentPending;},project,projectStatus,submission:submit,accept,wait,close,refresh,open:refresh,addComponent,deviceNames:role=>choices.filter(c=>(c.roles||[]).includes(role)).map(c=>attachment(c)),checkEquipment:equipment};
})();
