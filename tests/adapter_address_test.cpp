// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// The HDMI address an adapter gives itself on its Display side. It is the
// address of the display's or receiver's input that the adapter is plugged
// into, and only the devices behind the adapter can tell it. Until one does,
// the saved default stands in.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;using amity::Activity;
constexpr int off=-1;constexpr uint16_t unknown=0xffff;

// A device that is off at the wall, or asleep and deaf to everything.
static void silence(Device& device){device.port->address=15;device.port->engine.set_address(15);}
static void wake(Device& device){attached(device);}
static void say_address(Device& device){say(device,physical_report(device));}
static void say_active(Device& device){say(device,active_source(device.address,device.physical));}
// Its address, and its name when somebody asks for it.
static void report(Theater& t,Device& device,uint16_t physical){device.physical=physical;wake(device);say_address(device);t.run_ms(3000);}

struct Address {uint16_t selected,detected;};
// What the settings page shows for one adapter.
static Address shown(const Amity& amity,uint8_t adapter){
    const auto row=amity.hub.adapter_runtime_snapshot().at(adapter);
    return {row.effective_front_physical.value_or(unknown),row.observed_front_physical.value_or(unknown)};
}
static bool shows(const Amity& amity,uint8_t adapter,uint16_t selected,uint16_t detected){
    const auto address=shown(amity,adapter);
    if(address.selected!=selected||address.detected!=detected)std::fprintf(stderr,"adapter %u selected %04x detected %04x\n",adapter,address.selected,address.detected);
    return address.selected==selected&&address.detected==detected;
}
static unsigned announced(int gpio,uint16_t physical){return count(gpio,{0x84,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical),4});}
static unsigned claimed_display(int gpio,uint16_t physical){return count(gpio,{0x82,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical)});}
// TV - adapter - receiver with a player, all on TV input 2. Nothing behind
// the adapter answers while Amity starts.
static std::vector<Line> behind_the_tv(){
    std::vector<Line> out(2);
    out[0].gpios={1};out[0].devices={{"TV",0,0,0}};
    out[1].gpios={2};out[1].devices={{"Receiver",5,0x2000,5},{"Player",4,0x2100,4}};
    for(auto& device:out[1].devices)silence(device);
    return out;
}
static void configure(Theater& t,const Amity& amity){
    t.configure({{"Watch","tv","player","receiver","",0},{"Radio","tv","","receiver","",0}},{{"tv",amity.name(0,m::Side::front,"TV")},
        {"player",amity.name(0,m::Side::back,"Player")},{"receiver",amity.name(0,m::Side::back,"Receiver")}});
}
static void boot_silent(Theater& t){
    silence(lines[1].devices[0]);silence(lines[1].devices[1]);
    t.add_main({{1,2}});configure(t,*t.main);t.boot();
    CHECK(shows(*t.main,0,0x1000,unknown));CHECK(announced(1,0x1000)==1);
}
static uint32_t scans(const Theater& t){return t.main->hub.snapshot().discovery_generation;}

// A start's own search finds the player. It must already announce the
// player's input to the TV, and never the default.
static void found_by_a_start(){
    for(const unsigned seed:{1u,2u,3u}){
        Theater t(behind_the_tv(),seed);boot_silent(t);t.run_ms(125000);
        for(auto& device:lines[1].devices)wake(device);
        t.select(0);
        CHECK(claimed_display(1,0x1000)==0&&claimed_display(1,0x2000)>=1);CHECK(announced(1,0x2000)==1);
        CHECK(lines[0].route==0x2000&&lines[0].device("TV").on&&lines[1].device("Player").on);
        CHECK(shows(*t.main,0,0x2000,0x2000));
        t.select(off);t.select(0);CHECK(lines[0].route==0x2000);
    }
}
// The devices finish starting after Amity did and announce themselves, so no
// start needs a search any more.
static void announced_later(){
    for(const bool active:{false,true}){
        Theater t(behind_the_tv());boot_silent(t);passed.clear();
        auto& receiver=lines[1].device("Receiver");wake(receiver);
        if(active)say_active(receiver);else say_address(receiver);
        t.run_ms(1500);
        CHECK(shows(*t.main,0,0x2000,0x2000));CHECK(announced(1,0x2000)==1&&claimed_display(1,0x2000)==0);
        const auto before=scans(t);report(t,lines[1].device("Player"),0x2100);
        t.select(0);CHECK(scans(t)==before);CHECK(lines[0].route==0x2000&&claimed_display(1,0x1000)==0);
        CHECK(shows(*t.main,0,0x2000,0x2000));
    }
    // Until a scan ends, a device without a name could be another adapter.
    Theater t(behind_the_tv());boot_silent(t);
    auto& receiver=lines[1].device("Receiver");receiver.answers_name=false;
    report(t,receiver,0x2000);CHECK(shown(*t.main,0).selected==0x1000);t.scan();CHECK(shows(*t.main,0,0x2000,0x2000));
}
// Everything behind the receiver knows a longer address than the receiver,
// and is often up first.
static void player_before_receiver(){
    for(const bool scanned:{false,true}){
        Theater t(behind_the_tv());boot_silent(t);
        auto& player=lines[1].device("Player");auto& receiver=lines[1].device("Receiver");
        if(scanned){wake(player);t.scan();}else report(t,player,0x2100);
        CHECK(shows(*t.main,0,0x2100,0x2100));
        report(t,receiver,0x2000);CHECK(shows(*t.main,0,0x2000,0x2000));
        // It stays there, whatever answers a later scan or none does.
        silence(receiver);t.scan();CHECK(shows(*t.main,0,0x2000,0x2100));
        silence(player);t.scan();CHECK(shows(*t.main,0,0x2000,unknown));
        report(t,player,0x2100);CHECK(shown(*t.main,0).selected==0x2000);
    }
}
// While the TV is off a receiver can number its inputs as if it were the TV.
// Its player then reports 1.0.0.0 first, and corrects itself later.
static void corrected_report(){
    for(const bool receiver_first:{false,true})for(const bool lost_connection:{false,true}){
        Theater t(behind_the_tv());boot_silent(t);
        auto& player=lines[1].device("Player");auto& receiver=lines[1].device("Receiver");
        report(t,player,0x1000);CHECK(shows(*t.main,0,0x1000,0x1000));
        if(receiver_first)report(t,receiver,0x2000);
        if(lost_connection)report(t,player,0xffff);
        CHECK(shown(*t.main,0).selected==0x1000);
        report(t,player,0x2100);
        if(!receiver_first)report(t,receiver,0x2000);
        CHECK(shown(*t.main,0).selected==0x2000);
    }
    // What the others told can be as outdated as its own report was: the player
    // sleeps on when the receiver renumbers its inputs, or moves to TV input 3.
    for(const uint16_t before:{0x1000,0x2000}){
        Theater t(behind_the_tv());boot_silent(t);
        auto& player=lines[1].device("Player");auto& receiver=lines[1].device("Receiver");
        report(t,receiver,before);report(t,player,static_cast<uint16_t>(before|0x0100));CHECK(shown(*t.main,0).selected==before);
        const auto now=static_cast<uint16_t>(before+0x1000);
        report(t,receiver,now);CHECK(shows(*t.main,0,now,now));
        report(t,player,static_cast<uint16_t>(now|0x0100));CHECK(shown(*t.main,0).selected==now);
    }
    // Of several devices ahead of its new input, the nearest to the adapter counts.
    {
        auto wired=behind_the_tv();wired[1].devices.push_back({"Switch",3,0x2100,6});
        Theater t(std::move(wired));silence(lines[1].devices[2]);boot_silent(t);
        report(t,lines[1].device("Player"),0x1000);report(t,lines[1].device("Switch"),0x2100);report(t,lines[1].device("Receiver"),0x2000);
        CHECK(shown(*t.main,0).selected==0x1000);report(t,lines[1].device("Player"),0x2110);CHECK(shows(*t.main,0,0x2000,0x2000));
    }
    // A known device that takes the display is not asked where it is.
    Theater t(behind_the_tv());boot_silent(t);auto& player=lines[1].device("Player");
    report(t,player,0x1000);player.physical=0x2100;say_active(player);t.run_ms(3000);CHECK(shows(*t.main,0,0x2100,0x2100));
}
// Once a device told the address, a device that names another input does not
// change it. An address told while Amity starts stays whatever happens.
static void stays_after_detection(){
    {
        Theater t(behind_the_tv());boot_silent(t);
        report(t,lines[1].device("Receiver"),0x2000);report(t,lines[1].device("Player"),0x1000);
        CHECK(shown(*t.main,0).selected==0x2000);t.scan();CHECK(shown(*t.main,0).selected==0x2000);
    }
    {
        Theater t(behind_the_tv());silence(lines[1].device("Receiver"));wake(lines[1].device("Player"));
        t.add_main({{1,2}});configure(t,*t.main);t.boot();CHECK(shows(*t.main,0,0x2100,0x2100));
        report(t,lines[1].device("Receiver"),0x2000);report(t,lines[1].device("Player"),0x1000);
        CHECK(shows(*t.main,0,0x2100,0x2100));t.scan();CHECK(shows(*t.main,0,0x2100,0x1000));
    }
    { // 1.0.0.0 can be the truth.
        Theater t(behind_the_tv());boot_silent(t);passed.clear();
        report(t,lines[1].device("Receiver"),0x1000);CHECK(shows(*t.main,0,0x1000,0x1000));CHECK(announced(1,0x1000)==0);
        report(t,lines[1].device("Player"),0x2000);CHECK(shown(*t.main,0).selected==0x1000);
    }
}
// The activity that is on has already shown the TV the default's input.
static void during_an_activity(){
    for(const int activity:{0,1}){
        Theater t(behind_the_tv());boot_silent(t);t.select(activity);CHECK(lines[0].route==0x1000);
        passed.clear();report(t,lines[1].device("Receiver"),0x2000);
        CHECK(announced(1,0x2000)==1&&claimed_display(1,0x2000)==1);CHECK(lines[0].route==0x2000);
        CHECK(t.main->hub.snapshot().current_activity==activity&&lines[0].device("TV").on);
        t.select(off);
    }
    Theater t(behind_the_tv());boot_silent(t);t.select(1);t.select(off);passed.clear();
    report(t,lines[1].device("Receiver"),0x2000);CHECK(announced(1,0x2000)==1&&claimed_display(1,0x2000)==0);
}
// A source on the Display side is on another input. The late address is told,
// but must not take the display from that source.
static void source_ahead_of_the_adapter(){
    for(const char* source:{"Console","TV"}){
        auto wired=behind_the_tv();wired[0].devices.push_back({"Console",8,0x3000,4});
        Theater t(std::move(wired));t.add_main({{1,2}});
        t.configure({{"Play","tv","source","","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"source",t.main->name(0,m::Side::front,source)}});
        for(auto& device:lines[1].devices)silence(device);
        t.boot();CHECK(shows(*t.main,0,0x1000,unknown));
        t.select(0);const auto route=lines[0].device(source).physical;CHECK(lines[0].route==route);
        passed.clear();report(t,lines[1].device("Receiver"),0x2000);CHECK(shows(*t.main,0,0x2000,0x2000));
        CHECK(announced(1,0x2000)==1&&claimed_display(1,0x2000)==0);CHECK(lines[0].route==route);
    }
}
// An added Amity applies its own adapters' addresses and tells the main.
static void on_an_added_amity(){
    Theater t(behind_the_tv());for(auto& device:lines[1].devices)silence(device);
    t.add_main({{31,32}});t.add_member({{1,2}});configure(t,*t.member);t.boot();CHECK(shows(*t.member,0,0x1000,unknown));
    t.select(1);CHECK(lines[0].route==0x1000);report(t,lines[1].device("Receiver"),0x2000);
    CHECK(shows(*t.member,0,0x2000,0x2000));CHECK(lines[0].route==0x2000);
    bool told=false;
    for(const auto& report:t.main->hub.owned_snapshots())if(report.owner==t.member_id&&report.adapter==0)told=report.front_physical_address==0x2000;
    CHECK(told);
}

// TV - adapter 0 - receiver on TV input 1 with a streamer. Every further
// adapter isolates a console on one of the receiver's inputs from 2 on, and
// the consoles sleep while Amity starts. Line 1 is the receiver's.
static std::vector<Line> isolated(unsigned consoles,uint8_t streamer,uint16_t receiver=0x1000){
    std::vector<Line> out(2+consoles);
    out[0].gpios={1};out[0].devices={{"TV",0,0,0}};
    out[1].gpios={2};out[1].devices={{"Receiver",5,receiver,5}};
    if(streamer!=15)out[1].devices.push_back({"Streamer",streamer,static_cast<uint16_t>(receiver|0x0100),4});
    for(unsigned n=0;n<consoles;++n){
        out[1].gpios.push_back(static_cast<int>(2*n+3));out[n+2].gpios={static_cast<int>(2*n+4)};
        out[n+2].devices={{"NintendoSwitch",4,static_cast<uint16_t>(receiver|(n+2)<<8),4}};
    }
    return out;
}
static Device& console(unsigned n=0){return lines[n+2].devices[0];}
struct Isolated {
    Theater t;unsigned consoles;bool split;
    Isolated(unsigned count,uint8_t streamer,bool two_amities=false,unsigned seed=1,uint16_t receiver=0x1000):t(isolated(count,streamer,receiver),seed),consoles(count),split(two_amities){
        for(unsigned n=0;n<consoles;++n)silence(console(n));
        std::vector<std::pair<int,int>> all{{1,2}},rest;
        for(unsigned n=0;n<consoles;++n)(split?rest:all).push_back({static_cast<int>(2*n+3),static_cast<int>(2*n+4)});
        t.add_main(all);if(split)t.add_member(rest);
        configure();
    }
    void configure(){
        std::vector<Activity> activities{{"Stream","tv","streamer","receiver","",0}};
        std::vector<m::ScopedSelector> names{{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")},{"streamer",t.main->name(0,m::Side::back,"Streamer")}};
        for(unsigned n=0;n<consoles;++n){
            const auto key="console"+std::to_string(n);names.push_back({key,owner().name(adapter(n),m::Side::back,"NintendoSwitch")});
            activities.push_back({"Play "+key,"tv",key,"receiver","",0});
        }
        t.configure(std::move(activities),std::move(names));
    }
    const Amity& owner()const{return split?*t.member:*t.main;}
    uint8_t adapter(unsigned n)const{return static_cast<uint8_t>(split?n:n+1);}
};

// An adapter's own address can be its default, so for another adapter it is no
// report. Here everything is on TV input 2.
static void guess_of_another_adapter(){
    for(const bool split:{false,true})for(const unsigned seed:{1u,2u}){
        Isolated room(1,15,split,seed,0x2000);auto& t=room.t;auto& receiver=lines[1].device("Receiver");silence(receiver);t.boot();
        CHECK(shown(room.owner(),room.adapter(0)).selected==0x1000);CHECK(shows(*t.main,0,0x1000,unknown));
        t.scan();CHECK(shows(*t.main,0,0x1000,unknown));
        report(t,receiver,0x2000);CHECK(shows(*t.main,0,0x2000,0x2000));
        // Nor is it a device ahead of one that corrects itself.
        report(t,receiver,0x1100);CHECK(shows(*t.main,0,0x1100,0x1100));
    }
    // Only the Amity at the TV restarts, so the other's adapter answers its first scan.
    for(const bool silent:{false,true}){
        Isolated room(1,15,true,1,0x2000);auto& t=room.t;auto& receiver=lines[1].device("Receiver");t.boot();
        if(silent)silence(receiver);
        t.lose_link();t.restart_main();room.configure();t.restore_link();t.boot();
        if(silent){CHECK(shows(*t.main,0,0x1000,unknown));report(t,receiver,0x2000);}
        CHECK(shows(*t.main,0,0x2000,0x2000));
    }
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"found-by-a-start",found_by_a_start},{"announced-later",announced_later},{"player-before-receiver",player_before_receiver},
        {"corrected-report",corrected_report},{"stays-after-detection",stays_after_detection},{"during-an-activity",during_an_activity},
        {"source-ahead-of-the-adapter",source_ahead_of_the_adapter},{"on-an-added-amity",on_an_added_amity},{"guess-of-another-adapter",guess_of_another_adapter}});
}
