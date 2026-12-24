// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#include "amity/consortium/json.hpp"
#include "amity/consortium/session.hpp"
#include "amity/consortium/settings.hpp"
#include "amity/consortium/radio.hpp"
#include "amity/consortium/owned_intent.hpp"
#include "amity/consortium/bootstrap.hpp"
#include "amity/consortium/update.hpp"
#include "setup_gesture.hpp"
#include "../components/consortium/controller_policy.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
using namespace amity::consortium;
namespace m=amity::system;
template<class T>T ident(unsigned n){char text[33];std::snprintf(text,sizeof(text),"%032x",n);return *T::parse(text);}
std::string read(const std::string &p){std::ifstream f(p);assert(f);std::stringstream s;s<<f.rdbuf();return s.str();}
std::string replace(std::string s,std::string_view before,std::string_view after){auto p=s.find(before);assert(p!=std::string::npos);s.replace(p,before.size(),after);return s;}
void json_tests(){
    Json out;JsonError err;
    for(const auto &s:{"{}","[]","{\"a\":[1,true,false,null,\"text\"]}","{\"a\":\"\\ud83d\\udc19\"}","18446744073709551615"})assert(parse_json(s,out,err));
    for(const auto &s:{"", "{\"a\":1,\"a\":2}","{\"a\":1,\"\\u0061\":2}","{\"a\":\"\\u0000\"}","{\"a\":\"\\ud800\"}","{\"a\":\"\\udfff\"}","{} false","01","-1","1.5","1e2","18446744073709551616","[1,]","{\"a\":1,}"})assert(!parse_json(s,out,err));
    assert(!parse_json(std::string("{\"a\":\"")+char(0xc0)+char(0x80)+"\"}",out,err));
    assert(!parse_json(std::string("{\"a\":\"")+char(0xed)+char(0xa0)+char(0x80)+"\"}",out,err));
    assert(!parse_json(std::string("{}\0",3),out,err));
    assert(!parse_json(std::string(14,'[')+"1"+std::string(14,']'),out,err));
    std::string many="[0";for(int i=0;i<256;++i)many+=",0";many+="]";assert(!parse_json(many,out,err));
}
void frame_tests(std::string_view body){
    const auto bytes=frame(body);assert(!bytes.empty());
    for(size_t split=0;split<=bytes.size();++split){FrameReader reader;size_t used=0;auto r=reader.feed(bytes.data(),split,used,100);assert(used==split);assert(r==(split==bytes.size()?FrameReader::Result::frame:FrameReader::Result::incomplete));if(split<bytes.size()){r=reader.feed(bytes.data()+split,bytes.size()-split,used,101);assert(r==FrameReader::Result::frame);}assert(reader.body()==body);}
    FrameReader reader;size_t used;uint8_t zero[]={0,0,0,0};assert(reader.feed(zero,4,used,0)==FrameReader::Result::invalid_length);assert(reader.feed(zero,4,used,1)==FrameReader::Result::failed);
    reader.reset();uint8_t big[]={0,0,32,1};assert(reader.feed(big,4,used,0)==FrameReader::Result::invalid_length);
    reader.reset();assert(reader.feed(bytes.data(),1,used,0)==FrameReader::Result::incomplete);assert(reader.check_deadline(2000)==FrameReader::Result::timed_out);
    reader.reset();for(uint64_t i=0;i<10;++i)assert(reader.feed(bytes.data()+i,1,used,i*1000)==FrameReader::Result::incomplete);assert(reader.check_deadline(10000)==FrameReader::Result::timed_out);
    reader.reset();auto two=bytes;two.insert(two.end(),bytes.begin(),bytes.end());assert(reader.feed(two.data(),two.size(),used,0)==FrameReader::Result::frame);assert(used==bytes.size());reader.reset();assert(reader.feed(two.data()+used,two.size()-used,used,1)==FrameReader::Result::frame);
    const auto bulk=frame(body,true);assert(bulk.size()==bytes.size()&&(bulk[0]&0x80)!=0);
    for(size_t split=0;split<=bulk.size();++split){reader.reset();assert(reader.feed(bulk.data(),split,used,0)==(split==bulk.size()?FrameReader::Result::frame:FrameReader::Result::incomplete));if(split<bulk.size())assert(reader.feed(bulk.data()+split,bulk.size()-split,used,1)==FrameReader::Result::frame);assert(reader.bulk()&&reader.body()==body);}
    reader.reset();assert(reader.feed(bulk.data(),4,used,0)==FrameReader::Result::incomplete&&reader.bulk());
    assert(reader.check_deadline(29999)==FrameReader::Result::incomplete&&reader.check_deadline(30000)==FrameReader::Result::timed_out);
    reader.reset();assert(reader.feed(bulk.data(),4,used,0)==FrameReader::Result::incomplete);
    assert(reader.feed(bulk.data()+4,1,used,20000)==FrameReader::Result::incomplete&&reader.feed(bulk.data()+5,1,used,40000)==FrameReader::Result::incomplete);
    assert(reader.check_deadline(60000)==FrameReader::Result::timed_out); // Progress never renews the frame bound.
    reader.reset();assert(reader.feed(bulk.data(),bulk.size(),used,0)==FrameReader::Result::frame);reader.reset();
    assert(reader.feed(bytes.data(),4,used,1)==FrameReader::Result::incomplete&&!reader.bulk()&&reader.check_deadline(2001)==FrameReader::Result::timed_out);
    reader.reset();assert(reader.feed(bulk.data(),1,used,0)==FrameReader::Result::incomplete&&!reader.bulk()&&reader.check_deadline(2000)==FrameReader::Result::timed_out); // Incomplete prefixes retain the ordinary bound.
}

LinkScope scope(){return {ident<m::LinkId>(1),ident<m::ConsortiumId>(2),ident<m::OctopusId>(3),ident<m::OctopusId>(4),ident<m::OctopusId>(4),ident<m::BootId>(5),ident<m::BootId>(6),7};}
HelloFrame hello(const LinkScope& s){HelloFrame h;h.consortium_id=s.consortium_id;h.octopus_id=s.peer_id;h.boot_id=s.peer_boot_id;h.config_revision=s.config_revision;return h;}
bool with_intent(Envelope& e,const m::OwnedIntent& intent){JsonError error;e.intent=intent;return parse_json(owned_intent_json(intent),e.payload,error);}
Envelope envelope(const LinkScope& s){Envelope e;e.config_revision=s.config_revision;e.ttl_ms=10000;e.kind=Kind::device_status;JsonError detail;assert(parse_json("{\"hostname\":\"member\"}",e.payload,detail));return e;}
std::string packet(const LinkScope&,Kind kind,const std::string& payload){return std::string("{\"config_revision\":\"7\",\"kind\":\"")+kind_name(kind)+"\",\"ttl_ms\":1000,\"payload\":"+payload+"}";}
m::OwnedIntent action(const LinkScope& s){m::OwnedIntent x;x.kind=m::OwnedIntentKind::activity;x.target={{s.consortium_id,s.local_id,0,m::Side::back},"Player"};x.generation=1;x.selected=true;x.source=x.target;return x;}
void envelope_tests(const std::string& body){
    Envelope out;assert(parse_envelope(body,out)==Error::none);m::OwnedIntent decoded;
    const auto* arguments=out.payload.get("arguments");
    assert(arguments&&closed(*arguments,{"selected","source_changed","source","audio","display","switch_device","input","repair","reselect","aliases"}));
    assert(parse_owned_intent(out.payload,decoded)==Error::none&&decoded.kind==m::OwnedIntentKind::activity&&decoded.selected&&!decoded.repair);
    assert(parse_envelope(replace(body,"\"repair\":false","\"repair\":true"),out)==Error::none);
    assert(parse_owned_intent(out.payload,decoded)==Error::none&&decoded.repair);
    auto input=action(scope());input.display=m::QualifiedDeviceName{{scope().consortium_id,scope().peer_id,1,m::Side::front},"TV"};
    const auto selected=packet(scope(),Kind::scoped_intent,owned_intent_json(input));Envelope routed;
    assert(parse_envelope(selected,routed)==Error::none&&parse_owned_intent(routed.payload,decoded)==Error::none&&decoded.display==input.display);
    input.display->port.consortium_id=ident<m::ConsortiumId>(99);assert(parse_envelope(packet(scope(),Kind::scoped_intent,owned_intent_json(input)),routed)==Error::invalid_message);
    auto key=action(scope());key.kind=m::OwnedIntentKind::key_edges;key.edge_count=1;key.edges[0]={4,true};
    Json key_payload;JsonError key_error;assert(parse_json(owned_intent_json(key),key_payload,key_error));
    assert(closed(key_payload,{"generation","action","arguments"})&&closed(*key_payload.get("arguments"),{"edges"}));
    assert(parse_owned_intent(key_payload,decoded)==Error::none&&decoded.edge_count==1&&decoded.edges[0].key==4&&decoded.edges[0].down);
    key.edges[0].down=false;assert(parse_json(owned_intent_json(key),key_payload,key_error));
    assert(closed(key_payload,{"generation","action","arguments"})&&closed(*key_payload.get("arguments"),{"edges"}));
    assert(parse_owned_intent(key_payload,decoded)==Error::none&&decoded.edge_count==1&&decoded.edges[0].key==4&&!decoded.edges[0].down);
    assert(parse_envelope(replace(body,"\"repair\":false","\"obsolete_repair\":false"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"ttl_ms\":1000","\"ttl_ms\":0"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"config_revision\":\"7\"","\"config_revision\":7"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"config_revision\":\"7\"","\"config_revision\":\"07\""),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"kind\":\"scoped_intent\"","\"kind\":\"raw_cec\""),out)==Error::unsupported_kind);
    assert(parse_envelope(replace(body,"\"repair\":false","\"repair\":1"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"reselect\":false","\"reselect\":1"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"reselect\":false","\"obsolete_reselect\":false"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"repair\":false","\"repair\":false,\"toggle\":true"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"ttl_ms\":1000","\"ttl_ms\":1000,\"extra\":false"),out)==Error::invalid_message);
    assert(parse_envelope(replace(body,"\"ttl_ms\":1000","\"ttl_ms\":1000,\"ttl_ms\":10"),out)==Error::invalid_message);
}
void session_tests(){
    const auto s=scope();auto h=hello(s);Session session;auto e=envelope(s);e.kind=Kind::scoped_intent;auto intent=action(s);assert(with_intent(e,intent));
    assert(session.authenticate(s,ident<m::OctopusId>(99),PeerRole::coordinator,true)==Error::identity_conflict);assert(session.authenticate(s,s.peer_id,PeerRole::coordinator,true)==Error::none);assert(session.admit(e,0,0)==Error::not_ready);
    assert(session.hello(h)==Error::none);assert(session.synchronized(7,true,false)==Error::not_ready);assert(session.synchronized(8,true,true)==Error::stale_config);assert(session.synchronized(7,true,true)==Error::none);
    assert(session.admit(e,100,101)==Error::none);assert(session.admit(e,100,102)==Error::none);
    // An authenticated current original controller needs no renewed grant,
    // including after an idle interval beyond the previous grant period.
    assert(session.admit(e,5100,5100)==Error::none);
    assert(session.admit(e,5100,5000)==Error::invalid_message&&session.admit(e,5100,15100)==Error::invalid_message);
    for(unsigned n=0;n<1;++n){auto bad=e;switch(n){case 0:bad.config_revision=8;break;}assert(session.admit(bad,5200,5200)!=Error::none);}
    intent.kind=m::OwnedIntentKind::key_edges;intent.edge_count=1;intent.edges[0]={4,true};assert(with_intent(e,intent));assert(session.admit(e,5200,5200)==Error::none);
    assert(session.admit(e,5200,15200)==Error::invalid_message);
    intent.edges[0].down=false;assert(with_intent(e,intent));assert(session.admit(e,5700,5700)==Error::none);
    session.disconnect();assert(session.admit(e,6000,6000)==Error::not_ready);
    assert(session.authenticate(s,s.peer_id,PeerRole::coordinator,false)==Error::none&&session.hello(h)==Error::none);assert(session.admit(e,0,0)==Error::unauthorized_role);
    auto unknown=s;unknown.peer_boot_id={};assert(session.authenticate(unknown,s.peer_id,PeerRole::coordinator,true)==Error::none&&session.hello(h)==Error::none&&session.scope().peer_boot_id==s.peer_boot_id);
}
void owner_activity_selection_tests(){
    auto request=action(scope());request.target.osd_name.clear();Json value;JsonError detail;m::OwnedIntent decoded;
    for(bool selected:{false,true})for(bool repair:{false,true})for(bool reselect:{false,true}){
        request.selected=selected;request.repair=repair;request.reselect=reselect;request.activity_step=true;
        assert(parse_json(owned_intent_json(request),value,detail)&&parse_owned_intent(value,decoded)==Error::none);
        assert(decoded.selected==selected&&decoded.repair==repair&&decoded.reselect==reselect&&decoded.source==request.source&&!decoded.activity_step);
        assert(!value.get("activity_step"));
    }
    value.object.emplace_back("activity_step",Json{});assert(parse_owned_intent(value,decoded)==Error::invalid_message);
    for(auto kind:{m::OwnedIntentKind::power,m::OwnedIntentKind::source_input,m::OwnedIntentKind::switch_input,m::OwnedIntentKind::announce_active_source,m::OwnedIntentKind::query_audio,m::OwnedIntentKind::standby_wire}){
        request.kind=kind;assert(owned_intent_json(request).empty());
    }
    Json unknown;assert(parse_json("{\"unknown\":{}}",unknown,detail)&&!valid_owned_result(unknown));
}
void equipment_alias_tests(){
    auto request=action(scope());const auto other=scope().peer_id;Json value;JsonError detail;m::OwnedIntent decoded;Envelope out;
    const auto parses=[&]{return parse_envelope(packet(scope(),Kind::scoped_intent,owned_intent_json(request)),out)==Error::none&&parse_owned_intent(out.payload,decoded)==Error::none;};
    assert(parses()&&decoded.aliases.empty());
    // The longest message: four roles with six other names each, and names
    // that double in size when quoted.
    const std::string name(14,'"');const auto port=[&](unsigned n){return m::CecPortRef{scope().consortium_id,other,static_cast<uint8_t>(n%amity::max_tentacles),n&1?m::Side::front:m::Side::back};};
    request.target.osd_name=name;for(auto* role:{&request.source,&request.audio,&request.display,&request.switch_device})*role=m::QualifiedDeviceName{port(0),name};
    request.generation=UINT64_MAX;
    for(size_t n=0;n<m::max_equipment_aliases;++n)request.aliases.push_back({{port(n),name},m::EquipmentRole::switch_device});
    assert(frame(packet(scope(),Kind::scoped_intent,owned_intent_json(request))).size());
    assert(parses()&&decoded.aliases==request.aliases);
    request.aliases.push_back(request.aliases.front());assert(!parses());
    for(const auto role:{m::EquipmentRole::source,m::EquipmentRole::audio,m::EquipmentRole::display,m::EquipmentRole::switch_device}){
        request.aliases={{{port(0),"TV"},role}};assert(parses()&&decoded.aliases==request.aliases);
    }
    request.aliases[0].name.osd_name.clear();assert(!parses());
    request.aliases={{{port(0),"TV"},m::EquipmentRole::display}};request.aliases[0].name.port.consortium_id=ident<m::ConsortiumId>(99);assert(!parses());
    request.aliases={{{port(0),"TV"},m::EquipmentRole::display}};
    assert(parse_json(replace(owned_intent_json(request),"\"role\":\"display\"","\"role\":\"speaker\""),value,detail)&&parse_owned_intent(value,decoded)==Error::invalid_message);
    request.aliases.clear();assert(parse_json(owned_intent_json(request),value,detail));
    *value.get("arguments")->get("aliases")=Json{};assert(parse_owned_intent(value,decoded)==Error::invalid_message);
    // Only an activity names equipment to keep on.
    request.kind=m::OwnedIntentKind::context;assert(parse_json(owned_intent_json(request),value,detail)&&!value.get("arguments")->get("aliases"));
}
void raw_key_edge_tests(){
    auto key=action(scope());key.kind=m::OwnedIntentKind::key_edges;key.edge_count=2;key.edges={{{0,true},{0,false}}};
    Json value;JsonError detail;m::OwnedIntent decoded;
    assert(parse_json(owned_intent_json(key),value,detail)&&parse_owned_intent(value,decoded)==Error::none);
    assert(decoded.edge_count==2&&decoded.edges[0].key==0&&decoded.edges[0].down&&!decoded.edges[1].down&&!decoded.target.port.octopus_id);
    assert(closed(value,{"generation","action","arguments"}));
    auto bad=value;bad.object.emplace_back("target",Json{});assert(parse_owned_intent(bad,decoded)==Error::invalid_message);
    for(const auto& edges:{std::string("[]"),std::string("[{\"key\":0,\"down\":true},{\"key\":1,\"down\":false}]"),
        std::string("[{\"key\":0,\"down\":false},{\"key\":0,\"down\":true}]"),std::string("[{\"key\":0,\"down\":true},{\"key\":0,\"down\":true}]"),
        std::string("[{\"key\":256,\"down\":true}]"),std::string("[{\"key\":0,\"down\":1}]"),std::string("[{\"key\":0,\"down\":true,\"repeat\":true}]"),
        std::string("[{\"key\":0,\"down\":true},{\"key\":0,\"down\":false},{\"key\":0,\"down\":false}]")}){
        assert(parse_json("{\"generation\":\"1\",\"action\":\"key_edges\",\"arguments\":{\"edges\":"+edges+"}}",bad,detail));
        assert(parse_owned_intent(bad,decoded)==Error::invalid_message);
    }
    for(const auto* old:{"key_down","key_up"}){
        assert(parse_json("{\"generation\":\"1\",\"action\":\""+std::string(old)+"\",\"arguments\":{\"key\":0}}",bad,detail));
        assert(parse_owned_intent(bad,decoded)==Error::invalid_message);
    }
}
void synchronization_tests(){
    const auto original=scope();JsonError detail;
    const auto payload=[&](std::string_view phase,uint64_t revision){return "{\"round_id\":\""+ident<m::MessageId>(120).str()+"\",\"phase\":\""+std::string(phase)+"\",\"config_revision\":\""+std::to_string(revision)+"\"}";};
    const auto encoded=packet(original,Kind::synchronization,payload("begin",8));Envelope begin;
    assert(parse_envelope(encoded,begin)==Error::none&&begin.kind==Kind::synchronization);
    model::MessageId round;std::string phase;uint64_t target=0;
    assert(parse_synchronization(begin.payload,round,phase,target)==Error::none&&round==ident<m::MessageId>(120)&&phase=="begin"&&target==8);
    assert(synchronization_json(round,phase,target)==payload("begin",8));
    assert(synchronization_json({},phase,target).empty()&&synchronization_json(round,"retry",target).empty()&&synchronization_json(round,phase,0).empty());
    for(const auto phase:{"begin","ack","reject","advance"})assert(parse_envelope(packet(original,Kind::synchronization,payload(phase,8)),begin)==Error::none);
    for(const auto invalid:{"0","08","18446744073709551616"})assert(parse_envelope(packet(original,Kind::synchronization,replace(payload("begin",8),"\"8\"","\""+std::string(invalid)+"\"")),begin)==Error::invalid_message);
    assert(parse_envelope(packet(original,Kind::synchronization,payload("retry",8)),begin)==Error::invalid_message);
    assert(parse_envelope(replace(encoded,"\"phase\":\"begin\"","\"phase\":\"begin\",\"extra\":true"),begin)==Error::invalid_message);
    assert(parse_envelope(replace(encoded,ident<m::MessageId>(120).str(),std::string(32,'0')),begin)==Error::invalid_message);
    assert(parse_envelope(encoded,begin)==Error::none);
    const auto start=[&](Session& value,PeerRole role=PeerRole::coordinator,bool active=true){
        auto sc=original;if(role==PeerRole::actuator)sc.coordinator_id=sc.local_id;
        assert(value.authenticate(sc,sc.peer_id,role,active)==Error::none&&value.hello(hello(sc))==Error::none);
    };
    Session member;start(member);
    assert(member.state()==ConnectionState::synchronizing&&member.admit(begin,100,100)==Error::none);
    for(const auto revision:{6u,8u,99u}){auto barrier=begin;barrier.config_revision=revision;assert(member.admit(barrier,100,100)==Error::none);}
    auto ordinary=envelope(original);ordinary.config_revision=8;assert(member.admit(ordinary,100,100)==Error::stale_config);
    for(unsigned field=0;field<3;++field){auto bad=begin;switch(field){
        case 0:bad.ttl_ms=0;break;
        case 1:bad.ttl_ms=10001;break;
        case 2:bad.config_revision=0;break;
    }assert(member.admit(bad,100,100)!=Error::none);}
    assert(member.admit(begin,100,99)==Error::invalid_message&&member.admit(begin,100,1100)==Error::invalid_message);
    assert(member.admit(begin,100,100)==Error::none);
    assert(member.synchronized(7,true,true)==Error::none);
    assert(member.begin_synchronization(8)==Error::none);
    auto expected=original;expected.config_revision=8;
    assert(member.scope()==expected&&member.state()==ConnectionState::synchronizing);
    assert(member.begin_synchronization(8)==Error::none); // Same-revision retry keeps the authenticated stream.
    assert(member.begin_synchronization(7)==Error::stale_config&&member.begin_synchronization(0)==Error::stale_config&&member.scope()==expected);
    assert(member.admit(begin,100,101)==Error::none);
    auto stale_work=envelope(original);stale_work.kind=Kind::scoped_intent;
    assert(with_intent(stale_work,action(original)));
    assert(member.admit(stale_work,100,101)==Error::stale_config);
    assert(member.discard_synchronization_frame(stale_work,100,101)==Error::none&&member.discard_synchronization_frame(stale_work,100,101)==Error::none);
    assert(member.state()==ConnectionState::synchronizing&&member.scope()==expected);
    assert(member.discard_stale(stale_work,100,101)==Error::not_ready);
    auto current_work=stale_work;current_work.config_revision=8;
    assert(member.admit(current_work,100,101)==Error::unauthorized_role&&member.discard_synchronization_frame(current_work,100,101)==Error::none);
    assert(member.admit(current_work,100,101)==Error::unauthorized_role); // Discard never changes operational admission.
    assert(member.discard_synchronization_frame(begin,100,101)==Error::unsupported_kind);
    assert(member.discard_synchronization_frame(stale_work,100,99)==Error::invalid_message&&member.discard_synchronization_frame(stale_work,100,10100)==Error::invalid_message);
    for(const auto revision:{0u,9u}){auto invalid=stale_work;invalid.config_revision=revision;assert(member.discard_synchronization_frame(invalid,100,101)==Error::stale_config);}
    auto rollback=begin;assert(parse_json(payload("begin",7),rollback.payload,detail));assert(member.admit(rollback,100,101)==Error::stale_config);
    auto positive=envelope(expected);positive.kind=Kind::scoped_intent;assert(with_intent(positive,action(expected)));
    assert(member.admit(positive,100,101)==Error::unauthorized_role);
    auto status=envelope(expected);assert(member.admit(status,100,101)==Error::none);
    assert(member.synchronized(7,true,true)==Error::stale_config&&member.synchronized(8,true,true)==Error::none);
    assert(member.admit(positive,100,101)==Error::none);
    assert(member.discard_synchronization_frame(stale_work,100,101)==Error::not_ready);
    member.restrict_management();assert(member.begin_synchronization(8)==Error::not_ready&&member.synchronized(8,true,true)==Error::not_ready);
    member.restrict_lifecycle();assert(member.begin_synchronization(8)==Error::not_ready&&member.admit(begin,100,101)==Error::unauthorized_role);
    Session management;start(management);assert(management.synchronized(7,true,true)==Error::none);management.restrict_management();assert(management.admit(begin,100,100)==Error::unauthorized_role&&management.begin_synchronization(8)==Error::not_ready);
    assert(management.discard_synchronization_frame(stale_work,100,101)==Error::not_ready);
    Session controller;start(controller,PeerRole::actuator);assert(controller.begin_synchronization(8)==Error::none);
    for(const auto role:{PeerRole::coordinator,PeerRole::actuator}){
        Session value;start(value,role);
        for(const auto phase:{"begin","ack","reject","advance"}){auto message=begin;assert(parse_json(payload(phase,8),message.payload,detail));
            const bool coordinator_phase=std::string_view(phase)=="begin"||std::string_view(phase)=="advance";
            assert(value.admit(message,100,100)==(coordinator_phase==(role==PeerRole::coordinator)?Error::none:Error::unauthorized_role));
        }
    }
    for(const auto role:{PeerRole::coordinator,PeerRole::provisional_candidate}){Session passive;start(passive,role,false);assert(passive.begin_synchronization(8)==Error::not_ready&&passive.admit(begin,100,100)==Error::unauthorized_role);}
    Session negotiating;assert(negotiating.authenticate(original,original.peer_id,PeerRole::coordinator,true)==Error::none&&negotiating.begin_synchronization(8)==Error::not_ready);
}
void logical_session_restart_tests(){
    const auto original=scope();Session session;
    assert(session.authenticate(original,original.peer_id,PeerRole::coordinator,true)==Error::none);
    assert(session.hello(hello(original))==Error::none&&session.synchronized(7,true,true)==Error::none);
    auto remembered=envelope(original);
    assert(session.admit(remembered,100,100)==Error::none);
    const auto logical_link=ident<m::LinkId>(143);
    assert(session.begin_synchronization(7,logical_link)==Error::none);
    auto expected=original;expected.link_id=logical_link;
    assert(session.scope()==expected&&session.state()==ConnectionState::synchronizing);
    assert(session.admit(remembered,100,101)==Error::none); // Hostname metadata remains admissible during synchronization.
    auto positive=envelope(expected);positive.kind=Kind::scoped_intent;
    assert(with_intent(positive,action(expected)));
    assert(session.admit(positive,100,101)==Error::unauthorized_role);
    assert(session.synchronized(7,true,true)==Error::none&&session.admit(positive,100,101)==Error::none);
    auto foreign=positive;foreign.config_revision=6;assert(session.admit(foreign,100,102)==Error::stale_config);
    assert(session.begin_synchronization(7,logical_link)==Error::identity_conflict&&session.scope()==expected&&session.state()==ConnectionState::ready);
    assert(session.begin_synchronization(6,ident<m::LinkId>(145))==Error::stale_config&&session.scope()==expected);
    assert(session.begin_synchronization(8,ident<m::LinkId>(145))==Error::none);
    expected.link_id=ident<m::LinkId>(145);expected.config_revision=8;
    assert(session.scope()==expected&&session.state()==ConnectionState::synchronizing);
}
void original_controller_tests(){
    using namespace amity::consortium::platform;const auto local=ident<m::OctopusId>(2);Group group;assert(!original_controller(group,local));group.role=Group::coordinator;group.authority=local;assert(original_controller(group,local)&&!original_controller(group,ident<m::OctopusId>(3)));
    for(auto role:{Group::member,Group::prepared}){group.role=role;assert(!original_controller(group,local));}
}
void live_configuration_tests(){
    const auto old=scope();Session session;JsonError detail;
    const auto start=[&](Session& value,PeerRole role=PeerRole::coordinator){
        assert(value.authenticate(old,old.peer_id,role,true)==Error::none&&value.hello(hello(old))==Error::none&&value.synchronized(old.config_revision,true,true)==Error::none);
    };
    start(session);
    auto status=envelope(old);assert(session.admit(status,100,100)==Error::none);
    for(auto invalid:{0u,6u,7u})assert(session.advance_configuration(invalid)==Error::stale_config);
    assert(session.advance_configuration(8)==Error::none);
    auto current=old;current.config_revision=8;assert(session.scope()==current&&session.state()==ConnectionState::ready);
    assert(session.discard_stale(status,100,101)==Error::none); // Obsolete observations are discarded without executing them.
    status.config_revision=8;assert(session.admit(status,100,101)==Error::none);
    auto intent=envelope(current);intent.kind=Kind::scoped_intent;
    assert(with_intent(intent,action(current)));
    assert(session.admit(intent,101,101)==Error::none); // Current synchronized authority is sufficient.
    assert(with_intent(intent,action(current)));assert(session.admit(intent,101,102)==Error::none);
    auto stale=envelope(old);stale.payload=status.payload;
    assert(session.admit(stale,100,102)==Error::stale_config);
    assert(session.discard_stale(stale,100,102)==Error::none&&session.discard_stale(stale,100,102)==Error::none);
    assert(session.discard_stale(stale,100,103)==Error::none);
    stale.config_revision=8;assert(session.admit(stale,100,103)==Error::none);

    for(auto invalid:{0u,8u,9u}){stale.config_revision=invalid;assert(session.discard_stale(stale,100,103)==Error::stale_config);}
    stale.config_revision=7;
    for(unsigned field=0;field<2;++field){auto bad=stale;switch(field){
        case 0:bad.ttl_ms=0;break;
        case 1:bad.ttl_ms=10001;break;
    }assert(session.discard_stale(bad,100,103)!=Error::none);}
    assert(session.discard_stale(stale,100,99)==Error::invalid_message&&session.discard_stale(stale,100,10100)==Error::invalid_message);
    auto foreign=envelope(old);foreign.kind=Kind::scoped_intent;auto target=action(old);target.target.port.octopus_id=old.peer_id;
    assert(with_intent(foreign,target));assert(session.discard_stale(foreign,100,103)==Error::target_not_local);
    target=action(old);assert(with_intent(foreign,target));
    assert(session.discard_stale(foreign,100,103)==Error::none); // Discarding obsolete work grants no execution authority.
    // A live configuration advance only moves forward.
    const auto advance_to=[](uint64_t revision){return "{\"round_id\":\""+ident<m::MessageId>(130).str()+"\",\"phase\":\"advance\",\"config_revision\":\""+std::to_string(revision)+"\"}";};
    auto advance=envelope(current);advance.kind=Kind::synchronization;
    assert(parse_json(advance_to(9),advance.payload,detail)&&session.admit(advance,100,104)==Error::none);
    assert(parse_json(advance_to(8),advance.payload,detail)&&session.admit(advance,100,104)==Error::stale_config);
    Session management;start(management);management.restrict_management();auto update=envelope(old);update.kind=Kind::update_begin;assert(management.admit(update,100,104)==Error::none);
    assert(management.advance_configuration(8)==Error::not_ready); // Different firmware remains update-capable, never operational.
    Session actuator;start(actuator,PeerRole::actuator);assert(actuator.advance_configuration(8)==Error::none);
    assert(parse_json(advance_to(9),advance.payload,detail)&&actuator.admit(advance,100,104)==Error::unauthorized_role); // Only the coordinator advances.
    auto wrong_role=foreign;assert(actuator.discard_stale(wrong_role,100,104)==Error::unauthorized_role);
    Session named;start(named,PeerRole::actuator);assert(named.advance_configuration(8)==Error::none);
    auto name=envelope(old);name.kind=Kind::device_status;assert(parse_json("{\"hostname\":\"member\"}",name.payload,detail));assert(named.discard_stale(name,100,104)==Error::none);
    // A change can overtake a member's answer, which does not depend on it.
    // Every other check still applies, and requests keep their revision.
    for(auto kind:{Kind::update_result,Kind::log_result,Kind::settings_result}){
        auto answer=envelope(old);answer.kind=kind;if(kind==Kind::log_result)answer.log_chunk=LogChunk{};
        assert(actuator.admit(answer,100,104)==Error::none&&session.admit(answer,100,104)==Error::unauthorized_role);
        assert(actuator.admit(answer,100,99)==Error::invalid_message&&actuator.admit(answer,100,10100)==Error::invalid_message);
        for(auto invalid:{0u,9u}){answer.config_revision=invalid;assert(actuator.admit(answer,100,104)==Error::stale_config);}
    }
    for(auto kind:{Kind::update_begin,Kind::update_install,Kind::update_abort,Kind::log_request,Kind::settings_read,Kind::settings_write}){
        auto request=envelope(old);request.kind=kind;assert(session.admit(request,100,104)==Error::stale_config);
    }
    session.restrict_lifecycle();assert(session.advance_configuration(9)==Error::not_ready&&session.discard_stale(stale,100,104)==Error::not_ready);
    Session negotiating;assert(negotiating.authenticate(old,old.peer_id,PeerRole::coordinator,true)==Error::none);assert(negotiating.advance_configuration(8)==Error::not_ready);
}
void hello_profile_tests(){
    auto value=hello(scope());value.firmware_identity=std::string(64,'a');
    HelloFrame parsed;
    for(uint8_t count=1;count<=4;++count)for(uint8_t mask=0;mask<32;++mask){
        value.supported_tentacles=count;value.configured_tentacles_mask=mask;const auto body=hello_json(value);
        if(mask<(1u<<count)){assert(!body.empty()&&parse_hello(body,parsed)==Error::none);assert(parsed.supported_tentacles==count&&parsed.configured_tentacles_mask==mask);}
        else assert(body.empty());
    }
    value.supported_tentacles=4;value.configured_tentacles_mask=0;
    const auto all_unassigned=hello_json(value);assert(parse_hello(all_unassigned,parsed)==Error::none&&parsed.configured_tentacles_mask==0);
    for(const auto &body:{replace(all_unassigned,"\"supported_tentacles\":4", "\"supported_tentacles\":0"),replace(all_unassigned,"\"supported_tentacles\":4", "\"supported_tentacles\":5"),replace(all_unassigned,"\"supported_tentacles\":4", "\"supported_tentacles\":\"4\""),replace(all_unassigned,"\"configured_tentacles_mask\":0", "\"configured_tentacles_mask\":16"),replace(all_unassigned,"\"configured_tentacles_mask\":0", "\"configured_tentacles_mask\":true"),replace(all_unassigned,",\"supported_tentacles\":4", ""),replace(all_unassigned,",\"configured_tentacles_mask\":0", "")})assert(parse_hello(body,parsed)==Error::invalid_message);
    auto unknown=all_unassigned;unknown.pop_back();unknown+=",\"unknown\":true}";assert(parse_hello(unknown,parsed)==Error::invalid_message);
    Session session;auto sc=scope();assert(session.authenticate(sc,sc.peer_id,PeerRole::coordinator,true)==Error::none);
    value.supported_tentacles=1;value.configured_tentacles_mask=2;assert(session.hello(value)==Error::invalid_message);
    value.supported_tentacles=5;value.configured_tentacles_mask=0;assert(hello_json(value).empty()&&session.hello(value)==Error::invalid_message);
    value.supported_tentacles=4;value.configured_tentacles_mask=0;assert(session.hello(value)==Error::none);
}
void adapter_index_tests(){
    Json value;JsonError detail;const auto s=scope();
    DeviceSettingsWrite write,parsed_write;write.expected_boot=s.local_boot_id;write.expected_revision=1;write.changes.push_back({3,"2.0.0.0"});
    assert(parse_json(device_settings_write_json(write),value,detail)&&parse_device_settings_write(value,parsed_write)==Error::none);
    value.get("changes")->array[0].get("tentacle_id")->integer=4;assert(parse_device_settings_write(value,parsed_write)==Error::invalid_message);
    const auto snapshot="{\"boot_id\":\""+s.local_boot_id.str()+"\",\"settings_revision\":\"1\",\"hostname_revision\":\"1\",\"hostname\":\"amity\",\"adapters\":[{\"tentacle_id\":3,\"name\":\"HDMI adapter 4\",\"configured\":true,\"default_front_physical_address\":\"2.0.0.0\",\"observed_front_physical_address\":null,\"effective_front_physical_address\":null}]}";
    assert(parse_json(snapshot,value,detail)&&valid_settings_snapshot(value));
    value.get("adapters")->array[0].get("tentacle_id")->integer=4;assert(!valid_settings_snapshot(value));
}
void owned_snapshot_name_tests(){
    // A member caches whatever non-NUL bytes a CEC device returns in Set OSD
    // Name. Every report it encodes must pass the main's envelope decoder.
    const auto decode=[](const std::string& name,bool resolved){
        m::OwnedAdapterSnapshot report;report.ready=true;report.devices.push_back({m::Side::back,name,4,4,0x1000,1,resolved});
        Envelope out;assert(parse_envelope(packet(scope(),Kind::scoped_result,"{\"snapshot\":"+owned_snapshot_json(report)+"}"),out)==Error::none);
        m::OwnedAdapterSnapshot decoded;assert(parse_owned_snapshot(*out.payload.get("snapshot"),decoded)&&decoded.devices.size()==1&&decoded.devices[0].logical_address==4);
        return decoded.devices[0];
    };
    // Control bytes, DEL and bytes that are not UTF-8 name nothing the main can
    // address; the device travels as unresolved.
    for(const auto& name:{std::string("Apple\nTV"),std::string("A\tB"),std::string("Apple\x7fTV"),std::string("T\xe9l\xe9"),std::string("AVR\xff\xff"),std::string("\x01")})
        for(bool resolved:{true,false}){const auto device=decode(name,resolved);assert(!device.resolved&&device.osd_name.empty());}
    for(const auto& name:{std::string("Apple TV"),std::string("T\xc3\xa9l\xc3\xa9"),std::string("a\"b\\c")}){const auto device=decode(name,true);assert(device.resolved&&device.osd_name==name);}
}
void owned_snapshot_wire_tests(){
    // The fullest report: every address of both wires, all values at their widest.
    m::OwnedAdapterSnapshot report;report.adapter=3;report.front_address=14;report.back_address=11;report.front_physical_address=0xf321;
    report.discovery_generation=report.thefts=UINT32_MAX;report.volume=127;
    for(const auto side:{m::Side::front,m::Side::back})for(uint8_t address=0;address<15;++address){
        report.devices.push_back({side,std::string(14,'"'),address,255,0xffff,0xffffff,true});
        report.neighbors.push_back({side,address,uint16_t(0xfff0+address),bool(address&1)});
    }
    const auto body=packet(scope(),Kind::scoped_result,"{\"snapshot\":"+owned_snapshot_json(report)+"}");
    assert(frame(body).size());Envelope out;assert(parse_envelope(body,out)==Error::none);
    m::OwnedAdapterSnapshot decoded;assert(parse_owned_snapshot(*out.payload.get("snapshot"),decoded));
    assert(decoded.front_address==14&&decoded.back_address==11&&decoded.front_physical_address==0xf321&&decoded.thefts==UINT32_MAX&&decoded.devices.size()==30&&decoded.neighbors.size()==30);
    for(size_t i=0;i<30;++i){const auto& sent=report.neighbors[i];const auto& got=decoded.neighbors[i];
        assert(got.side==sent.side&&got.logical_address==sent.logical_address&&got.physical_address==sent.physical_address&&got.amity==sent.amity);}
    const auto rejected=[&](auto change){Json bad=*out.payload.get("snapshot");change(bad);return !parse_owned_snapshot(bad,decoded);};
    assert(rejected([](Json& v){v.get("neighbors")->array[1].get("logical_address")->integer=0;}));
    assert(rejected([](Json& v){v.get("neighbors")->array[0].get("logical_address")->integer=15;}));
    assert(rejected([](Json& v){v.get("neighbors")->array[0].get("physical_address")->integer=65536;}));
    assert(rejected([](Json& v){*v.get("neighbors")=Json{};}));
    for(const auto* key:{"front_address","back_address"})assert(rejected([&](Json& v){v.get(key)->integer=16;}));
    assert(rejected([](Json& v){v.get("front_physical_address")->integer=65536;}));
    assert(rejected([](Json& v){v.get("thefts")->integer=uint64_t(UINT32_MAX)+1;}));
}
void saved_name_transport_tests(){
    // Activity and context intents carry saved names to every member. Each name
    // the main admits must pass the member's decoder, and no other name may.
    for(const auto& name:{std::string("Apple TV"),std::string("T\xc3\xa9l\xc3\xa9"),std::string("T\xe9l\xe9"),std::string("Wohnzimmer \xc3"),std::string("AVR\xff\xff")}){
        auto intent=action(scope());intent.source=m::QualifiedDeviceName{{scope().consortium_id,scope().peer_id,0,m::Side::back},name};
        Envelope out;assert(intent.source->valid()==(parse_envelope(packet(scope(),Kind::scoped_intent,owned_intent_json(intent)),out)==Error::none));
    }
}
void update_tests() {
    const std::string request="\"request_id\":\""+ident<m::MessageId>(40).str()+"\"",base=request+",\"release_id\":\"0.1.56-dev\"";
    const auto chunk="{"+base+",\"offset\":\"0\",\"data_hex\":\"0001\",\"chunk_sha256\":\""+std::string(64,'b')+"\"}";
    const auto valid=[&](Kind kind,const std::string& body){Json j;JsonError e;return parse_json(body,j,e)&&valid_update(kind,j);};
    assert(!valid(Kind::update_chunk,chunk));
    Envelope rejected;assert(parse_envelope(packet(scope(),Kind::update_chunk,chunk),rejected)==Error::invalid_message);
    // The manifest names the release; begin carries nothing else beside it.
    const auto begin="{"+request+",\"canonical_manifest\":\"{}\",\"signature_hex\":\"\"}";
    assert(valid(Kind::update_begin,begin));
    assert(!valid(Kind::update_begin,begin.substr(0,begin.size()-1)+",\"validate_only\":true}"));
    assert(!valid(Kind::update_begin,begin.substr(0,begin.size()-1)+",\"release_id\":\"0.1.56-dev\"}"));
    {Json document;JsonError detail;assert(parse_json(begin,document,detail));
     document.get("canonical_manifest")->string=std::string(4096,'a');assert(valid_update(Kind::update_begin,document));
     document.get("canonical_manifest")->string.push_back('a');assert(!valid_update(Kind::update_begin,document));}
    assert(!valid(Kind::update_begin,replace(begin,"\"signature_hex\":\"\"","\"signature_hex\":\"ff\"")));
    const auto stage="{"+base+",\"phase\":\"stage\"}";
    assert(valid(Kind::update_install,stage)&&!valid(Kind::update_install,"{"+base+"}")&&!valid(Kind::update_install,"{"+request+",\"phase\":\"stage\"}"));
    assert(!valid(Kind::update_install,stage.substr(0,stage.size()-1)+",\"image_sha256\":\""+std::string(64,'a')+"\"}"));
    assert(!valid(Kind::update_install,replace(stage,"stage","install")));
    assert(!valid(Kind::update_install,stage.substr(0,stage.size()-1)+",\"reboot_delay_ms\":\"0\"}"));
    const auto activate=replace(stage,"stage","activate");
    assert(!valid(Kind::update_install,activate));
    for(const auto delay:{"0","1","9999","10000","14999","15000"})assert(valid(Kind::update_install,activate.substr(0,activate.size()-1)+",\"reboot_delay_ms\":\""+delay+"\"}"));
    for(const auto delay:{"","00","01","15001","99999","-1","1.0","18446744073709551616"})assert(!valid(Kind::update_install,activate.substr(0,activate.size()-1)+",\"reboot_delay_ms\":\""+delay+"\"}"));
    assert(!valid(Kind::update_install,activate.substr(0,activate.size()-1)+",\"reboot_delay_ms\":0}"));
    assert(valid(Kind::update_abort,"{"+base+"}")&&!valid(Kind::update_abort,"{"+base+",\"reason\":\"timeout\"}")&&!valid(Kind::update_abort,"{"+request+"}"));
    const auto result="{"+request+",\"stage\":\"staged\"}";
    for(const auto* stage:{"ready","staged","installing","aborted","rejected"})assert(valid(Kind::update_result,replace(result,"staged",stage)));
    for(const auto* stage:{"progress","status",""})assert(!valid(Kind::update_result,replace(result,"staged",stage)));
    assert(!valid(Kind::update_result,result.substr(0,result.size()-1)+",\"offset\":\"2048\"}"));
    assert(!valid(Kind::update_result,result.substr(0,result.size()-1)+",\"error\":\"\"}"));
    for(auto role:{PeerRole::coordinator,PeerRole::actuator,PeerRole::provisional_candidate}) {
        auto sc=scope();Session session;auto h=hello(sc);assert(session.authenticate(sc,sc.peer_id,role,true)==Error::none);
        assert(session.hello(h)==Error::none);
        auto e=envelope(sc);e.kind=Kind::update_begin;
        assert(session.admit(e,100,100)!=Error::none); // Never before synchronization.
        const auto synchronized=session.synchronized(7,true,true);
        if(role==PeerRole::provisional_candidate) {assert(session.admit(e,100,100)!=Error::none);continue;}
        assert(synchronized==Error::none);
        assert(session.admit(e,100,100)==(role==PeerRole::coordinator?Error::none:Error::unauthorized_role));
        e.kind=Kind::update_result;
        assert(session.admit(e,100,100)==(role==PeerRole::coordinator?Error::unauthorized_role:Error::none));
    }
    {auto sc=scope();Session management;auto peer=hello(sc);
     assert(management.authenticate(sc,sc.peer_id,PeerRole::coordinator,true)==Error::none&&management.hello(peer)==Error::none&&management.synchronized(7,true,true)==Error::none);management.restrict_management();auto message=envelope(sc);message.kind=Kind::update_begin;assert(management.admit(message,0,0)==Error::none);
     for(auto kind:{Kind::scoped_intent,Kind::settings_write,Kind::synchronization}){message.kind=kind;assert(management.admit(message,0,0)!=Error::none);}}
}
void binary_update_tests(){
    const auto begin=ident<m::MessageId>(40);
    std::string image;for(unsigned n=0;n<2048;++n)image+=char(n);
    const uint64_t offset=0x0102030405060708ULL;
    const auto encoded=encode_update_chunk(begin,offset,image);
    assert(encoded.size()==24+image.size()&&encoded.substr(24)==image);
    for(unsigned n=0;n<8;++n)assert(uint8_t(encoded[16+n])==n+1);
    UpdateChunk decoded;
    assert(decode_update_chunk(encoded,decoded)&&decoded.begin_id==begin&&decoded.offset==offset&&decoded.bytes==image);
    for(size_t n=0;n<=24;++n)assert(!decode_update_chunk(std::string_view(encoded).substr(0,n),decoded));
    assert(!decode_update_chunk(encoded+"x",decoded));
    auto invalid=encoded;invalid.replace(0,16,16,'\0');assert(!decode_update_chunk(invalid,decoded));
    invalid=encoded;invalid.replace(16,8,8,'\xff');assert(!decode_update_chunk(invalid,decoded));
    assert(encode_update_chunk({},0,image).empty()&&encode_update_chunk(begin,0,{}).empty());
    assert(encode_update_chunk(begin,0,image+"x").empty()&&encode_update_chunk(begin,UINT64_MAX,"x").empty());
    auto e=envelope(scope());e.kind=Kind::update_chunk;
    const auto binary=update_chunk_envelope(e,encoded);
    assert(binary.size()==40+image.size()&&binary.substr(0,4)=="AFU1"&&binary.substr(40)==image);
    frame_tests(binary);
    Envelope received;assert(parse_envelope(binary,received)==Error::none);
    assert(received.kind==Kind::update_chunk&&received.config_revision==e.config_revision&&received.ttl_ms==e.ttl_ms);
    assert(received.update_chunk&&received.update_chunk->begin_id==begin&&received.update_chunk->offset==offset&&received.update_chunk->bytes==image);
    for(size_t n=0;n<=40;++n)assert(parse_envelope(std::string_view(binary).substr(0,n),received)!=Error::none);
    assert(parse_envelope(binary+"x",received)==Error::invalid_message);
    invalid=binary;invalid[3]='2';assert(parse_envelope(invalid,received)==Error::invalid_message);
    invalid=binary;invalid.replace(16,16,16,'\0');assert(parse_envelope(invalid,received)==Error::invalid_message);
    for(uint32_t ttl:{0u,10001u,UINT32_MAX}){
        invalid=binary;for(unsigned n=0;n<4;++n)invalid[12+n]=char(ttl>>(24-n*8));
        assert(parse_envelope(invalid,received)==Error::invalid_message);
        auto expired=e;expired.ttl_ms=ttl;assert(update_chunk_envelope(expired,encoded).empty());
    }
    assert(update_chunk_envelope(e,{}).empty());
    auto wrong_kind=e;wrong_kind.kind=Kind::update_begin;assert(update_chunk_envelope(wrong_kind,encoded).empty());
    assert(parse_envelope(update_chunk_envelope(e,encode_update_chunk(begin,0,std::string_view(image).substr(0,1))),received)==Error::none);
    assert(received.update_chunk->bytes==std::string(1,'\0'));

    assert(parse_envelope(binary,received)==Error::none);
    Session session;const auto sc=scope();
    assert(session.authenticate(sc,sc.peer_id,PeerRole::coordinator,true)==Error::none&&session.hello(hello(sc))==Error::none);
    assert(session.admit(received,100,100)==Error::unauthorized_role);
    assert(session.discard_synchronization_frame(received,100,100)==Error::none);
    assert(session.synchronized(7,true,true)==Error::none&&session.admit(received,100,100)==Error::none);
    assert(session.admit(e,100,100)==Error::invalid_message); // No typed chunk bypass.
    for(unsigned n=0;n<1;++n){
        auto stale=received;
        switch(n){case 0:stale.config_revision=8;break;}
        Envelope parsed;assert(parse_envelope(update_chunk_envelope(stale,encoded),parsed)==Error::none);
        assert(session.admit(parsed,100,100)!=Error::none);
    }
    assert(session.advance_configuration(8)==Error::none);
    assert(session.admit(received,100,100)==Error::stale_config&&session.discard_stale(received,100,100)==Error::none);
    auto malformed=received;malformed.update_chunk.reset();assert(session.discard_stale(malformed,100,100)==Error::invalid_message);
}
void radio_and_gesture_tests(){
    RadioArbiter radio;assert(radio.request(RadioMode::consortium_candidate,0,180000)==RadioResult::unavailable);radio.remote_reconnect_running(true);assert(radio.request(RadioMode::consortium_inviter,0,180000,false)==RadioResult::cancelling);auto r=radio.reservation();assert(radio.request(RadioMode::remote_pairing,1,10000)==RadioResult::busy);assert(radio.cleanup_complete(r.generation-1,2)==RadioResult::stale);assert(radio.cleanup_complete(r.generation,100)==RadioResult::granted);assert(radio.external_matter_will_open(200,60000,false)==RadioResult::cancelling);r=radio.reservation();assert(radio.cleanup_complete(r.generation,300)==RadioResult::granted);radio.matter_ble_active(true);assert(radio.release(r.generation,400)==RadioResult::busy);radio.matter_ble_active(false);assert(radio.release(r.generation,500)==RadioResult::cancelling);r=radio.reservation();assert(radio.cleanup_complete(r.generation,501)==RadioResult::granted&&radio.remote_may_reconnect());
    using G=device_settings::SetupGesture;using Button=device_settings::SetupGestureButton;
    auto gesture=[](uint64_t duration){Button b;assert(b.update(false,0)==G::none);assert(b.update(false,50)==G::none);assert(b.update(true,100)==G::none);assert(b.update(true,150)==G::none);assert(b.update(false,100+duration)==G::none);return b.update(false,150+duration);};
    assert(gesture(2999)==G::initial_matter);assert(gesture(3000)==G::consortium);assert(gesture(9999)==G::consortium);
    // Add and reset share the accepted physical press edge. Release debounce
    // cannot promote a sub-ten-second hold or extend Add beyond ten seconds.
    assert(gesture(10000)==G::factory_reset);assert(gesture(10049)==G::factory_reset);assert(gesture(10050)==G::factory_reset);
    Button held;assert(held.update(false,0)==G::none);assert(held.update(false,50)==G::none);assert(held.update(true,100)==G::none);assert(held.update(true,150)==G::none);assert(held.update(true,3150)==G::none);assert(held.update(true,10099)==G::none);assert(held.next_check_ms(10099)==1);assert(held.update(true,10100)==G::factory_reset);assert(held.update(true,10150)==G::none);assert(held.update(false,10200)==G::none);assert(held.update(false,10250)==G::none);
    Button delayed;assert(delayed.update(false,0)==G::none);assert(delayed.update(false,50)==G::none);assert(delayed.update(true,100)==G::none);assert(delayed.update(true,250)==G::none);assert(delayed.next_check_ms(250)==9850);assert(delayed.update(true,10100)==G::factory_reset);
    Button bootheld;assert(bootheld.update(true,0)==G::none);assert(bootheld.update(true,50)==G::none);assert(bootheld.update(true,20000)==G::none);assert(bootheld.update(false,20001)==G::none);assert(bootheld.update(false,20051)==G::none);
}
void bootstrap_tests(){
    using R=BootstrapRecords::Result;BootstrapRecords records;records.connect(5);
    assert(records.fragment(4,1,8,0,"abcd")==R::stale);assert(records.fragment(5,1,4097,0,"abcd")==R::invalid);
    assert(records.fragment(5,1,8,4,"efgh")==R::invalid); // A record starts at offset zero.
    assert(records.fragment(5,1,8,0,"abcd")==R::incomplete);
    assert(records.fragment(5,1,8,0,"abcd")==R::invalid&&records.fragment(5,2,8,4,"efgh")==R::invalid&&records.fragment(5,1,9,4,"efgh")==R::invalid);
    assert(records.fragment(5,1,8,4,"efgh")==R::complete&&records.request()=="abcdefgh");
    assert(records.fragment(5,2,4,0,"next")==R::invalid); // No new record while one is being processed.
    records.finish();assert(records.request().empty()&&records.fragment(5,2,4,0,"next")==R::complete);
    records.disconnect();records.connect(6);assert(records.fragment(5,3,8,0,"abcdefgh")==R::stale);
}

int main(int argc,char** argv){assert(argc==2);(void)argv;const auto power=packet(scope(),Kind::scoped_intent,owned_intent_json(action(scope())));json_tests();frame_tests(power);envelope_tests(power);hello_profile_tests();adapter_index_tests();owned_snapshot_name_tests();owned_snapshot_wire_tests();saved_name_transport_tests();session_tests();owner_activity_selection_tests();equipment_alias_tests();raw_key_edge_tests();synchronization_tests();logical_session_restart_tests();live_configuration_tests();update_tests();binary_update_tests();original_controller_tests();radio_and_gesture_tests();bootstrap_tests();std::cout<<"PASS consortium scoped-intent protocol, same-stream synchronization barriers and exact authority/boots/config/message-expiry fences, candidate join/abort state, update authorization, bootstrap/radio/gestures and all retired graph kinds\n";}
