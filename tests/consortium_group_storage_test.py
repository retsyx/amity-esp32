#!/usr/bin/env python3
"""Actual group storage and persisted-state passive-startup regressions."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
from slice_support import AMITY_CONSORTIUM_SOURCES, function

ROOT = Path(__file__).resolve().parents[1]
PREFIX = r'''
#include "amity/consortium/session.hpp"
#include "controller_policy.hpp"
#include "hex.hpp"
#include "setup_timing.hpp"
#include "amity/consortium/hostname.hpp"
#include <algorithm>
#include <cassert>
#include <iostream>
#include <map>
using namespace amity::consortium;
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_ERR_INVALID_STATE=1,ESP_ERR_NVS_NOT_FOUND=2,ESP_ERR_INVALID_SIZE=3,ESP_ERR_INVALID_ARG=4,PSA_SUCCESS=0;
int psa_crypto_init(){return PSA_SUCCESS;}
template<class T>T ident(unsigned n){char text[33];snprintf(text,sizeof(text),"%032x",n);return *T::parse(text);}
std::string replace(std::string s,std::string_view a,std::string_view b){auto at=s.find(a);assert(at!=std::string::npos);s.replace(at,a.size(),b);return s;}
std::map<std::string,std::string> records;std::string fail_write;std::vector<std::string> writes;
namespace amity::consortium::platform {
int read_record(const char* space,const char* key,std::string& out,size_t cap){auto it=records.find(std::string(space)+"/"+key);if(it==records.end())return ESP_ERR_NVS_NOT_FOUND;if(it->second.size()>cap)return ESP_ERR_INVALID_SIZE;out=it->second;return ESP_OK;}
int write_record(const char* space,const char* key,std::string_view value){writes.emplace_back(key);if(fail_write==key)return ESP_ERR_INVALID_STATE;records[std::string(space)+"/"+key]=value;return ESP_OK;}
// Certificate/secret generation is outside this storage/parser regression.
bool certificate(std::string_view leaf,model::OctopusId id,std::string& pin){pin=std::string(64,leaf.size()==1024?leaf.front():'a');return id&&!leaf.empty();}
bool pinned_leaf(std::string_view leaf,model::OctopusId id,std::string_view pin){std::string derived;return certificate(leaf,id,derived)&&derived==pin;}
int load_identity(model::OctopusId id,Identity& out,bool=false){out.id=id;return ESP_OK;}
'''
MIDDLE = r'''
}
using namespace amity::consortium::platform;
struct RuntimeStartup {
 enum Role{unclaimed,coordinator,member,prepared,recovery_required};Role role=unclaimed;
 model::ConsortiumId consortium_id;model::OctopusId authority_id;uint64_t membership_revision=0;
 std::string osd_name=model::amity_osd_name();
 bool passive()const{return role==member||role==prepared||role==recovery_required;}
};
'''
SUITE = r'''
int main(){
 const auto consortium=ident<model::ConsortiumId>(1);
 const auto local=ident<model::OctopusId>(5),coordinator=ident<model::OctopusId>(3);RuntimeStartup startup;
 records.clear();assert(runtime_read_startup(local,startup)==ESP_OK&&startup.role==RuntimeStartup::unclaimed);
 Group group;group.role=Group::member;group.consortium=consortium;group.authority=coordinator;group.revision=1;group.authority_host="192.0.2.1";group.join_id=ident<model::JoinId>(10);group.joining_id=local;group.join_digest=std::string(64,'e');group.join_revision=1;group.osd_name="amity3";group.peers.push_back({coordinator,"leaf",std::string(64,'a'),true});
 records.clear();assert(save_group(group)==ESP_OK);const auto clean=records["amity_group/state"];Group loaded;
 records["amity_group/identity"]="same";
 assert(runtime_read_startup(local,startup)==ESP_OK&&startup.role==RuntimeStartup::member&&startup.authority_id==coordinator&&startup.osd_name=="amity3");
 // Its main may still give up a join it has not committed.
 {auto waiting=group;waiting.role=Group::prepared;waiting.peers[0].active=false;assert(save_group(waiting)==ESP_OK&&load_group(loaded)==ESP_OK&&loaded.osd_name=="amity3");assert(runtime_read_startup(local,startup)==ESP_OK&&startup.role==RuntimeStartup::prepared&&startup.osd_name=="amity");}
 // A member always has a name of its own, and never the main's.
 for(const auto* name:{"","amity","amity5","Player"}){
  auto unnamed=group;unnamed.osd_name=name;assert(save_group(unnamed)==ESP_ERR_INVALID_ARG);
  records["amity_group/state"]=replace(clean,*name?"\"amity3\"":",\"osd_name\":\"amity3\"",*name?"\""+std::string(name)+"\"":"");assert(load_group(loaded)==ESP_ERR_INVALID_STATE);
 }
 group.join_hostname="living-room";records.clear();writes.clear();assert(save_group(group)==ESP_OK&&writes==std::vector<std::string>({"state"}));assert(records["amity_group/state"].find("\"join_hostname\":\"living-room\"")!=std::string::npos);assert(load_group(loaded)==ESP_OK&&loaded.join_hostname=="living-room");
 records["amity_group/state"]=replace(records["amity_group/state"],"living-room","Living Room");assert(load_group(loaded)==ESP_ERR_INVALID_STATE);
 group={};group.role=Group::coordinator;group.consortium=consortium;group.authority=coordinator;group.revision=1;
 for(unsigned n=0;n<3;++n)group.peers.push_back({ident<model::OctopusId>(20+n),std::string(1024,'b'+n),std::string(64,'b'+n),true,model::amity_osd_name(2+n)});
 records.clear();assert(save_group(group)==ESP_OK);const auto full=records["amity_group/state"];
 assert(full.size()>6144&&load_group(loaded)==ESP_OK&&loaded.peers.size()==3);
 for(size_t n=0;n<3;++n)assert(loaded.peers[n].id==group.peers[n].id&&loaded.peers[n].der==group.peers[n].der&&loaded.peers[n].pin==group.peers[n].pin&&loaded.peers[n].osd_name==group.peers[n].osd_name);
 // A pending join keeps its revision while removals of other Amities advance
 // the membership; it is never more than one ahead.
 {auto pending=group;pending.join_id=ident<model::JoinId>(11);pending.joining_id=group.peers[2].id;pending.join_digest=std::string(64,'f');pending.join_revision=5;pending.peers[2].active=false;
  for(uint64_t revision=3;revision<9;++revision){pending.revision=revision;assert(save_group(pending)==ESP_OK&&load_group(loaded)==(revision>=4?ESP_OK:ESP_ERR_INVALID_STATE));}
  assert(loaded.revision==8&&loaded.join_revision==5&&loaded.joining_id==pending.joining_id);
  pending.joining_id=ident<model::OctopusId>(99);assert(save_group(pending)==ESP_OK&&load_group(loaded)==ESP_ERR_INVALID_STATE);
  records["amity_group/state"]=full;}
 assert(runtime_read_startup(coordinator,startup)==ESP_OK&&startup.role==RuntimeStartup::coordinator&&startup.osd_name=="amity");
 for(const auto* name:{"","amity","amity2","amity5"}){auto wrong=group;wrong.peers[2].osd_name=name;assert(save_group(wrong)==ESP_ERR_INVALID_ARG&&records["amity_group/state"]==full);}
 for(const auto* name:{"amity","amity2","amity5"}){records["amity_group/state"]=replace(full,"amity4",name);assert(load_group(loaded)==ESP_ERR_INVALID_STATE);}
 records["amity_group/state"]=replace(full,",\"osd_name\":\"amity4\"","");assert(load_group(loaded)==ESP_ERR_INVALID_STATE);
 records["amity_group/state"]=full;
 group.peers.push_back({ident<model::OctopusId>(23),"leaf",std::string(64,'a'),true});
 assert(save_group(group)==ESP_ERR_INVALID_ARG&&records["amity_group/state"]==full);
 auto overfull=full;overfull.pop_back();overfull.pop_back();
 overfull+=",{\"id\":\""+group.peers.back().id.str()+"\",\"leaf\":\"6c656166\",\"pin\":\""+std::string(64,'a')+"\",\"active\":true}]}";
 records["amity_group/state"]=overfull;assert(load_group(loaded)==ESP_ERR_INVALID_STATE);
 std::cout<<"PASS membership storage: three maximum-size peer leaves and their CEC names round-trip; every member has a name of its own; fourth rejected without overwriting committed roster\n";
}
'''


def main():
    credentials = (ROOT / 'components/consortium/credentials.cpp').read_text()
    runtime = (ROOT / 'components/consortium/runtime.cpp').read_text()
    actual = function(credentials, 'esp_err_t load_group(Group &out)') + function(credentials, 'esp_err_t save_group(const Group &g)')
    startup = function(runtime, 'esp_err_t validate_startup(') + function(runtime, 'esp_err_t runtime_read_startup(model::OctopusId local,RuntimeStartup &out)')
    with tempfile.TemporaryDirectory(prefix='amity-group-storage-') as directory:
        cpp, binary = Path(directory) / 'test.cpp', Path(directory) / 'test'
        cpp.write_text(PREFIX + actual + MIDDLE + startup + SUITE)
        sources = AMITY_CONSORTIUM_SOURCES + [ROOT / 'components/amity_system/model.cpp']
        subprocess.run(shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++17', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined'] +
                       ['-I' + str(ROOT / p) for p in ('components/consortium', 'components/consortium/include', 'components/amity_system/include')] +
                       [str(cpp)] + [str(p) for p in sources] + ['-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
