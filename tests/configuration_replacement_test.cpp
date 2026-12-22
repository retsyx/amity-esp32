#include "intent_configuration_fixture.hpp"
#include "configuration_replacement.hpp"
#include <iostream>
// A factory reset keeps the board's identity and starts a new group. The board's
// own backup, with an added Amity, restores there just as on another board.
void restore_after_factory_reset(){
    auto original=switch_configuration(direct_configuration());std::string error;std::vector<std::string> tasks;
    const auto main=*original.controller_octopus_id,member=id<model::OctopusId>(70),other=id<model::OctopusId>(88);const auto group=id<model::ConsortiumId>(89);
    const auto receiver=*original.activities[1].audio;original.octopuses.push_back({member,4});
    for(auto& c:original.components)if(c.record.component_id==receiver){c.record.qualified_name->port.octopus_id=member;c.record.qualified_name->port.tentacle_id=3;}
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
        assert(saved.components.size()==backup.components.size()&&saved.activity_order==backup.activity_order);
        for(const auto& c:saved.components){const auto& port=c.record.qualified_name->port;const bool remote=c.record.component_id==receiver;
            assert(port.consortium_id==group&&port.octopus_id==(remote?member:board)&&port.tentacle_id==(remote?3:0));}
        for(size_t n=0;n<saved.activities.size();++n)assert(retains_activity(restored,saved,backup.activities[n].activity_id)&&saved.activities[n].switch_input==backup.activities[n].switch_input);
        assert(executable_policy_hash(saved)!=executable_policy_hash(backup)&&presentation_hash(saved)==presentation_hash(backup));
        // Without a reset the group is the same, so the backup replaces later edits.
        auto edited=saved;edited.activities.pop_back();edited.activity_order.pop_back();edited.external_slots.pop_back();assert(validate_configuration(edited,error));
        assert(restore_main_configuration(saved,edited,true,restored,tasks,error)&&serialize_configuration(restored)==serialize_configuration(saved));
        // In another group it needs a main with nothing on it yet.
        edited.consortium_id=id<model::ConsortiumId>(90);for(auto& c:edited.components)c.record.qualified_name->port.consortium_id=edited.consortium_id;
        assert(validate_configuration(edited,error)&&!restore_main_configuration(backup,edited,true,restored,tasks,error)&&error.find("freshly set up")!=std::string::npos);
    }
    // Equipment, an activity and another Amity each keep a main from being fresh.
    Configuration refused;
    const auto refuses=[&](const auto& add){
        auto current=fresh(main,4);add(current);assert(validate_configuration(current,error));
        assert(!restore_main_configuration(backup,current,true,refused,tasks,error)&&error.find("freshly set up")!=std::string::npos);
    };
    refuses([](Configuration& c){fixture_equipment(c,"Player","source",model::Side::back);});
    refuses([](Configuration& c){ConfiguredActivity activity;activity.activity_id=id<model::ActivityId>(91);activity.label="Movie";c.activities.push_back(activity);});
    refuses([](Configuration& c){c.octopuses.push_back({id<model::OctopusId>(71),4});});
    // The added Amity cannot become the main of a backup that names it.
    assert(!restore_main_configuration(backup,fresh(member,4),true,refused,tasks,error)&&error.find("already names a different device")!=std::string::npos);
    // The reset board may have fewer adapters than the backup uses.
    for(auto& owner:backup.octopuses)if(owner.octopus_id==main)owner.supported_tentacles=4;
    for(auto& c:backup.components)if(c.record.component_id==*backup.activities[0].source)c.record.qualified_name->port.tentacle_id=3;
    assert(!restore_main_configuration(backup,fresh(main,2),true,refused,tasks,error)&&error.find("does not support an HDMI adapter")!=std::string::npos);
    assert(restore_main_configuration(backup,fresh(main,4),true,refused,tasks,error));
}
int main(){
    restore_after_factory_reset();
    auto config=switch_configuration(direct_configuration());std::vector<std::string> tasks;std::string error;
    const auto old=id<model::OctopusId>(70),replacement=id<model::OctopusId>(71);config.octopuses.push_back({old,1});config.octopuses.push_back({replacement,4});
    ReplacementApproval approval;approval.previous=old;approval.replacement=replacement;approval.previous_isolated=approval.replacement_enrolled=true;
    for(auto& component:config.components){auto& selector=*component.record.qualified_name;selector.port.octopus_id=old;auto new_name=selector;new_name.port.octopus_id=replacement;new_name.port.tentacle_id=3;approval.equipment.push_back({component.record.component_id,selector,new_name,true});}
    for(auto side:{model::Side::front,model::Side::back})approval.ports.push_back({{config.consortium_id,old,0,side},{config.consortium_id,replacement,3,side}});
    Configuration proposed;std::vector<model::ActivityId> affected;assert(propose_octopus_replacement(config,approval,proposed,affected,error));assert(affected.size()==2&&proposed.activities[1].switch_input==6&&proposed.activities[1].switch_device==config.activities[1].switch_device);
    for(const auto& c:proposed.components)assert(c.record.qualified_name->port.octopus_id==replacement&&c.record.qualified_name->port.tentacle_id==3);
    assert(std::none_of(proposed.octopuses.begin(),proposed.octopuses.end(),[&](const auto& owner){return owner.octopus_id==old;}));
    for(size_t n=0;n<config.activities.size();++n)assert(proposed.activities[n].activity_id==config.activities[n].activity_id);
    auto denied=approval;denied.previous_isolated=false;assert(!propose_octopus_replacement(config,denied,proposed,affected,error));denied=approval;denied.replacement_enrolled=false;assert(!propose_octopus_replacement(config,denied,proposed,affected,error));denied=approval;denied.previous=*config.controller_octopus_id;assert(!propose_octopus_replacement(config,denied,proposed,affected,error));denied=approval;denied.equipment.pop_back();assert(!propose_octopus_replacement(config,denied,proposed,affected,error));
    // Fresh-main restore rebases the original owner's selectors, keeps member
    // selectors and every AVR/switch choice, and imports no authority.
    auto backup=switch_configuration(direct_configuration());backup.external_slots[0].slot=7;
    auto fresh=empty_configuration();const auto main=id<model::OctopusId>(88);fresh.controller_octopus_id=main;fresh.octopuses[0].octopus_id=main;fresh.consortium_id=id<model::ConsortiumId>(89);
    assert(!restore_main_configuration(backup,fresh,false,proposed,tasks,error));assert(restore_main_configuration(backup,fresh,true,proposed,tasks,error));assert(proposed.controller_octopus_id==main&&proposed.activities[1].switch_input==6&&proposed.external_slots[0].slot==7&&proposed.activity_order==backup.activity_order);
    for(const auto& c:proposed.components)assert(c.record.qualified_name->port.octopus_id==main&&c.record.qualified_name->port.consortium_id==fresh.consortium_id);
    Memory memory;ConfigurationStore store(memory);ConfigurationSnapshot active;commit(store,fresh,{},active);const auto baseline=memory.values;
    for(unsigned cut=1;cut<=80;++cut){Memory trial;trial.values=baseline;ConfigurationStore transaction(trial);ConfigurationSnapshot before;assert(transaction.recover(before,error)==ConfigResult::ok);trial.operations=0;trial.cut_at=cut;try{if(transaction.stage(proposed,before->configuration.revisions(),error)==ConfigResult::ok){transaction.commit(before,error);}}catch(const PowerCut&){}trial.cut_at=0;ConfigurationStore reboot(trial);ConfigurationSnapshot recovered;assert(reboot.recover(recovered,error)==ConfigResult::ok&&recovered->configuration.controller_octopus_id==main);assert(recovered->configuration.activities.empty()||recovered->configuration.activities.size()==backup.activities.size());if(!recovered->configuration.activities.empty())assert(recovered->configuration.activities[1].switch_input==6||recovered->configuration.activities[0].switch_input==6);}
    std::cout<<"PASS selector replacement/restore: absent equipment allowed, original authority retained, explicit member isolation/enrollment, own backup after a factory reset, stable AVR/switch choices and 80 storage interruptions\n";
}
