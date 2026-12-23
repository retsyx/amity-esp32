// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// A scan asks the TV for its name and calls it "TV" until it answers. What the
// user does in the meantime must reach the TV all the same.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
using namespace joined;
constexpr int off=-1,watch=0;

static Device& tv(){return lines[0].devices[0];}
static void tv_speaks(){
    auto& port=*tv().port;port.queue.push_back({cec::Frame{{0x0f,0x84,0,0,0},5},4,{},nullptr});
    if(port.service_at<0)port.service_at=fixture_time;
}
// The activity knows the TV by its saved name.
static std::unique_ptr<Theater> room(const char* saved,unsigned seed=1,bool speaks=false){
    std::vector<Line> wired(2);
    wired[0].gpios={1};wired[0].devices={{"BRAVIA",0,0,0},{"Soundbar",5,0x1000,5}};
    wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
    auto t=std::make_unique<Theater>(std::move(wired),seed);t->add_main({{1,2}});
    if(speaks){tv_speaks();t->run_ms(300);} // While Amity starts, before it has its activities.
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

// The user is faster than the first scan after power-on. If the TV has said
// something by then, for itself or because another Amity asked, it is known
// before the adapter has an address to talk to it. It shows the adapter's input
// at the end, although that is known only after the scan of the other side.
static void before_the_first_scan_ends(){
    for(const bool named:{true,false})for(const bool heard:{true,false}){
        int delay=0;bool scanning=true;
        for(;scanning;delay+=250){
            const auto t=room(named?"BRAVIA":"TV",1,heard);tv().answers_name=named;
            t->run_ms(50+delay);scanning=t->scanning();
            latest_task=t->main->task;CHECK(t->main->hub.request_activity(watch)==ESP_OK);
            t->run_ms(25000);
            if(!tv().on||!lines[1].devices[0].on)std::printf("named=%d heard=%d delay=%d TV=%d player=%d\n",named,heard,delay,tv().on,lines[1].devices[0].on);
            CHECK(tv().on&&lines[1].devices[0].on&&lines[0].route==0x2000);
        }
        CHECK(delay>=5000);
    }
}

// Nothing is current after a restart, so Off goes to everything on both wires.
// The user can still start an activity right after it.
static void off_at_boot(){
    for(const bool then_watch:{false,true}){
        int delay=0;bool scanning=true;
        for(;scanning;delay+=250){
            const auto t=room("TV",1,true);tv().answers_name=false;auto& player=lines[1].devices[0];tv().on=player.on=true;
            t->run_ms(50+delay);scanning=t->scanning();
            latest_task=t->main->task;CHECK(t->main->hub.request_activity(off)==ESP_OK);t->run_ms(300);
            if(then_watch){latest_task=t->main->task;CHECK(t->main->hub.request_activity(watch)==ESP_OK);}
            t->run_ms(25000);
            if(tv().on!=then_watch||player.on!=then_watch)std::fprintf(stderr,"then_watch=%d delay=%d TV=%d player=%d\n",then_watch,delay,tv().on,player.on);
            CHECK(tv().on==then_watch&&player.on==then_watch);
        }
        CHECK(delay>=5000);
    }
}

// Other devices have all addresses that the adapter could take on the TV's wire.
// It cannot turn the TV on, but the rest of the activity starts.
static void no_address_left(){
    std::vector<Line> wired(2);wired[0].gpios={1};wired[0].devices={{"TV",0,0,0}};
    for(const uint8_t address:{4,8,11,12,13})wired[0].devices.push_back({"P"+std::to_string(address),address,static_cast<uint16_t>(address<<12),4});
    wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
    Theater t(std::move(wired));t.add_main({{1,2}});
    t.configure({{"Watch","tv","player","","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")}});
    t.boot();CHECK(address_of(1)==15);tv_speaks();t.run_ms(500);
    t.select(watch);CHECK(!tv().on&&lines[1].devices[0].on);
}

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
// Like a call from the web server. The owner task and the wires go on while it
// waits, for up to 5 s.
template<class Call> static auto from_another_task(Amity& amity,Call call){
    latest_task=amity.task;fixture_delay=[]{for(const auto until=fixture_time+40000;fixture_time<until;)tick();};
    const auto result=call(amity.hub);fixture_delay={};return result;
}
// The added Amity restarts, and its TV says something before the main is back.
static void restart_member(Theater& t,const std::vector<std::pair<int,int>>& adapters){
    t.lose_link();t.member.reset();t.run_ms(1000);
    t.member=std::make_unique<Amity>(t.member_id,identity<m::BootId>('9'),adapters,2);
    t.member->hub.set_owned_observer([&t](const auto& report){t.reports.push_back({fixture_time+t.link_delay_us,report});});
    tv_speaks();t.run_ms(300);passed.clear();
    t.link=identity<m::LinkId>('7');t.linked=true;t.bind(*t.member);
    latest_task=t.main->task;CHECK(t.main->hub.refresh_owned_context(t.member_id,t.revision,{}));t.report_member();
}
// The TV is also the sound device, on an added Amity that restarts during the
// activity. That Amity sets the activity up again. Volume Up works after that,
// although the first scan takes longer.
static void volume_at_boot(){
    int delay=0;bool scanning=true;
    for(;scanning;delay+=500){
        std::vector<Line> wired(3);
        wired[0].gpios={3};wired[0].devices={{"TV",0,0,0}};
        wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
        wired[2].gpios={4};wired[2].devices={{"Recorder",1,0x3000,1}};
        Theater t(std::move(wired));t.add_main({{1,2}});t.add_member({{3,4}});tv().answers_name=false;
        t.configure({{"Watch","tv","player","","",0}},{{"tv",t.member->name(0,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")}});
        t.boot();t.run_ms(3000);t.select(watch);CHECK(tv().on);
        restart_member(t,{{3,4}});t.run_ms(500+delay);scanning=t.member->hub.snapshot().discovering;
        CHECK(!t.member->hub.activity_setup_in_progress()&&count(3,{0x04})==1);
        latest_task=t.main->task;CHECK(t.main->hub.press_key(0x41,true));t.run_ms(2000);CHECK(count(3,{0x44,0x41})>=6);
        // The release can be behind the adapter's introduction in the queue.
        latest_task=t.main->task;CHECK(t.main->hub.release_key(0x41));t.run_ms(1000);CHECK(count(3,{0x45})==1);
        passed.clear();t.run_ms(1000);CHECK(count(3,{0x44,0x41})==0);
    }
    CHECK(delay>=4000);
}

// Off is the first thing a restarted main is told. However many of its ports
// have nothing attached, or a line that is held low, it goes out in a second.
static void unused_ports(){
    for(int used=0;used<4;++used)for(const bool low:{false,true}){
        std::vector<Line> wired(3);
        wired[0].gpios={2*used+1};wired[0].devices={{"TV",0,0,0}};wired[1].gpios={2*used+2};wired[1].devices={{"Player",4,0x2000,4}};
        wired[2].dead=true;if(low)for(int gpio=1;gpio<=8;++gpio)if((gpio-1)/2!=used)wired[2].gpios.push_back(gpio);
        Theater t(std::move(wired));t.add_main({{1,2},{3,4},{5,6},{7,8}});tv().on=lines[1].devices[0].on=true;t.run_ms(300);
        const auto at=static_cast<uint8_t>(used);
        t.configure({{"Watch","tv","player","","",0}},{{"tv",t.main->name(at,m::Side::front,"TV")},{"player",t.main->name(at,m::Side::back,"Player")}});
        t.run_ms(20);latest_task=t.main->task;CHECK(t.main->hub.request_activity(off)==ESP_OK);
        t.run_ms(1500);CHECK(!tv().on&&!lines[1].devices[0].on&&t.scanning());
        CHECK(!t.main->hub.activity_setup_in_progress());
    }
}

// The user need not wait for the first scan to save something. An added Amity
// that starts gets the main's Off, and nothing is connected to the Display side
// of its first adapter.
static void save_after_off(bool settings){
    int delay=0;
    for(;;delay+=500){
        std::vector<Line> wired(5);
        wired[0].gpios={5};wired[0].devices={{"TV",0,0,0}};
        wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
        wired[2].gpios={1};wired[2].devices={{"Projector",0,0,0}};
        wired[3].gpios={4};wired[3].devices={{"Recorder",1,0x3000,1}};
        wired[4].gpios={6};wired[4].devices={{"Disc",4,0x2000,4}};
        Theater t(std::move(wired));t.add_main({{1,2}});t.add_member({{3,4},{5,6}});tv().answers_name=false;
        auto& recorder=lines[3].devices[0];
        std::vector<amity::Activity> activities{{"Watch","tv","player","","",0}};activities[0].activity_id=fixture_local::id<m::ActivityId>(100);
        const std::vector<m::ScopedSelector> selectors{{"tv",t.member->name(1,m::Side::front,"TV")},{"player",t.main->name(0,m::Side::back,"Player")}};
        t.apply(activities,selectors);t.boot();t.run_ms(3000);t.select(watch);t.select(off);
        tv().on=recorder.on=true;restart_member(t,{{3,4},{5,6}});
        CHECK(address_of(4)!=15&&address_of(5)!=15&&address_of(6)!=15&&address_of(3)==15);
        t.run_ms(1500+delay);if(!t.member->hub.snapshot().discovering)break;
        CHECK(!tv().on&&!recorder.on);
        if(settings){
            int written=0;
            CHECK(from_another_task(*t.member,[&](auto& hub){return hub.commit_adapter_settings(t.member->boot,{{0,0x2000}},uint64_t(fixture_time)/1000+5000,[&]{++written;return ESP_OK;});})==ESP_OK);
            CHECK(written==1);
        }else{
            activities.push_back(activities[0]);activities[1].name="Listen";activities[1].activity_id=fixture_local::id<m::ActivityId>(101);
            ++t.revision;t.apply(activities,selectors);t.run_ms(50);
            CHECK(from_another_task(*t.member,[&](auto& hub){return hub.bind_owned_controller(t.main_id,t.revision,t.main_boot);})==ESP_OK);
        }
        t.run_ms(20000);CHECK(count(5,{0x36})==1&&count(4,{0x36})==1);
    }
    CHECK(delay>=4000);
}
static void settings_after_off(){save_after_off(true);}
static void activity_after_off(){
    save_after_off(false);
    // The main itself after it restarts, with its TV on the second adapter.
    int delay=0;
    for(;;delay+=500){
        std::vector<Line> wired(3);wired[0].gpios={3};wired[0].devices={{"TV",0,0,0}};
        wired[1].gpios={2};wired[1].devices={{"Recorder",1,0x3000,1}};wired[2].gpios={4};wired[2].devices={{"Player",4,0x2000,4}};
        Theater t(std::move(wired));t.add_main({{1,2},{3,4}});tv().answers_name=false;tv().on=true;tv_speaks();t.run_ms(300);
        std::vector<amity::Activity> activities{{"Watch","tv","player","","",0}};activities[0].activity_id=fixture_local::id<m::ActivityId>(100);
        const std::vector<m::ScopedSelector> selectors{{"tv",t.main->name(1,m::Side::front,"TV")},{"player",t.main->name(1,m::Side::back,"Player")}};
        t.apply(activities,selectors);t.run_ms(50);
        latest_task=t.main->task;CHECK(t.main->hub.request_activity(off)==ESP_OK);t.run_ms(2000+delay);
        if(!t.scanning())break;
        CHECK(!tv().on);
        activities.push_back(activities[0]);activities[1].name="Listen";activities[1].activity_id=fixture_local::id<m::ActivityId>(101);
        ++t.revision;t.apply(activities,selectors);t.run_ms(20000);
        CHECK(t.main->hub.snapshot().activities.size()==2&&count(3,{0x36})==1);
    }
    CHECK(delay>=4000);
}

// Something else decides while Off still waits for an unused port to be given
// up. Off is not sent then, now or later.
static void off_replaced(){
    const auto start=[](std::vector<int> display){
        std::vector<Line> wired(2);wired[0].gpios=std::move(display);wired[0].devices={{"TV",0,0,0}};wired[1].gpios={4};wired[1].devices={{"Player",4,0x2000,4}};
        auto t=std::make_unique<Theater>(std::move(wired));t->add_main({{1,2},{3,4}});tv().on=lines[1].devices[0].on=true;tv_speaks();t->run_ms(300);
        t->configure({{"Watch","tv","player","","",0}},{{"tv",t->main->name(1,m::Side::front,"TV")},{"player",t->main->name(1,m::Side::back,"Player")}});
        t->run_ms(20);latest_task=t->main->task;CHECK(t->main->hub.request_activity(off)==ESP_OK);return t;
    };
    int delay=50;
    for(;;delay+=100){
        CHECK(delay<=1500);const auto t=start({3});t->run_ms(delay);if(tv().standbys)break;
        latest_task=t->main->task;CHECK(t->main->hub.request_activity(watch)==ESP_OK);t->run_ms(50);
        CHECK(t->main->hub.snapshot().current_activity==watch); // Current at once.
        t->run_ms(25000);CHECK(tv().on&&lines[1].devices[0].on&&!tv().standbys);
    }
    CHECK(delay>=800);
    {   // An update begins, and is given up.
        const auto t=start({3});t->run_ms(100);
        CHECK(from_another_task(*t->main,[](auto& hub){return hub.begin_maintenance();})==ESP_OK);t->run_ms(1000);
        from_another_task(*t->main,[](auto& hub){hub.end_maintenance();return true;});t->boot();
        CHECK(address_of(3)!=15&&tv().on&&!tv().standbys);
    }
    {   // The TV is connected only later. It gets an activity, but not the old Off.
        const auto t=start({});t->boot();CHECK(address_of(3)==15);
        lines[0].gpios={3};t->run_ms(12000);CHECK(address_of(3)!=15&&tv().on&&!tv().standbys);
        t->scan();CHECK(tv().on);t->select(watch);t->select(off);CHECK(!tv().on);
    }
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"start",start},{"off",standby},{"before-the-first-scan-ends",before_the_first_scan_ends},{"off-at-boot",off_at_boot},{"no-address-left",no_address_left},{"held-volume",held_volume},{"another-tv",another_tv},{"volume-at-boot",volume_at_boot},
        {"unused-ports",unused_ports},{"settings-after-off",settings_after_off},{"activity-after-off",activity_after_off},{"off-replaced",off_replaced}});
}
