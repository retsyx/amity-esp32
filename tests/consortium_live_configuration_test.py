#!/usr/bin/env python3
"""Run the actual in-place synchronizer against scripted authenticated TLS I/O."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
from legacy_fixtures.live_configuration import PREFIX, SUPPORT
from setup_timing_support import timing_support
from slice_support import block, function

ROOT = Path(__file__).resolve().parents[1]
SUITE = r'''
namespace amity::consortium {

void terminal_receive_trace(){
 auto a=start(true);LinkTrace trace;trace.phase="owner_state_receive";trace.fail("synchronization_receive");
 trace.receive={TlsReceiveDiagnostic::Cause::progress_timeout,-123,4,8196,2169,2169,2100,1400};
 {DeferredLinkTrace deferred;
  {std::lock_guard<std::mutex> guard(lock);deferred.capture(*a,trace,clock_ms);trace.receive={};assert(diagnostic_logs.empty());}
  assert(diagnostic_logs.empty());
 }
 assert(diagnostic_logs.size()==2&&diagnostic_logs[1].find("cause=frame_progress_timeout code=-123 bytes=4 expected=8196 progress_ms=2169 total_ms=2169 poll_gap_ms=2100 read_ms=1400")!=std::string::npos);
 diagnostic_logs.clear();trace.receive={TlsReceiveDiagnostic::Cause::wrapper_timeout,INT32_MIN,UINT32_MAX,UINT32_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX};
 trace_link_closed(*a,trace,clock_ms);assert(diagnostic_logs.size()==2&&diagnostic_logs[1].size()<384);
}
void coordinator_refresh(){
 auto a=start(true);const auto original=a->session.scope();const auto* tls=a->tls.get();std::vector<std::string> cached={"TV","AVR","Player"};
 a->advertised_hostname="renamed-main";network.get_hostname=[]{return "renamed-main";};
 controls.synchronize=[](auto,auto,uint64_t){assert(false&&"The main binds no configuration");return Error::none;};
 controls.control=[](const auto&,const auto&,auto){assert(false&&"Observation refresh must not deliver a CEC completion");return Error::none;};
 on_send=[&](Active& active,const Envelope&){unchanged(active,original,tls);assert(cached.size()==3);};
 const auto woken=wakes;runtime_configuration_changed(8);
 assert(configuration==8&&a->session.scope()==original&&a->ready&&a->status.ready&&shutdowns==0&&cached.size()==3&&wakes==woken+1); // The link task wakes at once.
 assert(refresh_turn(*a));unchanged(*a,original,tls);assert(cached.size()==3&&a->session.scope().config_revision==8&&a->status.config_revision==8);
 assert(!a->context_ready&&a->refreshing);
 // One marker in the old scope; there is no transfer or reply to wait for.
 model::MessageId round;std::string phase;uint64_t target=0;
 assert(a->tls->sent.size()==1&&a->tls->sent[0].kind==Kind::synchronization&&a->tls->sent[0].config_revision==7);
 assert(parse_synchronization(a->tls->sent[0].payload,round,phase,target)==Error::none&&phase=="advance"&&target==8);
 // Messages already in flight from the old scope are discarded, never applied.
 const auto stale=inbound(original,7,Kind::device_status,device_status);
 assert(a->session.admit(stale,clock_ms,clock_ms)==Error::stale_config&&a->session.discard_stale(stale,clock_ms,clock_ms)==Error::none);
 const auto result=inbound(original,7,Kind::scoped_result,observation(original));
 assert(a->session.admit(result,clock_ms,clock_ms)==Error::stale_config&&a->session.discard_stale(result,clock_ms,clock_ms)==Error::none);
 runtime_configuration_changed(6);assert(configuration==8&&shutdowns==0);
 assert(a->advertised_hostname.empty());on_send={};assert(refresh_local_hostname(*a));
 assert(a->tls->sent.size()==2&&a->tls->sent.back().kind==Kind::device_status&&a->tls->sent.back().config_revision==8&&a->tls->sent.back().payload.get("hostname")->string=="renamed-main");
 assert(refresh_local_hostname(*a)&&a->tls->sent.size()==2);unchanged(*a,original,tls);
}
void future_context_recaptures_after_refresh(){
 auto a=start(true);const auto original=a->session.scope();
 runtime_configuration_changed(8);
 model::OwnedIntent context;context.kind=model::OwnedIntentKind::context;context.target.port={original.consortium_id,original.peer_id,0,model::Side::front};context.config_revision=8;context.generation=1;
 assert(runtime_send_owned(context)==ESP_OK&&a->queue.empty());
 auto positive=context;positive.kind=model::OwnedIntentKind::key_edges;positive.edges[0]={4,true};positive.edge_count=1;
 assert(runtime_send_owned(positive)==ESP_ERR_INVALID_STATE&&a->queue.empty());
 assert(refresh_turn(*a)&&a->session.scope().config_revision==8&&!a->context_ready&&!a->cancelled&&a->queue.empty());
 assert(pump(*a)&&diagnostic_logs.empty()); // No old context payload or deadline.
 unsigned requested=0;controls.ready=[&](auto,auto,auto){++requested;return true;};assert(initialize_context(*a)&&initialize_context(*a)&&requested==1&&a->context_requested&&!a->context_ready);
 assert(runtime_send_owned(positive)==ESP_ERR_INVALID_STATE&&a->queue.empty());
 // The asynchronous callback reads current state when it actually runs. Its
 // fresh current generation enters before any later admitted action.
 context.generation=3;context.selected=true;assert(runtime_send_owned(context)==ESP_OK&&a->context_ready&&a->queue.size()==1&&a->queue.front().created==clock_ms);
 positive.generation=3;assert(runtime_send_owned(positive)==ESP_OK&&a->queue.size()==2);
 const auto before=a->tls->sent.size();assert(pump(*a)&&pump(*a)&&a->tls->sent.size()==before+2);
 model::OwnedIntent delivered;
 assert(parse_owned_intent(a->tls->sent[before].payload,delivered)==Error::none&&delivered.kind==model::OwnedIntentKind::context&&delivered.generation==3&&!a->tls->sent[before].payload.get("execution_lease_id")&&!a->tls->sent[before].payload.get("sequence"));
 assert(parse_owned_intent(a->tls->sent[before+1].payload,delivered)==Error::none&&delivered.kind==model::OwnedIntentKind::key_edges&&!a->tls->sent[before+1].payload.get("sequence")&&a->tls->sent[before+1].config_revision==8);
 unchanged(*a,original,a->tls.get());
}
void member_refresh(){
 auto a=start(false);const auto original=a->session.scope();const auto* tls=a->tls.get();unsigned applied=0;std::vector<std::string> cached={"Member TV","Member Player"};
 a->advertised_hostname="renamed-member";network.get_hostname=[]{return "renamed-member";};
 const auto advance=inbound(original,7,Kind::synchronization,synchronization_json(ident<model::MessageId>(81),"advance",8));
 assert(a->session.admit(advance,clock_ms,clock_ms)==Error::none); // The real outer loop admits the coordinator's marker.
 controls.synchronize=[&](auto owner,auto boot,uint64_t revision){assert(owner==a->peer&&boot==original.peer_boot_id&&revision==8&&a->session.scope()==original&&cached.size()==2);++applied;return Error::none;};
 LinkTrace trace;assert(bind_configuration(*a,8,trace)&&apply_configuration_advance(*a,false,8,trace));unchanged(*a,original,tls);
 assert(configuration==8&&applied==1&&cached.size()==2&&shutdowns==0&&a->session.scope().config_revision==8&&a->status.config_revision==8);
 assert(a->advertised_hostname.empty()&&a->tls->sent.empty()&&!a->context_ready);
 assert(refresh_local_hostname(*a)&&a->tls->sent.size()==1&&a->tls->sent.back().kind==Kind::device_status&&a->tls->sent.back().config_revision==8&&a->tls->sent.back().payload.get("hostname")->string=="renamed-member");unchanged(*a,original,tls);
 const auto repeated=inbound(original,8,Kind::synchronization,synchronization_json(ident<model::MessageId>(82),"advance",8));
 assert(a->session.admit(repeated,clock_ms,clock_ms)==Error::stale_config); // A marker never moves back or repeats.
 auto main=start(true);assert(main->session.admit(advance,clock_ms,clock_ms)==Error::unauthorized_role); // Only the coordinator advances.
}
void rejected_bind_keeps_scope(){
 auto a=start(false);const auto original=a->session.scope();
 controls.synchronize=[](auto,auto,uint64_t){return Error::not_ready;};
 LinkTrace trace;assert(!bind_configuration(*a,8,trace)&&std::string(trace.reason)=="synchronization_apply"&&trace.error==Error::not_ready);
 assert(a->session.scope()==original&&configuration==7&&a->ready);
 controls.synchronize={};trace=LinkTrace{};assert(!bind_configuration(*a,8,trace)&&std::string(trace.reason)=="synchronization_hooks");
}
void immutable_queue(){
 auto a=start(true);on_send={};const auto original=a->session.scope();
 model::OwnedIntent i;i.kind=model::OwnedIntentKind::key_edges;i.target.port={original.consortium_id,original.peer_id,0,model::Side::front};i.generation=1;i.edges[0]={4,true};i.edge_count=1;i.config_revision=8;
 auto owned=std::make_shared<const model::OwnedIntent>(i);Queued queued{Kind::scoped_intent,{},500,100,8,owned};a->queue.push_back(queued);
 runtime_configuration_changed(8);assert(a->queue.size()==1&&a->queue.front().owned==owned&&a->queue.front().created==100&&a->queue.front().ttl==500&&a->session.scope()==original&&shutdowns==0);
 std::string payload;assert(prepare_queued(*a,queued,payload)==QueuedState::stale&&payload.empty());
 assert(a->session.advance_configuration(8)==Error::none);a->status.config_revision=8;a->context_ready=false;
 assert(prepare_queued(*a,queued,payload)==QueuedState::waiting);
 a->context_ready=true;assert(prepare_queued(*a,queued,payload)==QueuedState::ready);
 Json parsed;JsonError error;model::OwnedIntent decoded;assert(parse_json(payload,parsed,error)&&parse_owned_intent(parsed,decoded)==Error::none&&!parsed.get("execution_lease_id"));
 assert(queued.owned==owned&&queued.revision==8&&queued.created==100&&queued.ttl==500&&owned->config_revision==8);
 auto stale=queued;stale.revision=7;assert(prepare_queued(*a,stale,payload)==QueuedState::stale);
 // The actual worker block drops an expired press at its original deadline,
 // even if current context was unavailable during refresh. Its hold never starts.
 clock_ms=600;a->context_ready=false;assert(pump(*a)&&a->tls->sent.empty()&&a->queue.empty()&&!a->restart_requested);
 assert(diagnostic_logs.size()==1&&diagnostic_logs.front().find("Key dropped stage=expired")!=std::string::npos&&diagnostic_logs.front().find("phase=down age_ms=500 ttl_ms=500")!=std::string::npos);
 auto settings=Queued{Kind::settings_read,"{\"request_id\":\""+ident<model::MessageId>(91).str()+"\"}",1000,600,7,{}};
 a->queue.push_back(settings);clock_ms=601;assert(pump(*a)&&a->queue.empty()&&a->tls->sent.empty()); // no old management-payload restamp
 a->context_ready=true;clock_ms=650;queued.created=650;a->queue.push_back(queued);assert(pump(*a)&&a->tls->sent.size()==1&&a->tls->sent.back().config_revision==8);
}
void expired_presses_are_dropped_without_restart(){
 auto a=start(false);on_send={};const auto scope=a->session.scope();
 std::vector<uint8_t> retries;controls.report_dropped=[&](uint8_t adapter){retries.push_back(adapter);};
 model::OwnedAdapterSnapshot report;report.owner=scope.local_id;report.boot=scope.local_boot_id;report.adapter=0;report.ready=true;
 auto key=std::make_shared<model::OwnedIntent>();key->kind=model::OwnedIntentKind::key_edges;key->generation=1;key->config_revision=scope.config_revision;key->edges[0]={4,true};key->edge_count=1;
 key->target={{scope.consortium_id,scope.peer_id,0,model::Side::back},"Player"};
 const auto observation=Queued{Kind::scoped_result,{},1000,100,scope.config_revision,{},std::make_shared<const model::OwnedAdapterSnapshot>(report)};
 const auto input=Queued{Kind::scoped_intent,{},1000,100,scope.config_revision,key};
 a->queue.push_back(observation);clock_ms=1200;assert(pump(*a)&&a->queue.empty()&&a->tls->sent.empty()&&!a->cancelled&&diagnostic_logs.empty());
 assert(retries==std::vector<uint8_t>{0});
 a->queue.push_back(observation);assert(queue_control(a->peer,Kind::scoped_intent,1000,{},scope.config_revision,key)==ESP_OK&&!a->cancelled&&shutdowns==0&&a->queue.size()==1);
 assert(retries.size()==2&&diagnostic_logs.empty()&&a->queue.front().owned==key);
 // A late press is dropped at admission without ending the session.
 a->queue.clear();a->queue.push_back(input);
 assert(queue_control(a->peer,Kind::scoped_result,1000,{},scope.config_revision)==ESP_OK);
 assert(!a->restart_requested&&!a->execution_fenced&&a->ready&&!a->cancelled&&shutdowns==0&&a->queue.size()==1&&!a->queue.front().owned);
 assert(diagnostic_logs.size()==1&&diagnostic_logs.front().find("Key dropped stage=expired")!=std::string::npos&&diagnostic_logs.front().find("age_ms=1100 ttl_ms=1000")!=std::string::npos);
 // The worker drops it the same way.
 a=start(false);a->queue.push_back(input);clock_ms=1200;assert(pump(*a)&&a->queue.empty()&&a->tls->sent.empty()&&!a->restart_requested);
 assert(diagnostic_logs.size()==1&&diagnostic_logs.front().find("Key dropped stage=expired")!=std::string::npos);
 // A release is never lost to delay, and keeps its full lifetime on the wire.
 a=start(false);auto release=std::make_shared<model::OwnedIntent>(*key);release->edges[0].down=false;
 a->queue.push_back(Queued{Kind::scoped_intent,{},2000,100,scope.config_revision,release});clock_ms=5000;
 assert(pump(*a)&&a->queue.empty()&&a->tls->sent.size()==1&&a->tls->sent[0].ttl_ms==2000&&diagnostic_logs.empty());
 // A newer activity selection replaces an older one still queued for the owner.
 auto first=std::make_shared<model::OwnedIntent>();first->kind=model::OwnedIntentKind::activity;first->generation=1;first->config_revision=scope.config_revision;first->selected=true;
 first->target={{scope.consortium_id,scope.peer_id,0,model::Side::front},""};auto second=std::make_shared<model::OwnedIntent>(*first);second->generation=2;
 const auto woken=wakes;
 assert(queue_control(a->peer,Kind::scoped_intent,1000,{},scope.config_revision,first)==ESP_OK&&queue_control(a->peer,Kind::scoped_intent,1000,{},scope.config_revision,second)==ESP_OK&&wakes==woken+2); // Admitted work wakes its link.
 assert(a->queue.size()==1&&a->queue.front().owned==second);
 clock_ms+=5000;assert(pump(*a)&&a->queue.empty()&&a->tls->sent.size()==2&&a->tls->sent[1].ttl_ms==1000&&diagnostic_logs.empty()); // Late, never dropped.
}
void release_crosses_pending_revision(){
 const auto released=[](const Envelope& sent){model::OwnedIntent delivered;
  return sent.kind==Kind::scoped_intent&&parse_owned_intent(sent.payload,delivered)==Error::none&&delivered.edge_count==1&&delivered.edges[0].key==0x41&&!delivered.edges[0].down;};
 // The owner applied revision 8 while the link still runs scope 7, before or
 // after the revision reaches the link. Button-up for a hold this link carried
 // leaves in scope 7, ahead of the advance marker; a new press is refused.
 for(const bool published:{false,true}){
  auto a=start(true);on_send={};const auto scope=a->session.scope();
  model::OwnedIntent down;down.kind=model::OwnedIntentKind::key_edges;down.target.port={scope.consortium_id,scope.peer_id,0,model::Side::front};
  down.config_revision=7;down.generation=1;down.edges[0]={0x41,true};down.edge_count=1;
  assert(runtime_send_owned(down)==ESP_OK&&pump(*a)&&a->tls->sent.size()==1);
  controls.configuration_revision=[]{return uint64_t(8);};
  if(published)runtime_configuration_changed(8);
  auto press=down;press.config_revision=8;press.edges[0].key=4;
  assert(runtime_send_owned(press)==ESP_ERR_INVALID_STATE);
  auto release=down;release.config_revision=8;release.edges[0].down=false;
  assert(runtime_send_owned(release)==ESP_OK&&a->queue.size()==1);
  if(!published)runtime_configuration_changed(8);
  assert(refresh_turn(*a)&&a->session.scope().config_revision==7&&a->tls->sent.size()==1);
  assert(pump(*a)&&a->queue.empty()&&a->tls->sent.size()==2&&a->tls->sent[1].config_revision==7&&released(a->tls->sent[1]));
  assert(refresh_turn(*a)&&a->session.scope().config_revision==8&&a->tls->sent.size()==3&&a->tls->sent[2].kind==Kind::synchronization);
  assert(!a->cancelled&&!a->restart_requested);
 }
 // A second revision applied before the link advances does not discard it.
 {
  auto a=start(true);on_send={};const auto scope=a->session.scope();
  model::OwnedIntent release;release.kind=model::OwnedIntentKind::key_edges;release.target.port={scope.consortium_id,scope.peer_id,0,model::Side::front};
  release.config_revision=8;release.generation=1;release.edges[0]={0x41,false};release.edge_count=1;
  controls.configuration_revision=[]{return uint64_t(8);};assert(runtime_send_owned(release)==ESP_OK);
  controls.configuration_revision=[]{return uint64_t(9);};runtime_configuration_changed(9);
  for(unsigned turn=0;turn<3;++turn)assert(refresh_turn(*a)&&pump(*a));
  assert(a->session.scope().config_revision==9&&a->queue.empty()&&a->tls->sent.size()==2&&released(a->tls->sent[0])&&a->tls->sent[0].config_revision==7);
 }
 // A link that advanced between admission and queueing carries it in its new scope.
 {
  auto a=start(true);on_send={};const auto scope=a->session.scope();
  runtime_configuration_changed(8);assert(refresh_turn(*a)&&a->session.scope().config_revision==8);a->tls->sent.clear();
  auto release=std::make_shared<model::OwnedIntent>();release->kind=model::OwnedIntentKind::key_edges;release->target.port={scope.consortium_id,scope.peer_id,0,model::Side::front};
  release->config_revision=7;release->generation=1;release->edges[0]={0x41,false};release->edge_count=1;
  assert(queue_control(a->peer,Kind::scoped_intent,2000,scope.link_id,7,release,clock_ms)==ESP_OK);
  assert(pump(*a)&&a->queue.empty()&&a->tls->sent.size()==1&&a->tls->sent[0].config_revision==8&&released(a->tls->sent[0]));
 }
 // Button-up admitted while the link writes the advance marker, before it
 // applies the new scope, follows the marker in that scope.
 {
  auto a=start(true);on_send={};const auto scope=a->session.scope();
  model::OwnedIntent down;down.kind=model::OwnedIntentKind::key_edges;down.target.port={scope.consortium_id,scope.peer_id,0,model::Side::front};
  down.config_revision=7;down.generation=1;down.edges[0]={0x41,true};down.edge_count=1;
  assert(runtime_send_owned(down)==ESP_OK&&pump(*a)&&a->tls->sent.size()==1);
  controls.configuration_revision=[]{return uint64_t(8);};runtime_configuration_changed(8);
  auto release=down;release.config_revision=8;release.edges[0].down=false;
  int admitted=-1;
  on_send=[&](Active&,const Envelope& sent){if(sent.kind==Kind::synchronization&&admitted<0)admitted=runtime_send_owned(release);};
  assert(refresh_turn(*a)&&admitted==ESP_OK&&a->session.scope().config_revision==8);on_send={};
  for(unsigned turn=0;turn<3;++turn)assert(refresh_turn(*a)&&pump(*a));
  assert(a->queue.empty()&&a->tls->sent.size()==3&&a->tls->sent[1].kind==Kind::synchronization&&released(a->tls->sent[2])&&a->tls->sent[2].config_revision==8);
  assert(!a->cancelled&&!a->restart_requested);
 }
}
// A frame reaches the link task's own receive block, with its actual class.
bool receives(const std::shared_ptr<Active>& a,const Envelope& e,LinkTrace* failure=nullptr){
 a->tls->last_bulk=is_bulk_kind(e.kind);
 return receive_turn(a,e.log_chunk?log_chunk_envelope(e,encode_log_chunk(*e.log_chunk)):packet(e),failure);
}
std::shared_ptr<Active> enrolled(){auto a=start(true);group.peers.push_back({a->peer,"leaf","pin",true});log_pull={};settings_operations.clear();settings_caches.clear();return a;}
void saved_change(const std::shared_ptr<Active>& a){
 runtime_configuration_changed(8);assert(refresh_turn(*a)&&a->session.scope().config_revision==8&&a->tls->sent.back().kind==Kind::synchronization);
}
std::string update_answer(model::MessageId request,const char* stage){return "{\"request_id\":\""+request.str()+"\",\"stage\":\""+stage+"\"}";}
void firmware_answer_crosses_a_saved_change(){
 auto a=enrolled();const auto scope=a->session.scope();const auto request=ident<model::MessageId>(40);std::vector<std::string> stages;
 updates.result=[&](auto owner,const Json& value){assert(owner==a->peer&&value.get("request_id")->string==request.str());stages.push_back(value.get("stage")->string);return Error::none;};
 const auto answer=inbound(scope,7,Kind::update_result,update_answer(request,"staged"));
 saved_change(a);assert(receives(a,answer)&&stages==std::vector<std::string>{"staged"});
 // A revision this link never had is a protocol error, not a late answer.
 LinkTrace failure;assert(!receives(a,inbound(scope,9,Kind::update_result,update_answer(request,"staged")),&failure)&&failure.error==Error::stale_config&&stages.size()==1);
 // Only a member answers. Requests and observations stay with their revision.
 auto member=start(false);const auto original=member->session.scope();assert(member->session.advance_configuration(8)==Error::none);
 updates.handle=[](auto,const Envelope&){assert(false&&"An obsolete request must not run");return Error::none;};
 failure={};assert(!receives(member,answer,&failure)&&failure.error==Error::unauthorized_role);
 assert(receives(member,inbound(original,7,Kind::update_abort,"{\"request_id\":\""+request.str()+"\",\"release_id\":\"release-one\"}")));
 assert(!member->cancelled&&!a->cancelled&&shutdowns==0);
}
void log_chunks_cross_a_saved_change(){
 const auto transfer=ident<model::MessageId>(41);const std::string source=std::string(log_chunk_bytes,'a')+std::string(log_chunk_bytes,'b')+"end";
 const auto chunk=[&](unsigned part,uint64_t revision){Envelope e;e.config_revision=revision;e.kind=Kind::log_result;e.ttl_ms=2000;
  LogChunk value;value.transfer=transfer;value.offset=uint32_t(part*log_chunk_bytes);value.total=uint32_t(source.size());value.bytes=source.substr(value.offset,log_chunk_bytes);e.log_chunk=value;return e;};
 // The change can overtake any chunk, also the first and the last one.
 for(unsigned late=0;late<4;++late){
  auto a=enrolled();log_pull.busy=true;log_pull.transfer=transfer;log_pull.link=a->session.scope().link_id;log_pull.active=a;log_pull.bytes.reset(new char[log_capacity]);
  saved_change(a);
  for(unsigned part=0;part<3;++part)assert(receives(a,chunk(part,part<late?7:8)));
  assert(log_pull.done&&log_pull.result==ESP_OK&&std::string(log_pull.bytes.get(),log_pull.received)==source&&!a->cancelled);
 }
 // A chunk for another logical link or an ended pull is ignored as before.
 auto a=enrolled();log_pull.busy=true;log_pull.transfer=transfer;log_pull.link=ident<model::LinkId>(42);log_pull.active=a;log_pull.bytes.reset(new char[log_capacity]);
 saved_change(a);assert(receives(a,chunk(0,7))&&!log_pull.received&&!log_pull.done);
 log_pull={};assert(receives(a,chunk(0,7))&&!log_pull.done&&!a->cancelled);
}
void settings_answer_crosses_a_saved_change(){
 const auto request=ident<model::MessageId>(43);
 const auto answer=[&](const LinkScope& scope,model::BootId owner){return inbound(scope,7,Kind::settings_result,"{\"request_id\":\""+request.str()+"\",\"operation\":\"write\",\"stage\":\"applied\",\"error\":\"\",\"snapshot\":{\"boot_id\":\""+owner.str()+
  "\",\"settings_revision\":\"2\",\"hostname_revision\":\"3\",\"hostname\":\"renamed\",\"adapters\":[]},\"rebooting\":false}");};
 const auto pending=[&](const std::shared_ptr<Active>& a,model::LinkId link){settings_operations.push_back({a->peer,request,a->session.scope().peer_boot_id,link,"admitted","",5100,"renamed"});};
 auto a=enrolled();const auto scope=a->session.scope();pending(a,scope.link_id);saved_change(a);
 assert(receives(a,answer(scope,scope.peer_boot_id))&&settings_operations.back().stage=="applied"&&a->status.hostname=="renamed");
 // An answer to a write sent on another logical link confirms nothing.
 a=enrolled();pending(a,ident<model::LinkId>(44));saved_change(a);
 assert(receives(a,answer(scope,scope.peer_boot_id))&&settings_operations.back().stage=="admitted");
 // Neither does one from another boot of the member.
 a=enrolled();pending(a,scope.link_id);saved_change(a);LinkTrace failure;
 assert(!receives(a,answer(scope,ident<model::BootId>(45)),&failure)&&failure.error==Error::stale_boot&&settings_operations.back().stage=="admitted");
}
void messages_queued_behind_a_saved_change_follow_it(){
 const auto request=ident<model::MessageId>(46);const auto base="{\"request_id\":\""+request.str()+"\"";
 // The main queues them while its link task writes the marker.
 {
  auto a=enrolled();bool queued=false;
  on_send=[&](Active& link,const Envelope& e){
   if(e.kind!=Kind::synchronization||queued)return;
   queued=true;
   assert(runtime_stage_update(link.peer,base+",\"release_id\":\"release-one\",\"phase\":\"stage\"}",5000)==ESP_OK);
   link.queue.push_back({Kind::log_request,log_request_json(request),2000,clock_ms,link.status.config_revision,{}});
   link.queue.push_back({Kind::settings_read,base+"}",2000,clock_ms,link.status.config_revision,{}});
  };
  saved_change(a);assert(queued&&a->queue.size()==3);
  for(unsigned turn=0;turn<3;++turn)assert(pump(*a));
  const auto& sent=a->tls->sent;assert(sent.size()==4&&sent[1].kind==Kind::update_install&&sent[2].kind==Kind::log_request&&sent[3].kind==Kind::settings_read);
  for(size_t n=1;n<sent.size();++n)assert(sent[n].config_revision==8);
 }
 // A member's answer waits behind an adapter report when it reads the marker.
 {
  auto a=start(false);const auto scope=a->session.scope();
  model::OwnedAdapterSnapshot report;report.owner=scope.local_id;report.boot=scope.local_boot_id;report.ready=true;
  assert(queue_control(a->peer,Kind::scoped_result,1000,{},7,nullptr,0,std::make_shared<const model::OwnedAdapterSnapshot>(report))==ESP_OK);
  assert(queue_control(a->peer,Kind::scoped_result,1000,{},7,nullptr,0,std::make_shared<const model::OwnedAdapterSnapshot>(report))==ESP_OK);
  assert(runtime_send_update(a->peer,Kind::update_result,update_answer(request,"staged"),5000)==ESP_OK);
  controls.synchronize=[](auto,auto,uint64_t){return Error::none;};LinkTrace trace;
  assert(pump(*a)&&bind_configuration(*a,8,trace)&&apply_configuration_advance(*a,false,8,trace)&&pump(*a));
  // The report of the old configuration is dropped, the answer is not.
  const auto& sent=a->tls->sent;assert(a->queue.empty()&&sent.size()==2&&sent[1].kind==Kind::update_result&&sent[1].config_revision==8&&sent[1].payload.get("stage")->string=="staged");
 }
}
}
int main(){using namespace amity::consortium;terminal_receive_trace();coordinator_refresh();member_refresh();future_context_recaptures_after_refresh();rejected_bind_keeps_scope();immutable_queue();expired_presses_are_dropped_without_restart();release_crosses_pending_revision();firmware_answer_crosses_a_saved_change();log_chunks_cross_a_saved_change();settings_answer_crosses_a_saved_change();messages_queued_behind_a_saved_change_follow_it();std::cout<<"PASS actual in-place configuration advance: both roles retain TLS/link/boots/readiness/cache; one forward-only marker; old-scope messages discarded; fresh context and original queued revision/deadline; late presses dropped without restart, releases and selections delivered late, releases cross a pending revision; firmware, log and settings answers cross a saved change, on the same link and boot only\n";}
'''


def main():
    source = (ROOT / 'components/consortium/runtime.cpp').read_text()
    # Run the same queue block as the link task, including break-on-expired-
    # causal-work and send-time TTL reduction; no copy of its decisions.
    start = source.index('\n', source.index('        if(!active->retiring&&!refresh_local_hostname(*active))')) + 1
    end = source.index('        fd_set reads;', start)
    pump = '\nbool pump(Active& storage){Active* active=&storage;LinkTrace trace;trace.phase="operational";while(true){' + source[start:end] + '(void)more;return true;}trace_link_closed(storage,trace,now_ms());return false;}\n'
    actual = ''.join(function(source, name) for name in (
        'Envelope outgoing(', 'bool bind_configuration(', 'bool apply_configuration_advance(', 'bool advance_configuration(', 'bool finish_synchronization(', 'bool exchange_hostname(Active& active,const std::string& expected,LinkTrace* diagnostic=nullptr) {',
        'bool synchronization_current(', 'bool synchronization_recoverable(', 'bool synchronization_barrier(', 'bool fence_synchronization_scope(', 'bool restart_synchronization_scope(', 'bool synchronize_connection(', 'bool refresh_local_hostname(',
        'void runtime_configuration_changed('))
    actual = source[source.index('static bool pure_key_release('):source.index('struct SynchronizationRound {')] + function(source, 'void request_session_restart(') + source[source.index('struct LinkTraceSnapshot {'):source.index('std::optional<uint8_t> dropped_report(')] + actual
    actual += source[source.index('std::optional<uint8_t> dropped_report('):source.index('enum class QueuedState')]
    actual += function(source, 'static esp_err_t queue_control(')
    actual += ''.join(function(source, name) for name in ('bool initialize_context(', 'void runtime_fence_owned_link(', 'esp_err_t runtime_send_owned('))
    refresh_start=source.index('        if(server&&active->ready&&')
    refresh_end=source.index('        trace.phase="operational";',refresh_start)
    refresh='\nbool refresh_turn(Active& storage){auto* active=&storage;const bool server=true;const uint64_t receive_until=0;LinkTrace trace;while(true){'+source[refresh_start:refresh_end]+'return true;}trace_link_closed(storage,trace,now_ms());return false;}\n'
    # The receive block of the same loop, for the messages a change can cross.
    logs = (ROOT / 'components/consortium/logs_runtime.inc').read_text()
    actual = function(source, 'void remember_live_hostname(') + (ROOT / 'components/consortium/settings_runtime.inc').read_text() + function(logs, 'struct LogPull {').rstrip() + ' log_pull;\nRuntimeLogHooks log_hooks;\n' + ''.join(function(logs, name) for name in ('bool log_link_available(', 'bool log_dispatch(')) + actual
    actual += ''.join(function(source, name) for name in ('static esp_err_t queue_update(', 'esp_err_t runtime_send_update(', 'esp_err_t runtime_stage_update('))
    parse = source.index('        Envelope envelope;const auto parsed=parse_envelope(text,envelope)')
    receive = '\nbool receive_turn(const std::shared_ptr<Active>& active,const std::string& text,LinkTrace* failure){const bool server=active->session.scope().local_id==active->session.scope().coordinator_id;LinkTrace trace;trace.phase="operational";do{' + source[parse:source.index('        if(envelope.kind==Kind::synchronization){', parse)] + ''.join(block(source, marker) for marker in (
        '        if(envelope.config_revision<active->session.scope().config_revision', '        if(is_log_kind(envelope.kind)){', '        if(is_settings_kind(envelope.kind)){', '        if(is_update_kind(envelope.kind)) {')) + '}while(false);if(failure)*failure=trace;return !trace.unexpected;}\n'
    queued = function(source, 'enum class QueuedState').rstrip() + ';\n' + function(source, 'QueuedState prepare_queued(')
    with tempfile.TemporaryDirectory(prefix='amity-live-configuration-') as directory:
        temp = Path(directory)
        (temp / 'esp_err.h').write_text('#pragma once\nusing esp_err_t=int;constexpr int ESP_OK=0,ESP_ERR_INVALID_ARG=1,ESP_ERR_INVALID_STATE=2,ESP_ERR_NO_MEM=3,ESP_ERR_TIMEOUT=4,ESP_FAIL=5,ESP_ERR_NOT_FOUND=6,ESP_ERR_NOT_SUPPORTED=7;\n')
        cpp, binary = temp / 'test.cpp', temp / 'test'
        trace = function(source, 'struct LinkTrace {').rstrip() + ';\n'
        prefix = PREFIX.replace('struct Active{', trace + 'struct Active{')
        prefix = prefix.replace('esp_err_t runtime_send_update(model::OctopusId,Kind,std::string,uint32_t){assert(false);return ESP_ERR_NOT_SUPPORTED;}', 'model::BootId boot;')
        cpp.write_text(timing_support() + prefix + 'namespace amity::consortium {\n' + actual + queued + pump + refresh + receive + '\n}\n' + SUPPORT + SUITE)
        sources = [ROOT / 'components/consortium' / name for name in
                   ('json.cpp', 'wire.cpp', 'owned_intent.cpp', 'session.cpp', 'settings.cpp', 'update.cpp')]
        sources.append(ROOT / 'components/amity_system/model.cpp')
        subprocess.run(shlex.split(os.environ.get('CXX', 'c++')) +
                       ['-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread', '-g', '-fsanitize=address,undefined',
                        '-I' + str(temp), '-I' + str(ROOT / 'components/consortium'),
                         '-I' + str(ROOT / 'components/consortium/include'), '-I' + str(ROOT / 'components/amity_system/include'),
                         '-I' + str(ROOT / 'components/network_diagnostics/include')] +
                       list(map(str, [cpp] + sources)) + ['-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
