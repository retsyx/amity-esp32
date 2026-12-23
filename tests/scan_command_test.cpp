// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// A scan asks the TV for its name and calls it "TV" until it answers. What the
// user does in the meantime must reach the TV all the same.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;
constexpr int off=-1,watch=0;

static Device& tv(){return lines[0].devices[0];}
// The activity knows the TV by its saved name.
static std::unique_ptr<Theater> room(const char* saved,unsigned seed=1){
    std::vector<Line> wired(2);
    wired[0].gpios={1};wired[0].devices={{"BRAVIA",0,0,0},{"Soundbar",5,0x1000,5}};
    wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
    auto t=std::make_unique<Theater>(std::move(wired),seed);t->add_main({{1,2}});
    t->configure({{"Watch","tv","player","","",0}},{{"tv",t->main->name(0,m::Side::front,saved)},{"player",t->main->name(0,m::Side::back,"Player")}});
    return t;
}
static void begin_scan(Theater& t){latest_task=t.main->task;CHECK(t.main->hub.discover());t.run_ms(100);CHECK(t.scanning());}

// A start or Off at any moment of a scan.
static void at_any_moment(int activity){
    for(const bool named:{true,false}){
        // Without a name so far, the TV was saved as "TV" and tells its name in this scan.
        const auto t=room(named?"BRAVIA":"TV");tv().answers_name=named;t->boot();
        int delay=0;
        for(;;delay+=200){
            if(!named){tv().answers_name=false;t->scan();}
            t->select(activity==off?watch:off);CHECK(tv().on==(activity==off));
            tv().answers_name=true;begin_scan(*t);t->run_ms(delay);
            if(!t->scanning())break;
            latest_task=t->main->task;CHECK(t->main->hub.request_activity(activity)==ESP_OK);
            t->run_ms(12000);CHECK(tv().on==(activity!=off));
        }
        CHECK(delay>=3000);
    }
}
static void start(){at_any_moment(watch);}
static void standby(){at_any_moment(off);}

// The longest pause between two Volume Up presses from now on.
static int64_t longest_pause(int64_t since){
    int64_t longest=0;
    for(const auto& sent:passed)if(sent.gpio==1&&sent.time>=since&&sent.frame.size==3&&sent.frame.data[1]==0x44&&sent.frame.data[2]==0x41){longest=std::max(longest,sent.time-since);since=sent.time;}
    return std::max(longest,fixture_time-since);
}
static std::unique_ptr<Theater> volume_held(unsigned seed){
    auto t=room("BRAVIA",seed);t->boot();t->select(watch);t->run_ms(2000);
    latest_task=t->main->task;CHECK(t->main->hub.press_key(0x41,true));t->run_ms(1000);
    return t;
}
static void held_volume(){
    for(const unsigned seed:{1u,2u,3u}){
        const auto t=volume_held(seed);const auto since=fixture_time;begin_scan(*t);
        while(t->scanning())t->run_ms(100);
        t->run_ms(1000);CHECK(longest_pause(since)<1000000);
        latest_task=t->main->task;t->main->hub.release_key(0x41);t->run_ms(500);
        CHECK(count(1,{0x45})==1);passed.clear();t->run_ms(1000);CHECK(count(1,{0x44,0x41})==0);
    }
}
// Another TV in its place is not the one whose volume the user holds.
static void another_tv(){
    for(const unsigned seed:{1u,2u,3u}){
        const auto t=volume_held(seed);tv().name="VIERA";begin_scan(*t);
        const auto told=[]{return std::any_of(passed.begin(),passed.end(),[](const Passed& sent){return sent.line==0&&!sent.gpio&&sent.frame.data[1]==0x47;});};
        while(!told()){CHECK(t->scanning());t->run_ms(10);}
        t->run_ms(200);passed.clear();
        while(t->scanning())t->run_ms(100);
        CHECK(count(1,{0x44,0x41})==0);
    }
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"start",start},{"off",standby},{"held-volume",held_volume},{"another-tv",another_tv}});
}
