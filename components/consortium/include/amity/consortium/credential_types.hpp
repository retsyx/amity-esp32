// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "amity/consortium/limits.hpp"
#include "amity/consortium/wire.hpp"
#include <algorithm>
namespace amity::consortium::platform {
struct Identity {
    model::OctopusId id;
    std::string der,key_der,spki;
};
struct Peer {
    model::OctopusId id;
    std::string der,pin;
    bool active=false;
    std::string osd_name={}; // On the main: the name it gave this member.
};
struct Group {
    enum Role{unclaimed,coordinator,member,prepared};
    Role role=unclaimed;
    model::ConsortiumId consortium;
    model::OctopusId authority;
    uint64_t revision=0;
    std::string authority_host;
    model::JoinId join_id;model::OctopusId joining_id;std::string join_digest,join_hostname;uint64_t join_revision=0;
    std::string osd_name; // On a member: the name its main gave it.
    std::vector<Peer> peers;
};
// The main names each member, and a member knows only its own name.
inline bool osd_names_valid(const Group& group){
    const bool main=group.role==Group::coordinator;
    if(main?!group.osd_name.empty():!model::added_amity_osd_name(group.osd_name))return false;
    for(size_t i=0;i<group.peers.size();++i){
        const auto& name=group.peers[i].osd_name;
        if(main?!model::added_amity_osd_name(name):!name.empty())return false;
        for(size_t j=0;main&&j<i;++j)if(group.peers[j].osd_name==name)return false;
    }
    return true;
}
// The lowest name no member has, so a removed member's goes to the next one.
inline std::string free_osd_name(const Group& current){
    for(unsigned number=2;number<=model::max_amities;++number){
        const auto name=model::amity_osd_name(number);
        if(std::none_of(current.peers.begin(),current.peers.end(),[&](const auto& peer){return peer.osd_name==name;}))return name;
    }
    return {};
}
static_assert(maximum_roster_peers+1==model::max_amities,"Every admitted Amity needs an OSD name of its own");
}
