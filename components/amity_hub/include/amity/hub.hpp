/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
#include "cec/engine.hpp"
#include "amity/system/owned_intent.hpp"
#include "amity/system/execution.hpp"
#include <functional>
#include <cstdint>
#include <string>
#include <vector>

namespace amity {
enum class BusSide : uint8_t { Front, Back };
struct Activity {
    std::string name, display, source, audio, switch_device;
    uint8_t switch_input = 0;
    system::ActivityId activity_id{};
    bool operator==(const Activity& other)const{return name==other.name&&display==other.display&&source==other.source&&audio==other.audio&&switch_device==other.switch_device&&switch_input==other.switch_input&&activity_id==other.activity_id;}
};
struct Device {
    std::string name;
    BusSide bus = BusSide::Back;
    uint8_t address = 15;
    uint16_t physical_address = 0xffff;
    uint8_t type = 0xff;
    uint32_t vendor_id = 0;
    // The original owner-local cache has a name for this appliance.
    bool resolved = false;
    bool operator==(const Device& other)const{return name==other.name&&bus==other.bus&&address==other.address&&physical_address==other.physical_address&&type==other.type&&vendor_id==other.vendor_id&&resolved==other.resolved;}
};
struct Snapshot {
    uint64_t applied_config_revision=0,applied_presentation_revision=0;
    uint32_t processed_activity_selection=0;
    std::vector<Activity> activities;
    std::vector<Device> devices;
    int current_activity = -1;
    uint32_t activity_generation = 0;
    std::string activity_error;
    uint32_t discovery_generation = 0;
    bool ready = false;
    bool discovering = false;
    bool activity_settling = false;
    bool audio_status_known = false;
    bool muted = false;
    uint8_t volume = 127; // CEC 0..100, 127 means unknown/unsupported.
    uint32_t tx_errors = 0, rx_dropped = 0;
};
// Playback consumers do not need copies of the activity list or device cache.
struct PlaybackState {
    uint64_t applied_config_revision=0,applied_presentation_revision=0;
    int current_activity=-1;
    system::ActivityId activity_id{};
    bool audio_status_known=false,muted=false;
    uint8_t volume=127;
};
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool send(BusSide side, uint8_t destination, const uint8_t *data, size_t size) = 0;
    // This Amity's current hostname. A CEC name has room for its start.
    virtual std::string osd_name() const { return "amity"; }
    // A failed recipient lookup must not enumerate the other isolated wire.
    virtual bool request_scan(BusSide) { return false; }
    virtual bool activity_step_pending() const { return false; }
    // Fence queued wire work before an endpoint can identify another appliance.
    virtual void invalidate_binding(BusSide, uint8_t) {}
    // Something else took over a wire on the current activity's path. The
    // activity is repaired on every Amity, as by a long press of Power.
    virtual void path_stolen() {}
    // This Amity decides which activity is current. Any other one may still
    // have to learn of a new one.
    virtual bool decides_activity() const { return true; }
    // It is connected to the one that decides.
    virtual bool follows_main() const { return false; }
    // Another adapter of this Amity has this address and HDMI input.
    virtual bool own_adapter(uint8_t, uint16_t) const { return false; }
    // The activity knows this equipment through another adapter, and it is on
    // this side's wire as well.
    virtual bool hears(system::EquipmentRole, BusSide) const { return false; }
    // Another adapter of this Amity knows the current source at this HDMI input.
    virtual bool knows_source_at(uint16_t) const { return false; }
    // The HDMI input of this equipment as its own Amity reported it, or 0xffff.
    virtual uint16_t reported_at(const system::QualifiedDeviceName&) const { return 0xffff; }
};
// One adapter's device resolver and CEC translation, called by its owner task.
class Hub {
public:
    explicit Hub(Transport &transport) : transport_(transport) {}
    bool execute_owned(const system::OwnedIntent&);
    static bool source_input_announcement(const system::OwnedIntent&);
    bool source_input_announcement_here(const system::OwnedIntent&) const;
    bool announce_owned_input();
    void set_addresses(uint8_t front, uint8_t back, uint16_t physical = 0x1000);
    void announce(BusSide side);
    static bool audio_key(uint8_t key);
    // An omitted audio selection uses the display; a missing selected device does not.
    static const std::string& audio_recipient(const std::string& audio,const std::string& display){
        return audio.empty()?display:audio;
    }
    using Recipient=std::optional<system::QualifiedDeviceName>;
    static const Recipient& audio_recipient(const Recipient& audio,const Recipient& display){
        return audio?audio:display;
    }
    // By EquipmentRole.
    static std::array<const Recipient*,system::equipment_roles> equipment(const system::OwnedIntent& intent){
        return {&intent.source,&intent.audio,&intent.display,&intent.switch_device};
    }
    uint8_t translated_key(uint8_t key) const;
    bool transmit_key(const Device&,uint8_t mapped,bool audio);
    // The last playback press that transmit_key() submitted, and the result of
    // a press. `press` is what last_playback_press() was right after it.
    uint32_t last_playback_press()const{return playback_.last;}
    void press_completed(uint32_t press,uint8_t mapped,bool delivered);
    bool transmit_release(const Device&,bool audio);
    void key_released(bool audio);
    void owner_audio_held(bool held){owner_audio_held_=held;}
    void tick(uint64_t now_us);
    enum class ReceiveStep : uint8_t { Frame, Silence, Input, ForceBack, Done };
    uint8_t receive(BusSide side, const cec::Frame &frame, ReceiveStep step = ReceiveStep::Frame);
    ReceiveStep receive_step() const { return receive_step_; }
    bool answers_over(BusSide side);
    bool unanswered(BusSide side, cec::Frame &frame) const;
    // Learn a new peer and ask for its full identity. `reported` is the
    // introducing report (0x82, 0x84, 0x47 or 0x87; 0 for none). A known
    // peer's later announcement (0x82 or 0x84) asks again for an OSD name it
    // never supplied, the identity a lookup matches, and for a vendor ID, which
    // tells it from an Amity. Its Active Source also asks again for a device type
    // it never reported, which equipment choices need. A running scan asks by itself.
    void discovered(BusSide side, uint8_t address, uint8_t reported = 0);
    // Nobody acknowledged a poll of this address.
    void vacant(BusSide side, uint8_t address);
    void begin_discovery(uint8_t sides = 3);
    void determine_front_physical_address(uint16_t fallback);
    bool apply_default_front_physical_address(uint16_t fallback);
    std::optional<uint16_t> detected_front_physical_address() const { return detected_physical_; }
    void finish_discovery();
    // Retry the original operation when this opaque continuation is ready.
    // The resolver alone decides whether a missing recipient needs a scan.
    uint8_t pending_resolution() const { return pending_resolution_; }
    Device *find_device(const std::string &name, std::optional<BusSide> side = {});
    bool update_observation(system::OwnedAdapterSnapshot&)const;
    uint16_t front_physical_address()const{return physical_;}
    uint16_t source_input()const{return source_at_.physical;}
    void source_not_found(){source_missing_=true;}
    uint32_t activity_generation() const { return activity_generation_; }
private:
    BusSide lookup_side(const std::string &name) const;
    Device *discovery_device(BusSide side, uint8_t address);
    void resolve_device(BusSide side, uint8_t address, bool restore_route);
    void invalidate_endpoint(BusSide side, uint8_t address);
    Activity current() const;
    std::string key_name(uint8_t key) const;
    bool send(BusSide side, uint8_t dest, std::initializer_list<uint8_t> data);
    void send_vendor(BusSide side);
    bool power(const Device &device, bool on);
    void active_source();
    void identity(BusSide side, const cec::Frame &frame);
    bool select_source(const Device& source);
    bool from_source(BusSide side, bool amity, const std::string& name, uint16_t physical);
    bool passes_on(BusSide side, const std::string& name, uint16_t physical, uint64_t at) const;
    void source_is_at(BusSide side, uint16_t physical);
    void switch_is_at(BusSide side, uint16_t physical);
    void input_selected(BusSide side, uint16_t physical, uint64_t at, bool own = false);
    bool uses(system::EquipmentRole role, BusSide side, const std::string& name) const;
    std::string told_name(const Device& device) const;
    void source_thief(BusSide side, uint8_t address, uint64_t at);
    bool insists(BusSide side, bool added);
    bool ask_for(BusSide side, uint16_t physical);
    void ask_after_switch(BusSide side);
    bool leads_away(BusSide side, uint16_t physical) const;
    bool replaced(BusSide side, uint64_t at) const;
    void amity_selected(BusSide side, uint16_t physical, uint64_t at);
    void asked_by(BusSide side, uint8_t address);
    bool is_amity(const Device&) const;
    void told_vendor(BusSide side, uint8_t address, uint32_t vendor, bool answered = true);
    void address_reported(uint8_t from);
    uint8_t nearest_told() const;
    void choose_address(uint16_t fallback);
    bool apply_default();
    void address_changed();
    uint8_t resume_received();
    void request_audio_status();
    bool recipient_held(const Device&);
    bool finite_press(const Device&, const uint8_t*, size_t);
    Transport &transport_;
    uint64_t owned_generation_ = 1;
    std::optional<BusSide> owner_source_side_, owner_audio_side_;
    // The current source is reached through another Amity. This adapter
    // selects an input of the switch ahead of it, not of its own display.
    std::optional<system::QualifiedDeviceName> source_elsewhere_;
    bool selects_upstream_ = false;
    // The HDMI input that this adapter selected for the current source, or where
    // it last heard it. The activity's own lookup may have found no source.
    struct SourceAt { BusSide side = BusSide::Back; uint16_t physical = 0xffff; } source_at_;
    bool source_missing_ = false;
    // The HDMI input that another adapter last asked for on each side, how
    // often since this activity began, whether it is an Amity's or an added
    // one's, whether this adapter took the input back right then, and how often
    // in a row it did that. While it is unknown what the one at this address is,
    // the source that answered it waits, too.
    struct AskedFor {
        uint16_t physical = 0xffff; unsigned times = 0; bool amity = false, added = false, insisted = false; uint8_t taken_back = 0; uint64_t at = 0;
        uint8_t unknown = 15, answered = 15; uint64_t answered_at = 0;
    };
    std::array<AskedFor, 2> asked_for_;
    // When this adapter last told a switch its input on each side, and which
    // input another Amity last selected there.
    struct SwitchSet { uint64_t at = 0, wanted_at = 0; uint16_t wanted = 0xffff; };
    std::array<SwitchSet, 2> switch_set_;
    uint64_t activity_began_ = 0;
    // Whoever is asked to change its input, or for its vendor ID the second time,
    // answers within this time. An Amity can need more than 4 s of it while others
    // on the wire start and scan, and would pass for equipment after a shorter one.
    // The first wait for the vendor ID only leads to the second question.
    static constexpr uint64_t answer_time_us = 5000000, first_answer_time_us = 2000000;
    // The HDMI input that an adapter last selected for the activity on each side.
    // One that this adapter selected or announced, or that the source told it, is
    // its own. A request from elsewhere can still be for the last activity.
    struct SelectedInput { uint16_t physical = 0xffff; uint64_t at = 0; bool own = false; };
    std::array<SelectedInput, 2> selected_input_;
    // The current activity's equipment by EquipmentRole, and its side if the
    // activity knows it through this adapter.
    struct Equipment { std::string name; std::optional<BusSide> side; };
    std::array<Equipment, system::equipment_roles> equipment_;
    Activity context_;
    std::vector<Device> devices_;
    std::vector<Device> discovery_;
    bool discovering_ = false;
    uint8_t discovery_sides_ = 0;
    std::string restore_after_discovery_;
    uint8_t pending_resolution_ = 0;
    ReceiveStep receive_step_ = ReceiveStep::Frame;
    int selected_ = -1;
    uint32_t activity_generation_ = 0;
    uint8_t front_ = 15, back_ = 15;
    uint16_t physical_ = 0xffff;
    uint16_t told_in_scan_ = 0; // Source-side logical addresses, one bit each.
    // By side: the addresses that the running scan has reached or asked, one bit
    // each, and whether it has asked again for what was missing.
    uint16_t scanned_[2]{}; bool asked_twice_[2]{};
    std::optional<uint16_t> detected_physical_;
    // What the Display-side address rests on: no boot scan yet, the saved
    // default, what a device behind the adapter told since or while one ahead of
    // it was still unknown, or a choice that stands until restart or an explicit
    // save.
    enum class AddressBasis : uint8_t { Unscanned, Default, Reported, Chosen } address_basis_ = AddressBasis::Unscanned;
    uint8_t reporter_ = 15; // Who told a Reported address.
    uint16_t default_physical_ = 0xffff;
    // Whether the source is playing, by the presses that it received. While the
    // result of the last one is awaited, that one counts as received. Presses up
    // to `received` change nothing: a later one was received, or they were for the
    // source of an earlier activity.
    struct Playback { bool playing = false, submitted = false, awaited = false; uint32_t last = 0, received = 0; } playback_;
    bool owner_audio_held_ = false;
    bool audio_query_pending_ = false;
    uint64_t now_us_ = 0, audio_query_due_ = 0;
    // When each wire address was last asked for its OSD name, device type and
    // vendor ID.
    uint64_t name_requested_[2][15] = {}, type_requested_[2][15] = {}, vendor_requested_[2][15] = {};
    // What each wire address last told about itself. Unlike the device cache,
    // which a scan rebuilds and which holds one record per HDMI input, this
    // stands until a poll finds nobody there.
    // Its vendor ID tells an Amity from equipment, not its name, which either can
    // have. Until it answers, or could have, nothing treats it as equipment.
    struct Neighbor {
        enum class Kind : uint8_t { Unknown, Amity, Other } kind = Kind::Unknown;
        uint16_t physical_address = 0xffff;
        bool added = false; // An Amity other than the main.
        bool answered = false, asked_again = false; // For its vendor ID, or that it has none.
        uint64_t since = 0; // When this adapter began to wait for that, or 0.
        uint64_t announced = 0; // When it put itself on the display while it was Unknown, or 0.
    };
    Neighbor neighbors_[2][15];
    bool audio_status_known_ = false, muted_ = false;
    uint8_t volume_ = 127;
};
// The one activity sequence used by every Amity. It dispatches typed actions;
// each receiving adapter resolves the recipient and submits the CEC frame.
class ActivityHub {
public:
    explicit ActivityHub(Transport &transport) : transport_(transport) {}
    using ActionReady = std::function<void()>;
    // Saved edits retain the selected recipe and its execution state.
    bool configure_scoped(std::vector<Activity> activities);
    using OwnedSender = std::function<system::OwnedDispatchResult(const system::OwnedIntent&)>;
    // Dispatch may stamp the request synchronously. Retained work owns a copy.
    using OwnedDispatcher = std::function<system::OwnedDispatchResult(system::OwnedIntent&)>;
    void scoped_transport(std::vector<system::ScopedSelector>, OwnedDispatcher,
                          std::optional<system::CecPortRef> default_port = {},bool publish_context=true);
    void scoped_owner(system::OctopusId owner){scoped_owner_=owner;}
    void scoped_ports(std::vector<system::CecPortRef> ports){scoped_owner_ports_=std::move(ports);}
    int stage_activity(Activity,std::vector<system::ScopedSelector>,bool selected,uint64_t generation,bool reselect);
    void selection_generation(uint64_t generation){next_owned_generation_=generation;}
    // Other names for the next selection's equipment (OwnedIntent::aliases).
    void selection_aliases(std::vector<system::EquipmentAlias> aliases){next_aliases_=std::move(aliases);}
    uint64_t scoped_generation() const { return owned_generation_; }
    void owned_step_result(const system::OwnedIntent&,const system::AdmissionResult&);
    void scoped_audio_status(bool known, bool muted, uint8_t volume);
    bool select_activity(int index, ActionReady ready = {});
    bool press_key(uint8_t key, bool repeat = false);
    std::optional<system::QualifiedDeviceName> key_target(uint8_t key) const;
    bool release_key(uint8_t key);
    bool standby(ActionReady ready = {});
    bool activity_pending() const { return activity_execution_.has_value(); }
    // A newer selection takes the place of a start in progress, whose last step
    // may not have begun yet. What it still had to turn off is the newer one's
    // to decide, and what it had not turned on yet is not on.
    void stop_start(bool last_step_begun);
    void cancel_activity(){activity_execution_.reset();next_owned_generation_.reset();next_aliases_.clear();}
    // Nothing is current any more; the next selection starts from no activity.
    void clear_selection(){left_on_.clear();if(selected_>=0){selected_=-1;++activity_generation_;}}
    Snapshot snapshot() const;
    bool update_snapshot(Snapshot&)const;
    struct AudioStatus {bool known,muted;uint8_t volume;};
    AudioStatus audio_status()const{return {audio_status_known_,muted_,volume_};}
    int current_activity()const{return selected_;}
    size_t activity_count()const{return activities_.size();}
    uint32_t activity_generation() const { return activity_generation_; }
private:
    Activity current() const;
    std::string key_name(uint8_t key) const;
    void active_source(const std::string& display);
    void request_audio_status();
    std::optional<system::QualifiedDeviceName> target(const std::string&) const;
    bool owned(system::OwnedIntentKind, const std::string&, bool on = false, uint8_t value = 0);
    struct ActivityExecution;
    void choose_standby(ActivityExecution&, const std::vector<system::EquipmentAlias>& aliases);
    bool publish_owned_context(bool source_changed, const std::vector<system::EquipmentAlias>& aliases);
    Transport &transport_;
    std::vector<system::ScopedSelector> scoped_selectors_;
    OwnedDispatcher owned_sender_ = [](system::OwnedIntent&){return system::OwnedDispatchResult{};};
    std::optional<system::CecPortRef> scoped_default_port_;
    system::OctopusId scoped_owner_;
    std::optional<uint64_t> next_owned_generation_;
    std::vector<system::EquipmentAlias> next_aliases_;
    // This owner's equipment that is on because the current activity uses it
    // by another name. It is kept by full names: an edit or a member's next
    // selection replaces the saved ones.
    struct LeftOn { system::QualifiedDeviceName name, used_as; };
    std::vector<LeftOn> left_on_;
    std::vector<std::string> not_on_; // Of the current activity's, see stop_start().
    std::vector<system::CecPortRef> scoped_owner_ports_;
    uint64_t owned_generation_ = 1;
    std::vector<Activity> activities_;
    // Local variables survive lookup/TX completion. This is neither a second
    // activity plan nor an outgoing CEC frame queue.
    struct ActivityExecution {
        enum class Step { Release, Off, On, Source, Switch, Announce, Audio, ForceOwned, Finish };
        Activity before,after;std::vector<std::string> before_names,after_names;std::vector<system::QualifiedDeviceName> standby;std::vector<LeftOn> was_left_on;
        int target=-1;size_t cursor=0;Step step=Step::Off;bool repair=false,waiting_tx=false,source_started=false,source_done=false,switch_started=false,switch_done=false;
        std::optional<bool> source_present;system::AdmissionCode switch_result=system::AdmissionCode::accepted;std::vector<system::CecPortRef> force_ports;
    };
    std::optional<ActivityExecution> activity_execution_;
    int selected_ = -1;
    uint32_t activity_generation_ = 0;
    bool audio_status_known_ = false, muted_ = false;
    uint8_t volume_ = 127;
};
}
