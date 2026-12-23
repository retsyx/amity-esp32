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
std::vector<std::string> roles(const std::string& kind) {
    if(kind=="display")return {"display","audio"};
    if(kind=="source")return {"source"};
    if(kind=="receiver"||kind=="audio")return {"audio","switch"};
    if(kind=="switch")return {"switch"};
    return {};
}
std::string kind(uint8_t type) {
    if(type==0)return "display";
    if(type==1||type==3||type==4)return "source";
    if(type==5)return "receiver";
    if(type==6||type==7)return "switch";
    return "placeholder";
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
std::string component_value(std::optional<m::ComponentId> id) { return id?"component:"+id->str():std::string{}; }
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
    if(!dto_keys(root,{"request_id","expected_config_revision","expected_presentation_revision","octopus_id","tentacle_id","osd_name","side","role"}))return fail("Unknown or invalid equipment field");
    ComponentSubmission value;const auto request=m::MessageId::parse(dto_text(root,"request_id"));const auto semantic=m::parse_uint64(dto_text(root,"expected_config_revision"));const auto presentation=m::parse_uint64(dto_text(root,"expected_presentation_revision"));
    if(!request||!semantic||!presentation)return fail("Equipment requests require current saved revisions");
    value.request_id=*request;value.expected={*semantic,*presentation};if(value.expected!=config.revisions())return fail("Equipment changed. Reload before adding a component");
    const auto owner=m::OctopusId::parse(dto_text(root,"octopus_id"));const auto side=m::parse_side(dto_text(root,"side"));const auto* adapter=cJSON_GetObjectItemCaseSensitive(root,"tentacle_id");
    if(!owner||!side||!cJSON_IsNumber(adapter)||adapter->valuedouble!=adapter->valueint||adapter->valueint<0||adapter->valueint>static_cast<int>(amity::last_tentacle_id))return fail("Choose an Amity, adapter and connection side");
    value.role=dto_text(root,"role");if(value.role!="display"&&value.role!="source"&&value.role!="audio"&&value.role!="switch")return fail("Choose a component type");
    value.name.port={config.consortium_id,*owner,static_cast<uint8_t>(adapter->valueint),*side};
    if(!dto_string(root,"osd_name",value.name.osd_name,14)||!value.name.valid())return fail("Use an OSD name of 1 to 14 printable bytes");
    out=std::move(value);error.clear();return true;
}
bool add_component(const cs::Configuration& previous,const ComponentSubmission& submission,const std::vector<ComponentOwner>& owners,
    const std::function<bool(uint8_t*,size_t)>& random,cs::Configuration& out,m::ComponentId& id,std::string& error,
    const std::vector<m::CecObservation>& observations) {
    const auto fail=[&](const char* message){error=message;return false;};
    if(submission.expected!=previous.revisions()||!cs::validate_configuration(previous,error))return fail("The saved equipment changed. Reload before adding a component");
    const auto& name=submission.name;
    if(!name.valid()||name.port.consortium_id!=previous.consortium_id)return fail("Use a valid OSD name and connection");
    if(names_amity(observations,name))return fail("This is an Amity's name. Enter the name of your equipment");
    const auto owner=std::find_if(owners.begin(),owners.end(),[&](const auto& item){return item.id==name.port.octopus_id;});
    if(owner==owners.end()||!owner->supported_tentacles||owner->supported_tentacles>amity::max_tentacles||name.port.tentacle_id>=owner->supported_tentacles)return fail("Choose an added Amity and one of its supported adapters");
    const std::string kind=submission.role=="display"?"display":submission.role=="source"?"source":submission.role=="audio"?"receiver":submission.role=="switch"?"switch":"";
    if(kind.empty())return fail("Choose a component type");
    auto candidate=previous;
    for(const auto& component:candidate.components)if(component.record.qualified_name==name){
        if(!contains(roles(component.kind),submission.role))return fail("This OSD name and connection are already saved as another component type");
        id=component.record.component_id;out=std::move(candidate);error.clear();return true;
    }
    // A newer owner's reported capacity may exceed its retained configuration.
    // Preserve existing selectors while admitting the owner's current adapters.
    const auto configured=std::find_if(candidate.octopuses.begin(),candidate.octopuses.end(),[&](const auto& item){return item.octopus_id==owner->id;});
    if(configured==candidate.octopuses.end())return fail("Choose an added Amity");
    configured->supported_tentacles=std::max(configured->supported_tentacles,owner->supported_tentacles);
    cs::ConfiguredComponent component;const auto allocated=m::ComponentId::generate(random);
    if(!allocated||std::any_of(candidate.components.begin(),candidate.components.end(),[&](const auto& item){return item.record.component_id==*allocated;}))return fail("Component identity allocation failed");
    component.record.component_id=*allocated;component.record.qualified_name=name;component.record.label=name.osd_name;component.kind=kind;candidate.components.push_back(std::move(component));
    if(!cs::validate_configuration(candidate,error))return false;
    id=*allocated;out=std::move(candidate);error.clear();return true;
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
        Row entry;if(!dto_keys(row,{"activity_id","name","display","source","audio","switch"})||!dto_string(row,"name",entry.name,63)||!dto_string(row,"display",entry.display,80,true)||!dto_string(row,"source",entry.source,80,true)||!dto_string(row,"audio",entry.audio,80,true))return fail("Invalid activity field");
        if(cJSON_GetObjectItemCaseSensitive(row,"activity_id")){entry.activity_id=m::ActivityId::parse(dto_text(row,"activity_id"));if(!entry.activity_id)return fail("Invalid stable activity identity");}
        const auto* sw=cJSON_GetObjectItemCaseSensitive(row,"switch");
        if(sw&&!cJSON_IsNull(sw)){
            const auto* input=cJSON_GetObjectItemCaseSensitive(sw,"input");
            if(!dto_keys(sw,{"device","input"})||!dto_string(sw,"device",entry.switch_device,80)||!cJSON_IsNumber(input)||input->valuedouble!=input->valueint||input->valueint<0||input->valueint>255)return fail("Switch input must be between 0 and 255");
            entry.switch_input=static_cast<uint8_t>(input->valueint);
        }
        value.rows.push_back(std::move(entry));
    }
    out=std::move(value);error.clear();return true;
}
// An Amity saved as equipment before is offered only in the fields that an
// activity still uses it for.
std::vector<Choice> choices(const cs::Configuration& config,const std::vector<m::CecObservation>& observations,const OwnerHostnames& names,bool has_added_amities) {
    std::vector<Choice> out;
    // Labels leave the adapter out while all of an Amity's equipment is on its
    // first one, and name it on every label otherwise. Another Amity is not
    // equipment here either.
    std::set<m::OctopusId> several;
    for(const auto& c:config.components){
        Choice choice;choice.value=component_value(c.record.component_id);choice.component_id=c.record.component_id;
        choice.title=!c.record.label.empty()?c.record.label:(c.record.qualified_name?c.record.qualified_name->osd_name:"Not identified yet");
        const bool amity=c.record.qualified_name&&names_amity(observations,*c.record.qualified_name);
        if(!amity)choice.roles=roles(c.kind);
        if(c.record.qualified_name){
            choice.native_name=c.record.qualified_name;
            if(const auto* o=observed(observations,*choice.native_name))choice.observation=*o;
            if(!amity&&choice.native_name->port.tentacle_id)several.insert(choice.native_name->port.octopus_id);
        }else choice.location="Connection needs assignment";
        // Existing unresolved fields remain editable without silently removing
        // their logical identity, even when their former type is unavailable.
        for(const auto& a:config.activities){
            for(const auto& entry:std::vector<std::pair<std::optional<m::ComponentId>,std::string>>{{a.display,"display"},{a.source,"source"},{a.audio,"audio"},{a.switch_device,"switch"}})
                if(entry.first==c.record.component_id&&!contains(choice.roles,entry.second))choice.roles.push_back(entry.second);
        }
        out.push_back(std::move(choice));
    }
    std::set<std::string> seen;
    for(const auto& o:observations){
        if(o.stale||!o.osd_name||m::is_amity_vendor_id(o.vendor_id))continue;
        m::QualifiedDeviceName name{o.endpoint.port,*o.osd_name};if(!name.valid()||!observed(observations,name))continue;
        const auto key=m::name_json(name);
        if(!seen.insert(key).second||std::any_of(config.components.begin(),config.components.end(),[&](const auto& c){return c.record.qualified_name==name;}))continue;
        if(std::none_of(config.octopuses.begin(),config.octopuses.end(),[&](const auto& b){return b.octopus_id==name.port.octopus_id&&name.port.tentacle_id<b.supported_tentacles;}))continue;
        Choice choice;choice.value="native:"+cs::sha256_hex(key);choice.title=name.osd_name;choice.roles=roles(kind(o.device_type));choice.native_name=name;choice.observation=o;
        if(choice.roles.empty())continue;
        if(name.port.tentacle_id)several.insert(name.port.octopus_id);
        out.push_back(std::move(choice));
    }
    for(auto& choice:out)if(choice.native_name)choice.location=location(config,names,*choice.native_name,has_added_amities,several.count(choice.native_name->port.octopus_id));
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
bool edit(const cs::Configuration& previous,const std::vector<Row>& rows,const std::vector<Choice>& available,
    const std::function<bool(uint8_t*,size_t)>& random,cs::Configuration& out,std::vector<std::string>& unresolved,std::string& error) {
    const auto fail=[&](const char* reason){error=reason;return false;};
    if(!previous.controller_octopus_id||!cs::validate_configuration(previous,error)||rows.size()>16)return fail("The saved activity configuration is not ready for editing");
    const auto projection=projected_activities(previous);auto candidate=previous;
    std::set<m::ActivityId> retained;std::set<std::string> names;std::vector<m::ActivityId> order;unresolved.clear();
    const auto fresh=[&](auto tag){using Id=decltype(tag);auto value=Id::generate(random);return value.value_or(Id{});};
    const auto selected=[&](const std::string& value,const char* role,std::optional<m::ComponentId>& id)->bool{
        id.reset();if(value.empty())return true;
        const auto choice=std::find_if(available.begin(),available.end(),[&](const auto& c){return c.value==value&&contains(c.roles,std::string(role));});
        if(choice==available.end()){error="Choose identified equipment from this activity field's list";return false;}
        if(choice->component_id){id=choice->component_id;return true;}
        if(!choice->native_name)return fail("The selected equipment has no scoped OSD name");
        for(const auto& c:candidate.components)if(c.record.qualified_name==*choice->native_name){id=c.record.component_id;return true;}
        cs::ConfiguredComponent c;c.record.component_id=fresh(m::ComponentId{});if(!c.record.component_id)return fail("Equipment identity allocation failed");
        c.record.qualified_name=*choice->native_name;c.record.label=choice->title;c.kind=choice->observation?kind(choice->observation->device_type):(std::string(role)=="display"?"display":std::string(role)=="source"?"source":"receiver");id=c.record.component_id;candidate.components.push_back(std::move(c));return true;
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
        if(!selected(row.display,"display",activity.display)||!selected(row.source,"source",activity.source)||!selected(row.audio,"audio",activity.audio)||!selected(row.switch_device,"switch",activity.switch_device))return false;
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
