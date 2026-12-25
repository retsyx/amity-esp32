/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "cec_hub_fixture.hpp"
static std::vector<amity::Activity> config() { return {{"Saved", "TV", "Source", "Audio", "", 0}}; }
static void finish_activity(amity::HubService& hub,int target,bool manual=false){
    const auto selection=hub.activity_selection();
    for(unsigned n=0;n<2000;++n){
        const auto state=hub.snapshot();
        if(state.current_activity==target&&state.processed_activity_selection==selection)return;
        if(manual)fixture_complete_all();
        run_idle(1);
    }
    assert(false&&"Sequential activity did not finish its original continuation");
}
int main() {
    { // An unstarted service must not persist a configuration it cannot run.
        LocalHubService hub; bool committed = false;
        assert(fixture_configure_with_commit(hub,config(), [&] { committed = true; return ESP_OK; }) == ESP_ERR_INVALID_STATE);
        assert(!committed);
    }
    { // Every producer counts toward capacity; full queue forbids the commit.
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        for (int i = 0; i < 32; ++i) assert(hub.release_key(0));
        bool committed = false;
        assert(fixture_configure_with_commit(hub,config(), [&] { committed = true; return ESP_OK; }) == ESP_ERR_NO_MEM);
        assert(!committed && !hub.standby());
        run_one_command();
        assert(hub.standby()); // Dequeue releases exactly one slot.
        assert(!hub.standby());
    }
    { // Storage failure leaves all queue slots and the old live config intact.
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        int commits = 0;
        assert(fixture_configure_with_commit(hub,config(), [&] { ++commits; return ESP_FAIL; }) == ESP_FAIL);
        assert(commits == 1 && hub.snapshot().activities.empty());
        for (int i = 0; i < 32; ++i) assert(hub.press_key(0));
        assert(hub.release_key(0)); // Emergency path consumes no queue slot.
        assert(!hub.press_key(0));
    }
    { // A competing producer cannot steal the slot while commit is running.
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        int commits = 0;
        assert(fixture_configure_with_commit(hub,config(), [&] {
            ++commits;
            bool competing_commit = false;
            assert(fixture_configure_with_commit(hub,config(), [&] { competing_commit = true; return ESP_OK; }) == ESP_ERR_TIMEOUT);
            assert(!competing_commit);
            for (int i = 0; i < 31; ++i) assert(hub.release_key(0));
            assert(!hub.press_key(0));
            return ESP_OK;
        }) == ESP_OK);
        assert(commits == 1 && !hub.standby()); // Committed config occupies reserved 32nd slot.
    }
    { // A committed config becomes live only through the ordinary owner task.
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure_with_commit(hub,config(), [] { return ESP_OK; }) == ESP_OK);
        assert(hub.snapshot().activities.empty());
        run_one_command();
        assert(hub.snapshot().activities.size() == 1);
        assert(hub.snapshot().activities[0].name == "Saved");
        for (int i = 0; i < 32; ++i) assert(hub.release_key(0));
        assert(!hub.press_key(0));
    }
    { // The activity that caused discovery must still power and route newly
      // found devices; executing it before scanning used to lose these sends.
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Late devices", "TV", "Source", "Source", "", 0}}));
        run_one_command(); fixture_finish_discovery(hub);
        assert(hub.snapshot().devices.empty());
        const auto discovered = hub.snapshot().discovery_generation;
        fixture_present = true; fixture_sent.clear(); fixture_time += 120000000;
        assert(fixture_select(hub,0)); run_one_command();
        fixture_finish_discovery(hub, discovered);
        // The original activity resolves its recipients in sequence: the
        // front lookup/command can finish before the back lookup even starts.
        finish_activity(hub,0);
        bool tv_on = false, source_on = false, route = false;
        for (const auto &sent : fixture_sent) {
            const auto &frame = sent.frame;
            tv_on |= sent.gpio == 1 && frame.size == 2 && frame.data[0] == 0x40 && frame.data[1] == 0x04;
            source_on |= sent.gpio == 2 && frame.size == 3 && frame.data[0] == 0x04 && frame.data[1] == 0x44 && frame.data[2] == 0x6d;
            route |= sent.gpio == 2 && frame.size == 4 && frame.data[0] == 0x0f && frame.data[1] == 0x86 && frame.data[2] == 0x10;
        }
        assert(tv_on && source_on && route);
        assert(hub.snapshot().current_activity == 0 && hub.snapshot().devices.size() == 2);
        fixture_present = false;
    }
    { // Release survives full admission, cancels stale repetitions, and does
      // not cancel a later key accepted once the first slot becomes free.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        assert(hub.press_key(1, true)); run_one_command();
        fixture_sent.clear();
        for (int i = 0; i < 32; ++i) assert(hub.press_key(1, true));
        assert(hub.release_key(1)); assert(!hub.press_key(2, true));
        run_one_command();
        assert(hub.press_key(2, true));
        for (int i = 0; i < 32; ++i) run_one_command();
        // Release lookup/cleanup uses the same bounded semantic IPC. Let that
        // continuation and the later fresh key run before checking the wire.
        run_idle(2);
        bool released = false, future_key = false, stale_key = false;
        for (const auto &sent : fixture_sent) {
            const auto &frame = sent.frame;
            if (sent.gpio != 2 || frame.data[0] != 0x04) continue;
            released |= frame.size == 2 && frame.data[1] == 0x45;
            stale_key |= frame.size == 3 && frame.data[1] == 0x44 && frame.data[2] == 1;
            future_key |= frame.size == 3 && frame.data[1] == 0x44 && frame.data[2] == 2;
        }
        assert(released && future_key && !stale_key);
        fixture_present = false;
    }
    { // A volume key may pass application admission while a switch is still
      // queued. The real hub worker must check its generation at execution.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        const std::vector<amity::Activity> activities{{"First", "TV", "Source", "Source", "", 0},
                                                     {"Second", "TV", "Source", "Source", "", 0}};
        assert(fixture_configure(hub,activities)); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        const auto first = hub.activity_generation();
        fixture_sent.clear();
        assert(fixture_select(hub,1));
        assert(hub.press_key_for_activity(0x41, first));
        run_one_command(); finish_activity(hub,1); // Transition-time down was never enqueued/registered.
        assert(hub.activity_generation() != first);
        for (const auto &sent : fixture_sent)
            assert(!(sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == 0x41));
        // Configuration replacement and returning to the original index also
        // invalidate the old generation; a new adjustment remains usable.
        auto changed = activities; changed[0].switch_input = 1;
        assert(fixture_configure(hub,changed)); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        assert(hub.activity_generation() != first);
        fixture_sent.clear();
        assert(hub.press_key_for_activity(0x41, first));
        assert(hub.press_key_for_activity(0x42, hub.activity_generation()));
        run_one_command(); run_one_command();
        bool down = false;
        for (const auto &sent : fixture_sent) {
            assert(!(sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == 0x41));
            down |= sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == 0x42;
        }
        assert(down);
        fixture_present = false;
    }
    { // A held Siri press is also generation-bound: admission during a queued
      // activity transition cannot begin a held stream on its new source.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"First", "TV", "Source", "Source", "", 0},
                              {"Second", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        const auto first = hub.activity_generation();
        fixture_sent.clear(); fixture_completed.clear();
        assert(fixture_select(hub,1));
        assert(hub.press_key_for_activity(0x01, first, true));
        run_one_command(); finish_activity(hub,1); // No pressed state/IPC exists for the ignored down.
        for (const auto &sent : fixture_sent)
            assert(!(sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == 0x01));
        // A current generation retains normal held repeats and reliable release.
        fixture_sent.clear(); fixture_completed.clear();
        fixture_async_autocomplete = false;
        assert(hub.press_key_for_activity(0x02, hub.activity_generation(), true)); run_one_command();
        for (unsigned n = 0; n < 2; ++n) { assert(fixture_complete_next()); run_idle(1); }
        assert(fixture_complete_next()); assert(hub.release_key(0x02)); run_one_command(); run_idle(2);
        fixture_async_autocomplete = true;
        assert(fixture_completed.size() == 3);
        std::vector<uint8_t> keys;
        for (const auto &sent : fixture_sent) {
            const auto &f = sent.frame;
            if (sent.gpio == 2 && f.data[0] == 0x04 && (f.data[1] == 0x44 || f.data[1] == 0x45)) {
                keys.push_back(f.data[1]); if (f.data[1] == 0x44) assert(f.data[2] == 0x02);
            }
        }
        assert((keys == std::vector<uint8_t>{0x44, 0x44, 0x44, 0x45}));
        // Failed admission must not start or retain a held key.
        fixture_sent.clear(); fixture_completed.clear();
        for (int i = 0; i < 32; ++i) assert(hub.release_key(0));
        assert(!hub.press_key_for_activity(0x03, hub.activity_generation(), true));
        for (int i = 0; i < 32; ++i) run_one_command();
        run_idle(3);
        assert(fixture_completed.empty());
        for (const auto &sent : fixture_sent)
            assert(!(sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == 0x03));
        fixture_present = false;
    }
    { // Each key repeats only after its own outstanding transmission completes.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_sent.clear(); fixture_completed.clear(); fixture_async_autocomplete = false;
        assert(hub.press_key(0x41, true)); run_one_command(); run_idle(3);
        assert(fixture_completed.empty() && fixture_pending.size() == 1);
        for (unsigned n = 0; n < 3; ++n) {
            assert(fixture_complete_next()); run_idle(1);
            assert(fixture_completed.size() == n + 1 && fixture_pending.size() == 1);
        }
        assert(fixture_complete_next()); assert(hub.release_key(0x41)); run_one_command(); run_idle(2);
        assert(fixture_completed.size() == 4 && fixture_pending.size() == 1);
        assert(fixture_pending.front().frame.size == 2 && fixture_pending.front().frame.data[1] == 0x45);
        assert(fixture_complete_next());run_idle(2);
        assert(fixture_completed.size() == 5 && fixture_pending.empty());
        std::vector<uint8_t> keys;
        for (const auto &sent : fixture_sent) {
            const auto &f = sent.frame;
            if (sent.gpio == 2 && f.data[0] == 0x04 && (f.data[1] == 0x44 || f.data[1] == 0x45)) {
                keys.push_back(f.data[1]); if (f.data[1] == 0x44) assert(f.data[2] == 0x41);
            }
        }
        assert((keys == std::vector<uint8_t>{0x44, 0x44, 0x44, 0x44, 0x45}));
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // Terminal failures end only that held key and retain one final cleanup.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0); fixture_async_autocomplete = false;
        auto count = [&](uint8_t opcode) {
            return std::count_if(fixture_sent.begin(), fixture_sent.end(), [&](const auto &sent) {
                return sent.frame.size > 1 && sent.frame.data[1] == opcode;
            });
        };
        for (const auto failure : {cec::TxResult::Nack, cec::TxResult::ArbitrationLost, cec::TxResult::LineError, cec::TxResult::Timeout}) {
            fixture_sent.clear(); assert(hub.press_key(0x41, true)); run_one_command();
            assert(count(0x44) == 1 && count(0x45) == 0);
            assert(fixture_complete_next(failure)); run_idle(3);
            assert(count(0x44) == 1 && count(0x45) == 1);
            assert(hub.press_key(0x41, true)); run_one_command(); run_idle(2);
            assert(count(0x44) == 1 && count(0x45) == 1);
            assert(hub.release_key(0x41)); run_one_command();
            assert(count(0x44) == 1 && count(0x45) == 1);
            assert(fixture_pending.size()==1&&fixture_pending.front().frame.data[1]==0x45);
            assert(fixture_complete_next());run_idle(1);
            assert(fixture_pending.empty()&&count(0x44)==1&&count(0x45)==1);
        }
        fixture_sent.clear(); assert(hub.press_key(0x41, true)); run_one_command();
        assert(fixture_complete_next(cec::TxResult::Success)); run_idle(1);
        assert(fixture_complete_next(cec::TxResult::Nack)); run_idle(2);
        assert(count(0x44) == 2 && count(0x45) == 1);
        assert(hub.release_key(0x41)); run_one_command();
        assert(fixture_pending.size()==1&&fixture_pending.front().frame.data[1]==0x45);
        assert(fixture_complete_next());run_idle(1);
        fixture_sent.clear(); assert(hub.press_key(0x41, true)); run_one_command();
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(count(0x44) == 1 && count(0x45) == 0); // Repeated down does not create another operation.
        const auto before_scan = hub.snapshot().discovery_generation;
        assert(hub.discover()); assert(hub.discover()); run_one_command(); run_one_command();
        assert(count(0x44) == 1); // Other commands execute with that press still pending.
        assert(fixture_complete_next(cec::TxResult::Success, 2)); run_idle(1);
        assert(count(0x44) == 2); // A current cached lookup still permits the next press.
        assert(hub.release_key(0x41)); run_one_command();
        fixture_async_autocomplete=true;fixture_complete_all();fixture_finish_discovery(hub,before_scan);run_idle(2);
        assert(count(0x44) == 2 && count(0x45) == 1);
        for (const auto &sent : fixture_sent) if (sent.frame.size > 1 && (sent.frame.data[1] == 0x44 || sent.frame.data[1] == 0x45)) {
            assert(sent.attempts == (sent.frame.data[1] == 0x44 ? 1u : 3u));
            assert(sent.timeout_ms == 0);
        }
        fixture_present = false;
    }
    { // Key up stops future continuation; a repeat already admitted to CEC
      // finishes and receives one final release in FIFO order.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_sent.clear(); fixture_completed.clear(); fixture_async_autocomplete = false;
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(fixture_complete_next()); run_idle(1);
        assert(fixture_pending.size() == 1 && fixture_completed.size() == 1);
        assert(hub.release_key(0x41)); run_one_command();
        assert(fixture_complete_next()); run_idle(3);
        assert(fixture_completed.size() == 2 && fixture_pending.size() == 1);
        assert(fixture_pending.front().frame.size==2&&fixture_pending.front().frame.data[1]==0x45);
        assert(fixture_complete_next());run_idle(1);
        assert(fixture_completed.size()==3&&fixture_pending.empty());
        assert(std::count_if(fixture_sent.begin(), fixture_sent.end(), [](const auto &sent) {
            return sent.frame.size == 2 && sent.frame.data[1] == 0x45;
        }) == 1);
        // Release before owner execution still preserves a short tap.
        fixture_sent.clear(); fixture_completed.clear();
        assert(hub.press_key(0x42, true)); assert(hub.release_key(0x42));
        run_one_command(); run_one_command(); assert(fixture_complete_next()); run_idle(2);
        std::vector<uint8_t> sequence;
        for (const auto &sent : fixture_sent) if (sent.frame.size > 1 && (sent.frame.data[1] == 0x44 || sent.frame.data[1] == 0x45))
            sequence.push_back(sent.frame.data[1]);
        assert((sequence == std::vector<uint8_t>{0x44, 0x45}));
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // Every caller supplies one UCP attempt, including power-on commands and
      // switch selection. Releases use the same 16-slot FIFO.
        fixture_present=true;LocalHubService hub;assert(fixture_start(hub,1,2)==ESP_OK);
        assert(fixture_configure(hub,{{"Switch","TV","","Source","Source",2}}));run_one_command(); fixture_finish_discovery(hub);
        fixture_sent.clear();assert(fixture_select(hub,0));run_one_command();finish_activity(hub,0);assert(hub.standby());run_one_command();
        bool power=false,input=false;
        for(const auto& sent:fixture_sent)if(sent.frame.size>1){
            if(sent.frame.data[1]==0x44){assert(sent.attempts==1);power|=sent.frame.data[2]==0x6d;input|=sent.frame.size==4&&sent.frame.data[2]==0x69&&sent.frame.data[3]==2;}
            if(sent.frame.data[1]==0x45)assert(sent.attempts==3&&sent.timeout_ms==0);
        }
        assert(power&&input);fixture_present=false;
    }
    { // With 16 ordinary frames already buffered in the driver, denied
      // finite UCPs cannot emit an unpaired release.
        fixture_present=true;LocalHubService hub;assert(fixture_start(hub,1,2)==ESP_OK);
        assert(fixture_configure(hub,{{"Switch","TV","","Source","Source",2}}));run_one_command(); fixture_finish_discovery(hub);
        unsigned occupied=16,presses=0,releases=0;
        fixture_admission=[&](int,const cec::Frame& frame){if(frame.size>1&&frame.data[1]==0x44){++presses;return false;}if(frame.size>1&&frame.data[1]==0x45){++releases;return occupied++<16;}return true;};
        assert(fixture_select(hub,0));run_one_command();finish_activity(hub,0);assert(presses>=2&&releases==0&&occupied==16);
        fixture_admission={};fixture_present=false;
    }
    { // A finite key uses the last free slot for its press; a full-FIFO
      // release is dropped rather than rejecting or replaying the press.
        fixture_present=true;LocalHubService hub;assert(fixture_start(hub,1,2)==ESP_OK);
        assert(fixture_configure(hub,{{"Watch","TV","Source","Source","",0}}));run_one_command();fixture_finish_discovery(hub);assert(fixture_select(hub,0));run_one_command();finish_activity(hub,0);
        fixture_sent.clear();
        unsigned occupied=15,presses=0,releases=0;
        fixture_admission=[&](int,const cec::Frame& frame){
            if(frame.size>1&&frame.data[1]==0x44){++presses;if(occupied==16)return false;++occupied;}
            if(frame.size>1&&frame.data[1]==0x45){++releases;return occupied<16;}
            return true;
        };
        assert(hub.press_key(0x41));run_one_command();assert(presses==1&&releases==1&&occupied==16);
        assert(hub.press_key(0x41));run_one_command();assert(presses==2&&releases==1);
        fixture_admission={};run_idle(5);assert(presses==2&&releases==1);
        assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& sent){return sent.frame.size>1&&sent.frame.data[1]==0x44;})==2);
        assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& sent){return sent.frame.size>1&&sent.frame.data[1]==0x45;})==1);
        fixture_present=false;
    }
    { // A full 16-slot FIFO consumes final release; the owner retains no TX
      // retry and later up cannot regenerate the dropped release.
        fixture_present=true;LocalHubService hub;assert(fixture_start(hub,1,2)==ESP_OK);
        assert(fixture_configure(hub,{{"Watch","TV","Source","Source","",0}}));run_one_command(); fixture_finish_discovery(hub);assert(fixture_select(hub,0));run_one_command();finish_activity(hub,0);
        assert(hub.press_key(0x41,true));run_one_command();fixture_sent.clear();
        fixture_send=[](int,const cec::Frame& frame){return frame.size<2||frame.data[1]!=0x45;};
        assert(hub.release_key(0x41));run_one_command();run_idle(5);
        auto releases=[&]{return std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& sent){return sent.frame.size>1&&sent.frame.data[1]==0x45;});};
        assert(releases()==1);fixture_send={};run_idle(5);assert(releases()==1);
        assert(hub.release_key(0x41));run_one_command();run_idle(2);assert(releases()==1);
        fixture_present=false;
    }
    { // The end of a hold asks for the volume once, also if its release was dropped.
        fixture_present=true;
        for(const bool dropped:{false,true}){
            LocalHubService hub;assert(fixture_start(hub,1,2)==ESP_OK);
            assert(fixture_configure(hub,{{"Watch","TV","Source","Source","",0}}));run_one_command();fixture_finish_discovery(hub);assert(fixture_select(hub,0));run_one_command();finish_activity(hub,0);run_idle(20);
            const auto wait_ms=[](int ms){for(;ms>0;ms-=10){fixture_time+=10000;run_idle(1);}};
            const auto count=[](uint8_t opcode){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& sent){return sent.frame.size==2&&sent.frame.data[1]==opcode;});};
            fixture_tick=0;for(const uint8_t key:{0x41,0x42}){assert(hub.press_key(key,true));run_one_command();}
            fixture_sent.clear();fixture_admission=[&](int,const cec::Frame& frame){return !dropped||frame.size!=2||frame.data[1]!=0x45;};
            assert(hub.release_key(0x41));run_one_command();wait_ms(1000);assert(!count(0x45)&&!count(0x71)); // The other button is still down.
            assert(hub.release_key(0x42));run_one_command();wait_ms(450);assert(count(0x45)==1&&!count(0x71));
            fixture_admission={};wait_ms(100);assert(count(0x71)==1);wait_ms(2000);assert(count(0x71)==1&&count(0x45)==1);
            fixture_tick=100000;
        }
        fixture_present=false;
    }
    { // Releasing during the initial pending attempt preserves one tap.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_sent.clear(); fixture_completed.clear(); fixture_async_autocomplete = false;
        assert(hub.press_key(1, true)); run_one_command();
        assert(hub.release_key(1)); run_one_command();
        assert(fixture_complete_next()); run_idle(3);
        assert(fixture_completed.size() == 1 && fixture_pending.size() == 1);
        assert(fixture_pending.front().frame.size==2&&fixture_pending.front().frame.data[1]==0x45);
        assert(fixture_complete_next());run_idle(1);
        assert(fixture_completed.size()==2&&fixture_pending.empty());
        bool released = false;
        for (const auto &sent : fixture_sent) released |= sent.frame.size == 2 && sent.frame.data[1] == 0x45;
        assert(released);
        fixture_completed.clear(); assert(hub.press_key(2, true)); assert(hub.release_key(2));
        run_one_command(); run_one_command(); assert(fixture_complete_next()); run_idle(3);
        assert(fixture_completed.size() == 1 && fixture_pending.size() == 1);
        assert(fixture_pending.front().frame.size==2&&fixture_pending.front().frame.data[1]==0x45);
        assert(fixture_complete_next());run_idle(1);
        assert(fixture_completed.size()==2&&fixture_pending.empty());
        // Ordinary one-shot commands never turn into a held stream.
        fixture_completed.clear(); assert(hub.press_key(0x42)); run_one_command(); run_idle(3);
        assert(fixture_completed.empty()&&fixture_pending.size()==2);
        assert(fixture_pending[0].frame.size==3&&fixture_pending[0].frame.data[1]==0x44&&fixture_pending[0].frame.data[2]==0x42);
        assert(fixture_pending[1].frame.size==2&&fixture_pending[1].frame.data[1]==0x45);
        fixture_complete_all();run_idle(3);
        assert(fixture_pending.empty()&&fixture_completed.size()==2);
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // Accepting an activity switch fences a queued old user press before
      // the owner advances initialization; its completion cannot revive a hold.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"First", "TV", "Source", "Source", "", 0},
                              {"Second", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_completed.clear(); fixture_async_autocomplete = false;
        assert(hub.press_key(0x42, true)); run_one_command();
        assert(fixture_completed.empty() && fixture_pending.size() == 1);
        const auto old_press=fixture_pending.front().fence;
        assert(fixture_select(hub,1));assert(!cec::current_fence(old_press));run_one_command();
        assert(hub.snapshot().current_activity == 0 && fixture_completed.empty());
        assert(fixture_complete_next()); run_idle(3);
        finish_activity(hub,1,true);
        assert(std::none_of(fixture_completed.begin(),fixture_completed.end(),[](const auto& frame){return frame.size==3&&frame.data[1]==0x44&&frame.data[2]==0x42;}));
        assert(fixture_pending.empty());
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // Matching releases and power commands survive activity changes but
      // cannot reach a replacement appliance at the same LA.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"First", "TV", "Source", "Source", "", 0},
                              {"Second", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        fixture_guarded.clear();
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        cec::ExecutionFence power_fence;
        bool found_power = false;
        for (const auto &work : fixture_guarded) if (work.gpio == 2 && work.frame.size == 3 && work.frame.data[1] == 0x44 && work.frame.data[2] == 0x6d) {
            power_fence = work.fence; found_power = true;
        }
        assert(found_power && cec::current_fence(power_fence));
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(hub.release_key(0x41)); run_one_command();
        cec::ExecutionFence release_fence;
        bool found_release = false;
        for (const auto &work : fixture_guarded) if (work.gpio == 2 && work.frame.size == 2 && work.frame.data[1] == 0x45) {
            release_fence = work.fence; found_release = true;
        }
        assert(found_release && cec::current_fence(release_fence));
        assert(fixture_select(hub,1));
        assert(cec::current_fence(power_fence)); // Already admitted work remains in FIFO order.
        assert(cec::current_fence(release_fence)); // It can still finish from the Bus FIFO.
        run_one_command();
        cec::Frame replacement{{0x4f, 0x84, 0x20, 0, 4}, 5};
        fixture_incoming.push_back({2, replacement}); run_idle(1);
        // Original main reroutes a changed PA without cancelling admitted
        // work for the same appliance. Replacing its OSD identity fences it.
        assert(cec::current_fence(release_fence));
        fixture_incoming.push_back({2, cec::Frame{{static_cast<uint8_t>(0x40|fixture_adapter(hub).back_address),0x47,'O','t','h','e','r'},7}});run_idle(1);
        assert(!cec::current_fence(power_fence));
        assert(!cec::current_fence(release_fence));
        fixture_guarded.clear(); fixture_present = false;
    }
    { // A native PA update may invalidate compiled work while an explicit
      // activity request is still waiting to be compiled by the owner.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"First", "TV", "Source", "Source", "", 0},
                              {"Second", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        assert(fixture_select(hub,1));
        fixture_incoming.push_back({2, cec::Frame{{0x4f, 0x84, 0x20, 0, 4}, 5}});
        run_one_command(); finish_activity(hub,1);
        assert(hub.snapshot().current_activity == 1 && hub.snapshot().activity_error.empty());
        fixture_present = false;
    }
    { // The later of two activity selections takes the place of the earlier one's start.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"First", "TV", "Source", "Source", "", 0},
                              {"Second", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        fixture_async_autocomplete = false;
        assert(fixture_select(hub,0));
        assert(fixture_select(hub,1)); const auto second = hub.activity_selection();
        run_one_command(); run_one_command();
        // The second does not wait for the first to finish.
        assert(hub.snapshot().current_activity == 1 && hub.activity_setup_in_progress() && hub.snapshot().activity_error.empty());
        finish_activity(hub, 1, true);
        assert(hub.snapshot().current_activity == 1 && hub.snapshot().activity_error.empty() && hub.snapshot().processed_activity_selection == second);
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // A presence poll that keeps failing supplies no device evidence; an explicit
      // later scan can resolve it without delaying unaffected devices.
        fixture_present = true;
        unsigned tv_polls = 0;
        fixture_transmit = [&](int gpio, const cec::Frame &f) {
            if (gpio == 1 && f.size == 1 && f.destination() == 0 && ++tv_polls <= 6)
                return cec::TxResult::LineError;
            return f.destination() == (gpio == 1 ? 0 : 4) ? cec::TxResult::Success : cec::TxResult::Nack;
        };
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(tv_polls == 6 && hub.snapshot().devices.size() == 1);
        const auto scan = hub.snapshot().discovery_generation;
        assert(hub.discover()); run_one_command(); fixture_finish_discovery(hub, scan);
        assert(tv_polls == 7 && hub.snapshot().devices.size() == 2);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        assert(hub.snapshot().current_activity == 0);
        fixture_transmit = {}; fixture_present = false;
    }
    { // Standalone-policy merge: a denied finite press cannot emit an unpaired release.
        fixture_present=true;LocalHubService hub;assert(fixture_start(hub,1,2)==ESP_OK);
        assert(fixture_configure(hub,{{"Switch","TV","","Source","Source",2}}));run_one_command();fixture_finish_discovery(hub);
        unsigned presses=0,releases=0;fixture_send=[&](int,const cec::Frame& frame){if(frame.size>1&&frame.data[1]==0x44){++presses;return false;}if(frame.size>1&&frame.data[1]==0x45)++releases;return true;};
        assert(fixture_select(hub,0));run_one_command();finish_activity(hub,0);assert(presses>=2&&releases==0);fixture_send={};fixture_present=false;
    }
    { // Independent key state and command admission continue while the wire
      // has not acknowledged an earlier press, even on the same CEC bus.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"First", "TV", "Source", "Source", "", 0},
                              {"Second", "TV", "Source", "Source", "", 0}})); run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_sent.clear(); fixture_completed.clear(); fixture_async_autocomplete = false;
        const auto presses = [&](uint8_t key) {
            return std::count_if(fixture_sent.begin(), fixture_sent.end(), [&](const auto &sent) {
                return sent.gpio == 2 && sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == key;
            });
        };
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(presses(0x41) == 1 && fixture_pending.size() == 1 && fixture_completed.empty());
        assert(hub.press_key(0x04, true)); run_one_command();
        assert(presses(0x04) == 1 && fixture_pending.size() == 2 && fixture_completed.empty());
        assert(hub.release_key(0x04)); run_one_command();
        assert(presses(0x41) == 1 && presses(0x04) == 1);
        // Volume Up is still held and gets its own continuation. Right's
        // eventual ACK does not recreate the key that was just released.
        assert(fixture_complete_next(cec::TxResult::Success)); run_idle(1);
        assert(presses(0x41) == 2 && presses(0x04) == 1);
        assert(fixture_complete_next(cec::TxResult::Success)); run_idle(1);
        assert(presses(0x41) == 2 && presses(0x04) == 1);
        const auto pending_before_switch = fixture_pending.size();
        const auto sent_before_switch = fixture_sent.size();
        assert(pending_before_switch > 0 && fixture_select(hub,1)); run_one_command();
        for(const auto& pending:fixture_pending)if(pending.frame.size==3&&pending.frame.data[1]==0x44)
            assert(!cec::current_fence(pending.fence));
        run_idle(1); // Resolve/admit cleanup without waiting for the old press ACK.
        assert(hub.snapshot().current_activity == 0 && fixture_sent.size() > sent_before_switch);
        for (const auto &sent : fixture_sent) assert(sent.timeout_ms == 0);
        finish_activity(hub,1,true);fixture_async_autocomplete = true; run_idle(2);
        assert(presses(0x41) == 2 && presses(0x04) == 1);
        fixture_present = false;
    }
    { // A button released during asynchronous device lookup becomes a finite
      // tap when discovery resolves it, rather than reviving a stale hold.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}}));
        run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        // Establish a valid selected route first. A later authoritative scan
        // can withdraw missing metadata without selecting unresolved equipment.
        fixture_present = false;
        const auto initial_scan = hub.snapshot().discovery_generation;
        assert(hub.discover()); run_one_command(); fixture_finish_discovery(hub, initial_scan);
        fixture_time += 120000000; fixture_present = true;
        const auto discovered = hub.snapshot().discovery_generation;
        fixture_sent.clear();
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(hub.release_key(0x41)); run_one_command();
        fixture_finish_discovery(hub, discovered); run_idle(5);
        unsigned presses = 0, releases = 0;
        for (const auto &sent : fixture_sent) {
            if (sent.frame.size == 3 && sent.frame.data[1] == 0x44 && sent.frame.data[2] == 0x41) ++presses;
            if (sent.frame.size == 2 && sent.frame.data[1] == 0x45) ++releases;
        }
        assert(presses == 1 && releases == 1);
        fixture_present = false;
    }
    { // Re-resolution can move a new hold to another appliance without
      // depending on an ended hold's pending completion for the same key.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}}));
        run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_sent.clear(); fixture_async_autocomplete = false;
        const auto is_volume = [](const cec::Frame& frame, uint8_t address) {
            return frame.size == 3 && frame.destination() == address && frame.data[1] == 0x44 && frame.data[2] == 0x41;
        };
        const auto volume_presses = [&](uint8_t address) {
            return std::count_if(fixture_sent.begin(), fixture_sent.end(), [&](const auto &sent) {
                return sent.gpio == 2 && is_volume(sent.frame, address);
            });
        };
        const auto volume_pending = [&](uint8_t address) {
            return std::count_if(fixture_pending.begin(), fixture_pending.end(), [&](const auto &pending) {
                return pending.gpio == 2 && is_volume(pending.frame, address);
            });
        };
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(volume_presses(4) == 1 && volume_pending(4) == 1);
        assert(hub.release_key(0x41)); run_one_command();
        // Keep the same activity. Real received OSD updates move the source's
        // name to another logical address on its qualified wire. Activity
        // transitions separately fence old user frames before initialization.
        const auto generation=hub.activity_generation();
        fixture_incoming.push_back({2,{{0x40,0x47,'F','o','r','m','e','r'},8}});
        fixture_incoming.push_back({2,{{0x80,0x47,'S','o','u','r','c','e'},8}});
        run_idle(2);
        assert(hub.snapshot().current_activity == 0&&hub.activity_generation()==generation);
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(volume_presses(8) == 1 && volume_pending(8) == 1 && volume_pending(4) == 1);

        // The ended hold's TX precedes the new one in this wire's FIFO. Its
        // failure neither credits nor ends the new hold, which repeats only
        // after its own TX completes.
        const auto complete_new_volume=[&](){
            const auto before=volume_presses(8);
            for(;;){
                const auto next=std::find_if(fixture_pending.begin(),fixture_pending.end(),[](const auto& tx){return tx.gpio==2;});
                assert(next!=fixture_pending.end());
                const bool volume=is_volume(next->frame,8);
                assert(fixture_complete_next(volume?cec::TxResult::Success:cec::TxResult::Nack,2));run_idle(1);
                if(volume)break;
                assert(volume_presses(8)==before&&volume_pending(8)==1);
            }
        };
        complete_new_volume();
        assert(volume_presses(8) == 2 && volume_pending(8) == 1 && volume_pending(4) == 0);
        complete_new_volume();
        assert(volume_presses(4) == 1 && volume_presses(8) == 3 && volume_pending(8) == 1);

        assert(hub.release_key(0x41)); run_one_command();
        fixture_complete_all();run_idle(2);
        if(!fixture_pending.empty()){
            assert(fixture_pending.size()==1&&fixture_pending.front().gpio==2&&fixture_pending.front().frame.destination()==8&&fixture_pending.front().frame.size==2&&fixture_pending.front().frame.data[1]==0x45);
            assert(fixture_complete_next());run_idle(1);
        }
        assert(fixture_pending.empty());
        assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.destination()==8&&tx.frame.size==2&&tx.frame.data[1]==0x45;})==1);
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // Command-queue overflow release remains keyed: ending Right through
      // the emergency path cannot cancel Volume Up or its pending completion.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}}));
        run_one_command(); fixture_finish_discovery(hub);
        assert(fixture_select(hub,0)); run_one_command(); finish_activity(hub,0);
        fixture_sent.clear(); fixture_async_autocomplete = false;
        const auto presses = [&](uint8_t key) {
            return std::count_if(fixture_sent.begin(), fixture_sent.end(), [&](const auto &sent) {
                return sent.gpio == 2 && sent.frame.size == 3 &&
                    sent.frame.data[1] == 0x44 && sent.frame.data[2] == key;
            });
        };
        assert(hub.press_key(0x41, true)); run_one_command();
        assert(hub.press_key(0x04, true)); run_one_command();
        assert(fixture_pending.size() == 2);
        for (unsigned n = 0; n < 32; ++n) assert(hub.press_key(0));
        assert(!hub.press_key(0));
        assert(hub.release_key(0x04)); // No command slot: use only Right's emergency epoch.
        assert(!hub.press_key(0)); // Fallback consumed no ordinary command slot.
        run_one_command();
        assert(presses(0x41) == 1 && presses(0x04) == 1);

        assert(fixture_complete_next(cec::TxResult::Success, 2)); run_one_command();
        assert(presses(0x41) == 2 && presses(0x04) == 1);
        assert(fixture_complete_next(cec::TxResult::Success, 2)); run_one_command();
        assert(presses(0x41) == 2 && presses(0x04) == 1); // Right's old ACK cannot repeat it.
        // Queued finite Select taps are now tracked transmissions too.
        // Finish those earlier wire entries without treating their ACKs as
        // Volume's completion or recreating Right after its emergency up.
        for(;;){
            const auto next=std::find_if(fixture_pending.begin(),fixture_pending.end(),[](const auto& tx){return tx.gpio==2;});
            assert(next!=fixture_pending.end());
            if(next->frame.size==3&&next->frame.data[1]==0x44&&next->frame.data[2]==0x41)break;
            assert(fixture_complete_next(cec::TxResult::Success,2));run_idle(1);
            assert(presses(0x41)==2&&presses(0x04)==1);
        }
        assert(fixture_complete_next(cec::TxResult::Success,2));run_idle(1);
        assert(presses(0x41)==3&&presses(0x04)==1);

        assert(hub.release_key(0x41)); run_idle(1); // Drain the benign queued commands and up.
        fixture_complete_all(); run_idle(2);
        assert(fixture_pending.empty());
        fixture_async_autocomplete = true; fixture_present = false;
    }
    { // Selection notifications include same-target activity requests and
      // standby, but not Power-long repairs or rejected requests/commits.
        fixture_present = true;
        LocalHubService hub; assert(fixture_start(hub,1,2) == ESP_OK);
        const auto initial = hub.activity_selection();
        assert(fixture_configure_with_commit(hub,config(), [] { return ESP_FAIL; }) == ESP_FAIL);
        assert(hub.activity_selection() == initial);
        assert(fixture_configure(hub,{{"Watch", "TV", "Source", "Source", "", 0}}));
        assert(hub.activity_selection() == initial); // Saving retains the current activity.
        run_one_command(); fixture_finish_discovery(hub);
        assert(hub.request_activity(0) == ESP_OK);
        const auto selected = hub.activity_selection();
        assert(selected == initial + 1);
        run_one_command(); finish_activity(hub,0);
        const auto activity = hub.activity_generation();
        assert(hub.request_activity(0) == ESP_OK);
        assert(hub.activity_selection() == selected + 1);
        run_one_command(); finish_activity(hub,0);
        assert(hub.activity_generation() == activity);
        const auto repaired = hub.activity_selection();
        assert(hub.repair_activity() == ESP_OK); run_one_command();
        assert(hub.activity_selection() == repaired);
        assert(hub.request_activity(7) == ESP_ERR_INVALID_ARG);
        assert(hub.activity_selection() == repaired);
        for (unsigned n = 0; n < 32; ++n) assert(hub.release_key(0));
        assert(hub.request_activity(0) == ESP_ERR_NO_MEM);
        assert(hub.activity_selection() == repaired);
        for (unsigned n = 0; n < 32; ++n) run_one_command();
        assert(hub.standby());
        assert(hub.activity_selection() == repaired + 1);
        run_one_command();
        fixture_present = false;
    }
    std::puts("Hub admission, asynchronous held keys, keyed release, and activity-generation tests passed");
}
