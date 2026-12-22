// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// Which device may put its picture on the display, judged on modelled CEC
// lines while activities start and run. A started activity is current at
// once, so its own source is no thief whenever it announces itself, and
// neither is an adapter that announces the activity's input on a line it
// shares. Any other player that announces itself still is one.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;using amity::Activity;

enum {display_line,receiver_line,isolated_line,second_isolated_line};
enum {off=-1,first,second,third,streamer=first,console,player};

// One adapter between the TV and a receiver with every player behind it.
static std::vector<Line> plain_wiring(){
    std::vector<Line> out(2);
    out[display_line].gpios={1};out[display_line].devices={{"TV",0,0,0}};
    out[receiver_line].gpios={2};out[receiver_line].devices={{"Receiver",5,0x1000,5},{"Old",4,0x1100,4},{"New",8,0x1200,4},{"Other",11,0x1300,4}};
    return out;
}
static void configure_plain(Theater& t){
    const auto& a=*t.main;
    t.configure({{"Old","tv","old","receiver","",0},{"New","tv","new","receiver","",0}},
        {{"tv",a.name(0,m::Side::front,"TV")},{"receiver",a.name(0,m::Side::back,"Receiver")},{"old",a.name(0,m::Side::back,"Old")},{"new",a.name(0,m::Side::back,"New")}});
}
// A started activity, and Off, is current before its first message.
static void current_at_once(){
    Theater t(plain_wiring());t.add_main({{1,2}});configure_plain(t);t.boot();
    for(const int activity:{first,second,off,second,off}){
        latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(activity)==ESP_OK);
        const auto sent=[]{return std::any_of(passed.begin(),passed.end(),[](const auto& sent){return sent.gpio&&sent.frame.size>1;});};
        for(unsigned ms=0;ms<500&&!sent();++ms)t.run_ms(1);
        CHECK(sent()&&t.main->hub.activity_setup_in_progress());
        CHECK(t.main->hub.snapshot().current_activity==activity);
        // The TV asks at once whether the adapter is on.
        lines[display_line].from_devices.push_back(frame({address_of(1),0x8f}));t.run_ms(3000);
        CHECK(count(1,{0x90,static_cast<uint8_t>(activity==off)})==1&&count(1,{0x90,static_cast<uint8_t>(activity!=off)})==0);
        CHECK(t.main->hub.snapshot().current_activity==activity&&!t.main->hub.activity_setup_in_progress());
        CHECK(lines[display_line].device("TV").on==(activity!=off));
    }
}
// What devices do during a start, each this many ms after what causes it.
struct Reactions {
    int questions=-1; // The TV asks for power status, name and vendor after the adapter claimed it.
    int routed=-1;    // The new source announces itself after it was routed.
    int woken=-1;     // The same after its power-on.
    int stranger=-1;  // Another player announces itself after that power-on.
};
static void start_with(Theater& t,const Reactions& when){
    auto& tv=lines[display_line].device("TV");auto& receiver_side=lines[receiver_line];
    auto& source=receiver_side.device("New");auto& stranger=receiver_side.device("Other");
    const auto later=[](Device& device,int ms,const cec::Frame& what){replies.push_back({fixture_time+ms*1000,device.port,what});};
    latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(second)==ESP_OK);
    const auto adapter=address_of(1);bool asked=false,routed=false,woken=false;size_t seen=0;
    // A start that scans takes longer; what it causes needs a moment after it.
    for(auto until=fixture_time+4000000;fixture_time<until;){
        t.run_ms(5);
        if(t.main->hub.activity_setup_in_progress())until=std::max(until,fixture_time+1500000);
        for(;seen<passed.size();++seen){
            const auto sent=passed[seen];if(!sent.gpio)continue;
            const auto op=sent.frame.data[1];
            if(!asked&&when.questions>=0&&sent.line==display_line&&op==0x82){
                asked=true;for(unsigned i=0;i<3;++i)later(tv,when.questions+static_cast<int>(i)*40,frame({adapter,static_cast<uint8_t>(i==0?0x8f:i==1?0x46:0x8c)}));
            }
            if(!routed&&when.routed>=0&&op==0x86&&sent.frame.data[2]==0x12){routed=true;later(source,when.routed,active_source(source.address,source.physical));}
            if(!woken&&op==0x44&&sent.frame.destination()==source.address){
                woken=true;
                if(when.woken>=0)later(source,when.woken,active_source(source.address,source.physical));
                if(when.stranger>=0)later(stranger,when.stranger,active_source(stranger.address,stranger.physical));
            }
        }
    }
    CHECK(t.main->hub.snapshot().current_activity==second&&!t.main->hub.activity_setup_in_progress());
    CHECK(tv.on&&source.on&&receiver_side.route==source.physical);
    // Nothing was put to sleep on the way, not even to be woken again.
    CHECK(count(1,{0x36})==0&&count(2,{0x0f,0x36},0)==0&&count(2,{source.address,0x36},0)==0);
}
// Every timing from standby and from another activity.
static void sweep(Theater& t,int last_ms,int step_ms,const std::function<Reactions(int)>& when){
    for(const int from:{off,first})for(int ms=0;ms<=last_ms;ms+=step_ms){t.select(from);start_with(t,when(ms));}
}
// The adapter's answers to a TV's questions occupy the display's line while
// the source already announces itself.
static void display_asks_questions(){
    Theater t(plain_wiring());t.add_main({{1,2}});configure_plain(t);t.boot();
    for(const int questions:{20,60})sweep(t,600,40,[&](int ms){Reactions when;when.questions=questions;when.routed=ms;return when;});
}
static void source_announces_itself(){
    Theater t(plain_wiring());t.add_main({{1,2}});configure_plain(t);t.boot();
    sweep(t,600,20,[](int ms){Reactions when;when.woken=ms;return when;});
    // A player that is no part of the activity is a thief during its start.
    sweep(t,600,40,[](int ms){Reactions when;when.stranger=ms;return when;});
}
// The start waits for a scan that looks for the receiver, which is off the
// line, while its source wakes.
static void source_announces_itself_during_lookup(){
    auto wired=plain_wiring();wired[receiver_line].devices.erase(wired[receiver_line].devices.begin());
    Theater t(std::move(wired));t.add_main({{1,2}});configure_plain(t);t.boot();
    for(const int from:{off,first})for(const int ms:{0,400,1200,2000,4000}){
        t.select(from);t.run_ms(125000); // Past the cooldown of the last lookup scan.
        const auto scans=t.main->hub.snapshot().discovery_generation;
        Reactions when;when.woken=ms;start_with(t,when);
        CHECK(t.main->hub.snapshot().discovery_generation>scans);
    }
}

// One adapter between the display and a receiver; others isolate a component
// each on one of the receiver's inputs and announce it on the receiver's line
// when an activity selects it.
static std::vector<Line> isolated_wiring(bool two=false){
    std::vector<Line> out(two?4:3);
    out[display_line].gpios={1};out[display_line].devices={{"TV",0,0,0}};
    out[receiver_line].gpios={2,5};out[receiver_line].devices={{"Receiver",5,0x1000,5},{"Streamer",4,0x1100,4}};
    out[isolated_line].gpios={6};out[isolated_line].devices={{"Console",4,0x1200,4}};
    if(two){
        out[receiver_line].gpios.push_back(7);
        out[second_isolated_line].gpios={8};out[second_isolated_line].devices={{"Player",4,0x1300,4}};
    }
    return out;
}
// `front` holds the adapter ahead of the receiver, `isolating` the adapter
// that isolates the console, on the same or another Amity.
static void configure_isolated(Theater& t,const Amity& front,const Amity& isolating,uint8_t isolating_adapter,bool two=false){
    std::vector<m::ScopedSelector> names{{"tv",front.name(0,m::Side::front,"TV")},{"receiver",front.name(0,m::Side::back,"Receiver")},
        {"streamer",front.name(0,m::Side::back,"Streamer")},{"console",isolating.name(isolating_adapter,m::Side::back,"Console")}};
    std::vector<Activity> activities{{"Stream","tv","streamer","receiver","",0},{"Game","tv","console","receiver","",0}};
    if(two){names.push_back({"player",isolating.name(2,m::Side::back,"Player")});activities.push_back({"Play","tv","player","receiver","",0});}
    t.configure(std::move(activities),std::move(names));t.boot();
}
static void check_isolated(int activity){
    CHECK(lines[display_line].device("TV").on==(activity!=off)&&lines[receiver_line].device("Receiver").on==(activity!=off));
    CHECK(lines[receiver_line].device("Streamer").on==(activity==streamer)&&lines[isolated_line].device("Console").on==(activity==console));
    if(activity==off)return;
    CHECK(lines[display_line].route==0x1000);
    CHECK(lines[receiver_line].route==(activity==streamer?0x1100:activity==console?0x1200:0x1300));
    // No adapter puts a whole line to sleep.
    CHECK(std::none_of(passed.begin(),passed.end(),[](const auto& sent){return sent.frame.data[1]==0x36&&sent.frame.destination()==15;}));
}
static void one_amity(){
    Theater t(isolated_wiring());t.add_main({{1,2},{5,6}});configure_isolated(t,*t.main,*t.main,1);
    for(const int activity:{console,off,console,streamer,console,streamer}){
        t.select(activity);
        // The isolating adapter did select its input on the shared line.
        CHECK(count(5,{0x82,0x12,0x00})==(activity==console));check_isolated(activity);
    }
}
static void two_isolating_adapters(){
    Theater t(isolated_wiring(true));t.add_main({{1,2},{5,6},{7,8}});configure_isolated(t,*t.main,*t.main,1,true);
    for(const int activity:{console,player,console,off,player,streamer,console}){
        t.select(activity);check_isolated(activity);
        CHECK(lines[second_isolated_line].device("Player").on==(activity==player));
    }
}
// Each Amity makes the activity current when the selection reaches it, which
// is before the other one's adapter announces its input.
static void two_amities(){
    for(const bool main_isolates:{false,true})for(const int64_t delay_ms:{0,10,30,60,120,200}){
        Theater t(isolated_wiring());t.link_delay_us=delay_ms*1000;
        if(main_isolates){t.add_main({{5,6}});t.add_member({{1,2}});configure_isolated(t,*t.member,*t.main,0);}
        else{t.add_main({{1,2}});t.add_member({{5,6}});configure_isolated(t,*t.main,*t.member,0);}
        for(const int activity:{console,streamer,console,off,console}){t.select(activity);check_isolated(activity);}
    }
}
// The activity's picture comes from something without CEC on the receiver's
// third input. A console behind another adapter wakes. Its adapter puts it back
// to sleep, but the TV and the receiver it is plugged into never switched.
static void no_cec_source(){
    for(const bool two:{false,true})for(const bool behind_receiver:{true,false}){
        auto wired=isolated_wiring();
        if(!behind_receiver){wired[receiver_line].gpios={2};wired[display_line].gpios={1,5};wired[isolated_line].devices[0].physical=0x2000;}
        Theater t(std::move(wired));if(two){t.add_main({{1,2}});t.add_member({{5,6}});}else t.add_main({{1,2},{5,6}});
        t.configure({{"Turntable","tv","","receiver","receiver",3}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")}});
        t.boot();t.select(first);
        const auto running=[&]{return lines[display_line].route==0x1000&&lines[receiver_line].route==0x1300&&lines[display_line].device("TV").on&&lines[receiver_line].device("Receiver").on;};
        CHECK(running());
        auto& woken=lines[isolated_line].device("Console");
        for(unsigned wake=0;wake<2;++wake){
            passed.clear();woken.on=true;say(woken,active_source(woken.address,woken.physical));t.run_ms(3000);
            CHECK(!woken.on&&running());
            CHECK(std::none_of(passed.begin(),passed.end(),[](const auto& sent){return sent.gpio==5;}));
        }
        // The streamer is on the receiver itself, which did switch.
        passed.clear();say(lines[receiver_line].device("Streamer"),active_source(4,0x1100));t.run_ms(3000);
        CHECK(count(2,{0x04,0x36},0)==1&&count(2,{0x44,0x69,0x03})==1&&count(1,{0x82,0x10,0x00})==1&&running());
    }
}
static void foreign_player(){
    auto wired=isolated_wiring();
    // One stranger names itself like any player; the other never gives a name.
    wired[receiver_line].devices.push_back({"Stranger",11,0x1300,4});
    wired[receiver_line].devices.push_back({"",13,0x1400,4});wired[receiver_line].devices.back().answers_name=false;
    Theater t(std::move(wired));t.add_main({{1,2},{5,6}});configure_isolated(t,*t.main,*t.main,1);
    const auto announce=[&](uint8_t address,uint16_t physical){passed.clear();lines[receiver_line].from_devices.push_back(active_source(address,physical));t.run_ms(1500);};
    for(const auto& thief:{std::pair<uint8_t,uint16_t>{11,0x1300},{13,0x1400}}){
        t.select(streamer);announce(thief.first,thief.second);
        CHECK(count(2,{thief.first,0x36},0)==1&&count(2,{0x86,0x11,0x00})==1);
        CHECK(lines[receiver_line].route==0x1100&&lines[display_line].device("TV").on);
        t.select(console);announce(thief.first,thief.second);
        CHECK(count(2,{thief.first,0x36},0)==1&&lines[display_line].device("TV").on);
        t.select(off);announce(thief.first,thief.second);
        CHECK(count(1,{0x4f,0x36},0)==1&&count(2,{0x0f,0x36},0)==1);
    }
}
int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"current-at-once",current_at_once},{"display-asks-questions",display_asks_questions},{"source-announces-itself",source_announces_itself},
        {"source-announces-itself-during-lookup",source_announces_itself_during_lookup},{"one-amity",one_amity},
        {"two-isolating-adapters",two_isolating_adapters},{"two-amities",two_amities},{"foreign-player",foreign_player},{"no-cec-source",no_cec_source}});
}
