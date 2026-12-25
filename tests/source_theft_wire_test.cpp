// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// While an activity runs, another source puts itself on the display. It goes to
// Standby, and the main repairs the activity on every Amity, as by a long press
// of Power. Judged on modelled CEC lines by where the display and
// the receiver end up, and by every message that followed the theft: an
// adapter's own announcements must never be answered as another theft.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
#include <set>
#include <utility>
using namespace joined;using amity::Activity;

enum {display_line,receiver_line,console_line,player_line};
enum {off=-1,console,streamer,turntable};
enum class Owners {one,main_has_display,member_has_display};
static constexpr std::array<Owners,3> any_owners{Owners::one,Owners::main_has_display,Owners::member_has_display};

// TV input 1 leads through adapter A (GPIO 1/2) to a receiver. The streamer and
// a disc player are on the receiver. Adapter B (5/6) isolates the console on
// receiver input 2; adapter C (7/8), if present, a player on input 4.
static std::vector<Line> theater(bool third){
    std::vector<Line> out(third?4:3);
    out[display_line].gpios={1};out[display_line].devices={{"TV",0,0,0}};
    out[receiver_line].gpios={2,5};out[receiver_line].devices={{"Receiver",5,0x1000,5},{"Streamer",4,0x1100,4},{"Disc",11,0x1300,4}};
    out[console_line].gpios={6};out[console_line].devices={{"Console",4,0x1200,4}};
    if(third){out[receiver_line].gpios.push_back(7);out[player_line].gpios={8};out[player_line].devices={{"Player",4,0x1400,4}};}
    for(auto& line:out)for(auto& device:line.devices)device.answers_route=device.type==4;
    return out;
}
// Who owns adapter A and who owns the others.
static void add_amities(Theater& t,Owners owners,bool third=false){
    using Pins=std::vector<std::pair<int,int>>;
    const Pins rest=third?Pins{{5,6},{7,8}}:Pins{{5,6}};
    if(owners==Owners::one){Pins all{{1,2}};all.insert(all.end(),rest.begin(),rest.end());t.add_main(all);}
    else if(owners==Owners::main_has_display){t.add_main({{1,2}});t.add_member(rest);}
    else{t.add_main(rest);t.add_member({{1,2}});}
}
static m::QualifiedDeviceName on_a(const Theater& t,Owners owners,m::Side side,const char* name){return (owners==Owners::member_has_display?*t.member:*t.main).name(0,side,name);}
static m::QualifiedDeviceName on_b(const Theater& t,Owners owners,m::Side side,const char* name){return (owners==Owners::main_has_display?*t.member:*t.main).name(owners==Owners::one,side,name);}
// The turntable has no CEC; it is on receiver input 5.
static void configure(Theater& t,Owners owners){
    t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0},{"Vinyl","tv","","receiver","receiver",5}},
        {{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},{"streamer",on_a(t,owners,m::Side::back,"Streamer")},
         {"console",on_b(t,owners,m::Side::back,"Console")}});
    t.boot();
}
static Device& device(const char* name){for(auto& line:lines)for(auto& d:line.devices)if(d.name==name)return d;assert(false);return lines[0].devices[0];}
static void announce(Device& thief){
    thief.on=true;auto& port=*thief.port;port.queue.push_back({active_source(thief.address,thief.physical),4,{},nullptr});
    if(port.service_at<0)port.service_at=fixture_time;
}
static uint16_t input_of(int activity){return activity==console?0x1200:activity==streamer?0x1100:0x1500;}
static bool in_place(int activity){
    return lines[display_line].route==0x1000&&lines[receiver_line].route==input_of(activity)&&device("TV").on&&device("Receiver").on&&
        (activity!=console||device("Console").on)&&(activity!=streamer||device("Streamer").on);
}
static bool moves_input(const cec::Frame& frame){
    return frame.size==4&&(frame.data[1]==0x82||frame.data[1]==0x86||(frame.data[1]==0x44&&frame.data[2]==0x69));
}
static unsigned routing(){return static_cast<unsigned>(std::count_if(passed.begin(),passed.end(),[](const Passed& sent){return sent.gpio&&moves_input(sent.frame);}));}
static unsigned standbys(){return static_cast<unsigned>(std::count_if(passed.begin(),passed.end(),[](const Passed& sent){return sent.gpio&&sent.frame.size==2&&sent.frame.data[1]==0x36;}));}
#define EXPECT(expression,...) do{if(!(expression)){print("messages");std::printf(__VA_ARGS__);std::printf("\nTV input %04x, receiver input %04x\n",lines[display_line].route,lines[receiver_line].route);std::fflush(stdout);}CHECK(expression);}while(false)

// Nothing answers the messages of the last repair.
static void require_silence(Theater& t,const char* what){
    const auto before=passed.size();t.run_ms(4000);
    const bool silent=std::none_of(passed.begin()+static_cast<long>(before),passed.end(),[](const Passed& sent){return sent.gpio&&(moves_input(sent.frame)||sent.frame.data[1]==0x36);});
    EXPECT(silent,"%s: still sending",what);
}
// Each part of the path is set up once for one theft, whoever heard it.
static bool each_once(){
    std::set<std::vector<uint8_t>> seen;
    for(const auto& sent:passed)if(sent.gpio&&moves_input(sent.frame)){
        std::vector<uint8_t> key(sent.frame.data,sent.frame.data+sent.frame.size);key.push_back(static_cast<uint8_t>(sent.gpio));
        if(!seen.insert(key).second)return false;
    }
    return true;
}

// Every activity, owner of an adapter and thief, and every phase of the
// owners' passes. The thief is heard by one adapter, by two or by three.
static void one_theft(){
    int64_t slowest=0;
    for(const auto owners:any_owners)for(const bool third:{false,true}){
        Theater t(theater(third));add_amities(t,owners,third);configure(t,owners);
        for(const int activity:{console,streamer,turntable}){
            t.select(off);t.select(activity);CHECK(in_place(activity));
            std::vector<const char*> thieves{"Disc",activity==streamer?"Console":"Streamer"};if(third)thieves.push_back("Player");
            for(const auto* name:thieves)for(int phase=0;phase<10;phase+=2){
                auto& thief=device(name);const bool on_receiver=thief.physical!=0x1200&&thief.physical!=0x1400;
                t.run_ms(phase);passed.clear();announce(thief);t.run_ms(2500);
                EXPECT(in_place(activity)&&!thief.on,"owners=%d third=%d activity=%d thief=%s phase=%d",static_cast<int>(owners),third,activity,name,phase);
                EXPECT(each_once()&&standbys()==1,"owners=%d third=%d activity=%d thief=%s phase=%d",static_cast<int>(owners),third,activity,name,phase);
                // Every theft repairs the whole activity, whichever Amity hears it.
                CHECK(count(1,{0x82,0x10,0x00})==1&&count(5,{0x82,0x12,0x00})==(activity==console)&&
                    count(2,{0x86,0x11,0x00})==(activity==streamer)&&count(2,{0x44,0x69,0x05})==(activity==turntable));
                if(activity==streamer&&on_receiver){
                    const auto at=[](int gpio,uint8_t op){return std::find_if(passed.begin(),passed.end(),[&](const Passed& sent){return sent.gpio==gpio&&sent.frame.size==4&&sent.frame.data[1]==op;})->time;};
                    slowest=std::max(slowest,at(2,0x86)-at(0,0x82));
                }
            }
            require_silence(t,"one theft");
        }
    }
    std::printf("Slowest repair behind one adapter: %.1f ms\n",static_cast<double>(slowest)/1000);std::fflush(stdout);
    CHECK(slowest<=1000000);
}
// Two thieves on different wires at every offset from each other.
static void two_thieves(){
    for(const auto owners:any_owners)for(const int activity:{console,turntable}){
        Theater t(theater(true));add_amities(t,owners,true);configure(t,owners);t.select(activity);
        for(int apart=0;apart<=600;apart+=50)for(const bool isolated_first:{false,true}){
            passed.clear();auto &a=device(isolated_first?"Player":"Disc"),&b=device(isolated_first?"Disc":"Player");
            announce(a);t.run_ms(apart);announce(b);t.run_ms(2500);
            EXPECT(in_place(activity)&&!a.on&&!b.on&&routing()<=6,"owners=%d activity=%d apart=%d first=%s",static_cast<int>(owners),activity,apart,a.name.c_str());
        }
        require_silence(t,"two thieves");
    }
}
static bool missed_amity_id(int,const cec::Frame& frame){return frame.size>=5&&frame.data[1]==0x87&&m::is_amity_vendor_id(static_cast<uint32_t>(frame.data[2]<<16|frame.data[3]<<8|frame.data[4]));}
// Adapters recognise each other by the vendor ID every one of them gives. Until an
// answer gets through, an adapter's announcement could be anyone's, also one that
// a repair caused. The repairs end with the first answer.
static void adapters_without_ids(){
    for(const auto owners:any_owners)for(const int activity:{console,streamer,turntable}){
        missed=missed_amity_id;Theater t(theater(true));add_amities(t,owners,true);configure(t,owners);t.select(activity);t.run_ms(1000);
        CHECK(in_place(activity));
        for(int phase=0;phase<10;++phase){
            missed=missed_amity_id;t.run_ms(phase);passed.clear();announce(device("Disc"));t.run_ms(2500);
            missed=nullptr;t.run_ms(4000);
            EXPECT(in_place(activity)&&!device("Disc").on,"owners=%d activity=%d phase=%d routing=%u",static_cast<int>(owners),activity,phase,routing());
        }
        require_silence(t,"adapters without ids");
    }
    missed=nullptr;
}

// The streamer was selected through adapter B, on whose Display side it is.
// Adapter A hears it as well, and it is the current source for both.
static void source_heard_twice(){
    for(const auto owners:any_owners)for(const bool moves:{false,true}){
        auto wired=theater(false);
        // Adapter B and the streamer leave one playback address free.
        if(moves){auto& disc=wired[receiver_line].devices.back();disc.address=3;disc.type=3;}
        Theater t(std::move(wired));add_amities(t,owners);
        t.configure({{"Stream","tv","streamer","receiver","",0},{"Game","tv","console","receiver","",0}},
            {{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},{"streamer",on_b(t,owners,m::Side::front,"Streamer")},
             {"console",on_b(t,owners,m::Side::back,"Console")}});
        t.boot();t.scan();auto& source=device("Streamer");
        const auto running=[&]{return lines[display_line].route==0x1000&&lines[receiver_line].route==0x1100&&source.on&&device("TV").on;};
        for(const int from:{-1,1})for(int woken=from<0?0:50;woken<=600;woken+=100){
            t.select(from);const auto asleep=source.standbys;
            if(moves){source.address=source.address==4?11:4;attached(source);} // It lost its address while it slept.
            latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(0)==ESP_OK);t.run_ms(woken);announce(source);t.run_ms(3000);
            for(unsigned n=0;n<40&&t.main->hub.activity_setup_in_progress();++n)t.run_ms(500);
            t.run_ms(500);
            EXPECT(running()&&source.standbys==asleep,"owners=%d moves=%d from=%d woken=%d standbys=%u",static_cast<int>(owners),moves,from,woken,source.standbys-asleep);
        }
        t.boot();const auto asleep=source.standbys;
        for(int phase=0;phase<10;++phase){
            t.run_ms(phase);passed.clear();announce(source);t.run_ms(1500);
            EXPECT(running()&&source.standbys==asleep&&!routing()&&!standbys(),"owners=%d moves=%d phase=%d",static_cast<int>(owners),moves,phase);
            passed.clear();announce(device("Disc"));t.run_ms(2500);
            EXPECT(running()&&source.standbys==asleep&&!device("Disc").on&&each_once(),"owners=%d moves=%d phase=%d",static_cast<int>(owners),moves,phase);
        }
        require_silence(t,"source heard twice");
    }
}

// The source is known through one adapter, and another adapter of the same Amity
// hears its request. Both belong to the path, which is set up once at a start.
static void path_through_two_adapters(){
    enum class Known{source_through_b,switch_through_b,through_one_without_an_address};
    for(const auto known:{Known::source_through_b,Known::switch_through_b,Known::through_one_without_an_address})for(const bool added:{false,true})for(const bool answers:{true,false}){
        auto wired=theater(true);for(auto& device:wired[receiver_line].devices)device.answers_route=answers&&device.type==4;
        const bool without=known==Known::through_one_without_an_address;if(without)wired[console_line].devices=wired[player_line].devices={};
        if(added){wired.emplace_back();wired.back().gpios={9,10};}
        Theater t(std::move(wired));const std::vector<std::pair<int,int>> path{{1,2},{5,6},{7,8}};
        if(added){t.add_main({{9,10}});t.add_member(path);}else t.add_main(path);
        const auto& owner=added?*t.member:*t.main;const uint8_t other=without?2:1;const bool as_switch=known==Known::switch_through_b;
        t.configure({{"Stream","tv","streamer","receiver",as_switch?"switch":"",static_cast<uint8_t>(as_switch?1:0)},{"Vinyl","tv","","receiver","receiver",5}},
            {{"tv",owner.name(0,m::Side::front,"TV")},{"receiver",owner.name(0,m::Side::back,"Receiver")},{"switch",owner.name(other,m::Side::front,"Receiver")},
             {"streamer",as_switch?owner.name(0,m::Side::back,"Streamer"):owner.name(other,m::Side::front,"Streamer")}});
        t.boot();CHECK(owner.hub.adapter_runtime_snapshot().at(other).effective_front_physical.has_value()==!without);
        for(const int from:{-1,1}){
            t.select(from);t.select(0);
            EXPECT(routing()==2&&each_once()&&lines[display_line].route==0x1000&&lines[receiver_line].route==0x1100&&device("Streamer").on,"known=%d added=%d answers=%d from=%d routing=%u",static_cast<int>(known),added,answers,from,routing());
        }
    }
}

// The picture comes from TV input 3, which the TV itself selects. A player
// behind an adapter wakes: the adapter announces, then the TV selects.
static void display_is_the_switch(){
    for(const bool other_adapter:{false,true}){
        std::vector<Line> wired(other_adapter?3:2);
        wired[0].gpios={1};wired[0].devices={{"TV",0,0,0}};wired[1].gpios={2};wired[1].devices={{"Player",4,0x1000,4}};
        if(other_adapter){wired[0].gpios.push_back(5);wired[2].gpios={6};wired[2].devices={{"Game",4,0x2000,4}};}
        Theater t(std::move(wired));if(other_adapter)t.add_main({{1,2},{5,6}});else t.add_main({{1,2}});
        t.configure({{"Computer","tv","","","tv",3}},{{"tv",t.main->name(0,m::Side::front,"TV")}});t.boot();t.select(0);
        CHECK(lines[0].route==0x0300);
        for(int phase=0;phase<10;++phase){
            auto& thief=device(other_adapter?"Game":"Player");t.run_ms(phase);passed.clear();announce(thief);t.run_ms(2500);
            EXPECT(lines[0].route==0x0300&&!thief.on&&each_once()&&standbys()==1,"other_adapter=%d phase=%d",other_adapter,phase);
        }
        require_silence(t,"display is the switch");
    }
}
// The receiver was selected as the switch through adapter B, on its Display
// side. B restores the receiver's input, A the display's.
static void switch_ahead_of_an_adapter(){
    for(const auto owners:any_owners){
        Theater t(theater(false));add_amities(t,owners);
        t.configure({{"Vinyl","tv","","receiver","receiver",5}},{{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_b(t,owners,m::Side::front,"Receiver")}});
        t.boot();t.scan();t.select(0);EXPECT(in_place(turntable),"owners=%d",static_cast<int>(owners));
        for(const auto* name:{"Streamer","Disc","Console"})for(int phase=0;phase<10;++phase){
            auto& thief=device(name);t.run_ms(phase);passed.clear();announce(thief);t.run_ms(2500);
            EXPECT(in_place(turntable)&&!thief.on&&each_once()&&standbys()==1,"owners=%d thief=%s phase=%d",static_cast<int>(owners),name,phase);
            if(thief.physical!=0x1200)CHECK(count(5,{0x44,0x69,0x05})==1&&count(1,{0x82,0x10,0x00})==1);
        }
        require_silence(t,"switch ahead of an adapter");
    }
}
// The same switch, but the console is on a second receiver behind adapter B, with
// the first one's name. If the scan missed the switch's name, the start looks for
// it on B's Display side only.
static void switch_shares_its_name(){
    for(const auto owners:any_owners)for(const bool missed_name:{false,true}){
        auto wired=theater(false);wired[console_line].devices[0].physical=0x1210;wired[console_line].devices.push_back({"Receiver",5,0x1200,5});
        wired[receiver_line].device("Receiver").answers_name=!missed_name;
        Theater t(std::move(wired));add_amities(t,owners);auto &receiver=lines[receiver_line].device("Receiver"),&other=lines[console_line].device("Receiver");
        t.configure({{"Vinyl","tv","","","receiver",5}},{{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_b(t,owners,m::Side::front,"Receiver")}});
        t.boot();if(missed_name)t.run_ms(121000);
        receiver.answers_name=true;passed.clear();t.select(0);if(missed_name)t.boot();
        const auto scanned=[](int gpio){return std::any_of(passed.begin(),passed.end(),[&](const Passed& sent){return sent.gpio==gpio&&sent.frame.data[1]==0x83;});};
        const auto right_one=[&]{return in_place(turntable)&&!other.on&&count(5,{0x44,0x69,0x05})==1&&!count(6,{0x44,0x69,0x05})&&!count(6,{0x44,0x6d});};
        EXPECT(right_one()&&scanned(5)==missed_name&&!scanned(1)&&!scanned(2)&&!scanned(6),"owners=%d missed_name=%d start",static_cast<int>(owners),missed_name);
        for(const auto* name:{"Streamer","Console"}){
            auto& thief=device(name);passed.clear();announce(thief);t.run_ms(2500);
            EXPECT(right_one()&&!thief.on&&standbys()==1,"owners=%d missed_name=%d thief=%s",static_cast<int>(owners),missed_name,name);
        }
        require_silence(t,"switch shares its name");
    }
}
// Two players with the same name, each behind its own adapter on the display.
// One name on two wires is two devices.
static void same_name_on_another_wire(){
    for(const auto owners:any_owners)for(const bool second:{false,true}){
        std::vector<Line> wired(3);
        wired[0].gpios={1,5};wired[0].devices={{"TV",0,0,0}};
        wired[1].gpios={2};wired[1].devices={{"Player",4,0x1000,4}};wired[2].gpios={6};wired[2].devices={{"Player",4,0x2000,4}};
        Theater t(std::move(wired));add_amities(t,owners);
        t.configure({{"Watch","tv","player","","",0}},{{"tv",second?on_b(t,owners,m::Side::front,"TV"):on_a(t,owners,m::Side::front,"TV")},
            {"player",second?on_b(t,owners,m::Side::back,"Player"):on_a(t,owners,m::Side::back,"Player")}});
        t.boot();t.select(0);
        auto &source=lines[second?2:1].devices[0],&other=lines[second?1:2].devices[0];
        for(int phase=0;phase<10;++phase){
            t.run_ms(phase);passed.clear();announce(source);t.run_ms(1500);EXPECT(source.on&&!routing()&&!standbys(),"owners=%d second=%d phase=%d",static_cast<int>(owners),second,phase);
            passed.clear();announce(other);t.run_ms(2500);
            EXPECT(source.on&&!other.on&&standbys()==1,"owners=%d second=%d phase=%d",static_cast<int>(owners),second,phase);
        }
        require_silence(t,"same name on another wire");
    }
}
// A device directly on the display was chosen there by the user. No adapter
// has a device behind it that took over, so none interferes.
static void display_shows_something_else(){
    auto wired=theater(false);wired[display_line].devices.push_back({"Camera",8,0x2000,4});
    for(const auto owners:any_owners){
        Theater t(wired);for(auto& line:lines)for(auto& d:line.devices)d.port=std::make_shared<Port>(),d.port->board=0,attached(d);
        add_amities(t,owners);configure(t,owners);t.select(console);
        passed.clear();announce(device("Camera"));t.run_ms(2500);
        EXPECT(device("Camera").on&&lines[display_line].route==0x2000&&!routing()&&!standbys(),"owners=%d",static_cast<int>(owners));
    }
}

// A receiver with an output for each display joins their lines into its own, so
// their adapters meet on their Source side. One of them has the current source,
// and the others hear it too. What it says when its input is selected must not
// be another theft to them, whether or not they know each other's vendor IDs.
static void displays_on_one_receiver(){
    for(const int displays:{2,3})for(const bool ids:{true,false})for(const int chosen:{0,1}){
        missed=ids?nullptr:missed_amity_id;
        std::vector<Line> wired(static_cast<size_t>(displays)+1);std::vector<std::pair<int,int>> adapters;
        wired[0].devices={{"Receiver",5,0x1000,5},{"Streamer",4,0x1100,4},{"Disc",11,0x1300,4}};for(auto& d:wired[0].devices)d.answers_route=d.type==4;
        for(int n=0;n<displays;++n){
            adapters.push_back({4*n+1,4*n+2});wired[0].gpios.push_back(4*n+2);
            wired[static_cast<size_t>(n)+1].gpios={4*n+1};wired[static_cast<size_t>(n)+1].devices={{"TV",0,0,0}};
        }
        Theater t(std::move(wired));t.add_main(adapters);const auto adapter=static_cast<uint8_t>(chosen);
        t.configure({{"Stream","tv","streamer","receiver","",0}},{{"tv",t.main->name(adapter,m::Side::front,"TV")},{"receiver",t.main->name(adapter,m::Side::back,"Receiver")},{"streamer",t.main->name(adapter,m::Side::back,"Streamer")}});
        t.boot();t.select(0);auto& source=device("Streamer");const auto asleep=source.standbys;
        const auto running=[&]{return lines[0].route==0x1100&&source.on&&source.standbys==asleep;};
        passed.clear();t.run_ms(20000);EXPECT(running()&&!routing()&&!standbys(),"displays=%d ids=%d chosen=%d after the start",displays,ids,chosen);
        for(int phase=0;phase<10;phase+=3){
            t.run_ms(phase);passed.clear();announce(source);t.run_ms(2000);
            EXPECT(running()&&!routing()&&!standbys(),"displays=%d ids=%d chosen=%d phase=%d: the source",displays,ids,chosen,phase);
            passed.clear();announce(device("Disc"));t.run_ms(2500);
            EXPECT(running()&&!device("Disc").on&&each_once(),"displays=%d ids=%d chosen=%d phase=%d: a thief",displays,ids,chosen,phase);
        }
        require_silence(t,"displays on one receiver");
    }
    missed=nullptr;
}
// The console was on the receiver before adapter B was plugged in ahead of it.
// B can have taken the console's address there, and then adapter A still has
// the console's name for it.
static void adapter_takes_over_an_address(){
    unsigned taken=0;
    for(int ms=0;ms<5000;ms+=250){
        auto wired=theater(false);auto &receiver=wired[receiver_line],&behind=wired[console_line];
        const auto player=behind.devices[0];behind={};receiver.gpios={2};receiver.devices[1]=player; // Instead of the streamer.
        Theater t(std::move(wired));add_amities(t,Owners::one);
        t.configure({{"Game","tv","console","receiver","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")},{"console",t.main->name(1,m::Side::back,"Console")}});
        t.boot();t.run_ms(ms);
        auto moved=lines[receiver_line].devices[1];lines[receiver_line].devices.erase(lines[receiver_line].devices.begin()+1);
        lines[receiver_line].gpios={2,5};lines[console_line].gpios={6};lines[console_line].devices={moved};
        t.run_ms(12000);say(lines[console_line].devices[0],physical_report(moved));t.run_ms(3000);
        taken+=address_of(5)==4;
        latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(0)==ESP_OK);t.run_ms(4000);
        EXPECT(lines[display_line].route==0x1000&&lines[receiver_line].route==0x1200&&device("Console").on&&routing()<=6,"ms=%d address=%u",ms,address_of(5));
        require_silence(t,"adapter takes over an address");
    }
    CHECK(taken);
}
// A plain HDMI switch gives all its players one address. Another player there
// is where the activity's path leads already. Selecting that input again would
// wake both, over and over.
static void two_players_on_one_input(){
    auto wired=theater(false);auto other=wired[receiver_line].devices.back();wired[receiver_line].devices.pop_back();other.physical=0x1100;
    Theater t(std::move(wired));add_amities(t,Owners::one);configure(t,Owners::one);t.select(streamer);CHECK(in_place(streamer));
    attached(other);lines[receiver_line].devices.push_back(other);
    for(int phase=0;phase<10;++phase){
        t.run_ms(phase);passed.clear();announce(device("Disc"));t.run_ms(2500);
        EXPECT(in_place(streamer)&&!routing()&&!standbys(),"phase=%d",phase);
    }
    require_silence(t,"two players on one input");
}

// A receiver or switch passes the picture on. It can say so itself whenever one
// of its inputs is selected. Selecting the input again would never end. What it
// plays by itself, like a tuner, is left alone too. A thief is still a thief.
static void require_passes_on(Theater& t,int activity,const char* name,uint16_t input,const char* what){
    auto& device_on_path=device(name);auto& thief=device("Disc");const auto asleep=device_on_path.standbys;
    passed.clear();t.select(activity);t.run_ms(10000);
    EXPECT(device_on_path.standbys==asleep&&routing()<=4,"%s, activity=%d: %u messages for an input after the start, %u Standbys",what,activity,routing(),device_on_path.standbys-asleep);
    passed.clear();announce(device_on_path);t.run_ms(4000);
    EXPECT(device_on_path.on&&device_on_path.standbys==asleep&&!routing()&&!standbys(),"%s, activity=%d: its own",what,activity);
    for(int n=0;n<2;++n){
        passed.clear();announce(thief);t.run_ms(4000);
        EXPECT(!thief.on&&device_on_path.on&&device_on_path.standbys==asleep&&each_once()&&(!input||lines[receiver_line].route==input),"%s, activity=%d: a thief",what,activity);
    }
    require_silence(t,what);
}
static constexpr std::array<unsigned,4> any_answer{set_stream_path,input_command,active_source_heard,set_stream_path|input_command|active_source_heard};
static void receiver_announces_itself(){
    char what[80];
    for(const auto owners:any_owners)for(const unsigned after:any_answer){
        {   // With a source, with the console behind its own adapter, and with a turntable.
            Theater t(theater(false));add_amities(t,owners);configure(t,owners);device("Receiver").speaks_after=after;
            std::snprintf(what,sizeof(what),"owners=%d after=%u",static_cast<int>(owners),after);
            for(const int activity:{console,streamer,turntable})require_passes_on(t,activity,"Receiver",input_of(activity),what);
        }
        {   // The activities know the receiver through adapter B, on its Display side.
            Theater t(theater(false));add_amities(t,owners);
            t.configure({{"Game","tv","console","","",0},{"Stream","tv","streamer","","",0},{"Vinyl","tv","","","receiver",5}},{{"tv",on_a(t,owners,m::Side::front,"TV")},
                {"receiver",on_b(t,owners,m::Side::front,"Receiver")},{"streamer",on_b(t,owners,m::Side::front,"Streamer")},{"console",on_b(t,owners,m::Side::back,"Console")}});
            t.boot();t.scan();device("Receiver").on=true;device("Receiver").speaks_after=after;
            std::snprintf(what,sizeof(what),"owners=%d after=%u, known through B",static_cast<int>(owners),after);
            for(const int activity:{console,streamer,turntable})require_passes_on(t,activity,"Receiver",input_of(activity),what);
        }
        {   // It is all that the activity uses, or gives the sound to the TV's own picture.
            Theater t(theater(false));add_amities(t,owners);
            t.configure({{"Radio","","","receiver","",0},{"Television","tv","","receiver","",0}},{{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")}});
            t.boot();device("Receiver").speaks_after=after;
            std::snprintf(what,sizeof(what),"owners=%d after=%u, sound only",static_cast<int>(owners),after);
            for(const int activity:{0,1})require_passes_on(t,activity,"Receiver",0,what);
        }
    }
    // It has an output for each of two displays, and both adapters hear it.
    for(const unsigned after:any_answer){
        std::vector<Line> wired(3);wired[display_line].gpios={1};wired[display_line].devices={{"TV",0,0,0}};wired[2].gpios={5};wired[2].devices={{"Projector",0,0,0}};
        wired[receiver_line].gpios={2,6};wired[receiver_line].devices={{"Receiver",5,0x1000,5},{"Streamer",4,0x1100,4},{"Disc",11,0x1300,4}};for(auto& d:wired[receiver_line].devices)d.answers_route=d.type==4;
        Theater t(std::move(wired));t.add_main({{1,2},{5,6}});
        t.configure({{"Stream","tv","streamer","receiver","",0},{"Vinyl","tv","","receiver","receiver",5}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")},{"streamer",t.main->name(0,m::Side::back,"Streamer")}});
        t.boot();device("Receiver").speaks_after=after;std::snprintf(what,sizeof(what),"two displays, after=%u",after);
        require_passes_on(t,0,"Receiver",0x1100,what);require_passes_on(t,1,"Receiver",0x1500,what);
    }
}
// A small switch on receiver input 3 has the streamer behind it. Adapter A hears
// it from the receiver's far side, adapter B from beside it.
static void switch_box_announces_itself(){
    char what[80];
    for(const auto owners:any_owners)for(const bool through_b:{false,true})for(const unsigned after:any_answer){
        auto wired=theater(false);auto& on_receiver=wired[receiver_line].devices;on_receiver[1].physical=0x1310;on_receiver[2].physical=0x1400;on_receiver.push_back({"Box",9,0x1300,3});
        Theater t(std::move(wired));add_amities(t,owners);
        t.configure({{"Stream","tv","streamer","receiver","",0}},{{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},
            {"streamer",through_b?on_b(t,owners,m::Side::front,"Streamer"):on_a(t,owners,m::Side::back,"Streamer")}});
        t.boot();t.scan();device("Box").on=true;device("Box").speaks_after=after;std::snprintf(what,sizeof(what),"owners=%d through_b=%d after=%u",static_cast<int>(owners),through_b,after);
        require_passes_on(t,0,"Box",0x1310,what);
    }
}
// A second TV is straight on the receiver's other output, so its line is the
// receiver's own. Everything is behind a TV. One that announces itself is put in
// Standby like any other source, but not for what it says to a selection.
static void display_on_the_receivers_line(){
    for(const auto owners:any_owners)for(const unsigned after:{0u,1u,4u,7u})for(const int activity:{console,streamer,turntable}){
        auto wired=theater(false);wired[receiver_line].devices.push_back({"Bedroom",0,0,0});
        Theater t(std::move(wired));add_amities(t,owners);configure(t,owners);auto& second=device("Bedroom");second.speaks_after=after;
        const auto asleep=second.standbys;passed.clear();t.select(activity);t.run_ms(10000);
        EXPECT(second.standbys==asleep&&routing()<=4,"owners=%d after=%u activity=%d routing=%u",static_cast<int>(owners),after,activity,routing());
        passed.clear();announce(second);t.run_ms(4000);
        EXPECT(!second.on&&second.standbys==asleep+1&&each_once(),"owners=%d after=%u activity=%d",static_cast<int>(owners),after,activity);
        passed.clear();announce(device("Disc"));t.run_ms(4000);
        EXPECT(!device("Disc").on&&lines[receiver_line].route==input_of(activity)&&routing()<=6,"owners=%d after=%u activity=%d: a thief",static_cast<int>(owners),after,activity);
        require_silence(t,"display on the receiver's line");
    }
}
// Something seems to be connected through a player: a device that is gone, or
// another adapter. The activity has nothing behind it, so it is a thief.
static void player_with_something_behind_it(){
    enum class Behind {nothing,gone,adapter};
    for(const auto owners:any_owners)for(const auto behind:{Behind::nothing,Behind::gone,Behind::adapter}){
        {   // On a receiver input.
            auto wired=theater(true);if(behind==Behind::gone)wired[receiver_line].devices.push_back({"Gone",9,0x1310,4});
            if(behind==Behind::adapter)wired[player_line].devices[0].physical=0x1310;
            Theater t(std::move(wired));add_amities(t,owners,true);configure(t,owners);
            if(behind==Behind::gone)lines[receiver_line].devices.pop_back();
            for(const int activity:{console,streamer,turntable}){
                t.select(activity);passed.clear();announce(device("Disc"));t.run_ms(3000);
                EXPECT(in_place(activity)&&!device("Disc").on&&standbys()==1&&each_once(),"owners=%d behind=%d activity=%d",static_cast<int>(owners),static_cast<int>(behind),activity);
            }
        }
        {   // On an input of the TV, whose other input has the current source.
            std::vector<Line> wired(4);wired[0].gpios={1,5};wired[0].devices={{"TV",0,0,0}};wired[1].gpios={2};wired[1].devices={{"Player",4,0x1000,4}};wired[2].gpios={6};wired[2].devices={{"Game",4,0x2000,4}};
            if(behind==Behind::gone)wired[1].devices.push_back({"Gone",8,0x1100,4});
            if(behind==Behind::adapter){wired[1].gpios.push_back(7);wired[3].gpios={8};wired[3].devices={{"Idle",4,0x1100,4}};}
            Theater t(std::move(wired));add_amities(t,owners,behind==Behind::adapter);
            t.configure({{"Game","tv","game","","",0}},{{"tv",on_b(t,owners,m::Side::front,"TV")},{"game",on_b(t,owners,m::Side::back,"Game")}});t.boot();
            if(behind==Behind::gone)lines[1].devices.pop_back();
            t.select(0);CHECK(lines[0].route==0x2000);passed.clear();announce(device("Player"));t.run_ms(3000);
            EXPECT(!device("Player").on&&standbys()==1,"owners=%d behind=%d on the TV",static_cast<int>(owners),static_cast<int>(behind));
        }
    }
}

// A receiver announces itself as soon as the activity switches it on, before an
// input is selected on it. The activity must not turn it off again.
static void receiver_announces_its_power_on(){
    for(const auto owners:any_owners)for(const bool known_through_b:{false,true})for(const bool as_switch:{false,true})for(const unsigned after:{0u+switched_on,0u+(switched_on|set_stream_path|input_command|active_source_heard)}){
        Theater t(theater(false));add_amities(t,owners);
        t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0},{"Vinyl","tv","","receiver",as_switch?"receiver":"",static_cast<uint8_t>(as_switch?5:0)}},{{"tv",on_a(t,owners,m::Side::front,"TV")},
            {"receiver",known_through_b?on_b(t,owners,m::Side::front,"Receiver"):on_a(t,owners,m::Side::back,"Receiver")},{"streamer",on_a(t,owners,m::Side::back,"Streamer")},{"console",on_b(t,owners,m::Side::back,"Console")}});
        t.boot();t.scan();auto& receiver=device("Receiver");receiver.speaks_after=after;
        for(const int activity:{console,streamer,turntable})for(const int phase:{0,3,7}){
            t.select(off);receiver.on=false;t.run_ms(phase);const auto asleep=receiver.standbys;passed.clear();t.select(activity);t.run_ms(5000);
            EXPECT(receiver.on&&receiver.standbys==asleep&&routing()<=8&&(!as_switch||in_place(activity)),"owners=%d through_b=%d switch=%d after=%u activity=%d: on=%d standbys=%u routing=%u",
                static_cast<int>(owners),known_through_b,as_switch,after,activity,receiver.on,receiver.standbys-asleep,routing());
            require_silence(t,"receiver announces its power-on");
        }
    }
    // The same for a display that is straight on the receiver's other output.
    for(const auto owners:any_owners)for(int phase=0;phase<10;phase+=3){
        auto wired=theater(false);wired[receiver_line].devices.push_back({"Bedroom",0,0,0});
        Theater t(std::move(wired));add_amities(t,owners);
        t.configure({{"Stream","bedroom","streamer","receiver","",0}},{{"bedroom",on_a(t,owners,m::Side::back,"Bedroom")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},{"streamer",on_a(t,owners,m::Side::back,"Streamer")}});
        t.boot();auto& display=device("Bedroom");display.speaks_after=switched_on;t.select(off);display.on=false;t.run_ms(phase);const auto asleep=display.standbys;t.select(0);t.run_ms(5000);
        EXPECT(display.on&&display.standbys==asleep&&lines[receiver_line].route==0x1100,"owners=%d phase=%d: a display",static_cast<int>(owners),phase);
    }
}
// Every device answers what selects an input, and the activity has no source to
// tell its input from. Its switch is told one, and what is ahead of that input
// has to be known all the same, or the answers and the repairs never end.
static void everything_answers_the_switch(){
    struct Shape{const char *source,*through,*audio,*display;bool box;};
    for(const auto& shape:{Shape{"","box","receiver","tv",true},{"","receiver","receiver","bedroom",false},{"","receiver-b","receiver","tv",false},{"","receiver-b","","bedroom",false},{"absent","receiver","","tv",false}})
        for(const auto owners:any_owners)for(const unsigned after:{0u+active_source_heard,0u+(input_command|active_source_heard),0u+(set_stream_path|input_command|active_source_heard|switched_on)}){
            auto wired=theater(false);auto& on_receiver=wired[receiver_line].devices;on_receiver.push_back({"Bedroom",0,0,0});if(shape.box)on_receiver.push_back({"Box",9,0x1500,3});
            for(auto& line:wired)for(auto& device:line.devices)if(device.type!=4)device.speaks_after=after;
            if(shape.box)on_receiver.back().speaks_after|=input_command;
            Theater t(std::move(wired));add_amities(t,owners);
            t.configure({{"Vinyl",shape.display,shape.source,shape.audio,shape.through,5}},{{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},{"receiver-b",on_b(t,owners,m::Side::front,"Receiver")},
                {"box",on_a(t,owners,m::Side::back,"Box")},{"bedroom",on_a(t,owners,m::Side::back,"Bedroom")},{"absent",on_b(t,owners,m::Side::back,"Absent")}});
            t.boot();
            for(const char* speaker:{"","Receiver","Bedroom","Disc"}){
                if(!*speaker){t.select(off);for(auto& line:lines)for(auto& device:line.devices)device.on=false;t.select(0);}
                else announce(device(speaker));
                t.run_ms(4000);char what[160];std::snprintf(what,sizeof(what),"source=%s switch=%s audio=%s display=%s owners=%d after=%u speaker=%s",shape.source,shape.through,shape.audio,shape.display,static_cast<int>(owners),after,speaker);
                require_silence(t,what);EXPECT(device("Receiver").on,"%s",what);
            }
        }
}
// The user scans while the receiver announces itself. The scan has cleared its
// name, by which it is known as the activity's switch or audio device.
static void receiver_announces_itself_in_a_scan(){
    for(const auto owners:any_owners){
        Theater t(theater(false));add_amities(t,owners);
        t.configure({{"Radio","","","receiver","",0},{"Vinyl","tv","","receiver","receiver",5}},{{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")}});
        t.boot();auto& receiver=device("Receiver");
        for(const int activity:{0,1}){
            t.select(activity);const auto asleep=receiver.standbys;
            for(int ms=0;ms<=6000;ms+=250){
                passed.clear();for(auto* amity:{t.main.get(),t.member.get()})if(amity){latest_task=amity->task;CHECK(amity->hub.discover());}
                latest_task=t.main->task;t.run_ms(ms);announce(receiver);t.boot();
                EXPECT(receiver.on&&receiver.standbys==asleep&&!routing(),"owners=%d activity=%d ms=%d",static_cast<int>(owners),activity,ms);
            }
        }
    }
}
// The user gave the Amities the names that their equipment has. They still know
// which is which, also where one adapter tells the others what it hears.
static void named_like_equipment(std::array<const char*,3> names,void (*scenario)()){
    const auto before=std::exchange(hostname,[names](unsigned number){return std::string(names.at(number-1));});scenario();hostname=before;
}
static void amities_named_like_equipment(){
    for(const auto& names:{std::array<const char*,3>{"Receiver","Console","TV"},{"Streamer","Receiver","Disc"}})named_like_equipment(names,one_theft);
    named_like_equipment({"Streamer","Receiver","Disc"},receiver_announces_its_power_on);
}
static void scan_with_such_names(){named_like_equipment({"Streamer","Receiver","Disc"},receiver_announces_itself_in_a_scan);}
// A console on receiver input 3 has an HDMI input of its own, with a cable box on
// it. The user starts the cable box and changes their mind. The last request for
// it can arrive after the new activity's input. The console then takes over.
static void request_from_the_last_activity(){
    for(const int split:{1,2,3})for(const int64_t delay_ms:{150,400})for(const int through:{0,1,2}){
        // The main has adapter A, adapters A and B, or there are three Amities.
        if(split==3&&delay_ms!=150)continue;
        auto wired=theater(true);auto& on_receiver=wired[receiver_line].devices;on_receiver.push_back({"Cable",3,0x1310,3});on_receiver.back().answers_route=false;
        Theater t(std::move(wired));t.link_delay_us=delay_ms*1000;Amity* third=nullptr;
        if(split==1){t.add_main({{1,2}});t.add_member({{5,6},{7,8}});}
        else if(split==2){t.add_main({{1,2},{5,6}});t.add_member({{7,8}});}
        else{t.add_main({{1,2}});t.add_member({{5,6}});third=&t.add_other({{7,8}},3,true);}
        const auto through_a=[&](m::Side side,const char* name){return t.main->name(0,side,name);};
        const auto through_b=[&](m::Side side,const char* name){return split==2?t.main->name(1,side,name):t.member->name(0,side,name);};
        const auto through_c=[&](m::Side side,const char* name){return split==1?t.member->name(1,side,name):split==2?t.member->name(0,side,name):third->name(0,side,name);};
        t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0},{"Vinyl","tv","","receiver","receiver",5},{"Cable","tv","cable","receiver","",0}},
            {{"tv",through_a(m::Side::front,"TV")},{"receiver",through_a(m::Side::back,"Receiver")},{"streamer",through_a(m::Side::back,"Streamer")},{"console",through_b(m::Side::back,"Console")},
             {"cable",through==0?through_a(m::Side::back,"Cable"):through==1?through_b(m::Side::front,"Cable"):through_c(m::Side::front,"Cable")}});
        t.boot();t.scan();
        for(const int next:{console,streamer,turntable})for(const int apart:{100,250,450}){
            t.select(off);
            for(const int activity:{3,next}){latest_task=t.main->task;CHECK(t.main->hub.request_activity(activity)==ESP_OK);t.run_ms(apart);}
            t.run_ms(4000);
            for(int n=0;n<2;++n){
                passed.clear();announce(device("Disc"));t.run_ms(3000);
                EXPECT(!device("Disc").on&&lines[receiver_line].route==input_of(next),"split=%d delay=%lld through=%d next=%d apart=%d theft %d",split,static_cast<long long>(delay_ms),through,next,apart,n+1);
            }
        }
    }
}

// A theft at every moment of an activity's start.
static void during_a_start(){
    for(const auto owners:any_owners)for(const int activity:{console,streamer,turntable}){
        Theater t(theater(false));add_amities(t,owners);configure(t,owners);
        for(const int from:{off,activity==console?streamer:console})for(int ms=from==off?0:50;ms<=1100;ms+=100){
            t.select(from);latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(activity)==ESP_OK);
            // The member's part of the selection has reached it.
            t.run_ms(ms+20);announce(device("Disc"));t.run_ms(3500);
            EXPECT(in_place(activity)&&!device("Disc").on&&!t.main->hub.activity_setup_in_progress(),"owners=%d activity=%d from=%d ms=%d",static_cast<int>(owners),activity,from,ms);
            CHECK(!t.member||!t.member->hub.activity_setup_in_progress());
        }
        require_silence(t,"during a start");
    }
}
// The user changes their mind while the first choice's source is being asked
// for. That source still answers, after the second choice's has its input.
static void quick_second_choice(){
    for(const auto owners:any_owners)for(const auto& [first,second]:{std::pair{streamer,console},std::pair{console,streamer}}){
        Theater t(theater(false));add_amities(t,owners);configure(t,owners);
        for(int apart=0;apart<=700;apart+=50)for(const int answer:{150,350,600}){
            t.select(off);latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(first)==ESP_OK);t.run_ms(apart);
            CHECK(t.main->hub.request_activity(second)==ESP_OK);t.run_ms(answer);announce(device(first==streamer?"Streamer":"Console"));t.run_ms(4000);
            EXPECT(in_place(second)&&!device(first==streamer?"Streamer":"Console").on,"owners=%d first=%d apart=%d answer=%d",static_cast<int>(owners),first,apart,answer);
        }
        require_silence(t,"quick second choice");
    }
}
// The second choice comes while the first one starts, and another Amity has its
// source. News of it reaches each Amity in its own time, also behind the other
// Amity's messages on the shared line. The last choice has the display and the
// sound, its source is on, and what only the first one uses is off.
static void second_choice_for_another_amity(bool three){
    constexpr int player=3;unsigned most=0,starts=0;
    struct Delays{int added,third;};
    for(const bool main_has_display:{true,false})for(const auto delays:three?std::vector<Delays>{{10,10},{50,150},{400,10},{10,400}}:std::vector<Delays>{{10,10},{60,60},{150,150},{400,400}}){
        // The player is on an adapter of the Amity with the console, or of a third one.
        Theater t(theater(true));t.link_delay_us=delays.added*1000;t.others_delay_us=delays.third*1000;
        const std::vector<std::pair<int,int>> a{{1,2}},b=three?std::vector<std::pair<int,int>>{{5,6}}:std::vector<std::pair<int,int>>{{5,6},{7,8}};
        t.add_main(main_has_display?a:b);t.add_member(main_has_display?b:a);auto& c=three?t.add_other({{7,8}},3,true):main_has_display?*t.member:*t.main;
        const auto& display=main_has_display?*t.main:*t.member;const auto& other=main_has_display?*t.member:*t.main;
        t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0},{"Vinyl","tv","","receiver","receiver",5},{"Play","tv","player","receiver","",0}},
            {{"tv",display.name(0,m::Side::front,"TV")},{"receiver",display.name(0,m::Side::back,"Receiver")},{"streamer",display.name(0,m::Side::back,"Streamer")},
             {"console",other.name(0,m::Side::back,"Console")},{"player",c.name(three?0:1,m::Side::back,"Player")}});
        t.boot();t.scan();
        const std::array<const char*,4> sources{"Console","Streamer","","Player"};
        unsigned turn=0;
        for(const auto& [first,second]:std::vector<std::pair<int,int>>{{console,streamer},{streamer,console},{turntable,player},{player,turntable},{player,streamer},{streamer,off}})
        for(const int apart:{50,130,210,290,440,600}){
            // From Off, or back to what was on before.
            const int before=turn%2?second:static_cast<int>(off);const bool answers=turn%4<2;++turn;
            for(auto& line:lines)for(auto& d:line.devices)d.answers_route=answers&&d.type==4;
            t.select(before);t.run_ms(1000+2*delays.added+2*delays.third);
            latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(first)==ESP_OK);t.run_ms(apart);
            latest_task=t.main->task;CHECK(t.main->hub.request_activity(second)==ESP_OK);t.run_ms(4000);
            const uint16_t input=second==player?0x1400:input_of(second);
            bool right=second==off?!device("TV").on&&!device("Receiver").on:
                lines[display_line].route==0x1000&&lines[receiver_line].route==input&&device("TV").on&&device("Receiver").on;
            for(const int source:std::array<int,3>{console,streamer,player})right=right&&device(sources[static_cast<size_t>(source)]).on==(source==second);
            EXPECT(right,"three=%d main_has_display=%d delays=%d/%d answers=%d before=%d first=%d second=%d apart=%d",three,main_has_display,delays.added,delays.third,answers,before,first,second,apart);
            most=std::max(most,routing());++starts;EXPECT(routing()<=12,"first=%d second=%d apart=%d routing=%u",first,second,apart,routing());
        }
        require_silence(t,"second choice for another Amity");
    }
    std::printf("%u second choices, most messages that select an input: %u\n",starts,most);
}
// The turntable, then the player at a third Amity, and right after that the
// console at the second one. The third Amity still selects the player's input
// when the main, which has set the receiver to the turntable, is on the console.
static void third_amity_is_late(){
    constexpr int player=3;
    for(const int delay_ms:{30,80,150})for(const bool answers:{false,true}){
        auto wired=theater(true);for(auto& line:wired)for(auto& d:line.devices)d.answers_route=answers&&d.type==4;
        Theater t(std::move(wired));t.link_delay_us=delay_ms*1000;t.add_main({{1,2}});t.add_member({{5,6}});auto& third=t.add_other({{7,8}},3,true);
        t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0},{"Vinyl","tv","","receiver","receiver",5},{"Play","tv","player","receiver","",0}},
            {{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")},{"streamer",t.main->name(0,m::Side::back,"Streamer")},
             {"console",t.member->name(0,m::Side::back,"Console")},{"player",third.name(0,m::Side::back,"Player")}});
        t.boot();t.scan();
        for(const int first:{250,400,800})for(const int then:{140,180,220}){
            t.select(off);t.run_ms(1000+4*delay_ms);passed.clear();
            for(const auto& [activity,ms]:{std::pair{static_cast<int>(turntable),first},std::pair{player,then},std::pair{static_cast<int>(console),4000}}){latest_task=t.main->task;CHECK(t.main->hub.request_activity(activity)==ESP_OK);t.run_ms(ms);}
            EXPECT(in_place(console)&&!device("Player").on,"delay=%d answers=%d first=%d then=%d",delay_ms,answers,first,then);
        }
    }
}
// A theft at every moment of a scan of all wires.
static void during_a_scan(){
    for(const auto owners:any_owners)for(const int activity:{console,turntable}){
        Theater t(theater(false));add_amities(t,owners);configure(t,owners);t.select(activity);
        for(int ms=0;ms<=8000;ms+=1000){
            passed.clear();for(auto* amity:{t.main.get(),t.member.get()})if(amity){latest_task=amity->task;CHECK(amity->hub.discover());}
            // The scan's questions are ahead of the thief's Standby.
            latest_task=t.main->task;t.run_ms(ms);announce(device("Disc"));t.boot();
            EXPECT(in_place(activity)&&!device("Disc").on&&standbys()==1,"owners=%d activity=%d ms=%d",static_cast<int>(owners),activity,ms);
        }
        require_silence(t,"during a scan");
    }
}
// With nothing current, any source that announces itself turns the hearing
// adapter's two wires off, and no path is set up.
static void while_off(){
    for(const auto owners:any_owners){
        Theater t(theater(true));add_amities(t,owners,true);configure(t,owners);
        for(const int before:{console,streamer,turntable})for(int phase=0;phase<10;++phase){
            t.select(before);t.select(off);t.run_ms(phase);passed.clear();announce(device("Disc"));t.run_ms(2500);
            EXPECT(!device("Disc").on&&!routing()&&standbys()==2&&count(1,{0x36})==1&&count(2,{0x36})==1,"owners=%d before=%d phase=%d",static_cast<int>(owners),before,phase);
        }
    }
}
// The member has the display and the receiver, and is off. The main starts an
// activity with a source on the receiver that is saved as its own. The member
// hears the main ask for it, and hears it answer, before the news arrives.
static bool asked_for_streamer(){return std::any_of(passed.begin(),passed.end(),[](const Passed& sent){return sent.gpio&&sent.frame.size==4&&sent.frame.data[1]==0x86&&sent.frame.data[2]==0x11;});}
static void main_has_the_streamer(Theater& t,int64_t delay_ms){
    t.link_delay_us=delay_ms*1000;t.add_main({{5,6}});t.add_member({{1,2}});
    t.configure({{"Stream","tv","streamer","receiver","",0}},{{"tv",t.member->name(0,m::Side::front,"TV")},{"receiver",t.member->name(0,m::Side::back,"Receiver")},{"streamer",t.main->name(0,m::Side::front,"Streamer")}});
    t.boot();
}
static void source_answers_before_the_news(){
    for(const int64_t delay_ms:{10,60,150,400,1500})for(const bool lost:{false,true}){
        Theater t(theater(false));main_has_the_streamer(t,delay_ms);if(lost)t.lose_link();
        for(int again=0;again<3;++again){
            latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(0)==ESP_OK);t.run_ms(4000+2*delay_ms);
            EXPECT(device("Streamer").on&&!standbys()&&lines[receiver_line].route==0x1100&&(lost||(device("TV").on&&device("Receiver").on)),"delay=%lld lost=%d",static_cast<long long>(delay_ms),lost);
            t.select(off);t.run_ms(2*delay_ms);CHECK(!device("Streamer").on);
        }
        t.run_ms(5000);announce(device("Disc"));t.run_ms(3000);CHECK(!device("Disc").on); // Nobody asked for this one.
    }
}
// The user turns it off right after the start. The source was still starting,
// missed that, and answers later.
static void off_before_the_source_answers(){
    for(const int64_t delay_ms:{10,150,400})for(const int off_after:{0,100,300})for(const int answers_after:{50,500,900,2000,4000}){
        Theater t(theater(false));main_has_the_streamer(t,delay_ms);device("Streamer").answers_route=false;
        latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(0)==ESP_OK);while(!asked_for_streamer())t.run_ms(1);
        t.run_ms(off_after);latest_task=t.main->task;CHECK(t.main->hub.request_activity(off)==ESP_OK);
        t.run_ms(answers_after);announce(device("Streamer"));t.run_ms(3000);
        EXPECT(!device("Streamer").on&&!device("TV").on&&!device("Receiver").on,"delay=%lld off_after=%d answers_after=%d",static_cast<long long>(delay_ms),off_after,answers_after);
    }
}
// The member learns of a selection only after the equipment reacts to it. Until
// then the two Amities have different activities, and each other's sources are
// thieves to them. They must not take the input from each other in the
// meantime, and the new activity must have it in the end.
static void selection_arrives_late(){
    unsigned most=0;
    for(const auto owners:{Owners::main_has_display,Owners::member_has_display})for(const int64_t delay_ms:{0,60,180,250,400,600,1500,4000}){
        Theater t(theater(false));t.link_delay_us=delay_ms*1000;add_amities(t,owners);configure(t,owners);
        for(const int activity:{console,streamer,console,turntable,console,streamer,turntable,streamer}){
            latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(activity)==ESP_OK);t.run_ms(4000+2*delay_ms);
            EXPECT(in_place(activity),"owners=%d delay=%lld activity=%d",static_cast<int>(owners),static_cast<long long>(delay_ms),activity);
            most=std::max(most,routing());EXPECT(routing()<=8,"owners=%d delay=%lld activity=%d routing=%u",static_cast<int>(owners),static_cast<long long>(delay_ms),activity,routing());
            require_silence(t,"selection arrives late");
        }
    }
    std::printf("Most messages that select an input during one start: %u\n",most);
}
// A member that lost its main keeps the activity it has. The main's next one
// uses only the main's own equipment, and a thief appears.
static void member_is_out_of_reach(){
    for(const auto owners:{Owners::main_has_display,Owners::member_has_display})for(const int before:{console,streamer,turntable})for(const int next:{console,streamer,turntable}){
        if(before==next||(next==console)!=(owners==Owners::member_has_display))continue;
        // Nothing tells the main that a lost member told the receiver an input.
        if(owners==Owners::member_has_display&&before==turntable)continue;
        Theater t(theater(false));add_amities(t,owners);configure(t,owners);t.select(before);
        t.lose_link();latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(next)==ESP_OK);t.run_ms(4000);
        for(int phase=0;phase<10;++phase){
            t.run_ms(phase);passed.clear();announce(device("Disc"));t.run_ms(3000);
            // Only the main repairs. It hears of this theft when the member is back.
            EXPECT((owners==Owners::member_has_display||lines[receiver_line].route==input_of(next))&&!device("Disc").on&&routing()<=8,"owners=%d before=%d next=%d phase=%d routing=%u",static_cast<int>(owners),before,next,phase,routing());
        }
        require_silence(t,"member is out of reach");
        t.restore_link();t.run_ms(3000);
        EXPECT(in_place(next),"owners=%d before=%d next=%d after its return",static_cast<int>(owners),before,next);
        require_silence(t,"member is back");
    }
}
// One of two added Amities is out of reach and keeps the last activity. The one
// that is connected must not give in to it, or the activity that the user
// chooses never gets its input. While nobody has noticed the loss, both think
// that they are right. That has to end as well.
static void one_of_two_members_is_lost(){
    for(const bool display_lost:{false,true})for(const bool noticed:{true,false}){
        Theater t(theater(true));t.add_main({{7,8}});
        auto &first=t.add_other({{1,2}},2,true),&second=t.add_other({{5,6}},3,true);
        t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0}},
            {{"tv",first.name(0,m::Side::front,"TV")},{"receiver",first.name(0,m::Side::back,"Receiver")},{"streamer",first.name(0,m::Side::back,"Streamer")},{"console",second.name(0,m::Side::back,"Console")}});
        t.boot();t.run_ms(10000);const int before=display_lost?streamer:console,next=display_lost?console:streamer;
        t.select(before);t.run_ms(3000);CHECK(in_place(before));
        auto& lost=display_lost?first:second;if(noticed)t.lose(lost);else lost.reached=false;
        latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(next)==ESP_OK);t.run_ms(6000);
        EXPECT((!noticed||lines[receiver_line].route==input_of(next))&&routing()<=20,"display_lost=%d noticed=%d routing=%u",display_lost,noticed,routing());
        for(int phase=0;phase<10;phase+=2){
            t.run_ms(phase);passed.clear();announce(device("Disc"));t.run_ms(5000);
            EXPECT((!noticed||display_lost||lines[receiver_line].route==input_of(next))&&!device("Disc").on&&routing()<=20,"display_lost=%d noticed=%d phase=%d routing=%u",display_lost,noticed,phase,routing());
        }
        require_silence(t,"one of two members is lost");
    }
}
// The user changes their mind before the members have the first choice. One that
// gets it late asks for its source again, and the others hear that. Long after
// all agree, that source is a thief like any other, however often it comes.
static void thief_after_a_request(){
    for(const int delay_ms:{150,300})for(const int apart:{100,300,450}){
        Theater t(theater(true));t.link_delay_us=delay_ms*1000;t.add_main({{7,8}});
        auto &first=t.add_other({{1,2}},2,true),&second=t.add_other({{5,6}},3,true);
        t.configure({{"Game","tv","console","receiver","",0},{"Stream","tv","streamer","receiver","",0}},
            {{"tv",first.name(0,m::Side::front,"TV")},{"receiver",first.name(0,m::Side::back,"Receiver")},{"streamer",first.name(0,m::Side::back,"Streamer")},{"console",second.name(0,m::Side::back,"Console")}});
        t.boot();t.run_ms(8000);t.select(streamer);t.run_ms(2000);t.select(off);
        for(const int next:{streamer,console}){latest_task=t.main->task;CHECK(t.main->hub.request_activity(next)==ESP_OK);t.run_ms(apart);}
        t.run_ms(8000);EXPECT(in_place(console),"delay=%d apart=%d",delay_ms,apart);
        for(int n=0;n<6;++n){
            passed.clear();announce(device("Streamer"));t.run_ms(4000);
            EXPECT(in_place(console)&&!device("Streamer").on,"delay=%d apart=%d theft %d",delay_ms,apart,n+1);
        }
        require_silence(t,"thief after a request");
    }
}
// The main restarts, and an activity is chosen before the member is back. The
// member then gets the activity before it can report what it hears. It has to
// learn afterwards that it hears the source too, which only its main names.
static void main_restarts_before_a_choice(){
    constexpr auto owners=Owners::member_has_display;
    Theater t(theater(false));add_amities(t,owners);
    const auto configure=[&]{t.configure({{"Stream","tv","streamer","receiver","",0},{"Game","tv","console","receiver","",0}},
        {{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},{"streamer",on_b(t,owners,m::Side::front,"Streamer")},
         {"console",on_b(t,owners,m::Side::back,"Console")}});};
    configure();t.boot();t.scan();t.select(1);
    t.lose_link();t.restart_main();configure();t.run_ms(20000);t.select(0);t.restore_link();
    auto& source=device("Streamer");const auto asleep=source.standbys;
    for(int phase=0;phase<10;++phase){
        t.run_ms(phase);passed.clear();announce(source);t.run_ms(2500);
        EXPECT(source.on&&source.standbys==asleep&&!routing()&&!standbys(),"phase=%d standbys=%u",phase,source.standbys-asleep);
        passed.clear();announce(device("Disc"));t.run_ms(2500);
        EXPECT(!device("Disc").on&&source.on&&lines[display_line].route==0x1000&&lines[receiver_line].route==0x1100&&each_once(),"phase=%d: a thief",phase);
    }
}

// A CEC switch is on receiver input 2, and adapter B on input 1 of that switch. A
// thief on the receiver leads its input away from the switch, and one on the
// switch only the switch's. The activity is applied again on every Amity, so
// adapter B takes both back, whoever owns it.
static constexpr uint16_t behind_switch=0x1210;
static std::vector<Line> theater_with_switch(){
    auto wired=theater(false);auto& on_receiver=wired[receiver_line].devices;
    on_receiver.push_back({"Box",9,0x1200,3});on_receiver.push_back({"Boxed",8,0x1220,4});on_receiver.back().answers_route=true;
    wired[console_line].devices[0].physical=behind_switch;return wired;
}
static bool console_in_place(){
    return lines[display_line].route==0x1000&&lines[receiver_line].route==behind_switch&&device("TV").on&&device("Receiver").on&&device("Console").on;
}
static void source_behind_a_switch(){
    for(const auto owners:any_owners){
        Theater t(theater_with_switch());add_amities(t,owners);configure(t,owners);t.scan();
        for(const int from:{off,streamer,turntable}){
            t.select(from);t.select(console);EXPECT(console_in_place(),"owners=%d from=%d",static_cast<int>(owners),from);
            for(const auto* name:{"Streamer","Disc","Boxed"})for(int phase=0;phase<10;++phase){
                auto& thief=device(name);t.run_ms(phase);passed.clear();announce(thief);t.run_ms(2500);
                EXPECT(console_in_place()&&!thief.on&&each_once()&&standbys()==1&&count(5,{0x82,0x12,0x10})==1,
                    "owners=%d from=%d thief=%s phase=%d",static_cast<int>(owners),from,name,phase);
            }
            require_silence(t,"source behind a switch");
        }
        // It is no thief to the other activities, whose path does not lead through adapter B.
        for(const int activity:{streamer,turntable}){
            t.select(activity);passed.clear();announce(device("Disc"));t.run_ms(2500);
            EXPECT(in_place(activity)&&!device("Disc").on&&each_once()&&!count(5,{0x82,0x12,0x10}),"owners=%d activity=%d",static_cast<int>(owners),activity);
        }
    }
}
// A source that loses the display can go to Standby. The repair switches it on.
static void source_goes_to_standby(){
    for(const bool box:{false,true})for(const auto owners:any_owners){
        Theater t(box?theater_with_switch():theater(false));add_amities(t,owners);configure(t,owners);t.scan();
        for(const int activity:{console,streamer}){
            t.select(activity);auto &source=device(activity==console?"Console":"Streamer"),&thief=device("Disc");source.answers_route=false;
            for(const int after_ms:{0,40,80})for(int phase=0;phase<10;phase+=3){
                t.run_ms(phase);passed.clear();announce(thief);t.run_ms(40+after_ms);source.on=false;t.run_ms(2500);
                EXPECT((box&&activity==console?console_in_place():in_place(activity))&&!thief.on&&each_once()&&standbys()==1,
                    "box=%d owners=%d activity=%d after=%d phase=%d",box,static_cast<int>(owners),activity,after_ms,phase);
            }
        }
        require_silence(t,"source goes to standby");
    }
}
// Whatever the switch and the receiver say about the path themselves is no theft.
static void switch_ahead_of_the_source_announces_itself(){
    char what[80];
    for(const auto owners:any_owners)for(const auto* name:{"Box","Receiver"})for(const unsigned after:any_answer){
        Theater t(theater_with_switch());add_amities(t,owners);configure(t,owners);t.scan();
        device("Box").on=true;device(name).speaks_after=after;std::snprintf(what,sizeof(what),"%s, owners=%d after=%u",name,static_cast<int>(owners),after);
        require_passes_on(t,console,name,behind_switch,what);
    }
}
// The other Amity still asks for the first choice's source on the receiver.
static void quick_second_choice_behind_a_switch(){
    for(const auto owners:any_owners)for(const int delay_ms:{10,150,400})for(const auto& [first,second]:{std::pair{streamer,console},std::pair{console,streamer},std::pair{turntable,console}}){
        Theater t(theater_with_switch());t.link_delay_us=delay_ms*1000;add_amities(t,owners);configure(t,owners);t.scan();
        for(int apart=0;apart<=600;apart+=100){
            t.select(off);t.run_ms(2*delay_ms);latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(first)==ESP_OK);t.run_ms(apart);
            CHECK(t.main->hub.request_activity(second)==ESP_OK);t.run_ms(4000+2*delay_ms);
            EXPECT((second==console?console_in_place():in_place(second))&&routing()<=12,"owners=%d delay=%d first=%d second=%d apart=%d routing=%u",static_cast<int>(owners),delay_ms,first,second,apart,routing());
        }
        require_silence(t,"quick second choice behind a switch");
    }
}

// The scan heard the source's name but not its HDMI address, so no request can
// name its input. Its switch is told one instead, at the start and after a theft.
// The source is asked for its address each time, and nothing waits for that.
static void source_without_an_address(){
    enum class Place{on_the_receiver,behind_b,on_a_switch_behind_b};
    for(const auto owners:any_owners)for(const auto place:{Place::on_the_receiver,Place::behind_b,Place::on_a_switch_behind_b}){
        const bool on_a_switch=place==Place::on_a_switch_behind_b,behind_b=place!=Place::on_the_receiver;
        const char* name=behind_b?"Console":"Streamer";const uint8_t input=place==Place::behind_b?2:1;const int gpio=behind_b?6:2;
        auto wired=theater(false);
        if(on_a_switch){wired[console_line].devices[0].physical=0x1210;wired[console_line].devices.push_back({"Box",9,0x1200,3});}
        for(auto& line:wired)for(auto& device:line.devices)if(device.name==name)device.answers_address=false;
        Theater t(std::move(wired));add_amities(t,owners);
        t.configure({{"Switched","tv","source","receiver",on_a_switch?"box":"receiver",input},{"Direct","tv","source","receiver","",0}},
            {{"tv",on_a(t,owners,m::Side::front,"TV")},{"receiver",on_a(t,owners,m::Side::back,"Receiver")},{"box",on_b(t,owners,m::Side::back,"Box")},
             {"source",behind_b?on_b(t,owners,m::Side::back,name):on_a(t,owners,m::Side::back,name)}});
        t.boot();auto &source=device(name),&thief=device("Disc");
        const auto running=[&]{return lines[display_line].route==0x1000&&lines[receiver_line].route==(behind_b?0x1200:0x1100)&&source.on&&device("TV").on&&device("Receiver").on;};
        const auto unknown=[&]{return count(2,{0x86,0xff,0xff})+count(6,{0x86,0xff,0xff});};
        const auto asked=[&]{return std::count_if(passed.begin(),passed.end(),[&](const Passed& sent){return sent.gpio==gpio&&sent.frame.size==2&&sent.frame.destination()==source.address&&sent.frame.data[1]==0x83;});};
        const auto by_switch=[&](const char* what){
            EXPECT(running()&&!unknown()&&count(on_a_switch?6:2,{0x44,0x69,input})==1&&count(5,{0x82,0x12,0x00})<=1&&asked()==1,"owners=%d place=%d %s",static_cast<int>(owners),static_cast<int>(place),what);
        };
        for(const int from:{-1,1}){t.select(from);t.select(0);by_switch("start");}
        t.select(1);EXPECT(!unknown()&&source.on,"owners=%d place=%d without a switch",static_cast<int>(owners),static_cast<int>(place));t.select(0);
        for(int phase=0;phase<10;phase+=3){t.run_ms(phase);passed.clear();announce(thief);t.run_ms(2500);by_switch("theft");CHECK(!thief.on&&standbys()==1);}
        require_silence(t,"source without an address");
        // Only its first answers were lost. This one selects the source itself.
        source.answers_address=true;t.select(-1);t.select(0);by_switch("answer");
        CHECK(count(gpio,{0x86,static_cast<uint8_t>(source.physical>>8),static_cast<uint8_t>(source.physical)})==1);
        passed.clear();announce(thief);t.run_ms(2500);EXPECT(running()&&!thief.on&&!asked()&&!unknown(),"owners=%d place=%d theft from a known input",static_cast<int>(owners),static_cast<int>(place));
        require_silence(t,"source with its address");
    }
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"one-theft",one_theft},{"two-thieves",two_thieves},{"adapters-without-ids",adapters_without_ids},
        {"source-heard-twice",source_heard_twice},{"path-through-two-adapters",path_through_two_adapters},{"display-is-the-switch",display_is_the_switch},{"switch-ahead-of-an-adapter",switch_ahead_of_an_adapter},{"switch-shares-its-name",switch_shares_its_name},
        {"same-name-on-another-wire",same_name_on_another_wire},{"display-shows-something-else",display_shows_something_else},
        {"displays-on-one-receiver",displays_on_one_receiver},{"adapter-takes-over-an-address",adapter_takes_over_an_address},{"two-players-on-one-input",two_players_on_one_input},
        {"receiver-announces-itself",receiver_announces_itself},{"switch-box-announces-itself",switch_box_announces_itself},
        {"receiver-announces-its-power-on",receiver_announces_its_power_on},{"receiver-announces-itself-in-a-scan",receiver_announces_itself_in_a_scan},
        {"amities-named-like-equipment",amities_named_like_equipment},{"scan-with-such-names",scan_with_such_names},
        {"request-from-the-last-activity",request_from_the_last_activity},{"everything-answers-the-switch",everything_answers_the_switch},
        {"display-on-the-receivers-line",display_on_the_receivers_line},{"player-with-something-behind-it",player_with_something_behind_it},
        {"during-a-start",during_a_start},{"quick-second-choice",quick_second_choice},{"second-choice-for-another-amity",[]{second_choice_for_another_amity(false);}},{"third-amity-is-late",third_amity_is_late},{"second-choice-of-three-amities",[]{second_choice_for_another_amity(true);}},{"during-a-scan",during_a_scan},{"while-off",while_off},
        {"source-answers-before-the-news",source_answers_before_the_news},{"off-before-the-source-answers",off_before_the_source_answers},
        {"selection-arrives-late",selection_arrives_late},{"member-is-out-of-reach",member_is_out_of_reach},{"one-of-two-members-is-lost",one_of_two_members_is_lost},
        {"thief-after-a-request",thief_after_a_request},{"main-restarts-before-a-choice",main_restarts_before_a_choice},
        {"source-behind-a-switch",source_behind_a_switch},{"source-goes-to-standby",source_goes_to_standby},{"switch-ahead-of-the-source-announces-itself",switch_ahead_of_the_source_announces_itself},
        {"quick-second-choice-behind-a-switch",quick_second_choice_behind_a_switch},{"source-without-an-address",source_without_an_address}});
}
