/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// These bindings execute the real hub_service.cpp admission/worker code.
// The scheduler is deterministic: tests pause the worker to fill its queue,
// then execute exactly one command to check reservation ownership transfer.
#include "amity/hub_service.hpp"
#include "cec/bus.hpp"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <algorithm>
#include <cassert>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <vector>
#include <array>


// A single-board fixture uses the same qualified configuration entry as a
// deployed main. Names below are fixture selectors, not a second hub mode.
namespace fixture_local {
template<class T> T id(unsigned value) {
    char text[33]; std::snprintf(text,sizeof(text),"%032x",value);
    return *T::parse(text);
}
inline auto group(){return id<amity::system::ConsortiumId>(1);}
inline auto owner(){return id<amity::system::OctopusId>(2);}
}
class LocalHubService : public amity::HubService {
public:
    LocalHubService() {
        set_system_identity(fixture_local::group(),fixture_local::owner());
        set_boot_identity(fixture_local::id<amity::system::BootId>(3));
    }
};
// Services start from a board profile with per-adapter default addresses.
template<class Service> esp_err_t fixture_start(Service& service,const cec::BoardProfile& profile,uint16_t physical=0x1000) {
    std::array<uint16_t,amity::max_tentacles> defaults{};defaults.fill(0x1000);defaults[0]=physical;
    return service.start(profile,defaults);
}
// A single-adapter fixture names adapter 0's two GPIOs; the others have none.
inline cec::BoardProfile fixture_profile(int front,int back) {
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,{},-1,-1};
    for(uint8_t id=0;id<amity::max_tentacles;++id){
        profile.ports[2u*id]={id,cec::Side::Front,id?-1:front};profile.ports[2u*id+1u]={id,cec::Side::Back,id?-1:back};
    }
    return profile;
}
template<class Service> esp_err_t fixture_start(Service& service,int front,int back,uint16_t physical=0x1000) {
    return fixture_start(service,fixture_profile(front,back),physical);
}
[[maybe_unused]] static bool fixture_select(amity::HubService& hub,int index){return hub.request_activity(index)==ESP_OK;}
// Adapter state is read through the observation each owner publishes.
[[maybe_unused]] static amity::system::OwnedAdapterSnapshot fixture_observe(const amity::Hub& hub){
    amity::system::OwnedAdapterSnapshot report;hub.update_observation(report);return report;
}
[[maybe_unused]] static amity::system::OwnedAdapterSnapshot fixture_adapter(const amity::HubService& hub){
    for(const auto& report:hub.owned_snapshots())if(report.owner==fixture_local::owner()&&report.adapter==0)return report;
    assert(false&&"Missing local adapter observation");return {};
}
[[maybe_unused]] static esp_err_t fixture_configure_with_commit(amity::HubService& hub,
        std::vector<amity::Activity> activities,std::function<esp_err_t()> commit={}) {
    std::vector<amity::system::ScopedSelector> selectors;
    for(size_t i=0;i<activities.size();++i){
        auto& activity=activities[i];
        if(!activity.activity_id)activity.activity_id=fixture_local::id<amity::system::ActivityId>(100+i);
        for(const auto& name:{activity.display,activity.source,activity.audio,activity.switch_device}){
            if(name.empty()||std::any_of(selectors.begin(),selectors.end(),[&](const auto& s){return s.value==name;}))continue;
            const auto side=name==activity.display?amity::system::Side::front:amity::system::Side::back;
            selectors.push_back({name,{{fixture_local::group(),fixture_local::owner(),0,side},name}});
        }
    }
    return hub.configure_scoped(std::move(activities),std::move(selectors),{},fixture_local::owner(),
        hub.snapshot().applied_config_revision+1,std::move(commit));
}
[[maybe_unused]] static bool fixture_configure(amity::HubService& hub,std::vector<amity::Activity> activities){
    return fixture_configure_with_commit(hub,std::move(activities))==ESP_OK;
}

struct FakeQueue { unsigned capacity; size_t item_size; std::deque<std::vector<unsigned char>> items; };
struct FakeSemaphore { unsigned capacity, count; bool pump_owner = false; };
struct FakeTask { TaskFunction_t entry; void *context; };
static FakeTask *latest_task;
// The owner's task never returns. A pass ends where the task waits for its next
// command, which leaves nothing behind that needs a destructor. An exception
// would do the same, but takes longer than the rest of an idle pass.
struct TaskPass { std::jmp_buf end; TaskPass *outer; };
static TaskPass *task_pass;
[[noreturn]] static void end_task_pass() { assert(task_pass); std::longjmp(task_pass->end, 1); }
static void run_task() {
    TaskPass pass; pass.outer = task_pass; task_pass = &pass;
    if (!setjmp(pass.end)) { latest_task->entry(latest_task->context); assert(false); }
    task_pass = task_pass->outer;
}
static int worker_receives = -1;
static bool fixture_present = false;
static std::function<uint8_t(int)> fixture_peer_address;
static std::function<std::string(int)> fixture_peer_name;
[[maybe_unused]] static uint8_t fixture_peer(int gpio) { return fixture_peer_address ? fixture_peer_address(gpio) : gpio == 1 ? 0 : 4; }
static std::function<cec::TxResult(int, const cec::Frame&)> fixture_wait_outcome;
static bool fixture_require_available_mutex = false;
[[maybe_unused]] static bool fixture_wire_deadlines = false;
static int64_t fixture_time = 1000000;
static int64_t fixture_tick = 100000;
static int idle_passes = -1;
static std::vector<unsigned> idle_waits;
[[maybe_unused]] static std::vector<unsigned> command_waits;
static std::function<void(int, const cec::Frame&)> fixture_before_start;
static bool fixture_late_reply = false;
static std::function<void()> fixture_delay;
static unsigned fixture_reply_passes = 128; // Of the owner's task, while a caller waits for its reply.
static bool fixture_no_memory_for_replies = false;
static std::vector<cec::Frame> fixture_completed;
struct SentFrame { int gpio; cec::Frame frame; unsigned attempts = 3; uint32_t timeout_ms = 0; };
static std::vector<SentFrame> fixture_sent;
static std::vector<SentFrame> fixture_transmitted;
struct SubmittedFrame { int gpio; cec::Frame frame; unsigned attempts; };
[[maybe_unused]] static std::vector<SubmittedFrame> fixture_submitted;
static std::vector<SubmittedFrame> fixture_fifo_dropped;
struct GuardedFrame { int gpio; cec::Frame frame; cec::ExecutionFence fence; unsigned attempts = 0; };
static std::vector<GuardedFrame> fixture_guarded;
static std::deque<SentFrame> fixture_incoming;
static std::function<bool(int, const cec::Frame &)> fixture_send;
static std::function<bool(int, const cec::Frame &)> fixture_admission;
static std::function<cec::TxResult(int, const cec::Frame &)> fixture_transmit;
struct PendingFrame {
    const cec::Bus *bus;
    int gpio;
    cec::Frame frame;
    cec::ExecutionFence fence;
    cec::TxCompletion *completion;
};
static bool fixture_async_autocomplete = true;
static std::deque<PendingFrame> fixture_pending;

static std::function<esp_err_t(int)> fixture_start_bus;
static std::vector<int> fixture_stopped_buses;

QueueHandle_t xQueueCreate(unsigned capacity, size_t item_size) { return new FakeQueue{capacity, item_size, {}}; }
int xQueueSend(QueueHandle_t q, const void *item, unsigned) {
    if (q->items.size() == q->capacity) return pdFALSE;
    auto *bytes = static_cast<const unsigned char *>(item);
    q->items.emplace_back(bytes, bytes + q->item_size); return pdTRUE;
}
int xQueueReceive(QueueHandle_t q, void *item, unsigned wait) {
    if (worker_receives == 0) end_task_pass();
    if (q->items.empty()) {
        if (idle_passes == 0) end_task_pass();
        if (idle_passes > 0) --idle_passes;
        idle_waits.push_back(wait);
        if (fixture_delay) fixture_delay();
        return pdFALSE;
    }
    command_waits.push_back(wait);
    std::memcpy(item, q->items.front().data(), q->item_size); q->items.pop_front();
    if (worker_receives > 0) --worker_receives;
    return pdTRUE;
}
void vQueueDelete(QueueHandle_t q) { assert(q->items.empty()); delete q; }
SemaphoreHandle_t xSemaphoreCreateMutex() { return new FakeSemaphore{1, 1}; }
SemaphoreHandle_t xSemaphoreCreateCounting(unsigned capacity, unsigned initial) { return fixture_no_memory_for_replies ? nullptr : new FakeSemaphore{capacity, initial, true}; }
int xSemaphoreTake(SemaphoreHandle_t s, unsigned wait) {
    if(fixture_require_available_mutex&&!s->pump_owner&&wait==portMAX_DELAY)
        assert(s->count&&"Owner snapshot mutex would deadlock this synchronous callback");
    const bool waiting_for_reply = !s->count && wait && s->pump_owner;
    if (!s->count && wait && s->pump_owner && latest_task) {
        const auto previous = worker_receives, previous_idle = idle_passes;
        for (unsigned pass = 0; pass < fixture_reply_passes && !s->count; ++pass) {
            worker_receives = 1; idle_passes = 1;
            run_task();
        }
        worker_receives = previous; idle_passes = previous_idle;
    }
    // Model a finite caller wait expiring as the owner completes its bounded
    // irreversible work. The signaled actual result remains available.
    if (waiting_for_reply && wait != portMAX_DELAY && fixture_late_reply) {
        fixture_late_reply = false; return pdFALSE;
    }
    if (!s->count) return pdFALSE;
    --s->count; return pdTRUE;
}
int xSemaphoreGive(SemaphoreHandle_t s) { if (s->count == s->capacity) return pdFALSE; ++s->count; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { delete s; }
int xTaskCreate(TaskFunction_t entry, const char *, unsigned, void *context, unsigned, TaskHandle_t *task) {
    *task = latest_task = new FakeTask{entry, context}; return pdPASS;
}
void vTaskDelete(TaskHandle_t task) { if (latest_task == task) latest_task = nullptr; delete task; }
void vTaskDelay(unsigned ticks) { fixture_time += ticks * 1000; if (fixture_delay) fixture_delay(); }
int64_t esp_timer_get_time() { return fixture_time += fixture_tick; }
[[maybe_unused]] static void run_one_command() {
    worker_receives = 1;
    run_task();
    worker_receives = -1;
}
[[maybe_unused]] static void run_idle(unsigned iterations) {
    idle_passes = static_cast<int>(iterations); idle_waits.clear();
    run_task();
    idle_passes = -1;
}
[[maybe_unused]] static void fixture_finish_discovery(amity::HubService &hub, uint32_t after_generation = 0) {
    for (unsigned pass = 0; pass < 2000; ++pass) {
        const auto state = hub.snapshot();
        if (state.discovery_generation > after_generation && !state.discovering) return;
        if (!fixture_tick) fixture_time += 10000;
        run_idle(1);
    }
    std::fprintf(stderr,"discovery failed: current=%u after=%u discovering=%d auto=%d pending=%zu time=%lld\n",hub.snapshot().discovery_generation,after_generation,hub.snapshot().discovering,fixture_async_autocomplete,fixture_pending.size(),(long long)fixture_time);
    assert(false && "incremental discovery did not complete");
}
// A test with its own wire model defines CEC_HUB_FIXTURE_OWN_BUS and cec::Bus.
#ifndef CEC_HUB_FIXTURE_OWN_BUS
[[maybe_unused]] static bool fixture_complete_next(cec::TxResult result = cec::TxResult::Pending, int gpio = 0);
[[maybe_unused]] static void fixture_complete_all(cec::TxResult result = cec::TxResult::Pending);
namespace cec {
struct Bus::Impl { int gpio = 0; uint8_t address = 15; std::deque<Frame> received; };
Bus::Bus() : impl_(new Impl) {}
Bus::~Bus() {
    // Bus teardown abandons queued work just as deleting the real worker does.
    fixture_pending.erase(std::remove_if(fixture_pending.begin(), fixture_pending.end(),
        [&](const auto &pending) { return pending.bus == this; }), fixture_pending.end());
}
esp_err_t Bus::start(int gpio) {
    if (fixture_start_bus) { const auto error = fixture_start_bus(gpio); if (error != ESP_OK) return error; }
    impl_->gpio = gpio; return ESP_OK;
}
void Bus::stop() {
    fixture_stopped_buses.push_back(impl_->gpio);
    fixture_pending.erase(std::remove_if(fixture_pending.begin(), fixture_pending.end(),
        [&](const auto& pending) { return pending.bus == this; }), fixture_pending.end());
    impl_->gpio = 0; impl_->address = 15; impl_->received.clear();
}
void Bus::set_address(uint8_t address) { impl_->address = address; }
// Both admission paths record and answer frames through one wire model.
static bool fixture_wire(int gpio, uint8_t address, std::deque<Frame> &received, const Frame &frame) {
    fixture_sent.push_back({gpio, frame, 3, 0});
    if (fixture_admission && !fixture_admission(gpio,frame)) return false;
    if (fixture_send) return fixture_send(gpio, frame);
    const uint8_t peer = fixture_peer(gpio);
    if (!fixture_present || frame.size < 2 || frame.destination() != peer) return true;
    Frame reply;
    switch (frame.data[1]) {
    case 0x83:
        reply.size = 5; reply.data[0] = (peer << 4) | 15; reply.data[1] = 0x84;
        reply.data[2] = peer ? 0x10 : 0; reply.data[3] = 0; reply.data[4] = peer ? 4 : 0;
        break;
    case 0x46: {
        const auto name=fixture_peer_name?fixture_peer_name(gpio):std::string(peer?"Source":"TV");
        reply.data[0] = (peer << 4) | address; reply.data[1] = 0x47; reply.size = 2;
        for(const auto character:name)reply.data[reply.size++]=character;
        break;
    }
    case 0x8c:
        reply.size = 5; reply.data[0] = (peer << 4) | 15; reply.data[1] = 0x87;
        break;
    default: return true;
    }
    received.push_back(reply);
    return true;
}
bool Bus::receive(Frame &frame, uint32_t) {
    for (auto i = fixture_incoming.begin(); i != fixture_incoming.end(); ++i) {
        if (i->gpio != impl_->gpio) continue;
        frame = i->frame; fixture_incoming.erase(i); return true;
    }
    if (impl_->received.empty()) return false;
    frame = impl_->received.front(); impl_->received.pop_front(); return true;
}
void Bus::log_fifo_full(const Frame& frame) const { fixture_fifo_dropped.push_back({impl_->gpio, frame, 0}); }
Statistics Bus::statistics() const { return {}; }
bool Bus::idle() const {
    return std::none_of(fixture_pending.begin(), fixture_pending.end(),
        [&](const auto &pending) { return pending.bus == this; });
}
static bool current_fence(ExecutionFence fence) {
    return (!fence.generation || fence.generation->load()==fence.expected_generation) &&
        (!fence.secondary_generation || fence.secondary_generation->load()==fence.expected_secondary_generation);
}
bool Bus::send_guarded(const Frame& frame,ExecutionFence fence,unsigned attempts) {
    if(!attempts||!current_fence(fence))return false;
    fixture_guarded.push_back({impl_->gpio, frame, fence, attempts});
    const auto index=fixture_sent.size();const bool accepted=fixture_wire(impl_->gpio,impl_->address,impl_->received,frame);
    fixture_sent[index].attempts=attempts;
    return accepted;
}
bool Bus::send_async_guarded(const Frame& frame,ExecutionFence fence,TxCompletion& completion,unsigned attempts) {
    if (!frame.size || frame.size > 16 || !attempts || !current_fence(fence)) return false;
    fixture_guarded.push_back({impl_->gpio, frame, fence, attempts});
    const auto index = fixture_sent.size();
    const bool accepted = fixture_wire(impl_->gpio, impl_->address, impl_->received, frame);
    fixture_sent[index].attempts = attempts;
    if (!accepted) return false;
    if (frame.size == 1) fixture_transmitted.push_back({impl_->gpio, frame, attempts, 0});
    completion.result.store(TxResult::Pending, std::memory_order_relaxed);
    fixture_pending.push_back({this, impl_->gpio, frame, fence, &completion});
    if (fixture_async_autocomplete) fixture_complete_next(TxResult::Pending, impl_->gpio);
    return true;
}

bool Bus::install_receive_policy(ReceivePolicy policy) { if (policy.ack_address > 15) return false; impl_->address = policy.ack_address; return true; }

}
static bool fixture_complete_next(cec::TxResult result, int gpio) {
    const auto next = std::find_if(fixture_pending.begin(), fixture_pending.end(),
        [&](const auto &pending) { return !gpio || pending.gpio == gpio; });
    if (next == fixture_pending.end()) return false;
    const auto pending = *next;
    fixture_pending.erase(next); // Return the queue slot before terminal publication.
    if (fixture_before_start) fixture_before_start(pending.gpio, pending.frame);
    if (!cec::current_fence(pending.fence)) result = cec::TxResult::Cancelled;
    else {
        if (pending.frame.size > 1) {
            fixture_completed.push_back(pending.frame);
        }
        if (result == cec::TxResult::Pending) {
            if (pending.frame.size == 1)
                result = fixture_transmit ? fixture_transmit(pending.gpio, pending.frame) :
                    fixture_present && pending.frame.destination() == fixture_peer(pending.gpio) ?
                        cec::TxResult::Success : cec::TxResult::Nack;
            else result = fixture_wait_outcome ? fixture_wait_outcome(pending.gpio, pending.frame) : cec::TxResult::Success;
        }
    }
    pending.completion->result.store(result, std::memory_order_release);
    return true;
}
static void fixture_complete_all(cec::TxResult result) {
    while (fixture_complete_next(result)) {}
}
#endif
