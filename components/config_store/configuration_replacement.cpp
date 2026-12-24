#include "configuration_replacement.hpp"
#include <map>
#include <set>
namespace config_store {
namespace {
std::string key(const model::CecPortRef& p){return p.consortium_id.str()+":"+p.octopus_id.str()+":"+std::to_string(p.tentacle_id)+":"+model::side_name(p.side);}
}
bool propose_octopus_replacement(const Configuration& previous,const ReplacementApproval& approval,
    Configuration& candidate,std::vector<model::ActivityId>& affected,std::string& error){
    const auto fail=[&](const char* reason){error=reason;return false;};affected.clear();
    if(!validate_configuration(previous,error))return false;
    if(!previous.controller_octopus_id||approval.previous==*previous.controller_octopus_id)return fail("The main Amity cannot be moved to replacement hardware");
    if(!approval.previous||!approval.replacement||approval.previous==approval.replacement||!approval.previous_isolated||!approval.replacement_enrolled)return fail("Isolate the old hardware, then add the replacement using its own credentials");
    const auto target=std::find_if(previous.octopuses.begin(),previous.octopuses.end(),[&](const auto& b){return b.octopus_id==approval.replacement;});
    if(target==previous.octopuses.end())return fail("The replacement Amity is not enrolled");
    std::set<std::string> old_ports,new_ports;
    for(const auto& p:approval.ports)if(!p.previous.valid()||!p.replacement.valid()||p.previous.consortium_id!=previous.consortium_id||p.replacement.consortium_id!=previous.consortium_id||p.previous.octopus_id!=approval.previous||p.replacement.octopus_id!=approval.replacement||p.replacement.tentacle_id>=target->supported_tentacles||!old_ports.insert(key(p.previous)).second||!new_ports.insert(key(p.replacement)).second)return fail("Use distinct valid replacement HDMI connection mappings");
    // An old entry gives way to one already saved at its new connection. The
    // replacement's own entry is preferred and stays as it is, so activities
    // that use it do not change.
    std::set<std::string> selections;std::set<model::ComponentId> changed;std::map<model::ComponentId,model::ComponentId> merged;
    auto out=previous;
    for(auto& c:out.components)if(c.record.qualified_name&&c.record.qualified_name->port.octopus_id==approval.previous){
        auto& selector=*c.record.qualified_name;
        const auto selected=std::find_if(approval.equipment.begin(),approval.equipment.end(),[&](const auto& e){return e.component==c.record.component_id&&e.previous==selector;});
        if(selected==approval.equipment.end()||!selected->same_equipment_confirmed||!selected->replacement.valid()||selected->replacement.port.consortium_id!=previous.consortium_id||selected->replacement.port.octopus_id!=approval.replacement||selected->replacement.port.tentacle_id>=target->supported_tentacles)return fail("Map each saved equipment selector to its intended replacement connection");
        const auto mapped=std::find_if(approval.ports.begin(),approval.ports.end(),[&](const auto& p){return p.previous==selector.port;});
        if(mapped!=approval.ports.end()&&mapped->replacement!=selected->replacement.port)return fail("Equipment and HDMI adapter mappings disagree");
        if(!selections.insert(model::name_json(selector)).second)return fail("Equipment mappings repeat an old selector");
        const auto kept=std::find_if(out.components.begin(),out.components.end(),[&](const auto& k){return k.record.qualified_name==selected->replacement;});
        if(kept!=out.components.end())merged.emplace(c.record.component_id,kept->record.component_id);
        else selector=selected->replacement;
        changed.insert(c.record.component_id);
    }
    if(changed.empty())return fail("The old Amity has no saved equipment to replace");
    for(const auto& e:approval.equipment)if(!selections.count(model::name_json(e.previous)))return fail("An equipment mapping does not refer to a saved old selector");
    for(auto& a:out.activities){
        bool moved=false;
        for(auto* reference:{&a.source,&a.display,&a.audio,&a.switch_device})if(*reference&&changed.count(**reference)){
            moved=true;const auto kept=merged.find(**reference);if(kept!=merged.end())*reference=kept->second;
        }
        if(moved)affected.push_back(a.activity_id);
    }
    out.components.erase(std::remove_if(out.components.begin(),out.components.end(),[&](const auto& c){return merged.count(c.record.component_id);}),out.components.end());
    out.octopuses.erase(std::remove_if(out.octopuses.begin(),out.octopuses.end(),[&](const auto& owner){return owner.octopus_id==approval.previous;}),out.octopuses.end());
    if(!validate_configuration(out,error))return false;
    candidate=std::move(out);error.clear();return true;
}
bool restore_main_configuration(const Configuration& backup,const Configuration& current,
    bool isolated,Configuration& out,std::vector<std::string>& tasks,std::string& error){
    const auto fail=[&](const char* reason){error=reason;return false;};tasks.clear();
    if(!validate_configuration(backup,error)||!validate_configuration(current,error))return false;
    if(!isolated)return fail("Confirm the previous main Amity is switched off and disconnected before restoring");
    if(!backup.controller_octopus_id||!current.controller_octopus_id)return fail("Restore requires a backup identifying its original main Amity and a newly set up main Amity");
    const auto old=*backup.controller_octopus_id,replacement=*current.controller_octopus_id;
    if(old==replacement&&backup.consortium_id==current.consortium_id){out=backup;out.config_revision=current.config_revision;out.presentation_revision=current.presentation_revision;return true;}
    if(!current.components.empty()||!current.activities.empty()||current.octopuses.size()!=1)return fail("Restore this backup onto a freshly set up main Amity, before adding activities, equipment or other Amity devices");
    const auto hardware=std::find_if(current.octopuses.begin(),current.octopuses.end(),[&](const auto& b){return b.octopus_id==replacement;});
    if(hardware==current.octopuses.end())return fail("The replacement main Amity hardware profile is missing");
    // A factory reset main keeps its own identity in a new system.
    if(old!=replacement&&std::any_of(backup.octopuses.begin(),backup.octopuses.end(),[&](const auto& b){return b.octopus_id==replacement;}))return fail("The replacement identity already names a different device in this backup");
    auto candidate=backup;candidate.consortium_id=current.consortium_id;candidate.controller_octopus_id=replacement;candidate.config_revision=current.config_revision;candidate.presentation_revision=current.presentation_revision;
    for(auto& b:candidate.octopuses)if(b.octopus_id==old){b.octopus_id=replacement;b.supported_tentacles=hardware->supported_tentacles;}
    for(auto& c:candidate.components)if(c.record.qualified_name){auto& selector=*c.record.qualified_name;selector.port.consortium_id=current.consortium_id;if(selector.port.octopus_id==old){if(selector.port.tentacle_id>=hardware->supported_tentacles)return fail("The replacement main does not support an HDMI adapter used by this backup");selector.port.octopus_id=replacement;}}
    // Portable choices are restored directly. Availability is determined by the
    // owner-local name lookup when used; no executable approval is imported.
    if(!validate_configuration(candidate,error))return false;
    tasks.push_back("Reset and add the other Amity devices again; saved equipment locations do not enroll or authorize them.");
    tasks.push_back("Pair your remote and reconnect your home apps to the new main Amity.");
    out=std::move(candidate);error.clear();return true;
}
}
