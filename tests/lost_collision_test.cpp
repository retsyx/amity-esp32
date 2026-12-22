// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// Two adapters of one Amity on a display's CEC line start their messages on
// the same timer tick, and the one with the lower address always wins. What
// the other had to say was not sent and must still go out: here a held volume
// key, a soundbar's power-on and the polls of a scan.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;using amity::Activity;

static Device& soundbar(){return lines[0].device("Soundbar");}
static int adapter(int activity){return 2*activity+1;} // Its GPIO on the display's line.
static void ask(uint8_t address,uint8_t opcode){lines[0].from_devices.push_back(frame({address,opcode}));}

// Activity n plays the source of adapter n through the soundbar. Returns the
// activity of the adapter that loses, the one with the higher address.
static int start(Theater& t){
    t.add_main({{1,2},{3,4}});const auto& a=*t.main;
    t.configure({{"Play","tv","player","soundbar","",0},{"Game","tv2","console","soundbar2","",0}},
        {{"tv",a.name(0,m::Side::front,"Television")},{"soundbar",a.name(0,m::Side::front,"Soundbar")},{"player",a.name(0,m::Side::back,"Player")},
         {"tv2",a.name(1,m::Side::front,"Television")},{"soundbar2",a.name(1,m::Side::front,"Soundbar")},{"console",a.name(1,m::Side::back,"Console")}});
    t.boot();CHECK(address_of(1)+address_of(3)==4+8);
    // The console is connected only now. While its line was silent, its adapter
    // was slower to claim an address, which gave each adapter its own.
    lines[2].devices={{"Console",4,0x2000,4}};attached(lines[2].devices[0]);t.scan();
    return address_of(1)>address_of(3)?0:1;
}
static std::vector<Line> wiring(){
    std::vector<Line> out(3);
    out[0].gpios={1,3};out[0].devices={{"Television",0,0,0},{"Soundbar",5,0xe000,5}};
    out[1].gpios={2};out[1].devices={{"Player",4,0x1000,4}};out[2].gpios={4};
    return out;
}
// An announcement makes the soundbar known even where a scan missed it.
static void announce(Theater& t){lines[0].from_devices.push_back(physical_report(soundbar()));t.run_ms(1500);}

// The TV asks the other adapter for its power status during every hold.
static void held_volume(){
    for(const unsigned seed:{1u,2u,3u}){
        Theater t(wiring(),seed);const int activity=start(t);const int gpio=adapter(activity);
        announce(t);t.select(activity);
        for(int hold=0;hold<10;++hold){
            passed.clear();latest_task=t.main->task;CHECK(t.main->hub.press_key(0x41,true));
            const auto pressed=fixture_time;const int asked_ms=random(500,2000);
            t.run_ms(asked_ms);ask(4,0x8f);t.run_ms(3000-asked_ms);
            latest_task=t.main->task;CHECK(t.main->hub.release_key(0x41));const auto released=fixture_time;t.run_ms(500);
            auto last=pressed;
            for(const auto& sent:passed)if(sent.gpio==gpio&&sent.frame.size==3&&sent.frame.data[1]==0x44&&sent.frame.data[2]==0x41){CHECK(sent.time-last<400000);last=sent.time;}
            CHECK(released-last<400000&&count(gpio,{0x45})==1&&count(adapter(1-activity),{0x90,0x00})==1);
        }
    }
}
// The TV asks the other adapter something at every moment of a start.
static void power_on(){
    Theater t(wiring());const int activity=start(t);const int gpio=adapter(activity);announce(t);
    for(int ms=0;ms<400;ms+=10){
        t.select(-1);CHECK(!soundbar().on);
        latest_task=t.main->task;passed.clear();CHECK(t.main->hub.request_activity(activity)==ESP_OK);
        t.run_ms(ms);ask(4,0x8f);t.run_ms(4000);
        CHECK(!t.main->hub.activity_setup_in_progress());
        CHECK(soundbar().on&&count(gpio,{0x44,0x6d})>=1&&count(gpio,{0x45})>=1);
    }
}
// Each adapter answers the other's introduction in the middle of its scan.
static void scan(){
    for(const unsigned seed:{1u,2u,3u,4u,5u,6u}){
        Theater t(wiring(),seed);start(t);
        for(const int activity:{0,1}){t.select(activity);CHECK(soundbar().on);t.select(-1);CHECK(!soundbar().on);}
    }
}
int main(int argc,char** argv){return amity_test::run(argc,argv,{{"held-volume",held_volume},{"power-on",power_on},{"scan",scan}});}
