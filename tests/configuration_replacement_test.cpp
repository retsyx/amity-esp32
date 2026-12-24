#include "intent_configuration_fixture.hpp"
#include "configuration_replacement.hpp"
#include <iostream>
#include <set>
// A factory reset keeps the board's identity and starts a new group. The board's
// own backup, with an added Amity, restores there just as on another board.
void restore_after_factory_reset(){
    auto original=switch_configuration(direct_configuration());std::string error;std::vector<std::string> tasks;
    const auto main=*original.controller_octopus_id,member=id<model::OctopusId>(70),other=id<model::OctopusId>(88);const auto group=id<model::ConsortiumId>(89);
    const auto receiver=*original.activities[1].audio;original.octopuses.push_back({member,4});
    fixture_move(original,receiver,[&](auto& name){name.port.octopus_id=member;name.port.tentacle_id=3;});
    // The browser sends back the downloaded text.
    Configuration backup;assert(parse_configuration(serialize_configuration(original),backup,error));
    const auto fresh=[&](model::OctopusId board,uint8_t adapters){Configuration out;assert(initialize_configuration(group,board,adapters,out,error));return out;};
    for(const auto board:{main,other}){
        Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,fresh(board,2),{},active);
        Configuration restored;assert(!restore_main_configuration(backup,active->configuration,false,restored,tasks,error));
        assert(restore_main_configuration(backup,active->configuration,true,restored,tasks,error)&&error.empty()&&tasks.size()==2);
        commit(store,restored,active->configuration.revisions(),active);const auto& saved=active->configuration;
        assert(saved.consortium_id==group&&saved.controller_octopus_id==board&&saved.octopuses.size()==2);
        for(const auto& owner:saved.octopuses)assert((owner.octopus_id==board&&owner.supported_tentacles==2)||(owner.octopus_id==member&&owner.supported_tentacles==4));
        assert(saved.activities.size()==backup.activities.size()&&saved.activity_order==backup.activity_order);
        unsigned names=0;for(const auto& a:saved.activities)for(const auto* name:a.equipment())if(*name){const auto& port=(*name)->port;const bool remote=(*name)->osd_name==receiver.osd_name;
            assert(++names&&port.consortium_id==group&&port.octopus_id==(remote?member:board)&&port.tentacle_id==(remote?3:0));}
        assert(names==7);
        for(size_t n=0;n<saved.activities.size();++n)assert(retains_activity(restored,saved,backup.activities[n].activity_id)&&saved.activities[n].switch_input==backup.activities[n].switch_input);
        assert(executable_policy_hash(saved)!=executable_policy_hash(backup)&&presentation_hash(saved)==presentation_hash(backup));
        // Without a reset the group is the same, so the backup replaces later edits.
        auto edited=saved;edited.activities.pop_back();edited.activity_order.pop_back();edited.external_slots.pop_back();assert(validate_configuration(edited,error));
        assert(restore_main_configuration(saved,edited,true,restored,tasks,error)&&serialize_configuration(restored)==serialize_configuration(saved));
        // In another group it needs a main with nothing on it yet.
        edited.consortium_id=id<model::ConsortiumId>(90);for(auto& a:edited.activities)for(auto* name:a.equipment())if(*name)(*name)->port.consortium_id=edited.consortium_id;
        assert(validate_configuration(edited,error)&&!restore_main_configuration(backup,edited,true,restored,tasks,error)&&error.find("freshly set up")!=std::string::npos);
    }
    // An activity and another Amity each keep a main from being fresh.
    Configuration refused;
    const auto refuses=[&](const auto& add){
        auto current=fresh(main,4);add(current);assert(validate_configuration(current,error));
        assert(!restore_main_configuration(backup,current,true,refused,tasks,error)&&error.find("freshly set up")!=std::string::npos);
    };
    refuses([](Configuration& c){ConfiguredActivity activity;activity.activity_id=id<model::ActivityId>(91);activity.label="Movie";c.activities.push_back(activity);});
    refuses([](Configuration& c){c.octopuses.push_back({id<model::OctopusId>(71),4});});
    // The added Amity cannot become the main of a backup that names it.
    assert(!restore_main_configuration(backup,fresh(member,4),true,refused,tasks,error)&&error.find("already names a different device")!=std::string::npos);
    // The reset board may have fewer adapters than the backup uses.
    for(auto& owner:backup.octopuses)if(owner.octopus_id==main)owner.supported_tentacles=4;
    fixture_move(backup,*backup.activities[0].source,[](auto& name){name.port.tentacle_id=3;});
    assert(!restore_main_configuration(backup,fresh(main,2),true,refused,tasks,error)&&error.find("does not support an HDMI adapter")!=std::string::npos);
    assert(restore_main_configuration(backup,fresh(main,4),true,refused,tasks,error));
}
// Activities can use the same equipment through both Amities, or through two
// adapters of the old one. Replacement brings those uses to one connection.
void replacement_of_equipment_used_at_several_connections(){
    const auto old=id<model::OctopusId>(70),target=id<model::OctopusId>(71);using Name=std::optional<model::QualifiedDeviceName>;
    auto base=empty_configuration();base.octopuses.push_back({old,4});base.octopuses.push_back({target,4});
    const auto at=[&](model::OctopusId owner,uint8_t adapter,model::Side side,const char* name)->Name{return model::QualifiedDeviceName{{base.consortium_id,owner,adapter,side},name};};
    const auto tv=[&](model::OctopusId owner,uint8_t adapter){return at(owner,adapter,model::Side::front,"TV");};
    const auto avr=[&](model::OctopusId owner,uint8_t adapter){return at(owner,adapter,model::Side::back,"AVR");};
    const auto player=[&](model::OctopusId owner,uint8_t adapter){return at(owner,adapter,model::Side::back,"Player");};
    const auto activity=[](Configuration& c,unsigned number,Name source,Name display,Name audio,Name switch_device){
        ConfiguredActivity a;a.activity_id=id<model::ActivityId>(number);a.label="Activity "+std::to_string(number);a.source=source;a.display=display;a.audio=audio;a.switch_device=switch_device;a.switch_input=uint8_t(number);
        c.activities.push_back(a);c.activity_order.push_back(a.activity_id);c.external_slots.push_back({uint16_t(c.external_slots.size()),a.activity_id,false,false,{}});return a.activity_id;
    };
    // The Replace dialog sends every old name with the connection it is seen at.
    const auto approve=[&](const Configuration& c,uint8_t adapter){
        ReplacementApproval approval;approval.previous=old;approval.replacement=target;approval.previous_isolated=approval.replacement_enrolled=true;
        std::set<std::string> names;std::set<model::Side> used;
        for(const auto& a:c.activities)for(const auto* name:a.equipment())if(*name&&(*name)->port.octopus_id==old&&names.insert(model::name_key(**name)).second){
            auto next=**name;next.port.octopus_id=target;next.port.tentacle_id=adapter;
            approval.equipment.push_back({**name,next,true});
            if(used.insert(next.port.side).second)approval.ports.push_back({(*name)->port,next.port});
        }
        return approval;
    };
    const auto refers=[](const ConfiguredActivity& a,Name source,Name display,Name audio,Name switch_device){return a.source==source&&a.display==display&&a.audio==audio&&a.switch_device==switch_device;};
    Configuration out;std::vector<model::ActivityId> affected;std::string error;
    // An activity that already used the new Amity does not change.
    {
        auto c=base;const auto moved=activity(c,40,player(old,0),tv(old,0),avr(old,0),avr(old,0)),kept=activity(c,41,{},tv(target,2),avr(target,2),avr(target,2)),sound=activity(c,42,{},{},tv(old,0),{});
        assert(propose_octopus_replacement(c,approve(c,2),out,affected,error)&&error.empty());
        assert((affected==std::vector<model::ActivityId>{moved,sound})&&retains_activity(c,out,kept));
        assert(refers(out.activities[0],player(target,2),tv(target,2),avr(target,2),avr(target,2))&&out.activities[0].switch_input==40);
        assert(refers(out.activities[1],{},tv(target,2),avr(target,2),avr(target,2))&&refers(out.activities[2],{},{},tv(target,2),{}));
        assert(out.activity_order==c.activity_order&&out.external_slots.size()==3&&out.octopuses.size()==2);
    }
    // Two adapters of the old Amity reached the same equipment.
    {
        auto c=base;const auto first=activity(c,40,player(old,0),tv(old,0),avr(old,0),avr(old,0)),second=activity(c,41,player(old,1),tv(old,1),avr(old,1),avr(old,1)),mixed=activity(c,42,player(old,0),tv(old,1),avr(old,0),avr(old,1));
        assert(approve(c,3).equipment.size()==6&&propose_octopus_replacement(c,approve(c,3),out,affected,error)&&error.empty());
        assert((affected==std::vector<model::ActivityId>{first,second,mixed}));
        for(const auto& a:out.activities)assert(refers(a,player(target,3),tv(target,3),avr(target,3),avr(target,3)));
    }
}
int main(){
    restore_after_factory_reset();
    replacement_of_equipment_used_at_several_connections();
    auto config=switch_configuration(direct_configuration());std::vector<std::string> tasks;std::string error;
    const auto old=id<model::OctopusId>(70),replacement=id<model::OctopusId>(71);config.octopuses.push_back({old,1});config.octopuses.push_back({replacement,4});
    ReplacementApproval approval;approval.previous=old;approval.replacement=replacement;approval.previous_isolated=approval.replacement_enrolled=true;
    for(auto& activity:config.activities)for(auto* name:activity.equipment())if(*name){auto& selector=**name;selector.port.octopus_id=old;auto new_name=selector;new_name.port.octopus_id=replacement;new_name.port.tentacle_id=3;if(std::none_of(approval.equipment.begin(),approval.equipment.end(),[&](const auto& e){return e.previous==selector;}))approval.equipment.push_back({selector,new_name,true});}
    assert(approval.equipment.size()==4);
    for(auto side:{model::Side::front,model::Side::back})approval.ports.push_back({{config.consortium_id,old,0,side},{config.consortium_id,replacement,3,side}});
    Configuration proposed;std::vector<model::ActivityId> affected;assert(propose_octopus_replacement(config,approval,proposed,affected,error));assert(affected.size()==2&&proposed.activities[1].switch_input==6&&proposed.activities[1].switch_device->osd_name==config.activities[1].switch_device->osd_name);
    for(const auto& a:proposed.activities)for(const auto* name:a.equipment())assert(!*name||((*name)->port.octopus_id==replacement&&(*name)->port.tentacle_id==3));
    assert(std::none_of(proposed.octopuses.begin(),proposed.octopuses.end(),[&](const auto& owner){return owner.octopus_id==old;}));
    for(size_t n=0;n<config.activities.size();++n)assert(proposed.activities[n].activity_id==config.activities[n].activity_id);
    auto denied=approval;denied.previous_isolated=false;assert(!propose_octopus_replacement(config,denied,proposed,affected,error));denied=approval;denied.replacement_enrolled=false;assert(!propose_octopus_replacement(config,denied,proposed,affected,error));denied=approval;denied.previous=*config.controller_octopus_id;assert(!propose_octopus_replacement(config,denied,proposed,affected,error));denied=approval;denied.equipment.pop_back();assert(!propose_octopus_replacement(config,denied,proposed,affected,error));
    // A mapping names each device in use once.
    denied=approval;denied.equipment.push_back(denied.equipment[0]);assert(!propose_octopus_replacement(config,denied,proposed,affected,error)&&error=="Equipment mappings repeat an old selector");
    denied=approval;denied.equipment.push_back(denied.equipment[0]);denied.equipment.back().previous.osd_name="Unused";assert(!propose_octopus_replacement(config,denied,proposed,affected,error)&&error=="An equipment mapping does not refer to a saved old selector");
    // Without an activity that uses the old Amity there is nothing to replace.
    {auto idle=config;for(auto& a:idle.activities)for(auto* name:a.equipment())name->reset();denied=approval;denied.equipment.clear();
     assert(!propose_octopus_replacement(idle,denied,proposed,affected,error)&&error=="No activity uses equipment of the old Amity");}
    // Fresh-main restore rebases the original owner's selectors, keeps member
    // selectors and every AVR/switch choice, and imports no authority.
    auto backup=switch_configuration(direct_configuration());backup.external_slots[0].slot=7;
    auto fresh=empty_configuration();const auto main=id<model::OctopusId>(88);fresh.controller_octopus_id=main;fresh.octopuses[0].octopus_id=main;fresh.consortium_id=id<model::ConsortiumId>(89);
    assert(!restore_main_configuration(backup,fresh,false,proposed,tasks,error));assert(restore_main_configuration(backup,fresh,true,proposed,tasks,error));assert(proposed.controller_octopus_id==main&&proposed.activities[1].switch_input==6&&proposed.external_slots[0].slot==7&&proposed.activity_order==backup.activity_order);
    for(const auto& a:proposed.activities)for(const auto* name:a.equipment())assert(!*name||((*name)->port.octopus_id==main&&(*name)->port.consortium_id==fresh.consortium_id));
    Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,fresh,{},active);const auto baseline=memory.values;
    for(unsigned cut=1;cut<=80;++cut){Memory trial;trial.values=baseline;ConfigurationStore transaction(trial);ConfigurationSnapshot before;assert(transaction.recover(before,error)==ConfigResult::ok);trial.operations=0;trial.cut_at=cut;try{if(transaction.stage(proposed,before->configuration.revisions(),error)==ConfigResult::ok){transaction.commit(before,error);}}catch(const PowerCut&){}trial.cut_at=0;ConfigurationStore reboot(trial);ConfigurationSnapshot recovered;assert(reboot.recover(recovered,error)==ConfigResult::ok&&recovered->configuration.controller_octopus_id==main);assert(recovered->configuration.activities.empty()||recovered->configuration.activities.size()==backup.activities.size());if(!recovered->configuration.activities.empty())assert(recovered->configuration.activities[1].switch_input==6||recovered->configuration.activities[0].switch_input==6);}
    std::cout<<"PASS selector replacement/restore: absent equipment allowed, equipment used at several connections merged, original authority retained, explicit member isolation/enrollment, own backup after a factory reset, stable AVR/switch choices and 80 storage interruptions\n";
}
