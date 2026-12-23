/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "amity/hub.hpp"
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif
#include <algorithm>
#include <utility>

namespace amity {
namespace {
bool usable_front_physical_address(uint16_t address) {
    // Zero belongs to the root TV; FFFF is the CEC invalid/unknown sentinel.
    if (address == 0 || address == 0xffff) return false;
    bool zero = false;
    for (int shift = 12; shift >= 0; shift -= 4) {
        const auto port = (address >> shift) & 15;
        if (zero && port) return false;
        if (!port) zero = true;
    }
    return true;
}
bool announced_physical_address(uint16_t address) {
    return address == 0 || usable_front_physical_address(address);
}
// Whether `address` is an input of the device at `parent`, or further behind it.
bool behind(uint16_t address, uint16_t parent) {
    unsigned path = 0xf000;
    while (parent & ~path) path |= path >> 4;
    return address != parent && (address & path) == parent;
}
// Whether `other` is another input of the switch that `own` is an input of, not
// the switch itself. An input of the display is on no switch.
bool same_switch(uint16_t own, uint16_t other) {
    if (own == 0xffff || !(own & 0x0f00) || own == other) return false;
    uint16_t last = 15;
    while (!(own & last)) last = static_cast<uint16_t>(last << 4);
    const auto above = static_cast<uint16_t>(~(last | (last - 1)));
    return (other & last) && (own & above) == (other & above);
}
std::vector<std::string> names(const Activity &a) {
    std::vector<std::string> result;
    // A device can fill several roles, but each power transition applies once.
    for (const auto &name : {a.display, a.source, a.audio, a.switch_device})
        if (!name.empty() && std::find(result.begin(), result.end(), name) == result.end()) result.push_back(name);
    return result;
}
}
bool Hub::execute_owned(const system::OwnedIntent& intent) {
    pending_resolution_ = 0;
    const auto side = intent.target.port.side == system::Side::front ? BusSide::Front : BusSide::Back;
    if (intent.kind == system::OwnedIntentKind::context) {
        const auto previous=current();const auto previous_source_side=owner_source_side_,previous_audio_side=owner_audio_side_;
        const bool previously_selected=selected_>=0;
        Activity context; owner_source_side_.reset(); owner_audio_side_.reset();
        if(intent.source)context.source="@foreign:"+intent.source->port.octopus_id.str()+":"+intent.source->osd_name;
        if (intent.source && intent.source->port.octopus_id == intent.target.port.octopus_id && intent.source->port.tentacle_id == intent.target.port.tentacle_id) {
            context.source = intent.source->osd_name; owner_source_side_ = intent.source->port.side == system::Side::front ? BusSide::Front : BusSide::Back;
        }
        const auto audio=audio_recipient(intent.audio,intent.display);
        if(audio)context.audio="@foreign:"+audio->port.octopus_id.str()+":"+audio->osd_name;
        if (audio && audio->port.octopus_id == intent.target.port.octopus_id && audio->port.tentacle_id == intent.target.port.tentacle_id) {
            context.audio = audio->osd_name; owner_audio_side_ = audio->port.side == system::Side::front ? BusSide::Front : BusSide::Back;
        }
        if(intent.display&&intent.display->port.octopus_id==intent.target.port.octopus_id&&intent.display->port.tentacle_id==intent.target.port.tentacle_id)context.display=intent.display->osd_name;
        if(intent.switch_device&&intent.switch_device->port.octopus_id==intent.target.port.octopus_id&&intent.switch_device->port.tentacle_id==intent.target.port.tentacle_id){context.switch_device=intent.switch_device->osd_name;context.switch_input=intent.input;}
        source_elsewhere_=intent.source&&intent.source->port.octopus_id!=intent.target.port.octopus_id?intent.source:std::nullopt;
        // As the path's steps do: Set Stream Path or the switch input on this
        // side, or this adapter's own input when its source is behind it.
        selects_upstream_=(owner_source_side_&&(*owner_source_side_==BusSide::Front||intent.display))||
            (!context.switch_device.empty()&&intent.switch_device->port.side==system::Side::front);
        equipment_={};
        for(size_t role=0;role<equipment_.size();++role)if(const auto& device=*equipment(intent)[role]){
            equipment_[role].name=device->osd_name;
            if(device->port.octopus_id==intent.target.port.octopus_id&&device->port.tentacle_id==intent.target.port.tentacle_id)
                equipment_[role].side=device->port.side==system::Side::front?BusSide::Front:BusSide::Back;
        }
        context_ = context; selected_ = intent.selected ? 0 : -1;
        if(owned_generation_!=intent.generation||previously_selected!=intent.selected||previous.source!=context.source||
           previous.audio!=context.audio||previous.display!=context.display||previous.switch_device!=context.switch_device||
           previous.switch_input!=context.switch_input||previous_source_side!=owner_source_side_||previous_audio_side!=owner_audio_side_){
            activity_began_=now_us_;ask_after_switch(BusSide::Front);ask_after_switch(BusSide::Back);
            for(auto& asked:asked_for_){asked.times=0;asked.taken_back=0;}
            ++activity_generation_;selected_input_={};source_at_={};source_missing_=false;
        }
        owned_generation_=intent.generation;
        if (intent.source_changed||previous.source!=context.source||previous_source_side!=owner_source_side_) playing_ = false;
        // The previous audio device's status says nothing about another one.
        if (previous.audio!=context.audio||previous_audio_side!=owner_audio_side_) {audio_status_known_=muted_=false;volume_=127;}
#ifdef ESP_PLATFORM
        ESP_LOGI("amity_hub", "Owner context applied owner=%s adapter=%u selected=%d generation=%llu source=%s source_side=%d",
            intent.target.port.octopus_id.str().c_str(),intent.target.port.tentacle_id,intent.selected,
            static_cast<unsigned long long>(intent.generation),context.source.c_str(),
            owner_source_side_?static_cast<int>(*owner_source_side_):-1);
#endif
        return true;
    }
    if (intent.kind == system::OwnedIntentKind::announce_active_source) { active_source(); return true; }
    if (intent.kind == system::OwnedIntentKind::standby_wire) {
        return send(side,15,{0x36});
    }
    auto* device = find_device(intent.target.osd_name,side); if (!device) return false;
    switch (intent.kind) {
    case system::OwnedIntentKind::power:
        return power(*device,intent.on);
    case system::OwnedIntentKind::source_input:
        return select_source(*device);
    case system::OwnedIntentKind::switch_input: {
        switch_is_at(device->bus, device->physical_address);
        switch_set_[device->bus == BusSide::Front ? 0 : 1].at = now_us_;
        const uint8_t data[] = {0x44,0x69,intent.input}; return finite_press(*device,data,sizeof(data));
    }
    case system::OwnedIntentKind::query_audio: {
        const bool admitted = send(side,device->address,{0x71});
        audio_query_pending_ = !admitted; if (!admitted) audio_query_due_ = now_us_ + 500000;
        return admitted;
    }
    default: return false;
    }
}

bool Hub::source_input_announcement(const system::OwnedIntent& intent) {
    if(intent.kind!=system::OwnedIntentKind::source_input||intent.target.port.side!=system::Side::back||!intent.display)return false;
    const auto& source=intent.target.port;const auto& display=intent.display->port;
    return source.octopus_id!=display.octopus_id||source.tentacle_id!=display.tentacle_id;
}

bool Hub::source_input_announcement_here(const system::OwnedIntent& intent) const {
    // A root-level display connection has no upstream switch to select.
    // In particular, do not announce to an unselected TV in a dual-display
    // activity. A nested PA identifies this adapter's input on the switch.
    return source_input_announcement(intent)&&physical_!=0xffff&&(physical_&0x0f00)!=0;
}

bool Hub::announce_owned_input() {
    if(physical_==0xffff)return false;
    input_selected(BusSide::Front,physical_,now_us_,true);
    return send(BusSide::Front,15,{0x82,static_cast<uint8_t>(physical_>>8),static_cast<uint8_t>(physical_)});
}

void Hub::set_addresses(uint8_t front, uint8_t back, uint16_t physical) {
    front_ = front; back_ = back; physical_ = physical;
}

void Hub::announce(BusSide side) {
    const bool front = side == BusSide::Front;
    if ((front ? front_ : back_) == 15) return;
    // The boot scan can still find an address. Once it has not, others on the
    // wire must know of this adapter all the same, to tell that they share the
    // wire's equipment. finish_discovery() then introduces it without one.
    if (front && physical_ == 0xffff && (discovering_ || address_basis_ == AddressBasis::Unscanned)) return;
    const uint16_t pa = front ? physical_ : 0;
    // Linux announces features first for a CEC 2.0 adapter, then its physical
    // address and vendor. Preserve both payloads and ordering.
    send(side, 15, {0xa6, 6, static_cast<uint8_t>(front ? 0x10 : 0x80), 0, 0});
    if (pa != 0xffff) send(side, 15, {0x84, static_cast<uint8_t>(pa >> 8), static_cast<uint8_t>(pa), static_cast<uint8_t>(front ? 4 : 0)});
    send_vendor(side);
}

// Tells other Amities what this is. An added Amity's activity can be older news
// than the main's.
void Hub::send_vendor(BusSide side) {
    const auto id = transport_.decides_activity() ? system::main_amity_vendor_id : system::added_amity_vendor_id;
    send(side, 15, {0x87, static_cast<uint8_t>(id >> 16), static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id)});
}

bool Hub::update_observation(system::OwnedAdapterSnapshot& report)const {
    bool changed=false;
    const auto assign=[&](auto& previous,const auto& value){if(!(previous==value)){previous=value;changed=true;}};
    assign(report.front_address,front_);assign(report.back_address,back_);assign(report.front_physical_address,physical_);
    assign(report.ready,front_<15&&back_<15);
    assign(report.audio_status_known,audio_status_known_);assign(report.muted,muted_);assign(report.volume,volume_);
    if(report.devices.size()!=devices_.size()){report.devices.resize(devices_.size());changed=true;}
    for(size_t i=0;i<devices_.size();++i){const auto& device=devices_[i];auto& observation=report.devices[i];
        assign(observation.side,device.bus==BusSide::Front?system::Side::front:system::Side::back);
        assign(observation.osd_name,device.name);assign(observation.logical_address,device.address);
        assign(observation.physical_address,device.physical_address);assign(observation.device_type,device.type);
        assign(observation.vendor_id,device.vendor_id);assign(observation.resolved,!device.name.empty()&&neighbors_[device.bus==BusSide::Front?0:1][device.address].kind!=Neighbor::Kind::Unknown);
    }
    size_t neighbors=0;
    for(const auto side:{system::Side::front,system::Side::back})for(uint8_t address=0;address<15;++address){
        const auto& neighbor=neighbors_[side==system::Side::front?0:1][address];
        // An adapter may have no physical address to tell.
        if(neighbor.kind==Neighbor::Kind::Other||(neighbor.physical_address==0xffff&&neighbor.kind!=Neighbor::Kind::Amity))continue;
        if(report.neighbors.size()==neighbors){report.neighbors.emplace_back();changed=true;}
        auto& observation=report.neighbors[neighbors++];
        assign(observation.side,side);assign(observation.logical_address,address);
        assign(observation.physical_address,neighbor.physical_address);assign(observation.amity,neighbor.kind==Neighbor::Kind::Amity);
    }
    if(report.neighbors.size()!=neighbors){report.neighbors.resize(neighbors);changed=true;}
    return changed;
}

Activity Hub::current() const {
    return selected_ >= 0 ? context_ : Activity{};
}

Device *Hub::find_device(const std::string &name, std::optional<BusSide> side) {
    pending_resolution_ = 0;
    if (name.empty()) return nullptr;
    // A source or audio recipient on another owner/adapter is not a local
    // OSD name. Its current-activity marker must never broaden lookup scope.
    if(!side&&((!owner_source_side_&&name==current().source)||(!owner_audio_side_&&name==current().audio))&&
       name.size()>42&&name[41]==':'&&name.rfind("@foreign:",0)==0)return nullptr;
    if (!side && owner_source_side_ && name == current().source) side = owner_source_side_;
    if (!side && owner_audio_side_ && name == current().audio) side = owner_audio_side_;
    // Another Amity can have the name of a device.
    for (auto& device : devices_) if (device.name == name && (!side || device.bus == *side) && !is_amity(device)) return &device;
    const auto requested_side = side.value_or(lookup_side(name));
    if (transport_.request_scan(requested_side)) pending_resolution_ |= requested_side == BusSide::Front ? 1 : 2;
    return nullptr;
}

BusSide Hub::lookup_side(const std::string& name) const {
    if (owner_source_side_ && name == current().source) return *owner_source_side_;
    if (owner_audio_side_ && name == current().audio) return *owner_audio_side_;
    if (name == current().display) return BusSide::Front;
    return BusSide::Back;
}

bool Hub::send(BusSide side, uint8_t dest, std::initializer_list<uint8_t> data) {
    return transport_.send(side, dest, data.begin(), data.size());
}

void Hub::source_is_at(BusSide side, uint16_t physical) {
    source_at_ = {side, physical}; input_selected(side, physical, now_us_, true);
}

// The input that the activity's switch is on counts as selected, too. The
// source's own is better, if the activity has one and it is known.
void Hub::switch_is_at(BusSide side, uint16_t physical) {
    const bool own = current().source.empty();
    const auto known = selected_input_[side == BusSide::Front ? 0 : 1].physical;
    input_selected(side, own || known == 0xffff ? physical : known, now_us_, own);
}

void Hub::input_selected(BusSide side, uint16_t physical, uint64_t at, bool own) {
    auto &input = selected_input_[side == BusSide::Front ? 0 : 1];
    if (!own && input.own && input.physical != physical) return;
    input = {physical, at, own || input.own};
}

bool Hub::select_source(const Device &source) {
    source_is_at(source.bus, source.physical_address); source_missing_ = false;
    return ask_for(source.bus, source.physical_address);
}

bool Hub::ask_for(BusSide side, uint16_t physical) {
    return send(side, 15, {0x86, static_cast<uint8_t>(physical >> 8), static_cast<uint8_t>(physical)});
}

bool Hub::power(const Device &device, bool on) {
    if (!on) return send(device.bus, device.address, {0x36});
    else if (device.type == 0) return send(device.bus, device.address, {0x04});
    else {
        const uint8_t data[] = {0x44,0x6d}; return finite_press(device,data,sizeof(data));
    }
}

bool Hub::finite_press(const Device& device, const uint8_t* data, size_t size) {
    const Device recipient=device;
    const bool held=recipient_held(recipient);if(pending_resolution_)return false;
    if (!transport_.send(recipient.bus,recipient.address,data,size)) return false;
    return held||send(recipient.bus,recipient.address,{0x45});
}

void Hub::active_source() {
    if (physical_ == 0xffff) return;
    send(BusSide::Front, 15, {0x82, static_cast<uint8_t>(physical_ >> 8), static_cast<uint8_t>(physical_)});
}

void Hub::request_audio_status() {
    const auto recipient=key_name(0x41);
    const auto *audio = find_device(recipient,owner_audio_side_);
    if (const auto *d = audio) {
        audio_query_pending_ = !send(d->bus, d->address, {0x71});
        if (audio_query_pending_) audio_query_due_ = now_us_ + 500000;
    } else audio_query_pending_ = pending_resolution_ != 0;
}

bool Hub::audio_key(uint8_t key){
    return (key>=0x41&&key<=0x43)||key==0x65||key==0x66;
}

std::string Hub::key_name(uint8_t key)const{
    const auto activity=current();return audio_key(key)?audio_recipient(activity.audio,activity.display):activity.source;
}

uint8_t Hub::translated_key(uint8_t key)const{
    return key==0x61?(playing_?0x46:0x44):key;
}

bool Hub::transmit_key(const Device& recipient,uint8_t mapped,bool audio){
    if(!send(recipient.bus,recipient.address,{0x44,mapped}))return false;
    if(mapped==0x44)playing_=true;
    else if(mapped==0x46||mapped==0x45)playing_=false;
    if(audio)audio_status_known_=false;
    return true;
}

bool Hub::transmit_release(const Device& recipient,bool audio){
    const bool admitted=send(recipient.bus,recipient.address,{0x45});
    if(admitted)key_released(audio);
    return admitted;
}

void Hub::key_released(bool audio){
    if(audio){audio_query_pending_=true;audio_query_due_=now_us_+500000;}
}

bool Hub::recipient_held(const Device& recipient){
    if(owner_audio_held_){
        const auto* current=find_device(key_name(0x41));if(pending_resolution_)return false;
        if(current&&current->bus==recipient.bus&&current->address==recipient.address)return true;
    }
    return false;
}
void Hub::tick(uint64_t now_us) {
    now_us_ = now_us;
    if (audio_query_pending_ && now_us_ >= audio_query_due_ && !owner_audio_held_) request_audio_status();
}

// An Amity always tells its vendor ID. A device can leave the question
// unanswered, and is equipment once it had the time. That ends with a scan, as
// nothing was on the wire for longer than an answer takes.
// Before that, a scan asks once more for whatever is missing, as an answer can
// get lost. It then returns false, and the time starts again. Equipment that
// never tells a vendor ID costs that time only where other Amities are around
// that it could be taken for.
bool Hub::answers_over(BusSide side) {
    const auto wire = side == BusSide::Front ? 0 : 1;
    auto &neighbors = neighbors_[wire];
    const bool amities = std::any_of(std::begin(neighbors), std::end(neighbors), [](const auto &told) { return told.kind == Neighbor::Kind::Amity; });
    bool asked = false;
    const auto ask = [&](uint8_t address, uint8_t what, uint64_t &at) {
        if (send(side, address, {what})) { at = now_us_; asked = true; }
    };
    if (!std::exchange(asked_twice_[wire], true)) for (const auto &device : discovery_) if (device.bus == side) {
        const auto address = device.address;
        if (amities && !neighbors[address].answered && neighbors[address].kind != Neighbor::Kind::Other) ask(address, 0x8c, vendor_requested_[wire][address]);
        if (device.name.empty()) ask(address, 0x46, name_requested_[wire][address]);
        if (device.type == 0xff) ask(address, 0x83, type_requested_[wire][address]);
    }
    if (asked) return false;
    for (uint8_t address = 0; address < 15; ++address) {
        auto &told = neighbors_[wire][address];
        if (told.kind != Neighbor::Kind::Unknown || !told.since || vendor_requested_[wire][address] < told.since) continue;
        told_vendor(side, address, 0, false);
    }
    return true;
}

// The answer can also get lost, so the question is asked once more later. This
// finds whose time is over, and gives receive() what it needs for
// ReceiveStep::Silence. While a scan or an activity's steps keep the wire busy,
// an answer can still be on its way.
bool Hub::unanswered(BusSide side, cec::Frame &frame) const {
    if (discovering_ || transport_.activity_step_pending()) return false;
    for (uint8_t address = 0; address < 15; ++address) {
        const auto &told = neighbors_[side == BusSide::Front ? 0 : 1][address];
        if (told.answered || !told.since || now_us_ - told.since < (told.asked_again ? answer_time_us : first_answer_time_us)) continue;
        frame = {{static_cast<uint8_t>(address << 4 | (side == BusSide::Front ? front_ : back_)), 0x8c}, 2};
        return true;
    }
    return false;
}

bool Hub::is_amity(const Device &device) const {
    return neighbors_[device.bus == BusSide::Front ? 0 : 1][device.address].kind == Neighbor::Kind::Amity;
}

// This address told its vendor ID, or that it has none (0), or it did not answer.
// What waited to know whether it is another Amity goes on.
void Hub::told_vendor(BusSide side, uint8_t address, uint32_t vendor, bool answered) {
    const auto wire = side == BusSide::Front ? 0 : 1;
    auto &told = neighbors_[wire][address];
    const auto kind = system::is_amity_vendor_id(vendor) ? Neighbor::Kind::Amity : Neighbor::Kind::Other;
    if (auto *d = discovery_device(side, address)) d->vendor_id = vendor;
    told.added = vendor == system::added_amity_vendor_id;
    told.answered = answered;
    if (std::exchange(told.kind, kind) == kind) return;
    if (side == BusSide::Back) address_reported(address);
    resolve_device(side, address, true);
    if (asked_for_[wire].unknown == address) asked_by(side, address);
    if (const auto at = std::exchange(told.announced, 0)) {
        if (kind == Neighbor::Kind::Amity) amity_selected(side, told.physical_address, at);
        source_thief(side, address, at);
    }
    ask_after_switch(side);
}

void Hub::invalidate_endpoint(BusSide side, uint8_t address) {
    transport_.invalidate_binding(side, address);
    // Raw held state has no retained endpoint. The next repeat or release
    // resolves the current role again through the shared resolver.
    audio_query_pending_ = false;
    audio_status_known_ = false;
    for (auto &d : devices_) if (d.bus == side && d.address == address) d.resolved = false;
}


void Hub::begin_discovery(uint8_t sides) {
    discovery_.clear();
    // A lookup sweep replaces only that isolated side's cache. The other
    // wire retains its device identities even when it was not enumerated.
    for (const auto& device : devices_)
        if (!(sides & (device.bus == BusSide::Front ? 1 : 2))) discovery_.push_back(device);
    told_in_scan_ = scanned_[0] = scanned_[1] = 0; asked_twice_[0] = asked_twice_[1] = false;
    discovering_ = true;discovery_sides_ = sides;restore_after_discovery_.clear();
}

// Which device that reported in this scan is nearest to the adapter, or 15. A
// parent precedes its descendants numerically (2.0.0.0 < 2.1.0.0). Another
// adapter does not count, because the address it tells can be its own default,
// nor does one that can still turn out to be an adapter.
uint8_t Hub::nearest_told() const {
    uint8_t nearest = 15;
    for (uint8_t from = 0; from < 15; ++from) {
        const auto &told = neighbors_[1][from];
        if (!(told_in_scan_ & (1u << from)) || told.kind != Neighbor::Kind::Other || !usable_front_physical_address(told.physical_address)) continue;
        if (nearest == 15 || told.physical_address < neighbors_[1][nearest].physical_address) nearest = from;
    }
    return nearest;
}

void Hub::determine_front_physical_address(uint16_t fallback) {
    const auto nearest = nearest_told();
    detected_physical_ = nearest == 15 ? std::nullopt : std::optional<uint16_t>{neighbors_[1][nearest].physical_address};
    if (address_basis_ != AddressBasis::Unscanned) return;
    // Later discovery observes topology without changing an address chosen
    // from it here. An explicit settings save selects this observation or its
    // new fallback.
    // finish_discovery() applies the fallback, after the Display side's scan.
    choose_address(fallback);
    if (!detected_physical_) return;
    physical_ = *detected_physical_;
    address_changed();
}

// A device ahead of the one that told the address can still be unknown. If it
// turns out to be a receiver or switch, address_reported() corrects the address.
// Without such a device the address is final.
void Hub::choose_address(uint16_t fallback) {
    default_physical_ = fallback;
    address_basis_ = detected_physical_ ? AddressBasis::Chosen : AddressBasis::Default;
    if (!detected_physical_) return;
    reporter_ = 15;
    for (uint8_t from = 0; from < 15; ++from) {
        const auto &other = neighbors_[1][from];
        if (other.kind == Neighbor::Kind::Other && other.physical_address == *detected_physical_) reporter_ = from;
        if (other.kind == Neighbor::Kind::Unknown && behind(*detected_physical_, other.physical_address)) address_basis_ = AddressBasis::Reported;
    }
}

// The default is a guess. It is wrong if a device on the Display side has that
// address: the adapter would pass for a second device there, and whoever sees
// both on one input drops one. A receiver's own adapters have it on TV input
// 1. The adapter then tells no address until a device behind it does. Other
// adapters do not count. They are no equipment, and of several that share a
// default one can be right. Until it is known which of the two is there, nothing
// changes.
bool Hub::apply_default() {
    if (address_basis_ != AddressBasis::Default) return false;
    const auto there = [&](Neighbor::Kind kind) {
        return std::any_of(std::begin(neighbors_[0]), std::end(neighbors_[0]), [&](const Neighbor &other) {
            return other.physical_address == default_physical_ && other.kind == kind;
        });
    };
    const bool taken = there(Neighbor::Kind::Other);
    // A running scan can still find such a device.
    if (!taken && (there(Neighbor::Kind::Unknown) || (physical_ == 0xffff && discovering_))) return false;
    const uint16_t selected = taken ? 0xffff : default_physical_;
    return std::exchange(physical_, selected) != selected;
}

void Hub::address_changed() {
    announce(BusSide::Front);
    // The current activity leads through the input that this address names: to
    // its display, or to a receiver whose input this adapter's source is on. A
    // source on the Display side is on another input.
    if (owner_source_side_ == BusSide::Front) return;
    if (!context_.display.empty() || (owner_source_side_ && (physical_ & 0x0f00))) announce_owned_input();
}

// The boot scan heard no address, often because the devices behind the
// adapter were still starting after a power cut. The first one that tells its
// address replaces the default, in a later scan or unasked. It must be known not
// to be another adapter.
void Hub::address_reported(uint8_t from) {
    if (address_basis_ != AddressBasis::Default && address_basis_ != AddressBasis::Reported) return;
    const auto &told = neighbors_[1][from];
    if (told.kind != Neighbor::Kind::Other) return;
    if (!usable_front_physical_address(told.physical_address)) return;
    if (address_basis_ == AddressBasis::Reported) {
        if (told.physical_address == physical_) return;
        // A receiver or switch that starts after its players is nearer to the
        // adapter than they are. Any other address only contradicts them.
        if (from != reporter_ && !behind(physical_, told.physical_address)) return;
        // One that corrects itself can now be behind a device that contradicted
        // it. Other addresses told before can be as outdated as its own was.
        for (uint8_t other = 0; other < 15; ++other)
            if (const auto &ahead = neighbors_[1][other]; ahead.kind == Neighbor::Kind::Other &&
                usable_front_physical_address(ahead.physical_address) && behind(neighbors_[1][from].physical_address, ahead.physical_address)) from = other;
    }
    const auto address = neighbors_[1][from].physical_address;
    address_basis_ = AddressBasis::Reported; reporter_ = from; detected_physical_ = address;
    if (std::exchange(physical_, address) != address) address_changed();
}

bool Hub::apply_default_front_physical_address(uint16_t fallback) {
    if (address_basis_ == AddressBasis::Unscanned) return false; // Let the pending initial scan choose.
    choose_address(fallback);
    if (detected_physical_) return std::exchange(physical_, *detected_physical_) != *detected_physical_;
    return apply_default();
}

void Hub::finish_discovery() {
    if (!discovering_) return;
    // A rescanned side's lookup cooldown has just restarted, so these lookups
    // never start another scan. On a kept side only the source's own report
    // during the sweep can move it; resolve_device() remembered that.
    const auto source = current().source;
    const bool rescanned = !source.empty() && (discovery_sides_ & (lookup_side(source) == BusSide::Front ? 1 : 2));
    const bool reported = !source.empty() && restore_after_discovery_ == source;
    restore_after_discovery_.clear();
    const auto *before = rescanned ? find_device(source) : nullptr;
    const bool had_source = before != nullptr;
    const Device previous = before ? *before : Device{};
    devices_ = std::move(discovery_);
    discovering_ = false;
    if (const auto nearest = nearest_told(); nearest != 15) address_reported(nearest);
    if (apply_default()) address_changed();
    else if (physical_ == 0xffff) announce(BusSide::Front);
    if (!rescanned && !reported) return;
    const auto *after = find_device(source);
    if (after && after->physical_address != 0xffff && (reported || !had_source || previous.bus != after->bus ||
        previous.address != after->address || previous.physical_address != after->physical_address))
        select_source(*after);
}

Device *Hub::discovery_device(BusSide side, uint8_t address) {
    auto &devices = discovering_ ? discovery_ : devices_;
    for (auto &d : devices) if (d.bus == side && d.address == address) return &d;
    return nullptr;
}

// A scan asks every device for its name again. Until this one answers, it is the
// one that told its name at the same place before.
std::string Hub::told_name(const Device &device) const {
    if (device.name.empty() && discovering_) for (const auto &before : devices_)
        if (before.bus == device.bus && before.address == device.address && before.physical_address == device.physical_address &&
            !system::is_amity_vendor_id(before.vendor_id)) return before.name;
    return device.name;
}

void Hub::resolve_device(BusSide side, uint8_t address, bool restore_route) {
    auto *found = discovery_device(side, address);
    if (!found) return;
    found->resolved = !found->name.empty();
    const auto device = *found;
    auto &devices = discovering_ ? discovery_ : devices_;
    // Python's dictionary replaces the previous record when a known OSD name
    // moves to a new logical address. Physical-address conflicts are bus local.
    // The adapters of one Amity share its OSD name, another Amity or a device can
    // have the same one, and adapters without a physical address of their own
    // report the same default. So no adapter stands for another device, nor does
    // anything that can still turn out to be one. Dropping one for another makes
    // its next report introduce it again, and the answers to its questions do the
    // same to the others.
    const auto equipment = [&](uint8_t from) { return neighbors_[side == BusSide::Front ? 0 : 1][from].kind == Neighbor::Kind::Other; };
    if (!equipment(address)) return;
    devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const Device &other) {
        if (other.bus != side || other.address == address || !equipment(other.address)) return false;
        return (!device.name.empty() && other.name == device.name) ||
               (device.physical_address != 0xffff && other.physical_address == device.physical_address);
    }), devices.end());
    if (restore_route && device.name == current().source && !device.name.empty() && device.physical_address != 0xffff) {
        if (!discovering_) { receive_step_=ReceiveStep::Input;pending_resolution_=resume_received(); }
        else if (!(discovery_sides_ & (side == BusSide::Front ? 1 : 2))) restore_after_discovery_ = device.name;
    }
}

void Hub::discovered(BusSide side, uint8_t address, uint8_t reported) {
    if (address > 14) return;
    const auto wire = side == BusSide::Front ? 0 : 1;
    // A device reports for every adapter on its wire. If each of them asked back,
    // a scan of several would take twice as long. So while one is running on this
    // side, it alone asks: each device once for its name, type and HDMI address,
    // also when an answer to someone else told them. Only a report about an input
    // on the display cannot wait: what it leads to depends on the vendor ID.
    const bool scanned = reported == 0, scanning = discovering_ && (discovery_sides_ & (wire ? 2 : 1)), urgent = reported == 0x82 || reported == 0x86;
    const bool first = scanning && scanned && !(scanned_[wire] & 1u << address);
    if (scanned) scanned_[wire] |= 1u << address;
    auto &asked = name_requested_[wire][address];
    auto &typed = type_requested_[wire][address];
    auto &identified = vendor_requested_[wire][address];
    auto &told = neighbors_[wire][address];
    if (told.kind == Neighbor::Kind::Unknown && !told.since) told.since = std::max<uint64_t>(now_us_, 1);
    if (const auto *known = discovery_device(side, address)) {
        // A request still inside CEC's 1 s reply time stands. Active Source
        // carries no device type; Report Physical Address does. A scan also
        // finds devices that introduced themselves before this adapter had an
        // address to ask from. At address 0 the name "TV", the type and the HDMI
        // address are then only assumed, and another Amity's adapter can be there.
        const bool assumed = scanned && address == 0, again = scanned || (!scanning && (reported == 0x82 || reported == 0x84));
        const bool located = told.physical_address != 0xffff;
        if (!told.answered && (again || (urgent && identified < told.since)) &&
            now_us_ - identified >= 1000000 && send(side, address, {0x8c})) identified = now_us_;
        if ((first || ((known->name.empty() || (assumed && known->name == "TV")) && again && now_us_ - asked >= 1000000)) &&
            send(side, address, {0x46})) asked = now_us_;
        if ((first || ((known->type == 0xff || (assumed && !located)) && again && reported != 0x84 && now_us_ - typed >= 1000000)) &&
            send(side, address, {0x83})) typed = now_us_;
        return;
    }
    Device d; d.bus = side; d.address = address;
    if (address == 0) { d.name = "TV"; d.resolved = true; d.physical_address = 0; d.type = 0; }
    if (told.kind == Neighbor::Kind::Amity) d.vendor_id = told.added ? system::added_amity_vendor_id : system::main_amity_vendor_id;
    // Every scan asks anew. A device that leaves the question unanswered can have
    // the address of an Amity by now, which stays one only if it answers again.
    if (told.kind != Neighbor::Kind::Other) { told.answered = told.asked_again = false; told.since = std::max<uint64_t>(now_us_, 1); }
    (discovering_ ? discovery_ : devices_).push_back(d);
    if (scanning && !urgent && !(scanned_[wire] & 1u << address)) return;
    scanned_[wire] |= 1u << address;
    // Ask for every identity field, including one the introducing report
    // carried: during a scan that report may answer a request sent before it.
    // The vendor ID comes before the name, which an Amity can share with a device.
    if (send(side, address, {0x83})) typed = now_us_;
    if (send(side, address, {0x8c})) identified = now_us_;
    if (send(side, address, {0x46})) asked = now_us_;
}

void Hub::vacant(BusSide side, uint8_t address) {
    if (address >= 15) return;
    const auto wire = side == BusSide::Front ? 0 : 1;
    auto &asked = asked_for_[wire];
    neighbors_[wire][address] = {}; scanned_[wire] |= 1u << address;
    if (asked.answered == address) asked.answered = 15;
    if (asked.unknown == address) asked_by(side, address);
}

// Whether the current source itself sent this. The activity's steps looked it
// up, and whatever is at the input that they selected for it is the source. So
// the answer to a path that is set up again is never taken for another theft,
// on any wire that the request was heard on. At any other input the source is
// known by its name, on its own wire and where another adapter reaches it.
// Another Amity can have that name too.
bool Hub::from_source(BusSide side, bool amity, const std::string &name, uint16_t physical) {
    const bool here = source_at_.side == side && source_at_.physical != 0xffff;
    if (physical != 0xffff && ((here && physical == source_at_.physical) ||
        (physical == asked_for_[side == BusSide::Front ? 0 : 1].physical && transport_.knows_source_at(physical)))) return true;
    auto source = current().source;
    if (source.empty() || !(owner_source_side_ ? *owner_source_side_ == side : transport_.hears(system::EquipmentRole::source, side))) return false;
    if (amity) return false;
    if (!owner_source_side_) source.erase(0, 42); // Its owner, see execute_owned().
    // One without a name yet is another source if it is at another input.
    if (name.empty()) return !here || physical == 0xffff;
    if (name != source) return false;
    if (physical != 0xffff) source_is_at(side, physical);
    return true;
}

// Whether the current activity uses the device of this name on this wire.
bool Hub::uses(system::EquipmentRole role, BusSide side, const std::string &name) const {
    const auto &device = equipment_[static_cast<size_t>(role)];
    return !name.empty() && name == device.name && (device.side ? *device.side == side : transport_.hears(role, side));
}

// Whether this device passes the current activity's picture on. A receiver or
// switch can announce itself whenever an input is selected on it, and selecting
// that input again would never end. It is ahead of the input that the activity
// selected on this wire, or it is the activity's own switch. With neither source
// nor switch, the activity is what its audio device plays. What else seems to be
// connected through a device can be outdated. A display is ahead of everything,
// so only what it says right after a selection is an answer to it.
bool Hub::passes_on(BusSide side, const std::string &name, uint16_t physical, uint64_t at) const {
    const auto &input = selected_input_[side == BusSide::Front ? 0 : 1];
    if (input.physical != 0xffff && (physical ? behind(input.physical, physical) : at < input.at + answer_time_us)) return true;
    using Role = system::EquipmentRole;
    const bool sound_only = current().source.empty() && equipment_[static_cast<size_t>(Role::switch_device)].name.empty();
    return uses(Role::switch_device, side, name) || (sound_only && uses(Role::audio, side, name));
}

// The last activity may have set the switch after another Amity had selected
// the current source. Only this adapter knows that, so it asks for it again. It
// can learn later that it was an Amity, so what counts is how close together the
// two were, and this activity's start after them. If the source is known to be at
// another input, that Amity selected one for an activity that is over.
void Hub::ask_after_switch(BusSide side) {
    auto& set = switch_set_[side == BusSide::Front ? 0 : 1];
    const auto then = std::max(set.wanted_at, activity_began_);
    const auto recent = [&](uint64_t at) { return at && at <= then && then - at < 1000000; };
    if (!source_elsewhere_ || !recent(set.at) || !recent(set.wanted_at)) return;
    if (const auto at = transport_.reported_at(*source_elsewhere_); at != 0xffff && at != set.wanted && !behind(at, set.wanted)) return;
    set.at = 0; ask_for(side, set.wanted);
}

// Another Amity selected this input, maybe before it was known to be one.
void Hub::amity_selected(BusSide side, uint16_t physical, uint64_t at) {
    auto& set = switch_set_[side == BusSide::Front ? 0 : 1];
    if (at >= set.wanted_at) { set.wanted = physical; set.wanted_at = at; }
}

// Whether this Amity holds on to its activity's path against another Amity.
bool Hub::insists(BusSide side, bool added) {
    if (transport_.decides_activity()) return true;
    auto& taken_back = asked_for_[side == BusSide::Front ? 0 : 1].taken_back;
    if (!added || !transport_.follows_main() || taken_back == 3) return false;
    ++taken_back;
    return true;
}

// Whether an input that an Amity asks for is off a path that this one selects:
// that to its source, or to its switch if there is no source. Another adapter of
// this Amity can be the one that asks for the source.
bool Hub::leads_away(BusSide side, uint16_t physical) const {
    if (selected_ < 0 || source_elsewhere_ || transport_.knows_source_at(physical) || (side == BusSide::Front && !(selects_upstream_ && same_switch(physical_, physical)))) return false;
    const auto input = selected_input_[side == BusSide::Front ? 0 : 1].physical;
    return input == 0xffff || (input != physical && !behind(input, physical));
}

// Whether an activity began or an input was selected after this time. What was
// on the display then, and is only judged now, has made way for it.
bool Hub::replaced(BusSide side, uint64_t at) const {
    const auto wire = side == BusSide::Front ? 0 : 1;
    return at < std::max({activity_began_, selected_input_[wire].at, asked_for_[wire].at});
}

// It is known now whether another Amity is at the address that asked for an
// input last.
void Hub::asked_by(BusSide side, uint8_t address) {
    const auto wire = side == BusSide::Front ? 0 : 1;
    const auto& sender = neighbors_[wire][address];
    auto& asked = asked_for_[wire];
    asked.unknown = 15; asked.amity = sender.kind == Neighbor::Kind::Amity; asked.added = sender.added;
    if (asked.amity) {
        amity_selected(side, asked.physical, asked.at);
        if (!replaced(side, asked.at)) {
            // One that has not heard of this activity yet still asks for the last
            // one's input, also after this one's was selected.
            asked.insisted = leads_away(side, asked.physical) && insists(side, asked.added);
            if (asked.insisted) transport_.path_stolen();
            if (!current().source.empty()) input_selected(side, asked.physical, asked.at);
        }
    }
    if (asked.answered < 15) source_thief(side, std::exchange(asked.answered, 15), asked.answered_at);
}

// A source puts itself on the display. Any other than the current one goes to
// Standby, and the owner sets up the activity's path again.
void Hub::source_thief(BusSide side, uint8_t address, uint64_t at) {
    const bool behind = side == BusSide::Back;
    auto &neighbor = neighbors_[behind ? 1 : 0][address];
    // What the sender told about itself.
    const auto* sender = discovery_device(side, address);
    const auto physical = sender ? sender->physical_address : uint16_t{0xffff};
    const bool amity = neighbor.kind == Neighbor::Kind::Amity, own_adapter = transport_.own_adapter(address, physical);
    // Without its vendor ID it can be another Amity's adapter or a source.
    // told_vendor() goes on once that is known.
    const auto wait = [&] {
        if (neighbor.kind != Neighbor::Kind::Unknown || own_adapter) return false;
        neighbor.announced = std::max<uint64_t>(at, 1);
        discovered(side, address, 0x04); // Asks one that has not introduced itself.
        return true;
    };
    auto& asked = asked_for_[behind ? 1 : 0];
    const bool requested = !transport_.decides_activity() && !amity && asked.physical == physical && at < asked.at + answer_time_us;
    // Another Amity's input, or a source that it asked for, has made way since.
    if ((amity || (requested && asked.amity)) && replaced(side, at)) return;
    // asked_by() goes on once it is known who asked.
    const auto wait_for_asker = [&] {
        if (!requested || asked.unknown == 15) return false;
        asked.answered = address; asked.answered_at = at;
        return true;
    };
    if (selected_ < 0) {
        if (!behind) return;
        // Another Amity can have heard of an activity's start before this one.
        if (!transport_.decides_activity() && (amity || (own_adapter && !neighbor.answered) || wait())) return;
        // It can have asked for this source. A request from before this Amity heard
        // of Off was for an activity that is over, and its source is to be off.
        if (requested && asked.at >= activity_began_ && (wait_for_asker() || asked.amity)) return;
#ifdef ESP_PLATFORM
        ESP_LOGI("amity_hub", "Source policy sender=%u current=standby action=force_standby",address);
#endif
        send(BusSide::Front,15,{0x36});receive_step_=ReceiveStep::ForceBack;pending_resolution_=resume_received();
        return;
    }
    // On its Display side an adapter answers only for the switch input that it
    // selects for the activity. What the display or the switch shows by itself is
    // not its concern, and the switch may say so whenever its input is selected.
    if (!behind && !(selects_upstream_ && same_switch(physical_, physical))) return;
    // The activity's own lookup did not find the source, so this may be it.
    if (source_missing_ || wait()) return;
    const auto told = sender ? told_name(*sender) : std::string{};
    if (from_source(side, neighbor.kind != Neighbor::Kind::Other, told, physical)) return;
    // An adapter announces an input that its activity needs. This Amity's own
    // are part of the path, and so is another Amity's when it has the source.
    if (own_adapter) {
        if (amity || !neighbor.answered) { input_selected(side, physical, at); return; }
        // A device on another display's wire has the same addresses, or one
        // had them here before the adapter was plugged in ahead of it.
        send(side, address, {0x8c});
    }
    if (amity && source_elsewhere_) { input_selected(side, physical, at); return; }
    if (!amity && uses(system::EquipmentRole::switch_device, side, told)) switch_is_at(side, physical);
    if (!amity && passes_on(side, told, physical, at)) return;
    // Otherwise that Amity's activity is not this one's, and the one that
    // decides is right. The same goes for one that asks for this source again
    // after its input was taken back once: if both insisted, they would take
    // the input from each other for as long as news of the current activity is
    // on its way. Asked for once, it may have been for the last activity.
    // An added Amity can have lost the main. One that is connected insists
    // against it, but not for ever, as a loss takes a while to be noticed.
    // The answer to a request that it insisted against already does not count.
    const bool added = amity ? neighbor.added : asked.added;
    if (wait_for_asker()) return;
    if (!amity && !requested) asked.taken_back = 0;
    else if (!(requested && std::exchange(asked.insisted, false)) && !insists(side, added) && (amity || asked.times > 1)) return;
#ifdef ESP_PLATFORM
    ESP_LOGI("amity_hub", "Source policy side=%s sender=%u current=%d source=%s amity=%d action=restore",
        behind?"back":"front",address,selected_,current().source.c_str(),amity);
#endif
    // The activity's own display can announce itself, as for its menu, and so can
    // its sound device when the activity has just switched it on, before an input
    // is selected on its wire. Without them the activity would have no picture or
    // sound, so they only lose the input.
    const auto& input = selected_input_[behind ? 1 : 0];
    const bool own = uses(system::EquipmentRole::display, side, told) ||
        ((input.physical == 0xffff || at < input.at) && uses(system::EquipmentRole::audio, side, told));
    // What another Amity asked for is not turned off either: it can be the
    // source of the next activity, and that Amity turns off what is its own.
    if (behind && !amity && !own && !(requested && asked.amity)) send(side, address, {0x36});
    if (!replaced(side, at)) transport_.path_stolen();
}

uint8_t Hub::resume_received(){
    if(transport_.activity_step_pending())return 4;
    switch(receive_step_){
    case ReceiveStep::Input:
        // The current source reported where it is now.
        if(auto* device=find_device(current().source))select_source(*device);
        else if(pending_resolution_)return pending_resolution_;
        break;
    case ReceiveStep::ForceBack:send(BusSide::Back,15,{0x36});break;
    case ReceiveStep::Done:case ReceiveStep::Frame:case ReceiveStep::Silence:return 0;
    }
    receive_step_=ReceiveStep::Done;
    return transport_.activity_step_pending()?4:0;
}

void Hub::identity(BusSide side, const cec::Frame &frame) {
    const auto src = frame.source(), op = frame.data[1];
    const bool front = side == BusSide::Front;
    const uint16_t pa = front ? physical_ : 0;
    if (frame.destination() == 15) return;
    switch (op) {
    case 0x83:
        if (pa != 0xffff) send(side, 15, {0x84, static_cast<uint8_t>(pa >> 8), static_cast<uint8_t>(pa), static_cast<uint8_t>(front ? 4 : 0)});
        break;
    case 0x8c: send_vendor(side); break;
    case 0xa5: send(side, 15, {0xa6, 6, static_cast<uint8_t>(front ? 0x10 : 0x80), 0, 0}); break;
    case 0x46: {
        if (src == 15) break;
        const auto reply = "\x47" + transport_.osd_name().substr(0, 14);
        transport_.send(side, src, reinterpret_cast<const uint8_t *>(reply.data()), reply.size());
        break;
    }
    case 0x9f: if (src < 15) send(side, src, {0x9e, 6}); break;
    case 0xff: if (src < 15) send(side, src, {0, 0xff, 4}); break;
    case 0x8f: {
        if (src == 15) break;
        bool on = selected_ >= 0;
        if (on && !front) {
            auto *d = find_device(current().source);
            if (pending_resolution_) break;
            on = d && d->bus == side && d->address == src;
        }
        send(side, src, {0x90, static_cast<uint8_t>(on ? 0 : 1)});
        break;
    }
    default: break; // Python is a CEC follower: unspecified opcodes are ignored.
    }
}

uint8_t Hub::receive(BusSide side, const cec::Frame &frame, ReceiveStep step) {
    pending_resolution_ = 0;
    receive_step_ = step;
    if (frame.size < 2 || frame.size > 16 || frame.source() == (side == BusSide::Front ? front_ : back_)) return 0;
    if (frame.destination() != 15 && frame.destination() != (side == BusSide::Front ? front_ : back_)) return 0;
    if (step == ReceiveStep::Silence) {
        const auto wire = side == BusSide::Front ? 0 : 1;
        auto &silent = neighbors_[wire][frame.source()];
        silent.since = std::exchange(silent.asked_again, true) ? 0 : now_us_;
        if (silent.since) {
            auto &identified = vendor_requested_[wire][frame.source()];
            if (now_us_ - identified >= 1000000 && send(side, frame.source(), {0x8c})) identified = now_us_;
            return 0;
        }
        told_vendor(side, frame.source(), 0, false);
        if (side == BusSide::Front && apply_default()) address_changed();
        return pending_resolution_;
    }
    if(step!=ReceiveStep::Frame)return resume_received();
    const auto op = frame.data[1];
    const bool active = op == 0x82 && frame.size >= 4 && frame.destination() == 15 && frame.source() < 15 &&
        announced_physical_address(static_cast<uint16_t>((frame.data[2] << 8) | frame.data[3]));
#ifdef ESP_PLATFORM
    if(active)ESP_LOGI("amity_hub", "Active Source received side=%s sender=%u current=%d source=%s front=%u back=%u",
        side==BusSide::Front?"front":"back",frame.source(),selected_,current().source.c_str(),front_,back_);
#endif
    // The Linux CEC core enforces minimum lengths, not exact lengths.
    identity(side, frame);
    if (active) {
        // Announcements populate the wire's cache before any activity policy.
        // Resolve this peer's remaining identity without an address sweep.
        discovered(side,frame.source(),op);
        const auto physical=static_cast<uint16_t>((frame.data[2]<<8)|frame.data[3]);
        discovery_device(side,frame.source())->physical_address=physical;
        neighbors_[side==BusSide::Front?0:1][frame.source()].physical_address=physical;
        if(side==BusSide::Back)address_reported(frame.source());
        resolve_device(side,frame.source(),false);
    } else if (op == 0x84 && frame.size >= 5 && frame.destination() == 15 && frame.source() < 15) {
        discovered(side, frame.source(), op);
        auto *d = discovery_device(side, frame.source());
        const auto physical = static_cast<uint16_t>((frame.data[2] << 8) | frame.data[3]);
        d->physical_address = physical;
        neighbors_[side == BusSide::Front ? 0 : 1][frame.source()].physical_address = physical;
        // Only actual reports during a back scan count; a poll ACK or a
        // synthesized TV record is not physical-address evidence. The first
        // scan chooses identity; later scans refresh only its observation,
        // unless the first one heard nothing.
        // Collect before name/address deduplication can remove a responder.
        if (side == BusSide::Back) {
            if (discovering_) told_in_scan_ |= 1u << frame.source();
            address_reported(frame.source());
        }
        d->type = frame.data[4];
        resolve_device(side, frame.source(), true);
    } else if (op == 0x47 && frame.size >= 3 && frame.destination() != 15 && frame.source() < 15) {
        const bool existing=discovery_device(side,frame.source())!=nullptr;
        discovered(side,frame.source(),op);
        if (auto *d = discovery_device(side, frame.source())) {
            const auto listed = existing?d->name:std::string{};
            // Commands go to a device by its name in the cache. A scan takes what
            // answers at address 0 for "TV" again until it tells its name, so only
            // a name other than the one in the cache is another device.
            auto old_name = listed;
            if (frame.source() == 0 && listed == "TV") {
                old_name.clear();
                for (const auto &cached : devices_) if (cached.bus == side && cached.address == 0 && cached.name != "TV") old_name = cached.name;
            }
            d->name.clear();
            for (uint8_t i = 2; i < frame.size; ++i) if (frame.data[i]) d->name += static_cast<char>(frame.data[i]);
            const auto reported = d->name;
            if (!old_name.empty() && old_name != reported) invalidate_endpoint(side,frame.source());
            resolve_device(side, frame.source(), listed != reported);
        }
    } else if (op == 0x87 && frame.size >= 5 && frame.destination() == 15 && frame.source() < 15) {
        discovered(side,frame.source(),op);
        told_vendor(side, frame.source(), (frame.data[2] << 16) | (frame.data[3] << 8) | frame.data[4]);
    } else if (op == 0x00 && frame.size >= 3 && frame.data[2] == 0x8c && frame.destination() != 15 && frame.source() < 15) {
        told_vendor(side, frame.source(), 0);
    } else if (op == 0x86 && frame.size >= 4 && frame.destination() == 15) {
        const auto physical = static_cast<uint16_t>((frame.data[2] << 8) | frame.data[3]);
        auto& asked = asked_for_[side == BusSide::Front ? 0 : 1];
        if (asked.physical != physical) asked = {};
        asked.physical = physical; asked.at = now_us_; ++asked.times;
        asked.unknown = 15; asked.amity = asked.added = asked.insisted = false;
        if (const auto from = frame.source(); from < 15) {
            if (neighbors_[side == BusSide::Front ? 0 : 1][from].kind != Neighbor::Kind::Unknown) asked_by(side, from);
            else { asked.unknown = from; discovered(side, from, op); }
        }
        if (transport_.knows_source_at(physical)) input_selected(side, physical, now_us_);
    } else if (op == 0x7a && frame.size >= 3 && frame.destination() != 15) {
        auto* d = find_device(key_name(0x41),owner_audio_side_);
        if (d && d->bus == side && d->address == frame.source()) {
            muted_ = (frame.data[2] & 0x80) != 0;
            const auto volume = frame.data[2] & 0x7f;
            volume_ = volume <= 100 ? volume : 127;
            audio_status_known_ = true;
        }
    }
    if (side == BusSide::Front && apply_default()) address_changed();
    if (active && neighbors_[side == BusSide::Front ? 0 : 1][frame.source()].kind == Neighbor::Kind::Amity)
        amity_selected(side, static_cast<uint16_t>((frame.data[2] << 8) | frame.data[3]), now_us_);
    if (active || op == 0x86) ask_after_switch(side);
    // A source announces itself, or tells the display to wake up for it.
    if (active || (side == BusSide::Back && op == 0x04 && frame.source() < 15 && frame.destination() != 15)) source_thief(side, frame.source(), now_us_);
    return pending_resolution_;
}

bool ActivityHub::configure_scoped(std::vector<Activity> activities) {
    if(activity_execution_)return false;
    // HubService admitted this list only if it retains the running activity
    // unchanged; follow that activity to its new position.
    int selected=-1;
    if(selected_>=0){
        const auto id=current().activity_id;
        const auto next=std::find_if(activities.begin(),activities.end(),[&](const auto& a){return a.activity_id==id;});
        if(!id||next==activities.end())return false;
        selected=static_cast<int>(next-activities.begin());
    }
    activities_=std::move(activities);selected_=selected;
    return true;
}

int ActivityHub::stage_activity(Activity next,std::vector<system::ScopedSelector> selectors,bool selected,uint64_t generation,bool reselect){
    const auto before=current();const bool had_selection=selected_>=0;
    const bool same=reselect&&had_selection&&before.display==next.display&&before.source==next.source&&before.audio==next.audio&&before.switch_device==next.switch_device&&before.switch_input==next.switch_input;
    activities_={before,std::move(next)};selected_=had_selection?0:-1;
    scoped_selectors_=std::move(selectors);next_owned_generation_=generation;
    return selected?(same?0:1):-1;
}

void ActivityHub::scoped_transport(std::vector<system::ScopedSelector> selectors, OwnedDispatcher sender,
        std::optional<system::CecPortRef> default_port,bool publish_context) {
    scoped_selectors_ = std::move(selectors); owned_sender_ = std::move(sender);
    scoped_default_port_ = std::move(default_port);
    if(publish_context)publish_owned_context(true,{});
}

std::optional<system::QualifiedDeviceName> ActivityHub::target(const std::string& value) const {
    for (const auto& selector : scoped_selectors_) if (selector.value == value) return selector.target;
    return {};
}

bool ActivityHub::owned(system::OwnedIntentKind kind, const std::string& value, bool on, uint8_t data) {
    auto endpoint = target(value); if (!endpoint) return false;
    system::OwnedIntent intent; intent.kind = kind; intent.target = *endpoint; intent.generation = owned_generation_;
    intent.on = on; intent.input = data;
    return bool(owned_sender_(intent));
}

bool ActivityHub::publish_owned_context(bool source_changed, const std::vector<system::EquipmentAlias>& aliases) {
    bool admitted=true;
    const auto activity = current(); std::vector<system::CecPortRef> ports;
    for (const auto& selector : scoped_selectors_) {
        if(selector.target.port.octopus_id!=scoped_owner_)continue;
        auto port = selector.target.port; port.side = system::Side::front;
        if (std::find(ports.begin(), ports.end(), port) != ports.end()) continue;
        ports.push_back(port);
    }
    for(auto port:scoped_owner_ports_)if(std::find(ports.begin(),ports.end(),port)==ports.end())ports.push_back(port);
    for(const auto& port:ports){system::OwnedIntent intent; intent.kind = system::OwnedIntentKind::context;
        intent.target.port = port; intent.generation = owned_generation_; intent.selected = selected_ >= 0;
        intent.source_changed = source_changed; intent.source = target(activity.source); intent.audio = target(activity.audio);
        intent.display = target(activity.display); intent.switch_device = target(activity.switch_device); intent.input = activity.switch_input;
        intent.aliases = aliases;
        admitted=bool(owned_sender_(intent))&&admitted;
    }
    return admitted;
}

void ActivityHub::scoped_audio_status(bool known, bool muted, uint8_t volume) {
    audio_status_known_ = known; muted_ = muted; volume_ = volume;
}

void ActivityHub::owned_step_result(const system::OwnedIntent& request,const system::AdmissionResult& result){
    if(!activity_execution_)return;
    if(request.kind==system::OwnedIntentKind::source_input&&activity_execution_->step==ActivityExecution::Step::Source){activity_execution_->source_done=true;activity_execution_->source_present=result.source_present;}
    if(request.kind==system::OwnedIntentKind::switch_input&&activity_execution_->step==ActivityExecution::Step::Switch){activity_execution_->switch_done=true;activity_execution_->switch_result=result.code;}
}

Activity ActivityHub::current() const {
    return selected_ >= 0 && static_cast<size_t>(selected_) < activities_.size() ? activities_[selected_] : Activity{};
}

Snapshot ActivityHub::snapshot() const {
    Snapshot s;
    update_snapshot(s);
    s.audio_status_known=audio_status_known_;s.muted=muted_;s.volume=volume_;
    return s;
}
bool ActivityHub::update_snapshot(Snapshot& s)const {
    bool changed=false;
    const auto assign=[&](auto& previous,const auto& value){if(!(previous==value)){previous=value;changed=true;}};
    assign(s.activities,activities_);assign(s.current_activity,selected_);assign(s.activity_generation,activity_generation_);
    return changed;
}
void ActivityHub::active_source(const std::string& display) {
    if(target(display))owned(system::OwnedIntentKind::announce_active_source,display);
    else if(scoped_default_port_){
        system::OwnedIntent intent;intent.kind=system::OwnedIntentKind::announce_active_source;
        intent.target.port=*scoped_default_port_;intent.generation=owned_generation_;owned_sender_(intent);
    }
}

// Equipment of the previous activity goes to Standby unless the new one uses
// it. Used by another name it stays on, and is remembered with that name: the
// next transition that does not keep it turns it off, whatever is known by then
// about which names are one device. Off keeps nothing.
void ActivityHub::choose_standby(ActivityExecution& execution,const std::vector<system::EquipmentAlias>& aliases){
    const auto& next=execution.after;
    const std::array<std::optional<system::QualifiedDeviceName>,system::equipment_roles> roles{target(next.source),target(next.audio),target(next.display),target(next.switch_device)};
    const auto uses=[&](const auto& name){return std::find(roles.begin(),roles.end(),name)!=roles.end();};
    std::vector<LeftOn> kept;std::vector<system::QualifiedDeviceName> seen;
    const auto leave=[&](const system::QualifiedDeviceName& name,const system::QualifiedDeviceName* used_as){
        if(std::find(seen.begin(),seen.end(),name)!=seen.end())return;
        seen.push_back(name);if(uses(name))return;
        // A remembered name may no longer be a saved one. The name it was used by still is.
        const auto alias=std::find_if(aliases.begin(),aliases.end(),[&](const auto& item){return (item.name==name||(used_as&&item.name==*used_as))&&roles[static_cast<size_t>(item.role)];});
        if(alias!=aliases.end())kept.push_back({name,*roles[static_cast<size_t>(alias->role)]});
        else if(used_as&&uses(*used_as))kept.push_back({name,*used_as});
        else execution.standby.push_back(name);
    };
    for(const auto& name:execution.before_names)leave(*target(name),nullptr);
    for(const auto& item:left_on_)leave(item.name,&item.used_as);
    execution.was_left_on=std::exchange(left_on_,std::move(kept));
}
void ActivityHub::stop_start(bool last_step_begun){
    if(!activity_execution_||restoring_path())return;
    using Step=ActivityExecution::Step;
    const auto& stopped=*activity_execution_;
    const size_t done=stopped.cursor-(!last_step_begun&&stopped.cursor);
    if(stopped.step<=Step::Off)for(size_t i=done;i<stopped.standby.size();++i){
        const auto& name=stopped.standby[i];const auto& items=stopped.was_left_on;
        const auto item=std::find_if(items.begin(),items.end(),[&](const auto& left){return left.name==name;});
        left_on_.push_back(item==items.end()?LeftOn{name,name}:*item);
    }
    if(stopped.step<=Step::On)for(size_t i=stopped.step==Step::On?done:0;i<stopped.after_names.size();++i){
        const auto& name=stopped.after_names[i];const auto& on=stopped.before_names;
        if(std::find(on.begin(),on.end(),name)==on.end())not_on_.push_back(name);
    }
    activity_execution_.reset();
}

bool ActivityHub::select_activity(int index, ActionReady ready) {
    if (index < -1 || index >= static_cast<int>(activities_.size())) return false;
    if(activity_execution_ && activity_execution_->target!=index)return false;
    if(!activity_execution_){
        ActivityExecution execution;execution.before=current();execution.after=index<0?Activity{}:activities_[index];
        execution.before_names=names(execution.before);execution.after_names=names(execution.after);
        // Each owner powers only its own devices; the others run their part.
        const auto foreign=[&](const auto& name){const auto ref=target(name);return !ref||ref->port.octopus_id!=scoped_owner_;};
        execution.before_names.erase(std::remove_if(execution.before_names.begin(),execution.before_names.end(),foreign),execution.before_names.end());
        execution.after_names.erase(std::remove_if(execution.after_names.begin(),execution.after_names.end(),foreign),execution.after_names.end());
        execution.target=index;execution.repair=index==selected_;
        if(execution.repair)execution.before_names.clear();
        const auto aliases=std::exchange(next_aliases_,{});
        choose_standby(execution,aliases);
        auto& on=execution.before_names;
        for(const auto& name:std::exchange(not_on_,{}))on.erase(std::remove(on.begin(),on.end(),name),on.end());
        // The same activity again keeps all it left on, so a Standby it owes
        // was handed on by the selection before it.
        using Step=ActivityExecution::Step;
        execution.step=!execution.repair?Step::Release:execution.standby.empty()?Step::On:Step::Off;
        activity_execution_=std::move(execution);
        if(ready)ready();
        if(!activity_execution_->repair)++owned_generation_;
        if(next_owned_generation_){owned_generation_=*next_owned_generation_;next_owned_generation_.reset();}
        if(!activity_execution_->repair){
            // The started activity is current before its first command goes
            // out, so whatever a device does in response is judged against it.
            const bool source_changed=index<0||activity_execution_->before.source!=activity_execution_->after.source;
            selected_=index;++activity_generation_;audio_status_known_=false;volume_=127;
            publish_owned_context(source_changed,aliases);
        }
        if(transport_.activity_step_pending()){activity_execution_->waiting_tx=true;return false;}
    }
    auto& execution=*activity_execution_;
    const auto pause_after_step=[&]{
        if(transport_.activity_step_pending()){execution.waiting_tx=true;return true;}
        return false;
    };
    if(execution.waiting_tx){if(transport_.activity_step_pending())return false;execution.waiting_tx=false;}
    using Step=ActivityExecution::Step;
    for(;;)switch(execution.step){
    case Step::Release:
        execution.step=Step::Off;if(pause_after_step())return false;break;
    case Step::Off:
        while(execution.cursor<execution.standby.size()){
            system::OwnedIntent intent;intent.kind=system::OwnedIntentKind::power;intent.target=execution.standby[execution.cursor++];intent.generation=owned_generation_;owned_sender_(intent);
            if(pause_after_step())return false;
        }
        execution.cursor=0;execution.step=Step::On;break;
    case Step::On:{
        // Equipment the previous activity used by the same name is on. By
        // another name it is only believed to be, and power-on changes
        // nothing on a device that is.
        const auto& retained=execution.before_names;
        while(execution.cursor<execution.after_names.size()){
            const auto& name=execution.after_names[execution.cursor++];
            if(std::find(retained.begin(),retained.end(),name)!=retained.end())continue;
            owned(system::OwnedIntentKind::power,name,true);
            if(pause_after_step())return false;
        }
        execution.cursor=0;execution.step=Step::Announce;break;
    }
    case Step::Source:
        // The steps from here on repair whatever happened before them.
        if(!execution.source_started)path_stolen_=false;
        if(const auto source=target(execution.after.source);source&&source->port.octopus_id!=scoped_owner_){
            const auto sw=target(execution.after.switch_device);
            execution.step=sw&&sw->port.octopus_id==scoped_owner_?Step::Switch:Step::Audio;break;
        }
        if(!execution.source_started){
            execution.source_started=true;
            if(const auto source=target(execution.after.source)){
                system::OwnedIntent intent;intent.kind=system::OwnedIntentKind::source_input;intent.target=*source;intent.generation=owned_generation_;
                intent.display=target(execution.after.display);
                const auto result=owned_sender_(intent);
                if(!result.pending){execution.source_done=true;execution.source_present=result.source_present;}
            }else{execution.source_done=true;execution.source_present=false;}
        }
        if(!execution.source_done||transport_.activity_step_pending())return false;
        execution.step=execution.source_present&&!*execution.source_present?Step::Switch:Step::Audio;
        break;
    case Step::Switch:
        if(const auto sw=target(execution.after.switch_device);sw&&sw->port.octopus_id!=scoped_owner_){execution.step=Step::Audio;break;}
        if(!execution.switch_started){
            execution.switch_started=true;
            if(!execution.after.switch_device.empty())owned(system::OwnedIntentKind::switch_input,execution.after.switch_device,false,execution.after.switch_input);
            if(!transport_.activity_step_pending())execution.switch_done=true;
        }
        if(!execution.switch_done||transport_.activity_step_pending())return false;
        execution.step=Step::Audio;break;
    case Step::Announce:
        if(!execution.after.display.empty()){
            const auto display=target(execution.after.display);
            // Each display owner selects its own front input independently.
            // Do this before requesting the source, so its immediate reply
            // follows the final routing step.
            // The source owner must not claim an unselected display adapter.
            if(display&&display->port.octopus_id==scoped_owner_)active_source(execution.after.display);
        }
        execution.step=Step::Source;if(pause_after_step())return false;break;
    case Step::Audio:
        if(execution.path_only){execution.step=Step::Finish;break;}
        request_audio_status();
        execution.step=Step::Finish;if(pause_after_step())return false;break;
    case Step::ForceOwned:
        while(execution.cursor<execution.force_ports.size()){
            system::OwnedIntent intent;intent.kind=system::OwnedIntentKind::standby_wire;intent.target.port=execution.force_ports[execution.cursor++];intent.generation=owned_generation_;owned_sender_(intent);
            if(pause_after_step())return false;
        }
        execution.step=Step::Finish;break;
    case Step::Finish:
        activity_execution_.reset();return true;
    }
}

void ActivityHub::restore_path() {
    if(!activity_execution_&&path_stolen_&&selected_>=0){
        ActivityExecution execution;execution.after=current();execution.target=selected_;
        execution.path_only=true;execution.step=ActivityExecution::Step::Announce;
        activity_execution_=std::move(execution);
    }
    if(restoring_path())select_activity(selected_);
}

void ActivityHub::request_audio_status() {
    const auto recipient=key_name(0x41);
    if(const auto audio=target(recipient);!audio||audio->port.octopus_id!=scoped_owner_)return;
    owned(system::OwnedIntentKind::query_audio,recipient);
}

bool ActivityHub::standby(ActionReady ready) {
    if(activity_execution_&&activity_execution_->target!=-1)return false;
    if (selected_ < 0 && !activity_execution_) {
        ActivityExecution execution;execution.target=-1;execution.step=ActivityExecution::Step::ForceOwned;execution.waiting_tx=true;
        for(const auto& selector:scoped_selectors_)if(selector.target.port.octopus_id==scoped_owner_)for(const auto side:{system::Side::front,system::Side::back}){auto port=selector.target.port;port.side=side;if(std::find(execution.force_ports.begin(),execution.force_ports.end(),port)==execution.force_ports.end())execution.force_ports.push_back(port);}
        for(auto port:scoped_owner_ports_)for(const auto side:{system::Side::front,system::Side::back}){port.side=side;if(std::find(execution.force_ports.begin(),execution.force_ports.end(),port)==execution.force_ports.end())execution.force_ports.push_back(port);}
        if(next_owned_generation_){owned_generation_=*next_owned_generation_;next_owned_generation_.reset();}
        activity_execution_=std::move(execution);if(ready)ready();
    }
    return select_activity(-1,std::move(ready));
}

std::string ActivityHub::key_name(uint8_t key)const{
    const auto activity=current();return Hub::audio_key(key)?Hub::audio_recipient(activity.audio,activity.display):activity.source;
}

std::optional<system::QualifiedDeviceName> ActivityHub::key_target(uint8_t key)const{
    return target(key_name(key));
}

bool ActivityHub::press_key(uint8_t key,bool repeat){
    if(key==0x40)return standby();
    const auto recipient=key_target(key);if(!recipient)return false;
    system::OwnedIntent intent;intent.kind=system::OwnedIntentKind::key_edges;intent.generation=owned_generation_;
    intent.target.port=recipient->port;intent.edges[0]={key,true};intent.edge_count=repeat?1:2;
    if(!repeat)intent.edges[1]={key,false};
    return bool(owned_sender_(intent));
}
bool ActivityHub::release_key(uint8_t raw){
    system::OwnedIntent intent;intent.kind=system::OwnedIntentKind::key_edges;intent.generation=owned_generation_;
    if(const auto recipient=key_target(raw))intent.target.port=recipient->port;
    else if(scoped_default_port_)intent.target.port=*scoped_default_port_;
    intent.edges[0]={raw,false};intent.edge_count=1;
    return bool(owned_sender_(intent));
}
}
