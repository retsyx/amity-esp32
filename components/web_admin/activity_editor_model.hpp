#pragma once
#include "system_configuration.hpp"
#include <map>
struct cJSON;

namespace web_admin::activity_editor {
namespace m = amity::system;
// Equipment to choose from: what an activity uses, and what was heard. Its value
// is the name's key, which an activity's fields hold in the editor too.
struct Choice {
    m::QualifiedDeviceName name;
    std::string location;
    std::vector<std::string> roles;
    std::optional<m::CecObservation> observation;
    std::string value() const { return m::name_key(name); }
};
struct Row {
    std::optional<m::ActivityId> activity_id;
    std::string name;
    std::optional<m::QualifiedDeviceName> display, source, audio, switch_device;
    uint8_t switch_input = 0;
};
struct Submission { m::MessageId request_id; config_store::RevisionPair expected; std::vector<Row> rows; };
// Presentation only. Populate from the local device setting and authenticated
// retained peer names, never from DNS discovery.
using OwnerHostnames=std::map<m::OctopusId,std::string>;
using OwnerCapacities=std::map<m::OctopusId,uint8_t>;
struct ComponentOwner { m::OctopusId id; std::string name; uint8_t supported_tentacles = 0; };
struct ComponentSubmission {
    m::QualifiedDeviceName name;
    std::string role;
};
std::vector<ComponentOwner> component_owners(const config_store::Configuration&,const OwnerHostnames&,
    const std::vector<m::OctopusId>& enrolled,const OwnerCapacities& = {});
bool parse_component_submission(const cJSON*,const config_store::Configuration&,ComponentSubmission&,std::string& error);
// Equipment entered by hand, as a choice for the page. Nothing is saved until an
// activity that uses it is.
bool component_choice(const config_store::Configuration&,const ComponentSubmission&,const std::vector<ComponentOwner>&,
    const std::vector<m::CecObservation>&,const OwnerHostnames&,bool has_added_amities,Choice&,std::string& error);
bool parse_submission(const std::string&,const config_store::Configuration&,Submission&,std::string& error);
bool parse_restore_request(const cJSON*,const config_store::Configuration&,m::BootId current_boot,
    config_store::Configuration& backup,std::string& error);
// Count enrolled members even while offline; retained configuration and names
// alone do not imply that another Amity is still added.
std::vector<Choice> choices(const config_store::Configuration&, const std::vector<m::CecObservation>&,
    const OwnerHostnames& = {}, bool has_added_amities = false);
std::vector<m::ActivityId> projected_activities(const config_store::Configuration&);
bool edit(const config_store::Configuration&, const std::vector<Row>&, const std::vector<ComponentOwner>&,
          const std::vector<m::CecObservation>&,
          const std::function<bool(uint8_t*, size_t)>&, config_store::Configuration&,
          std::vector<std::string>& unresolved, std::string& error);
}
