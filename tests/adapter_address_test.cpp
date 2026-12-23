// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// The HDMI address an adapter gives itself on its Display side. It is the
// address of the display's or receiver's input that the adapter is plugged
// into, and only the devices behind the adapter can tell it. Until one does,
// the saved default stands in, unless a device on the Display side has it.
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
static unsigned sent(int gpio,uint8_t op){
    return static_cast<unsigned>(std::count_if(passed.begin(),passed.end(),[&](const Passed& one){return one.gpio==gpio&&one.frame.size>1&&one.frame.data[1]==op;}));
}
static unsigned claimed_display(int gpio,uint16_t physical){return count(gpio,{0x82,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical)});}
// Another adapter's list of the devices on its Source side.
static bool lists(const Amity& amity,uint8_t adapter,const std::string& name){
    for(const auto& report:amity.hub.owned_snapshots())if(report.owner==amity.id&&report.adapter==adapter)
        for(const auto& device:report.devices)if(device.side==m::Side::back&&device.osd_name==name)return true;
    return false;
}

static bool ready(const Amity& amity,uint8_t adapter){
    for(const auto& report:amity.hub.owned_snapshots())if(report.owner==amity.id&&report.adapter==adapter)return report.ready;
    return false;
}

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
    // A device without a name counts too. Until it tells its vendor ID, or that
    // it has none, or had the time for it, it could be another adapter.
    for(const auto answer:{VendorId::tells,VendorId::refuses,VendorId::ignores})for(const bool scanned:{false,true}){
        Theater t(behind_the_tv());boot_silent(t);
        auto& receiver=lines[1].device("Receiver");receiver.answers_name=false;receiver.answers_vendor=answer;
        if(scanned){wake(receiver);t.scan();}else report(t,receiver,0x2000);
        if(answer!=VendorId::ignores||scanned)CHECK(shows(*t.main,0,0x2000,0x2000));
        else CHECK(shown(*t.main,0).selected==0x1000);
        t.run_ms(9000);CHECK(shows(*t.main,0,0x2000,0x2000));CHECK(announced(1,0x2000)==1);
    }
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
    // The activities switch the receiver on and off and reach its volume.
    void works(int activity=0){
        auto& receiver=lines[1].device("Receiver");
        t.select(activity);CHECK(receiver.on&&lines[0].device("TV").on);
        passed.clear();latest_task=t.main->task;CHECK(t.main->hub.press_key(0x41));t.run_ms(500);
        CHECK(count(2,{0x44,0x41})==1);
        t.select(off);CHECK(!receiver.on);
    }
};

// The README's example: the console never answers while Amity starts.
static void receiver_stays(){
    for(const uint8_t streamer:{4,15})for(const bool split:{false,true}){
        Isolated room(1,streamer,split);auto& t=room.t;t.boot();
        CHECK(lists(*t.main,0,"Receiver"));CHECK(shows(room.owner(),room.adapter(0),unknown,unknown));CHECK(announced(3,0x1000)==0);
        room.works();room.works(1);
        t.scan();CHECK(lists(*t.main,0,"Receiver"));room.works();
        // After the cooldown a start searches for what is missing.
        t.run_ms(125000);room.works(1);room.works();CHECK(lists(*t.main,0,"Receiver"));
        CHECK(address_of(3)!=15&&announced(3,0x1000)==0);
    }
}
static void several_consoles(){
    for(const unsigned consoles:{2u,3u})for(const bool split:{false,true}){
        Isolated room(consoles,4,split);auto& t=room.t;t.boot();
        for(unsigned n=0;n<consoles;++n)CHECK(shows(room.owner(),room.adapter(n),unknown,unknown));
        room.works();
        // One console's address is only its own adapter's.
        report(t,console(1),0x1300);CHECK(shows(room.owner(),room.adapter(1),0x1300,0x1300));CHECK(shows(room.owner(),room.adapter(0),unknown,unknown));
        room.works();room.works(1);room.works(2);t.select(2);CHECK(lines[1].route==0x1300);
    }
}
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
// The receiver starts after Amity. It announces itself, or only answers.
static void receiver_later(){
    for(const bool announces:{true,false})for(const uint8_t streamer:{4,15})for(const unsigned seed:{1u,2u}){
        Isolated room(1,streamer,false,seed);auto& t=room.t;auto& receiver=lines[1].device("Receiver");silence(receiver);t.boot();
        CHECK(shown(room.owner(),1).selected==0x1000);CHECK(!lists(*t.main,0,"Receiver"));
        t.run_ms(125000);
        if(announces)report(t,receiver,0x1000);else wake(receiver);
        room.works();CHECK(lists(*t.main,0,"Receiver"));CHECK(shows(room.owner(),1,unknown,unknown));
        passed.clear();t.scan();CHECK(lists(*t.main,0,"Receiver"));CHECK(sent(3,0x84)==0);room.works();
    }
}
// A console that wakes up tells the address. Its activity then selects the
// receiver's input for it, also when the activity was already on.
static void console_wakes(){
    for(const bool split:{false,true})for(const bool active:{false,true})for(const bool started:{false,true}){
        Isolated room(1,8,split);auto& t=room.t;t.boot();lines[1].route=0x1100;
        if(started){t.select(1);CHECK(lines[1].route==0x1100&&lines[0].route==0x1000);}
        passed.clear();wake(console());console().on=true;
        if(active)say_active(console());else say_address(console());
        t.run_ms(3000);
        CHECK(shows(room.owner(),room.adapter(0),0x1200,0x1200));CHECK(announced(3,0x1200)>=1);
        if(!started){CHECK(claimed_display(3,0x1200)==0);t.select(1);}
        CHECK(lines[1].route==0x1200&&lines[0].device("TV").on&&lines[1].device("Receiver").on&&console().on);
        CHECK(claimed_display(3,0x1000)==0);
        t.select(off);room.works();
    }
}
// The receiver is one device, also for an activity that reaches it through the
// adapter without an address. It stays on from one activity to the next. Both
// adapters must know of each other for that, whichever Amity starts first.
static void one_receiver_through_two_adapters(){
    for(const int gap:{-1,0,3000})for(const uint8_t streamer:{4,15}){ // One Amity, or two that start this far apart.
        Theater t(isolated(1,streamer));silence(console());const bool split=gap>=0;const uint8_t adapter=split?0:1;
        const auto apply=[&]{
            std::vector<Activity> activities{{"Stream","tv","","receiver","",0}};
            std::vector<m::ScopedSelector> names{{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")}};
            if(!split||t.member){
                const Amity& other=split?*t.member:*t.main;activities.push_back({"Play","tv","console","same receiver","",0});
                names.push_back({"console",other.name(adapter,m::Side::back,"NintendoSwitch")});names.push_back({"same receiver",other.name(adapter,m::Side::front,"Receiver")});
            }
            t.configure(std::move(activities),std::move(names));
        };
        if(split)t.add_main({{1,2}});else t.add_main({{1,2},{3,4}});
        if(gap>0){apply();t.run_ms(gap);}
        if(split)t.add_member({{3,4}});
        apply();t.boot();t.run_ms(2000);
        const Amity& other=split?*t.member:*t.main;auto& receiver=lines[1].device("Receiver");
        for(const bool awake:{false,true}){
            if(awake)report(t,console(),0x1200);
            CHECK(shown(other,adapter).selected==(awake?0x1200:unknown));t.select(0);CHECK(receiver.on);
            for(const int activity:{1,0,1}){const auto standbys=receiver.standbys;t.select(activity);CHECK(receiver.on&&receiver.standbys==standbys);}
            t.select(off);CHECK(!receiver.on);
        }
    }
}
// A soundbar has TV input 1. The adapter on input 3 has no source that
// answers, so it has no address, yet its activities still use the TV. The TV
// must also be known to be the one that the adapter on input 2 is plugged into.
static void display_without_address(){
    for(const int gap:{-1,0,3000})for(const bool soundbar_later:{false,true}){ // One Amity, or two that start this far apart.
        const bool split=gap>=0;std::vector<Line> wired(3);
        wired[0].gpios={1,3};wired[0].devices={{"TV",0,0,0},{"Soundbar",5,0x1000,5}};
        wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
        wired[2].gpios={4};wired[2].devices={{"Console",4,0x3000,4}};
        Theater t(std::move(wired));silence(lines[2].devices[0]);
        if(soundbar_later)silence(lines[0].device("Soundbar"));
        if(split)t.add_main({{1,2}});else t.add_main({{1,2},{3,4}});
        if(gap>0){t.configure({{"Watch","tv","","","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")}});t.run_ms(gap);}
        if(split)t.add_member({{3,4}});
        const Amity& other=split?*t.member:*t.main;const uint8_t adapter=split?0:1;
        t.configure({{"Watch","tv","player","","",0},{"Play","same tv","console","","",0}},
            {{"tv",t.main->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")},
             {"same tv",other.name(adapter,m::Side::front,"TV")},{"console",other.name(adapter,m::Side::back,"Console")}});
        t.boot();t.run_ms(2000);auto& tv=lines[0].device("TV");
        // The TV answers the scan first. The default waits for the whole scan.
        if(!soundbar_later)CHECK(announced(3,0x1000)==0);
        if(soundbar_later){CHECK(shown(other,adapter).selected==0x1000);report(t,lines[0].device("Soundbar"),0x1000);}
        CHECK(shows(other,adapter,unknown,unknown));CHECK(address_of(3)!=15&&ready(other,adapter));
        for(const int activity:{0,1,0,1}){
            const auto standbys=tv.standbys;t.select(activity);
            CHECK(tv.on&&tv.standbys==standbys);CHECK(lines[0].route==0x2000);CHECK(claimed_display(3,0x1000)==0);
        }
        t.select(off);CHECK(!tv.on);t.select(1);CHECK(tv.on);
        report(t,lines[2].devices[0],0x3000);CHECK(lines[0].route==0x3000);
    }
}
// Two TVs, each with the same soundbar on input 1 and one adapter of each
// Amity. An adapter without an address does not make the TVs look like one: the
// TV that the next activity does not use goes off.
static void two_displays_without_address(){
    for(const unsigned seed:{1u,2u}){
        std::vector<Line> wired(6);
        for(const int tv:{0,1}){
            wired[tv].gpios={4*tv+1,4*tv+3};wired[tv].devices={{"TV",0,0,0},{"Soundbar",5,0x1000,5}};
            for(const int input:{0,1}){auto& line=wired[2+2*tv+input];line.gpios={4*tv+2*input+2};line.devices={{"Player",4,static_cast<uint16_t>((input+2)<<12),4}};}
        }
        Theater t(std::move(wired),seed);silence(lines[2].devices[0]);silence(lines[5].devices[0]);
        const auto apply=[&]{
            std::vector<Activity> activities{{"One","first tv","","","",0}};
            std::vector<m::ScopedSelector> names{{"first tv",t.main->name(0,m::Side::front,"TV")}};
            if(t.member){activities.push_back({"Two","second tv","","","",0});names.push_back({"second tv",t.member->name(1,m::Side::front,"TV")});}
            t.configure(std::move(activities),std::move(names));
        };
        t.add_main({{1,2},{5,6}});apply();t.boot();t.add_member({{3,4},{7,8}});apply();t.boot();
        CHECK(shows(*t.main,0,unknown,unknown)&&shows(*t.main,1,0x2000,0x2000));CHECK(shows(*t.member,0,0x3000,0x3000)&&shows(*t.member,1,unknown,unknown));
        auto& first=lines[0].device("TV");auto& second=lines[1].device("TV");
        for(const int activity:{0,1,0}){t.select(activity);CHECK(first.on==!activity&&second.on==(activity==1));}
        t.select(off);CHECK(!first.on&&!second.on);
    }
}
// A device takes the default's address while the activity that uses it is on.
// The adapter then tells no address and does not claim the display.
static void default_withdrawn_during_an_activity(){
    auto wired=behind_the_tv();wired[0].devices.push_back({"Soundbar",5,0x1000,5});
    Theater t(std::move(wired));silence(lines[0].device("Soundbar"));boot_silent(t);
    t.select(1);CHECK(claimed_display(1,0x1000)==1);const auto route=lines[0].route;
    passed.clear();report(t,lines[0].device("Soundbar"),0x1000);
    CHECK(shows(*t.main,0,unknown,unknown));CHECK(sent(1,0x82)==0&&sent(1,0x84)==0);
    CHECK(lines[0].route==route&&lines[0].device("TV").on);
}
// The default is free again once the device that had it reports another input.
// Adapters themselves share a default as before: one of them may be right.
static void default_in_use(){
    for(const bool later:{false,true}){ // A device that never tells its name has an address too.
        auto wired=behind_the_tv();wired[0].devices.push_back({"Soundbar",5,0x1000,5});
        Theater t(std::move(wired));auto& soundbar=lines[0].device("Soundbar");soundbar.answers_name=false;if(later)silence(soundbar);
        for(auto& device:lines[1].devices)silence(device);
        t.add_main({{1,2}});configure(t,*t.main);t.boot();
        if(later){CHECK(shown(*t.main,0).selected==0x1000);report(t,soundbar,0x1000);}
        CHECK(shows(*t.main,0,unknown,unknown));t.scan();CHECK(shows(*t.main,0,unknown,unknown));
    }
    {
        Isolated room(1,15);auto& t=room.t;t.boot();CHECK(shows(room.owner(),1,unknown,unknown));
        report(t,lines[1].device("Receiver"),0x2000);CHECK(shows(room.owner(),1,0x1000,unknown));CHECK(announced(3,0x1000)>=1);
        report(t,lines[1].device("Receiver"),0x1000);CHECK(shows(room.owner(),1,unknown,unknown));room.works();
    }
    for(const bool split:{false,true}){
        std::vector<Line> wired(3);
        wired[0].gpios={1,3};wired[0].devices={{"TV",0,0,0}};
        for(unsigned n=0;n<2;++n){wired[n+1].gpios={static_cast<int>(2*n+2)};wired[n+1].devices={{"Console",4,static_cast<uint16_t>((n+1)<<12),4}};}
        Theater t(std::move(wired));for(const unsigned line:{1u,2u})silence(lines[line].devices[0]);
        if(split){t.add_main({{1,2}});t.add_member({{3,4}});}else t.add_main({{1,2},{3,4}});
        const Amity& other=split?*t.member:*t.main;const uint8_t adapter=split?0:1;
        t.configure({{"One","tv","","","",0},{"Two","same tv","","","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"same tv",other.name(adapter,m::Side::front,"TV")}});
        t.boot();t.run_ms(3000);CHECK(shows(*t.main,0,0x1000,unknown));CHECK(shows(other,adapter,0x1000,unknown));
        report(t,lines[2].devices[0],0x2000);CHECK(shows(*t.main,0,0x1000,unknown));CHECK(shows(other,adapter,0x2000,0x2000));
        for(const int activity:{0,1,0}){t.select(activity);CHECK(lines[0].route==(activity?0x2000:0x1000));}
    }
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"found-by-a-start",found_by_a_start},{"announced-later",announced_later},{"player-before-receiver",player_before_receiver},
        {"corrected-report",corrected_report},{"stays-after-detection",stays_after_detection},{"during-an-activity",during_an_activity},
        {"source-ahead-of-the-adapter",source_ahead_of_the_adapter},{"on-an-added-amity",on_an_added_amity},{"guess-of-another-adapter",guess_of_another_adapter},
        {"receiver-stays",receiver_stays},{"several-consoles",several_consoles},{"receiver-later",receiver_later},{"console-wakes",console_wakes},
        {"one-receiver-through-two-adapters",one_receiver_through_two_adapters},{"display-without-address",display_without_address},
        {"two-displays-without-address",two_displays_without_address},
        {"default-withdrawn-during-an-activity",default_withdrawn_during_an_activity},{"default-in-use",default_in_use}});
}
