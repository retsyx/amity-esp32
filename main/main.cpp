/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "board_pins.h"
#include "amity/system_control.hpp"
#include "amity_matter.h"
#include "homekit.hpp"
#include "atomic_remote.hpp"
#include "siri_remote.hpp"
#include "key_sequence.hpp"
#include <array>
#include <atomic>
#include <algorithm>
#include <mutex>
#include <utility>
#include "ble_remote.h"
#include "config_store.hpp"
#include "system_identity.hpp"
#include "amity/consortium/runtime.hpp"
#include "amity/system_sync.hpp"
#include "radio_control.hpp"
#include "device_settings.hpp"
#include "adapter_settings.hpp"
#include "member_removal.hpp"
#include "system_services.hpp"
#include "network_diagnostics.hpp"
#include "wifi_signal.hpp"
#include "firmware_update.hpp"
#include "group_firmware_update.hpp"
#include "web_admin.hpp"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <bitset>
#include <cstdio>
#include <cstring>
namespace {
amity::SystemControl hub;
enum class InputType { Atomic, SiriButtons, SiriTouch, SiriNew, Reset };
static_assert(BLE_REMOTE_MAX_REMOTES<=ble::RemoteInputController::max_remotes);
struct Input {
    InputType type=InputType::Atomic;
    // The link index of the remote that produced the input.
    uint8_t remote=0;
    uint16_t page=0,usage=0;
    bool down=false;
    uint8_t size=0,data[18]{};
    uint64_t timestamp=0;
    uint32_t activity_generation=0;
    int activity_target=-1;
};
std::atomic_bool input_lost{false};
// The activity the input task last synchronized, as generation:target. The shared
// Bluetooth host task stamps remote reports with it instead of taking the hub
// lock. A report received before the input task observes a transition keeps the
// older activity, and the controller quarantines it as stale.
std::atomic<uint64_t> input_activity{uint32_t(-1)};
uint64_t pack_activity(uint32_t generation,int target){return uint64_t{generation}<<32|static_cast<uint32_t>(target);}
void stamp_activity(Input &input){
    const auto activity=input_activity.load();
    input.activity_generation=static_cast<uint32_t>(activity>>32);
    input.activity_target=static_cast<int32_t>(static_cast<uint32_t>(activity));
}
std::atomic_bool original_interfaces_enabled{false};
std::mutex admin_mdns_mutex;
bool admin_mdns_registered=false;
std::string admin_mdns_hostname;
QueueHandle_t input_queue;
void startup_memory(const char* phase){
    ESP_LOGI("startup_memory","%s: internal=%u psram=%u",phase,
        unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)),
        unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
}
esp_err_t configure_wifi_latency_policy(){
    // USB-powered Amities relay interactive input; avoid DTIM-buffered receive latency.
    wifi_ps_type_t previous,current;
    auto error=esp_wifi_get_ps(&previous);if(error!=ESP_OK)return error;
    error=esp_wifi_set_ps(WIFI_PS_NONE);if(error!=ESP_OK)return error;
    error=esp_wifi_get_ps(&current);if(error!=ESP_OK)return error;
    ESP_LOGI("amity","Wi-Fi power save: previous=%d current=%d",static_cast<int>(previous),static_cast<int>(current));
    return current==WIFI_PS_NONE?ESP_OK:ESP_ERR_INVALID_STATE;
}
esp_err_t refresh_admin_mdns_for_host(const char* hostname) {
    // Matter owns the responder's global hostname. Keep the admin hostname as a
    // delegated alias so a Matter republish cannot rename the HTTPS endpoint.
    mdns_ip_addr_t addresses[1+CONFIG_LWIP_IPV6_NUM_ADDRESSES]{};
    size_t count=0;
    auto *netif=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if(netif&&esp_netif_is_netif_up(netif)) {
        esp_netif_ip_info_t ipv4{};
        if(esp_netif_get_ip_info(netif,&ipv4)==ESP_OK&&ipv4.ip.addr) {
            addresses[count].addr.type=ESP_IPADDR_TYPE_V4;
            addresses[count++].addr.u_addr.ip4=ipv4.ip;
        }
        esp_ip6_addr_t ipv6[CONFIG_LWIP_IPV6_NUM_ADDRESSES]{};
        const int num=esp_netif_get_all_preferred_ip6(netif,ipv6);
        for(int i=0;i<num&&count<sizeof(addresses)/sizeof(addresses[0]);++i) {
            addresses[count].addr.type=ESP_IPADDR_TYPE_V6;
            addresses[count++].addr.u_addr.ip6=ipv6[i];
        }
    }
    for(size_t i=1;i<count;++i)addresses[i-1].next=&addresses[i];
    // The mDNS API deep-copies this list before returning.
    return mdns_delegate_hostname_set_address(hostname,count?addresses:nullptr);
}
void refresh_admin_mdns() {
    std::lock_guard<std::mutex> guard(admin_mdns_mutex);
    if(!original_interfaces_enabled.load()||admin_mdns_hostname.empty())return;
    const auto err=refresh_admin_mdns_for_host(admin_mdns_hostname.c_str());
    if(err!=ESP_OK)ESP_LOGW("amity","Administration mDNS address update: %s",esp_err_to_name(err));
}
esp_err_t rename_hostname(const std::string& previous,const std::string& hostname) {
    auto* netif=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if(!netif)return ESP_ERR_INVALID_STATE;
    std::lock_guard<std::mutex> guard(admin_mdns_mutex);
    auto err=esp_netif_set_hostname(netif,hostname.c_str());
    if(err!=ESP_OK)return err;
    if(!original_interfaces_enabled.load())return ESP_OK;
    bool added=false,home_changed=false;
    err=mdns_delegate_hostname_add(hostname.c_str(),nullptr);
    if(err==ESP_OK){added=true;err=refresh_admin_mdns_for_host(hostname.c_str());}
    if(err==ESP_OK){
        err=ESP_ERR_INVALID_ARG;
        for(unsigned attempt=0;attempt<100&&err==ESP_ERR_INVALID_ARG;++attempt){
            err=mdns_service_add_for_host("Amity Home Theater","_https","_tcp",hostname.c_str(),443,nullptr,0);
            if(err==ESP_ERR_INVALID_ARG)vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if(err==ESP_OK){err=amity_homekit::rename_hostname(hostname.c_str());home_changed=err==ESP_OK;}
    if(err==ESP_OK)err=mdns_delegate_hostname_remove(previous.c_str());
    if(err==ESP_OK){admin_mdns_hostname=hostname;admin_mdns_registered=true;return ESP_OK;}
    if(home_changed&&amity_homekit::rename_hostname(previous.c_str())!=ESP_OK)
        ESP_LOGE("amity","Could not restore HomeKit hostname after rename failure");
    if(added&&mdns_delegate_hostname_remove(hostname.c_str())!=ESP_OK)
        ESP_LOGE("amity","Could not remove incomplete administration hostname");
    if(esp_netif_set_hostname(netif,previous.c_str())!=ESP_OK)
        ESP_LOGE("amity","Could not restore network hostname after rename failure");
    return err;
}
void enqueue_input(const Input &input) {
    // Input from an unknown link cannot be attributed to a remote's state.
    if(input.remote>=BLE_REMOTE_MAX_REMOTES||xQueueSend(input_queue,&input,0)!=pdTRUE)input_lost.store(true);
}
void remote_key(uint8_t remote,uint16_t page,uint16_t usage,bool down,void *) {
    if(!original_interfaces_enabled.load())return;
    Input input{InputType::Atomic,remote,page,usage,down};
    input.timestamp=esp_timer_get_time();
    stamp_activity(input);
    enqueue_input(input);
}
void remote_siri(uint8_t remote,ble_remote_siri_event_t event,const uint8_t *data,size_t size,void *) {
    if(!original_interfaces_enabled.load())return;
    Input input{};
    input.remote=remote;
    if(event==BLE_REMOTE_SIRI_NEW) {input.type=InputType::SiriNew;enqueue_input(input);return;}
    if(!data||size>sizeof(input.data)) {input_lost.store(true);return;}
    if(event==BLE_REMOTE_SIRI_BUTTONS)input.type=InputType::SiriButtons;
    else if(event==BLE_REMOTE_SIRI_TOUCH)input.type=InputType::SiriTouch;
    else return;
    input.timestamp=esp_timer_get_time();
    stamp_activity(input);
    input.size=static_cast<uint8_t>(size);
    std::memcpy(input.data,data,size);
    enqueue_input(input);
}
void remote_disconnect(uint8_t remote,void *) {
    Input reset{};reset.type=InputType::Reset;reset.remote=remote;
    enqueue_input(reset);
}
esp_err_t open_boot_matter_setup() {
    if(!system_services::firmware_ready())return ESP_ERR_INVALID_STATE;
    const auto group=amity::consortium::runtime_status();
    // Current Matter fabrics determine whether setup is needed. A retained
    // original keeps its role; an already enrolled headless member never opens
    // Matter. Neither a button nor saved activity configuration gates boot setup.
    if(!group.initialized||group.member||
       !((group.coordinator&&group.authority_ready)||amity::consortium::runtime_original_setup_eligible()))return ESP_ERR_INVALID_STATE;
    amity_matter_status_t matter{};
    const auto read=amity_matter_get_status(&matter);
    if(read!=ESP_OK)return read;
    if(matter.fabric_count)return ESP_ERR_INVALID_STATE;
    // Remotes are not listened for while a window is open, so a main with a
    // paired one leaves setup to its admin page. An unclaimed board has no
    // admin page and always opens. The saved remotes are known once ready.
    if(group.coordinator){
        ble_remote_status_t remotes{};
        ble_remote_get_status(&remotes);
        if(remotes.count){
            ESP_LOGI("amity","Matter setup not opened automatically; a remote is paired");
            return ESP_ERR_INVALID_STATE;
        }
        if(!remotes.ready)return ESP_ERR_NOT_FINISHED;
    }
    return amity_matter_open_commissioning(300);
}
void start_boot_matter_setup() {
    esp_err_t result=ESP_ERR_INVALID_STATE;
    // Opening a window already waits for the shared radio, so a radio that
    // stays busy ends this. Retry only other failures of this startup request,
    // rechecking role and fabrics each time; expiry does not create a periodic
    // commissioning loop.
    for(unsigned attempt=0;attempt<50;++attempt){
        result=open_boot_matter_setup();
        if(result==ESP_OK){ESP_LOGI("amity","Matter setup opened automatically; no Matter pairing is saved");return;}
        if(result==ESP_ERR_INVALID_STATE)return;
        if(result==ESP_ERR_TIMEOUT)break;
        if(attempt+1<50)vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGE("amity","Could not open Matter setup automatically: %s",esp_err_to_name(result));
}
bool station_has_address() {
    auto* station=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");esp_netif_ip_info_t address{};
    return station&&esp_netif_is_netif_up(station)&&esp_netif_get_ip_info(station,&address)==ESP_OK&&address.ip.addr;
}
// Opening Matter setup needs most of the setup button task's stack. Keep the
// status buffer, over 1 KiB, in a frame that is gone by then.
[[gnu::noinline]] bool no_matter_pairing() {
    amity_matter_status_t matter{};
    return amity_matter_get_status(&matter)==ESP_OK&&matter.fabric_count==0;
}
// A short press opens Matter setup on a board that waits for its first setup.
// A main opens it from its admin page, or with a press while it has no address
// and so no page: a first home can then give it another network. A paired remote
// only keeps setup from opening by itself.
// Keep the activity snapshot off the Add gesture's stack, including when the
// compiler optimizes this one-call helper.
[[gnu::noinline]] void setup_matter(const amity::consortium::RuntimeStatus &group) {
    if(group.member)return;
    const auto config=hub.active_configuration();
    const bool configured=config?!config->activities.empty():!hub.snapshot().activities.empty();
    const bool first_setup=amity::consortium::runtime_original_setup_eligible()&&!group.coordinator&&!configured;
    const bool unreachable_main=group.coordinator&&group.authority_ready&&!station_has_address();
    if((first_setup||unreachable_main)&&no_matter_pairing())amity_matter_open_commissioning(300);
}
void setup_button(bool consortium_setup,void*) {
    if(!system_services::firmware_ready())return;
    const auto group=amity::consortium::runtime_status();
    if(!group.initialized)return;
    if(consortium_setup){
        uint64_t generation=0;
        const auto admitted=amity::radio::reserve_consortium(false,generation);
        if(admitted!=ESP_OK){
            ESP_LOGW("amity","Could not reserve radio for Add Amity: %s",esp_err_to_name(admitted));
            return;
        }
        const auto opened=amity::consortium::runtime_open_enrollment(generation);
        if(opened!=ESP_OK){
            amity::radio::release(generation);
            ESP_LOGW("amity","Could not open Add Amity window: %s",esp_err_to_name(opened));
        }else ESP_LOGI("amity","Add Amity window opened");
    }else setup_matter(group);
    ESP_LOGI("amity","Setup button handled; minimum stack free: %u bytes",
             unsigned(uxTaskGetStackHighWaterMark(nullptr)));
}
esp_err_t power(bool on,void *) {
    if(!on)return hub.request_activity(-1);
    const int target=hub.activity_target();
    const auto state=hub.snapshot();
    if(target>=0)return hub.request_remote_activity(static_cast<unsigned>(target));
    for(size_t index=0;index<state.activities.size();++index)
        if(!state.activities[index].name.empty())return hub.request_remote_activity(static_cast<unsigned>(index));
    return ESP_ERR_INVALID_STATE;
}
esp_err_t activity(uint8_t index,void *) {return hub.request_activity(index);}
esp_err_t key(uint8_t value,void *) {if(hub.snapshot().current_activity<0)return ESP_ERR_INVALID_STATE;return hub.press_key(value)?ESP_OK:ESP_ERR_NO_MEM;}
esp_err_t mute(bool muted,void *) {return key(muted?0x65:0x66,nullptr);}
// Matter reads input names and visibility from the saved configuration.
size_t matter_inputs(amity_matter_input_t *inputs,size_t capacity,void *) {
    const auto config=hub.active_configuration();size_t count=0;
    if(config)for(const auto &input:config_store::external_inputs(*config)){
        if(input.hidden)continue;
        if(count==capacity)break;
        inputs[count].index=static_cast<uint8_t>(input.slot);
        snprintf(inputs[count].name,sizeof(inputs[count].name),"%s",input.name.c_str());
        ++count;
    }
    return count;
}
// Each applied save changes the applied revisions, which republishes the input list.
void publish_matter_state(const amity::Snapshot &s) {
    if(!original_interfaces_enabled.load())return;
    amity_matter_state_t state{};state.power=s.current_activity>=0;const auto input=hub.external_activity_index(s);state.current_input=input.value_or(0);
    state.mute_known=s.audio_status_known;state.muted=s.muted;
    state.volume_known=s.audio_status_known&&s.volume<=100;state.volume=state.volume_known?(s.volume*254+50)/100:0;
    state.config_revision=s.applied_config_revision;state.presentation_revision=s.applied_presentation_revision;
    amity_matter_update_state(&state);
}
// A Matter relative volume command for the activity that accepted it.
struct VolumeAdjustment {
    int16_t steps;
    uint32_t activity_generation;
};
QueueHandle_t volume_queue;
esp_err_t volume(int16_t steps,void *) {
    const auto state=hub.snapshot();
    if(state.current_activity<0)return ESP_ERR_INVALID_STATE;
    if(steps>100||steps< -100)return ESP_ERR_INVALID_ARG;
    // Like a key press, a volume command during setup is discarded.
    if(hub.activity_setup_in_progress())return ESP_OK;
    VolumeAdjustment v{steps,state.activity_generation};
    return xQueueSend(volume_queue,&v,0)==pdTRUE?ESP_OK:ESP_ERR_NO_MEM;
}
void firmware_update_task(void *) {
    for (;;) system_services::updates::wait_group_update(system_services::updates::poll_group_update());
}
void remote_battery_task(void *) {
    for (;;) {
        amity_matter_flush_state();
        system_services::log_memory_if_due();
        amity::network_diagnostics::poll();
        amity::network_diagnostics::poll_wifi_signal();
        system_services::updates::poll_peer_timeout();
        ble_remote_status_t remote{};
        ble_remote_get_status(&remote);
        // Matter has one remote battery: the earliest paired remote's, never another's.
        const bool paired=remote.count>0;
        const auto &first=remote.remotes[0];
        const auto err = amity_matter_update_remote(paired,paired?first.battery_percent:-1,paired?first.charging:-1);
        if (err != ESP_OK) ESP_LOGW("amity", "Remote battery Matter update failed: %s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
void log_siri_buttons(const Input &input,uint16_t &previous) {
    if(!input.size||input.size>4) {
        ESP_LOGW("remote_input","Siri button report ignored: %u bytes (remote=%u)",static_cast<unsigned>(input.size),
                 static_cast<unsigned>(input.remote));
        return;
    }
    const uint16_t buttons=input.data[0]|(input.size>1?static_cast<uint16_t>(input.data[1])<<8:0);
    const uint16_t changed=buttons^previous;
    constexpr const char *names[]={"Home","Volume Up","Volume Down","Select","Power","Siri",
                                  "Back","Mute","Play/Pause","Up","Right","Down","Left"};
    for(size_t i=0;i<sizeof(names)/sizeof(names[0]);++i) {
        if(changed&(1u<<i))
            ESP_LOGI("remote_input","Siri: %s %s (buttons=0x%04x remote=%u)",names[i],
                     buttons&(1u<<i)?"pressed":"released",static_cast<unsigned>(buttons),static_cast<unsigned>(input.remote));
    }
    if(changed&0xe000)
        ESP_LOGI("remote_input","Siri: unknown button bits changed (buttons=0x%04x remote=%u)",static_cast<unsigned>(buttons),
                 static_cast<unsigned>(input.remote));
    previous=buttons;
}
void log_atomic_key(const Input &input) {
    const auto button=ble::atomic_button(input.page,input.usage);
    if(button&&*button>=ble::RemoteButton::Activity0) {
        const auto number=static_cast<unsigned>(*button)-static_cast<unsigned>(ble::RemoteButton::Activity0)+1;
        ESP_LOGI("remote_input","Atomic: F%u %s (remote=%u)",number,input.down?"pressed":"released",static_cast<unsigned>(input.remote));
        return;
    }
    ESP_LOGI("remote_input","Atomic: %s %s (page=0x%04x usage=0x%04x remote=%u)",button?ble::remote_button_name(*button):"Unknown",
             input.down?"pressed":"released",static_cast<unsigned>(input.page),static_cast<unsigned>(input.usage),
             static_cast<unsigned>(input.remote));
}
bool submit_remote_release(uint8_t key,uint32_t generation) {
    const auto started=esp_timer_get_time();
    const bool accepted=hub.release_remote_key(key);
    const auto elapsed=static_cast<long long>(esp_timer_get_time()-started);
    if(elapsed>100000)
        ESP_LOGW("remote_input","Key release stage=submit key=%u generation=%u elapsed_us=%lld accepted=%d",static_cast<unsigned>(key),static_cast<unsigned>(generation),elapsed,accepted);
    else
        ESP_LOGI("remote_input","Key release stage=submit key=%u generation=%u elapsed_us=%lld accepted=%d",static_cast<unsigned>(key),static_cast<unsigned>(generation),elapsed,accepted);
    return accepted;
}
// One remote's physical decoders; every remote feeds the one controller.
struct RemoteInput {
    RemoteInput(ble::RemoteInputController &controller,uint8_t remote):atomic(controller,remote),siri(controller,remote){}
    ble::AtomicInputAdapter atomic;
    ble::SiriInputAdapter siri;
    uint16_t logged_siri_buttons=0;
};
template<size_t... remote>
std::array<RemoteInput,sizeof...(remote)> remote_inputs(ble::RemoteInputController &controller,std::index_sequence<remote...>) {
    return {RemoteInput(controller,static_cast<uint8_t>(remote))...};
}
// Pending swipe steps and the remotes whose touches added them.
struct Swipes {
    // Python merges repeat-counted swipes of the same direction, capped at ten.
    amity::KeySequence steps{10};
    uint8_t remotes=0;
    void add(uint8_t remote,uint8_t key,uint8_t count,uint32_t generation){
        if(steps.idle())remotes=0;
        remotes|=static_cast<uint8_t>(1u<<remote);
        steps.add(key,count,generation);
    }
    void cancel(){steps.cancel();remotes=0;}
    // A remote's link loss ends the steps its touches added, merged steps included.
    void cancel(uint8_t remote){if(remotes&(1u<<remote))cancel();}
};
void input_task(void *) {
    Swipes swipes;
    ble::RemoteInputController controller([](ble::RemoteCommand command,void *context) {
        auto &pending_swipes=*static_cast<Swipes *>(context);
        if(command.type==ble::RemoteCommandType::Release) {
            pending_swipes.cancel();
            return submit_remote_release(static_cast<uint8_t>(command.value),command.stamp.generation);
        }
        // Check the reservation as well as the published generation. The hub
        // checks generation again on dequeue for a transition racing this call.
        const auto current=hub.remote_activity();
        if(command.stamp.generation!=current.generation||command.stamp.target!=current.target)return false;
        switch(command.type) {
        case ble::RemoteCommandType::Press:
            pending_swipes.cancel();
            return hub.press_remote_key_for_activity(static_cast<uint8_t>(command.value),command.stamp.generation,true);
        case ble::RemoteCommandType::Activity:
            pending_swipes.cancel();return hub.request_remote_activity(command.value,command.stamp.generation)==ESP_OK;
        case ble::RemoteCommandType::PowerShort:
            pending_swipes.cancel();return (command.stamp.target<0?hub.request_remote_activity(0,command.stamp.generation):hub.stop_remote_zone(command.stamp.generation))==ESP_OK;
        case ble::RemoteCommandType::PowerLong:
            pending_swipes.cancel();return hub.repair_remote_activity(command.stamp.generation)==ESP_OK;
        case ble::RemoteCommandType::Swipe:
            pending_swipes.add(command.remote,static_cast<uint8_t>(command.value),command.count,command.stamp.generation);return true;
        case ble::RemoteCommandType::Release:break;
        }
        return false;
    },&swipes);
    controller.set_wait_for_release(esp_timer_get_time());
    controller.activity_selected(hub.activity_selection(),esp_timer_get_time());
    auto remotes=remote_inputs(controller,std::make_index_sequence<BLE_REMOTE_MAX_REMOTES>{});
    amity::KeySequence volume_steps(100);
    ESP_LOGI("remote_input","Key press/release logging enabled");
    auto sync_activity=[&] {
        const bool setup=controller.activity_setup(hub.activity_setup_in_progress(),esp_timer_get_time());
        const bool selected=controller.activity_selected(hub.activity_selection(),esp_timer_get_time());
        const auto current=hub.remote_activity();
        const bool changed=controller.synchronize(current.generation,current.target);
        // Reports stamped with this activity from now on are current.
        input_activity.store(pack_activity(current.generation,current.target));
        if(changed||selected||setup) {
            swipes.cancel();
            for(auto &remote:remotes)remote.siri.activity_changed();
        }
    };
    for(;;) {
        if(input_lost.exchange(false)) {
            ESP_LOGW("remote_input","Input lost; pending input cancelled");
            xQueueReset(input_queue);controller.cancel();swipes.cancel();
            for(auto &remote:remotes){remote.logged_siri_buttons=0;remote.siri.cancel();}
        }
        sync_activity();
        Input event{};
        if(xQueueReceive(input_queue,&event,pdMS_TO_TICKS(20))==pdTRUE) {
            sync_activity();
            const ble::InputStamp stamp{event.timestamp,event.activity_generation,event.activity_target};
            // The callbacks admit only valid link indexes.
            auto &remote=remotes[event.remote];
            switch(event.type) {
            case InputType::Atomic:
                log_atomic_key(event);remote.atomic.input(event.page,event.usage,event.down,stamp);break;
            case InputType::SiriButtons:
                // Log received physical transitions before activity/gesture suppression.
                // Repeated full-state reports produce no duplicate entries.
                log_siri_buttons(event,remote.logged_siri_buttons);
                remote.siri.buttons(event.data,event.size,stamp);
                break;
            case InputType::SiriTouch:
                remote.siri.touches(event.data,event.size,stamp);
                break;
            case InputType::SiriNew:
                remote.siri.new_remote();
                break;
            case InputType::Reset:
                // One remote's link ended; other remotes' holds and swipes continue.
                ESP_LOGI("remote_input","Remote input reset (remote=%u)",static_cast<unsigned>(event.remote));
                remote.logged_siri_buttons=0;
                controller.cancel(event.remote);remote.siri.cancel();swipes.cancel(event.remote);break;
            }
        }
        // A reserved target changes before the hub publishes its snapshot.
        // Suppress held keys and touches as soon as a remote transition is admitted.
        sync_activity();
        auto now=esp_timer_get_time();
        swipes.steps.tick(now,hub.remote_activity_generation(),[](uint8_t key,uint32_t generation) {
            return hub.press_remote_key_for_activity(key,generation);
        });
        VolumeAdjustment v;
        while(xQueueReceive(volume_queue,&v,0)==pdTRUE)
            volume_steps.request(v.steps>0?0x41:0x42,static_cast<uint8_t>(v.steps>0?v.steps:-v.steps),v.activity_generation);
        if(!volume_steps.idle())volume_steps.tick(now,hub.activity_generation(),[](uint8_t key,uint32_t generation) {
            return hub.press_key_for_activity(key,generation);
        });
    }
}

esp_err_t retire_original_interfaces() {
    original_interfaces_enabled.store(false);
    const auto fenced=hub.retire_membership();
    const auto web=web_admin::stop();
    {
        // Drain an in-flight publication/refresh before Matter can free the
        // shared responder. Headless members never registered this service.
        std::lock_guard<std::mutex> guard(admin_mdns_mutex);
        if(admin_mdns_registered){
            admin_mdns_registered=false;
            const auto removed=mdns_service_remove_for_host("Amity Home Theater","_https","_tcp",admin_mdns_hostname.c_str());
            if(removed!=ESP_OK)ESP_LOGW("amity","Administration mDNS removal: %s",esp_err_to_name(removed));
        }
    }
    const auto matter=amity_matter_set_controller_enabled(false);
    const auto home=amity_homekit::stop();
    if(fenced!=ESP_OK)return fenced;
    if(web!=ESP_OK)return web;
    if(matter!=ESP_OK)return matter;
    return home;
}
void start_admin_mdns() {
    std::lock_guard<std::mutex> guard(admin_mdns_mutex);
    if(!original_interfaces_enabled.load())return;
    admin_mdns_hostname=device_settings::hostname();
    const auto octopus_id=hub.octopus_id();
    // CONFIG_USE_MINIMAL_MDNS=n makes Matter and HTTPS share this responder.
    ESP_ERROR_CHECK(mdns_init());
    char responder_hostname[65]{};
    if(mdns_hostname_get(responder_hostname)!=ESP_OK||!responder_hostname[0]){
        const auto temporary=std::string("amity-")+octopus_id.str().substr(24);
        ESP_ERROR_CHECK(mdns_hostname_set(temporary.c_str()));
    }
    if(original_interfaces_enabled.load())ESP_ERROR_CHECK(mdns_delegate_hostname_add(admin_mdns_hostname.c_str(),nullptr));
    // mDNS hostname changes are queued, even when initialization succeeds.
    // Wait for the responder to process them before registering the alias's
    // service; a startup timing difference must not cause an OTA rollback.
    esp_err_t admin_mdns=ESP_ERR_INVALID_STATE;
    if(original_interfaces_enabled.load())admin_mdns=ESP_ERR_INVALID_ARG;
    for(unsigned attempt=0;attempt<100&&admin_mdns==ESP_ERR_INVALID_ARG&&original_interfaces_enabled.load();++attempt){
        admin_mdns=mdns_service_add_for_host("Amity Home Theater","_https","_tcp",admin_mdns_hostname.c_str(),443,nullptr,0);
        if(admin_mdns==ESP_ERR_INVALID_ARG)vTaskDelay(pdMS_TO_TICKS(20));
    }
    if(admin_mdns==ESP_OK)admin_mdns_registered=true;
    else if(original_interfaces_enabled.load())ESP_LOGW("amity","Administration discovery is pending; use the DHCP address");
}
void start_original_interfaces() {
    if(!original_interfaces_enabled.load())return;
    const amity_matter_callbacks_t callbacks{power,activity,key,mute,volume,matter_inputs,nullptr};
    start_admin_mdns();
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,ESP_EVENT_ANY_ID,[](void *,esp_event_base_t,int32_t id,void *data){
        if(id==IP_EVENT_STA_GOT_IP) {
            auto *event=static_cast<ip_event_got_ip_t *>(data);
            ESP_LOGI("amity","Administration: https://" IPSTR,IP2STR(&event->ip_info.ip));
        }
        if(id==IP_EVENT_STA_GOT_IP||id==IP_EVENT_STA_LOST_IP||id==IP_EVENT_GOT_IP6)
            refresh_admin_mdns();
    },nullptr));
    refresh_admin_mdns();
    if(original_interfaces_enabled.load()){
        const auto admin=web_admin::start(hub,device_settings::hostname(),device_settings::initial_admin_auth());
        if(admin!=ESP_OK&&original_interfaces_enabled.load())ESP_ERROR_CHECK(admin);
    }
    ESP_ERROR_CHECK(xTaskCreate(input_task,"remote_input",8192,nullptr,4,nullptr)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
    ble_remote_set_siri_callback(remote_siri,nullptr);
    ble_remote_set_disconnect_callback(remote_disconnect,nullptr);
    // esp_matter::start starts NimBLE asynchronously. Attach only once the host syncs.
    esp_err_t ble=ESP_ERR_INVALID_STATE;
    for(unsigned attempt=0;attempt<100&&ble==ESP_ERR_INVALID_STATE;++attempt) {ble=ble_remote_start(remote_key,nullptr);if(ble==ESP_ERR_INVALID_STATE)vTaskDelay(pdMS_TO_TICKS(100));}
    ESP_ERROR_CHECK(ble);
    startup_memory("before HomeKit");
    if(original_interfaces_enabled.load()){
        const auto home=amity_homekit::start(hub,callbacks);
        if(home!=ESP_OK&&original_interfaces_enabled.load())ESP_ERROR_CHECK(home);
    }
    startup_memory("HomeKit");
}
void await_original_work() {
    for(;;){
        const auto role=amity::consortium::runtime_status();
        if(role.member||role.phase=="recovery_required")return;
        if(station_has_address()&&amity_matter_controller_enrollment_complete()){
            const auto claimed=amity::consortium::runtime_claim_original_controller();
            if(claimed==ESP_OK){
                ESP_ERROR_CHECK(hub.transition_coordinator_authority(true));
                ESP_ERROR_CHECK(web_admin::load(hub,false));
                ESP_ERROR_CHECK(web_admin::finish_configuration_activation());
                const auto config=hub.configuration_snapshot();
                if(config)amity::consortium::runtime_configuration_changed(config->configuration.config_revision);
                original_interfaces_enabled.store(true);
                start_original_interfaces();
                ESP_LOGI("amity","Original Amity setup complete. Administration: https://%s.local",device_settings::hostname());
                return;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}
void await_original_task(void*) {
    // Return from the C++ work frame before FreeRTOS deletes its stack.
    await_original_work();vTaskDelete(nullptr);
}

}
extern "C" void app_main() {
#if CONFIG_SPIRAM_USE_MALLOC
    // Planner snapshots, canonical JSON and protocol buffers are task data.
    // Keep them in external RAM; wire engines, frame-start guards, controller
    // allocations explicitly reserve internal memory. Network/config workers
    // use external stacks with flash operations owned by internal-stack tasks.
    heap_caps_malloc_extmem_enable(32);
#endif
    config_store::initialize_json_memory();
    // Never erase NVS automatically: that would destroy Wi-Fi credentials and fabrics.
    ESP_ERROR_CHECK(config_store::init());
    ESP_ERROR_CHECK(device_settings::finish_factory_reset());
#if !CONFIG_AMITY_PRODUCTION_UPDATES
    ESP_ERROR_CHECK(nvs_flash_init());
#endif
    ESP_ERROR_CHECK(device_settings::init());
    device_settings::set_hostname_handler(rename_hostname);
    system_services::start_log_capture();
    auto startup_profile=amity::board_profile;
    const auto passive_profile=[&]{
        for(size_t i=0;i<2u*startup_profile.tentacle_count;++i)startup_profile.ports[i].gpio=-1;
        startup_profile.reset_button=-1;startup_profile.status_led=-1;
    };
    constexpr int reserved_pins[] = {0, 3, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 45, 46};
    const auto profile_error = cec::validate_board_profile(amity::board_profile,
        [](int gpio) { return GPIO_IS_VALID_OUTPUT_GPIO(gpio); }, reserved_pins, sizeof(reserved_pins)/sizeof(reserved_pins[0]),
        [](int gpio) { return GPIO_IS_VALID_GPIO(gpio); });
    if (profile_error != cec::ProfileError::None) {
        ESP_LOGE("amity", "Unsupported or unsafe board profile (%u); CEC outputs remain passive", unsigned(profile_error));
        hub.set_hardware_error("HDMI control could not start. Check the device wiring or install firmware intended for this hardware. Administration remains available.");
        passive_profile();
    }
    device_settings::set_setup_button_handler(setup_button);
    if (startup_profile.reset_button >= 0) ESP_ERROR_CHECK(device_settings::start_reset_button(startup_profile.reset_button));
    input_queue=xQueueCreate(32,sizeof(Input));volume_queue=xQueueCreate(8,sizeof(VolumeAdjustment));
    ESP_ERROR_CHECK(input_queue&&volume_queue?ESP_OK:ESP_ERR_NO_MEM);
    amity::system::OctopusId octopus_id;
    amity::system::ConsortiumId consortium_id;
    if (config_store::load_system_identity(octopus_id, consortium_id) != ESP_OK) {
        ESP_LOGE("amity", "Stored origin/system identity needs USB recovery; CEC outputs remain passive");
        system_services::rollback_unconfirmed_firmware();
        return;
    }
    amity::consortium::RuntimeStartup membership;
    const auto membership_read=amity::consortium::runtime_read_startup(octopus_id,membership);
    const bool passive_member=membership_read!=ESP_OK||membership.passive();
    const bool awaiting_first_setup=!passive_member&&membership.role==amity::consortium::RuntimeStartup::unclaimed;
    const bool passive_startup=passive_member||awaiting_first_setup;
    original_interfaces_enabled.store(false);
    // Fresh boards need the shared Matter BLE setup host to choose the main
    // role. HTTP/HomeKit/remote input remain absent until enrollment commits.
    ESP_ERROR_CHECK(amity_matter_set_controller_enabled(!passive_member));
    if(membership.consortium_id)consortium_id=membership.consortium_id;
    hub.set_identity(consortium_id, octopus_id);
    hub.set_osd_name([]{return device_settings::hostname_settings().hostname;});
    hub.set_coordinator_authority(!passive_startup);
    const auto boot=amity::system::BootId::parse(system_services::boot_id());
    if(!boot)return;
    hub.set_boot_identity(*boot);
    auto cec_start=hub.start(startup_profile,device_settings::adapter_defaults().front_physical);
    if(cec_start!=ESP_OK){
        ESP_LOGE("amity","HDMI adapter startup failed (%s); retaining administration with all CEC outputs disabled",esp_err_to_name(cec_start));
        hub.set_hardware_error("HDMI control could not start. Check the device wiring or install firmware intended for this hardware. Administration remains available.");
        passive_profile();cec_start=hub.start(startup_profile,device_settings::adapter_defaults().front_physical);
    }
    ESP_ERROR_CHECK(cec_start);
    system_services::adapter_settings::install(hub);
    amity::consortium::runtime_settings_hooks({system_services::adapter_settings::snapshot,
        system_services::adapter_settings::apply});
    amity::consortium::runtime_log_hooks({system_services::log_snapshot});
    const auto configuration_load=web_admin::load(hub,passive_startup);
    if(configuration_load!=ESP_OK){
        ESP_LOGE("amity","Equipment configuration needs recovery; retaining storage and passive CEC isolation");
        ESP_ERROR_CHECK(hub.retire_membership());
        ESP_ERROR_CHECK(web_admin::load(hub,true));
    }
    amity::consortium::runtime_lifecycle_hooks({retire_original_interfaces,[](amity::system::OctopusId owner){amity::forget_owner(owner);},
    [](amity::system::OctopusId coordinator){return system_services::prepare_removed_device_reset(hub,coordinator);},
    system_services::removed_device_reset_response_attempted});
    system_services::updates::maintenance_hooks([]{
        const auto entered=hub.begin_maintenance();if(entered!=ESP_OK)return entered;
        for(unsigned n=0;n<100;++n){if(hub.maintenance_ready())return ESP_OK;vTaskDelay(pdMS_TO_TICKS(20));}
        return ESP_ERR_TIMEOUT;
    },[]{hub.end_maintenance();});
    startup_memory("configuration");
    ESP_ERROR_CHECK(amity::radio::start());
    ESP_ERROR_CHECK(amity::consortium::runtime_register_gatt());
    amity_matter_callbacks_t callbacks{power,activity,key,mute,volume,matter_inputs,nullptr};
    ESP_ERROR_CHECK(amity_matter_start(&callbacks));
    ESP_ERROR_CHECK(configure_wifi_latency_policy());
    amity::network_diagnostics::start();
    const auto installed=hub.configuration_snapshot();
    ESP_ERROR_CHECK(amity::consortium::runtime_set_hardware_profile(hub.supported_tentacles(),hub.configured_tentacles_mask()));
    const auto group_start=amity::consortium::runtime_start(consortium_id,octopus_id,*boot,installed?installed->configuration.config_revision:1);
    if(group_start!=ESP_OK)ESP_LOGE("amity","Consortium startup failed; factory reset required. Network actuation remains unavailable");
    // None of these needs the network. New firmware that cannot start from the
    // saved records gives way to the previous one before the page, HomeKit and
    // the remotes start.
    if(membership_read!=ESP_OK||configuration_load!=ESP_OK||group_start!=ESP_OK)system_services::rollback_unconfirmed_firmware();
    if(group_start==ESP_OK){
        system_services::updates::start_group_updates(octopus_id,{
            [octopus_id](amity::system::OctopusId owner,bool maintenance){
                if(owner==octopus_id){if(maintenance){if(hub.execution_snapshot().applied_config_revision)hub.begin_maintenance();}else hub.end_maintenance();}
                else amity::set_owner_maintenance(owner,maintenance);
            }});
        if(installed)amity::consortium::runtime_configuration_changed(installed->configuration.config_revision);
    }
    startup_memory("Matter and consortium");
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,[](void *,esp_event_base_t,int32_t id,void *data){
        // A failed attempt to reconnect ends in the same event as a lost
        // connection. In an outage that is one every few seconds, so each reason
        // is logged once, or the log would soon hold nothing else. The driver
        // warns whenever HomeKit or Matter asks for the access point meanwhile.
        static std::bitset<256> logged;
        if(id==WIFI_EVENT_STA_DISCONNECTED) {
            auto *event=static_cast<wifi_event_sta_disconnected_t *>(data);
            if(!logged.test(event->reason)){
                logged.set(event->reason);
                ESP_LOGW("amity","Wi-Fi disconnected: reason=%u RSSI=%d dBm",event->reason,event->rssi);
            }
            esp_log_level_set("wifi",ESP_LOG_ERROR);
        } else if(id==WIFI_EVENT_STA_CONNECTED) {
            auto *event=static_cast<wifi_event_sta_connected_t *>(data);
            logged.reset();esp_log_level_set("wifi",ESP_LOG_INFO);
            ESP_LOGI("amity","Wi-Fi associated: channel=%u",event->channel);
        }
    },nullptr));
    hub.on_change(publish_matter_state);
    if(group_start==ESP_OK&&membership_read==ESP_OK&&membership.role==amity::consortium::RuntimeStartup::coordinator&&amity::consortium::runtime_status().authority_ready){
        original_interfaces_enabled.store(true);
        start_original_interfaces();
    }
    ESP_ERROR_CHECK(xTaskCreateWithCaps(firmware_update_task,"firmware_update",12288,nullptr,3,nullptr,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(remote_battery_task,"remote_battery",4096,nullptr,3,nullptr)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
    amity_matter_status_t status{};
    if(!passive_member&&amity_matter_get_status(&status)==ESP_OK&&status.fabric_count==0)
        printf("\nAMITY MATTER SETUP CODE: %s\nAMITY MATTER QR PAYLOAD: %s\n",status.manual_code,status.qr_payload);
    // Confirm protected local boot without requiring a first user enrollment.
    // A proven original also starts its UI/remote/integrations before this point;
    // fresh and member boards intentionally have no such services.
    ESP_ERROR_CHECK(system_services::confirm_firmware());
    const auto activated=web_admin::finish_configuration_activation();
    if(activated!=ESP_OK)ESP_LOGE("amity","Configuration activation needs recovery; active records retained");
    if(group_start==ESP_OK&&activated==ESP_OK){
        const auto synchronization=amity::start_configuration_synchronization(hub);
        if(synchronization!=ESP_OK)ESP_LOGE("amity","Consortium synchronization could not start; peers remain fenced");
    }
    if(group_start==ESP_OK&&activated==ESP_OK){
        start_boot_matter_setup();
    }
    if(awaiting_first_setup)ESP_ERROR_CHECK(xTaskCreate(await_original_task,"await_setup",12288,nullptr,2,nullptr)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
    if(original_interfaces_enabled.load())ESP_LOGI("amity","Ready. Administration: https://%s.local (or the DHCP address)",device_settings::hostname());
    else ESP_LOGI("amity","%s",awaiting_first_setup?"Ready for BLE setup; no user interface is running":"Ready as a managed device; administration is on the original Amity");
}
