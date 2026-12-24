#include "intent_configuration_fixture.hpp"
#include "configuration_replacement.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>

std::string json_text(cJSON* value){char* text=cJSON_PrintUnformatted(value);assert(text);std::string result(text);cJSON_free(text);return result;}
void canonical_bytes_and_projections(){
    // Frozen current-format example, independent of the C++ encoder. cJSON
    // supplies the established escaping and field-preserving hash projections.
    const char* fixture=R"JSON({
      "version":5,"consortium_id":"00000000000000000000000000000001",
      "config_revision":"18446744073709551615","presentation_revision":"18446744073709551614",
      "controller_octopus_id":"00000000000000000000000000000002",
      "activity_order":["0000000000000000000000000000001f","0000000000000000000000000000001e"],
      "octopuses":[
        {"octopus_id":"00000000000000000000000000000002","supported_tentacles":4},
        {"octopus_id":"00000000000000000000000000000003","supported_tentacles":1}],
      "activities":[
        {"activity_id":"0000000000000000000000000000001e","label":"Watch \\",
         "source":{"octopus_id":"00000000000000000000000000000002","tentacle_id":3,"side":"back","osd_name":"Player \"A\""},
         "display":{"octopus_id":"00000000000000000000000000000003","tentacle_id":0,"side":"front","osd_name":"Café / TV"},
         "audio":{"octopus_id":"00000000000000000000000000000003","tentacle_id":0,"side":"front","osd_name":"Café / TV"},
         "switch_device":{"octopus_id":"00000000000000000000000000000003","tentacle_id":0,"side":"front","osd_name":"Café / TV"},"switch_input":255},
        {"activity_id":"0000000000000000000000000000001f","label":"Empty","source":null,"display":null,"audio":null,"switch_device":null,"switch_input":0}],
      "external_slots":[
        {"slot":0,"activity_id":"0000000000000000000000000000001e","tombstone":false,"hidden":true,"alias":"Favorite 🐙"},
        {"slot":15,"activity_id":"00000000000000000000000000000020","tombstone":true,"hidden":false,"alias":""}]
    })JSON";
    for(bool global_order:{false,true}){
        auto* saved=cJSON_Parse(fixture);assert(saved);
        if(!global_order)cJSON_DeleteItemFromObjectCaseSensitive(saved,"activity_order");
        const auto expected=json_text(saved);Configuration c;std::string error;
        assert(parse_configuration(expected,c,error));
        std::reverse(c.octopuses.begin(),c.octopuses.end());
        std::reverse(c.activities.begin(),c.activities.end());std::reverse(c.external_slots.begin(),c.external_slots.end());
        assert(serialize_configuration(c)==expected);
        const auto retain=[](cJSON* object,const std::set<std::string>& fields){for(auto* field=object->child;field;){auto* next=field->next;if(!fields.count(field->string))cJSON_DeleteItemFromObjectCaseSensitive(object,field->string);field=next;}};
        auto* presentation=cJSON_Duplicate(saved,true);assert(presentation);
        retain(presentation,{"activities","external_slots","activity_order"});
        for(const auto* category:{"activities","external_slots"})
            for(auto* row=cJSON_GetObjectItemCaseSensitive(presentation,category)->child;row;row=row->next)
                retain(row,{"activity_id","slot","label","hidden","alias"});
        assert(presentation_hash(c)==sha256_hex(json_text(presentation)));cJSON_Delete(presentation);
        for(const auto* field:{"config_revision","presentation_revision","activity_order"})cJSON_DeleteItemFromObjectCaseSensitive(saved,field);
        for(const auto* category:{"octopuses","activities","external_slots"})
            for(auto* row=cJSON_GetObjectItemCaseSensitive(saved,category)->child;row;row=row->next)
                for(const auto* field:{"label","hidden","alias"})cJSON_DeleteItemFromObjectCaseSensitive(row,field);
        assert(serialize_configuration(c,true)==json_text(saved));assert(executable_policy_hash(c)==sha256_hex(json_text(saved)));cJSON_Delete(saved);
        // Canonicalization must reorder the owned candidate without changing
        // presentation order or bytes across a restart.
        Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,c,{},active);
        assert(std::is_sorted(active->configuration.activities.begin(),active->configuration.activities.end(),[](const auto& a,const auto& b){return a.activity_id<b.activity_id;}));
        ConfigurationStore reboot(memory);ConfigurationSnapshot recovered;assert(reboot.recover(recovered,error)==ConfigResult::ok);
        assert(active->canonical==recovered->canonical);
    }
}

void saved_text_and_staged_record_integrity(){
    for(unsigned field=0;field<3;++field)for(char invalid:{'\0','\n','\x1f','\x7f'}){
        auto c=direct_configuration();std::string* value=nullptr;
        switch(field){case 0:value=&c.activities[0].source->osd_name;break;
        case 1:value=&c.activities[0].label;break;default:value=&c.external_slots[0].alias;break;}
        value->assign("before");value->push_back(invalid);value->append("after");
        std::string error;Memory memory;ConfigurationStore store(memory);
        assert(!validate_configuration(c,error)&&store.stage(c,{},error)==ConfigResult::invalid&&memory.writes==0);
    }
    Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,direct_configuration(),{},active);
    const auto committed=memory.values;const auto active_text=active->canonical;auto next=active->configuration;next.activities[0].label="Next";std::string error;
    assert(store.stage(next,active->configuration.revisions(),error)==ConfigResult::ok);
    for(const auto* key:{"c0","c1"})if(memory.values.count(key)&&(!committed.count(key)||committed.at(key)!=memory.values.at(key))){memory.values[key].back()=' ';break;}
    const auto damaged=memory.values;ConfigurationSnapshot rejected;assert(store.commit(rejected,error)==ConfigResult::recovery_required&&memory.values==damaged);
    ConfigurationStore reboot(memory);ConfigurationSnapshot recovered;assert(reboot.recover(recovered,error)==ConfigResult::ok&&recovered->canonical==active_text);
}

void codecs(){
    std::string error;auto c=direct_configuration();Configuration decoded;const auto text=serialize_configuration(c);
    assert(text.find("\"version\":5")!=std::string::npos&&parse_configuration(text,decoded,error)&&serialize_configuration(decoded)==text);
    for(const auto* field:{"enabled","route_id","domains","binding_policies","resources","signal_edges","routes","capabilities","physical_address","logical_address","zones","primary_zone_id","zone_id","generated_label","label_override","qualified_names","components","component_id","kind"})assert(text.find(std::string("\"")+field+"\"")==std::string::npos);
    // Saved names omit the consortium; parsing scopes them by the document's.
    const auto group=c.consortium_id.str();const auto first=text.find("\"consortium_id\"");
    assert(first!=std::string::npos&&text.find("\"consortium_id\"",first+1)==std::string::npos);
    auto moved=text;moved.replace(moved.find(group),group.size(),id<model::ConsortiumId>(9).str());Configuration rescoped;
    assert(parse_configuration(moved,rescoped,error)&&rescoped.consortium_id==id<model::ConsortiumId>(9)&&rescoped.activities.size()==1);
    unsigned scoped=0;for(const auto* name:rescoped.activities[0].equipment())if(*name){++scoped;assert((*name)->port.consortium_id==rescoped.consortium_id);}
    assert(scoped==3);
    auto reject=[&](std::string raw){Configuration ignored;assert(!parse_configuration(raw,ignored,error));};
    reject(text+" trailing");reject(std::string(9,'[')+std::string(9,']'));reject(std::string(configuration_payload_limit+1,' '));reject(text.substr(0,text.size()-1)+",\"version\":3}");
    auto extra=text;extra.insert(extra.size()-1,",\"enabled\":true");reject(extra);
    extra=text;auto at=extra.find("\"config_revision\":\"1\"");extra.replace(at,21,"\"config_revision\":1");reject(extra);
    extra=text;at=extra.find("\"osd_name\":\"Source\"");extra.replace(at,19,"\"logical_address\":4");reject(extra);
    auto presentation=c;presentation.activities[0].label="Renamed";assert(executable_policy_hash(presentation)==executable_policy_hash(c));
    auto semantic=c;semantic.activities[0].switch_input=6;assert(executable_policy_hash(semantic)!=executable_policy_hash(c));
    semantic=c;semantic.activities[0].source->osd_name="Player";assert(validate_configuration(semantic,error)&&executable_policy_hash(semantic)!=executable_policy_hash(c)&&presentation_hash(semantic)==presentation_hash(c));
    semantic=c;semantic.activities[0].source->port.tentacle_id=1;assert(!validate_configuration(semantic,error));
    semantic=c;semantic.activities[0].source->port.consortium_id=id<model::ConsortiumId>(9);assert(!validate_configuration(semantic,error));
    semantic=c;semantic.activities[0].source->port.octopus_id=id<model::OctopusId>(9);assert(!validate_configuration(semantic,error));
    for(const auto& name:std::vector<std::string>{"",std::string(15,'x'),"Bad\nName"}){semantic=c;semantic.activities[0].source->osd_name=name;assert(!validate_configuration(semantic,error));}
    semantic=c;semantic.activities[0].source.reset();assert(validate_configuration(semantic,error));
    const auto unnamed=serialize_configuration(semantic);assert(unnamed.find("\"source\":null")!=std::string::npos);
    Configuration empty;assert(parse_configuration(unnamed,empty,error)&&serialize_configuration(empty)==unnamed);
}
void current_format_only(){
    auto c=switch_configuration(direct_configuration());std::string error;Configuration decoded;
    const auto encoded=serialize_configuration(c);
    const auto rejected=[&](const std::string& raw){Configuration unchanged=c;assert(!parse_configuration(raw,unchanged,error));assert(serialize_configuration(unchanged)==encoded);};
    const auto modify=[&](const std::function<void(cJSON*)>& change){auto* root=cJSON_Parse(encoded.c_str());assert(root);change(root);char* text=cJSON_PrintUnformatted(root);std::string raw(text);cJSON_free(text);cJSON_Delete(root);return raw;};
    for(int version:{1,2,3,4,6})rejected(modify([&](cJSON* root){cJSON_ReplaceItemInObjectCaseSensitive(root,"version",cJSON_CreateNumber(version));}));
    rejected(modify([](cJSON* root){cJSON_ReplaceItemInObjectCaseSensitive(root,"version",cJSON_CreateBool(true));}));
    rejected(modify([](cJSON* root){cJSON_ReplaceItemInObjectCaseSensitive(root,"version",cJSON_CreateNumber(3.5));}));
    for(const auto* key:{"version","consortium_id","config_revision","presentation_revision","controller_octopus_id","octopuses","activities","external_slots"})
        rejected(modify([&](cJSON* root){cJSON_DeleteItemFromObjectCaseSensitive(root,key);}));
    for(const auto* category:{"octopuses","activities","external_slots"}){
        auto* root=cJSON_Parse(encoded.c_str());auto* row=cJSON_GetObjectItemCaseSensitive(root,category)->child;std::vector<std::string> required;
        for(auto* field=row->child;field;field=field->next)required.push_back(field->string);
        cJSON_Delete(root);
        for(const auto& key:required)rejected(modify([&](cJSON* value){cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(value,category)->child,key.c_str());}));
        rejected(modify([&](cJSON* value){cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(value,category)->child,"unrecognized",true);}));
    }
    // Saved names are scoped by the document's consortium only.
    const auto selector=[](cJSON* root){return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root,"activities")->child,"source");};
    rejected(modify([&](cJSON* root){cJSON_AddStringToObject(selector(root),"consortium_id","00000000000000000000000000000001");}));
    for(const auto* key:{"octopus_id","tentacle_id","side","osd_name"})rejected(modify([&](cJSON* root){cJSON_DeleteItemFromObjectCaseSensitive(selector(root),key);}));
    rejected(modify([](cJSON* root){auto* row=cJSON_GetObjectItemCaseSensitive(root,"activities")->child;auto* names=cJSON_CreateArray();
        cJSON_AddItemToArray(names,cJSON_DetachItemFromObjectCaseSensitive(row,"source"));cJSON_AddItemToObject(row,"source",names);}));
    // Version 4 kept a list of equipment, which activities referred to.
    rejected(modify([](cJSON* root){cJSON_AddItemToObject(root,"components",cJSON_CreateArray());}));
    rejected(modify([](cJSON* root){cJSON_ReplaceItemInObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(root,"activities")->child,"source",cJSON_CreateString("00000000000000000000000000000014"));}));
    // Version 3 fields are rejected rather than ignored or converted.
    const auto first_row=[](cJSON* root,const char* category){return cJSON_GetObjectItemCaseSensitive(root,category)->child;};
    rejected(modify([](cJSON* root){cJSON_AddItemToObject(root,"zones",cJSON_CreateArray());}));
    rejected(modify([](cJSON* root){cJSON_AddStringToObject(root,"primary_zone_id","0000000000000000000000000000000a");}));
    rejected(modify([&](cJSON* root){cJSON_AddStringToObject(first_row(root,"activities"),"zone_id","0000000000000000000000000000000a");}));
    rejected(modify([&](cJSON* root){cJSON_AddStringToObject(first_row(root,"octopuses"),"label","Amity 1");}));
    rejected(modify([&](cJSON* root){cJSON_AddStringToObject(first_row(root,"activities"),"generated_label","Generated");}));
    rejected(modify([&](cJSON* root){cJSON_AddBoolToObject(first_row(root,"activities"),"label_override",false);}));
    assert(parse_configuration(encoded,decoded,error)&&serialize_configuration(decoded)==encoded);
    // Offline selections are current records, not imports or observations.
    assert(decoded.activities[1].switch_input==6&&decoded.activities[1].audio==decoded.activities[1].switch_device);
    assert(decoded.activities[1].source&&decoded.activities[1].display);
    auto absent=decoded;const auto member=id<model::OctopusId>(70);absent.octopuses.push_back({member,1});
    fixture_move(absent,*absent.activities[1].audio,[&](auto& name){name.port.octopus_id=member;});
    assert(validate_configuration(absent,error));
}
void activity_capacity(){
    // The editor's sixteen activities are the saved limit. Activities need no
    // external slot or order entry, so only the count rejects the seventeenth.
    auto c=direct_configuration();std::string error;
    while(c.activities.size()<max_configured_activities-1){auto activity=c.activities.front();activity.label="Activity "+std::to_string(c.activities.size());fixture_activity(c,activity);}
    const auto unlisted=[](Configuration& value){auto activity=value.activities.front();activity.label="Unlisted "+std::to_string(value.activities.size());
        activity.activity_id=id<model::ActivityId>(900+static_cast<unsigned>(value.activities.size()));value.activities.push_back(activity);};
    unlisted(c);Configuration decoded;
    assert(c.activities.size()==max_configured_activities&&c.activity_order.size()<max_configured_activities&&c.external_slots.size()<max_configured_activities);
    assert(validate_configuration(c,error)&&parse_configuration(serialize_configuration(c),decoded,error));
    auto over=c;unlisted(over);
    assert(over.activity_order==c.activity_order&&over.external_slots.size()==c.external_slots.size());
    assert(!validate_configuration(over,error)&&!parse_configuration(serialize_configuration(over),decoded,error));
}
// Activities are all that uses the saved space, and as many as the editor allows
// fit with the longest names it takes, all of them different.
void full_configuration_fits(){
    auto c=empty_configuration();c.config_revision=c.presentation_revision=UINT64_MAX;c.octopuses[0].supported_tentacles=amity::max_tentacles;
    for(unsigned n=0;n<15;++n)c.octopuses.push_back({id<model::OctopusId>(70+n),amity::max_tentacles});
    unsigned used=0;std::string error;
    for(unsigned n=0;n<max_configured_activities;++n){
        ConfiguredActivity activity;activity.label=std::string(61,'L')+std::to_string(10+n);activity.switch_input=255;
        for(auto* name:activity.equipment()){*name=fixture_equipment(c,std::string(12,'N')+std::to_string(10+used++),model::Side::front);(*name)->port.tentacle_id=amity::last_tentacle_id;}
        fixture_activity(c,activity);
    }
    Memory memory;ConfigurationStore store(memory);c.config_revision=c.presentation_revision=1;ConfigurationSnapshot active;commit(store,c,{},active);
    assert(used==64&&active->canonical.size()<configuration_payload_limit);
    std::cout<<"Full configuration: "<<active->canonical.size()<<" of "<<configuration_payload_limit<<" bytes\n";
}
void initialization(){
    Configuration initialized;std::string error;const auto group=id<model::ConsortiumId>(1);const auto owner=id<model::OctopusId>(2);
    assert(initialize_configuration(group,owner,4,initialized,error));
    assert(initialized.controller_octopus_id==owner&&initialized.consortium_id==group&&initialized.octopuses.size()==1&&initialized.octopuses[0].octopus_id==owner&&initialized.octopuses[0].supported_tentacles==4);
    assert(initialized.activities.empty()&&initialized.external_slots.empty()&&initialized.activity_order.empty());
    assert(validate_configuration(initialized,error));const auto before=serialize_configuration(initialized);
    for(uint8_t capacity:{uint8_t(0),uint8_t(amity::max_tentacles+1)})assert(!initialize_configuration(group,owner,capacity,initialized,error));
    assert(!initialize_configuration({},owner,4,initialized,error));assert(!initialize_configuration(group,{},4,initialized,error));
    assert(serialize_configuration(initialized)==before);
}
void journal(){
    auto c=direct_configuration();std::string error;Memory baseline;ConfigurationStore original(baseline);ConfigurationSnapshot active;commit(original,c,{},active);
    auto labels=active->configuration;labels.activities[0].label="Cinema";assert(original.stage(labels,active->configuration.revisions(),error)==ConfigResult::ok&&original.staged()->configuration.revisions()==RevisionPair({1,2}));assert(original.commit(active,error)==ConfigResult::ok);
    auto semantic=active->configuration;semantic.activities[0].switch_input=4;
    const auto before=baseline.values;
    for(unsigned cut=1;cut<=80;++cut){Memory memory;memory.values=before;ConfigurationStore transaction(memory);ConfigurationSnapshot old;assert(transaction.recover(old,error)==ConfigResult::ok);memory.operations=0;memory.cut_at=cut;try{if(transaction.stage(semantic,old->configuration.revisions(),error)==ConfigResult::ok){transaction.commit(old,error);}}catch(const PowerCut&){}memory.cut_at=0;ConfigurationStore reboot(memory);ConfigurationSnapshot recovered;assert(reboot.recover(recovered,error)==ConfigResult::ok);assert(recovered->configuration.activities[0].switch_input==0||recovered->configuration.activities[0].switch_input==4);assert(recovered->configuration.activities[0].activity_id==c.activities[0].activity_id);}
    // Only the current journal record header is readable. A matching digest
    // cannot authorize another saved format or cause committed data to be erased.
    for(const auto* header:{"AMITY4", "AMITY6"}){
        Memory memory;memory.values=before;const auto marker=memory.values.count("cm1")?memory.values.at("cm1"):memory.values.at("cm0");
        const auto slot=marker.substr(4,1);const auto record_key=slot=="1"?"c1":"c0";const auto mark_key=slot=="1"?"cm1":"cm0";
        auto& record=memory.values.at(record_key);record.replace(0,6,header);memory.values[mark_key]=marker.substr(0,6)+sha256_hex(record);
        const auto saved=memory.values;ConfigurationStore rejected(memory);assert(rejected.recover(active,error)==ConfigResult::recovery_required&&memory.values==saved);
    }
    baseline.values["unrelated"]="application data";ConfigurationStore cleanup(baseline);assert(cleanup.recover(active,error)==ConfigResult::ok&&baseline.values.at("unrelated")=="application data");
    // Saving offline member locations does not require that device to approve
    // activity policy. Only the original controller owns this configuration.
    auto peer=active->configuration;const auto owner=id<model::OctopusId>(70);peer.octopuses.push_back({owner,1});peer.activities[0].source->port.octopus_id=owner;assert(cleanup.stage(peer,active->configuration.revisions(),error)==ConfigResult::ok);
}
void ownership_and_slots(){
    auto c=direct_configuration();std::string error;assert(validate_configuration(c,error));
    auto unbound=c;unbound.controller_octopus_id.reset();assert(!validate_configuration(unbound,error));
    Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,c,{},active);
    auto foreign=active->configuration;const auto other_owner=id<model::OctopusId>(80);foreign.octopuses.push_back({other_owner,1});foreign.controller_octopus_id=other_owner;assert(validate_configuration(foreign,error)&&store.stage(foreign,active->configuration.revisions(),error)==ConfigResult::invalid);
    auto candidate=c;auto other=c.activities[0];other.activity_id=id<model::ActivityId>(71);other.label="Other";candidate.activities.push_back(other);candidate.activity_order.push_back(other.activity_id);reconcile_external_slots(c,candidate);assert(candidate.external_slots.size()==2);
    auto deleted=candidate;deleted.activities.erase(deleted.activities.begin());deleted.activity_order.erase(deleted.activity_order.begin());reconcile_external_slots(candidate,deleted);assert(deleted.external_slots[0].tombstone&&deleted.external_slots[1].activity_id==other.activity_id);
    assert(serialize_configuration(c).find("domains")==std::string::npos);
}
void explicit_owner_removal(){
    auto previous=direct_configuration();std::string error;const auto removed=id<model::OctopusId>(70),other=id<model::OctopusId>(71);
    previous.octopuses.push_back({removed,1});previous.octopuses.push_back({other,1});
    auto selected=fixture_equipment(previous,"Remote source",model::Side::back);selected.port.octopus_id=removed;
    std::vector<model::ActivityId> doomed;
    for(unsigned role=0;role<4;++role){auto activity=previous.activities.front();activity.activity_id={};activity.label="Dependent "+std::to_string(role);
        if(role==0)activity.source=selected;else if(role==1)activity.display=selected;else if(role==2)activity.audio=selected;else{activity.switch_device=selected;activity.switch_input=7;}
        fixture_activity(previous,activity);doomed.push_back(previous.activities.back().activity_id);
        previous.external_slots.back().alias="Removed Amity shortcut";previous.external_slots.back().hidden=true;
    }
    previous.external_slots.front().alias="Keep this shortcut";previous.external_slots.front().hidden=true;
    const auto original=serialize_configuration(previous);Configuration candidate;std::vector<model::ActivityId> affected;
    assert(!propose_octopus_removal(previous,*previous.controller_octopus_id,candidate,affected,error));
    assert(propose_octopus_removal(previous,removed,candidate,affected,error)&&affected==doomed&&serialize_configuration(previous)==original);
    assert(candidate.activities.size()==1&&candidate.activities.front().activity_id==previous.activities.front().activity_id);
    assert(candidate.activity_order==std::vector<model::ActivityId>{previous.activities.front().activity_id});
    assert(serialize_configuration(candidate).find(removed.str())==std::string::npos);
    assert(candidate.octopuses.size()==2&&candidate.octopuses.back().octopus_id==other);
    assert(candidate.external_slots.front().alias=="Keep this shortcut"&&candidate.external_slots.front().hidden);
    // The freed slots keep nothing of the deleted activities' names or visibility.
    for(size_t index=1;index<candidate.external_slots.size();++index){const auto& slot=candidate.external_slots[index];assert(slot.activity_id==doomed[index-1]&&slot.tombstone&&!slot.hidden&&slot.alias.empty());}
    Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,previous,{},active);
    assert(store.stage(candidate,active->configuration.revisions(),error)==ConfigResult::ok&&store.commit(active,error)==ConfigResult::ok);
    assert(active->canonical.find(removed.str())==std::string::npos&&active->configuration.activities.size()==1);
    for(size_t index=1;index<active->configuration.external_slots.size();++index)assert(active->configuration.external_slots[index].tombstone&&active->configuration.external_slots[index].alias.empty());
}
// Home apps know an activity by its slot number. These follow each number through
// saves of the real store.
struct SlotFixture {
    Memory memory;ConfigurationStore store{memory};ConfigurationSnapshot active;std::string error;
    explicit SlotFixture(const Configuration& first){commit(store,first,{},active);}
    const Configuration& saved()const{return active->configuration;}
    static model::ActivityId activity(unsigned n){return id<model::ActivityId>(100+n);}
    static void add(Configuration& c,unsigned n){auto value=ConfiguredActivity{};value.activity_id=activity(n);value.label="Activity "+std::to_string(n);c.activities.push_back(value);}
    static void remove(Configuration& c,unsigned n){c.activities.erase(std::remove_if(c.activities.begin(),c.activities.end(),[&](const auto& a){return a.activity_id==activity(n);}),c.activities.end());for(auto& slot:c.external_slots)if(slot.activity_id==activity(n))slot.tombstone=true;}
    // The slot that shows an activity in home apps, or -1.
    int slot(unsigned n)const{for(const auto& input:external_inputs(saved()))if(input.activity_id==activity(n)){assert(activity_for_slot(saved(),input.slot)->activity_id==activity(n));return input.slot;}return -1;}
    ExternalSlot record(int number)const{for(const auto& slot:saved().external_slots)if(slot.slot==number)return slot;return {};}
    void save(const Configuration& next){
        const auto before=saved();commit(store,next,before.revisions(),active);
        // Every activity is shown, and one that stayed did not move.
        assert(external_inputs(saved()).size()==saved().activities.size());
        for(const auto& old:external_inputs(before))for(const auto& now:external_inputs(saved()))if(old.activity_id==now.activity_id)assert(old.slot==now.slot);
        // Saving the result again changes nothing, and it loads from storage.
        assert(store.stage(saved(),saved().revisions(),error)==ConfigResult::ok&&store.staged()->canonical==active->canonical);store.cancel_stage();
        ConfigurationStore reboot(memory);ConfigurationSnapshot loaded;assert(reboot.recover(loaded,error)==ConfigResult::ok&&loaded->canonical==active->canonical);
    }
    template<class F>void edit(F change){auto next=saved();change(next);save(next);}
};
Configuration slot_start(unsigned activities){auto c=empty_configuration();for(unsigned n=0;n<activities;++n){SlotFixture::add(c,n);c.external_slots.push_back({uint16_t(n),SlotFixture::activity(n),false,false,{}});}return c;}
void slot_reuse(){
    // Activity 0 stays in slot 4 while another is replaced again and again. New
    // ones use each other slot once, then the lowest free slot.
    auto start=slot_start(1);start.external_slots[0].slot=4;SlotFixture f(start);std::vector<int> used;
    for(unsigned n=1;n<=40;++n){f.edit([&](auto& c){SlotFixture::remove(c,n-1?n-1:999);SlotFixture::add(c,n);});used.push_back(f.slot(n));assert(f.slot(0)==4);}
    assert((std::vector<int>(used.begin(),used.begin()+15)==std::vector<int>{0,1,2,3,5,6,7,8,9,10,11,12,13,14,15}));
    assert(std::all_of(used.begin()+15,used.end(),[](int slot){return slot==0;}));
    // With every slot in use, each deletion makes room for exactly one more.
    SlotFixture full(slot_start(16));
    full.edit([](auto& c){SlotFixture::remove(c,9);SlotFixture::remove(c,6);});assert(full.record(6).tombstone&&full.record(9).tombstone&&external_inputs(full.saved()).size()==14);
    full.edit([](auto& c){SlotFixture::add(c,16);});assert(full.slot(16)==6&&full.record(9).tombstone);
    full.edit([](auto& c){SlotFixture::add(c,17);});assert(full.slot(17)==9&&full.slot(9)==-1&&full.slot(6)==-1);
    // A deleted activity's own slot serves its replacement in the same save.
    full.edit([](auto& c){SlotFixture::remove(c,12);SlotFixture::add(c,18);});assert(full.slot(18)==12);
    auto over=full.saved();SlotFixture::add(over,19);assert(full.store.stage(over,full.saved().revisions(),full.error)==ConfigResult::invalid);
    // A reused slot shows only the new activity's name and visibility, also
    // when the free slot was saved with the old one's.
    const auto present=[&](unsigned n){full.edit([&](auto& c){for(auto& slot:c.external_slots)if(slot.activity_id==SlotFixture::activity(n)){slot.alias="Old name";slot.hidden=true;}});};
    present(3);assert(external_inputs(full.saved())[3].name=="Old name"&&external_inputs(full.saved())[3].hidden);
    full.edit([](auto& c){SlotFixture::remove(c,3);});assert(full.record(3).tombstone&&full.record(3).alias.empty()&&!full.record(3).hidden);
    full.edit([](auto& c){SlotFixture::add(c,20);});assert(external_inputs(full.saved())[3].name=="Activity 20"&&!external_inputs(full.saved())[3].hidden);
    auto named=slot_start(16);SlotFixture::remove(named,5);named.external_slots[5]={5,SlotFixture::activity(5),true,true,"Old name"};
    SlotFixture stale(named);stale.edit([](auto& c){SlotFixture::add(c,21);});
    assert(stale.slot(21)==5&&external_inputs(stale.saved())[5].name=="Activity 21"&&!external_inputs(stale.saved())[5].hidden);
    // Removing an Amity frees the slots of the activities it takes with it.
    auto shared=slot_start(16);const auto member=id<model::OctopusId>(70);shared.octopuses.push_back({member,1});
    auto player=fixture_equipment(shared,"Player",model::Side::back);player.port.octopus_id=member;
    for(unsigned n:{2u,8u})shared.activities[n].source=player;
    SlotFixture removal(shared);Configuration remaining;std::vector<model::ActivityId> affected;
    assert(propose_octopus_removal(removal.saved(),member,remaining,affected,removal.error)&&affected.size()==2);
    removal.save(remaining);assert(removal.record(2).tombstone&&removal.record(8).tombstone);
    removal.edit([](auto& c){SlotFixture::add(c,22);SlotFixture::add(c,23);});assert(removal.slot(22)==2&&removal.slot(23)==8);
}
void restored_slots(){
    // A backup brings deleted activities back to their slots, whatever uses them
    // now, with the names and visibility it holds.
    auto start=slot_start(16);start.external_slots[7].alias="Film";start.external_slots[7].hidden=true;SlotFixture f(start);const auto backup=f.saved();
    f.edit([](auto& c){SlotFixture::remove(c,7);SlotFixture::remove(c,11);});f.edit([](auto& c){SlotFixture::add(c,16);SlotFixture::add(c,17);});assert(f.slot(16)==7&&f.slot(17)==11);
    Configuration restored;std::vector<std::string> tasks;assert(restore_main_configuration(backup,f.saved(),true,restored,tasks,f.error));f.save(restored);
    for(unsigned n=0;n<16;++n)assert(f.slot(n)==int(n));
    assert(f.slot(16)==-1&&f.slot(17)==-1&&f.record(7).alias=="Film"&&f.record(7).hidden&&f.record(11).alias.empty());
    // A slot first used after the backup counts as used once it is restored.
    SlotFixture later(slot_start(2));const auto early=later.saved();later.edit([](auto& c){SlotFixture::add(c,2);});assert(later.slot(2)==2);
    later.save(early);assert(later.record(2).tombstone);later.edit([](auto& c){SlotFixture::add(c,3);});assert(later.slot(3)==3);
    // An edited backup cannot move an activity that is still here. One whose slot
    // is taken, or that has none, gets a free slot instead of no slot.
    SlotFixture edited(slot_start(4));auto file=edited.saved();
    std::swap(file.external_slots[0].activity_id,file.external_slots[1].activity_id);file.external_slots[0].alias="One";edited.save(file);
    assert(edited.slot(0)==0&&edited.slot(1)==1&&edited.record(1).alias=="One");
    file=edited.saved();SlotFixture::add(file,5);file.external_slots[2].activity_id=SlotFixture::activity(5);edited.save(file);assert(edited.slot(2)==2&&edited.slot(5)==4);
    file=edited.saved();SlotFixture::add(file,6);file.external_slots.clear();edited.save(file);assert(edited.slot(5)==4&&edited.slot(6)==5&&edited.record(1).alias=="One");
    file=edited.saved();file.external_slots[5].tombstone=true;edited.save(file);assert(edited.slot(6)==5);
    // Nor can it list a deleted activity in two slots.
    edited.edit([](auto& c){SlotFixture::remove(c,3);});file=edited.saved();for(auto& slot:file.external_slots)if(slot.slot==3)slot.slot=9;edited.save(file);assert(edited.record(3).tombstone&&!edited.record(9).activity_id);
    // A new main takes the backup's slot numbers, and still gives a slot to an
    // activity saved without one. An activity deleted before does not matter.
    for(const bool used:{false,true}){
        auto fresh=empty_configuration();fresh.consortium_id=id<model::ConsortiumId>(89);SlotFixture main(fresh);
        if(used){main.edit([](auto& c){SlotFixture::add(c,50);});main.edit([](auto& c){SlotFixture::remove(c,50);});assert(main.record(0).tombstone);}
        auto sparse=slot_start(3);sparse.external_slots={{0,SlotFixture::activity(0),false,false,{}},{15,SlotFixture::activity(1),false,true,"Den"},{6,SlotFixture::activity(40),true,false,{}}};
        assert(restore_main_configuration(sparse,main.saved(),true,restored,tasks,main.error));main.save(restored);
        assert(main.slot(0)==0&&main.slot(1)==15&&main.record(15).alias=="Den"&&main.record(15).hidden&&main.slot(2)==1&&main.record(6).tombstone&&main.saved().external_slots.size()==4);
    }
}
// The repository example is a saved configuration in the current format.
void example_configuration(const char* path){
    std::ifstream input(path);assert(input);const std::string text((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
    Configuration c;std::string error;assert(parse_configuration(text,c,error));
    auto* example=cJSON_Parse(text.c_str());assert(example);assert(serialize_configuration(c)==json_text(example));cJSON_Delete(example);
}
int main(int argc,char** argv){assert(argc==2);example_configuration(argv[1]);canonical_bytes_and_projections();saved_text_and_staged_record_integrity();codecs();current_format_only();activity_capacity();full_configuration_fits();initialization();journal();ownership_and_slots();explicit_owner_removal();slot_reuse();restored_slots();std::cout<<"PASS intent-only configuration: canonical bytes/hash projections, saved-text invariants, staged-record tampering, scoped names, current-format rejection, sixteen activities, AVR/switch selections without discovery, explicit all-role owner deletion, kept, freed, reused and restored slots, 80 storage interruptions, current-format example\n";}
