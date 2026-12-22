#!/usr/bin/env python3
"""Exercise actual LAN enrollment through its prepared-member restart boundary."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from setup_timing_support import timing_support
from slice_support import AMITY_CONSORTIUM_SOURCES, function


ROOT = Path(__file__).resolve().parents[1]
PREFIX = r'''
#include "amity/consortium/runtime.hpp"
#include "runtime_persistence.hpp"
#include "amity/consortium/update.hpp"
#include "amity/consortium/credential_types.hpp"
#include <algorithm>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
using namespace amity::consortium;
using amity::consortium::platform::Group;
namespace model=amity::system;
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
template<class T>T ident(unsigned n){char value[33];std::snprintf(value,sizeof(value),"%032x",n);return *T::parse(value);}
template<class T>T random_id(){return ident<T>(90);}
uint64_t clock_ms=100;
uint64_t now_ms(){return clock_ms;}
struct FakeTls {
    bool received_bulk()const{return false;}
    std::vector<std::string> frames;size_t next=0;
    bool receive(std::string& out){if(next==frames.size())return false;out=frames[next++];return true;}
};
struct Active {Session session;FakeTls transport;FakeTls* tls=&transport;model::OctopusId peer;};
std::mutex lock,enrollment_lock,persistence_lock;
Group group;RuntimeStatus status;
std::vector<std::string> events;
bool ack_fails=false,save_fails=false,handoff_fails=false,internal_stack=false;
unsigned handoffs=0,restarts=0;
Group::Role written_role=Group::member;
esp_err_t save_group(const Group& next){check(next.role==written_role,"unexpected group write");events.push_back("group_commit");return save_fails?ESP_FAIL:ESP_OK;}
bool send(Active&,Kind kind,std::string_view payload){
    Json value;JsonError error;check(kind==Kind::enrollment_control&&parse_json(payload,value,error),"invalid enrollment send");
    const auto phase=value.get("phase")->string;events.push_back(phase);
    return phase!="ack"||!ack_fails;
}
void amity::consortium::runtime_close_enrollment(){events.push_back("close_enrollment");}
unsigned pdMS_TO_TICKS(unsigned ms){return ms;}
void vTaskDelay(unsigned ms){check(ms==500,"post-ACK delay changed");events.push_back("delay_500");clock_ms+=ms;}
struct Restart {};
void esp_restart(){check(internal_stack,"restart used the external link stack");events.push_back("restart");++restarts;throw Restart{};}
namespace config_store {
bool with_internal_flash_stack(std::function<void()> action){
    ++handoffs;events.push_back("internal_handoff");if(handoff_fails)return false;
    struct Restore {~Restore(){internal_stack=false;}} restore;
    internal_stack=true;action();return true;
}
}
'''

SUITE = r'''
void configure(Active& active,Group::Role role=Group::prepared,uint64_t commit_revision=3){
    clock_ms=100;group={};status={};events.clear();handoffs=restarts=0;internal_stack=false;
    ack_fails=save_fails=handoff_fails=false;
    written_role=Group::member;
    group.role=role;group.consortium=ident<model::ConsortiumId>(2);group.authority=ident<model::OctopusId>(3);
    group.revision=3;group.authority_host="192.0.2.1";group.join_id=ident<model::JoinId>(22);group.joining_id=ident<model::OctopusId>(4);
    group.join_digest=std::string(64,'a');group.join_hostname="amity-candidate";group.join_revision=3;group.peers.push_back({group.authority,"leaf","pin",role==Group::member});
    active.peer=group.authority;
    LinkScope scope{ident<model::LinkId>(1),group.consortium,group.joining_id,group.authority,group.authority,ident<model::BootId>(6),ident<model::BootId>(5),7};
    HelloFrame hello;hello.consortium_id=scope.consortium_id;hello.octopus_id=scope.peer_id;hello.boot_id=scope.peer_boot_id;hello.config_revision=7;
    check(active.session.authenticate(scope,scope.peer_id,PeerRole::provisional_candidate,false)==Error::none&&active.session.hello(hello)==Error::none,"provisional session did not authenticate");
    const auto incoming=[&](const std::string& payload){
        Envelope e;e.kind=Kind::enrollment_control;e.config_revision=7;e.ttl_ms=2000;return envelope_json(e,payload);
    };
    active.transport.frames={incoming(control_json(group.join_id,group.join_digest,"commit",",\"membership_revision\":\""+std::to_string(commit_revision)+"\""))};
}
bool run(Active& active,bool& rebooted){try{return enroll_lan(active,false);}catch(const Restart&){rebooted=true;return false;}}
void restart_tests(){
    {Active active;configure(active);bool rebooted=false;
     check(!run(active,rebooted)&&rebooted&&restarts==1&&handoffs==1,"prepared member did not restart through the internal handoff");
     check(group.role==Group::member&&status.member&&group.peers.front().active,"restart preceded durable member commitment");
     check(events==std::vector<std::string>({"group_commit","ack","close_enrollment","delay_500","internal_handoff","restart"}),"commit/ACK/restart ordering changed");
     check(clock_ms==600&&!internal_stack,"post-ACK delay or broker lifetime changed");}
    {Active active;configure(active);ack_fails=true;bool rebooted=false;
     check(!run(active,rebooted)&&!rebooted&&!handoffs&&!restarts,"failed ACK authorized a restart");
     check(group.role==Group::member&&events.back()=="ack"&&clock_ms==100,"ACK failure lost durable membership or introduced a restart delay");}
    for(unsigned failure=0;failure<2;++failure){Active active;configure(active,Group::prepared,failure==0?4:3);save_fails=failure==1;bool rebooted=false;
     check(!run(active,rebooted)&&!rebooted&&!handoffs&&!restarts&&std::find(events.begin(),events.end(),"ack")==events.end(),"invalid or failed commitment authorized an ACK/restart");}
    {Active active;configure(active);handoff_fails=true;bool rebooted=false;
     check(!run(active,rebooted)&&!rebooted&&handoffs==1&&!restarts&&!internal_stack,"failed internal handoff used an unsafe restart fallback");
     check(group.role==Group::member&&events.back()=="internal_handoff","handoff failure undid the acknowledged durable member state");}
    {Active active;configure(active,Group::member);bool rebooted=false;
     check(run(active,rebooted)&&!rebooted&&!handoffs&&!restarts,"already committed member unnecessarily restarted");
     check(events.back()=="close_enrollment"&&clock_ms==100,"existing-member completion added a restart delay");}
    {Active active;configure(active);group.join_id={};bool rebooted=false;
     check(!run(active,rebooted)&&!rebooted&&events.empty()&&!handoffs,"unprepared membership authorized a restart");}
    std::cout<<"PASS actual LAN enrollment restart: durable member commit and successful ACK precede unchanged500ms delay/internal-stack handoff; failed ACK/commit/handoff and existing members never restart\n";
}
// Main side: the membership revision advances exactly once when the Amity
// becomes a member. Removals during the join may have advanced it before.
void main_commit(){
    for(uint64_t removals=0;removals<3;++removals)for(bool acknowledged:{true,false}){
        Active active;configure(active);written_role=group.role=Group::coordinator;
        const auto main_id=group.authority,member=ident<model::OctopusId>(4);
        group.revision=2+removals;group.join_revision=3;group.authority_host.clear();group.peers={{member,"leaf","pin",false}};active.peer=member;
        LinkScope scope{ident<model::LinkId>(1),group.consortium,main_id,member,main_id,ident<model::BootId>(6),ident<model::BootId>(5),7};
        HelloFrame hello;hello.consortium_id=scope.consortium_id;hello.octopus_id=member;hello.boot_id=scope.peer_boot_id;hello.config_revision=7;
        active.session=Session{};check(active.session.authenticate(scope,member,PeerRole::provisional_candidate,false)==Error::none&&active.session.hello(hello)==Error::none,"joining session did not authenticate");
        const auto digest=group.join_digest;const auto pending=group.join_id;
        const auto ack=[&]{Envelope e;e.kind=Kind::enrollment_control;e.config_revision=7;e.ttl_ms=2000;return envelope_json(e,control_json(pending,digest,"ack",",\"membership_revision\":\"3\""));};
        active.transport.frames.clear();if(acknowledged)active.transport.frames={ack()};
        check(enroll_lan(active,true)==acknowledged,"main commit result changed");
        check(group.revision==3+removals&&status.membership_revision==group.revision&&group.peers.front().active,"a new member did not advance the membership revision once");
        if(!acknowledged){ // The Amity connects again and confirms the commit it already saved.
            check(bool(group.join_id)&&events==std::vector<std::string>({"group_commit","commit"}),"an unconfirmed commit ended the join");
            active.transport.frames.push_back(ack());check(enroll_lan(active,true),"repeated commit failed");
            check(group.revision==3+removals,"a repeated commit advanced the membership revision again");
        }
        check(!group.join_id&&!group.joining_id&&group.join_digest.empty()&&group.join_hostname.empty()&&!group.join_revision,"a finished join was kept");
    }
    std::cout<<"PASS actual main-side enrollment: a join that outlives removals of other Amities completes and advances the membership once\n";
}
int main(){try{restart_tests();main_commit();return 0;}catch(const std::exception& error){std::cerr<<"FAIL "<<error.what()<<'\n';return 1;}}
'''


def main():
    source = (ROOT / 'components/consortium/runtime.cpp').read_text()
    actual = function(source, 'std::string control_json(') + function(source, 'bool enroll_lan(')
    with tempfile.TemporaryDirectory(prefix='amity-enrollment-restart-') as directory:
        directory = Path(directory)
        (directory / 'esp_err.h').write_text('#pragma once\nusing esp_err_t=int;constexpr int ESP_OK=0,ESP_FAIL=-1;\n')
        cpp = directory / 'test.cpp'
        binary = directory / 'test'
        cpp.write_text(timing_support() + PREFIX + actual + SUITE)
        sources = AMITY_CONSORTIUM_SOURCES + [ROOT / 'components/amity_system/model.cpp']
        subprocess.run(shlex.split(os.environ.get('CXX', 'c++')) +
                       ['-std=c++17', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                        '-I' + str(directory), '-I' + str(ROOT / 'components/consortium'), '-I' + str(ROOT / 'components/consortium/include'),
                        '-I' + str(ROOT / 'components/amity_system/include')] +
                       [str(path) for path in sources] + [str(cpp), '-o', str(binary)], check=True)
        return subprocess.run([str(binary)], check=False).returncode


if __name__ == '__main__':
    raise SystemExit(main())
