// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// One TV or receiver reached through two adapters is saved as two pieces of
// equipment. Switching between activities that use its two names must leave it
// on, whichever Amity owns them, and Off must turn it off. Two devices that
// merely look alike, such as a TV and a projector that are both address 0 on
// their own wires, are not one.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;using amity::Activity;
constexpr int off=-1;

// `displays` lists each display's name and its adapters' Display-side GPIOs,
// in HDMI input order. Behind every adapter is one player on the next GPIO.
struct Screen {const char* name;std::vector<int> gpios;};
static std::vector<Line> wiring(const std::vector<Screen>& displays){
    std::vector<Line> out;
    for(const auto& display:displays){Line line;line.gpios=display.gpios;line.devices={{display.name,0,0,0}};out.push_back(line);}
    for(const auto& display:displays)for(size_t input=0;input<display.gpios.size();++input){
        Line line;line.gpios={display.gpios[input]+1};line.devices={{"Player",4,static_cast<uint16_t>((input+1)<<12),4}};out.push_back(line);
    }
    return out;
}
// One activity per adapter: the display it is plugged into and its player.
static void configure_each(Theater& t,const std::vector<std::pair<const Amity*,uint8_t>>& adapters,const std::vector<const char*>& displays){
    std::vector<Activity> activities;std::vector<m::ScopedSelector> names;
    for(size_t i=0;i<adapters.size();++i){
        const auto key=std::to_string(i);const auto& [amity,adapter]=adapters[i];
        names.push_back({"display"+key,amity->name(adapter,m::Side::front,displays[i])});names.push_back({"player"+key,amity->name(adapter,m::Side::back,"Player")});
        activities.push_back({"Activity "+key,"display"+key,"player"+key,"","",0});
    }
    t.configure(std::move(activities),std::move(names));
}
static bool hears_adapter(const Amity& amity,uint8_t adapter){
    for(const auto& report:amity.hub.owned_snapshots())if(report.owner==amity.id&&report.adapter==adapter)
        return std::any_of(report.neighbors.begin(),report.neighbors.end(),[](const auto& neighbor){return neighbor.side==m::Side::front&&neighbor.amity;});
    return false;
}
static unsigned standbys(const Device& device,const std::function<void()>& action){const auto before=device.standbys;action();return device.standbys-before;}
// Off reaches a device by every name it was left on for, so more than one
// Standby can arrive.
static bool turned_off(Theater& t,const Device& device){return standbys(device,[&]{t.select(off);})>=1&&!device.on;}

static void one_tv_one_amity(){
    enum {tv,bravia,bravia_answers_once};
    for(const int named:{tv,bravia,bravia_answers_once})for(const int gap:{10,25,60}){
        submission_gap_us=gap;Theater t(wiring({{named==tv?"TV":"Bravia",{1,3}}}));t.add_main({{1,2},{3,4}});
        std::vector<const char*> names(2,lines[0].devices[0].name.c_str());
        const auto configure=[&]{configure_each(t,{{t.main.get(),0},{t.main.get(),1}},names);};configure();
        if(named==bravia_answers_once){
            // An adapter that the TV has not told its name calls it "TV". Both can
            // ask within a moment, and the TV answers the first.
            const auto asked=[]{return std::find_if(passed.begin(),passed.end(),[](const auto& sent){return sent.line==0&&sent.gpio&&!sent.frame.destination()&&sent.frame.data[1]==0x46;});};
            while(asked()==passed.end())t.run_ms(1);
            lines[0].devices[0].answers_name=false;names[asked()->gpio==1?1:0]="TV";configure();
        }
        t.boot();
        auto& tv=lines[0].devices[0];
        for(const int activity:{0,1,0,1}){
            CHECK(standbys(tv,[&]{t.select(activity);})==0);
            CHECK(tv.on&&lines[0].route==(activity?0x2000:0x1000));
            // The new name is powered on even though the TV already is.
            CHECK(count(activity?3:1,{0x04})==1);
            CHECK(lines[1].devices[0].on==(activity==0)&&lines[2].devices[0].on==(activity==1));
        }
        CHECK(turned_off(t,tv)&&!lines[2].devices[0].on);
    }
}
static void one_tv_two_amities(){
    for(const int64_t delay_ms:{0,10,60,200}){
        Theater t(wiring({{"TV",{1,3}}}));t.link_delay_us=delay_ms*1000;t.add_main({{1,2}});t.add_member({{3,4}});
        configure_each(t,{{t.main.get(),0},{t.member.get(),0}},{"TV","TV"});t.boot();
        auto& tv=lines[0].devices[0];
        for(const int activity:{1,0,1,0,1}){
            CHECK(standbys(tv,[&]{t.select(activity);})==0);
            CHECK(tv.on&&lines[0].route==(activity?0x2000:0x1000));
            CHECK(lines[1].devices[0].on==(activity==0)&&lines[2].devices[0].on==(activity==1));
        }
        CHECK(turned_off(t,tv));
    }
}
// Right after boot, after a requested scan, and while one runs: a scan checks
// what is known about the wires, it does not forget it.
static void several_adapters(){
    for(const unsigned adapters:{3u,4u})for(const bool split:{false,true})for(const unsigned seed:{1u,2u}){
        std::vector<int> gpios{1,3,5};if(adapters==4)gpios.push_back(7);
        Theater t(wiring({{"TV",gpios}}),seed);
        if(split){t.add_main({{1,2},{3,4}});if(adapters==4)t.add_member({{5,6},{7,8}});else t.add_member({{5,6}});}
        else if(adapters==4)t.add_main({{1,2},{3,4},{5,6},{7,8}});
        else t.add_main({{1,2},{3,4},{5,6}});
        std::vector<std::pair<const Amity*,uint8_t>> each;
        for(uint8_t n=0;n<adapters;++n)each.push_back(split&&n>1?std::pair<const Amity*,uint8_t>{t.member.get(),n-2}:std::pair<const Amity*,uint8_t>{t.main.get(),n});
        configure_each(t,each,std::vector<const char*>(adapters,"TV"));t.boot();
        auto& tv=lines[0].devices[0];const int last=static_cast<int>(adapters)-1;
        const auto round=[&]{for(const int activity:{last,0,2,1,last,1,0}){CHECK(standbys(tv,[&]{t.select(activity);})==0);CHECK(tv.on);}};
        round();t.scan();round();
        latest_task=t.main->task;CHECK(t.main->hub.discover());t.run_ms(1500);CHECK(t.scanning());round();
        CHECK(turned_off(t,tv));
    }
}
// One adapter sits ahead of the receiver and another isolates a player behind
// it, so the receiver is on the first one's Source side and on the second
// one's Display side.
static std::vector<Line> around_a_receiver(){
    std::vector<Line> wired(3);
    wired[0].gpios={1};wired[0].devices={{"TV",0,0,0}};
    wired[1].gpios={2,5};wired[1].devices={{"Receiver",5,0x1000,5},{"Streamer",4,0x1100,4}};
    wired[2].gpios={6};wired[2].devices={{"Console",4,0x1200,4}};
    return wired;
}
static void configure_around(Theater& t,bool split){
    const auto inner=[&](m::Side side,const char* osd){return m::QualifiedDeviceName{{group,split?t.member_id:t.main_id,static_cast<uint8_t>(split?0:1),side},osd};};
    t.configure({{"Stream","tv","streamer","receiver","",0},{"Game","tv","console","behind","",0},{"Listen","","streamer","receiver","",0},{"Quiet","tv","console","","",0}},
        {{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")},{"streamer",t.main->name(0,m::Side::back,"Streamer")},
         {"console",inner(m::Side::back,"Console")},{"behind",inner(m::Side::front,"Receiver")}});
}
static void receiver_ahead_and_behind(){
    for(const bool split:{false,true}){
        Theater t(around_a_receiver());
        if(split){t.add_main({{1,2}});t.add_member({{5,6}});}else t.add_main({{1,2},{5,6}});
        configure_around(t,split);t.boot();t.scan(); // The isolating adapter learns the receiver's name.
        auto& receiver=lines[1].devices[0];
        for(const int activity:{0,1,0,1,2,1,0}){CHECK(standbys(receiver,[&]{t.select(activity);})==0);CHECK(receiver.on);CHECK(lines[0].devices[0].on==(activity!=2));}
        // An activity without the receiver still turns it off, by either name.
        CHECK(standbys(receiver,[&]{t.select(3);})>=1&&!receiver.on);
        t.select(1);CHECK(receiver.on);
        CHECK(standbys(receiver,[&]{t.select(3);})>=1&&!receiver.on);
        t.select(1);CHECK(turned_off(t,receiver));
    }
}
// The added Amity can begin to listen in the middle of the main's introduction
// and miss the address in it. It must still find out who is there.
static void started_soon_after(){
    for(int gap=200;gap<=600;gap+=20){
        Theater t(around_a_receiver());t.add_main({{1,2}});configure_around(t,true);t.run_ms(gap);
        t.add_member({{5,6}});configure_around(t,true);t.boot();
        auto& receiver=lines[1].devices[0];
        for(const int activity:{0,1,0,1}){CHECK(standbys(receiver,[&]{t.select(activity);})==0);CHECK(receiver.on);}
        CHECK(turned_off(t,receiver));
    }
}
// Every address and name on the two wires is the same. Nothing but the
// adapters hearing each other tells one display from two.
static void tv_and_projector(){
    for(const bool split:{false,true}){
        Theater t(wiring({{"TV",{1}},{"TV",{3}}}));
        if(split){t.add_main({{1,2}});t.add_member({{3,4}});}else t.add_main({{1,2},{3,4}});
        configure_each(t,{{t.main.get(),0},{split?t.member.get():t.main.get(),static_cast<uint8_t>(split?0:1)}},{"TV","TV"});t.boot();
        for(const int activity:{0,1,0,1}){
            t.select(activity);CHECK(lines[0].devices[0].on==(activity==0)&&lines[1].devices[0].on==(activity==1));
        }
    }
    // Each display has one adapter and, at the address and input the other
    // display's adapter has, a player that never gives a name.
    {
        auto wired=wiring({{"TV",{1}},{"TV",{3}}});
        wired[0].devices.push_back({"",8,0x2000,4});wired[1].devices.push_back({"",4,0x1000,4});
        for(const int display:{0,1})wired[display].devices[1].answers_name=false;
        wired[3].devices[0].physical=0x2000;
        Theater t(std::move(wired));t.add_main({{1,2},{3,4}});configure_each(t,{{t.main.get(),0},{t.main.get(),1}},{"TV","TV"});t.boot();
        CHECK(address_of(1)==4&&address_of(3)==8);
        for(const int activity:{0,1,0,1}){t.select(activity);CHECK(lines[0].devices[0].on==(activity==0)&&lines[1].devices[0].on==(activity==1));}
    }
    // With two adapters each, every adapter hears another at the addresses
    // that also belong to one on the other display. That is no proof.
    Theater t(wiring({{"TV",{1,3}},{"TV",{5,7}}}));t.add_main({{1,2},{3,4},{5,6},{7,8}});
    configure_each(t,{{t.main.get(),0},{t.main.get(),1},{t.main.get(),2},{t.main.get(),3}},{"TV","TV","TV","TV"});t.boot();
    CHECK(address_of(1)!=address_of(3)&&address_of(5)!=address_of(7));
    for(const int activity:{0,2,1,3,0,3,1,2}){
        t.select(activity);CHECK(lines[0].devices[0].on==(activity<2)&&lines[1].devices[0].on==(activity>=2));
    }
}
// The same in two rooms whose TVs have different names. Each room's adapters
// are on the same two inputs, so only the names tell the rooms apart.
static void two_rooms(){
    enum {one_board,board_per_room,board_per_input};
    for(const int layout:{one_board,board_per_room,board_per_input})for(const unsigned seed:{1u,2u,3u}){
        Theater t(wiring({{"Bravia",{1,3}},{"LG TV",{5,7}}}),seed);const Amity *a,*b,*c,*d;std::array<uint8_t,4> n{0,1,2,3};
        if(layout==one_board){t.add_main({{1,2},{3,4},{5,6},{7,8}});a=b=c=d=t.main.get();}
        else if(layout==board_per_room){t.add_main({{1,2},{3,4}});t.add_member({{5,6},{7,8}});a=b=t.main.get();c=d=t.member.get();n={0,1,0,1};}
        else{t.add_main({{1,2},{5,6}});t.add_member({{3,4},{7,8}});a=c=t.main.get();b=d=t.member.get();n={0,0,1,1};}
        configure_each(t,{{a,n[0]},{b,n[1]},{c,n[2]},{d,n[3]}},{"Bravia","Bravia","LG TV","LG TV"});t.boot();
        for(const int room:{0,1}){
            auto& tv=lines[room].devices[0];t.select(2*room);CHECK(tv.on&&!lines[1-room].devices[0].on);
            CHECK(standbys(tv,[&]{t.select(2*room+1);t.select(2*room);})==0&&tv.on);
        }
        CHECK(turned_off(t,lines[1].devices[0]));
    }
}
// What the adapters report decides alone. Adapter n saved its own TV and uses
// it in activity n. This tells which other names the main takes for that TV.
struct Heard {uint8_t address;uint16_t physical;bool amity=true;};
struct Reported {uint8_t address;uint16_t physical;std::vector<Heard> hears;const char* tv="TV";const char* at_five="";uint32_t vendor=1;};
static std::vector<size_t> also_named(const std::vector<Reported>& adapters,size_t activity){
    lines.clear();random_source.seed(1);fixture_time=last_low=1000000;starting_board=0;
    amity::HubService hub;const auto me=identity<m::OctopusId>('2');hub.set_system_identity(group,me);hub.set_boot_identity(identity<m::BootId>('4'));
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,{},-1,-1};
    for(uint8_t slot=0;slot<amity::max_tentacles;++slot){profile.ports[2u*slot]={slot,cec::Side::Front,-1};profile.ports[2u*slot+1u]={slot,cec::Side::Back,-1};}
    CHECK(fixture_start(hub,profile)==ESP_OK);auto* task=latest_task;
    std::vector<Activity> activities;std::vector<m::ScopedSelector> names;std::vector<m::OctopusId> owners{me};
    for(size_t n=0;n<adapters.size();++n){
        const auto& adapter=adapters[n];const auto key="tv"+std::to_string(n);m::OwnedAdapterSnapshot report;
        report.owner=identity<m::OctopusId>(static_cast<char>('a'+n));report.boot=identity<m::BootId>('5');report.ready=true;report.discovery_generation=1;
        report.front_address=adapter.address;report.front_physical_address=adapter.physical;report.back_address=0;
        for(const auto& heard:adapter.hears)report.neighbors.push_back({m::Side::front,heard.address,heard.physical,heard.amity});
        report.devices.push_back({m::Side::front,adapter.tv,0,0,0,1,true});
        if(*adapter.at_five)report.devices.push_back({m::Side::front,adapter.at_five,5,5,0x3000,adapter.vendor,true});
        CHECK(hub.update_owned_snapshot(report));owners.push_back(report.owner);
        names.push_back({key,{{group,report.owner,0,m::Side::front},adapter.tv}});
        activities.push_back({key,key,"","","",0});activities.back().activity_id=fixture_local::id<m::ActivityId>(100+n);
    }
    std::vector<m::EquipmentAlias> told;
    CHECK(hub.configure_scoped(activities,names,[&](const m::OwnedIntent& intent){if(intent.kind==m::OwnedIntentKind::activity)told=intent.aliases;return true;},me,1,{},1,owners)==ESP_OK);
    const auto pass=[&]{for(unsigned i=0;i<4;++i){fixture_time+=10000;latest_task=task;run_idle(1);}};pass();
    latest_task=task;CHECK(hub.request_activity(static_cast<int>(activity))==ESP_OK);pass();
    std::vector<size_t> out;
    for(size_t n=0;n<names.size();++n)for(const auto& alias:told)if(alias.name==names[n].target){CHECK(alias.role==m::EquipmentRole::display);out.push_back(n);}
    fixture_tick=100000;return out;
}
static void what_shows_one_wire(){
    using Names=std::vector<size_t>;const Reported first{4,0x1000,{{8,0x2000}}},second{8,0x2000,{{4,0x1000}}};
    const auto either_way=[](const std::vector<Reported>& reports,const Names& of_first,const Names& of_second){return also_named(reports,0)==of_first&&also_named(reports,1)==of_second;};
    CHECK(either_way({first,second},{1},{0}));
    // Both must hear the other, at its own address and at its own HDMI input.
    CHECK(either_way({{4,0x1000,{}},second},{},{}));
    CHECK(either_way({{4,0x1000,{{11,0x2000}}},second},{},{}));
    CHECK(either_way({{4,0x1000,{{8,0x3000}}},second},{},{}));
    CHECK(either_way({first,{8,0x2000,{{11,0x1000}}}},{},{}));
    CHECK(either_way({first,{8,0x2000,{{4,0x3000}}}},{},{}));
    // One of the two may not know yet that the other is an Amity.
    CHECK(either_way({{4,0x1000,{{8,0x2000,false}}},second},{1},{0}));
    CHECK(either_way({{4,0x1000,{{8,0x2000,false}}},{8,0x2000,{{4,0x1000,false}}}},{},{}));
    // A third adapter that fits as well as the second leaves it open.
    CHECK(either_way({first,second,second},{},{}));
    CHECK(either_way({first,second,{8,0x2000,{}}},{1},{0}));
    CHECK(either_way({first,second,{11,0x3000,{{4,0x1000}}}},{1},{0}));
    // Different names for one address are two wires. "TV" is only assumed.
    const auto called=[](Reported report,const char* tv,const char* at_five="",uint32_t vendor=1){report.tv=tv;report.at_five=at_five;report.vendor=vendor;return report;};
    CHECK(either_way({called(first,"Bravia"),called(second,"LG TV")},{},{}));
    CHECK(either_way({called(first,"Bravia"),called(second,"TV")},{1},{0}));
    CHECK(either_way({called(first,"TV","Soundbar"),called(second,"TV","Receiver")},{},{}));
    CHECK(either_way({called(first,"TV","Soundbar"),called(second,"TV","Soundbar")},{1},{0}));
    // An adapter's own address can still be remembered as another device's.
    CHECK(either_way({called(first,"TV","Soundbar"),called(second,"TV","den",m::added_amity_vendor_id)},{1},{0}));
}
static void identical_receivers(){
    std::vector<Line> wired(4);
    for(const int theater:{0,1}){
        wired[theater].gpios={1+2*theater};wired[theater].devices={{"TV",0,0,0}};
        wired[2+theater].gpios={2+2*theater};wired[2+theater].devices={{"Receiver",5,0x1000,5},{"Player",4,0x1100,4}};
    }
    Theater t(std::move(wired));t.add_main({{1,2},{3,4}});
    std::vector<Activity> activities;std::vector<m::ScopedSelector> names;
    for(const uint8_t theater:{0,1}){const auto key=std::to_string(theater);
        names.push_back({"tv"+key,t.main->name(theater,m::Side::front,"TV")});names.push_back({"receiver"+key,t.main->name(theater,m::Side::back,"Receiver")});names.push_back({"player"+key,t.main->name(theater,m::Side::back,"Player")});
        activities.push_back({"Activity "+key,"tv"+key,"player"+key,"receiver"+key,"",0});
    }
    t.configure(std::move(activities),std::move(names));t.boot();
    for(const int activity:{0,1,0,1}){
        t.select(activity);
        for(const int theater:{0,1})for(const auto* line:{&lines[theater],&lines[2+theater]})for(const auto& device:line->devices)CHECK(device.on==(theater==activity));
    }
}
// Display through one adapter and Audio through the other is the same TV twice.
static void twice_in_one_activity(){
    for(const bool split:{false,true}){
        Theater t(wiring({{"TV",{1,3}}}));
        if(split){t.add_main({{1,2}});t.add_member({{3,4}});}else t.add_main({{1,2},{3,4}});
        const Amity& second=split?*t.member:*t.main;const uint8_t adapter=split?0:1;
        t.configure({{"Both","first","player","second","",0},{"First","first","player","","",0},{"Second","second","other","","",0}},
            {{"first",t.main->name(0,m::Side::front,"TV")},{"second",second.name(adapter,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")},{"other",second.name(adapter,m::Side::back,"Player")}});
        t.boot();auto& tv=lines[0].devices[0];
        for(const int activity:{0,1,0,2,0,2,1}){CHECK(standbys(tv,[&]{t.select(activity);})==0);CHECK(tv.on);}
        // A name both activities use is not powered on again.
        t.select(0);CHECK(count(1,{0x04})==0&&count(3,{0x04})==1);
        CHECK(turned_off(t,tv));
    }
}
// Choosing the current activity again, or repairing it, changes nothing about
// what Off has to turn off.
static void repeated(){
    for(const bool split:{false,true}){
        Theater t(wiring({{"TV",{1,3}}}));
        if(split){t.add_main({{1,2}});t.add_member({{3,4}});}else t.add_main({{1,2},{3,4}});
        configure_each(t,{{t.main.get(),0},{split?t.member.get():t.main.get(),static_cast<uint8_t>(split?0:1)}},{"TV","TV"});t.boot();
        auto& tv=lines[0].devices[0];
        for(const int activity:{1,0}){
            CHECK(standbys(tv,[&]{t.select(1-activity);t.select(activity);t.select(activity);})==0);
            CHECK(standbys(tv,[&]{latest_task=t.main->task;CHECK(t.main->hub.repair_activity()==ESP_OK);t.run_ms(2000);})==0);
            CHECK(tv.on&&!lines[activity?1:2].devices[0].on);
            // The adapter that no longer uses the TV still remembers it.
            CHECK(turned_off(t,tv)&&count(activity?1:3,{0x36})==1);
        }
    }
}
// A member out of touch during the switch runs its part when it is back. The
// main then has only its earlier observations to go by.
static void member_returns(){
    Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
    configure_each(t,{{t.main.get(),0},{t.member.get(),0}},{"TV","TV"});t.boot();t.select(1);
    auto& tv=lines[0].devices[0];auto& player=lines[2].devices[0];CHECK(tv.on&&player.on);
    t.lose_link();
    CHECK(standbys(tv,[&]{t.select(0);})==0&&tv.on&&player.on);
    CHECK(standbys(tv,[&]{t.restore_link();})==0&&tv.on);
    CHECK(!player.on); // It did run its part.
    CHECK(standbys(tv,[&]{t.select(1);t.select(0);})==0&&tv.on);
    CHECK(turned_off(t,tv));
}
// The activity's only way to the TV is a member that cannot be reached. The
// main, which left the TV on for it, turns it off.
static void off_while_member_away(){
    for(const bool started:{false,true}){
        Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
        configure_each(t,{{t.main.get(),0},{t.member.get(),0}},{"TV","TV"});t.boot();t.select(0);
        auto& tv=lines[0].devices[0];CHECK(tv.on);
        if(started)t.select(1);
        t.lose_link();if(!started)t.select(1);
        CHECK(tv.on);t.select(off);CHECK(!tv.on);
    }
}
// Without evidence that two adapters share a wire each name is its own
// device, and stale evidence never keeps one on beyond the next Off.
static void adapter_moves(){
    for(const bool split:{false,true})for(const bool scan:{true,false}){
        Theater t(wiring({{"TV",{1,3}},{"TV",{}}}));
        if(split){t.add_main({{1,2}});t.add_member({{3,4}});}else t.add_main({{1,2},{3,4}});
        configure_each(t,{{t.main.get(),0},{split?t.member.get():t.main.get(),static_cast<uint8_t>(split?0:1)}},{"TV","TV"});t.boot();t.select(0);
        auto& first=lines[0].devices[0];auto& second=lines[1].devices[0];
        CHECK(standbys(first,[&]{t.select(1);})==0&&first.on);
        // A scan repeats the evidence while the wiring stays.
        t.scan();CHECK(standbys(first,[&]{t.select(0);})==0&&first.on);
        // The second adapter moves to another TV. The next scan notices.
        lines[0].gpios={1};lines[1].gpios={3};
        if(scan){
            t.scan();
            t.select(1);CHECK(!first.on&&second.on);
            t.select(0);CHECK(first.on&&!second.on);
        }
        t.select(1);CHECK(second.on);
        t.select(off);CHECK(!first.on&&!second.on);
    }
}
// Three activities use a TV by two names and one does not use it. Its owner
// remembers a name for as long as the other one is in use.
static void remembered(){
    Theater t(wiring({{"TV",{1,3}},{"Screen",{5}}}));t.add_main({{1,2},{3,4},{5,6}});
    const auto& a=*t.main;const std::vector<m::ScopedSelector> names{{"first",a.name(0,m::Side::front,"TV")},{"second",a.name(1,m::Side::front,"TV")},{"screen",a.name(2,m::Side::front,"Screen")},
        {"player0",a.name(0,m::Side::back,"Player")},{"player1",a.name(1,m::Side::back,"Player")},{"player2",a.name(2,m::Side::back,"Player")}};
    const std::vector<Activity> activities{{"One","first","player0","","",0},{"Two","second","player1","","",0},{"Mixed","second","player0","","",0},{"Elsewhere","screen","player2","","",0}};
    t.configure(activities,names);t.boot();
    auto& tv=lines[0].devices[0];auto& screen=lines[1].devices[0];
    CHECK(standbys(tv,[&]{t.select(0);t.select(1);t.select(2);t.select(1);})==0&&tv.on);
    CHECK(standbys(tv,[&]{t.select(3);})>=1&&!tv.on&&screen.on);
    CHECK(count(1,{0x36})==1&&count(3,{0x36})==1); // By both its names.
    CHECK(standbys(tv,[&]{t.select(off);})==0&&!screen.on); // And then forgotten.
    // Its own name in use again is not one to turn off later.
    t.scan();CHECK(standbys(tv,[&]{t.select(0);t.select(1);t.select(0);})==0&&tv.on);
    CHECK(standbys(tv,[&]{t.select(3);})>=1&&!tv.on);
}
// The main's adapter is unplugged while the member scans, and plugged in again.
// The member has not heard it since, so nothing shows any more that both are
// on one TV. The main remembers what it left the TV on for.
static void evidence_lost(){
    Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
    t.configure({{"First","first","player","","",0},{"Second","second","other","","",0},{"Mixed","second","player","","",0},{"Listen","","player","","",0}},
        {{"first",t.main->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")},{"second",t.member->name(0,m::Side::front,"TV")},{"other",t.member->name(0,m::Side::back,"Player")}});
    t.boot();t.select(0);t.select(1);auto& tv=lines[0].devices[0];
    // A scan that never finds the wire free takes nothing back.
    lines[0].dead=true;t.scan();lines[0].dead=false;CHECK(hears_adapter(*t.main,0)&&hears_adapter(*t.member,0));t.scan();
    lines[0].gpios={3};latest_task=t.member->task;CHECK(t.member->hub.discover());latest_task=t.main->task;t.run_ms(100);t.boot();
    lines[0].gpios={1,3};CHECK(!hears_adapter(*t.member,0)&&hears_adapter(*t.main,0));
    CHECK(standbys(tv,[&]{t.select(2);t.select(1);})==0&&tv.on);
    CHECK(standbys(tv,[&]{t.select(3);})>=1&&!tv.on&&count(1,{0x36})==1);
}
// Saved activities change while the TV is on by its other name: the activity
// it was left on for stays, and nothing else names the device any more.
static void edited(){
    for(const bool split:{false,true}){
        Theater t(wiring({{"TV",{1,3}}}));
        if(split){t.add_main({{1,2}});t.add_member({{3,4}});}else t.add_main({{1,2},{3,4}});
        const Amity& other=split?*t.member:*t.main;const uint8_t adapter=split?0:1;
        const std::vector<Activity> both{{"First","first","player","","",0},{"Second","second","other","","",0}};
        const std::vector<m::ScopedSelector> names{{"first",t.main->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")},
            {"second",other.name(adapter,m::Side::front,"TV")},{"other",other.name(adapter,m::Side::back,"Player")}};
        t.configure(both,names);t.boot();t.select(0);t.select(1);
        auto& tv=lines[0].devices[0];CHECK(tv.on);
        // The activity and the equipment on the main's first adapter go.
        ++t.revision;if(split){latest_task=t.member->task;CHECK(t.member->hub.bind_owned_controller(t.main_id,t.revision,t.main_boot)==ESP_OK);}
        std::vector<Activity> left{both[1]};left[0].activity_id=fixture_local::id<m::ActivityId>(101);
        t.apply(left,{names[2],names[3]});t.run_ms(1000);
        CHECK(tv.on&&t.main->hub.snapshot().current_activity==0);
        t.select(off);CHECK(!tv.on&&count(1,{0x36})==1); // Still by the removed name, too.
    }
}
// The settings lose the name the TV was left on for, as when an older backup is
// restored, and the next activity uses it by a third name.
static void remembered_name_not_saved(){
    Theater t(wiring({{"TV",{1,3,5}}}));t.add_main({{1,2},{3,4},{5,6}});const auto& a=*t.main;
    std::vector<Activity> activities;std::vector<m::ScopedSelector> names;
    for(uint8_t n=0;n<3;++n){
        const auto key=std::to_string(n);activities.push_back({"Activity "+key,"display"+key,"player"+key,"","",0});
        names.push_back({"display"+key,a.name(n,m::Side::front,"TV")});names.push_back({"player"+key,a.name(n,m::Side::back,"Player")});
    }
    t.configure(activities,names);t.boot();t.select(0);t.select(1);
    auto& tv=lines[0].devices[0];CHECK(tv.on);
    activities.erase(activities.begin());names.erase(names.begin(),names.begin()+2);
    for(size_t i=0;i<2;++i)activities[i].activity_id=fixture_local::id<m::ActivityId>(101+i);
    ++t.revision;t.apply(activities,names);t.run_ms(1000);CHECK(tv.on&&t.main->hub.snapshot().current_activity==0);
    CHECK(standbys(tv,[&]{t.select(1);})==0&&tv.on);
    CHECK(turned_off(t,tv)&&count(1,{0x36})==1); // By the forgotten name, too.
}
// Off, and other selections while a member still looks for its TV. The member
// then has a Standby left for the TV, which the main may have switched on again.
static void off_and_then(const std::vector<int>& later,bool on,int shortest_ms=300){
    for(const int gap_ms:{shortest_ms,1000,3000}){
        Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
        configure_each(t,{{t.main.get(),0},{t.member.get(),0}},{"TV","TV"});t.boot();t.select(1);t.select(0);
        auto& tv=lines[0].devices[0];const auto scan_member=[&]{latest_task=t.member->task;CHECK(t.member->hub.discover());latest_task=t.main->task;t.run_ms(100);t.boot();};
        // The member's adapter was unplugged during a scan long ago.
        lines[0].gpios={1};lines.emplace_back();lines.back().gpios={3};scan_member();
        lines.pop_back();lines[0].gpios={1,3};t.run_ms(125000);
        latest_task=t.main->task;CHECK(t.main->hub.request_activity(off)==ESP_OK);
        for(const int next:later){t.run_ms(gap_ms);latest_task=t.main->task;CHECK(t.main->hub.request_activity(next)==ESP_OK);}
        t.run_ms(12000);
        CHECK(t.main->hub.snapshot().current_activity==later.back()&&tv.on==on);
        if(on)CHECK(turned_off(t,tv));
    }
}
// A second Off puts whole wires in Standby. The member's can still wait for the
// wire when the activity comes within about a third of a second, and then the TV
// is turned off after the main's power-on. That is a known limit.
static void on_again_soon(){off_and_then({0},true);off_and_then({off,0},true,500);}
// The second selection starts from the same activity, and still owes the TV its Standby.
static void selected_twice(){
    off_and_then({off},false);
    Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
    t.configure({{"First","first","player","","",0},{"Second","second","other","","",0},{"Listen","","player","","",0}},
        {{"first",t.main->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")},{"second",t.member->name(0,m::Side::front,"TV")},{"other",t.member->name(0,m::Side::back,"Player")}});
    t.boot();t.select(0);t.select(1);auto& tv=lines[0].devices[0];CHECK(tv.on);
    t.lose_link(); // Only the main can turn it off now.
    const auto listen_twice=[&]{
        latest_task=t.main->task;for(int n=0;n<2;++n)CHECK(t.main->hub.request_activity(2)==ESP_OK);
        t.run_ms(12000);CHECK(t.main->hub.snapshot().current_activity==2&&!tv.on);
    };
    listen_twice();
    t.select(0);CHECK(tv.on);listen_twice(); // By its own name.
}
// The restarted main has nothing current. A member forgets what it had left
// on together with its activity, so the next activity turns nothing off.
static void main_restarts(){
    Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
    const auto configure=[&]{t.configure({{"First","first","player","","",0},{"Second","second","other","","",0},{"Listen","","player","","",0}},
        {{"first",t.main->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")},{"second",t.member->name(0,m::Side::front,"TV")},{"other",t.member->name(0,m::Side::back,"Player")}});};
    configure();t.boot();t.select(1);t.select(0);
    auto& tv=lines[0].devices[0];CHECK(tv.on);
    t.lose_link();t.restart_main();configure();t.restore_link();t.boot();
    CHECK(standbys(tv,[&]{t.select(2);})==0&&tv.on);
    CHECK(standbys(tv,[&]{t.select(1);t.select(0);})==0&&tv.on);
    CHECK(standbys(tv,[&]{t.select(2);})>=1&&!tv.on);
}
// An activity chosen after that and before the member is back reaches it without
// the other names: the main has no report from it yet. The member has nothing on
// that it could turn off, and the next activity comes with the names again.
static void chosen_before_member_is_back(){
    for(const int before:{0,1,2})for(const int chosen:{0,1,2}){
        Theater t(wiring({{"TV",{1,3,5}}}));t.add_main({{1,2},{3,4}});t.add_member({{5,6}});
        const auto configure=[&]{configure_each(t,{{t.main.get(),0},{t.main.get(),1},{t.member.get(),0}},{"TV","TV","TV"});};
        configure();t.boot();t.select(2);t.select(before);auto& tv=lines[0].devices[0];
        t.lose_link();t.restart_main();configure();t.run_ms(20000);
        CHECK(standbys(tv,[&]{t.select(chosen);t.restore_link();t.boot();for(const int next:{2,0,1})t.select(next);})==0&&tv.on);
        CHECK(turned_off(t,tv));
    }
}
// A member and its equipment are removed while the TV is on by its name.
static void member_removed(){
    Theater t(wiring({{"TV",{1,3}}}));t.add_main({{1,2}});t.add_member({{3,4}});
    configure_each(t,{{t.main.get(),0},{t.member.get(),0}},{"TV","TV"});t.boot();t.select(0);t.select(1);t.select(0);
    auto& tv=lines[0].devices[0];CHECK(tv.on);
    t.lose_link();latest_task=t.main->task;t.main->hub.forget_owned_snapshots(t.member_id);t.member.reset();++t.revision;
    configure_each(t,{{t.main.get(),0}},{"TV"});t.run_ms(1000);
    const auto reports=t.main->hub.owned_snapshots();
    CHECK(std::none_of(reports.begin(),reports.end(),[&](const auto& report){return report.owner==t.member_id;}));
    CHECK(tv.on&&t.main->hub.snapshot().current_activity==0);
    CHECK(turned_off(t,tv));t.select(0);CHECK(tv.on);
}
int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"one-tv-one-amity",one_tv_one_amity},{"one-tv-two-amities",one_tv_two_amities},{"several-adapters",several_adapters},
        {"receiver-ahead-and-behind",receiver_ahead_and_behind},{"started-soon-after",started_soon_after},{"tv-and-projector",tv_and_projector},{"two-rooms",two_rooms},{"what-shows-one-wire",what_shows_one_wire},{"identical-receivers",identical_receivers},
        {"twice-in-one-activity",twice_in_one_activity},{"repeated",repeated},{"member-returns",member_returns},{"off-while-member-away",off_while_member_away},
        {"adapter-moves",adapter_moves},{"remembered",remembered},{"evidence-lost",evidence_lost},{"edited",edited},{"remembered-name-not-saved",remembered_name_not_saved},{"on-again-soon",on_again_soon},{"selected-twice",selected_twice},{"main-restarts",main_restarts},{"chosen-before-member-is-back",chosen_before_member_is_back},{"member-removed",member_removed}});
}
