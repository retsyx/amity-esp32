// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#include "group_firmware_update.hpp"
#include "amity/consortium/update.hpp"
#include "system_configuration.hpp"
#include "system_services.hpp"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include <algorithm>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <map>
namespace system_services::updates {
namespace {
namespace c=amity::consortium;namespace m=amity::system;
constexpr uint64_t peer_timeout_ms=120000,retry_ms=60000,activation_window_ms=10000;
// A complete transfer takes about 95 seconds. One lost near its end needs time
// to reconnect and to repeat what was already sent before it can get further.
constexpr uint64_t repeat_timeout_ms=240000;
constexpr unsigned transfer_restarts=3,longest_retry_shift=5;
// Transfers and restart instructions proceed promptly; nothing else needs a
// faster check than once a second.
constexpr uint32_t step_ms=20,idle_ms=1000;
struct Target {
    m::OctopusId owner;
    uint64_t offset=0,last_progress=0,next_attempt=0;
    std::string phase="queued",error;
    m::MessageId begin{};
    // Across restarts: repeating bytes already sent is not progress.
    uint64_t furthest=0;unsigned restarts=0;
};
struct Cohort {
    m::MessageId id;
    ReleaseManifest release;
    std::string signature,error,phase="idle";
    bool automatic=false;
    size_t current=0;
    uint64_t activate_at=0;
    std::vector<Target> targets;
};
std::mutex gate,worker_gate,ack_gate,wake_gate;
std::condition_variable changed,woken;
bool wake_pending=false;
void wake_worker(){{std::lock_guard<std::mutex> lock(wake_gate);wake_pending=true;}woken.notify_all();}
Cohort cohort;CohortHooks hooks;m::OctopusId local;
std::string last_failed_upload="null";
struct Pending {m::OctopusId owner;m::MessageId request;std::optional<c::Json> result;};
std::optional<Pending> pending;
struct Retry {m::BootId boot;std::string image,source;unsigned attempts=0;uint64_t after=0;unsigned rounds=0;};
std::map<m::OctopusId,Retry> retries;
std::mutex incoming_gate;
m::OctopusId incoming_owner;
m::MessageId incoming_begin;
std::string incoming_release;
uint64_t now(){return uint64_t(esp_timer_get_time()/1000);}
std::string quote(std::string_view value){return m::json_quote(value);}
std::string string(const c::Json& value,const char* field){const auto* p=value.get(field);return p&&p->type==c::Json::Type::string?p->string:"";}
uint64_t decimal(const c::Json& value,const char* field){uint64_t n=0;c::decimal(value.get(field),n);return n;}
m::MessageId fresh(){return m::MessageId::generate([](uint8_t* bytes,size_t count){esp_fill_random(bytes,count);return true;}).value_or(m::MessageId{});}
// Requests after update_begin name the release they act on.
std::string release_request(m::MessageId id,const ReleaseManifest& release,std::string_view fields={}){return "{\"request_id\":"+quote(id.str())+",\"release_id\":"+quote(release.release_id)+std::string(fields)+"}";}
bool busy(){return cohort.phase=="uploading"||cohort.phase=="distributing"||cohort.phase=="activating";}
std::string report_job(const Cohort& value);
void fail_job(const std::string& error){
    std::vector<m::OctopusId> owners;
    {std::lock_guard<std::mutex> lock(gate);cohort.phase="failed";cohort.error=error;
        for(auto& target:cohort.targets){
            if(target.owner!=local)owners.push_back(target.owner);
            if(target.phase=="uploading"||target.phase=="activating"||
               (target.owner==local&&cohort.current>=cohort.targets.size())){target.phase="failed";target.error=error;}
        }
        if(!cohort.automatic)last_failed_upload=report_job(cohort);
    }
    if(hooks.owner_maintenance)for(auto owner:owners)hooks.owner_maintenance(owner,false);
}
bool authority(){const auto state=c::runtime_status();return state.initialized&&state.coordinator&&state.authority_ready&&!state.member&&firmware_ready();}
std::optional<c::RuntimePeerStatus> peer(m::OctopusId owner){for(const auto& p:c::runtime_peers())if(p.id==owner)return p;return {};}
bool available(const c::RuntimePeerStatus& p){return p.enrolled&&!p.provisional&&(p.ready||p.management_ready);}
std::string report_job(const Cohort& value){
    std::string out="{\"job_id\":"+quote(value.id?value.id.str():"")+",\"phase\":"+quote(value.phase)+",\"automatic\":"+(value.automatic?"true":"false")+",\"error\":"+quote(value.error)+",\"firmware_version\":"+quote(value.release.firmware_version)+",\"image_elf_sha256\":"+quote(value.release.image_elf_sha256)+",\"image_bytes\":\""+std::to_string(value.release.image_bytes)+"\",\"targets\":[";
    for(const auto& target:value.targets){if(out.back()!='[')out+=',';out+="{\"octopus_id\":"+quote(target.owner.str())+",\"offset\":\""+std::to_string(target.offset)+"\",\"phase\":"+quote(target.phase)+",\"error\":"+quote(target.error)+"}";}
    return out+"]}";
}
bool exchange(m::OctopusId owner,c::Kind kind,std::string payload,m::MessageId request,c::Json& response,uint32_t timeout=65000){
    {std::lock_guard<std::mutex> lock(ack_gate);pending=Pending{owner,request,{}};}
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeout);
    bool admitted=false;
    while(std::chrono::steady_clock::now()<deadline){
        const auto sent=kind==c::Kind::update_install?c::runtime_stage_update(owner,payload,5000):c::runtime_send_update(owner,kind,payload,5000);
        if(sent==ESP_OK){admitted=true;break;}
        if(sent!=ESP_ERR_NO_MEM)break;
        const auto current=peer(owner);if(!current||!available(*current))break;
        // This waits only for local FIFO capacity. No application message has
        // been admitted yet, so retrying cannot duplicate a stream frame.
        std::unique_lock<std::mutex> lock(ack_gate);
        changed.wait_until(lock,std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(20)));
    }
    std::unique_lock<std::mutex> lock(ack_gate);
    if(!admitted){pending.reset();return false;}
    bool received=false;
    while(std::chrono::steady_clock::now()<deadline){
        const auto tick=std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(250));
        if(changed.wait_until(lock,tick,[]{return pending&&pending->result.has_value();})){received=true;break;}
        // A logical connection restart aborts the old upload. Stop waiting so
        // its maintenance fence cannot prevent that same TLS from recovering.
        lock.unlock();const auto current=peer(owner);const bool usable=current&&available(*current);lock.lock();
        if(!usable)break;
    }
    if(received)response=std::move(*pending->result);
    pending.reset();return received;
}
c::Error result(m::OctopusId owner,const c::Json& value){
    std::lock_guard<std::mutex> lock(ack_gate);m::MessageId id;
    if(!pending||pending->owner!=owner||!c::id(value.get("request_id"),id)||pending->request!=id)return c::Error::transaction_conflict;
    pending->result=value;changed.notify_all();return c::Error::none;
}
std::string receiver_result(const c::Envelope& envelope,const char* stage){
    return "{\"request_id\":"+quote(string(envelope.payload,"request_id"))+",\"stage\":"+quote(stage)+"}";
}
c::Error receive(m::OctopusId owner,const c::Envelope& envelope){
    if(envelope.kind==c::Kind::update_chunk){
        std::lock_guard<std::mutex> lock(incoming_gate);
        if(!envelope.update_chunk||!incoming_begin||incoming_owner!=owner||
           envelope.update_chunk->begin_id!=incoming_begin)return c::Error::transaction_conflict;
        const auto& chunk=*envelope.update_chunk;std::string error;
        const auto applied=peer_chunk(incoming_release,chunk.offset,chunk.bytes,error);
        if(applied==ESP_OK)return c::Error::none;
        peer_abort("Firmware stream rejected; current firmware retained");incoming_begin={};
        return applied==ESP_ERR_INVALID_ARG?c::Error::transaction_conflict:c::Error::storage_failure;
    }
    std::string error;esp_err_t applied=ESP_ERR_INVALID_ARG;const char* stage="rejected";
    const auto& request=envelope.payload;
    if(envelope.kind==c::Kind::update_begin){ReleaseManifest manifest;const auto signature=string(request,"signature_hex");
        if(validate_release(string(request,"canonical_manifest"),signature,manifest,error)==ESP_OK){
            const auto begin=*m::MessageId::parse(string(request,"request_id"));
            {
                std::lock_guard<std::mutex> lock(incoming_gate);
                if(incoming_begin&&incoming_owner==owner&&incoming_begin!=begin){
                    peer_abort("A new firmware transfer replaced the incomplete upload");incoming_begin={};
                }
            }
            applied=peer_begin(manifest,signature,error);
            if(applied==ESP_OK){stage="ready";std::lock_guard<std::mutex> lock(incoming_gate);incoming_owner=owner;incoming_begin=begin;incoming_release=manifest.release_id;}
        }
    }else{
        const auto release_id=string(request,"release_id");
        bool matching=false;{std::lock_guard<std::mutex> lock(incoming_gate);matching=incoming_begin&&incoming_owner==owner&&incoming_release==release_id;}
        // Durable staged images may be activated on a fresh authenticated stream.
        if(envelope.kind==c::Kind::update_install&&string(request,"phase")=="activate"&&!matching){ReleaseManifest staged;std::string signature;matching=partition_release(false,staged,signature,error)==ESP_OK&&staged.release_id==release_id;}
        if(!matching){c::runtime_send_update(owner,c::Kind::update_result,receiver_result(envelope,"rejected"),5000);return c::Error::transaction_conflict;}
        if(envelope.kind==c::Kind::update_install){
            const bool staging=string(request,"phase")=="stage";
            applied=staging?peer_stage(release_id,error):peer_install(release_id,error,uint32_t(decimal(request,"reboot_delay_ms")));
            if(staging&&applied!=ESP_OK)peer_abort("Firmware staging failed; current firmware retained");
            if(applied==ESP_OK)stage=staging?"staged":"installing";
        }else if(envelope.kind==c::Kind::update_abort){peer_abort("Main Amity cancelled the update");applied=ESP_OK;stage="aborted";}
        else return c::Error::unsupported_kind;
    }
    if(c::runtime_send_update(owner,c::Kind::update_result,receiver_result(envelope,stage),5000)!=ESP_OK)return c::Error::queue_full;
    return applied==ESP_OK?c::Error::none:applied==ESP_ERR_INVALID_ARG?c::Error::invalid_message:applied==ESP_ERR_INVALID_STATE?c::Error::not_ready:c::Error::storage_failure;
}
void disconnected(m::OctopusId owner,m::MessageId begin){std::lock_guard<std::mutex> lock(incoming_gate);if(incoming_owner==owner&&incoming_begin==begin){incoming_begin={};peer_abort("The update connection closed; current firmware retained");}}
void retry_later(const Target& target,const ReleaseManifest& source,bool failed_boot=false){
    const auto current=peer(target.owner);if(!current)return;
    std::lock_guard<std::mutex> lock(gate);
    auto& retry=retries[target.owner];
    if(retry.image!=current->firmware_identity||retry.source!=source.image_elf_sha256)retry={current->boot_id,current->firmware_identity,source.image_elf_sha256,0,0};
    if(failed_boot&&current->boot_id&&current->boot_id!=retry.boot)++retry.attempts;
    // Pause longer after each round, up to half an hour, so that a member that
    // keeps failing leaves room for other members and for new uploads.
    retry.after=now()+(retry_ms<<std::min(retry.rounds++,longest_retry_shift));
}
void start_catchup(){
    if(!authority())return;
    const auto* app=esp_app_get_description();const auto own=m::hex(std::string_view(reinterpret_cast<const char*>(app->app_elf_sha256),32));
    for(const auto& current:c::runtime_peers()){
        if(!available(current)||current.firmware_identity.empty()||current.firmware_identity==own)continue;
        {
            std::lock_guard<std::mutex> lock(gate);if(busy())return;
            auto& retry=retries[current.id];
            if(retry.image!=current.firmware_identity||retry.source!=own)retry={current.boot_id,current.firmware_identity,own,0,0};
            if(retry.attempts>=3||now()<retry.after)continue;
            retry.boot=current.boot_id;
        }
        ReleaseManifest release;std::string signature,error;
        if(partition_release(true,release,signature,error)!=ESP_OK){
            Cohort failed;failed.id=fresh();failed.automatic=true;failed.phase="failed";failed.error=error;
            failed.release.image_elf_sha256=own;failed.release.firmware_version=app->version;
            failed.targets.push_back({current.id,0,now(),0,"failed",error});
            std::lock_guard<std::mutex> lock(gate);retries[current.id].attempts=3;if(!busy())cohort=std::move(failed);return;
        }
        Cohort next;next.id=fresh();next.release=std::move(release);next.signature=std::move(signature);next.automatic=true;next.phase="distributing";next.targets.push_back({current.id,0,now(),0,"queued",""});
        std::lock_guard<std::mutex> lock(gate);if(!busy())cohort=std::move(next);return;
    }
}
void distribute(){
    Cohort snapshot;{std::lock_guard<std::mutex> lock(gate);snapshot=cohort;}
    if(snapshot.current>=snapshot.targets.size()){
        std::lock_guard<std::mutex> lock(gate);
        if(snapshot.automatic&&snapshot.targets.front().phase=="skipped"){cohort.phase="failed";cohort.error=snapshot.targets.front().error;return;}
        cohort.phase="activating";cohort.current=0;cohort.activate_at=now()+activation_window_ms;return;
    }
    auto target=snapshot.targets[snapshot.current];
    if(target.owner==local||target.phase=="staged"||target.phase=="skipped"){
        std::lock_guard<std::mutex> lock(gate);++cohort.current;return;
    }
    if(now()<target.next_attempt)return;
    if(!target.last_progress)target.last_progress=now();
    const auto current=peer(target.owner);
    std::string error;
    bool success=false,backpressured=false,stream_failed=false,staging=false,rejected_image=false;
    c::Json response;const auto id=fresh();
    if(!current||!available(*current))error="Waiting for this Amity to connect.";
    else if(target.phase=="queued"){
        if(hooks.owner_maintenance)hooks.owner_maintenance(target.owner,true);
        success=exchange(target.owner,c::Kind::update_begin,"{\"request_id\":"+quote(id.str())+",\"canonical_manifest\":"+quote(snapshot.release.canonical)+",\"signature_hex\":"+quote(snapshot.signature)+"}",id,response)&&string(response,"stage")=="ready";
        if(success){target.phase="uploading";target.offset=0;target.begin=id;}else {error="This Amity has not accepted the firmware.";if(hooks.owner_maintenance)hooks.owner_maintenance(target.owner,false);}
    }else if(target.offset<snapshot.release.image_bytes){
        // Feed the existing bounded link FIFO, never another transfer queue.
        // Offset means locally admitted bytes; only staging confirms receipt.
        for(unsigned turn=0;turn<16&&target.offset<snapshot.release.image_bytes;++turn){
            std::string bytes;const auto count=size_t(std::min<uint64_t>(2048,snapshot.release.image_bytes-target.offset));
            const auto read=snapshot.automatic?read_running_image(target.offset,count,bytes,error):read_staged_image(target.offset,count,bytes,error);
            if(read!=ESP_OK){const auto abort=fresh();c::Json ignored;exchange(target.owner,c::Kind::update_abort,release_request(abort,snapshot.release),abort,ignored,1000);retry_later(target,snapshot.release);fail_job(error);return;}
            const auto sent=c::runtime_send_update(target.owner,c::Kind::update_chunk,
                c::encode_update_chunk(target.begin,target.offset,bytes),5000);
            if(sent==ESP_ERR_NO_MEM){backpressured=true;break;}
            if(sent!=ESP_OK){stream_failed=true;error="Waiting for the firmware connection.";break;}
            target.offset+=bytes.size();success=true;
        }
    }else{
        staging=true;
        success=exchange(target.owner,c::Kind::update_install,release_request(id,snapshot.release,",\"phase\":\"stage\""),id,response)&&string(response,"stage")=="staged";
        rejected_image=string(response,"stage")=="rejected";
        if(success){target.phase="staged";if(hooks.owner_maintenance)hooks.owner_maintenance(target.owner,false);}else error="This Amity has not confirmed firmware validation.";
    }
    if(success&&!stream_failed){if(target.offset>target.furthest){target.furthest=target.offset;target.last_progress=now();}target.error.clear();target.next_attempt=0;}
    else{
        target.error=backpressured?"":std::move(error);target.next_attempt=backpressured?0:now()+1000;
        // Only this member refused the image: other members and the main keep a
        // user's update. A catch-up has no other member to continue with.
        if(rejected_image&&snapshot.automatic){
            retry_later(target,snapshot.release);
            fail_job("Firmware image validation failed. All devices retained their current firmware.");
            return;
        }
        // If a peer restarted or rejected its transfer, begin again rather than
        // repeatedly submitting an obsolete offset to a fresh receiver.
        const auto after=peer(target.owner);
        if(target.phase!="skipped"&&(!after||!available(*after)||stream_failed||staging)){
            if(hooks.owner_maintenance)hooks.owner_maintenance(target.owner,false);
            if(target.phase=="uploading")++target.restarts;
            target.phase="queued";target.offset=0;
        }
        // Only a member that is connected can be repeating its transfer.
        const auto limit=target.restarts&&after&&available(*after)?repeat_timeout_ms:peer_timeout_ms;
        if(target.phase!="skipped"&&(target.restarts>transfer_restarts||now()-target.last_progress>=limit)){
            if(hooks.owner_maintenance)hooks.owner_maintenance(target.owner,false);
            target.phase="skipped";target.error="This Amity could not be updated now. It will be retried automatically.";retry_later(target,snapshot.release);
            if(current&&available(*current)){const auto abort=fresh();c::Json ignored;exchange(target.owner,c::Kind::update_abort,release_request(abort,snapshot.release),abort,ignored,1000);}
        }
    }
    std::lock_guard<std::mutex> lock(gate);cohort.targets[snapshot.current]=std::move(target);
    if(cohort.targets[snapshot.current].phase=="staged"||cohort.targets[snapshot.current].phase=="skipped")++cohort.current;
}
void activate(){
    Cohort snapshot;{std::lock_guard<std::mutex> lock(gate);snapshot=cohort;}
    if(snapshot.current<snapshot.targets.size()){
        auto target=snapshot.targets[snapshot.current];
        if(target.owner!=local&&target.phase=="staged"){
            if(hooks.owner_maintenance)hooks.owner_maintenance(target.owner,true);
            const auto delay=snapshot.activate_at>now()?snapshot.activate_at-now():uint64_t(1000);
            const auto id=fresh();
            // Validation finished at the staging barrier. Admit every restart
            // instruction before selecting our own image, without serializing
            // reboot timing behind application replies. Fresh hellos verify
            // the running image after activation.
            const bool sent=c::runtime_send_update(target.owner,c::Kind::update_install,release_request(id,snapshot.release,",\"phase\":\"activate\",\"reboot_delay_ms\":\""+std::to_string(delay)+"\""),5000)==ESP_OK;
            target.phase=sent?"activating":"skipped";
            if(!sent)target.error="Restart could not be sent. The firmware will be checked on reconnection.";
        }
        std::lock_guard<std::mutex> lock(gate);cohort.targets[snapshot.current]=std::move(target);++cohort.current;return;
    }
    if(snapshot.automatic){
        const auto current=peer(snapshot.targets.front().owner);
        if(current&&current->firmware_identity==snapshot.release.image_elf_sha256){
            // Matching authenticated firmware may synchronize normally. Do not
            // keep its owner fenced while waiting for that synchronization.
            if(hooks.owner_maintenance)hooks.owner_maintenance(current->id,false);
            if(current->ready){std::lock_guard<std::mutex> lock(gate);cohort.targets.front().phase="complete";cohort.phase="complete";retries.erase(current->id);return;}
        }
        if(now()<snapshot.activate_at+peer_timeout_ms)return;
        retry_later(snapshot.targets.front(),snapshot.release,true);
        fail_job("The Amity has not returned with the expected firmware.");return;
    }
    std::string error;
    const auto delay=uint32_t(snapshot.activate_at>now()?snapshot.activate_at-now():1000);
    if(peer_install(snapshot.release.release_id,error,delay)!=ESP_OK){fail_job(error);return;}
    // Once boot selection succeeds, remain in activation until reboot. The
    // current running image must never start a catch-up during this window.
    std::lock_guard<std::mutex> lock(gate);for(auto& target:cohort.targets)if(target.owner==local)target.phase="activating";cohort.current=SIZE_MAX;
}
}
void start_group_updates(m::OctopusId owner,CohortHooks callbacks){std::lock_guard<std::mutex> lock(gate);local=owner;hooks=std::move(callbacks);c::runtime_update_hooks({receive,result,disconnected});}
esp_err_t begin_system_upload(const ReleaseManifest& release,std::string& error){
    std::lock_guard<std::mutex> lock(gate);
    if(!authority()){error="The main Amity must be ready before updating firmware.";return ESP_ERR_INVALID_STATE;}
    if(busy()){error="A firmware update is already in progress.";return ESP_ERR_INVALID_STATE;}
    Cohort next;next.id=fresh();next.release=release;next.phase="uploading";next.targets.push_back({local,0,now(),0,"uploading",""});cohort=std::move(next);last_failed_upload="null";return ESP_OK;
}
void system_upload_progress(uint64_t bytes){std::lock_guard<std::mutex> lock(gate);if(cohort.phase=="uploading")cohort.targets.front().offset=bytes;}
esp_err_t finish_system_upload(std::string& error){
    ReleaseManifest release;std::string signature;if(partition_release(false,release,signature,error)!=ESP_OK)return ESP_FAIL;
    {
        std::lock_guard<std::mutex> lock(gate);
        if(cohort.phase!="uploading"){error="The firmware upload is no longer active.";return ESP_ERR_INVALID_STATE;}
        cohort.release=std::move(release);cohort.signature=std::move(signature);cohort.phase="distributing";cohort.targets.front().phase="staged";cohort.targets.front().offset=cohort.release.image_bytes;
        for(const auto& p:c::runtime_peers())if(p.enrolled&&!p.provisional)cohort.targets.push_back({p.id,0,0,0,"queued",""});
    }
    wake_worker();return ESP_OK;
}
void fail_system_upload(const std::string& error){fail_job(error);}
std::string cohort_status_json(){
    // Capture runtime state before the report lock; retry bookkeeping shares
    // this lock with the worker, without holding it across flash or transport.
    const auto current=c::runtime_peers();const auto* app=esp_app_get_description();
    const auto own=m::hex(std::string_view(reinterpret_cast<const char*>(app->app_elf_sha256),32));
    std::lock_guard<std::mutex> lock(gate);auto out=report_job(cohort);out.pop_back();
    out+=",\"last_failed_upload\":"+last_failed_upload+",\"automatic_failures\":[";
    bool comma=false;
    for(const auto& p:current){
        const auto failed=retries.find(p.id);
        if(!p.enrolled||p.provisional||failed==retries.end()||
           failed->second.source!=own||failed->second.image!=p.firmware_identity||p.firmware_identity==own)continue;
        // Another member's update may have replaced the job that reported this one.
        const bool ended=failed->second.attempts>=3;
        if(!ended&&now()>=failed->second.after)continue;
        if(comma)out+=',';
        comma=true;
        out+="{\"octopus_id\":"+quote(p.id.str())+",\"phase\":"+quote(ended?"failed":"skipped")+",\"image_elf_sha256\":"+quote(own)+",\"firmware_identity\":"+quote(p.firmware_identity)+"}";
    }
    return out+"]}";
}
uint32_t poll_group_update(){
    std::unique_lock<std::mutex> worker(worker_gate,std::try_to_lock);if(!worker.owns_lock())return idle_ms;
    std::string phase;size_t current;{std::lock_guard<std::mutex> lock(gate);phase=cohort.phase;current=cohort.current;}
    if(phase=="uploading"||(phase=="activating"&&current==SIZE_MAX))return idle_ms;
    if(phase=="distributing")distribute();else if(phase=="activating")activate();else start_catchup();
    // Waiting for a restarted Amity to return is not a step of its own.
    std::lock_guard<std::mutex> lock(gate);
    const bool stepping=cohort.phase=="distributing"||(cohort.phase=="activating"&&!(cohort.automatic&&cohort.current>=cohort.targets.size()));
    return stepping?step_ms:idle_ms;
}
void wait_group_update(uint32_t milliseconds){
    std::unique_lock<std::mutex> lock(wake_gate);
    woken.wait_for(lock,std::chrono::milliseconds(milliseconds),[]{return wake_pending;});wake_pending=false;
}
} // namespace system_services::updates
