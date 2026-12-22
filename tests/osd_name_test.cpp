// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// The name each Amity has on its CEC wires. Several Amities, and several
// adapters of one, can share a display's or receiver's line. There they must
// never take each other for one device that moved: each would then introduce
// itself over and over and leave the line no room for commands.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;

// Line 0 is the display's. Adapter n has its Display side there on GPIO 2n+1
// and its own player on line n+1 behind GPIO 2n+2. The first `silent` adapters
// have no player that reports an HDMI address, so all of them use the default.
static std::vector<Line> wiring(unsigned adapters,unsigned silent){
    std::vector<Line> out(1+adapters);
    out[0].devices={{"TV",0,0,0},{"Soundbar",5,0xe000,5}};
    for(unsigned n=0;n<adapters;++n){
        out[0].gpios.push_back(static_cast<int>(2*n+1));out[n+1].gpios.push_back(static_cast<int>(2*n+2));
        if(n>=silent)out[n+1].devices={{"Player",4,static_cast<uint16_t>((n+1)<<12),4}};
    }
    return out;
}
// The main first, then the Amities added to it, each with this many adapters.
static std::unique_ptr<Theater> theater(const std::vector<unsigned>& boards,unsigned silent,unsigned seed){
    step_us=10; // Up to four boards with a timer each.
    unsigned adapters=0;for(const auto count:boards)adapters+=count;
    auto t=std::make_unique<Theater>(wiring(adapters,silent),seed);int gpio=1;unsigned number=1;
    for(const auto count:boards){
        std::vector<std::pair<int,int>> pins;for(unsigned n=0;n<count;++n,gpio+=2)pins.push_back({gpio,gpio+1});
        if(number==1)t->add_main(pins);else t->add_other(pins,number);
        ++number;t->run_ms(random(100,1500));
    }
    t->configure({{"Play","tv","","","",0}},{{"tv",t->main->name(0,m::Side::front,"TV")}});
    return t;
}
// The device at address 0 of this GPIO's line asks the adapter there its name.
static std::string answer(Theater& t,int gpio){
    auto& line=line_of(gpio);passed.clear();
    line.from_devices.push_back(frame({address_of(gpio),0x46}));t.run_ms(1000);
    std::string name;unsigned answers=0;
    for(const auto& sent:passed)if(sent.gpio==gpio&&sent.frame.data[1]==0x47){++answers;name.assign(reinterpret_cast<const char*>(sent.frame.data)+2,sent.frame.size-2u);}
    CHECK(answers==1);return name;
}
static void each_amity_has_its_own(){
    const auto t=theater({1,1,1,1},0,1);t->run_ms(30000);
    CHECK(answer(*t,1)=="amity");CHECK(answer(*t,3)=="amity2");CHECK(answer(*t,5)=="amity3");CHECK(answer(*t,7)=="amity4");
}
static void every_adapter_has_it(){
    const auto t=theater({1,3},0,1);t->run_ms(30000);
    for(const int gpio:{3,5,7})CHECK(answer(*t,gpio)=="amity2");
    // An added Amity's Source sides are the TV of the players there.
    for(const int gpio:{4,6,8}){
        auto& line=line_of(gpio);passed.clear();line.from_devices.push_back(frame({0x40,0x46}));t->run_ms(1000);
        CHECK(count(gpio,{0x47,'a','m','i','t','y','2'})==1);
    }
}
static void display_falls_quiet(){
    struct Layout {std::vector<unsigned> boards;unsigned silent;};
    for(const auto& layout:std::vector<Layout>{{{1,1,1,1},0},{{1,1,1,1},4},{{2,2},4},{{3,1},2}}){
        const auto t=theater(layout.boards,layout.silent,1);t->run_ms(40000);
        passed.clear();t->run_ms(20000);
        CHECK(std::none_of(passed.begin(),passed.end(),[](const Passed& sent){return sent.line==0;}));
        // The line has room for a command again.
        latest_task=t->main->task;CHECK(t->main->hub.request_activity(0)==ESP_OK);t->run_ms(5000);
        CHECK(t->main->hub.snapshot().current_activity==0&&!t->main->hub.activity_setup_in_progress());
    }
}

struct Sent:amity::Transport{bool send(amity::BusSide,uint8_t,const uint8_t*,size_t)override{return true;}};
static void hears(amity::Hub& hub,uint8_t address,uint16_t physical,const std::string& name){
    hub.receive(amity::BusSide::Front,frame({static_cast<uint8_t>(address<<4|15),0x84,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical),4}));
    auto reply=frame({static_cast<uint8_t>(address<<4|4),0x47});for(const char c:name)reply.data[reply.size++]=static_cast<uint8_t>(c);
    hub.receive(amity::BusSide::Front,reply);
}
// Equipment that names itself like an Amity, but not exactly, is equipment.
static void only_exact_names(){
    for(const auto& name:std::vector<std::string>{"amity","amity2","amity3","amity4","amity1","amity5","amity 2","amity22","Amity","Amity2","amit"}){
        const bool amity=name=="amity"||name=="amity2"||name=="amity3"||name=="amity4";
        CHECK(m::is_amity_osd_name(name)==amity);
        const auto known=[&](uint8_t second,uint16_t physical){
            Sent wire;amity::Hub hub(wire);hub.set_addresses(4,0);hears(hub,8,0x2000,name);hears(hub,second,physical,name);
            m::OwnedAdapterSnapshot report;hub.update_observation(report);
            CHECK(report.neighbors.size()==(amity?2u:0u));
            for(const auto& neighbor:report.neighbors)CHECK(neighbor.amity);
            return report.devices.size();
        };
        CHECK(known(11,0x3000)==(amity?2u:1u)); // The same name at another HDMI input.
        CHECK(known(11,0x2000)==(amity?2u:1u)); // And at the same one.
    }
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"each-amity-has-its-own",each_amity_has_its_own},{"every-adapter-has-it",every_adapter_has_it},
        {"display-falls-quiet",display_falls_quiet},{"only-exact-names",only_exact_names}});
}
