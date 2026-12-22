#!/usr/bin/env python3
"""Exercise hostname induction/storage and actual authenticated metadata admission."""
from pathlib import Path
import os,shlex,subprocess,tempfile
from setup_timing_support import timing_support
from slice_support import function
ROOT=Path(__file__).resolve().parents[1]
PREFIX=r'''
#include "hostname_registry.hpp"
#include "runtime_persistence.hpp"
#include "amity/consortium/enrollment.hpp"
#include "amity/consortium/credential_types.hpp"
#include "amity/consortium/session.hpp"
#include "amity/consortium/update.hpp"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <future>
#include <iostream>
#include <mutex>
using namespace amity::consortium;using namespace amity::consortium::platform;
using esp_err_t=int;constexpr int ESP_OK=0,ESP_ERR_INVALID_ARG=1,ESP_ERR_INVALID_STATE=2,ESP_ERR_NOT_SUPPORTED=3,ESP_FAIL=5;
std::mutex lock,persistence_lock;Group group,durable;Identity identity;HostnameRegistry hostnames;
uint64_t candidate_deadline=1000;bool candidate_passive=false,candidate_network_staged=false;unsigned saves=0;bool save_failure=false,registry_failure=false;std::string current_name="factory-name",proposal_bytes;std::vector<std::string> effects;
uint64_t now_ms(){return 100;}
struct Network {std::function<esp_err_t(const std::string&)> set_hostname;std::function<std::string()> get_hostname;std::function<esp_err_t(const std::string&,const std::string&)> stage_connect;std::function<esp_err_t()> commit;std::function<esp_err_t()> rollback;}network;
using RuntimeNetworkHooks=Network;
struct {std::function<esp_err_t()> retire;}lifecycle;
struct {bool member=false,authority_ready=false;std::string phase;}status;
#define pdMS_TO_TICKS(x) (x)
void vTaskDelay(unsigned){}
void gatt_server_seal(){effects.push_back("seal_admission");}
int save_group(const Group& value){++saves;effects.push_back("membership");if(save_failure)return ESP_FAIL;durable=value;return ESP_OK;}
std::string address;std::string host_ip(){return address;}
bool locks_free(){return std::async(std::launch::async,[]{std::unique_lock<std::mutex> saving(persistence_lock,std::try_to_lock),reading(lock,std::try_to_lock);return saving.owns_lock()&&reading.owns_lock();}).get();}
std::string sha256(std::string_view value){return std::string(64,value==proposal_bytes?'a':'b');} // Inject only this primitive boundary; actual codecs/dispatcher are below.
std::string hex(std::string_view value){std::string out;for(unsigned char c:value){out+="0123456789abcdef"[c>>4];out+="0123456789abcdef"[c&15];}return out;}
bool unhex(std::string_view text,std::string& out,size_t maximum){if(text.size()%2||text.size()/2>maximum)return false;out.clear();for(size_t n=0;n<text.size();n+=2)out+=char(std::stoi(std::string(text.substr(n,2)),nullptr,16));return true;}
bool certificate(std::string_view leaf,model::OctopusId,std::string& pin){if(leaf!="authority")return false;pin=std::string(64,'c');return true;}
template<class T>T id(unsigned n){char value[33];snprintf(value,sizeof(value),"%032x",n);return *T::parse(value);}
std::string escaped(std::string_view value){std::string out;for(char c:value){if(c=='"'||c=='\\')out+='\\';out+=c;}return out;}
std::string prepare(){return "{\"phase\":\"prepare\",\"proposal\":\""+escaped(proposal_bytes)+"\",\"digest\":\""+std::string(64,'a')+"\"}";}
std::string wifi(){return "{\"phase\":\"wifi\",\"ssid\":\""+hex("unit-network")+"\",\"password\":\""+hex("unit-password")+"\"}";}
JoinProposal proposal(){JoinProposal p;p.join_id=id<model::JoinId>(1);p.consortium_id=id<model::ConsortiumId>(2);p.coordinator_id=id<model::OctopusId>(3);p.candidate_id=id<model::OctopusId>(4);p.revision=2;p.coordinator_leaf="authority";p.candidate_leaf="candidate";p.coordinator_pin=std::string(64,'c');p.candidate_pin=std::string(64,'d');p.host="192.0.2.1";p.candidate_hostname="living-room";p.candidate_osd_name="amity3";return p;}
void reset(){group={};durable={};identity={id<model::OctopusId>(4),"candidate","",std::string(64,'d')};current_name="factory-name";status={};candidate_passive=candidate_network_staged=false;address="192.0.2.9";saves=0;save_failure=registry_failure=false;effects.clear();hostnames={};network={};network.set_hostname=[](const std::string& name){effects.push_back("persist_hostname");current_name=name;return ESP_OK;};network.get_hostname=[]{return current_name;};lifecycle.retire=[]{assert(group.role==Group::prepared);effects.push_back("retire");return ESP_OK;};proposal_bytes=encode_join_proposal(proposal());assert(!proposal_bytes.empty());}
struct FakeTls{std::string incoming;bool received_bulk()const{return false;}bool receive(std::string& out){out=incoming;return !out.empty();}};
struct SynchronizationRound {model::MessageId id;uint64_t revision=0;};
struct LinkTrace {const char* phase="",*reason="";Error error=Error::none;bool fail(const char* why,Error result=Error::none){reason=why;error=result;return false;}};
struct Active {Session session;FakeTls storage;FakeTls* tls=&storage;model::OctopusId peer;std::mutex mutex;struct{std::string hostname;}status;SynchronizationRound synchronization;std::optional<SynchronizationRound> pending_synchronization;std::string advertised_hostname;uint32_t advertised_generation=0;};
std::atomic<uint32_t> hostname_generation{1};
unsigned sent=0;bool send(Active&,Kind kind,std::string_view payload,uint32_t){assert(kind==Kind::device_status&&payload.find(current_name)!=std::string_view::npos);++sent;return true;}
bool current_peer_credential(const Active& active,const Group&){return active.peer==id<model::OctopusId>(3);}
Error remember_hostname(model::OctopusId owner,const std::string& name,std::unique_lock<std::mutex>&){return hostnames.remember(owner,name,[](std::string_view){return !registry_failure;});}
LinkScope scope(){return {id<model::LinkId>(5),id<model::ConsortiumId>(2),id<model::OctopusId>(4),id<model::OctopusId>(3),id<model::OctopusId>(4),id<model::BootId>(6),id<model::BootId>(7),1};}
void start(Active& active){auto sc=scope();active.peer=sc.peer_id;assert(active.session.authenticate(sc,sc.peer_id,PeerRole::actuator,true)==Error::none);HelloFrame h;h.consortium_id=sc.consortium_id;h.octopus_id=sc.peer_id;h.boot_id=sc.peer_boot_id;h.config_revision=1;assert(active.session.hello(h)==Error::none);}
std::string packet(std::string name="remote-name"){return "{\"config_revision\":\"1\",\"kind\":\"device_status\",\"ttl_ms\":1000,\"payload\":{\"hostname\":\""+name+"\"}}";}
'''
SUITE=r'''
// Enrollment finishes over the LAN. The board stays unclaimed until it has a
// saved network, whichever step fails.
void joins_network_before_membership(){
 std::string response;bool joins=false;esp_err_t kept=ESP_OK;
 const auto start=[&]{
  reset();address.clear();joins=true;kept=ESP_OK;
  network.stage_connect=[&](const std::string& ssid,const std::string& password){assert(ssid=="unit-network"&&password=="unit-password"&&locks_free());effects.push_back("join_network");if(joins)address="192.0.2.9";return joins?ESP_OK:ESP_FAIL;};
  network.commit=[&]{assert(locks_free());effects.push_back("keep_network");return kept;};
  network.rollback=[]()->esp_err_t{assert(false);return ESP_FAIL;}; // The connection loop returns an unused network.
 };
 const auto unclaimed=[]{return !saves&&group.role==Group::unclaimed&&!candidate_passive&&current_name=="factory-name";};
 const std::string ready="{\"phase\":\"networked\",\"ready\":true}",failed="{\"phase\":\"networked\",\"ready\":false}";
 start();joins=false;assert(bootstrap_request(wifi(),response)==ESP_OK&&response==failed&&unclaimed()&&!candidate_network_staged&&status.phase=="network_failed");
 assert(bootstrap_request(prepare(),response)==ESP_ERR_INVALID_STATE&&unclaimed()); // Never prepared without a network.
 joins=true;assert(bootstrap_request(wifi(),response)==ESP_OK&&response==ready&&unclaimed()&&candidate_network_staged&&status.phase=="enrollment_open");
 assert(bootstrap_request(prepare(),response)==ESP_OK&&group.role==Group::prepared&&durable.role==Group::prepared&&!candidate_network_staged);
 assert(effects==std::vector<std::string>({"join_network","join_network","keep_network","persist_hostname","membership","retire","seal_admission"}));
 assert(bootstrap_request(prepare(),response)==ESP_OK&&std::count(effects.begin(),effects.end(),"keep_network")==1);
 assert(bootstrap_request(wifi(),response)==ESP_ERR_INVALID_STATE&&std::count(effects.begin(),effects.end(),"join_network")==2);
 start();assert(bootstrap_request(wifi(),response)==ESP_OK);kept=ESP_FAIL;assert(bootstrap_request(prepare(),response)==ESP_FAIL&&unclaimed()&&candidate_network_staged);
 start();assert(bootstrap_request(wifi(),response)==ESP_OK);save_failure=true;assert(bootstrap_request(prepare(),response)==ESP_FAIL&&group.role==Group::unclaimed&&!candidate_passive); // On the network, and still unclaimed.
 reset();assert(bootstrap_request(wifi(),response)==ESP_OK&&response==ready&&effects.empty()&&!candidate_network_staged); // Already on a network.
 std::cout<<"PASS actual induction joins and keeps a network before it saves the membership; every failure leaves an unclaimed Amity\n";
}
int main(){
 for(auto good:{"a","living-room","123","a-b","abcdefghijklmnopqrstuvwxyz123456"})assert(valid_hostname(good));
 for(auto bad:{"","Living-room","amity.local","-room","room-","room name","a_b","abcdefghijklmnopqrstuvwxyz1234567"})assert(!valid_hostname(bad));
 reset();std::string response;assert(bootstrap_request("{\"phase\":\"identify\"}",response)==ESP_OK&&response.find("\"octopus_id\"")!=std::string::npos);
 assert(bootstrap_request(prepare(),response)==ESP_OK&&current_name=="living-room"&&group.role==Group::prepared&&durable.join_hostname=="living-room"&&candidate_passive);
 assert(durable.osd_name=="amity3"&&durable.peers.size()==1&&durable.peers[0].osd_name.empty());
 assert(effects==std::vector<std::string>({"persist_hostname","membership","retire","seal_admission"}));
 Json prepared;JsonError detail;assert(parse_json(response,prepared,detail)&&prepared.get("hostname")->string=="living-room");
 assert(bootstrap_request(prepare(),response)==ESP_OK&&group.join_hostname=="living-room");
 reset();network.set_hostname={};assert(bootstrap_request(prepare(),response)==ESP_ERR_NOT_SUPPORTED&&!saves&&group.role==Group::unclaimed);
 reset();network.set_hostname=[](const std::string&){return ESP_FAIL;};assert(bootstrap_request(prepare(),response)==ESP_FAIL&&!saves&&group.role==Group::unclaimed);
 reset();network.set_hostname=[](const std::string&){return ESP_OK;};assert(bootstrap_request(prepare(),response)==ESP_ERR_INVALID_STATE&&!saves);
 reset();save_failure=true;assert(bootstrap_request(prepare(),response)==ESP_FAIL&&group.role==Group::unclaimed&&current_name=="living-room"&&!candidate_passive); // A cut after name storage never invents membership.
 reset();auto old=proposal_bytes;old.replace(old.find("\"role\":\"actuator\""),18,"\"role\":\"observer\"");JoinProposal out;assert(!decode_join_proposal(old,out));
 auto invalid=proposal();invalid.candidate_hostname="Wrong Name";assert(encode_join_proposal(invalid).empty());
 for(const auto* name:{"","amity","amity1","amity02","amity5","amity22","Amity2","Player"}){
  invalid=proposal();invalid.candidate_osd_name=name;assert(encode_join_proposal(invalid).empty());
  auto bytes=proposal_bytes;bytes.replace(bytes.find("\"amity3\""),8,"\""+std::string(name)+"\"");assert(!decode_join_proposal(bytes,out));
 }
 for(const auto* name:{"amity2","amity3","amity4"}){auto valid=proposal();valid.candidate_osd_name=name;assert(decode_join_proposal(encode_join_proposal(valid),out)&&out.candidate_osd_name==name);}
 reset();group.role=Group::coordinator;assert(bootstrap_request(prepare(),response)==ESP_ERR_INVALID_STATE&&effects.empty());
 joins_network_before_membership();
 std::cout<<"PASS actual induction: immutable DNS name, persist/apply before membership and network, exact ACK, unsupported/storage/apply errors and role rejection\n";
 HostnameRegistry names;std::string stored;auto save=[&](std::string_view bytes){stored=bytes;return true;};
 for(unsigned n=1;n<=64;++n)assert(names.remember(id<model::OctopusId>(n),"device-"+std::to_string(n),save)==Error::none);
 assert(names.remember(id<model::OctopusId>(65),"full",save)==Error::queue_full);HostnameRegistry reboot;assert(reboot.restore(stored)&&reboot.lookup(id<model::OctopusId>(4))=="device-4");
 const auto original=stored;assert(names.remember(id<model::OctopusId>(4),"renamed",[](std::string_view){return false;})==Error::storage_failure&&names.lookup(id<model::OctopusId>(4))=="device-4");
 assert(!reboot.restore("{\"version\":1,\"devices\":[{\"octopus_id\":\""+id<model::OctopusId>(4).str()+"\",\"hostname\":\"bad.local\"}]}"));assert(reboot.lookup(id<model::OctopusId>(4))=="device-4");
 assert(names.forget(id<model::OctopusId>(4),[](std::string_view){return false;})==Error::storage_failure&&names.lookup(id<model::OctopusId>(4))=="device-4");
 assert(names.forget(id<model::OctopusId>(4),save)==Error::none&&names.lookup(id<model::OctopusId>(4)).empty());
 assert(reboot.restore(stored)&&reboot.lookup(id<model::OctopusId>(4)).empty()&&reboot.lookup(id<model::OctopusId>(5))=="device-5");
 std::cout<<"PASS names: bounded64 identities, full-cap rejection, offline reboot retention, explicit durable removal and failed-storage rollback\n";
 reset();sent=0;{Active active;start(active);active.storage.incoming=packet();assert(exchange_hostname(active,{})&&active.status.hostname=="remote-name"&&hostnames.lookup(active.peer)=="remote-name"&&sent==1&&active.session.state()==ConnectionState::synchronizing);}
 for(unsigned failure=0;failure<3;++failure){reset();Active active;start(active);active.storage.incoming=packet(failure==0?"invalid.name":"remote-name");if(failure==1)registry_failure=true;LinkTrace trace;assert(!exchange_hostname(active,failure==2?"other-name":"",&trace)&&hostnames.entries().empty()&&active.status.hostname.empty());if(failure==1)assert(trace.error==Error::storage_failure);if(failure==2)assert(trace.error==Error::identity_conflict);}
 reset();{Active active;start(active);const auto original=active.session.scope();auto* tls=active.tls;registry_failure=true;active.storage.incoming=packet();LinkTrace trace;assert(!exchange_hostname(active,{},&trace)&&trace.error==Error::storage_failure&&active.session.scope()==original&&active.tls==tls);registry_failure=false;active.storage.incoming=packet();assert(exchange_hostname(active,{},&trace)&&active.tls==tls&&active.session.scope()==original&&active.status.hostname=="remote-name");}
 reset();{Active active;start(active);LinkTrace trace;network.get_hostname={};assert(!exchange_hostname(active,{},&trace)&&trace.error==Error::not_ready);}
 std::cout<<"PASS actual metadata exchange: negotiated-only legacy compatibility, exact authenticated destination/expected name, invalid-name/storage failure rejects without readiness or authority\n";
}
'''
def main():
 source=(ROOT/'components/consortium/runtime.cpp').read_text()
 actual=function(source,'esp_err_t bootstrap_request(')+function(source,'bool exchange_hostname(Active& active,const std::string& expected,LinkTrace* diagnostic=nullptr) {')
 with tempfile.TemporaryDirectory(prefix='amity-hostname-') as directory:
  cpp=Path(directory)/'test.cpp';binary=Path(directory)/'test';cpp.write_text(timing_support()+PREFIX+actual+SUITE)
  sources=[ROOT/'components/consortium'/name for name in ['json.cpp','wire.cpp','session.cpp','owned_intent.cpp','settings.cpp','update.cpp','enrollment.cpp']]+[ROOT/'components/amity_system/model.cpp']
  subprocess.run(shlex.split(os.environ.get('CXX','c++'))+['-std=c++17','-pthread','-Wall','-Wextra','-Werror','-g','-fsanitize=address,undefined']+['-I'+str(ROOT/path) for path in ['components/consortium','components/consortium/include','components/amity_system/include']]+[str(cpp)]+list(map(str,sources))+['-o',str(binary)],check=True)
  subprocess.run([str(binary)],check=True)
if __name__=='__main__':main()
