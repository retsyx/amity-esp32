// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#include "cec_hub_fixture.hpp"
static bool measure_request_allocations=false;
static size_t request_allocations=0,largest_request_allocation=0;
static std::function<void()> before_request_allocation;
void* operator new(size_t size,const std::nothrow_t&)noexcept{
    if(before_request_allocation){auto callback=std::move(before_request_allocation);before_request_allocation={};callback();}
    if(measure_request_allocations){++request_allocations;largest_request_allocation=std::max(largest_request_allocation,size);}
    try{return ::operator new(size);}catch(...){return nullptr;}
}
void operator delete(void* memory,const std::nothrow_t&)noexcept{::operator delete(memory);}
using namespace amity;
namespace m=amity::system;
static const auto group=*m::ConsortiumId::parse("11111111111111111111111111111111");
static const auto controller=*m::OctopusId::parse("22222222222222222222222222222222");
static const auto member=*m::OctopusId::parse("33333333333333333333333333333333");
static const auto boot=*m::BootId::parse("44444444444444444444444444444444");
static const auto controller_boot=*m::BootId::parse("55555555555555555555555555555555");
static const auto link=*m::LinkId::parse("66666666666666666666666666666666");
static m::QualifiedDeviceName named(m::OctopusId owner,m::Side side,const char* name,uint8_t adapter=0){return {{group,owner,adapter,side},name};}
static void finish_local(HubService& hub){
    for(unsigned pass=0;pass<96;++pass){run_idle(1);if(!hub.activity_setup_in_progress()&&fixture_pending.empty())return;}
    assert(false&&"Local activity did not finish actual TX steps");
}
static void compact_keys_and_quiet_publication(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}}, {},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);
    assert(fixture_select(hub,0));run_one_command();finish_local(hub);run_idle(4);
    fixture_tick=0;fixture_async_autocomplete=false;
    unsigned publications=0,observations=0;
    hub.on_change([&](const auto&){++publications;});hub.set_owned_observer([&](const auto&){++observations;});
    request_allocations=largest_request_allocation=0;measure_request_allocations=true;
    assert(hub.press_key(4,true));run_one_command();measure_request_allocations=false;
    assert(request_allocations==1&&largest_request_allocation<=96); // Host pointer width is larger than the target's.
    for(unsigned repeat=0;repeat<4;++repeat){
        assert(fixture_complete_next(cec::TxResult::Success,2));
        request_allocations=0;measure_request_allocations=true;run_idle(1);measure_request_allocations=false;
        assert(request_allocations==0&&"A cached held-key repeat must not allocate an IPC command");
    }
    assert(publications==0&&observations==0&&"Unchanged key traffic must not rebuild/publish observations");
    assert(hub.release_key(4));run_one_command();fixture_complete_all();fixture_async_autocomplete=true;run_idle(4);
    fixture_tick=100000;
}
static void member_selection_refreshes_projection_without_discovery(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    fixture_tick=0;const auto scanned=hub.snapshot().discovery_generation;
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent selection;selection.kind=m::OwnedIntentKind::activity;selection.target.port={group,member,0,m::Side::front};selection.selected=true;
    selection.generation=1;selection.source=named(member,m::Side::back,"Source");
    assert(hub.submit_owned(selection,auth));finish_local(hub);
    const auto first=hub.snapshot();assert(first.devices.size()==1&&first.devices.front().bus==BusSide::Back);
    selection.generation=2;selection.source=named(member,m::Side::front,"TV");
    assert(hub.submit_owned(selection,auth));finish_local(hub);
    const auto second=hub.snapshot();assert(second.discovery_generation==scanned);
    assert(std::any_of(second.devices.begin(),second.devices.end(),[](const auto& device){return device.bus==BusSide::Front&&device.name.find(":TV")!=std::string::npos;}));
    fixture_tick=100000;
}
static std::vector<SentFrame> select_trace(){
    // Compare explicit activity commands without crossing an incidental
    // periodic audio-query deadline as synthetic clock reads advance.
    const auto prior_tick=fixture_tick;fixture_tick=1000;
    fixture_present=true;
    HubService hub;
    hub.set_system_identity(group,controller);hub.set_boot_identity(boot);
    assert(fixture_start(hub,1,2)==ESP_OK);
    std::vector<Activity> activities{{"Watch","display","source","source","",0}};
    assert(hub.configure_scoped(activities,{{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},
            [](const auto&){assert(false&&"Local equipment must use the same direct owner entry");return false;},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);
    fixture_sent.clear();assert(fixture_select(hub,0));run_one_command();finish_local(hub);
    assert(hub.snapshot().current_activity==0);
    auto trace=fixture_sent;
    fixture_sent.clear();assert(hub.press_key(0x41,true));run_one_command();
    assert(hub.release_key(0x41));run_one_command();run_idle(4);
    fixture_sent.clear();assert(hub.standby());run_one_command();finish_local(hub);
    assert(hub.snapshot().current_activity==-1);
    assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& frame){return frame.frame.size==2&&frame.frame.data[1]==0x36;})==2);
    trace.insert(trace.end(),fixture_sent.begin(),fixture_sent.end());
    fixture_tick=prior_tick;return trace;
}
static void local_activity_frames(){
    const auto actual=select_trace();
    const std::vector<std::pair<int,std::vector<uint8_t>>> expected{
        {1,{0x40,0x04}},{2,{0x04,0x44,0x6d}},{2,{0x04,0x45}},
        {1,{0x4f,0x82,0x10,0}},{2,{0x0f,0x86,0x10,0}},{2,{0x04,0x71}},
        {1,{0x40,0x36}},{2,{0x04,0x36}}
    };
    assert(actual.size()==expected.size());
    for(size_t i=0;i<actual.size();++i){
        assert(actual[i].gpio==expected[i].first&&actual[i].frame.size==expected[i].second.size());
        assert(std::equal(expected[i].second.begin(),expected[i].second.end(),actual[i].frame.data));
        assert(actual[i].attempts==(actual[i].frame.data[1]==0x44?1:3));
    }
}
static void first_matching_osd(){
    struct Recorder:amity::Transport{
        struct Item{BusSide side;uint8_t address;std::vector<uint8_t> bytes;};std::vector<Item> sent;
        bool send(BusSide side,uint8_t address,const uint8_t* bytes,size_t size)override{sent.push_back({side,address,{bytes,bytes+size}});return true;}
    } owner_wire;
    Hub owner(owner_wire);owner.set_addresses(4,0);
    owner.discovered(BusSide::Back,4);
    owner.receive(BusSide::Back,cec::Frame{{0x40,0x47,'T','V'},4});
    // A later unnamed TV poll must not displace the first matching OSD name.
    owner.discovered(BusSide::Back,0);
    owner.discovered(BusSide::Front,0);
    owner_wire.sent.clear();
    m::OwnedIntent intent;intent.kind=m::OwnedIntentKind::power;intent.target=named(member,m::Side::back,"TV");intent.on=true;
    assert(owner.execute_owned(intent));
    assert(owner_wire.sent.size()==2&&owner_wire.sent.front().side==BusSide::Back&&owner_wire.sent.front().address==4);
    assert(owner_wire.sent.front().bytes==std::vector<uint8_t>({0x44,0x6d}));
    assert(owner_wire.sent.back().bytes==std::vector<uint8_t>{0x45});
    owner_wire.sent.clear();intent.target.port.side=m::Side::front;assert(owner.execute_owned(intent));
    assert(owner_wire.sent.size()==1&&owner_wire.sent.front().side==BusSide::Front&&owner_wire.sent.front().address==0);
    assert(owner_wire.sent.front().bytes==std::vector<uint8_t>{0x04});

    fixture_present=true;HubService controller_hub;controller_hub.set_system_identity(group,controller);controller_hub.set_boot_identity(boot);assert(fixture_start(controller_hub,1,2)==ESP_OK);
    assert(controller_hub.configure_scoped({{"Watch","display","source","source","",0}},{{"display",named(controller,m::Side::front,"TV")},{"source",named(member,m::Side::back,"TV")}},[](const auto&){return true;},controller,1)==ESP_OK);run_one_command();fixture_finish_discovery(controller_hub);
    m::OwnedAdapterSnapshot report;report.owner=member;report.boot=boot;report.ready=true;
    report.devices={{m::Side::back,"TV",4},{m::Side::back,"TV",8},{m::Side::front,"TV",0}};
    assert(controller_hub.update_owned_snapshot(report));run_idle(1);
    const auto state=controller_hub.snapshot();const auto found=std::find_if(state.devices.begin(),state.devices.end(),[](const auto& device){return device.name=="source";});
    assert(found!=state.devices.end()&&found->bus==BusSide::Back&&found->address==4);
}
static std::vector<SentFrame> startup_trace(){
    fixture_present=true;HubService hub;
    hub.set_system_identity(group,controller);hub.set_boot_identity(boot);
    assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},{{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_sent.clear();
    assert(fixture_select(hub,0));assert(hub.press_key(4,true));assert(hub.release_key(4));
    // The setup-time down was ignored before IPC/pressed registration; only
    // the selection and unmatched (no-op) release were queued.
    run_one_command();run_one_command();fixture_finish_discovery(hub);finish_local(hub);
    const auto sent=fixture_sent;
    const auto key=std::count_if(sent.begin(),sent.end(),[](const auto& frame){return frame.frame.size==3&&frame.frame.data[1]==0x44&&frame.frame.data[2]==4;});
    assert(key==0);return sent;
}
static void startup_discards_keys(){
    const auto sent=startup_trace();
    assert(std::count_if(sent.begin(),sent.end(),[](const auto& tx){return tx.gpio==1&&tx.frame.size==2&&tx.frame.data[1]==0x04;})==1);
    assert(std::count_if(sent.begin(),sent.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==0x6d;})==1);
    // The boot scan that finds the current source routes to it, and the
    // activity's own source step does so once.
    assert(std::count_if(sent.begin(),sent.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.size==4&&tx.frame.data[1]==0x86;})==2);
}
static void observation_pressure(){
    fixture_present=true;HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},{{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);run_one_command();fixture_finish_discovery(hub);
    for(unsigned n=0;n<32;++n)assert(hub.press_key(4));
    m::OwnedAdapterSnapshot report;report.owner=member;report.boot=boot;report.ready=true;
    for(unsigned n=0;n<100;++n){report.volume=n;assert(hub.update_owned_snapshot(report));}
    run_one_command();const auto reports=hub.owned_snapshots();const auto found=std::find_if(reports.begin(),reports.end(),[](const auto& state){return state.owner==member;});assert(found!=reports.end()&&found->volume==99);
    for(unsigned n=1;n<32;++n)run_one_command();
}
static void accepted_reports_count_before_the_owner_merges_them(){
    fixture_present=true;HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},{{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);run_one_command();fixture_finish_discovery(hub);
    const auto member_report=[&]{const auto reports=hub.owned_snapshots();const auto found=std::find_if(reports.begin(),reports.end(),[](const auto& r){return r.owner==member;});return found==reports.end()?std::optional<m::OwnedAdapterSnapshot>{}:std::optional<m::OwnedAdapterSnapshot>{*found};};
    m::OwnedAdapterSnapshot report;report.owner=member;report.boot=boot;report.ready=true;report.devices={{m::Side::back,"Source",4}};
    // A report accepted on the link task is visible before the owner task merges it.
    assert(hub.update_owned_snapshot(report)&&member_report()&&member_report()->ready);
    // A disconnect's cleared copy replaces that pending report, so the ready one
    // can never be merged after it.
    auto cleared=*member_report();cleared.ready=false;cleared.devices.clear();assert(hub.update_owned_snapshot(cleared));
    run_idle(1);assert(member_report()&&!member_report()->ready&&member_report()->devices.empty());
}
static void removed_owner_snapshots_release_capacity(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},{{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);fixture_tick=0;
    const auto survivor=*m::OctopusId::parse("77777777777777777777777777777777");
    m::OwnedAdapterSnapshot removed;removed.owner=member;removed.boot=boot;removed.ready=true;removed.devices={{m::Side::back,"Source",4}};
    auto retained=removed;retained.owner=survivor;retained.devices[0].logical_address=8;
    assert(hub.update_owned_snapshot(removed)&&hub.update_owned_snapshot(retained));run_idle(1);
    const auto local_generation=hub.snapshot().discovery_generation;
    const auto local_devices=hub.snapshot().devices;
    const auto has_owner=[&](m::OctopusId owner){const auto reports=hub.owned_snapshots();return std::any_of(reports.begin(),reports.end(),[&](const auto& report){return report.owner==owner;});};
    assert(has_owner(member)&&has_owner(survivor)&&has_owner(controller));

    // Purge both a stored report and pending updates/new adapter reports for
    // only the removed owner, before the worker can consume pending state.
    removed.devices[0].logical_address=11;assert(hub.update_owned_snapshot(removed));
    removed.adapter=1;assert(hub.update_owned_snapshot(removed));
    retained.adapter=1;assert(hub.update_owned_snapshot(retained));
    const auto sent=fixture_sent.size();hub.forget_owned_snapshots(member);
    assert(!has_owner(member)&&has_owner(survivor)&&has_owner(controller)&&fixture_sent.size()==sent);
    run_idle(1);
    assert(!has_owner(member)&&has_owner(survivor)&&has_owner(controller));
    const auto remaining=hub.owned_snapshots();
    assert(std::count_if(remaining.begin(),remaining.end(),[&](const auto& report){return report.owner==survivor&&report.devices[0].logical_address==8;})==2);
    assert(hub.snapshot().discovery_generation==local_generation&&hub.snapshot().devices.size()==local_devices.size());
    const auto current_devices=hub.snapshot().devices;
    for(size_t i=0;i<local_devices.size();++i){const auto& current=current_devices[i];assert(current.name==local_devices[i].name&&current.bus==local_devices[i].bus&&current.address==local_devices[i].address);}

    // Readding the same physical board accepts its new boot and observations.
    removed.adapter=0;removed.boot=controller_boot;removed.devices[0].logical_address=6;
    assert(hub.update_owned_snapshot(removed));run_idle(1);
    const auto readded=hub.owned_snapshots();
    const auto fresh=std::find_if(readded.begin(),readded.end(),[&](const auto& report){return report.owner==member;});
    assert(fresh!=readded.end()&&fresh->boot==controller_boot&&fresh->devices[0].logical_address==6);
    hub.forget_owned_snapshots(member);

    // More than 64 distinct four-adapter boards used to exhaust the facade
    // despite each previous board having been explicitly removed.
    for(unsigned n=1;n<=70;++n){
        const auto owner=*m::OctopusId::generate([n](uint8_t* bytes,size_t size){std::fill(bytes,bytes+size,0);bytes[0]=0xa1;bytes[size-1]=static_cast<uint8_t>(n);return true;});
        for(uint8_t adapter=0;adapter<amity::max_tentacles;++adapter){removed.owner=owner;removed.adapter=adapter;assert(hub.update_owned_snapshot(removed));}
        run_idle(1);assert(has_owner(owner));
        hub.forget_owned_snapshots(owner);assert(!has_owner(owner));
    }
    const auto final=hub.owned_snapshots();assert(final.size()==remaining.size()&&has_owner(survivor)&&has_owner(controller));
    fixture_tick=100000;
}
static void replaced_key_owners_reuse_slots(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio%2?0:4;};
    HubService primary;primary.set_system_identity(group,controller);primary.set_boot_identity(boot);
    assert(fixture_start(primary,1,2)==ESP_OK);auto* primary_task=latest_task;
    std::unique_ptr<HubService> replacement;FakeTask* replacement_task=nullptr;
    m::OctopusId replacement_id;
    uint64_t revision=0;
    const auto sender=[&](const m::OwnedIntent& intent){
        assert(replacement&&intent.target.port.octopus_id==replacement_id);
        auto* previous=latest_task;latest_task=replacement_task;
        const m::OwnedAuthorization auth{controller,boot,controller_boot,link,revision,0};
        const auto result=intent.kind==m::OwnedIntentKind::key_edges?
            replacement->submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):replacement->submit_owned(intent,auth);
        latest_task=previous;
        return result.code==m::AdmissionCode::accepted||result.code==m::AdmissionCode::pending;
    };
    const auto pump_owners=[&](unsigned count){for(unsigned pass=0;pass<count;++pass){
        latest_task=replacement_task;run_idle(1);latest_task=primary_task;run_idle(1);
    }};
    const auto finish=[&](int selected){for(unsigned pass=0;pass<128;++pass){
        pump_owners(1);
        if(primary.snapshot().current_activity==selected&&!primary.activity_setup_in_progress()&&
           !replacement->activity_setup_in_progress()&&fixture_pending.empty())return;
    }assert(false&&"Replacement activity did not complete");};
    const auto count=[&](int gpio,uint8_t opcode,uint8_t key=0){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){
        return tx.gpio==gpio&&tx.frame.size>1&&tx.frame.data[1]==opcode&&(opcode!=0x44||(tx.frame.size==3&&tx.frame.data[2]==key));
    });};
    for(unsigned n=1;n<=8;++n){
        ++revision;
        replacement_id=*m::OctopusId::generate([n](uint8_t* bytes,size_t size){std::fill(bytes,bytes+size,0);bytes[0]=0xa2;bytes[size-1]=n;return true;});
        replacement=std::make_unique<HubService>();replacement->set_system_identity(group,replacement_id);
        replacement->set_boot_identity(controller_boot);replacement->set_coordinator_authority(false);
        assert(fixture_start(*replacement,3,4)==ESP_OK);replacement_task=latest_task;
        assert(replacement->bind_owned_controller(controller,revision,boot)==ESP_OK);fixture_finish_discovery(*replacement);
        replacement->set_owned_observer([&](const auto& report){assert(primary.update_owned_snapshot(report));});
        latest_task=primary_task;
        assert(primary.configure_scoped({{"Watch","display","source","","",0}},
            {{"display",named(controller,m::Side::front,"TV")},{"source",named(replacement_id,m::Side::back,"Source")}},
            sender,controller,revision)==ESP_OK);
        run_one_command();if(n==1)fixture_finish_discovery(primary);
        assert(primary.request_activity(0)==ESP_OK);finish(0);
        fixture_tick=0;fixture_sent.clear();
        // Holding audio while the source obtains a slot must preserve the
        // original receiving owner for each independent button's release.
        assert(primary.press_key(0x41,true));pump_owners(2);
        assert(primary.press_key(4,true));pump_owners(2);
        assert(count(1,0x44,0x41)>0&&count(4,0x44,4)>0);
        assert(primary.release_key(4));pump_owners(2);
        assert(count(4,0x45)==1&&count(1,0x45)==0);
        const auto volume_presses=count(1,0x44,0x41);pump_owners(2);
        assert(count(1,0x44,0x41)>volume_presses);
        assert(primary.release_key(0x41));pump_owners(2);assert(count(1,0x45)==1);
        assert(primary.request_activity(-1)==ESP_OK);finish(-1);
        primary.forget_owned_snapshots(replacement_id);replacement.reset();latest_task=primary_task;
        fixture_tick=100000;
    }
    fixture_peer_address={};
}
static void owner_keys(){
    fixture_present=true;HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    bool authority=true;hub.set_owned_authorizer([&](const auto&){return authority;});
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    auto issue=[&](m::OwnedIntent& intent){if(!intent.generation)intent.generation=1;return intent.kind==m::OwnedIntentKind::key_edges?hub.submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):hub.submit_owned(intent,auth);};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.selected=true;context.source=context.audio=named(member,m::Side::back,"Source");assert(issue(context));
    auto down=[&](uint8_t key){m::OwnedIntent intent;intent.kind=m::OwnedIntentKind::key_edges;intent.target.port={group,member,0,m::Side::front};intent.edges[0]={key,true};intent.edge_count=1;return intent;};
    auto right=down(4),volume=down(0x41);
    fixture_async_autocomplete=false;fixture_sent.clear();
    request_allocations=largest_request_allocation=0;measure_request_allocations=true;
    assert(issue(right));measure_request_allocations=false;
    assert(request_allocations==1&&largest_request_allocation<=96);
    assert(issue(volume));
    assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& f){return f.frame.size>=3&&f.frame.data[1]==0x44;})==2);
    auto up=right;up.edges[0].down=false;assert(issue(up));
    assert(std::none_of(fixture_sent.begin(),fixture_sent.end(),[](const auto& f){return f.frame.size==2&&f.frame.data[1]==0x45;}));
    fixture_complete_all(cec::TxResult::Nack);run_idle(4);
    const auto stream_count=[](){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& frame){return frame.frame.size>1&&(frame.frame.data[1]==0x44||frame.frame.data[1]==0x45);});};
    const auto count=stream_count();assert(issue(volume));assert(stream_count()==count);
    up=volume;up.edges[0].down=false;assert(issue(up));assert(stream_count()==count);
    auto wrong=auth;wrong.owner_boot=controller_boot;assert(!hub.submit_owned(context,wrong));
    authority=false;assert(!hub.submit_owned(context,auth));authority=true;
    auto bad=down(3);bad.generation=1;assert(!hub.submit_key_edges(bad.edges,bad.edge_count,bad.generation,*m::LinkId::parse(std::string(32,'7')),0));
    fixture_async_autocomplete=true;fixture_complete_all();run_idle(2);
}
static void audio_keys_use_audio_or_display(bool remote_owner){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio==1||gpio==5?0:4;};
    fixture_peer_name=[](int gpio){return std::string(gpio==1||gpio==5?"TV":gpio==6?"Receiver":"Source");};
    const cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,
        {{0,cec::Side::Front,1},{0,cec::Side::Back,2},{1,cec::Side::Front,5},{1,cec::Side::Back,6},
         {2,cec::Side::Front,-1},{2,cec::Side::Back,-1},{3,cec::Side::Front,-1},{3,cec::Side::Back,-1}},-1,-1};
    const auto owner=remote_owner?member:controller;
    const auto display=named(owner,m::Side::front,"TV"),source=named(owner,m::Side::back,"Source"),
        receiver=named(owner,m::Side::back,"Receiver",1);
    HubService hub;hub.set_system_identity(group,owner);hub.set_boot_identity(boot);
    if(remote_owner)hub.set_coordinator_authority(false);
    assert(fixture_start(hub,profile)==ESP_OK);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    if(remote_owner){
        assert(hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);
        hub.set_owned_authorizer([&](const auto& current){return current.controller_id==auth.controller_id&&
            current.controller_boot==auth.controller_boot&&current.owner_boot==auth.owner_boot&&
            current.link_id==auth.link_id&&current.config_revision==auth.config_revision;});
    }else{
        assert(hub.configure_scoped({{"TV audio","display","source","","",0},
            {"Receiver audio","display","source","receiver","",0},{"Source only","","source","","",0}},
            {{"display",display},{"source",source},{"receiver",receiver}},{},controller,1)==ESP_OK);
        run_one_command();
    }
    fixture_finish_discovery(hub);
    for(unsigned phase=0;phase<(remote_owner?5u:3u);++phase){
        const uint64_t generation=phase+1;
        fixture_tick=1000;
        if(remote_owner){
            m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port=display.port;
            context.generation=generation;context.selected=true;context.source=source;
            if(phase!=2)context.display=display;
            if(phase==1)context.audio=receiver;
            if(phase==3)context.audio=named(owner,m::Side::back,"MissingReceiver");
            if(phase==4)context.audio=named(controller,m::Side::back,"Receiver",1);
            assert(hub.submit_owned(context,auth));
        }else{
            assert(fixture_select(hub,static_cast<int>(phase)));run_one_command();finish_local(hub);
            assert(hub.snapshot().current_activity==static_cast<int>(phase));
        }
        auto edge=[&](uint8_t raw,bool down){
            if(!remote_owner){const bool admitted=down?hub.press_key(raw,true):hub.release_key(raw);run_one_command();return admitted;}
            m::OwnedIntent input;input.kind=m::OwnedIntentKind::key_edges;input.target.port=display.port;
            input.generation=generation;input.edges[0]={raw,down};input.edge_count=1;

            return bool(hub.submit_key_edges(input.edges,input.edge_count,input.generation,auth.link_id,auth.deadline_ms));
        };
        const int audio_gpio=phase==0?1:6;
        const uint8_t audio_address=phase==0?0:4;
        const auto count=[](int gpio,uint8_t address,uint8_t opcode,uint8_t key=0){
            return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.gpio==gpio&&
                tx.frame.destination()==address&&tx.frame.size>1&&tx.frame.data[1]==opcode&&
                (opcode!=0x44||(tx.frame.size==3&&tx.frame.data[2]==key));});
        };
        const auto keys=[](){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){
            return tx.frame.size>1&&(tx.frame.data[1]==0x44||tx.frame.data[1]==0x45);});};
        fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();
        assert(edge(4,true)&&edge(0x41,true));
        assert(count(2,4,0x44,4)==1);
        if(phase>=2){
            // No display/audio, an unresolved explicit audio target, and an
            // explicit audio target on another owner never redirect volume.
            assert(keys()==1);assert(edge(0x41,false)&&keys()==1);
            assert(edge(4,false)&&count(2,4,0x45)==1&&keys()==2);
        }else{
            assert(count(audio_gpio,audio_address,0x44,0x41)==1&&keys()==2);
            fixture_time+=600000;run_idle(2);
            assert(count(audio_gpio,audio_address,0x71)==0);
            // A TV/receiver ACK repeats its volume hold while the independent
            // source navigation frame remains outstanding on the back wire.
            assert(fixture_complete_next(cec::TxResult::Success,audio_gpio));run_idle(1);
            assert(count(audio_gpio,audio_address,0x44,0x41)==2&&count(2,4,0x44,4)==1);
            assert(edge(4,false)&&count(2,4,0x45)==1&&count(audio_gpio,audio_address,0x45)==0);
            assert(fixture_complete_next(cec::TxResult::Success,2));run_idle(1);
            assert(count(2,4,0x44,4)==1);
            assert(fixture_complete_next(cec::TxResult::Success,audio_gpio));run_idle(1);
            assert(count(audio_gpio,audio_address,0x44,0x41)==3);
            assert(edge(0x41,false)&&count(audio_gpio,audio_address,0x45)==1);
            assert(keys()==6);
        }
        fixture_complete_all();run_idle(4);
        const auto ended=keys();fixture_time+=600000;run_idle(2);assert(keys()==ended);
        // Every audio key follows the same recipient rule, including mute.
        for(uint8_t raw:{0x42,0x43,0x65,0x66}){
            const auto before=keys();assert(edge(raw,true)&&edge(raw,false));
            assert(keys()==before+(phase>=2?0:2));
            if(phase<2)assert(count(audio_gpio,audio_address,0x44,raw)==1);
            fixture_complete_all();run_idle(2);
        }
        if(phase>=2)assert(count(1,0,0x71)==0);
        for(const auto& tx:fixture_sent)if(tx.frame.size==3&&tx.frame.data[1]==0x44)assert(tx.attempts==1);
        fixture_complete_all();fixture_async_autocomplete=true;run_idle(2);
    }
    fixture_peer_address={};fixture_peer_name={};fixture_tick=100000;
}
static void scoped_audio_fallback_chooses_display_owner(){
    struct NoWire:Transport{
        bool send(BusSide,uint8_t,const uint8_t*,size_t)override{assert(false&&"Scoped keys must dispatch to their owner");return false;}
        bool request_scan(BusSide)override{assert(false&&"Owner dispatch must not preflight discovery");return false;}
    } wire;
    ActivityHub hub(wire);
    const auto display=named(member,m::Side::front,"TV"),source=named(controller,m::Side::back,"Source"),
        receiver=named(controller,m::Side::back,"Receiver",1);
    std::vector<m::OwnedIntent> edges;
    hub.scoped_transport({{"display",display},{"source",source},{"receiver",receiver}},
        [&](auto& intent){if(intent.kind==m::OwnedIntentKind::key_edges)edges.push_back(intent);return m::OwnedDispatchResult{true,true};});
    hub.scoped_owner(controller);
    assert(hub.configure_scoped({{"TV audio","display","source","","",0},
        {"Receiver audio","display","source","receiver","",0},{"Source only","","source","","",0}}));
    for(int phase=0;phase<3;++phase){
        assert(hub.select_activity(phase));edges.clear();
        assert(hub.press_key(4,true)&&hub.release_key(4));
        assert(edges.size()==2&&edges[0].target.port==source.port&&edges[1].target.port==source.port);
        edges.clear();
        if(phase==2){assert(!hub.press_key(0x41,true)&&edges.empty());continue;}
        const auto expected=phase==0?display:receiver;
        assert(hub.press_key(0x41,true)&&hub.release_key(0x41));
        assert(edges.size()==2&&edges[0].target.port==expected.port&&edges[1].target.port==expected.port);
        assert(edges[0].edges[0].down&&!edges[1].edges[0].down);
    }
}
// The volume shown is the current activity's audio device's, or none until
// that device has reported it.
static void volume_belongs_to_the_audio_device(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0},{"Listen","display","source","","",0},{"Play","display","","source","",0},{"Source only","","source","","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);
    enum {off=-1,watch,listen,play,source_only};
    int selected=off,shown=-1;bool stale=false;
    // -1 stands for an unknown volume.
    const auto volume=[](const auto& state){return state.audio_status_known?static_cast<int>(state.volume):-1;};
    hub.on_change([&](const auto& state){if(state.current_activity==selected&&volume(state)!=shown)stale=true;});
    const auto start=[&](int index,int expected){
        selected=index;shown=expected;stale=false;
        if(index<0)assert(hub.standby());else assert(fixture_select(hub,index));
        run_one_command();finish_local(hub);run_idle(4);
        assert(!stale&&hub.snapshot().current_activity==index&&volume(hub.snapshot())==expected);
    };
    const auto report=[&](int gpio,uint8_t address,int reported){
        shown=reported;fixture_incoming.push_back({gpio,{{static_cast<uint8_t>(address<<4|(gpio==1?4:0)),0x7a,static_cast<uint8_t>(reported)},3}});run_idle(4);
        assert(volume(hub.snapshot())==reported);
    };
    start(watch,-1);report(2,4,30);
    start(listen,-1);report(1,0,12); // Listen has no audio device, so its display is one.
    start(watch,-1);report(2,4,31);
    start(play,31);                  // The same audio device keeps its volume.
    start(source_only,-1);           // Nothing here has a volume.
    start(watch,-1);report(2,4,32);
    start(off,-1);start(watch,-1);
}
static void cec_ack_controls_hold(){
    fixture_present=true;
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,
        {{0,cec::Side::Front,1},{0,cec::Side::Back,2},{1,cec::Side::Front,5},{1,cec::Side::Back,6},
         {2,cec::Side::Front,7},{2,cec::Side::Back,8},{3,cec::Side::Front,9},{3,cec::Side::Back,44}},-1,-1};
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);
    assert(fixture_start(hub,profile)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);assert(fixture_select(hub,0));run_one_command();finish_local(hub);
    fixture_async_autocomplete=false;
    // A configured CEC wire has no separate adapter-presence permission.
    // Submit to the cached recipient even when it no longer answers polls;
    // that key's actual wire result decides its continuation.
    fixture_present=false;run_idle(1);fixture_sent.clear();
    assert(hub.press_key(0x41,true));run_one_command();
    const auto presses=[](){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& f){
        return f.gpio==2&&f.frame.size==3&&f.frame.data[1]==0x44&&f.frame.data[2]==0x41;});};
    assert(presses()==1);
    assert(hub.press_key(0x41,true));run_one_command();assert(presses()==1);
    // A consumed down still retains its key state on a wire failure: unchanged
    // down reports cannot restart it, and the eventual up emits no new TX.
    fixture_complete_all(cec::TxResult::Nack);run_idle(1);
    const auto failed_count=fixture_sent.size();
    assert(hub.press_key(0x41,true));run_one_command();assert(fixture_sent.size()==failed_count);
    assert(hub.release_key(0x41));run_one_command();assert(fixture_sent.size()==failed_count);
    assert(hub.press_key(0x41,true));run_one_command();assert(presses()==2);
    assert(hub.release_key(0x41));run_one_command();fixture_complete_all();fixture_async_autocomplete=true;fixture_present=true;
}
// Play/Pause alternates by the presses that reached the source. While one is
// still on its way, the next one takes it for delivered.
static void playback_follows_delivered_presses(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","","",0},{"Listen","display","source","source","",0},{"Off air","display","","","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);
    enum {watch,listen,off_air};
    constexpr uint8_t toggle=0x61,play=0x44,pause=0x46;constexpr auto ok=cec::TxResult::Success,lost=cec::TxResult::Nack;
    const auto select=[&](int index){fixture_complete_all();fixture_async_autocomplete=true;assert(fixture_select(hub,index));run_one_command();finish_local(hub);run_idle(4);fixture_tick=0;fixture_async_autocomplete=false;};
    // A new source starts with Play.
    const auto fresh=[&]{select(off_air);select(watch);};
    const auto last=[](){for(auto tx=fixture_sent.rbegin();tx!=fixture_sent.rend();++tx)if(tx->gpio==2&&tx->frame.size==3&&tx->frame.data[1]==0x44)return tx->frame.data[2];assert(false);return uint8_t{};};
    const auto press=[&](uint8_t key){assert(hub.press_key(key));run_one_command();return last();};
    const auto finish=[&](cec::TxResult result){assert(fixture_pending.size()==2);assert(fixture_complete_next(result,2)&&fixture_complete_next(ok,2));run_idle(2);};
    const auto tap=[&](uint8_t key,cec::TxResult result){const auto sent=press(key);finish(result);return sent;};
    // The source missed it, so the next press repeats it.
    fresh();assert(tap(toggle,lost)==play&&tap(toggle,ok)==play&&tap(toggle,lost)==pause&&tap(toggle,ok)==pause&&tap(toggle,ok)==play);
    // The same goes for the commands of home apps.
    fresh();for(const uint8_t stops:{0x46,0x45}){tap(play,lost);assert(tap(toggle,ok)==play);tap(stops,lost);assert(tap(toggle,ok)==pause);tap(play,ok);tap(stops,ok);}
    // A held button repeats what its first press sent. One lost repeat takes nothing back.
    fresh();assert(hub.press_key(toggle,true));run_one_command();
    for(const auto result:{ok,ok,lost}){assert(last()==play&&fixture_complete_next(result,2));run_idle(1);}
    assert(hub.release_key(toggle));run_one_command();fixture_complete_all();run_idle(2);assert(tap(toggle,ok)==pause);
    // A second press before the first one's result, and also if the owner sees both results at once.
    for(const auto first:{ok,lost})for(const auto second:{ok,lost})for(const bool together:{false,true}){
        fresh();assert(press(toggle)==play&&press(toggle)==pause);
        for(const auto result:{first,ok,second,ok}){assert(fixture_complete_next(result,2));if(!together)run_idle(1);}
        run_idle(2);assert(press(toggle)==(second==ok||first==lost?play:pause));
    }
    // Its result comes after another activity has begun. Only the same source is still playing.
    for(const int next:{listen,off_air}){
        fresh();fixture_admission=[](int,const cec::Frame& frame){return frame.size!=2||frame.data[1]!=0x45;}; // Nothing holds the activity back.
        assert(press(toggle)==play);fixture_admission={};fixture_pending.front().fence={}; // It is on the wire already.
        const auto change=[&](int index){assert(fixture_select(hub,index));run_one_command();run_idle(1);assert(hub.snapshot().current_activity==index);};
        change(next);if(next==off_air)change(watch);
        assert(fixture_pending.front().frame.data[1]==0x44&&fixture_pending.front().frame.data[2]==play);
        fixture_complete_all();fixture_async_autocomplete=true;fixture_tick=100000;finish_local(hub);run_idle(4);fixture_tick=0;fixture_async_autocomplete=false;
        assert(press(toggle)==(next==listen?pause:play));
    }
    fixture_complete_all();fixture_async_autocomplete=true;fixture_tick=100000;
}
static void queued_request_lifetime(){
    fixture_present=true;HubService hub;
    hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,1,2)==ESP_OK);assert(hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    for(const bool on:{true,false}){
        fixture_sent.clear();
        {
            m::OwnedIntent intent;intent.kind=m::OwnedIntentKind::power;intent.target=named(member,m::Side::front,"TV");
            intent.generation=1;intent.on=on;
            m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
            assert(hub.submit_owned(intent,auth,0));
            // The caller may reuse and destroy both arguments before the
            // owner task consumes the queued command.
            intent={};auth={};
        }
        assert(fixture_sent.empty());run_one_command();
        assert(fixture_sent.size()==1);
        const auto& frame=fixture_sent.front();
        assert(frame.gpio==1&&frame.frame.destination()==0&&frame.frame.size==2);
        assert(frame.frame.data[1]==(on?0x04:0x36));
    }
}
static void every_adapter(){
    fixture_present=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio==1||gpio==5||gpio==7||gpio==9?0:4;};
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,
        {{0,cec::Side::Front,1},{0,cec::Side::Back,2},{1,cec::Side::Front,5},{1,cec::Side::Back,6},{2,cec::Side::Front,7},{2,cec::Side::Back,8},{3,cec::Side::Front,9},{3,cec::Side::Back,44}},-1,-1};
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);assert(fixture_start(hub,profile)==ESP_OK);assert(hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);
    bool complete=false;
    for(unsigned n=0;n<2500&&!complete;++n){run_idle(1);const auto reports=hub.owned_snapshots();complete=reports.size()==amity::max_tentacles&&std::all_of(reports.begin(),reports.end(),[](const auto& r){return r.discovery_generation&& !r.discovering&&r.front_physical_address==0x1000&&r.front_address<15&&r.back_address<15&&r.devices.size()==2;});}
    if(!complete)for(const auto& r:hub.owned_snapshots())std::fprintf(stderr,"adapter=%u gen=%u scan=%d pa=%04x front=%u back=%u devices=%zu\n",r.adapter,r.discovery_generation,r.discovering,r.front_physical_address,r.front_address,r.back_address,r.devices.size());
    assert(complete);fixture_peer_address={};
}

// Missing sources use the configured switch, then resolve again after later
// discovery. Local and remote owners execute the same activity sequence.
static std::vector<std::vector<SentFrame>> receiver_transcript(bool remote){
    fixture_present=true;int player=-1;
    const auto is_front=[](int gpio){return gpio==1||gpio==3;};
    fixture_transmit=[&](int gpio,const cec::Frame& frame){const bool found=is_front(gpio)?frame.destination()==0:frame.destination()==4||frame.destination()==player;return found?cec::TxResult::Success:cec::TxResult::Nack;};
    fixture_send=[&](int gpio,const cec::Frame& frame){
        if(frame.size<2)return true;
        const auto address=frame.destination();const bool front=is_front(gpio);
        if(front?address!=0:address!=4&&address!=player)return true;
        cec::Frame reply;reply.data[0]=(address<<4)|(frame.source());
        switch(frame.data[1]){
        case 0x83:reply.size=5;reply.data[0]=(address<<4)|15;reply.data[1]=0x84;reply.data[2]=front?0:address==4?0x10:0x20;reply.data[3]=0;reply.data[4]=front?0:address==4?5:4;break;
        case 0x46:{reply.size=2;reply.data[1]=0x47;const char* text=front?"TV":address==4?"Receiver":"Player";while(*text)reply.data[reply.size++]=*text++;break;}
        case 0x8c:reply.size=5;reply.data[0]=(address<<4)|15;reply.data[1]=0x87;reply.data[2]=address==4?1:0;reply.data[3]=address==4?2:0;reply.data[4]=address==4?3:0;break;
        case 0x71:reply.size=3;reply.data[1]=0x7a;reply.data[2]=50;break;
        default:return true;
        }
        fixture_incoming.push_back({gpio,reply});return true;
    };
    HubService primary;FakeTask* primary_task;
    primary.set_system_identity(group,controller);primary.set_boot_identity(boot);
    assert(fixture_start(primary,1,2)==ESP_OK);primary_task=latest_task;
    auto other=std::unique_ptr<HubService>{};FakeTask* other_task=nullptr;
    const auto other_boot=*m::BootId::parse("77777777777777777777777777777777");
    if(remote){
        other=std::make_unique<HubService>();other->set_system_identity(group,member);other->set_boot_identity(other_boot);other->set_coordinator_authority(false);assert(fixture_start(*other,3,4)==ESP_OK);other_task=latest_task;
        assert(other->bind_owned_controller(controller,1,boot)==ESP_OK);
        other->set_owned_observer([&](const auto& report){primary.update_owned_snapshot(report);});
        latest_task=primary_task;
        assert(primary.configure_scoped({{"Watch","display","player","receiver","receiver",3}},
            {{"display",named(member,m::Side::front,"TV")},{"player",named(member,m::Side::back,"Player")},{"receiver",named(member,m::Side::back,"Receiver")}},
            [&](const m::OwnedIntent& intent){
                assert(intent.target.port.octopus_id==member);auto* previous=latest_task;latest_task=other_task;
                m::OwnedAuthorization auth{controller,boot,other_boot,link,1,0};const auto admitted=(intent.kind==m::OwnedIntentKind::key_edges?other->submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):other->submit_owned(intent,auth));latest_task=previous;
                return admitted.code==m::AdmissionCode::accepted||admitted.code==m::AdmissionCode::pending||admitted.code==m::AdmissionCode::overloaded||admitted.code==m::AdmissionCode::unresolved;
            },controller,1)==ESP_OK);
    }else assert(primary.configure_scoped({{"Watch","display","player","receiver","receiver",3}},
        {{"display",named(controller,m::Side::front,"TV")},{"player",named(controller,m::Side::back,"Player")},{"receiver",named(controller,m::Side::back,"Receiver")}},{},controller,1)==ESP_OK);
    latest_task=primary_task;run_one_command();
    auto drain=[&](uint32_t previous){
        for(unsigned n=0;n<2500;++n){
            if(remote){latest_task=other_task;run_idle(1);}
            latest_task=primary_task;run_idle(1);
            const auto state=primary.snapshot();
            bool done=state.discovery_generation>previous&&!state.discovering;
            if(remote){const auto reports=primary.owned_snapshots();const auto found=std::find_if(reports.begin(),reports.end(),[&](const auto& report){return report.owner==member;});done=done&&found!=reports.end()&&found->discovery_generation>previous&&!found->discovering;}
            if(done)return;
        }
        assert(false&&"Original discovery did not complete on both owners");
    };
    const auto finish=[&]{for(unsigned pass=0;pass<96;++pass){
        if(remote){latest_task=other_task;run_idle(1);}latest_task=primary_task;run_idle(1);
        if(!primary.activity_setup_in_progress()&&(!other||!other->activity_setup_in_progress())&&fixture_pending.empty())return;
    }assert(false&&"Two-owner activity did not finish actual TX steps");};
    drain(0);std::vector<std::vector<SentFrame>> transcript;
    for(int phase=0;phase<3;++phase){
        if(phase){player=phase==1?8:11;const auto previous=primary.snapshot().discovery_generation;latest_task=primary_task;assert(primary.discover());run_one_command();if(remote){assert(primary.discover_owned(member,0));run_one_command();}drain(previous);}
        // The coordinator's remote report can be missing while the emitting
        // owner still knows its devices. This never vetoes power/key intents.
        if(remote)for(auto report:primary.owned_snapshots())if(report.owner==member){report.devices.clear();report.ready=false;primary.update_owned_snapshot(report);latest_task=primary_task;run_idle(1);}
        fixture_sent.clear();latest_task=primary_task;assert(fixture_select(primary,0));run_one_command();finish();
        auto frames=fixture_sent;
        for(auto& f:frames)if(remote){assert(f.gpio==3||f.gpio==4);f.gpio=f.gpio==3?1:2;}
        const bool switched=std::any_of(frames.begin(),frames.end(),[](const auto& f){return f.frame.size==4&&f.frame.data[1]==0x44&&f.frame.data[2]==0x69&&f.frame.data[3]==3;});
        const bool source_input=std::any_of(frames.begin(),frames.end(),[](const auto& f){return f.frame.size==4&&f.frame.data[1]==0x86&&f.frame.data[2]==0x20;});
        assert(phase?source_input&&!switched:switched&&!source_input);
        transcript.push_back(std::move(frames));
        if(phase==0){
            fixture_sent.clear();latest_task=primary_task;assert(fixture_select(primary,0));assert(fixture_select(primary,0));run_one_command();run_one_command();finish();
            auto repairs=fixture_sent;for(auto& f:repairs)if(remote){assert(f.gpio==3||f.gpio==4);f.gpio=f.gpio==3?1:2;}
            assert(std::count_if(repairs.begin(),repairs.end(),[](const auto& f){return f.frame.size==4&&f.frame.data[1]==0x44&&f.frame.data[2]==0x69;})==2);
            transcript.push_back(std::move(repairs));
        }
    }
    fixture_sent.clear();latest_task=primary_task;assert(primary.standby());run_one_command();finish();
    auto standby=fixture_sent;
    for(auto& frame:standby)if(remote){assert(frame.gpio==3||frame.gpio==4);frame.gpio=frame.gpio==3?1:2;}
    assert(std::count_if(standby.begin(),standby.end(),[](const auto& frame){return frame.frame.size==2&&frame.frame.data[1]==0x36;})==3);
    transcript.push_back(std::move(standby));
    latest_task=primary_task;fixture_send={};fixture_transmit={};return transcript;
}
// An explicit scan reaches a member adapter even while the main's own part of
// the previous activity is still running and the member has already started
// the next accepted selection.
static void explicit_scan_reaches_member_during_selection(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio%2?0:4;};
    const auto other_boot=*m::BootId::parse("77777777777777777777777777777777");
    HubService primary;primary.set_system_identity(group,controller);primary.set_boot_identity(boot);
    assert(fixture_start(primary,1,2)==ESP_OK);auto* primary_task=latest_task;
    HubService other;other.set_system_identity(group,member);other.set_boot_identity(other_boot);other.set_coordinator_authority(false);
    assert(fixture_start(other,3,4)==ESP_OK);auto* other_task=latest_task;
    assert(other.bind_owned_controller(controller,1,boot)==ESP_OK);fixture_finish_discovery(other);
    other.set_owned_observer([&](const auto& report){primary.update_owned_snapshot(report);});
    struct Delivery{m::OwnedIntentKind kind;m::AdmissionCode code;};std::vector<Delivery> delivered;
    const auto sender=[&](const m::OwnedIntent& intent){
        assert(intent.target.port.octopus_id==member);auto* previous=latest_task;latest_task=other_task;
        m::OwnedAuthorization auth{controller,boot,other_boot,link,1,0};
        const auto result=(intent.kind==m::OwnedIntentKind::key_edges?other.submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):other.submit_owned(intent,auth));
        latest_task=previous;delivered.push_back({intent.kind,result.code});
        return result.code==m::AdmissionCode::accepted||result.code==m::AdmissionCode::pending;
    };
    latest_task=primary_task;
    assert(primary.configure_scoped({{"Watch","display","source","source","",0},{"Listen","display","local","local","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"local",named(controller,m::Side::back,"Source")},{"source",named(member,m::Side::back,"Source")}},
        sender,controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(primary);
    // Only the member's wires complete: the main's own Watch step stays on its
    // pending TV transmission.
    fixture_tick=0;fixture_async_autocomplete=false;
    const auto member_pass=[&]{
        while(fixture_complete_next(cec::TxResult::Pending,3)||fixture_complete_next(cec::TxResult::Pending,4)){}
        latest_task=other_task;run_idle(1);latest_task=primary_task;
    };
    assert(primary.request_activity(0)==ESP_OK);run_one_command();
    for(unsigned pass=0;pass<200&&other.activity_setup_in_progress();++pass)member_pass();
    assert(!other.activity_setup_in_progress()&&primary.activity_setup_in_progress());
    // The next selection reaches the member at once; the main's own Listen
    // waits behind its unfinished Watch.
    assert(primary.request_activity(1)==ESP_OK);run_one_command();
    assert(!delivered.empty()&&delivered.back().kind==m::OwnedIntentKind::activity&&delivered.back().code==m::AdmissionCode::accepted);
    const auto report=[&]{
        for(const auto& r:other.owned_snapshots())if(r.owner==member&&r.adapter==0)return r;
        assert(false&&"Missing member adapter report");return m::OwnedAdapterSnapshot{};
    };
    const auto scanned=report().discovery_generation;assert(!report().discovering);
    delivered.clear();assert(primary.discover_owned(member,0));run_one_command();
    assert(delivered.size()==1&&delivered.front().kind==m::OwnedIntentKind::discover&&delivered.front().code==m::AdmissionCode::accepted);
    fixture_tick=100000;
    for(unsigned pass=0;pass<400&&report().discovery_generation==scanned;++pass)member_pass();
    assert(report().discovery_generation>scanned);
    fixture_async_autocomplete=true;fixture_complete_all();
    for(unsigned pass=0;pass<200&&(primary.activity_setup_in_progress()||other.activity_setup_in_progress());++pass){
        latest_task=other_task;run_idle(1);latest_task=primary_task;run_idle(1);
    }
    latest_task=primary_task;fixture_peer_address={};fixture_tick=100000;
}
static void remote_receiver_parity(){
    const auto local=receiver_transcript(false),remote=receiver_transcript(true);assert(local.size()==remote.size());
    for(size_t phase=0;phase<local.size();++phase){if(local[phase].size()!=remote[phase].size()){for(const auto* trace:{&local[phase],&remote[phase]}){std::fprintf(stderr,"phase=%zu trace=%zu\n",phase,trace->size());for(const auto& f:*trace){std::fprintf(stderr,"gpio%d attempts%u:",f.gpio,f.attempts);for(unsigned j=0;j<f.frame.size;++j)std::fprintf(stderr," %02x",f.frame.data[j]);std::fprintf(stderr,"\n");}}}assert(local[phase].size()==remote[phase].size());for(size_t i=0;i<local[phase].size();++i){const auto& a=local[phase][i];const auto& b=remote[phase][i];assert(a.gpio==b.gpio&&a.attempts==b.attempts&&a.frame.size==b.frame.size);assert(std::memcmp(a.frame.data,b.frame.data,a.frame.size)==0);}}
}
static void configuration_preserves_discovery(){
    fixture_present=true;HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
    const auto local_display=named(controller,m::Side::front,"TV"),local_source=named(controller,m::Side::back,"Source");
    const auto remote_source=named(member,m::Side::back,"Remote");
    const Activity retained{"Watch","display","source","source","",0,*m::ActivityId::parse("77777777777777777777777777777777")};
    assert(hub.configure_scoped({retained},
        {{"display",local_display},{"source",local_source},{"remote",remote_source}},[](const auto&){return true;},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);
    m::OwnedAdapterSnapshot remote;remote.owner=member;remote.boot=controller_boot;remote.adapter=0;remote.ready=true;remote.discovery_generation=7;
    remote.front_address=4;remote.back_address=0;remote.front_physical_address=0x2000;remote.audio_status_known=true;remote.volume=33;
    remote.devices={{m::Side::back,"Remote",4,4,0x2100,0x010203,true}};
    auto unselected=remote;unselected.adapter=1;unselected.discovery_generation=11;unselected.devices[0].osd_name="Unselected";
    assert(hub.update_owned_snapshot(remote)&&hub.update_owned_snapshot(unselected));run_idle(1);
    assert(fixture_select(hub,0));run_one_command();finish_local(hub);run_idle(1);
    const auto fingerprint=[](const m::OwnedAdapterSnapshot& report){
        std::string value=report.owner.str()+report.boot.str()+":"+std::to_string(report.adapter)+":"+
            std::to_string(report.front_address)+":"+std::to_string(report.back_address)+":"+std::to_string(report.front_physical_address)+":"+
            std::to_string(report.ready)+":"+std::to_string(report.discovering)+":"+std::to_string(report.discovery_generation)+":"+
            std::to_string(report.audio_status_known)+":"+std::to_string(report.muted)+":"+std::to_string(report.volume);
        for(const auto& d:report.devices)value+=":"+std::to_string(int(d.side))+":"+d.osd_name+":"+
            std::to_string(d.logical_address)+":"+std::to_string(d.device_type)+":"+std::to_string(d.physical_address)+":"+
            std::to_string(d.vendor_id)+":"+std::to_string(d.resolved);
        return value;
    };
    const auto before=hub.owned_snapshots();const auto scan_generation=hub.snapshot().discovery_generation;
    assert(before.size()==3&&!hub.snapshot().discovering);
    const auto verify=[&]{
        const auto after=hub.owned_snapshots();assert(after.size()==before.size());
        for(const auto& prior:before){const auto found=std::find_if(after.begin(),after.end(),[&](const auto& current){return current.owner==prior.owner&&current.adapter==prior.adapter;});assert(found!=after.end()&&fingerprint(*found)==fingerprint(prior));}
        assert(!hub.snapshot().discovering&&hub.snapshot().discovery_generation==scan_generation);
        assert(std::none_of(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.frame.size==1||(tx.frame.size>1&&(tx.frame.data[1]==0x83||tx.frame.data[1]==0x46||tx.frame.data[1]==0x8c));}));
    };
    fixture_sent.clear();
    // Removing the last saved reference to an owner/adapter does not remove
    // that owner's physical observations, or force any native discovery.
    assert(hub.configure_scoped({retained},
        {{"display",local_display},{"source",local_source}},[](const auto&){return true;},controller,2)==ESP_OK);
    run_one_command();run_idle(2);verify();
    assert(hub.configure_scoped({}, {},[](const auto&){return true;},controller,3)==ESP_ERR_INVALID_STATE);
    verify();
    std::puts("Activity configuration preserves native device records/discovery and selected/unselected remote HDMI snapshots without rediscovery");
}
static void activity_finishes_after_source_tx_without_peer_status(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);
    assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"Watch","display","source","source","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);
    fixture_tick=0;fixture_sent.clear();fixture_async_autocomplete=false;
    const auto started=fixture_time;
    assert(hub.request_activity(0)==ESP_OK);run_one_command();run_idle(2);
    assert(hub.snapshot().current_activity==0&&hub.activity_setup_in_progress());
    assert(fixture_pending.size()==1&&fixture_pending.front().gpio==1&&fixture_pending.front().frame.data[1]==0x04);
    bool route=false,finished=false;
    for(unsigned pass=0;pass<48;++pass){
        if(!fixture_pending.empty()){
            const auto pending=fixture_pending.front();
            if(pending.frame.size>1&&pending.frame.data[1]==0x86){
                assert(hub.activity_setup_in_progress());route=true;
            }
            assert(fixture_complete_next(cec::TxResult::Success));
        }
        run_idle(2);
        if(hub.snapshot().current_activity==0&&!hub.activity_setup_in_progress()&&fixture_pending.empty()){finished=true;break;}
    }
    // The fixture provides no Active Source, Report Power Status or Audio
    // Status responses here. TX completion finishes setup with a frozen clock.
    assert(route&&finished&&fixture_time==started&&!hub.snapshot().activity_settling);
    assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.frame.size==4&&tx.frame.data[1]==0x86;})==1);
    fixture_async_autocomplete=true;fixture_tick=100000;
}
// The next selection is current at once, also while the start before it waits
// for its first message or for a lookup. That start sends nothing more.
static void selection_replaces_a_waiting_start(int next,bool looking_up){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);
    assert(fixture_start(hub,1,2)==ESP_OK);
    assert(hub.configure_scoped({{"First","display","wanted","audio","",0},{"Later","display","audio","audio","",0}},
        {{"display",named(controller,m::Side::front,"TV")},{"wanted",named(controller,m::Side::back,"Wanted")},
         {"audio",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(hub);const auto boot_scan=hub.snapshot().discovery_generation;
    fixture_tick=0;fixture_time+=130000000;fixture_sent.clear();fixture_async_autocomplete=false;
    assert(hub.request_activity(0)==ESP_OK);run_one_command();run_idle(2);
    assert(hub.snapshot().current_activity==0&&fixture_sent.size()==1);
    if(looking_up){
        assert(fixture_complete_next(cec::TxResult::Success,1));run_idle(2);
        assert(std::any_of(fixture_pending.begin(),fixture_pending.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.size==1;}));
    }
    assert(hub.request_activity(next)==ESP_OK);run_one_command();run_idle(2);
    assert(hub.snapshot().current_activity==next&&hub.activity_setup_in_progress());
    assert(hub.press_key(0x41,true));run_idle(2);
    fixture_complete_all();fixture_async_autocomplete=true;fixture_finish_discovery(hub,boot_scan);run_idle(32);
    assert(hub.snapshot().current_activity==next&&!hub.activity_setup_in_progress());
    const auto sent=[](int gpio,std::initializer_list<uint8_t> bytes){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){
        return tx.gpio==gpio&&tx.frame.size==bytes.size()+1&&std::equal(bytes.begin(),bytes.end(),tx.frame.data+1);});};
    const bool on=next>=0;
    assert(sent(1,{0x04})==(next==0?2:1)&&sent(1,{0x36})==!on&&sent(2,{0x36})==!on);
    assert(sent(2,{0x44,0x6d})==on&&sent(2,{0x71})==on&&sent(2,{0x86,0x10,0})==(next==1)&&sent(2,{0x44,0x41})==0);
    fixture_tick=100000;
}
static void cold_lookup_waiters_resume_in_arrival_order(){
    fixture_tick=100000;fixture_present=true;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio%2?0:4;};
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,
        {{0,cec::Side::Front,1},{0,cec::Side::Back,2},{1,cec::Side::Front,5},{1,cec::Side::Back,6},
         {2,cec::Side::Front,-1},{2,cec::Side::Back,-1},{3,cec::Side::Front,-1},{3,cec::Side::Back,-1}},-1,-1};
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,profile)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.audio=named(member,m::Side::back,"Source",1);assert(hub.submit_owned(context,auth));
    auto power=[&](m::Side side,const char* name,uint8_t adapter){m::OwnedIntent i;i.kind=m::OwnedIntentKind::power;i.target=named(member,side,name,adapter);i.generation=1;i.on=true;return i;};
    fixture_send=[](int gpio,const cec::Frame& frame){
        if(frame.size<2||frame.destination()!=fixture_peer(gpio))return true;
        const auto peer=frame.destination();cec::Frame reply;reply.data[0]=(peer<<4)|frame.source();
        switch(frame.data[1]){
        case 0x83:reply.size=5;reply.data[0]=(peer<<4)|15;reply.data[1]=0x84;reply.data[2]=peer?0x10:0;reply.data[3]=0;reply.data[4]=peer?4:0;break;
        case 0x46:{reply.size=2;reply.data[1]=0x47;const char* text=gpio==2?"WantedBack":gpio==5?"WantedFront":peer?"Source":"TV";while(*text)reply.data[reply.size++]=*text++;break;}
        case 0x8c:reply.size=5;reply.data[0]=(peer<<4)|15;reply.data[1]=0x87;break;
        default:return true;
        }
        fixture_incoming.push_back({gpio,reply});return true;
    };
    fixture_tick=0;fixture_time+=130000000;fixture_sent.clear();fixture_async_autocomplete=false;
    assert(hub.submit_owned(power(m::Side::back,"WantedBack",0),auth).code==m::AdmissionCode::pending);
    assert(hub.submit_owned(power(m::Side::front,"WantedFront",1),auth).code==m::AdmissionCode::pending);
    assert(std::any_of(fixture_pending.begin(),fixture_pending.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.size==1;}));
    const auto presses=[&](uint8_t raw){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return raw==1?(tx.gpio==2&&tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==0x6d):raw==2?(tx.gpio==5&&tx.frame.size==2&&tx.frame.data[1]==0x04):(tx.gpio==6&&tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==raw);});};
    // This recipient is already cached on the unscanned opposite side. New
    // independent input and ordinary RX remain responsive past the waiters.
    m::OwnedIntent key;key.kind=m::OwnedIntentKind::key_edges;key.target.port={group,member,0,m::Side::front};key.generation=1;key.edges[0]={0x41,true};key.edges[1]={0x41,false};key.edge_count=2;assert(hub.submit_key_edges(key.edges,key.edge_count,key.generation,auth.link_id,auth.deadline_ms));assert(presses(0x41)==1);
    fixture_incoming.push_back({1,{{0x04,0x46},2}});run_idle(2);
    assert(std::any_of(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==1&&tx.frame.size>1&&tx.frame.data[1]==0x47;}));
    bool front_ready=false;
    for(unsigned pass=0;pass<400&&!front_ready;++pass){
        fixture_complete_next(cec::TxResult::Pending,5);fixture_time+=100000;run_idle(1);
        for(const auto& report:hub.owned_snapshots())if(report.owner==member&&report.adapter==1)front_ready=report.discovery_generation>1&&!report.discovering;
    }
    if(!front_ready||!hub.snapshot().discovering||presses(1)||presses(2))std::fprintf(stderr,"lookup order: front_ready=%d discovering=%d first=%td later=%td cached=%td pending=%zu\n",front_ready,hub.snapshot().discovering,presses(1),presses(2),presses(0x41),fixture_pending.size());
    assert(front_ready&&hub.snapshot().discovering&&presses(1)==0&&presses(2)==0);
    fixture_complete_all();fixture_async_autocomplete=true;fixture_finish_discovery(hub,2);run_idle(8);
    assert(presses(1)==1&&presses(2)==1&&presses(0x41)==1);
    const auto first=std::find_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==0x6d;});
    const auto later=std::find_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==5&&tx.frame.size==2&&tx.frame.data[1]==0x04;});
    assert(first<later&&first->gpio==2&&later->gpio==5);
    fixture_send={};fixture_peer_address={};fixture_tick=100000;
}
static void transmission_only_rx_does_not_block_a_ready_lookup(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio%2?0:4;};
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,
        {{0,cec::Side::Front,1},{0,cec::Side::Back,2},{1,cec::Side::Front,5},{1,cec::Side::Back,6},
         {2,cec::Side::Front,-1},{2,cec::Side::Back,-1},{3,cec::Side::Front,-1},{3,cec::Side::Back,-1}},-1,-1};
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,profile)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.source=named(member,m::Side::back,"Source");context.audio=named(member,m::Side::back,"Source",1);assert(hub.submit_owned(context,auth));
    // The activity's own steps select its source's input.
    m::OwnedIntent route=context;route.kind=m::OwnedIntentKind::source_input;route.target=*context.source;assert(hub.submit_owned(route,auth));run_idle(2);
    fixture_tick=0;fixture_time+=130000000;fixture_async_autocomplete=false;fixture_sent.clear();
    // This real source-theft caller sends its directed Standby first and then
    // waits only for that transmission before restoring the selected input.
    fixture_incoming.push_back({2,{{0x8f,0x87,0,0,0x10},5}});fixture_incoming.push_back({2,{{0x8f,0x82,0x20,0},4}});run_idle(2);
    const auto pending_standby=[](){return std::any_of(fixture_pending.begin(),fixture_pending.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.destination()==8&&tx.frame.size==2&&tx.frame.data[1]==0x36;});};
    assert(pending_standby());
    fixture_send=[](int gpio,const cec::Frame& frame){
        if(gpio!=5||frame.size<2||frame.destination()!=0)return true;
        cec::Frame reply;reply.data[0]=frame.source();
        switch(frame.data[1]){
        case 0x83:reply={{0x0f,0x84,0,0,0},5};break;
        case 0x46:{reply.size=2;reply.data[1]=0x47;const char* text="WantedFront";while(*text)reply.data[reply.size++]=*text++;break;}
        case 0x8c:reply={{0x0f,0x87,0,0,0},5};break;
        default:return true;
        }
        fixture_incoming.push_back({gpio,reply});return true;
    };
    m::OwnedIntent key;key.kind=m::OwnedIntentKind::power;key.target=named(member,m::Side::front,"WantedFront",1);key.generation=1;key.on=true;
    assert(hub.submit_owned(key,auth).code==m::AdmissionCode::pending);
    m::OwnedIntent cached;cached.kind=m::OwnedIntentKind::key_edges;cached.target.port={group,member,0,m::Side::front};cached.generation=1;cached.edges[0]={0x41,true};cached.edges[1]={0x41,false};cached.edge_count=2;assert(hub.submit_key_edges(cached.edges,cached.edge_count,cached.generation,auth.link_id,auth.deadline_ms));
    fixture_incoming.push_back({1,{{0x04,0x46},2}});run_idle(2);
    assert(std::any_of(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==1&&tx.frame.size>1&&tx.frame.data[1]==0x47;}));
    bool ready=false;
    for(unsigned pass=0;pass<400&&!ready;++pass){
        fixture_complete_next(cec::TxResult::Pending,5);fixture_time+=100000;run_idle(1);
        for(const auto& report:hub.owned_snapshots())if(report.owner==member&&report.adapter==1)ready=report.discovery_generation>1&&!report.discovering;
    }
    assert(ready&&pending_standby());
    assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==5&&tx.frame.size==2&&tx.frame.data[1]==0x04;})==1);
    assert(std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==6&&tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==0x41;})==1);
    fixture_complete_all();fixture_async_autocomplete=true;run_idle(16);assert(fixture_pending.empty());
    fixture_send={};fixture_peer_address={};fixture_tick=100000;
}
static void raw_keys_resolve_current_role_on_sparse_adapter(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio==5?0:4;};
    const cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,
        {{0,cec::Side::Front,-1},{0,cec::Side::Back,-1},{1,cec::Side::Front,5},{1,cec::Side::Back,6},
         {2,cec::Side::Front,-1},{2,cec::Side::Back,-1},{3,cec::Side::Front,-1},{3,cec::Side::Back,-1}},-1,-1};
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,profile)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,1,m::Side::front};context.generation=1;context.selected=true;context.source=context.audio=named(member,m::Side::back,"Source",1);assert(hub.submit_owned(context,auth));
    auto edge=[&](uint8_t raw,bool down){m::OwnedIntent input;input.kind=m::OwnedIntentKind::key_edges;input.target.port={group,member,0,m::Side::front};input.generation=1;input.edges[0]={raw,down};input.edge_count=1;return hub.submit_key_edges(input.edges,input.edge_count,input.generation,auth.link_id,auth.deadline_ms);};
    const auto count=[&](uint8_t address,uint8_t opcode,uint8_t key=0){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.gpio==6&&tx.frame.destination()==address&&tx.frame.size>1&&tx.frame.data[1]==opcode&&(opcode!=0x44||(tx.frame.size==3&&tx.frame.data[2]==key));});};
    fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();
    assert(edge(0x61,true)&&count(4,0x44,0x44)==1);assert(edge(0x61,true)&&count(4,0x44,0x44)==1);
    assert(fixture_complete_next(cec::TxResult::Success,6));
    fixture_incoming.push_back({6,{{0x8f,0x84,0x20,0,4},5}});fixture_incoming.push_back({6,{{0x8f,0x87,0,0,0x10},5}});
    fixture_incoming.push_back({6,{{0x80,0x47,'S','o','u','r','c','e'},8}});run_idle(2);
    assert(count(4,0x44,0x44)==1&&count(8,0x44,0x44)==1&&count(8,0x44,0x46)==0);
    assert(edge(0x61,false)&&count(4,0x45)==0&&count(8,0x45)==1);
    fixture_complete_all();run_idle(2);
    assert(edge(0x61,true)&&count(8,0x44,0x46)==1);
    fixture_complete_all(cec::TxResult::Nack);run_idle(4);
    const auto presses=count(8,0x44,0x46),releases=count(8,0x45);
    assert(edge(0x61,true)&&count(8,0x44,0x46)==presses);assert(edge(0x61,false)&&count(8,0x45)==releases);
    fixture_complete_all();run_idle(2);
    assert(edge(4,true)&&edge(0x41,true));const auto before_audio_up=count(8,0x45);
    assert(edge(0x41,false)&&count(8,0x45)==before_audio_up);assert(edge(0x42,true));
    const auto queries=count(8,0x71);fixture_time+=600000;run_idle(3);assert(count(8,0x71)==queries);
    assert(edge(0x42,false)&&count(8,0x45)==before_audio_up);fixture_time+=600000;run_idle(3);assert(count(8,0x71)==queries+1);
    assert(edge(4,false)&&count(8,0x45)==before_audio_up+1);
    fixture_complete_all();fixture_async_autocomplete=true;run_idle(4);fixture_peer_address={};fixture_tick=100000;
}
// A lone key-up on a link without an input binding has nothing to release,
// because whatever ends a binding stops that link's holds first. The member
// accepts it as a no-op, with no owner IPC or frame, instead of rejecting it
// as stale, which closes the link. Presses and taps stay rejected.
static void release_without_binding_is_noop(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    const auto other_link=*m::LinkId::parse(std::string(32,'7'));
    const auto renewed_boot=*m::BootId::parse(std::string(32,'8'));
    const auto other_controller=*m::OctopusId::parse(std::string(32,'9'));
    const auto edges=[](HubService& hub,std::initializer_list<m::KeyEdge> list,m::LinkId on){
        std::array<m::KeyEdge,2> edge{};std::copy(list.begin(),list.end(),edge.begin());
        return hub.submit_key_edges(edge,static_cast<uint8_t>(list.size()),1,on,0);
    };
    const auto count=[](std::initializer_list<uint8_t> data){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){
        return tx.gpio==2&&tx.frame.size==data.size()+1&&std::equal(data.begin(),data.end(),tx.frame.data+1);});};
    {
        // A fresh link before any selection or context.
        HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
        assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
        fixture_tick=0;fixture_sent.clear();
        request_allocations=0;measure_request_allocations=true;
        const auto release=edges(hub,{{0x41,false}},link);
        measure_request_allocations=false;
        const auto press=edges(hub,{{0x41,true}},link),tap=edges(hub,{{0x41,true},{0x41,false}},link);
        std::printf("unbound link: release=%d press=%d tap=%d owner_allocations=%zu\n",static_cast<int>(release.code),static_cast<int>(press.code),static_cast<int>(tap.code),request_allocations);
        assert(release.code==m::AdmissionCode::accepted&&request_allocations==0);
        assert(press.code==m::AdmissionCode::stale&&tap.code==m::AdmissionCode::stale);
        run_idle(4);assert(fixture_sent.empty());
        fixture_tick=100000;
    }
    // A link fence, a new controller boot and a controller change each end
    // the binding of a link that holds a key, and stop that hold.
    for(int ending=0;ending<3;++ending){
        HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
        assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
        m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
        m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.config_revision=1;
        context.selected=true;context.source=context.audio=named(member,m::Side::back,"Source");assert(hub.submit_owned(context,auth));
        fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();
        assert(edges(hub,{{0x41,true}},link)&&count({0x44,0x41})==1);
        if(ending==0)assert(hub.fence_owned(controller,link));
        else if(ending==1){auto renewed=auth;renewed.controller_boot=renewed_boot;renewed.link_id=other_link;assert(hub.submit_owned(context,renewed));}
        else assert(hub.bind_owned_controller(other_controller,1,controller_boot)==ESP_OK);
        for(unsigned pass=0;pass<4;++pass){fixture_complete_all();run_idle(2);}
        // The hold has stopped: completed presses are not repeated.
        const auto presses=count({0x44,0x41}),releases=count({0x45});
        fixture_time+=1000000;for(unsigned pass=0;pass<4;++pass){fixture_complete_all();run_idle(2);}
        assert(count({0x44,0x41})==presses&&count({0x45})==releases);
        // The held key's release arrives late on the ended link.
        const auto late=edges(hub,{{0x41,false}},link);
        for(unsigned pass=0;pass<4;++pass){fixture_complete_all();run_idle(2);}
        std::printf("ending=%d late_release=%d presses=%td releases=%td after=%td/%td\n",ending,static_cast<int>(late.code),presses,releases,count({0x44,0x41}),count({0x45}));
        assert(late.code==m::AdmissionCode::accepted&&count({0x44,0x41})==presses&&count({0x45})==releases);
        assert(edges(hub,{{0x41,true}},link).code==m::AdmissionCode::stale);
        fixture_async_autocomplete=true;run_idle(2);fixture_tick=100000;
    }
}
static void independent_release_and_link_fencing(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.source=context.audio=named(member,m::Side::back,"Source");assert(hub.submit_owned(context,auth));
    unsigned authorizations=0;hub.set_owned_authorizer([&](const auto&){++authorizations;return true;});
    auto edge=[&](uint8_t raw,bool down){m::OwnedIntent input;input.kind=m::OwnedIntentKind::key_edges;input.target.port={group,member,0,m::Side::front};input.generation=1;input.edges[0]={raw,down};input.edge_count=1;return hub.submit_key_edges(input.edges,input.edge_count,input.generation,auth.link_id,auth.deadline_ms);};
    const auto volume=[](){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==0x41;});};
    fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();fixture_completed.clear();assert(edge(4,true)&&edge(0x41,true)&&volume()==1);
    assert(edge(4,false));const auto checked=authorizations;fixture_complete_all();run_idle(4);assert(volume()==2&&authorizations==checked);
    const auto epoch=hub.input_epoch();
    assert(hub.fence_owned(member,link)&&hub.input_epoch()==epoch);
    assert(hub.fence_owned(controller,*m::LinkId::parse(std::string(32,'7')))&&hub.input_epoch()==epoch);
    assert(hub.fence_owned(controller,link)&&hub.input_epoch()!=epoch);
    fixture_complete_all();run_idle(4);assert(volume()==2&&authorizations==checked);
    assert(std::count_if(fixture_completed.begin(),fixture_completed.end(),[](const auto& frame){return frame.size==3&&frame.data[1]==0x44&&frame.data[2]==0x41;})==1);
    // The fence ended the binding and its holds: a late press is rejected and
    // a late release has nothing to release.
    assert(!edge(0x41,true)&&edge(0x41,false)&&volume()==2);
    fixture_complete_all();fixture_async_autocomplete=true;run_idle(4);fixture_tick=100000;
}
static void link_fence_during_key_admission(bool stale_down){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization original{controller,controller_boot,boot,link,1,0},current=original;
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.source=context.audio=named(member,m::Side::back,"Source");
    assert(hub.submit_owned(context,original));
    m::OwnedIntent fresh;fresh.kind=m::OwnedIntentKind::key_edges;fresh.target.port=context.target.port;fresh.generation=1;fresh.edges[0]={0x41,true};fresh.edge_count=1;
    auto stale=fresh;stale.edges[0]={static_cast<uint8_t>(stale_down?4:0x41),stale_down};
    before_request_allocation=[&](){
            assert(hub.fence_owned(controller,link));
            current.link_id=*m::LinkId::parse(std::string(32,'7'));
            assert(!hub.submit_key_edges(fresh.edges,fresh.edge_count,fresh.generation,current.link_id,0)&&"A key cannot install a replacement connection context");
            assert(hub.submit_owned(context,current));
            assert(hub.submit_key_edges(fresh.edges,fresh.edge_count,fresh.generation,current.link_id,0));
    };
    fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();fixture_completed.clear();
    assert(hub.submit_key_edges(stale.edges,stale.edge_count,stale.generation,original.link_id,0));
    fixture_complete_all();run_idle(3);
    const auto presses=[](uint8_t raw){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.frame.size==3&&tx.frame.data[1]==0x44&&tx.frame.data[2]==raw;});};
    assert(presses(4)==0&&presses(0x41)==2);
    assert(std::none_of(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.frame.size==2&&tx.frame.data[1]==0x45;}));
    fresh.edges[0].down=false;
    assert(hub.submit_key_edges(fresh.edges,fresh.edge_count,fresh.generation,current.link_id,0));fixture_complete_all();run_idle(3);
    assert(fixture_completed.size()==3&&fixture_completed[0].data[1]==0x44&&fixture_completed[1].data[1]==0x44&&fixture_completed[2].data[1]==0x45);
    fixture_async_autocomplete=true;fixture_tick=100000;
}
static void link_fence_discards_pending_key_lookup(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.source=named(member,m::Side::front,"TV");context.audio=named(member,m::Side::back,"Late");
    assert(hub.submit_owned(context,auth));
    m::OwnedIntent key;key.kind=m::OwnedIntentKind::key_edges;key.target.port=context.target.port;key.generation=1;key.edges[0]={0x41,true};key.edge_count=1;

    fixture_tick=0;fixture_time+=130000000;fixture_async_autocomplete=false;fixture_sent.clear();fixture_completed.clear();
    assert(hub.submit_key_edges(key.edges,key.edge_count,key.generation,auth.link_id,auth.deadline_ms).code==m::AdmissionCode::pending);
    assert(hub.fence_owned(controller,link));
    auth.link_id=*m::LinkId::parse(std::string(32,'7'));assert(hub.submit_owned(context,auth));
    fixture_incoming.push_back({2,{{0x8f,0x84,0x20,0,4},5}});fixture_incoming.push_back({2,{{0x80,0x47,'L','a','t','e'},6}});
    fixture_complete_all();fixture_async_autocomplete=true;fixture_finish_discovery(hub,1);run_idle(4);
    assert(std::none_of(fixture_completed.begin(),fixture_completed.end(),[](const auto& frame){return frame.size==3&&frame.data[1]==0x44&&frame.data[2]==0x41;}));
    key.edges[1]={0x41,false};key.edge_count=2;assert(hub.submit_key_edges(key.edges,key.edge_count,key.generation,auth.link_id,auth.deadline_ms));run_idle(4);
    assert(std::count_if(fixture_completed.begin(),fixture_completed.end(),[](const auto& frame){return frame.destination()==8&&frame.size==3&&frame.data[1]==0x44&&frame.data[2]==0x41;})==1);
    fixture_tick=100000;
}
static void new_boot_context_replaces_old_routing_at_once(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);
    assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=7;context.selected=true;context.source=named(member,m::Side::back,"Source");
    assert(hub.submit_owned(context,auth));
    auth.controller_boot=*m::BootId::parse(std::string(32,'8'));auth.link_id=*m::LinkId::parse(std::string(32,'9'));
    context.generation=1;context.source=named(member,m::Side::front,"Late");
    fixture_peer_name=[](int gpio){return std::string(gpio==1?"Late":"Source");};
    fixture_tick=0;fixture_time+=130000000;fixture_async_autocomplete=false;fixture_sent.clear();fixture_completed.clear();
    // The new context applies although its source is not cached. A press waits
    // for that source and never reaches the one of the old context.
    assert(hub.submit_owned(context,auth));
    const std::array<m::KeyEdge,2> tap{{{4,true},{4,false}}};
    assert(hub.submit_key_edges(tap,2,1,auth.link_id,0).code==m::AdmissionCode::pending);
    assert(std::none_of(fixture_sent.begin(),fixture_sent.end(),[](const auto& frame){return frame.frame.size==3&&frame.frame.data[1]==0x44&&frame.frame.data[2]==4;}));
    fixture_complete_all();fixture_async_autocomplete=true;fixture_finish_discovery(hub,1);run_idle(4);
    const auto presses=[]{return std::count_if(fixture_completed.begin(),fixture_completed.end(),[](const auto& frame){return frame.destination()==0&&frame.size==3&&frame.data[1]==0x44&&frame.data[2]==4;});};
    assert(presses()==1);
    assert(hub.submit_key_edges(tap,2,1,auth.link_id,0));run_idle(4);assert(presses()==2);
    assert(std::none_of(fixture_completed.begin(),fixture_completed.end(),[](const auto& frame){return frame.destination()==4&&frame.size==3&&frame.data[1]==0x44&&frame.data[2]==4;}));
    fixture_peer_name={};fixture_tick=100000;
}
static void cold_audio_lookup_precedes_finite_switch_transmission(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.audio=named(member,m::Side::back,"Source");context.switch_device=named(member,m::Side::back,"WarmSwitch");context.input=3;assert(hub.submit_owned(context,auth));
    fixture_transmit=[](int gpio,const cec::Frame& frame){return (gpio==1?frame.destination()==0:frame.destination()==4||frame.destination()==8)?cec::TxResult::Success:cec::TxResult::Nack;};
    fixture_send=[](int gpio,const cec::Frame& frame){
        const auto peer=frame.destination();if(frame.size<2||(gpio==1?peer!=0:peer!=4&&peer!=8))return true;
        cec::Frame reply;reply.data[0]=(peer<<4)|frame.source();
        switch(frame.data[1]){
        case 0x83:reply.size=5;reply.data[0]=(peer<<4)|15;reply.data[1]=0x84;reply.data[2]=peer==8?0x20:peer?0x10:0;reply.data[3]=0;reply.data[4]=peer?4:0;break;
        case 0x46:{reply.size=2;reply.data[1]=0x47;const char* text=peer==8?"Source":peer?"WarmSwitch":"TV";while(*text)reply.data[reply.size++]=*text++;break;}
        case 0x8c:reply.size=5;reply.data[0]=(peer<<4)|15;reply.data[1]=0x87;break;
        default:return true;
        }fixture_incoming.push_back({gpio,reply});return true;
    };
    const auto input_count=[](){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[](const auto& tx){return tx.gpio==2&&tx.frame.destination()==4&&tx.frame.size==4&&tx.frame.data[1]==0x44&&tx.frame.data[2]==0x69&&tx.frame.data[3]==3;});};
    fixture_tick=0;fixture_time+=130000000;fixture_async_autocomplete=false;fixture_sent.clear();
    m::OwnedIntent down;down.kind=m::OwnedIntentKind::key_edges;down.target.port={group,member,0,m::Side::front};down.generation=1;down.edges[0]={0x41,true};down.edge_count=1;
    assert(hub.submit_key_edges(down.edges,down.edge_count,down.generation,auth.link_id,auth.deadline_ms));run_idle(1);
    // A valid OSD update replaces the formerly named audio record while its
    // raw hold remains registered. The explicit switch is now warm, while
    // its independent audio role must resolve through a cold lookup.
    fixture_incoming.push_back({2,{{0x40,0x47,'W','a','r','m','S','w','i','t','c','h'},12}});run_idle(2);
    m::OwnedIntent sw;sw.kind=m::OwnedIntentKind::switch_input;sw.target=*context.switch_device;sw.generation=1;sw.input=3;
    assert(hub.submit_owned(sw,auth).code==m::AdmissionCode::pending);
    if(input_count())std::fprintf(stderr,"finite switch sent before aggregate lookup: %td\n",input_count());
    assert(input_count()==0);
    fixture_async_autocomplete=true;fixture_complete_all();fixture_finish_discovery(hub,1);run_idle(8);assert(input_count()==1);
    down.edges[0].down=false;assert(hub.submit_key_edges(down.edges,down.edge_count,down.generation,auth.link_id,auth.deadline_ms));run_idle(4);assert(input_count()==1);
    fixture_send={};fixture_transmit={};fixture_tick=100000;
}
static void member_maintenance_finishes_key_cleanup(){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(boot);hub.set_coordinator_authority(false);assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
    m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;context.source=context.audio=named(member,m::Side::back,"Source");assert(hub.submit_owned(context,auth));
    m::OwnedIntent down;down.kind=m::OwnedIntentKind::key_edges;down.target.port={group,member,0,m::Side::front};down.generation=1;down.edges[0]={0x41,true};down.edge_count=1;
    const auto count=[](uint8_t opcode){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.gpio==2&&tx.frame.size>1&&tx.frame.data[1]==opcode;});};
    fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();assert(hub.submit_key_edges(down.edges,down.edge_count,down.generation,auth.link_id,auth.deadline_ms)&&count(0x44)==1);
    fixture_delay=[](){fixture_complete_next(cec::TxResult::Success);};
    assert(hub.begin_maintenance()==ESP_OK);fixture_delay={};fixture_complete_all();run_idle(4);
    hub.end_maintenance();fixture_async_autocomplete=true;run_idle(4);
    assert(count(0x44)==1);const auto releases=count(0x45);
    auto next=context;next.kind=m::OwnedIntentKind::activity;next.generation=2;assert(hub.submit_owned(next,auth));run_idle(32);
    if(releases!=1||hub.activity_setup_in_progress()||count(0x86)!=1)std::fprintf(stderr,"member maintenance: releases=%td setup=%d routes=%td ready=%d\n",releases,hub.activity_setup_in_progress(),count(0x86),hub.maintenance_ready());
    assert(releases==1&&!hub.activity_setup_in_progress()&&count(0x86)==1);
    fixture_complete_all();fixture_tick=100000;
}
// A press that still waits for its lookup ends when an update begins, as a hold
// does. A member never hears of its release: the main sends nothing to it until
// the update is over. Whenever a release does arrive, it finds nothing to end.
static void maintenance_discards_waiting_presses(bool remote){
    enum class Release {never,during,after};bool sent=false;
    for(const auto release:{Release::never,Release::during,Release::after}){
        fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;fixture_peer_name={};
        HubService hub;hub.set_system_identity(group,remote?member:controller);hub.set_boot_identity(boot);hub.set_coordinator_authority(!remote);
        assert(fixture_start(hub,1,2)==ESP_OK);
        if(remote){
            assert(hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
            m::OwnedAuthorization auth{controller,controller_boot,boot,link,1,0};
            m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.generation=1;context.selected=true;
            context.source=context.audio=named(member,m::Side::back,"Late");assert(hub.submit_owned(context,auth));
        }else{
            assert(hub.configure_scoped({{"Watch","","late","late","",0}},{{"late",named(controller,m::Side::back,"Late")}},{},controller,1)==ESP_OK);
            run_one_command();fixture_finish_discovery(hub);assert(fixture_select(hub,0));run_one_command();finish_local(hub);
        }
        const auto key=[&](bool down){
            if(!remote){assert(down?hub.press_key(4,true):hub.release_key(4));run_idle(1);return;}
            const auto result=hub.submit_key_edges({{{4,down},{}}},1,1,link,0);
            assert(result.code==(down&&!fixture_peer_name?m::AdmissionCode::pending:m::AdmissionCode::accepted));
        };
        const auto count=[](uint8_t opcode){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.gpio==2&&tx.frame.size>1&&tx.frame.data[1]==opcode;});};
        fixture_tick=0;fixture_time+=130000000;fixture_async_autocomplete=false;fixture_sent.clear();const auto scanned=hub.snapshot().discovery_generation;
        key(true);assert(!count(0x44));
        fixture_delay=[]{fixture_complete_next(cec::TxResult::Success);};
        assert(hub.begin_maintenance()==ESP_OK);fixture_delay={};fixture_complete_all();run_idle(1);assert(hub.maintenance_ready());
        if(release==Release::during)key(false);
        hub.end_maintenance();
        // The device that the press waited for answers the scan.
        fixture_peer_name=[](int gpio){return std::string(gpio==1?"TV":"Late");};
        fixture_async_autocomplete=true;fixture_complete_all();fixture_finish_discovery(hub,scanned);run_idle(200);
        if(release==Release::after)key(false);
        run_idle(20);
        if(count(0x44)||count(0x45)){
            std::fprintf(stderr,"%s, released %s: presses=%td releases=%td\n",remote?"member":"main",
                release==Release::never?"never":release==Release::during?"during maintenance":"after maintenance",count(0x44),count(0x45));
            sent=true;fixture_peer_name={};fixture_tick=100000;continue;
        }
        // The next press of the same button is a hold of its own.
        key(true);assert(count(0x44)>=1&&!count(0x45));key(false);run_idle(4);
        const auto presses=count(0x44);run_idle(20);assert(count(0x44)==presses&&count(0x45)==1);
        fixture_peer_name={};fixture_tick=100000;
    }
    assert(!sent&&"A press outlived the maintenance that it waited in");
}
// An abandoned update always gives control back. Its end needs no memory and no
// answer from a busy owner task, and does not end an update that begins after it.
static void maintenance_always_ends(){
    enum class Trouble {none,memory,busy,late_begin};bool stuck=false;
    for(const auto trouble:{Trouble::none,Trouble::memory,Trouble::busy,Trouble::late_begin}){
        fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
        HubService hub;hub.set_system_identity(group,controller);hub.set_boot_identity(boot);assert(fixture_start(hub,1,2)==ESP_OK);
        assert(hub.configure_scoped({{"Watch","","source","source","",0}},{{"source",named(controller,m::Side::back,"Source")}},{},controller,1)==ESP_OK);
        run_one_command();fixture_finish_discovery(hub);
        const auto end=[&]{
            const auto passes=fixture_reply_passes;
            fixture_no_memory_for_replies=trouble==Trouble::memory;if(trouble==Trouble::busy)fixture_reply_passes=0;
            hub.end_maintenance();
            fixture_no_memory_for_replies=false;fixture_reply_passes=passes;
        };
        assert(hub.begin_maintenance()==ESP_OK);run_idle(1);assert(hub.maintenance_ready());
        end();
        if(trouble==Trouble::late_begin){
            run_idle(4);fixture_late_reply=true;
            assert(hub.begin_maintenance()==ESP_ERR_TIMEOUT&&!fixture_late_reply);
        }else assert(hub.begin_maintenance()==ESP_OK);
        run_idle(4);assert(hub.maintenance_ready()&&hub.request_activity(0)!=ESP_OK);
        fixture_sent.clear();end();run_idle(4);
        const bool accepted=hub.request_activity(0)==ESP_OK;if(accepted){run_one_command();finish_local(hub);}
        if(hub.maintenance_ready()||hub.snapshot().current_activity!=0||fixture_sent.empty()){
            std::fprintf(stderr,"%s: ready=%d accepted=%d current=%d sent=%zu\n",trouble==Trouble::none?"no trouble":trouble==Trouble::memory?"no memory":trouble==Trouble::busy?"busy owner":"late begin",
                hub.maintenance_ready(),accepted,hub.snapshot().current_activity,fixture_sent.size());
            stuck=true;
        }
    }
    assert(!stuck&&"An Amity stayed in maintenance after its end");
}
static void distinct_activity_ids_with_identical_equipment(bool remote){
    fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
    fixture_peer_address=[](int gpio)->uint8_t{return gpio%2?0:4;};
    HubService primary;primary.set_system_identity(group,controller);primary.set_boot_identity(boot);assert(fixture_start(primary,1,2)==ESP_OK);auto* primary_task=latest_task;
    std::unique_ptr<HubService> other;FakeTask* other_task=nullptr;
    const auto other_boot=*m::BootId::parse("77777777777777777777777777777777");
    std::vector<uint64_t> delivered_generations;
    if(remote){
        other=std::make_unique<HubService>();other->set_system_identity(group,member);other->set_boot_identity(other_boot);other->set_coordinator_authority(false);
        assert(fixture_start(*other,3,4)==ESP_OK);other_task=latest_task;assert(other->bind_owned_controller(controller,1,boot)==ESP_OK);fixture_finish_discovery(*other);
        other->set_owned_observer([&](const auto& report){assert(primary.update_owned_snapshot(report));});
    }
    const auto sender=[&](const m::OwnedIntent& intent){
        assert(other&&intent.target.port.octopus_id==member);if(intent.kind==m::OwnedIntentKind::activity)delivered_generations.push_back(intent.generation);
        auto* previous=latest_task;latest_task=other_task;m::OwnedAuthorization auth{controller,boot,other_boot,link,1,0};
        const auto result=(intent.kind==m::OwnedIntentKind::key_edges?other->submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):other->submit_owned(intent,auth));latest_task=previous;
        return result.code==m::AdmissionCode::accepted||result.code==m::AdmissionCode::pending;
    };
    latest_task=primary_task;
    const std::vector<Activity> activities{{"First activity","display","source","source","",0},
                                           {"Second activity","display","source","source","",0}};
    assert(primary.configure_scoped(activities,{{"display",named(remote?member:controller,m::Side::front,"TV")},{"source",named(remote?member:controller,m::Side::back,"Source")}},sender,controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(primary);
    const auto finish=[&](int selected){for(unsigned pass=0;pass<96;++pass){
        if(other){latest_task=other_task;run_idle(1);}latest_task=primary_task;run_idle(1);
        if(primary.snapshot().current_activity==selected&&!primary.activity_setup_in_progress()&&(!other||!other->activity_setup_in_progress())&&fixture_pending.empty())return;
    }assert(false&&"Identical-equipment selection did not finish its original recipe");};
    const auto count=[&](uint8_t opcode,uint8_t operand=0){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.frame.size>1&&tx.frame.data[1]==opcode&&(opcode!=0x44||(tx.frame.size==3&&tx.frame.data[2]==operand));});};
    fixture_tick=0;assert(primary.request_activity(0)==ESP_OK);finish(0);
    const auto first_generation=primary.activity_generation();
    const auto owner_first_generation=other?other->activity_generation():first_generation;
    const auto first_wire_generation=delivered_generations.empty()?0:delivered_generations.back();
    fixture_sent.clear();assert(primary.request_activity(1)==ESP_OK);finish(1);
    const auto second_generation=primary.activity_generation();
    assert(second_generation!=first_generation&&count(0x04)==0&&count(0x44,0x6d)==0&&count(0x86)==1);
    if(other)assert(other->activity_generation()!=owner_first_generation&&delivered_generations.back()!=first_wire_generation);
    const auto second_wire_generation=delivered_generations.empty()?0:delivered_generations.back();
    fixture_sent.clear();assert(primary.request_activity(1)==ESP_OK);finish(1);
    assert(primary.activity_generation()==second_generation&&count(0x04)==1&&count(0x44,0x6d)==1&&count(0x86)==1);
    if(other)assert(delivered_generations.back()!=second_wire_generation);
    assert(primary.request_activity(-1)==ESP_OK);finish(-1);latest_task=primary_task;fixture_peer_address={};fixture_tick=100000;
}
int main(){compact_keys_and_quiet_publication();member_selection_refreshes_projection_without_discovery();scoped_audio_fallback_chooses_display_owner();volume_belongs_to_the_audio_device();for(bool remote_owner:{false,true})audio_keys_use_audio_or_display(remote_owner);accepted_reports_count_before_the_owner_merges_them();removed_owner_snapshots_release_capacity();replaced_key_owners_reuse_slots();cold_audio_lookup_precedes_finite_switch_transmission();member_maintenance_finishes_key_cleanup();for(bool remote:{false,true})maintenance_discards_waiting_presses(remote);maintenance_always_ends();raw_keys_resolve_current_role_on_sparse_adapter();release_without_binding_is_noop();independent_release_and_link_fencing();for(bool down:{false,true})link_fence_during_key_admission(down);link_fence_discards_pending_key_lookup();new_boot_context_replaces_old_routing_at_once();for(bool remote:{false,true})distinct_activity_ids_with_identical_equipment(remote);cold_lookup_waiters_resume_in_arrival_order();transmission_only_rx_does_not_block_a_ready_lookup();local_activity_frames();first_matching_osd();startup_discards_keys();observation_pressure();owner_keys();cec_ack_controls_hold();playback_follows_delivered_presses();queued_request_lifetime();every_adapter();explicit_scan_reaches_member_during_selection();remote_receiver_parity();configuration_preserves_discovery();activity_finishes_after_source_tx_without_peer_status();for(int next:{-1,0,1})for(bool looking_up:{false,true})selection_replaces_a_waiting_start(next,looking_up);std::puts("FIFO cold-lookup resumption with responsive cached keys/RX, explicit owner start/standby frames, queued request lifetime, CEC ACK-based hold lifecycle, first OSD match, startup taps, observation pressure, removed-owner snapshot cleanup/capacity reuse, independent owner keys, authorization, and all-adapter discovery passed");}
