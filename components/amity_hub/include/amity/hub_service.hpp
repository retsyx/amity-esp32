// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "amity/hub.hpp"
#include "amity/system/execution.hpp"
#include "cec/board_profile.hpp"
#include "esp_err.h"
#include <array>
#include <functional>
#include <memory>
namespace amity {
struct AdapterRuntimeState {
    uint8_t tentacle_id=0;bool configured=false;std::optional<uint16_t> observed_front_physical,effective_front_physical;
};
struct AdapterAddressChange { uint8_t tentacle_id=0;uint16_t default_physical=0x1000; };
// One owner task advances every original per-adapter discovery/key executor.
class HubService {
public:
    HubService();~HubService();
    esp_err_t start(const cec::BoardProfile&,const std::array<uint16_t,amity::max_tentacles>&);
    std::vector<AdapterRuntimeState> adapter_runtime_snapshot()const;
    esp_err_t commit_adapter_settings(system::BootId,std::vector<AdapterAddressChange>,uint64_t,std::function<esp_err_t()>);
    esp_err_t request_activity(int,uint32_t* accepted_selection=nullptr,std::optional<system::ActivityId> expected={});esp_err_t repair_activity();uint32_t activity_selection()const;int activity_target()const;
    bool press_key(uint8_t,bool repeat=false);bool press_key_for_activity(uint8_t,uint32_t,bool repeat=false);
    uint32_t input_epoch()const;
    uint32_t activity_generation()const;bool release_key(uint8_t);bool standby();bool discover();
    // The published activity generation and the activity it targets, read together.
    struct ActivityState {uint32_t generation=0;int target=-1;};
    ActivityState activity_state()const;
    Snapshot snapshot()const;void on_change(std::function<void(const Snapshot&)>);
    PlaybackState playback_state()const;
    void on_configuration_applied(std::function<void()>);
    // User-selection/configuration setup only; the original long-Power repair
    // neither selects an activity nor arms its input release gate.
    bool activity_setup_in_progress()const;
    void set_system_identity(system::ConsortiumId,system::OctopusId);void set_boot_identity(system::BootId);
    // Where the adapters get this Amity's name for whoever asks on a CEC wire.
    // Set before start(). It is called on the owner task and may change then.
    void set_osd_name(std::function<std::string()>);
    void set_coordinator_authority(bool);esp_err_t transition_coordinator_authority(bool);
    esp_err_t retire_membership();esp_err_t begin_maintenance();void end_maintenance();bool maintenance_ready()const;
    using OwnedSender=ActivityHub::OwnedSender;
    esp_err_t configure_scoped(std::vector<Activity>,std::vector<system::ScopedSelector>,OwnedSender,
        system::OctopusId controller,uint64_t config_revision,std::function<esp_err_t()> commit={},uint64_t presentation_revision=1,std::vector<system::OctopusId> owners={},std::function<bool(const Snapshot&)> can_commit={});
    system::AdmissionResult submit_owned(const system::OwnedIntent&,const system::OwnedAuthorization&,uint32_t timeout_ms=1000);
    system::AdmissionResult submit_key_edges(const std::array<system::KeyEdge,2>&,uint8_t count,uint64_t activity_generation,
        system::LinkId,uint64_t deadline_ms,uint32_t timeout_ms=1000);
    // A member binds its main's authenticated boot and configuration revision.
    // Another boot of the same main leaves no activity current, as the main
    // has after it boots.
    esp_err_t bind_owned_controller(system::OctopusId,uint64_t config_revision,system::BootId controller_boot);
    void set_owned_authorizer(std::function<bool(const system::OwnedAuthorization&)>);
    void set_owned_observer(std::function<void(const system::OwnedAdapterSnapshot&)>);
    bool update_owned_snapshot(system::OwnedAdapterSnapshot);
    void forget_owned_snapshots(system::OctopusId);
    bool refresh_owned_context(system::OctopusId,uint64_t expected_revision,std::function<void(system::OwnedContextResult)> completed={});
    std::vector<system::OwnedAdapterSnapshot> owned_snapshots()const;
    bool fence_owned(system::OctopusId controller,system::LinkId link);
    bool discover_owned(system::OctopusId owner,uint8_t adapter);
    uint64_t executing_configuration_revision()const;
private:
    esp_err_t request_activity(int,bool notify_selection,uint32_t* accepted_selection,std::optional<system::ActivityId> expected={});struct Adapter;struct Impl;std::unique_ptr<Impl> impl_;
};
}
