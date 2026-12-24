#include "intent_configuration_fixture.hpp"
#include "../components/web_admin/activity_editor_model.hpp"
#include "../components/web_admin/include/json_input.hpp"
#include <iostream>
#include <map>
#include <set>
namespace ae=web_admin::activity_editor;
ae::Row row(const ConfiguredActivity& a){return {a.activity_id,a.label,a.display,a.source,a.audio,a.switch_device,a.switch_input};}
std::vector<ae::Row> rows_of(const Configuration& c){std::vector<ae::Row> rows;for(const auto& a:c.activities)rows.push_back(row(a));return rows;}
std::vector<ae::ComponentOwner> owners_of(const Configuration& c){std::vector<model::OctopusId> added;for(const auto& owner:c.octopuses)added.push_back(owner.octopus_id);return ae::component_owners(c,{},added);}
void test_current_activity_retention(){
    auto previous=switch_configuration(direct_configuration());
    previous.activities[1].switch_device=fixture_equipment(previous,"Matrix",model::Side::back);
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
        rejects([selected](auto& c){fixture_move(c,*selected,[](auto& name){name.osd_name="Moved source";});});
    }
    rejects([](auto& c){c.activities[1].source->port.side=model::Side::front;});
    rejects([](auto& c){c.activities[1].source->port.tentacle_id=1;});

    // Reordering the rows themselves must resolve the current activity by ID.
    // Other activity edits are free to commit without changing the running
    // activity's execution choices.
    auto candidate=previous;
    candidate.activities[0].label="Renamed inactive activity";
    candidate.activities[0].source->osd_name="Other source";
    ++candidate.config_revision;++candidate.presentation_revision;
    std::reverse(candidate.activities.begin(),candidate.activities.end());
    std::reverse(candidate.activity_order.begin(),candidate.activity_order.end());
    assert(retains_activity(previous,candidate,current));

    // Saving another row through the editor must preserve the current row's name.
    for(bool renamed:{false,true}){
        auto saved=switch_configuration(direct_configuration());
        if(renamed)saved.activities[0].label="Personal Watch";
        const auto before=saved.activities[0];
        auto rows=rows_of(saved);
        rows[1].name="Renamed other activity";
        std::reverse(rows.begin(),rows.end());
        Configuration edited;std::vector<std::string> unresolved;std::string error;
        assert(ae::edit(saved,rows,owners_of(saved),{},random_source(),edited,unresolved,error));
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
    const auto first=backup.find("\"source\":{");auto listed=backup;listed.replace(first,backup.find('}',first)-first+1,"\"source\":\""+id<model::ActivityId>(20).str()+"\"");
    for(const auto& invalid:{replace(backup,"\"version\":5","\"version\":4"),replace(backup,"\"version\":5","\"version\":6"),
        replace(backup,"\"activity_order\"","\"components\":[],\"activity_order\""),listed,replace(backup,"\"side\":\"back\"","\"side\":\"left\""),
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
        return std::any_of(available.begin(),available.end(),[&](const auto& c){return c.name.osd_name==name;});
    };
    const auto saves=[&](const std::string& name){auto saved=config;ConfiguredActivity activity;activity.activity_id=id<model::ActivityId>(71);activity.source=fixture_equipment(saved,name,model::Side::back);saved.activities.push_back(activity);std::string error;return validate_configuration(saved,error);};
    for(const auto& name:{std::string("T\xe9l\xe9"),std::string("Wohnzimmer \xc3"),std::string("AVR\xff\xff")})assert(!offered(name)&&!saves(name));
    for(const auto& name:{std::string("T\xc3\xa9l\xc3\xa9"),std::string("Apple TV")})assert(offered(name)&&saves(name));
}
// The editor and the store both assign slots in one save. A new activity gets one
// however many were created before it, and its row keeps it when edited.
void test_new_activities_get_slots(){
    auto first=direct_configuration();Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,first,{},active);
    const auto kept=first.activities[0].activity_id;std::set<unsigned> used;
    for(unsigned n=1;n<=40;++n){
        const auto& saved=active->configuration;
        std::vector<ae::Row> rows;for(const auto& a:saved.activities)if(a.activity_id==kept)rows.push_back(row(a));
        ae::Row fresh=rows[0];fresh.activity_id.reset();fresh.name="Activity "+std::to_string(n);rows.push_back(fresh);
        Configuration edited;std::vector<std::string> unresolved;std::string error;
        assert(ae::edit(saved,rows,owners_of(saved),{},random_source(),edited,unresolved,error)&&unresolved.empty());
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
    assert(ae::edit(active->configuration,rows,owners_of(active->configuration),{},random_source(),edited,unresolved,error));commit(store,edited,active->configuration.revisions(),active);
    const auto after=external_inputs(active->configuration);assert(after.size()==2&&after[1].slot==before[1].slot&&after[1].activity_id==before[1].activity_id&&after[1].name=="Renamed");
    rows.erase(std::remove_if(rows.begin(),rows.end(),[&](const auto& each){return *each.activity_id!=kept;}),rows.end());
    assert(ae::edit(active->configuration,rows,owners_of(active->configuration),{},random_source(),edited,unresolved,error));commit(store,edited,active->configuration.revisions(),active);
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
    for(const auto& choice:offered){assert(choice.observation&&!model::is_amity_vendor_id(choice.observation->vendor_id)&&!choice.roles.empty());names.insert(choice.name.osd_name);}
    assert(offered.size()==equipment.size()&&names==equipment);

    // One that an activity uses as equipment is offered only in the field it is
    // used in, and is not shown as equipment that was found.
    auto saved=direct_configuration();auto& activity=saved.activities[0];
    const auto own=fixture_equipment(saved,"den",model::Side::back),loft=fixture_equipment(saved,"loft",model::Side::front);
    activity.source=own;
    auto observation=heard(*saved.controller_octopus_id,0,model::Side::back,4,"den",added_id),other_side=heard(*saved.controller_octopus_id,0,model::Side::front,8,"loft",added_id);
    observation.endpoint.port.consortium_id=other_side.endpoint.port.consortium_id=saved.consortium_id;
    const std::vector<model::CecObservation> wire{observation,other_side};
    const auto retained=ae::choices(saved,wire,{});
    const auto choice=[&](const model::QualifiedDeviceName& name){return std::find_if(retained.begin(),retained.end(),[&](const auto& c){return c.name==name;});};
    assert(retained.size()==2&&choice(loft)==retained.end());
    assert(choice(own)->roles==std::vector<std::string>{"source"}&&!choice(own)->observation);
    auto rows=rows_of(saved);
    Configuration edited;std::vector<std::string> unresolved;std::string error;
    const auto edit=[&](const std::vector<ae::Row>& next){return ae::edit(saved,next,owners_of(saved),wire,random_source(),edited,unresolved,error);};
    assert(edit(rows)&&edited.activities[0].source==own);
    for(const auto& [field,name]:std::vector<std::pair<std::optional<model::QualifiedDeviceName> ae::Row::*,model::QualifiedDeviceName>>{{&ae::Row::audio,own},{&ae::Row::display,loft}}){
        auto other=rows;other[0].*field=name;assert(!edit(other)&&error=="This is an Amity's name. Choose your equipment instead");}

    // A device with that name on the same wire is that equipment.
    {auto device=observation;device.endpoint.logical_address=8;device.vendor_id=0x10;
     for(const auto& both:{std::vector<model::CecObservation>{observation,device},{device,observation}}){
        const auto usable=ae::choices(saved,both,{});const auto same=std::find_if(usable.begin(),usable.end(),[&](const auto& c){return c.name==own;});
        assert(usable.size()==2&&!same->roles.empty()&&same->observation&&same->observation->endpoint==device.endpoint);
     }}

    // Found or used on another adapter, one makes no label name the adapter.
    for(const auto used:{false,true}){
        auto labelled=direct_configuration();labelled.octopuses[0].supported_tentacles=4;
        auto other=fixture_equipment(labelled,"den",model::Side::back);other.port.tentacle_id=2;
        if(used)labelled.activities[0].source=other;
        auto near=heard(*labelled.controller_octopus_id,1,model::Side::front,4,"loft",added_id),far=heard(*labelled.controller_octopus_id,2,model::Side::back,4,"den",main_id);
        near.endpoint.port.consortium_id=far.endpoint.port.consortium_id=labelled.consortium_id;
        const auto labels=ae::choices(labelled,{near,far},{{*labelled.controller_octopus_id,"amity-main"}},true);
        assert(labels.size()==2);
        for(const auto& each:labels)assert(each.location=="amity-main");
        near.vendor_id=0x10;const auto found=ae::choices(labelled,{near},{},false);
        assert(found.size()==3);for(const auto& each:found)assert(each.location.rfind("Adapter ",0)==0);
    }

    // Nor can one be entered by hand, unless a device has that name as well.
    const ae::ComponentSubmission manual{{{config.consortium_id,main,0,model::Side::back},"den"},"source"};ae::Choice added;
    const auto enter=[&](const std::vector<model::CecObservation>& seen){return ae::component_choice(config,manual,ae::component_owners(config,{},{member}),seen,{},true,added,error);};
    const auto adapter=heard(main,0,model::Side::back,14,"den",added_id);
    assert(!enter({adapter})&&error=="This is an Amity's name. Enter the name of your equipment");
    assert(enter({adapter,heard(main,0,model::Side::back,4,"den")})&&added.observation&&added.name==manual.name);
    assert(enter({heard(main,0,model::Side::front,4,"den",added_id),heard(member,0,model::Side::back,14,"den",added_id)}));
    assert(enter({})&&!added.observation);
}
// Only what an activity uses is saved, so nothing that was used before, mistyped
// or renamed stays behind, however often the activities change.
void test_only_used_equipment_is_saved(){
    const auto first=direct_configuration();auto saved=first;std::vector<std::string> unresolved;std::string error;
    for(unsigned n=0;n<200;++n){
        auto rows=rows_of(saved);rows[0].source=fixture_equipment(saved,"Player "+std::to_string(n),model::Side::back);
        Configuration edited;assert(ae::edit(saved,rows,owners_of(saved),{},random_source(),edited,unresolved,error));saved=edited;
        const auto offered=ae::choices(saved,{});assert(offered.size()==2&&std::count_if(offered.begin(),offered.end(),[&](const auto& c){return c.name==rows[0].source;})==1);
    }
    auto rows=rows_of(saved);rows[0].source=first.activities[0].source;Configuration back;
    assert(ae::edit(saved,rows,owners_of(saved),{},random_source(),back,unresolved,error)&&serialize_configuration(back)==serialize_configuration(first));
}
// A device is offered by its type once it was heard. Until then what it is used
// as stands for its type, and it can be entered for any other field.
void test_roles_follow_type_and_use(){
    auto config=empty_configuration();const auto owners=owners_of(config);std::string error;
    using Roles=std::set<std::string>;const auto roles=[](const ae::Choice& choice){return Roles(choice.roles.begin(),choice.roles.end());};
    const auto tv=fixture_equipment(config,"TV",model::Side::front);
    const auto enter=[&](const std::string& role,const std::vector<model::CecObservation>& seen={}){ae::Choice out;assert(ae::component_choice(config,{tv,role},owners,seen,{},false,out,error)&&out.name==tv);return roles(out);};
    // A TV entered in the Audio field can still be entered as the Display.
    assert(enter("audio")==(Roles{"audio","switch"})&&enter("display")==(Roles{"display","audio"})&&enter("switch")==Roles{"switch"}&&enter("source")==Roles{"source"});
    model::CecObservation heard;heard.endpoint={tv.port,0};heard.osd_name="TV";heard.device_type=0;
    for(const auto* role:{"audio","display"})assert(enter(role,{heard})==(Roles{"display","audio"}));
    ConfiguredActivity activity;activity.label="Radio";activity.audio=tv;fixture_activity(config,activity);
    const auto offered=[&](const std::vector<model::CecObservation>& seen={}){const auto all=ae::choices(config,seen);assert(all.size()==1);return roles(all[0]);};
    assert(offered()==(Roles{"audio","switch"})&&offered({heard})==(Roles{"display","audio"}));
    assert(enter("display")==(Roles{"audio","switch","display"}));
    // So it can be saved as both, whatever was heard.
    auto rows=rows_of(config);rows[0].display=tv;Configuration edited;std::vector<std::string> unresolved;
    for(const auto& seen:{std::vector<model::CecObservation>{},{heard}})assert(ae::edit(config,rows,owners,seen,random_source(),edited,unresolved,error)&&edited.activities[0].display==tv&&edited.activities[0].audio==tv);
    config=edited;assert(offered()==(Roles{"display","audio"}));
    // A type that tells nothing counts as none.
    heard.device_type=2;assert(offered({heard})==(Roles{"display","audio"}));
}
int main(){
    test_new_activities_get_slots();test_current_activity_retention();test_restore_rejection_text();test_untransportable_main_local_name();test_own_adapters_are_not_equipment();test_only_used_equipment_is_saved();test_roles_follow_type_and_use();
    auto c=direct_configuration();auto avr=switch_configuration(c,"Play Wii");std::vector<std::string> unresolved;std::string error;
    // No equipment observations or path approval are required to retain or save
    // local and remote selections, including AVR volume and switching.
    const auto choices=ae::choices(avr,{},{{*avr.controller_octopus_id,"amity-main"}});Configuration edited;
    const auto owners_now=owners_of(avr);const auto rows=rows_of(avr);assert(ae::edit(avr,rows,owners_now,{},random_source(),edited,unresolved,error)&&unresolved.empty());
    assert(edited.activities[1].switch_input==6&&edited.activities[1].switch_device==avr.activities[1].switch_device&&edited.activities[1].audio==avr.activities[1].audio);
    for(const auto& choice:choices){assert(choice.location.empty()&&!choice.observation);}
    // Equipment labels omit side and the lone main's hostname. Enrolled
    // members, including offline ones, make owner names useful on every row.
    const auto grouped=ae::choices(avr,{},{{*avr.controller_octopus_id,"amity-main"}},true);
    for(size_t n=0;n<choices.size();++n){
        assert(grouped[n].location=="amity-main");
        assert(grouped[n].value()==choices[n].value()&&grouped[n].name==choices[n].name);
    }
    auto solo=empty_configuration();
    std::vector<model::CecObservation> discovered;
    for(auto side:{model::Side::front,model::Side::back}){
        model::CecObservation o;o.endpoint={{solo.consortium_id,*solo.controller_octopus_id,0,side},4};
        o.osd_name="Player";o.device_type=4;discovered.push_back(o);
    }
    const auto found=ae::choices(solo,discovered,{{*solo.controller_octopus_id,"amity-main"}});
    assert(found.size()==2&&found[0].location.empty()&&found[1].location.empty());
    assert(found[0].value()!=found[1].value()&&found[0].name.port.side!=found[1].name.port.side);
    // Labels name the adapter once any of that Amity's used or found equipment
    // is on another than its first, and then on all of them.
    {
        using Labels=std::map<std::string,std::string>;
        const auto main_id=*solo.controller_octopus_id,other=id<model::OctopusId>(71);
        solo.octopuses[0].supported_tentacles=4;solo.octopuses.push_back({other,4});
        const auto heard=[&](model::OctopusId owner,uint8_t adapter,const char* name){
            model::CecObservation o;o.endpoint={{solo.consortium_id,owner,adapter,model::Side::back},4};o.osd_name=name;o.device_type=4;return o;
        };
        const auto labels=[&](const Configuration& config,const std::vector<model::CecObservation>& seen,bool added){
            Labels out;for(const auto& choice:ae::choices(config,seen,{{main_id,"amity-main"},{other,"amity-den"}},added))out[choice.name.osd_name]=choice.location;return out;
        };
        std::vector<model::CecObservation> seen{heard(main_id,0,"TV"),heard(other,0,"Player")};
        const Labels plain{{"TV","amity-main"},{"Player","amity-den"}};assert(labels(solo,seen,true)==plain);
        seen.push_back(heard(main_id,2,"Console"));
        assert(labels(solo,seen,true)==(Labels{{"TV","amity-main · Adapter 1"},{"Console","amity-main · Adapter 3"},{"Player","amity-den"}}));
        assert(labels(solo,seen,false)==(Labels{{"TV","Adapter 1"},{"Console","Adapter 3"},{"Player","amity-den"}}));
        // What the editor does not offer as equipment names no adapter either.
        auto unusable=seen;unusable.back().device_type=2;assert(labels(solo,unusable,true)==plain);
        unusable.back()=seen.back();unusable.back().stale=true;assert(labels(solo,unusable,true)==plain);
        // Used equipment counts while it is switched off.
        auto kept=solo;ConfiguredActivity activity;activity.label="Play";activity.source=fixture_equipment(kept,"Console",model::Side::back);activity.source->port.tentacle_id=3;fixture_activity(kept,activity);
        seen.pop_back();
        assert(labels(kept,seen,true)==(Labels{{"TV","amity-main · Adapter 1"},{"Console","amity-main · Adapter 4"},{"Player","amity-den"}}));
    }
    const auto first=avr.activities[0].activity_id,second=avr.activities[1].activity_id;
    auto ordered=rows;std::reverse(ordered.begin(),ordered.end());ordered[0].name="Renamed Wii";assert(ae::edit(avr,ordered,owners_now,{},random_source(),edited,unresolved,error));assert(edited.activity_order==std::vector<model::ActivityId>({second,first}));assert(edited.external_slots[0].activity_id==first&&edited.external_slots[1].activity_id==second);
    assert(ae::edit(avr,{rows[1]},owners_now,{},random_source(),edited,unresolved,error)&&edited.activities.size()==1&&edited.external_slots[0].tombstone&&edited.activities[0].activity_id==second);
    for(auto change:{+[](model::QualifiedDeviceName& name){name.port.octopus_id=id<model::OctopusId>(999);},+[](model::QualifiedDeviceName& name){name.port.tentacle_id=1;}}){auto invalid=rows[0];change(*invalid.source);assert(!ae::edit(avr,{invalid},owners_now,{},random_source(),edited,unresolved,error)&&error=="Choose an added Amity and one of its supported adapters");}
    assert(!ae::edit(avr,{rows[0],rows[0]},owners_now,{},random_source(),edited,unresolved,error));
    // A saved scoped name remains selected when its owner is unreachable.
    auto remote=avr;const auto member=id<model::OctopusId>(70);remote.octopuses.push_back({member,4});fixture_move(remote,*remote.activities[1].audio,[&](auto& name){name.port.octopus_id=member;name.port.tentacle_id=3;});
    const ae::OwnerHostnames names{{*remote.controller_octopus_id,"amity-main"},{member,"amity-den"}};
    const auto offline=ae::choices(remote,{},names,true);const auto receiver=std::find_if(offline.begin(),offline.end(),[&](const auto& choice){return choice.name==remote.activities[1].audio;});assert(receiver!=offline.end()&&receiver->location=="amity-den · Adapter 4"&&!receiver->observation);
    // That holds for an Amity that is not added now, also in another activity.
    for(const auto& added:{std::vector<model::OctopusId>{member},{}}){auto moved=rows_of(remote);moved[0].audio=remote.activities[1].audio;assert(ae::edit(remote,moved,ae::component_owners(remote,names,added),{},random_source(),edited,unresolved,error)&&unresolved.empty()&&edited.activities[0].audio==remote.activities[1].audio);}
    assert(serialize_configuration(edited).find("domains")==std::string::npos);
    // Removed owners stay identified on retained selections, but do not make
    // the remaining main's equipment display a redundant hostname.
    const auto retained=ae::choices(remote,{},names,false);
    for(const auto& choice:retained){
        const bool local=choice.name.port.octopus_id==*remote.controller_octopus_id;
        assert(choice.location==(local?"":"amity-den · Adapter 4"));
    }
    // New names may be saved without requiring a current presence observation.
    // Equal names on different owners retain distinct targets.
    auto empty=empty_configuration();empty.octopuses.push_back({member,4});const auto empty_owners=owners_of(empty);
    ae::Row fresh;fresh.name="Remote source";fresh.source=fixture_equipment(empty,"Source",model::Side::back);fresh.source->port.octopus_id=member;fresh.display=fresh.audio=fixture_equipment(empty,"TV",model::Side::front);
    auto local=fresh;local.name="Local source";local.source->port.octopus_id=*empty.controller_octopus_id;
    assert(ae::edit(empty,{fresh,local},empty_owners,{},random_source(),edited,unresolved,error)&&unresolved.empty()&&edited.activities[0].source==fresh.source&&edited.activities[1].source==local.source&&edited.activities[0].source!=edited.activities[1].source);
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
    const std::string component_body="{\"octopus_id\":\""+member.str()+"\",\"tentacle_id\":3,\"side\":\"back\",\"role\":\"audio\",\"osd_name\":\"Receiver\"}";
    const auto parse_component=[&](const std::string& body,ae::ComponentSubmission& value){auto* json=web_admin::parse_json_input(body);const bool ok=ae::parse_component_submission(json,manual,value,error);cJSON_Delete(json);return ok;};
    ae::ComponentSubmission component;assert(parse_component(component_body,component)&&component.role=="audio");
    const auto enter=[&](const ae::ComponentSubmission& submission,const std::vector<ae::ComponentOwner>& from,ae::Choice& out,const std::vector<model::CecObservation>& seen={}){return ae::component_choice(manual,submission,from,seen,manual_names,true,out,error);};
    ae::Choice entered;assert(enter(component,owners,entered));
    assert(entered.name==component.name&&entered.name.port.octopus_id==member&&entered.name.port.tentacle_id==3&&entered.location=="amity-den · Adapter 4"&&!entered.observation&&manual.activities.empty());
    // Its value in an activity's field is the same name again, also once it was
    // saved, reloaded and heard.
    assert(entered.value()==member.str()+":3:back:Receiver"&&model::parse_name_key(manual.consortium_id,entered.value())==component.name);
    ae::Row radio;radio.name="Radio";radio.audio=entered.name;assert(ae::edit(manual,{radio},owners,{},random_source(),edited,unresolved,error));
    Configuration roundtrip;assert(parse_configuration(serialize_configuration(edited),roundtrip,error));
    model::CecObservation heard;heard.endpoint={component.name.port,5};heard.osd_name=component.name.osd_name;heard.device_type=5;
    for(const auto* config:{&manual,&roundtrip}){const auto available=ae::choices(*config,{heard},manual_names,true);assert(available.size()==1&&available[0].value()==entered.value()&&available[0].location==entered.location&&available[0].observation);}
    auto selected_component=component;selected_component.name.port.side=model::Side::front;assert(enter(selected_component,owners,entered)&&entered.value()==member.str()+":3:front:Receiver");
    // An Amity can have more adapters than the configuration knew when it was
    // added. Saving equipment on one of them records it.
    selected_component=component;selected_component.name.port.octopus_id=*manual.controller_octopus_id;
    assert(!enter(selected_component,owners,entered)&&enter(selected_component,current_owners,entered));
    radio.audio=selected_component.name;assert(!ae::edit(manual,{radio},owners,{},random_source(),edited,unresolved,error));
    assert(ae::edit(manual,{radio},current_owners,{},random_source(),edited,unresolved,error)&&edited.octopuses[0].supported_tentacles==4&&edited.octopuses[1].supported_tentacles==4);
    assert(!enter(component,current_owners,entered));
    for(auto invalid_owner:{removed,id<model::OctopusId>(999)}){selected_component=component;selected_component.name.port.octopus_id=invalid_owner;assert(!enter(selected_component,owners,entered));}
    for(const auto& name:std::vector<std::string>{"",std::string(15,'x'),"Bad\nName"}){selected_component=component;selected_component.name.osd_name=name;assert(!enter(selected_component,owners,entered));}
    selected_component=component;selected_component.name.port.side=static_cast<model::Side>(99);assert(!enter(selected_component,owners,entered));
    const auto invalid_component=[&](const std::string& from,const std::string& to){auto bad=component_body;const auto offset=bad.find(from);assert(offset!=std::string::npos);bad.replace(offset,from.size(),to);ae::ComponentSubmission invalid;assert(!parse_component(bad,invalid));};
    invalid_component("\"side\":\"back\"","\"side\":\"left\"");invalid_component("\"role\":\"audio\"","\"role\":\"unknown\"");invalid_component("\"tentacle_id\":3","\"tentacle_id\":1.5");invalid_component("\"tentacle_id\":3","\"tentacle_id\":-1");invalid_component("\"tentacle_id\":3","\"tentacle_id\":4");invalid_component("\"osd_name\":\"Receiver\"","\"osd_name\":\"\"");invalid_component("\"osd_name\":\"Receiver\"","\"osd_name\":\"Receiver\",\"scan\":true");
    // The name is the rest of the value, whatever it contains.
    {const model::QualifiedDeviceName colons{component.name.port,"A:0:back:\"B"};assert(model::parse_name_key(manual.consortium_id,model::name_key(colons))==colons);}
    for(const std::string& value:std::vector<std::string>{"Receiver",member.str()+":3:back:",member.str()+":3:back",member.str()+":4:back:Receiver",member.str()+":03:back:Receiver",member.str()+":3:left:Receiver","component:"+member.str(),":3:back:Receiver",member.str()+":3:back:"+std::string(15,'x')})assert(!model::parse_name_key(manual.consortium_id,value));
    // API revision/identity/type checks remain strict even though availability
    // and topology approvals were removed.
    const std::string body="{\"version\":1,\"request_id\":\""+id<model::MessageId>(90).str()+"\",\"expected_config_revision\":\"1\",\"expected_presentation_revision\":\"1\",\"activities\":[{\"activity_id\":\""+first.str()+"\",\"name\":\"Watch\",\"display\":\""+model::name_key(*rows[0].display)+"\",\"source\":\""+model::name_key(*rows[0].source)+"\",\"audio\":\"\"}]}";
    ae::Submission submission;assert(ae::parse_submission(body,avr,submission,error)&&submission.rows.size()==1&&submission.rows[0].display==rows[0].display&&submission.rows[0].source==rows[0].source&&!submission.rows[0].audio&&!submission.rows[0].switch_device);
    auto unnamed_source=body;unnamed_source.replace(unnamed_source.find(model::name_key(*rows[0].source)),model::name_key(*rows[0].source).size(),"Source");assert(!ae::parse_submission(unnamed_source,avr,submission,error));
    auto bad=body;bad.insert(bad.size()-1,",\"enabled\":true");assert(!ae::parse_submission(bad,avr,submission,error));bad=body;auto at=bad.find("\"expected_config_revision\":\"1\"");bad.replace(at,30,"\"expected_config_revision\":1");assert(!ae::parse_submission(bad,avr,submission,error));
    std::cout<<"PASS activity editor: AVR/switch paths, manual unobserved components, offline scoped selections, cross-owner targets, stable IDs/order/slots, only used equipment saved\n";
}
