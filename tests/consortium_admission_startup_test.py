#!/usr/bin/env python3
"""Exercise admission-independent startup and member connection-loop ordering."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from setup_timing_support import timing_support
from slice_support import function

ROOT = Path(__file__).resolve().parents[1]
PREFIX = r'''
#include "amity/consortium/runtime.hpp"
#include "amity/consortium/credential_types.hpp"
#include "hostname_registry.hpp"
#include "controller_policy.hpp"
#include "runtime_persistence.hpp"
#include <map>
#include <algorithm>
#include <atomic>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>
namespace amity::consortium {
using namespace platform;
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
template<class T>T ident(unsigned value){char text[33];std::snprintf(text,sizeof(text),"%032x",value);return *T::parse(text);}
unsigned created_tasks=0,recoveries=0,group_reads=0,identity_loads=0;
bool identity_ok=true,psa_ok=true,group_ok=true;
std::map<std::string,std::string> records;std::string fail_read;
constexpr int PSA_SUCCESS=0,pdPASS=1,MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
constexpr int ESP_ERR_NVS_NOT_FOUND=0x1102;
int psa_crypto_init(){return psa_ok?PSA_SUCCESS:-1;}
constexpr esp_err_t ESP_ERR_NOT_FOUND=0x105;
const char* esp_err_to_name(esp_err_t code){return code==ESP_ERR_NO_MEM?"ESP_ERR_NO_MEM":code==ESP_ERR_NOT_FOUND?"ESP_ERR_NOT_FOUND":code==ESP_ERR_INVALID_STATE?"ESP_ERR_INVALID_STATE":"ESP_FAIL";}
std::vector<std::string> warnings;
#define ESP_LOGW(tag,...) do {char line[384];std::snprintf(line,sizeof(line),__VA_ARGS__);warnings.push_back(line);} while(0)
struct esp_vfs_eventfd_config_t{size_t max_fds=0;};
int esp_vfs_eventfd_register(const esp_vfs_eventfd_config_t*){return 0;}
std::mutex persistence_lock,lock,connection_lock;
std::atomic_bool initialized{false};
Group group,seed;Identity identity;RuntimeStatus status;HostnameRegistry hostnames;
void error(std::string value){status.last_error=std::move(value);}
model::ConsortiumId singleton;model::BootId boot;uint64_t configuration=0;
bool candidate_passive=false,candidate_network_staged=false;
RuntimeNetworkHooks network;
RuntimeRadioHooks radio;uint64_t pending_radio_release=0,candidate_deadline=0,candidate_generation=0;
struct ConnectionHealth{bool available=true;bool usable()const{return available;}};
struct Active{
    bool cancelled=false,ready=false;model::OctopusId peer,connection_peer;std::shared_ptr<ConnectionHealth> tls=std::make_shared<ConnectionHealth>();
    std::mutex mutex;std::string endpoint_hint;struct{bool ready=false;}status;
    struct{Error synchronized(uint64_t,bool,bool){return Error::none;}}session;
};
std::vector<std::shared_ptr<Active>> links;
struct LinkTrace{const char* phase="";bool fail(const char*,Error=Error::none){return false;}};
std::vector<std::string> saved_hosts;
esp_err_t save_group(const Group& value){saved_hosts.push_back(value.authority_host);return ESP_OK;}
esp_err_t load_group(Group& value){++group_reads;if(!group_ok)return ESP_FAIL;value=seed;return ESP_OK;}
namespace platform{esp_err_t load_identity(model::OctopusId owner,Identity& value,bool=false){++identity_loads;if(!identity_ok)return ESP_FAIL;value={owner,"validated-leaf","private-key-"+std::to_string(identity_loads),std::string(64,'a')};return ESP_OK;}}
esp_err_t read_record(const char* space,const char* key,std::string& value,size_t cap){const auto name=std::string(space)+"/"+key;if(name==fail_read)return ESP_FAIL;const auto found=records.find(name);if(found==records.end())return ESP_ERR_NVS_NOT_FOUND;if(found->second.size()>cap)return ESP_ERR_INVALID_SIZE;value=found->second;return ESP_OK;}
// The public recovery status matches firmware.
esp_err_t recovery_required(model::OctopusId,esp_err_t result,const char*){++recoveries;status.initialized=true;status.credential_ready=false;status.authority_ready=false;status.coordinator=false;status.member=true;status.phase="recovery_required";return result;}
int xTaskCreateWithCaps(void(*)(void*),const char*,unsigned,void*,unsigned,void*,unsigned){++created_tasks;return pdPASS;}
uint64_t clock_ms=0,netif_exists_at=0,netif_up_at=0,ip_ready_at=0,ip_query_success_at=0;
unsigned early_connects=0,enrollment_closes=0,watch_checks=0;
std::vector<uint64_t> discovery_times;std::function<void()> on_loop_delay;
struct esp_netif_t{} local_station;
struct esp_netif_ip_info_t{struct{uint32_t addr=0;}ip;};
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* key){check(std::string(key)=="WIFI_STA_DEF","wrong local interface checked");return clock_ms>=netif_exists_at?&local_station:nullptr;}
bool esp_netif_is_netif_up(esp_netif_t* station){check(station==&local_station,"wrong interface checked");return clock_ms>=netif_up_at;}
esp_err_t esp_netif_get_ip_info(esp_netif_t* station,esp_netif_ip_info_t* info){check(station==&local_station,"wrong interface queried");info->ip.addr=clock_ms>=ip_ready_at?1:0;return clock_ms>=ip_query_success_at?ESP_OK:ESP_FAIL;}

uint64_t transport_idle_at=0;
uint64_t now_ms(){return clock_ms;}
unsigned pdMS_TO_TICKS(unsigned value){return value;}
std::vector<unsigned> delays;uint64_t clock_limit=30000;
void vTaskDelay(unsigned value){delays.push_back(value);clock_ms+=value;if(on_loop_delay)on_loop_delay();if(clock_ms>clock_limit)throw std::runtime_error("connection loop exceeded existing bounded schedule");}
bool gatt_candidate_transport_idle(){return clock_ms>=transport_idle_at;}
bool gatt_quiescent(){return true;}
void reap_closed_links(){links.erase(std::remove_if(links.begin(),links.end(),[](const auto& active){return active->cancelled;}),links.end());}
void runtime_close_enrollment(){++enrollment_closes;candidate_deadline=candidate_generation=0;}
void end_unwatched_search(){++watch_checks;}
unsigned discoveries=0,connect_failures=0,setup_failures=0,launch_failures=0,launches=0;bool retain_launched=false;
std::vector<std::string> attempts;
std::vector<uint64_t> attempt_times;
std::string resolved;
// The managed mDNS component's result types. Its calls fail until mdns_init()
// succeeds, as the component's do; a service needs no local responder here
// because only the main registers one.
enum{ESP_IPADDR_TYPE_V4=0,ESP_IPADDR_TYPE_V6=6};
struct esp_ip4_addr_t{uint32_t addr=0;};
struct esp_ip_addr_t{union{esp_ip4_addr_t ip4;uint32_t ip6[4];}u_addr{};uint8_t type=ESP_IPADDR_TYPE_V4;};
struct mdns_txt_item_t{const char* key;const char* value;};
struct mdns_ip_addr_t{esp_ip_addr_t addr;mdns_ip_addr_t* next=nullptr;};
struct mdns_result_t{mdns_result_t* next=nullptr;uint16_t port=0;mdns_txt_item_t* txt=nullptr;uint8_t* txt_value_len=nullptr;size_t txt_count=0;mdns_ip_addr_t* addr=nullptr;};
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(address) unsigned((address)->addr>>24),unsigned((address)->addr>>16&255),unsigned((address)->addr>>8&255),unsigned((address)->addr&255)
uint32_t ipv4(const std::string& text){unsigned a,b,c,d;check(std::sscanf(text.c_str(),"%u.%u.%u.%u",&a,&b,&c,&d)==4,"malformed fixture address");return a<<24|b<<16|c<<8|d;}
struct Service{std::string type,protocol;uint16_t port=0;std::vector<std::pair<std::string,std::string>> txt;std::vector<std::string> addresses;bool ipv6_only=false;};
// Services this board registered, and those other boards answer a query with.
std::vector<Service> registered,heard;
bool mdns_running=false;unsigned mdns_starts=0;esp_err_t mdns_start_error=ESP_OK,mdns_query_error=ESP_OK;int results_held=0;
esp_err_t mdns_init(){if(mdns_running)return ESP_OK;++mdns_starts;if(mdns_start_error==ESP_OK)mdns_running=true;return mdns_start_error;}
esp_err_t mdns_service_add(const char*,const char* type,const char* protocol,uint16_t port,mdns_txt_item_t* txt,size_t count){
    Service service;service.type=type;service.protocol=protocol;service.port=port;for(size_t n=0;n<count;++n)service.txt.emplace_back(txt[n].key,txt[n].value);registered.push_back(service);return ESP_OK;
}
esp_err_t mdns_service_remove(const char* type,const char*){registered.erase(std::remove_if(registered.begin(),registered.end(),[&](const auto& service){return service.type==type;}),registered.end());return ESP_OK;}
char* copied(const std::string& text){return ::strdup(text.c_str());}
esp_err_t mdns_query_ptr(const char* type,const char* protocol,uint32_t timeout,size_t limit,mdns_result_t** results){
    *results=nullptr;if(!mdns_running)return ESP_ERR_INVALID_STATE;
    ++discoveries;discovery_times.push_back(clock_ms);if(mdns_query_error!=ESP_OK)return mdns_query_error;
    clock_ms+=timeout;size_t count=0;auto** tail=results; // Results keep the order of heard.
    for(const auto& service:heard){
        if(service.type!=type||service.protocol!=protocol||count++>=limit)continue;
        auto* result=new mdns_result_t;++results_held;*tail=result;tail=&result->next;result->port=service.port;result->txt_count=service.txt.size();
        result->txt=new mdns_txt_item_t[service.txt.size()];result->txt_value_len=new uint8_t[service.txt.size()];
        for(size_t n=0;n<service.txt.size();++n){result->txt[n]={copied(service.txt[n].first),copied(service.txt[n].second)};result->txt_value_len[n]=uint8_t(service.txt[n].second.size());}
        for(const auto& address:service.addresses){auto* item=new mdns_ip_addr_t;item->next=result->addr;result->addr=item;item->addr.type=service.ipv6_only?ESP_IPADDR_TYPE_V6:ESP_IPADDR_TYPE_V4;item->addr.u_addr.ip4.addr=ipv4(address);}
    }
    return ESP_OK;
}
void mdns_query_results_free(mdns_result_t* results){
    check(mdns_running,"results freed without a running responder");
    while(results){
        auto* result=results;results=result->next;--results_held;
        for(size_t n=0;n<result->txt_count;++n){::free(const_cast<char*>(result->txt[n].key));::free(const_cast<char*>(result->txt[n].value));}
        delete[] result->txt;delete[] result->txt_value_len;while(auto* item=result->addr){result->addr=item->next;delete item;}delete result;
    }
}
std::string random_hex(size_t){return "0";}
int listener=-1;
int fake_socket(int,int,int){return 42;}
int fake_close(int){return 0;}
int fake_getaddrinfo(const char* host,const char* port,const addrinfo* hints,addrinfo** out){
    check(std::string(port)=="7443"&&hints->ai_family==AF_INET&&hints->ai_flags==AI_NUMERICHOST,"endpoint lookup became DNS or changed service");
    resolved=host;static sockaddr address{};static addrinfo result{};result.ai_addr=&address;result.ai_addrlen=sizeof(address);result.ai_family=AF_INET;*out=&result;return 0;
}
void fake_freeaddrinfo(addrinfo*){}
std::set<std::string> unreachable;
bool connect_bounded(int,const sockaddr*,socklen_t){attempts.push_back(resolved);attempt_times.push_back(clock_ms);if(unreachable.count(resolved)){clock_ms+=5000;return false;}if(clock_ms<ip_ready_at||clock_ms<netif_exists_at||clock_ms<netif_up_at||clock_ms<ip_query_success_at){++early_connects;return false;}if(connect_failures){--connect_failures;clock_ms+=5000;return false;}return true;}
struct TlsLink{
    bool setup(const Identity& local,const std::vector<Peer>& peers,bool server,int,model::OctopusId expected={}){
        check(local.der=="validated-leaf"&&!server&&peers.size()==1&&peers[0].id==group.authority&&expected==group.authority,"known endpoint bypassed exact peer setup");
        if(setup_failures){--setup_failures;return false;}return true;
    }
};
struct Connected{};
void launch(std::shared_ptr<TlsLink>,std::string endpoint={},model::OctopusId expected={}){++launches;check(endpoint==attempts.back()&&expected==group.authority,"launch lost selected endpoint or owner");if(launch_failures){--launch_failures;return;}if(retain_launched){auto active=std::make_shared<Active>();active->connection_peer=expected;active->endpoint_hint=std::move(endpoint);std::lock_guard<std::mutex> guard(lock);links.push_back(active);return;}throw Connected{};}
}
namespace amity::consortium {
'''
SUITE = r'''
void reset(){
    initialized=false;status={};identity={};group={};seed={};hostnames={};singleton={};boot={};configuration=0;candidate_passive=false;
    created_tasks=recoveries=group_reads=identity_loads=0;identity_ok=psa_ok=group_ok=true;records.clear();fail_read.clear();platform::recorded_setup_timings.clear();
    clock_limit=30000;clock_ms=transport_idle_at=netif_exists_at=netif_up_at=ip_ready_at=ip_query_success_at=0;early_connects=enrollment_closes=watch_checks=0;discovery_times.clear();on_loop_delay={};delays.clear();discoveries=connect_failures=setup_failures=launch_failures=launches=0;retain_launched=false;attempts.clear();unreachable.clear();warnings.clear();saved_hosts.clear();registered.clear();heard.clear();mdns_running=false;mdns_starts=0;mdns_start_error=mdns_query_error=ESP_OK;attempt_times.clear();links.clear();candidate_deadline=candidate_generation=pending_radio_release=0;radio={};candidate_network_staged=false;network={};
}
void seed_role(Group::Role role){
 seed.role=role;if(role==Group::unclaimed)return;
 seed.consortium=ident<model::ConsortiumId>(1);seed.revision=1;seed.authority=ident<model::OctopusId>(role==Group::coordinator?2:9);
 seed.joining_id=ident<model::OctopusId>(2);if(role==Group::member||role==Group::prepared)seed.peers={{seed.authority,"validated-authority","validated-pin",role==Group::member}};
 records["amity_group/identity"]="same-exact-record";
}
esp_err_t start_runtime(){return runtime_start(ident<model::ConsortiumId>(1),ident<model::OctopusId>(2),ident<model::BootId>(3),1);}
void check_phases(){
 for(const char* stage:{"total","load_group","startup_validation","identity_load"}){
  const auto matches=std::count_if(platform::recorded_setup_timings.begin(),platform::recorded_setup_timings.end(),[&](const auto& row){return std::string(row.area)=="startup"&&std::string(row.entry.stage)==stage&&std::string(row.entry.result)=="ok"&&row.entry.count==(std::string(stage)=="total"?0u:1u);});
  check(matches==1,"startup phase missing, duplicated or falsely counted");
 }
 check(platform::recorded_setup_timings.size()==4,"startup diagnostic capacity/phase count changed");
}
void startup_tests(){
 reset();seed_role(Group::coordinator);
 for(unsigned n=0;n<3;++n)seed.peers.push_back({ident<model::OctopusId>(10+n),"validated-peer",std::string(64,'a'+n),true});
 check(start_runtime()==ESP_OK&&group.peers.size()==3&&status.authority_ready&&created_tasks==1,"main with three secondary Amities failed operational startup");
 {
  for(auto role:{Group::unclaimed,Group::coordinator}){
   reset();seed_role(role);
   check(start_runtime()==ESP_OK,"admission-capable startup failed");
   std::cout<<"admission_role="<<unsigned(role)<<" group_reads="<<group_reads<<" identity_loads="<<identity_loads<<'\n';
   check(group_reads==1&&identity_loads==1&&identity.key_der=="private-key-1","runtime_start repeated validation or lost exact verified identity");
   check(status.initialized&&status.credential_ready&&created_tasks==1,"startup lost operational readiness");
   check(status.authority_ready==(role==Group::coordinator)&&status.coordinator==(role==Group::coordinator)&&!status.member,"main/unclaimed authority changed");check_phases();
  }
  for(auto role:{Group::prepared,Group::member}){
   reset();seed_role(role);
   check(start_runtime()==ESP_OK,"headless operational boot failed");
   check(group_reads==1&&identity_loads==1&&identity.key_der=="private-key-1","headless startup repeated credential work");
   check(status.initialized&&status.credential_ready&&!status.authority_ready&&!status.coordinator&&created_tasks==1,"headless startup changed authority/passivity");
   check(status.member&&candidate_passive,"stored headless role changed");check_phases();
  }
 }
 // Failure before operational readiness remains fail closed for every role.
 for(auto role:{Group::unclaimed,Group::coordinator,Group::prepared,Group::member}){
  for(unsigned failure=0;failure<3;++failure){
   reset();seed_role(role);
   if(failure==0)psa_ok=false;
   if(failure==1)group_ok=false;
   if(failure==2)identity_ok=false;
   check(start_runtime()!=ESP_OK&&recoveries==1&&status.initialized&&status.phase=="recovery_required"&&!status.credential_ready&&!created_tasks,"invalid PSA/group/journal/identity reached operational readiness");
  }
 }
 for(unsigned failure=0;failure<3;++failure){
  reset();seed_role(failure==1?Group::coordinator:Group::member);
  if(failure==0)seed.joining_id=ident<model::OctopusId>(99);
  if(failure==1)seed.authority=ident<model::OctopusId>(99);
  if(failure==2)seed.peers.resize(maximum_roster_peers+1);
  check(start_runtime()!=ESP_OK&&recoveries==1&&!created_tasks&&!status.credential_ready,"headless authority/localID/capacity check lost");
 }
}
void headless_only(){reset();seed_role(Group::member);const auto result=start_runtime();std::cout<<"headless_group_reads="<<group_reads<<" identity_loads="<<identity_loads<<" result="<<result<<'\n';check(result==ESP_OK&&status.initialized&&status.credential_ready&&created_tasks==1,"headless operational startup failed");}
void fresh_public_preflight(){
 const auto local=ident<model::OctopusId>(2);RuntimeStartup startup;
 reset();identity_ok=false;const auto empty=records;
 check(runtime_read_startup(local,startup)==ESP_OK&&startup.role==RuntimeStartup::unclaimed&&group_reads==1&&identity_loads==0&&records==empty,"unclaimed preflight generated identity or changed storage");
 reset();seed_role(Group::member);auto stored=records;
 check(runtime_read_startup(local,startup)==ESP_OK&&startup.role==RuntimeStartup::member&&group_reads==1&&identity_loads==1&&records==stored,"public member preflight failed exact validation");
 seed.role=Group::prepared;
 check(runtime_read_startup(local,startup)==ESP_OK&&startup.role==RuntimeStartup::prepared&&group_reads==2&&identity_loads==2,"public preflight reused an old boot/call cache");
 identity_ok=false;
 check(runtime_read_startup(local,startup)!=ESP_OK&&startup.passive()&&startup.role==RuntimeStartup::recovery_required&&group_reads==3&&identity_loads==3,"invalid identity skipped fresh validation");
 reset();seed_role(Group::member);check(runtime_read_startup(local,startup)==ESP_OK,"pre-start preflight failed");
 check(group_reads==1&&identity_loads==1&&start_runtime()==ESP_OK&&group_reads==2&&identity_loads==2&&identity.key_der=="private-key-2","runtime_start reused a prior public preflight instead of validating its own records");
}
// What the main registers for this member's system, reachable at address.
Service main_service(const std::string& address){
 auto main=group;main.role=Group::coordinator;registered.clear();advertise_group_hint(main);
 check(registered.size()==1&&registered[0].type=="_amity-group"&&registered[0].protocol=="_tcp"&&registered[0].port==7443,"main advertised no single system service");
 auto service=registered[0];service.addresses={address};
 main.role=Group::member;advertise_group_hint(main);check(registered.empty(),"a member still advertises its system");
 return service;
}
void setup_member(bool hint=true){reset();group.role=Group::member;group.authority=ident<model::OctopusId>(9);group.authority_host=hint?"192.0.2.1":"";group.peers={{group.authority,"exact-leaf","exact-pin",true}};identity={ident<model::OctopusId>(8),"validated-leaf","key","pin"};group.consortium=ident<model::ConsortiumId>(1);heard={main_service("192.0.2.2")};}
void run_network(){try{network_loop(nullptr);}catch(const Connected&){return;}catch(const std::exception& error){throw std::runtime_error(std::string(error.what())+" attempts="+std::to_string(attempts.size())+" discoveries="+std::to_string(discoveries)+" launches="+std::to_string(launches));}throw std::runtime_error("loop returned without authenticated transport setup");}
void local_ipv4_tests(){
 for(auto role:{Group::member,Group::prepared}){
  setup_member();group.role=role;candidate_passive=role==Group::prepared;ip_ready_at=300;
  unsigned released=0;pending_radio_release=7;radio.release=[&](uint64_t generation){check(generation==7,"wrong radio released");++released;};candidate_generation=8;candidate_deadline=150;
  run_network();
  std::cout<<"local_ipv4_role="<<unsigned(role)<<" early_tcp="<<early_connects<<" first_tcp_ms="<<attempt_times.front()<<" last_tcp_ms="<<attempt_times.back()<<" mdns="<<discoveries<<'\n';
  check(early_connects==0&&attempts==std::vector<std::string>{"192.0.2.1"}&&attempt_times.front()==300&&discoveries==0,"missing local IPv4 consumed known hint/backoff/discovery");
  check(released==1&&enrollment_closes==1&&delays==std::vector<unsigned>({100,100,100}),"waiting for address blocked radio/deadline work or added a retry schedule");
  const auto spans=std::count_if(platform::recorded_setup_timings.begin(),platform::recorded_setup_timings.end(),[&](const auto& row){return std::string(row.area)=="network"&&std::string(row.entry.stage)=="local_ipv4_wait"&&row.entry.at_ms==300&&row.entry.elapsed_ms==300&&row.peer==group.authority&&std::string(row.entry.result)=="ok";});
  check(spans==1,"address wait did not emit exactly one bounded truthful completion span");
 }
 for(unsigned missing=0;missing<3;++missing){
  setup_member();if(missing==0)netif_exists_at=300;if(missing==1)netif_up_at=300;if(missing==2)ip_query_success_at=300;
  run_network();check(attempt_times.front()==300&&attempts.size()==1&&!early_connects&&!discoveries,"missing/down/query-failed local interface reached TCP");
 }
 setup_member(false);ip_ready_at=300;run_network();
 check(!early_connects&&discovery_times==std::vector<uint64_t>{300}&&attempt_times.front()==2300&&attempts==std::vector<std::string>{"192.0.2.2"},"no-hint member queried before local address or lost bounded discovery");
 setup_member();ip_ready_at=300;connect_failures=1;run_network();
 check(!early_connects&&attempts==std::vector<std::string>({"192.0.2.1","192.0.2.2"})&&attempt_times.front()==300&&attempt_times.back()==8448&&discoveries==1,"genuine post-address connection failure lost original backoff/discovered fallback");
 struct Stopped{};
 for(bool connected:{false,true}){
  setup_member();ip_ready_at=UINT64_MAX;if(connected){auto active=std::make_shared<Active>();active->connection_peer=group.authority;links.push_back(active);}
  unsigned released=0;pending_radio_release=7;radio.release=[&](uint64_t generation){check(generation==7,"wrong radio release while no address");++released;};candidate_generation=8;candidate_deadline=150;
  on_loop_delay=[&]{if(clock_ms>=500)throw Stopped{};};
  try{network_loop(nullptr);}catch(const Stopped&){}
  check(clock_ms==500&&attempts.empty()&&discoveries==0&&released==1&&enrollment_closes==1&&watch_checks==delays.size(),"absent IP blocked bookkeeping or generated TCP/mDNS work");
  check(links.size()==(connected?1u:0u)&&platform::recorded_setup_timings.empty(),"address wait changed existing connection or produced periodic logs");
 }
}
struct Stop{};
// The link task's part: the peer proves its pinned identity, then a completed
// synchronization stores the address that reached it.
void authenticate(const std::shared_ptr<Active>& link){
 {std::lock_guard<std::mutex> guard(lock);link->peer=group.authority;}
 LinkTrace trace;check(finish_synchronization(*link,false,1,trace)&&link->ready,"synchronization did not finish");
}
// Services the member must ignore, all at 192.0.2.50. Each differs from its
// main's own in one way.
std::vector<std::pair<const char*,Service>> decoys(){
 const auto valid=main_service("192.0.2.50");
 auto system=valid,main=valid,port=valid,repeated=valid,ipv6=valid;
 for(auto& item:system.txt)if(item.first=="group")item.second=ident<model::ConsortiumId>(7).str();
 for(auto& item:main.txt)if(item.first=="coordinator")item.second=ident<model::OctopusId>(7).str();
 port.port=443;repeated.txt.push_back(repeated.txt.front());ipv6.ipv6_only=true;
 return {{"another system",system},{"another main",main},{"another port",port},{"a repeated TXT key",repeated},{"no IPv4 address",ipv6}};
}
void discovery_ignores_other_services(){
 setup_member();const auto main=main_service("192.0.2.77");const std::vector<std::string> found{"192.0.2.77"};
 const auto hints=[&](std::vector<Service> services){heard=std::move(services);esp_err_t reported=ESP_OK;return discover_group_hints(group,reported);};
 check(hints({main})==found,"discovery missed the main");
 for(const auto& [difference,service]:decoys()){
  const auto why=std::string("discovery accepted a service with ")+difference;
  check(hints({service}).empty()&&hints({service,main})==found&&hints({main,service})==found,why.c_str());
 }
}
void main_address_changes(){
 // 192.0.2.1 is the saved address. Nothing answers there, or a stranger
 // accepts TCP and later fails pinned TLS; the main has moved to 192.0.2.77.
 for(bool stranger:{false,true}){
  setup_member();retain_launched=true;clock_limit=60000;if(!stranger)unreachable={"192.0.2.1"};
  // The main answers last, so an accepted decoy would be tried before it.
  heard.clear();for(const auto& decoy:decoys())heard.push_back(decoy.second);
  heard.push_back(main_service("192.0.2.77"));
  unsigned outages=0;uint64_t ready_at=0,lost_at=0;
  on_loop_delay=[&]{
   if(links.empty())return;
   const auto link=links.back();
   if(!link->peer&&link->endpoint_hint=="192.0.2.1"){link->cancelled=clock_ms>=attempt_times.back()+2000;return;}
   if(!link->peer){authenticate(link);ready_at=clock_ms;return;}
   if(clock_ms<ready_at+20000)return; // Past the discovery interval.
   if(outages++)throw Stop{};
   check(attempts==std::vector<std::string>({"192.0.2.1","192.0.2.77"})&&links.size()==1,"member did not reach the main's new address, or replaced a healthy connection");
   check(mdns_starts==1&&discoveries==1&&warnings.empty(),"discovery did not start mDNS once and find the main");
   check(group.authority_host=="192.0.2.77"&&saved_hosts==std::vector<std::string>{"192.0.2.77"},"new address was not stored after synchronization");
   link->cancelled=true;lost_at=clock_ms;
  };
  try{network_loop(nullptr);}catch(const Stop&){}
  check(outages==2&&attempts.size()==3&&attempts.back()=="192.0.2.77"&&attempt_times.back()<=lost_at+100&&discoveries==1,"next outage waited for discovery instead of trying the stored address first");
  check(saved_hosts.size()==1&&mdns_starts==1&&!results_held,"unchanged address was stored again, mDNS restarted or results leaked");
 }
}
void discovery_failures_are_logged(){
 // The member retries for as long as the main is away, and logs each different
 // failure once in that outage. mDNS cannot start at first, then hears nothing.
 setup_member();retain_launched=true;unreachable={"192.0.2.1"};heard.clear();mdns_start_error=ESP_ERR_NO_MEM;clock_limit=200000;
 unsigned outages=0,queries=0;uint64_t ready_at=0;
 on_loop_delay=[&]{
  if(!outages&&mdns_starts==3)mdns_start_error=ESP_OK;
  if(!outages&&discoveries==3)unreachable.clear();
  if(outages&&discoveries==queries+2)mdns_query_error=ESP_ERR_NO_MEM;
  if(outages&&discoveries==queries+4)throw Stop{};
  if(links.empty())return;
  const auto link=links.back();
  if(!link->peer){authenticate(link);ready_at=clock_ms;return;}
  // The loop passes several times while connected, which ends the outage.
  if(outages||clock_ms<ready_at+500)return;
  check(mdns_starts==4&&warnings==std::vector<std::string>({"Main discovery failed: ESP_ERR_NO_MEM","Main discovery failed: ESP_ERR_NOT_FOUND"}),"discovery failure was silent or repeated");
  // The next outage begins with the failure the last one ended with.
  ++outages;warnings.clear();unreachable={"192.0.2.1"};link->cancelled=true;queries=discoveries;
 };
 try{network_loop(nullptr);}catch(const Stop&){}
 check(outages==1&&discoveries==queries+4&&warnings==std::vector<std::string>({"Main discovery failed: ESP_ERR_NOT_FOUND","Main discovery failed: ESP_ERR_NO_MEM"}),"a later outage did not log each of its failures once");
}
void implicit_connection_acquisition(){
 setup_member();retain_launched=true;
 check(attempts.empty()&&links.empty(),"connection opened without data demand");
 auto first=std::async(std::launch::async,[&]{ensure_connection(identity,group,"192.0.2.1");});
 auto second=std::async(std::launch::async,[&]{ensure_connection(identity,group,"192.0.2.1");});first.get();second.get();
 check(attempts==std::vector<std::string>{"192.0.2.1"}&&launches==1&&links.size()==1,"simultaneous TLS demand created competing sockets");
 const auto existing=links.front();ensure_connection(identity,group,"192.0.2.2");
 check(attempts.size()==1&&launches==1&&links.front()==existing&&!existing->cancelled,"data demand replaced the pending or established connection");
 existing->peer=group.authority;existing->connection_peer={};ensure_connection(identity,group,"192.0.2.2");
 check(attempts.size()==1&&launches==1,"authenticated connection was not reused after pending ownership cleared");
 existing->cancelled=true;ensure_connection(identity,group,"192.0.2.2");
 check(attempts==std::vector<std::string>({"192.0.2.1","192.0.2.2"})&&launches==2&&links.size()==2,"dead connection prevented implicit acquisition");
 setup_member();retain_launched=true;ensure_connection(identity,group,"192.0.2.1");const auto broken=links.front();broken->tls->available=false;
 check(!broken->cancelled&&!connection_available(group.authority),"known TLS failure remained available until worker cancellation");
 ensure_connection(identity,group,"192.0.2.2");
 check(attempts==std::vector<std::string>({"192.0.2.1","192.0.2.2"})&&launches==2&&links.size()==2&&!broken->cancelled,"known TLS failure prevented implicit acquisition");
 setup_member();retain_launched=true;auto unrelated=std::make_shared<Active>();unrelated->peer=ident<model::OctopusId>(99);links.push_back(unrelated);ensure_connection(identity,group,"192.0.2.1");
 check(attempts.size()==1&&launches==1&&links.size()==2&&!unrelated->cancelled,"unrelated peer was treated as the requested peer's connection");
}
// A network that setup joined lasts as long as the setup connection, unless the
// Amity kept it. A refused return is tried again until it succeeds.
void abandoned_setup_network(){
 struct Stopped{};
 for(int refusals:{-1,0,2}){
  const bool kept=refusals<0;
  reset();candidate_network_staged=!kept;transport_idle_at=300;int returned=0;
  network.rollback=[&]{
   check(clock_ms==uint64_t(300+100*returned),"setup network was returned during its connection or not on the next pass");
   check(candidate_network_staged,"setup network counted as returned before the driver returned it");
   check(std::async(std::launch::async,[]{std::unique_lock<std::mutex> guard(lock,std::try_to_lock);return guard.owns_lock();}).get(),"network driver called with the runtime locked");
   return returned++<refusals?ESP_FAIL:ESP_OK;
  };
  on_loop_delay=[&]{if(clock_ms>=900)throw Stopped{};};
  try{network_loop(nullptr);}catch(const Stopped&){}
  check(returned==refusals+1&&!candidate_network_staged,"abandoned setup network was not returned exactly once");
 }
}
void connection_tests(){
    abandoned_setup_network();
    implicit_connection_acquisition();local_ipv4_tests();discovery_ignores_other_services();main_address_changes();discovery_failures_are_logged();
    setup_member();run_network();check(attempts==std::vector<std::string>{"192.0.2.1"}&&attempt_times.front()==0&&discoveries==0,"known authority waited for blocking mDNS before first attempt");
    check(!mdns_starts&&warnings.empty(),"member started mDNS although the saved address works");
    setup_member(false);run_network();check(attempts==std::vector<std::string>{"192.0.2.2"}&&attempt_times.front()==2000&&discoveries==1,"missing hint lost bounded discovery");
    for(unsigned failure=0;failure<3;++failure){
        setup_member();connect_failures=failure==0;setup_failures=failure==1;launch_failures=failure==2;run_network();
        check(attempts==std::vector<std::string>({"192.0.2.1","192.0.2.2"})&&attempt_times.front()==0&&discoveries==1,"failed IP/connect/TLS attempt suppressed discovered fallback");
        check(delays.size()>=2&&delays[0]>=1000&&delays[0]<1100&&delays[1]==100,"existing backoff or task yielding changed");
    }
    setup_member();group.role=Group::prepared;candidate_passive=true;run_network();check(attempt_times.front()==0,"prepared transaction retained pre-connect discovery wait");
    setup_member();group.role=Group::prepared;candidate_passive=true;transport_idle_at=300;run_network();check(attempt_times.front()==300&&discoveries==0,"IP-first bypassed prepared GATT transport-idle fence");
}
}
int main(){using namespace amity::consortium;try{startup_tests();fresh_public_preflight();connection_tests();std::cout<<"PASS actual startup/connection loop: once-per-call group+identity verification; fresh read-only preflight; role and storage failure fences; pinned IP, then mDNS discovery of a main whose address changed\n";return 0;}catch(const std::exception& error){std::cerr<<"FAIL "<<error.what()<<'\n';return 1;}}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--only', choices=['startup', 'network', 'headless', 'ipv4'])
    args = parser.parse_args()
    source = (ROOT / 'components/consortium/runtime.cpp').read_text()
    actual = ('#define socket amity::consortium::fake_socket\n#define close amity::consortium::fake_close\n#define getaddrinfo amity::consortium::fake_getaddrinfo\n#define freeaddrinfo amity::consortium::fake_freeaddrinfo\n'
              + function(source, 'bool connection_available(')
              + function(source, 'bool connection_authenticated(')
              + function(source, 'void ensure_connection(')
              + next(line for line in source.splitlines(True) if line.startswith('constexpr const char *group_service='))
              + function(source, 'void advertise_group_hint(')
              + function(source, 'std::vector<std::string> discover_group_hints(')
              + function(source, 'bool finish_synchronization(')
              + function(source, 'bool local_ipv4_ready(')
              + function(source, 'void network_loop(')
              + '\n#undef socket\n#undef close\n#undef getaddrinfo\n#undef freeaddrinfo\n'
              + function(source, 'esp_err_t validate_startup(')
              + function(source, 'esp_err_t runtime_read_startup(')
              + function(source, 'esp_err_t runtime_start('))
    suite = SUITE
    if args.only == 'startup':
        suite = suite.replace('startup_tests();fresh_public_preflight();connection_tests();', 'startup_tests();fresh_public_preflight();')
    if args.only == 'headless':
        suite = suite.replace('startup_tests();fresh_public_preflight();connection_tests();', 'headless_only();')
    if args.only == 'ipv4':
        suite = suite.replace('startup_tests();fresh_public_preflight();connection_tests();', 'local_ipv4_tests();')
    if args.only == 'network':
        suite = suite.replace('startup_tests();fresh_public_preflight();connection_tests();', 'connection_tests();')
    with tempfile.TemporaryDirectory(prefix='amity-admission-startup-') as directory:
        cpp, binary = Path(directory) / 'test.cpp', Path(directory) / 'test'
        cpp.write_text(timing_support() + PREFIX + actual + suite)
        includes = ['tests/reset_fakes', 'components/consortium', 'components/consortium/include', 'components/amity_system/include']
        subprocess.run(shlex.split(os.environ.get('CXX', 'c++')) + [
            '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread', '-g', '-fsanitize=address,undefined',
            *['-I' + str(ROOT / path) for path in includes], str(cpp),
            str(ROOT / 'components/consortium/json.cpp'), str(ROOT / 'components/amity_system/model.cpp'), '-o', str(binary)], check=True)
        return subprocess.run([str(binary)], check=False).returncode


if __name__ == '__main__':
    raise SystemExit(main())
