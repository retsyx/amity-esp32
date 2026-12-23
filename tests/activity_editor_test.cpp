#include "intent_configuration_fixture.hpp"
#include "../components/web_admin/activity_editor_model.hpp"
#include "../components/web_admin/include/json_input.hpp"
#include <iostream>
#include <map>
#include <set>
namespace ae=web_admin::activity_editor;
ae::Row row(const ConfiguredActivity& a){return {a.activity_id,a.label,ae::component_value(a.display),ae::component_value(a.source),ae::component_value(a.audio),ae::component_value(a.switch_device),a.switch_input};}
void test_current_activity_retention(){
    auto previous=switch_configuration(direct_configuration());
    previous.activities[1].switch_device=fixture_equipment(previous,"Matrix","switch",model::Side::back);
    const auto current=previous.activities[1].activity_id;
    assert(retains_activity(previous,previous,current));
    const auto rejects=[&](auto change){
        auto candidate=previous;change(candidate);
        assert(!retains_activity(previous,candidate,current));
    };
    rejects([](auto& c){c.activities.erase(c.activities.begin()+1);});
    rejects([](auto& c){c.activities[1].activity_id=id<model::ActivityId>(900);});
    rejects([](auto& c){c.activities[1].label="Renamed current activity";});
    rejects([](auto& c){++c.activities[1].switch_input;});
    for(auto role:{&ConfiguredActivity::source,&ConfiguredActivity::display,
                  &ConfiguredActivity::audio,&ConfiguredActivity::switch_device}){
        rejects([role](auto& c){(c.activities[1].*role).reset();});
    }
    // Shared equipment is part of the running activity even when a change
    // originates through another activity that selects the same display.
    assert(previous.activities[0].display==previous.activities[1].display);
    for(auto selected:{previous.activities[1].source,previous.activities[1].display,
                      previous.activities[1].audio,previous.activities[1].switch_device}){
        rejects([selected](auto& c){
            auto component=std::find_if(c.components.begin(),c.components.end(),
                [&](const auto& value){return value.record.component_id==selected;});
            component->record.qualified_name->osd_name="Moved source";
        });
    }
    rejects([](auto& c){
        const auto source=c.activities[1].source;
        auto component=std::find_if(c.components.begin(),c.components.end(),
            [&](const auto& value){return value.record.component_id==source;});
        component->record.qualified_name->port.side=model::Side::front;
    });
    rejects([](auto& c){
        const auto source=c.activities[1].source;
        c.components.erase(std::remove_if(c.components.begin(),c.components.end(),
            [&](const auto& value){return value.record.component_id==source;}),c.components.end());
    });

    // Reordering the rows themselves must resolve the current activity by ID.
    // Other activity edits and presentation-only equipment changes are free
    // to commit without changing the running activity's execution choices.
    auto candidate=previous;
    candidate.activities[0].label="Renamed inactive activity";
    candidate.activities[0].source.reset();
    const auto unused=previous.activities[0].source;
    for(auto& component:candidate.components){
        component.record.label="Updated equipment label";
        if(component.record.component_id==unused)
            component.record.qualified_name->osd_name="Other source";
    }
    ++candidate.config_revision;++candidate.presentation_revision;
    std::reverse(candidate.activities.begin(),candidate.activities.end());
    std::reverse(candidate.activity_order.begin(),candidate.activity_order.end());
    assert(retains_activity(previous,candidate,current));

    // Saving another row through the editor must preserve the current row's name.
    for(bool renamed:{false,true}){
        auto saved=switch_configuration(direct_configuration());
        if(renamed)saved.activities[0].label="Personal Watch";
        const auto before=saved.activities[0];
        std::vector<ae::Row> rows;for(const auto& activity:saved.activities)rows.push_back(row(activity));
        rows[1].name="Renamed other activity";
        std::reverse(rows.begin(),rows.end());
        const auto available=ae::choices(saved,{},{});
        Configuration edited;std::vector<std::string> unresolved;std::string error;
        assert(ae::edit(saved,rows,available,random_source(),edited,unresolved,error));
        assert(unresolved.empty()&&retains_activity(saved,edited,before.activity_id));
        const auto retained=std::find_if(edited.activities.begin(),edited.activities.end(),
            [&](const auto& activity){return activity.activity_id==before.activity_id;});
        assert(retained!=edited.activities.end()&&retained->label==before.label);
        assert(edited.activity_order==std::vector<model::ActivityId>({saved.activities[1].activity_id,before.activity_id}));
        assert(edited.activities[0].label=="Renamed other activity");
    }
}
// A backup the parser refuses, including one from an older Amity, is reported
// in words the browser can show, not the saved format's internal terms.
void test_restore_rejection_text(){
    const auto current=empty_configuration();const auto boot=id<model::BootId>(55);
    const auto restore=[&](const std::string& backup,std::string& error){
        const std::string body="{\"request_id\":\""+id<model::MessageId>(77).str()+"\",\"expected_config_revision\":\"1\",\"expected_presentation_revision\":\"1\",\"expected_boot_id\":\""+boot.str()+"\",\"confirm\":true,\"previous_controller_isolated\":true,\"configuration\":"+backup+"}";
        auto* json=web_admin::parse_json_input(body);assert(json);Configuration parsed;
        const bool ok=ae::parse_restore_request(json,current,boot,parsed,error);cJSON_Delete(json);return ok;
    };
    const auto rejected=[&](const std::string& backup){std::string error;assert(!restore(backup,error));return error;};
    const auto replace=[](std::string text,const std::string& from,const std::string& to){const auto at=text.find(from);assert(at!=std::string::npos);text.replace(at,from.size(),to);return text;};
    const auto backup=serialize_configuration(switch_configuration(direct_configuration()));
    std::string error;assert(restore(backup,error));
    const auto first=backup.find("\"qualified_name\":{");auto unnamed=backup;unnamed.replace(first,backup.find('}',first)-first+1,"\"qualified_name\":null");
    for(const auto& invalid:{replace(backup,"\"version\":4","\"version\":3"),replace(backup,"\"version\":4","\"version\":5"),
        replace(backup,"\"activity_order\"","\"zones\":[],\"activity_order\""),unnamed,replace(backup,"\"kind\":\"source\"","\"kind\":\"tv\""),
        replace(backup,"\"slot\":1,","\"slot\":0,"),replace(backup,"\"tentacle_id\":0","\"tentacle_id\":1")})
        assert(rejected(invalid)=="This backup is from an unsupported Amity version or is damaged.");
    assert(rejected("[]")=="Choose a complete saved configuration");
}
// The main sends saved names to every member in activity intents, and a member
// rejects a frame that is not UTF-8. A device on the main's own adapter follows
// the same rule as a member's device: 1 to 14 printable UTF-8 bytes. The editor
// does not offer one whose name breaks it, and saved configuration cannot hold it.
void test_untransportable_main_local_name(){
    auto config=empty_configuration();config.octopuses.push_back({id<model::OctopusId>(70),1});
    const auto offered=[&](const std::string& name){
        model::CecObservation o;o.endpoint={{config.consortium_id,*config.controller_octopus_id,0,model::Side::back},4};o.osd_name=name;o.device_type=4;
        const auto available=ae::choices(config,{o},{},true);
        return std::any_of(available.begin(),available.end(),[&](const auto& c){return c.native_name&&c.native_name->osd_name==name;});
    };
    const auto saves=[&](const std::string& name){auto saved=config;fixture_equipment(saved,name,"source",model::Side::back);std::string error;return validate_configuration(saved,error);};
    for(const auto& name:{std::string("T\xe9l\xe9"),std::string("Wohnzimmer \xc3"),std::string("AVR\xff\xff")})assert(!offered(name)&&!saves(name));
    for(const auto& name:{std::string("T\xc3\xa9l\xc3\xa9"),std::string("Apple TV")})assert(offered(name)&&saves(name));
}
// The editor and the store both assign slots in one save. A new activity gets one
// however many were created before it, and its row keeps it when edited.
void test_new_activities_get_slots(){
    auto first=direct_configuration();Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,first,{},active);
    const auto kept=first.activities[0].activity_id;std::set<unsigned> used;
    for(unsigned n=1;n<=40;++n){
        const auto& saved=active->configuration;const auto available=ae::choices(saved,{});
        std::vector<ae::Row> rows;for(const auto& a:saved.activities)if(a.activity_id==kept)rows.push_back(row(a));
        ae::Row fresh=rows[0];fresh.activity_id.reset();fresh.name="Activity "+std::to_string(n);rows.push_back(fresh);
        Configuration edited;std::vector<std::string> unresolved;std::string error;
        assert(ae::edit(saved,rows,available,random_source(),edited,unresolved,error)&&unresolved.empty());
        const auto proposed=external_inputs(edited);commit(store,edited,saved.revisions(),active);
        const auto inputs=external_inputs(active->configuration);assert(inputs.size()==2&&proposed.size()==2);
        for(size_t i=0;i<2;++i)assert(inputs[i].slot==proposed[i].slot&&inputs[i].activity_id==proposed[i].activity_id);
        const auto added=std::find_if(inputs.begin(),inputs.end(),[&](const auto& input){return input.activity_id!=kept;});
        assert(added!=inputs.end()&&added->name==fresh.name&&!added->hidden&&activity_for_slot(active->configuration,0)->activity_id==kept);
        used.insert(added->slot);
    }
    assert(used.size()==15&&!used.count(0));
    // Renaming it later keeps the slot, and deleting it frees the slot.
    std::vector<ae::Row> rows;for(const auto& a:active->configuration.activities)rows.push_back(row(a));for(auto& each:rows)if(*each.activity_id!=kept)each.name="Renamed";
    const auto before=external_inputs(active->configuration);Configuration edited;std::vector<std::string> unresolved;std::string error;
    assert(ae::edit(active->configuration,rows,ae::choices(active->configuration,{}),random_source(),edited,unresolved,error));commit(store,edited,active->configuration.revisions(),active);
    const auto after=external_inputs(active->configuration);assert(after.size()==2&&after[1].slot==before[1].slot&&after[1].activity_id==before[1].activity_id&&after[1].name=="Renamed");
    rows.erase(std::remove_if(rows.begin(),rows.end(),[&](const auto& each){return *each.activity_id!=kept;}),rows.end());
    assert(ae::edit(active->configuration,rows,ae::choices(active->configuration,{}),random_source(),edited,unresolved,error));commit(store,edited,active->configuration.revisions(),active);
    assert(external_inputs(active->configuration).size()==1&&!activity_for_slot(active->configuration,before[1].slot));
}
// Adapters that share a CEC wire discover each other. Amity's own are never
// offered as equipment, while real equipment always is, whatever its addresses.
void test_own_adapters_are_not_equipment(){
    auto config=empty_configuration();const auto main=*config.controller_octopus_id,member=id<model::OctopusId>(70);
    config.octopuses[0].supported_tentacles=2;config.octopuses.push_back({member,4});
    const auto heard=[&](const model::OctopusId& owner,unsigned adapter,model::Side side,unsigned address,const std::string& name,uint32_t vendor=0x10){
        model::CecObservation o;o.endpoint={{config.consortium_id,owner,uint8_t(adapter),side},uint8_t(address)};o.osd_name=name;
        o.device_type=address==0?0:address==5?5:4;o.physical_address=address?0x1000:0;o.vendor_id=vendor;return o;
    };
    std::vector<model::CecObservation> found;
    // Each Amity on both sides of another's adapter: as its source and as its TV.
    // This Amity hears one side itself, and the added one reports the other.
    const auto main_id=model::main_amity_vendor_id,added_id=model::added_amity_vendor_id;
    for(const auto& name:{"amity","den","Player","TV"})for(const auto vendor:{main_id,added_id}){
        found.push_back(heard(main,1,model::Side::front,8,name,vendor));
        found.push_back(heard(member,0,model::Side::back,14,name,vendor));
    }
    // Equipment, also with the name of an Amity on the same wire, with the
    // vendor ID that Amities once had, or with one next to theirs.
    std::set<std::string> equipment;unsigned number=0;
    for(const auto& name:{"amity","den","Player","my amity"}){
        found.push_back(heard(main,1,model::Side::front,4,name,std::array<uint32_t,4>{0x10,0,main_id-1,added_id+1}[number++]));equipment.insert(name);
    }
    found.push_back(heard(member,0,model::Side::back,0,"TV"));equipment.insert("TV");
    const auto offered=ae::choices(config,found,{},true);
    std::set<std::string> names;
    for(const auto& choice:offered){assert(choice.observation&&!model::is_amity_vendor_id(choice.observation->vendor_id)&&!choice.roles.empty());names.insert(choice.title);}
    assert(offered.size()==equipment.size()&&names==equipment);

    // One saved as equipment earlier is offered only in the field that an
    // activity still uses it for, and is not shown as equipment that was found.
    auto saved=direct_configuration();auto& activity=saved.activities[0];
    const auto own=fixture_equipment(saved,"den","source",model::Side::back),unused=fixture_equipment(saved,"loft","display",model::Side::front);
    activity.source=own;
    auto observation=heard(*saved.controller_octopus_id,0,model::Side::back,4,"den",added_id),other_side=heard(*saved.controller_octopus_id,0,model::Side::front,8,"loft",added_id);
    observation.endpoint.port.consortium_id=other_side.endpoint.port.consortium_id=saved.consortium_id;
    const auto retained=ae::choices(saved,{observation,other_side},{});
    const auto choice=[&](const model::ComponentId& id){return std::find_if(retained.begin(),retained.end(),[&](const auto& c){return c.component_id==id;});};
    assert(retained.size()==saved.components.size());
    assert(choice(own)->roles==std::vector<std::string>{"source"}&&!choice(own)->observation&&choice(own)->title=="den");
    assert(choice(unused)->roles.empty());
    std::vector<ae::Row> rows;for(const auto& a:saved.activities)rows.push_back(row(a));
    Configuration edited;std::vector<std::string> unresolved;std::string error;
    assert(ae::edit(saved,rows,retained,random_source(),edited,unresolved,error)&&edited.activities[0].source==own);

    // A device with that name on the same wire is that equipment.
    {auto device=observation;device.endpoint.logical_address=8;device.vendor_id=0x10;
     for(const auto& both:{std::vector<model::CecObservation>{observation,device},{device,observation}}){
        const auto usable=ae::choices(saved,both,{});const auto same=std::find_if(usable.begin(),usable.end(),[&](const auto& c){return c.component_id==own;});
        assert(usable.size()==saved.components.size()&&!same->roles.empty()&&same->observation&&same->observation->endpoint==device.endpoint);
     }}

    // Found or saved on another adapter, one makes no label name the adapter.
    for(const auto used:{false,true}){
        auto labelled=direct_configuration();labelled.octopuses[0].supported_tentacles=4;
        const auto other=fixture_equipment(labelled,"den","source",model::Side::back);
        for(auto& component:labelled.components)if(component.record.component_id==other)component.record.qualified_name->port.tentacle_id=2;
        if(used)labelled.activities[0].source=other;
        auto near=heard(*labelled.controller_octopus_id,1,model::Side::front,4,"loft",added_id),far=heard(*labelled.controller_octopus_id,2,model::Side::back,4,"den",main_id);
        near.endpoint.port.consortium_id=far.endpoint.port.consortium_id=labelled.consortium_id;
        const auto labels=ae::choices(labelled,{near,far},{{*labelled.controller_octopus_id,"amity-main"}},true);
        assert(labels.size()==labelled.components.size());
        for(const auto& each:labels)assert(each.location=="amity-main");
        near.vendor_id=0x10;
        for(const auto& each:ae::choices(labelled,{near},{},false))assert(each.location.rfind("Adapter ",0)==0);
    }

    // Nor can one be entered by hand, unless a device has that name as well.
    ae::ComponentSubmission manual;manual.expected=config.revisions();manual.name={{config.consortium_id,main,0,model::Side::back},"den"};manual.role="source";
    const auto owners=ae::component_owners(config,{},{member});model::ComponentId added;
    const auto adapter=heard(main,0,model::Side::back,14,"den",added_id);
    assert(!ae::add_component(config,manual,owners,random_source(),edited,added,error,{adapter})&&error=="This is an Amity's name. Enter the name of your equipment");
    assert(ae::add_component(config,manual,owners,random_source(),edited,added,error,{adapter,heard(main,0,model::Side::back,4,"den")}));
    assert(ae::add_component(config,manual,owners,random_source(),edited,added,error,{heard(main,0,model::Side::front,4,"den",added_id),heard(member,0,model::Side::back,14,"den",added_id)}));
    assert(ae::add_component(config,manual,owners,random_source(),edited,added,error));
}
int main(){
    test_new_activities_get_slots();test_current_activity_retention();test_restore_rejection_text();test_untransportable_main_local_name();test_own_adapters_are_not_equipment();
    auto c=direct_configuration();auto avr=switch_configuration(c,"Play Wii");std::vector<std::string> unresolved;std::string error;
    // No equipment observations or path approval are required to retain or save
    // local and remote selections, including AVR volume and switching.
    const auto choices=ae::choices(avr,{},{{*avr.controller_octopus_id,"amity-main"}});Configuration edited;
    std::vector<ae::Row> rows;for(const auto& a:avr.activities)rows.push_back(row(a));assert(ae::edit(avr,rows,choices,random_source(),edited,unresolved,error)&&unresolved.empty());
    assert(edited.activities[1].switch_input==6&&edited.activities[1].switch_device==avr.activities[1].switch_device&&edited.activities[1].audio==avr.activities[1].audio);
    for(const auto& choice:choices){assert(choice.location.empty()&&!choice.observation);}
    // Equipment labels omit side and the lone main's hostname. Enrolled
    // members, including offline ones, make owner names useful on every row.
    const auto grouped=ae::choices(avr,{},{{*avr.controller_octopus_id,"amity-main"}},true);
    for(size_t n=0;n<choices.size();++n){
        assert(grouped[n].location=="amity-main");
        assert(grouped[n].value==choices[n].value&&grouped[n].native_name==choices[n].native_name);
    }
    auto solo=empty_configuration();
    std::vector<model::CecObservation> discovered;
    for(auto side:{model::Side::front,model::Side::back}){
        model::CecObservation o;o.endpoint={{solo.consortium_id,*solo.controller_octopus_id,0,side},4};
        o.osd_name="Player";o.device_type=4;discovered.push_back(o);
    }
    const auto found=ae::choices(solo,discovered,{{*solo.controller_octopus_id,"amity-main"}});
    assert(found.size()==2&&found[0].location.empty()&&found[1].location.empty());
    assert(found[0].value!=found[1].value&&found[0].native_name->port.side!=found[1].native_name->port.side);
    // Labels name the adapter once any of that Amity's saved or found equipment
    // is on another than its first, and then on all of them.
    {
        using Labels=std::map<std::string,std::string>;
        const auto main_id=*solo.controller_octopus_id,other=id<model::OctopusId>(71);
        solo.octopuses[0].supported_tentacles=4;solo.octopuses.push_back({other,4});
        const auto heard=[&](model::OctopusId owner,uint8_t adapter,const char* name){
            model::CecObservation o;o.endpoint={{solo.consortium_id,owner,adapter,model::Side::back},4};o.osd_name=name;o.device_type=4;return o;
        };
        const auto labels=[&](const Configuration& config,const std::vector<model::CecObservation>& seen,bool added){
            Labels out;for(const auto& choice:ae::choices(config,seen,{{main_id,"amity-main"},{other,"amity-den"}},added))out[choice.title]=choice.location;return out;
        };
        std::vector<model::CecObservation> seen{heard(main_id,0,"TV"),heard(other,0,"Player")};
        const Labels plain{{"TV","amity-main"},{"Player","amity-den"}};assert(labels(solo,seen,true)==plain);
        seen.push_back(heard(main_id,2,"Console"));
        assert(labels(solo,seen,true)==(Labels{{"TV","amity-main · Adapter 1"},{"Console","amity-main · Adapter 3"},{"Player","amity-den"}}));
        assert(labels(solo,seen,false)==(Labels{{"TV","Adapter 1"},{"Console","Adapter 3"},{"Player","amity-den"}}));
        // What the editor does not offer as equipment names no adapter either.
        auto unusable=seen;unusable.back().device_type=2;assert(labels(solo,unusable,true)==plain);
        unusable.back()=seen.back();unusable.back().stale=true;assert(labels(solo,unusable,true)==plain);
        // Saved equipment counts while it is switched off.
        auto kept=solo;const auto console=fixture_equipment(kept,"Console","source",model::Side::back);
        for(auto& component:kept.components)if(component.record.component_id==console)component.record.qualified_name->port.tentacle_id=3;
        seen.pop_back();
        assert(labels(kept,seen,true)==(Labels{{"TV","amity-main · Adapter 1"},{"Console","amity-main · Adapter 4"},{"Player","amity-den"}}));
    }
    const auto first=avr.activities[0].activity_id,second=avr.activities[1].activity_id;
    auto ordered=rows;std::reverse(ordered.begin(),ordered.end());ordered[0].name="Renamed Wii";assert(ae::edit(avr,ordered,choices,random_source(),edited,unresolved,error));assert(edited.activity_order==std::vector<model::ActivityId>({second,first}));assert(edited.external_slots[0].activity_id==first&&edited.external_slots[1].activity_id==second);
    assert(ae::edit(avr,{rows[1]},choices,random_source(),edited,unresolved,error)&&edited.activities.size()==1&&edited.external_slots[0].tombstone&&edited.activities[0].activity_id==second);
    auto invalid=rows[0];invalid.source="component:"+id<model::ComponentId>(999).str();assert(!ae::edit(avr,{invalid},choices,random_source(),edited,unresolved,error));assert(!ae::edit(avr,{rows[0],rows[0]},choices,random_source(),edited,unresolved,error));
    // A saved scoped name remains selected when its owner is unreachable.
    auto remote=avr;const auto member=id<model::OctopusId>(70);remote.octopuses.push_back({member,4});for(auto& x:remote.components)if(x.record.component_id==remote.activities[1].audio){x.record.qualified_name->port.octopus_id=member;x.record.qualified_name->port.tentacle_id=3;}
    const ae::OwnerHostnames names{{*remote.controller_octopus_id,"amity-main"},{member,"amity-den"}};
    const auto offline=ae::choices(remote,{},names,true);const auto receiver=std::find_if(offline.begin(),offline.end(),[&](const auto& choice){return choice.component_id==remote.activities[1].audio;});assert(receiver!=offline.end()&&receiver->location=="amity-den · Adapter 4"&&!receiver->observation);assert(ae::edit(remote,rows,offline,random_source(),edited,unresolved,error)&&unresolved.empty());assert(serialize_configuration(edited).find("domains")==std::string::npos);
    // Removed owners stay identified on retained selections, but do not make
    // the remaining main's equipment display a redundant hostname.
    const auto retained=ae::choices(remote,{},names,false);
    for(const auto& choice:retained){
        const bool local=choice.native_name->port.octopus_id==*remote.controller_octopus_id;
        assert(choice.location==(local?"":"amity-den · Adapter 4"));
    }
    // New exact selectors may be saved without requiring a current presence
    // observation. Equal names on different owners retain distinct targets.
    auto empty=empty_configuration();empty.octopuses.push_back({member,4});std::vector<ae::Choice> exact;
    for(auto owner:{*empty.controller_octopus_id,member}){model::QualifiedDeviceName name{{empty.consortium_id,owner,0,model::Side::back},"Source"};exact.push_back({"native:"+sha256_hex(model::name_json(name)),"Source","",{"source"},{},name,{}});}
    model::QualifiedDeviceName screen{{empty.consortium_id,*empty.controller_octopus_id,0,model::Side::front},"TV"};exact.push_back({"screen","TV","",{"display","audio"},{},screen,{}});
    ae::Row fresh;fresh.name="Remote source";fresh.source=exact[1].value;fresh.display=exact[2].value;fresh.audio=exact[2].value;assert(ae::edit(empty,{fresh},exact,random_source(),edited,unresolved,error)&&unresolved.empty());const auto& selection=edited.activities[0];const auto source=std::find_if(edited.components.begin(),edited.components.end(),[&](const auto& v){return v.record.component_id==selection.source;});assert(source!=edited.components.end()&&source->record.qualified_name->port.octopus_id==member);
    // Manual components use only saved ownership, connection capacity and OSD
    // identity. No observations or scan are needed, including for offline peers.
    auto manual=empty_configuration();manual.octopuses.push_back({member,4});
    const auto removed=id<model::OctopusId>(71);manual.octopuses.push_back({removed,4});
    const ae::OwnerHostnames manual_names{{*manual.controller_octopus_id,"amity-main"},{member,"amity-den"}};
    const auto owners=ae::component_owners(manual,manual_names,{member});
    assert(owners.size()==2&&owners[0].name=="amity-main"&&owners[1].id==member&&owners[1].name=="amity-den"&&owners[1].supported_tentacles==4);
    const auto current_owners=ae::component_owners(manual,manual_names,{member},{{member,1},{*manual.controller_octopus_id,4}});
    assert(current_owners[0].supported_tentacles==4&&current_owners[1].supported_tentacles==1);
    const auto unnamed=ae::component_owners(manual,{}, {member});assert(unnamed[1].name=="Name unavailable");
    const std::string component_body="{\"request_id\":\""+id<model::MessageId>(91).str()+"\",\"expected_config_revision\":\"1\",\"expected_presentation_revision\":\"1\",\"octopus_id\":\""+member.str()+"\",\"tentacle_id\":3,\"side\":\"back\",\"role\":\"audio\",\"osd_name\":\"Receiver\"}";
    const auto parse_component=[&](const std::string& body,ae::ComponentSubmission& value){auto* json=web_admin::parse_json_input(body);const bool ok=ae::parse_component_submission(json,manual,value,error);cJSON_Delete(json);return ok;};
    ae::ComponentSubmission component;assert(parse_component(component_body,component));model::ComponentId component_id;
    assert(ae::add_component(manual,component,owners,random_source(),edited,component_id,error));
    assert(edited.components.size()==1&&edited.components[0].kind=="receiver"&&edited.components[0].record.qualified_name==component.name&&edited.activities.empty());
    Configuration roundtrip;assert(parse_configuration(serialize_configuration(edited),roundtrip,error));
    const auto offline_added=ae::choices(roundtrip,{},manual_names,true);assert(offline_added.size()==1&&offline_added[0].value==ae::component_value(component_id)&&offline_added[0].location=="amity-den · Adapter 4"&&!offline_added[0].observation);
    // The saved name omits its consortium. Parsing restores the document's, so
    // the reloaded component still matches its submission and observation.
    Configuration readded;model::ComponentId readded_id;
    assert(ae::add_component(roundtrip,component,owners,random_source(),readded,readded_id,error)&&readded_id==component_id&&readded.components.size()==1);
    model::CecObservation heard;heard.endpoint={component.name.port,5};heard.osd_name=component.name.osd_name;heard.device_type=5;
    const auto unsaved=ae::choices(manual,{heard},manual_names,true);assert(unsaved.size()==1&&unsaved[0].value.rfind("native:",0)==0);
    const auto observed_added=ae::choices(roundtrip,{heard},manual_names,true);
    assert(observed_added.size()==1&&observed_added[0].value==ae::component_value(component_id)&&observed_added[0].observation);
    auto selected_component=component;selected_component.role="switch";Configuration reused;model::ComponentId same_id;
    assert(ae::add_component(edited,selected_component,owners,random_source(),reused,same_id,error)&&same_id==component_id&&reused.components.size()==1);
    selected_component.role="source";assert(!ae::add_component(edited,selected_component,owners,random_source(),reused,same_id,error));
    selected_component=component;selected_component.name.port.side=model::Side::front;assert(ae::add_component(edited,selected_component,owners,random_source(),reused,same_id,error)&&reused.components.size()==2&&same_id!=component_id);
    selected_component=component;selected_component.name.port.octopus_id=*manual.controller_octopus_id;selected_component.name.port.tentacle_id=3;
    assert(ae::add_component(manual,selected_component,current_owners,random_source(),reused,same_id,error)&&reused.octopuses[0].supported_tentacles==4);
    assert(!ae::add_component(manual,component,current_owners,random_source(),reused,same_id,error));
    for(auto invalid_owner:{removed,id<model::OctopusId>(999)}){selected_component=component;selected_component.name.port.octopus_id=invalid_owner;assert(!ae::add_component(manual,selected_component,owners,random_source(),reused,same_id,error));}
    for(const auto& name:std::vector<std::string>{"",std::string(15,'x'),"Bad\nName"}){selected_component=component;selected_component.name.osd_name=name;assert(!ae::add_component(manual,selected_component,owners,random_source(),reused,same_id,error));}
    selected_component=component;selected_component.name.port.side=static_cast<model::Side>(99);assert(!ae::add_component(manual,selected_component,owners,random_source(),reused,same_id,error));
    selected_component=component;selected_component.role="unknown";assert(!ae::add_component(manual,selected_component,owners,random_source(),reused,same_id,error));
    const auto invalid_component=[&](const std::string& from,const std::string& to){auto bad=component_body;const auto offset=bad.find(from);assert(offset!=std::string::npos);bad.replace(offset,from.size(),to);ae::ComponentSubmission invalid;assert(!parse_component(bad,invalid));};
    invalid_component("\"side\":\"back\"","\"side\":\"left\"");invalid_component("\"role\":\"audio\"","\"role\":\"unknown\"");invalid_component("\"tentacle_id\":3","\"tentacle_id\":1.5");invalid_component("\"tentacle_id\":3","\"tentacle_id\":-1");invalid_component("\"tentacle_id\":3","\"tentacle_id\":4");invalid_component("\"osd_name\":\"Receiver\"","\"osd_name\":\"\"");invalid_component("\"expected_config_revision\":\"1\"","\"expected_config_revision\":\"2\"");invalid_component("\"osd_name\":\"Receiver\"","\"osd_name\":\"Receiver\",\"scan\":true");
    // API revision/identity/type checks remain strict even though availability
    // and topology approvals were removed.
    const std::string body="{\"version\":1,\"request_id\":\""+id<model::MessageId>(90).str()+"\",\"expected_config_revision\":\"1\",\"expected_presentation_revision\":\"1\",\"activities\":[{\"activity_id\":\""+first.str()+"\",\"name\":\"Watch\",\"display\":\""+rows[0].display+"\",\"source\":\""+rows[0].source+"\",\"audio\":\""+rows[0].audio+"\"}]}";
    ae::Submission submission;assert(ae::parse_submission(body,avr,submission,error));auto bad=body;bad.insert(bad.size()-1,",\"enabled\":true");assert(!ae::parse_submission(bad,avr,submission,error));bad=body;auto at=bad.find("\"expected_config_revision\":\"1\"");bad.replace(at,30,"\"expected_config_revision\":1");assert(!ae::parse_submission(bad,avr,submission,error));
    std::cout<<"PASS activity editor: AVR/switch paths, manual unobserved components, offline scoped selections, cross-owner targets, stable IDs/order/slots\n";
}
