#include "activity_editor_model.hpp"
#include "include/json_input.hpp"
#include "esp_log.h"
#include <cstring>
#include <memory>
#include <map>
#include <set>

namespace web_admin::activity_editor {
namespace cs = config_store;
namespace {
template<class T> bool contains(const std::vector<T>& list, const T& value) { return std::find(list.begin(),list.end(),value)!=list.end(); }
void add_role(Choice& choice,const std::string& role) { if(!contains(choice.roles,role))choice.roles.push_back(role); }
// The activity fields that a type of device is offered in.
std::vector<std::string> type_roles(uint8_t type) {
    if(type==0)return {"display","audio"};
    if(type==1||type==3||type==4)return {"source"};
    if(type==5)return {"audio","switch"};
    if(type==6||type==7)return {"switch"};
    return {};
}
bool typed(const Choice& choice) { return choice.observation&&!type_roles(choice.observation->device_type).empty(); }
// Without a type that was heard, what equipment is used as stands for one.
void add_likely_roles(Choice& choice,const std::vector<std::string>& used) {
    const auto as=[&](const char* role){return contains(used,std::string(role));};
    for(const auto& role:type_roles(as("display")?0:as("source")?4:as("audio")?5:6))add_role(choice,role);
}
using Use=std::pair<const char*,const std::optional<m::QualifiedDeviceName>*>;
std::array<Use,4> uses(const cs::ConfiguredActivity& a) { return {{{"display",&a.display},{"source",&a.source},{"audio",&a.audio},{"switch",&a.switch_device}}}; }
// Whether an activity uses this equipment, in this field if one is given.
bool used(const cs::Configuration& config,const m::QualifiedDeviceName& name,const char* field=nullptr) {
    for(const auto& a:config.activities)for(const auto& [role,saved]:uses(a))if(*saved==name&&(!field||!strcmp(field,role)))return true;
    return false;
}
std::string location(const cs::Configuration& config,const OwnerHostnames& names,const m::QualifiedDeviceName& name,bool has_added_amities,bool several_adapters) {
    const std::string adapter=several_adapters?"Adapter "+std::to_string(name.port.tentacle_id+1):"";
    if(!has_added_amities&&config.controller_octopus_id==name.port.octopus_id)return adapter;
    const auto owner=names.find(name.port.octopus_id);
    const std::string hostname=owner==names.end()||owner->second.empty()?"Name unavailable":owner->second;
    return adapter.empty()?hostname:hostname+" · "+adapter;
}
// Adapters that share a CEC wire discover each other. They are not equipment,
// and only their vendor ID tells them apart: a player behind one adapter usually
// has the same addresses as another adapter's Display side, and every TV those
// of a Source side. Equipment can also have the name of an Amity.
const m::CecObservation* observed(const std::vector<m::CecObservation>& observations,const m::QualifiedDeviceName& name) {
    const m::CecObservation* match=nullptr;
    for(const auto& o:observations)if(!o.stale&&o.osd_name&&o.endpoint.port==name.port&&*o.osd_name==name.osd_name&&!m::is_amity_vendor_id(o.vendor_id)){
        if(match&&match->endpoint!=o.endpoint)return nullptr;
        match=&o;
    }
    return match;
}
// Only another Amity's adapter was heard by this name.
bool names_amity(const std::vector<m::CecObservation>& observations,const m::QualifiedDeviceName& name){
    bool amity=false;
    for(const auto& o:observations)if(o.osd_name&&o.endpoint.port==name.port&&*o.osd_name==name.osd_name){if(!m::is_amity_vendor_id(o.vendor_id))return false;amity=true;}
    return amity;
}
// Labels leave the adapter out while all of an Amity's equipment is on its
// first one, and name it on every label otherwise. Another Amity is not
// equipment here either.
void locate(std::vector<Choice>& choices,const cs::Configuration& config,const std::vector<m::CecObservation>& observations,const OwnerHostnames& names,bool has_added_amities) {
    std::set<m::OctopusId> several;
    for(const auto& c:choices)if(c.name.port.tentacle_id&&!names_amity(observations,c.name))several.insert(c.name.port.octopus_id);
    for(auto& c:choices)c.location=location(config,names,c.name,has_added_amities,several.count(c.name.port.octopus_id));
}
// New equipment is on an adapter that its Amity has now, which can be one that
// the saved configuration does not know yet.
const ComponentOwner* connected(const std::vector<ComponentOwner>& owners,const m::QualifiedDeviceName& name,std::string& error) {
    for(const auto& owner:owners)if(owner.id==name.port.octopus_id&&owner.supported_tentacles<=amity::max_tentacles&&name.port.tentacle_id<owner.supported_tentacles)return &owner;
    error="Choose an added Amity and one of its supported adapters";return nullptr;
}
bool dto_keys(const cJSON* value,std::initializer_list<const char*> allowed){
    if(!cJSON_IsObject(value))return false;
    std::set<std::string> seen;
    for(const auto* child=value->child;child;child=child->next){if(!child->string||!seen.insert(child->string).second)return false;bool known=false;for(const auto* key:allowed)known|=!strcmp(key,child->string);if(!known)return false;}return true;
}
std::string dto_text(const cJSON* value,const char* key){const auto* field=cJSON_GetObjectItemCaseSensitive(value,key);return cJSON_IsString(field)&&field->valuestring?field->valuestring:"";}
bool dto_string(const cJSON* value,const char* key,std::string& out,size_t maximum,bool optional=false){
    const auto* field=cJSON_GetObjectItemCaseSensitive(value,key);if(!field&&optional){out.clear();return true;}
    if(!cJSON_IsString(field)||!field->valuestring||strlen(field->valuestring)>maximum)return false;
    out=field->valuestring;for(unsigned char ch:out)if(ch<32||ch==127)return false;return true;
}
}
std::vector<ComponentOwner> component_owners(const cs::Configuration& config,const OwnerHostnames& names,
    const std::vector<m::OctopusId>& enrolled,const OwnerCapacities& capacities) {
    std::vector<ComponentOwner> out;
    for(const auto& owner:config.octopuses){
        if(config.controller_octopus_id!=owner.octopus_id&&!contains(enrolled,owner.octopus_id))continue;
        const auto current=capacities.find(owner.octopus_id);const auto capacity=current==capacities.end()?owner.supported_tentacles:current->second;
        if(!capacity||capacity>amity::max_tentacles)continue;
        const auto hostname=names.find(owner.octopus_id);
        out.push_back({owner.octopus_id,hostname==names.end()||hostname->second.empty()?"Name unavailable":hostname->second,capacity});
    }
    return out;
}
bool parse_component_submission(const cJSON* root,const cs::Configuration& config,ComponentSubmission& out,std::string& error) {
    const auto fail=[&](const char* message){error=message;return false;};
    if(!dto_keys(root,{"octopus_id","tentacle_id","osd_name","side","role"}))return fail("Unknown or invalid equipment field");
    ComponentSubmission value;
    const auto owner=m::OctopusId::parse(dto_text(root,"octopus_id"));const auto side=m::parse_side(dto_text(root,"side"));const auto* adapter=cJSON_GetObjectItemCaseSensitive(root,"tentacle_id");
    if(!owner||!side||!cJSON_IsNumber(adapter)||adapter->valuedouble!=adapter->valueint||adapter->valueint<0||adapter->valueint>static_cast<int>(amity::last_tentacle_id))return fail("Choose an Amity, adapter and connection side");
    value.role=dto_text(root,"role");if(value.role!="display"&&value.role!="source"&&value.role!="audio"&&value.role!="switch")return fail("Choose a component type");
    value.name.port={config.consortium_id,*owner,static_cast<uint8_t>(adapter->valueint),*side};
    if(!dto_string(root,"osd_name",value.name.osd_name,14)||!value.name.valid())return fail("Use an OSD name of 1 to 14 printable bytes");
    out=std::move(value);error.clear();return true;
}
bool component_choice(const cs::Configuration& config,const ComponentSubmission& submission,const std::vector<ComponentOwner>& owners,
    const std::vector<m::CecObservation>& observations,const OwnerHostnames& names,bool has_added_amities,Choice& out,std::string& error) {
    const auto fail=[&](const char* message){error=message;return false;};
    const auto& name=submission.name;
    if(!name.valid()||name.port.consortium_id!=config.consortium_id)return fail("Use a valid OSD name and connection");
    if(names_amity(observations,name))return fail("This is an Amity's name. Enter the name of your equipment");
    if(!connected(owners,name,error))return false;
    auto available=choices(config,observations,names,has_added_amities);
    auto choice=std::find_if(available.begin(),available.end(),[&](const auto& c){return c.name==name;});
    if(choice==available.end()){choice=available.insert(available.end(),Choice{});choice->name=name;}
    if(!typed(*choice))add_likely_roles(*choice,{submission.role});
    add_role(*choice,submission.role);
    locate(available,config,observations,names,has_added_amities);
    out=std::move(*choice);error.clear();return true;
}
bool parse_submission(const std::string& body,const cs::Configuration& config,Submission& out,std::string& error) {
    const auto fail=[&](const char* message){error=message;return false;};
    if(body.size()>cs::configuration_payload_limit)return fail("The activity document is too large");
    std::unique_ptr<cJSON,decltype(&cJSON_Delete)> root(parse_json_input(body),cJSON_Delete);
    if(!root||!dto_keys(root.get(),{"request_id","version","expected_config_revision","expected_presentation_revision","activities","device_choices"}))return fail("Unknown or invalid activity editor field");
    Submission value;const auto request=m::MessageId::parse(dto_text(root.get(),"request_id"));const auto semantic=m::parse_uint64(dto_text(root.get(),"expected_config_revision"));const auto presentation=m::parse_uint64(dto_text(root.get(),"expected_presentation_revision"));
    if(!request||!semantic||!presentation)return fail("Activity requests require canonical identities and revision strings");
    value.request_id=*request;value.expected={*semantic,*presentation};if(value.expected!=config.revisions())return fail("Activities changed. Reload before saving");
    const auto* version=cJSON_GetObjectItemCaseSensitive(root.get(),"version");const auto* rows=cJSON_GetObjectItemCaseSensitive(root.get(),"activities");
    if(!cJSON_IsNumber(version)||version->valuedouble!=1||!cJSON_IsArray(rows)||cJSON_GetArraySize(rows)>16)return fail("Use activity editor version 1 with at most sixteen activities");
    for(const auto* row=rows->child;row;row=row->next){
        const auto equipment=[&](const cJSON* from,const char* key,std::optional<m::QualifiedDeviceName>& name){
            std::string value;if(!dto_string(from,key,value,80,true))return false;
            if(!value.empty())name=m::parse_name_key(config.consortium_id,value);
            return value.empty()||name;
        };
        Row entry;if(!dto_keys(row,{"activity_id","name","display","source","audio","switch"})||!dto_string(row,"name",entry.name,63)||!equipment(row,"display",entry.display)||!equipment(row,"source",entry.source)||!equipment(row,"audio",entry.audio))return fail("Invalid activity field");
        if(cJSON_GetObjectItemCaseSensitive(row,"activity_id")){entry.activity_id=m::ActivityId::parse(dto_text(row,"activity_id"));if(!entry.activity_id)return fail("Invalid stable activity identity");}
        const auto* sw=cJSON_GetObjectItemCaseSensitive(row,"switch");
        if(sw&&!cJSON_IsNull(sw)){
            const auto* input=cJSON_GetObjectItemCaseSensitive(sw,"input");
            if(!dto_keys(sw,{"device","input"})||!cJSON_HasObjectItem(sw,"device")||!equipment(sw,"device",entry.switch_device)||!cJSON_IsNumber(input)||input->valuedouble!=input->valueint||input->valueint<0||input->valueint>255)return fail("Switch input must be between 0 and 255");
            entry.switch_input=static_cast<uint8_t>(input->valueint);
        }
        value.rows.push_back(std::move(entry));
    }
    out=std::move(value);error.clear();return true;
}
// What the activities use, and what was heard. An Amity that an activity uses as
// equipment is offered only in the fields that it is used for.
std::vector<Choice> choices(const cs::Configuration& config,const std::vector<m::CecObservation>& observations,const OwnerHostnames& names,bool has_added_amities) {
    std::vector<Choice> out;
    const auto at=[&](const m::QualifiedDeviceName& name){return std::find_if(out.begin(),out.end(),[&](const auto& c){return c.name==name;});};
    for(const auto& a:config.activities)for(const auto& [role,name]:uses(a))if(*name){
        auto choice=at(**name);if(choice==out.end()){choice=out.insert(out.end(),Choice{});choice->name=**name;}
        add_role(*choice,role);
    }
    for(auto& choice:out){
        if(const auto* o=observed(observations,choice.name))choice.observation=*o;
        if(typed(choice))for(const auto& role:type_roles(choice.observation->device_type))add_role(choice,role);
        else if(!names_amity(observations,choice.name))add_likely_roles(choice,std::vector(choice.roles));
    }
    for(const auto& o:observations){
        if(o.stale||!o.osd_name||m::is_amity_vendor_id(o.vendor_id))continue;
        m::QualifiedDeviceName name{o.endpoint.port,*o.osd_name};if(!name.valid()||!observed(observations,name)||at(name)!=out.end())continue;
        if(std::none_of(config.octopuses.begin(),config.octopuses.end(),[&](const auto& b){return b.octopus_id==name.port.octopus_id&&name.port.tentacle_id<b.supported_tentacles;}))continue;
        Choice choice;choice.name=name;choice.roles=type_roles(o.device_type);choice.observation=o;
        if(!choice.roles.empty())out.push_back(std::move(choice));
    }
    locate(out,config,observations,names,has_added_amities);
    return out;
}
bool parse_restore_request(const cJSON* root,const cs::Configuration& current,m::BootId boot,cs::Configuration& backup,std::string& error){
    if(!boot||!dto_keys(root,{"request_id","expected_config_revision","expected_presentation_revision","expected_boot_id","confirm","previous_controller_isolated","configuration"})||!m::MessageId::parse(dto_text(root,"request_id"))||dto_text(root,"expected_boot_id")!=boot.str()||!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root,"confirm"))||!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root,"previous_controller_isolated"))){error="Review the current main Amity and confirm the previous main is switched off and disconnected before restoring";return false;}
    const auto semantic=m::parse_uint64(dto_text(root,"expected_config_revision"));const auto presentation=m::parse_uint64(dto_text(root,"expected_presentation_revision"));
    if(!semantic||!presentation||cs::RevisionPair{*semantic,*presentation}!=current.revisions()){error="The saved configuration changed. Review it before restoring";return false;}
    const auto* configuration=cJSON_GetObjectItemCaseSensitive(root,"configuration");if(!cJSON_IsObject(configuration)){error="Choose a complete saved configuration";return false;}
    char* encoded=cJSON_PrintUnformatted(configuration);const std::string raw=encoded?encoded:"";cJSON_free(encoded);
    if(cs::parse_configuration(raw,backup,error))return true;
    // The browser shows this text; the parser's reason names saved-format internals.
    ESP_LOGW("web","Backup rejected: %s",error.c_str());
    error="This backup is from an unsupported Amity version or is damaged.";return false;
}
std::vector<m::ActivityId> projected_activities(const cs::Configuration& config) {
    auto result=cs::ordered_activities(config);if(result.size()>16)result.resize(16);
    return result;
}
bool edit(const cs::Configuration& previous,const std::vector<Row>& rows,const std::vector<ComponentOwner>& owners,
    const std::vector<m::CecObservation>& observations,const std::function<bool(uint8_t*,size_t)>& random,cs::Configuration& out,std::vector<std::string>& unresolved,std::string& error) {
    const auto fail=[&](const char* reason){error=reason;return false;};
    if(!previous.controller_octopus_id||!cs::validate_configuration(previous,error)||rows.size()>16)return fail("The saved activity configuration is not ready for editing");
    const auto projection=projected_activities(previous);auto candidate=previous;
    std::set<m::ActivityId> retained;std::set<std::string> names;std::vector<m::ActivityId> order;unresolved.clear();
    const auto fresh=[&](auto tag){using Id=decltype(tag);auto value=Id::generate(random);return value.value_or(Id{});};
    // Equipment that an activity uses stays available while its Amity is away.
    // Other equipment does not have to be heard, only to have a connection.
    const auto accepts=[&](const std::optional<m::QualifiedDeviceName>& name,const char* role)->bool{
        if(!name)return true;
        if(names_amity(observations,*name)&&!used(previous,*name,role))return fail("This is an Amity's name. Choose your equipment instead");
        if(used(previous,*name))return true;
        const auto* owner=connected(owners,*name,error);if(!owner)return false;
        for(auto& saved:candidate.octopuses)if(saved.octopus_id==owner->id)saved.supported_tentacles=std::max(saved.supported_tentacles,owner->supported_tentacles);
        return true;
    };
    for(const auto& row:rows){
        if(row.name.empty()||row.name.size()>63||!names.insert(row.name).second)return fail("Use distinct activity names of at most 63 bytes");
        cs::ConfiguredActivity activity;
        if(row.activity_id){
            if(!contains(projection,*row.activity_id)||!retained.insert(*row.activity_id).second)return fail("An activity identity is unknown or repeated");
            const auto found=std::find_if(previous.activities.begin(),previous.activities.end(),[&](const auto& a){return a.activity_id==*row.activity_id;});if(found==previous.activities.end())return fail("The activity no longer exists");activity=*found;
        }else{
            activity.activity_id=fresh(m::ActivityId{});
            if(!activity.activity_id||contains(projection,activity.activity_id)||!retained.insert(activity.activity_id).second)return fail("Activity identity allocation failed");
        }
        activity.label=row.name;
        activity.switch_input=row.switch_input;
        activity.display=row.display;activity.source=row.source;activity.audio=row.audio;activity.switch_device=row.switch_device;
        for(const auto& [role,name]:uses(activity))if(!accepts(*name,role))return false;
        candidate.activities.erase(std::remove_if(candidate.activities.begin(),candidate.activities.end(),[&](const auto& a){return a.activity_id==activity.activity_id;}),candidate.activities.end());candidate.activities.push_back(activity);order.push_back(activity.activity_id);
    }
    const auto removed=[&](m::ActivityId id){return contains(projection,id)&&!retained.count(id);};
    candidate.activities.erase(std::remove_if(candidate.activities.begin(),candidate.activities.end(),[&](const auto& a){return removed(a.activity_id);}),candidate.activities.end());
    candidate.activity_order=order;for(const auto& id:cs::ordered_activities(previous))if(!contains(projection,id)&&!contains(candidate.activity_order,id))candidate.activity_order.push_back(id);
    cs::reconcile_external_slots(previous,candidate);
    if(!cs::validate_configuration(candidate,error))return false;
    out=std::move(candidate);error.clear();return true;
}
}
