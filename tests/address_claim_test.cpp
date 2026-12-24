// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// Several adapters plugged into one display share its CEC line, and each needs
// an address of its own there. The display counts two adapters with one address
// as a single device, and an adapter without any can neither command the
// display nor be told from equipment.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
#include <set>
#include <tuple>
using namespace joined;using amity::Activity;

// An adapter assumes "TV" for a TV that has not told its name.
static const char* const tv_name="LG TV";
// Line 0 is the display's. Adapter n has its Display side there on GPIO 2n+1
// and its own player on line n+1 behind GPIO 2n+2.
static std::vector<Line> wiring(unsigned adapters){
    std::vector<Line> out(1+adapters);
    out[0].devices={{tv_name,0,0,0},{"Soundbar",5,0xe000,5}};
    for(unsigned n=0;n<adapters;++n){
        out[0].gpios.push_back(static_cast<int>(2*n+1));out[n+1].gpios={static_cast<int>(2*n+2)};
        out[n+1].devices={{"Player",4,static_cast<uint16_t>((n+1)<<12),4}};
    }
    return out;
}
static void add_main(Theater& t,unsigned adapters){
    if(adapters==2)t.add_main({{1,2},{3,4}});
    else if(adapters==3)t.add_main({{1,2},{3,4},{5,6}});
    else t.add_main({{1,2},{3,4},{5,6},{7,8}});
}
static bool all_claimed(std::initializer_list<int> gpios){return std::all_of(gpios.begin(),gpios.end(),[](int gpio){return address_of(gpio)!=15;});}
static void check_distinct(unsigned adapters){
    std::set<uint8_t> used;
    for(unsigned n=0;n<adapters;++n){const auto address=address_of(static_cast<int>(2*n+1));CHECK(address!=15);CHECK(used.insert(address).second);}
}
// How long these adapters take until each has an address.
static int64_t claim_ms(Theater& t,std::initializer_list<int> gpios){
    const auto start=fixture_time;
    while(!all_claimed(gpios)){t.run_ms(10);CHECK(fixture_time<start+30000000);}
    return (fixture_time-start)/1000;
}
static void configure(Theater& t){
    t.configure({{"Play","tv","player","","",0}},{{"tv",t.main->name(0,m::Side::front,tv_name)},{"player",t.main->name(0,m::Side::back,"Player")}});
}

// The worker starts polls submitted in one pass a few microseconds apart, so
// they can reach the wire on one timer tick or on successive ones.
static void one_display(){
    for(const unsigned adapters:{2u,3u,4u})for(const int gap:{10,25,60})for(const unsigned seed:{1u,2u,3u}){
        submission_gap_us=gap;Theater t(wiring(adapters),seed);add_main(t,adapters);configure(t);t.boot();
        check_distinct(adapters);
    }
}
// The adapters of a display that has just been given power all find its line
// at the same moment.
static void display_gets_power(){
    for(const int gap:{10,25,60}){
        submission_gap_us=gap;Theater t(wiring(3));add_main(t,3);lines[0].dead=true;configure(t);
        t.run_ms(60000);CHECK(address_of(1)==15&&address_of(3)==15&&address_of(5)==15);
        lines[0].dead=false;claim_ms(t,{1,3,5});check_distinct(3);
    }
}
// An adapter that is not plugged into a display never gets a poll out. It must
// not cost the others any time, whether or not it has a player.
static void nothing_attached(){
    int64_t alone=0;
    for(const bool spare:{false,true}){
        Theater t(wiring(4));lines[0].gpios={5,7};
        if(spare)t.add_main({{1,2},{31,32},{5,6},{7,8}});else t.add_main({{5,6},{7,8}});
        configure(t);const auto took=claim_ms(t,{5,7});CHECK(address_of(5)!=address_of(7));
        if(!spare)alone=took;
        else{CHECK(took<=alone+200);t.run_ms(30000);CHECK(address_of(1)==15&&address_of(31)==15);}
    }
    // The same while the others keep trying and one is plugged in at any time.
    for(int ms=0;ms<8000;ms+=1000){
        Theater t(wiring(4));lines[0].gpios={1};add_main(t,4);configure(t);t.run_ms(30000+ms);
        lines[0].gpios={1,3};CHECK(claim_ms(t,{3})<1000);
    }
}
// Adapters plugged into the display one after the other while Amity runs.
static void plugged_in_later(){
    Theater t(wiring(4));auto& display=lines[0].gpios;display={1};add_main(t,4);configure(t);t.boot();
    for(const int gpio:{3,5,7}){
        CHECK(address_of(gpio)==15);display.push_back(gpio);
        // An adapter without an address tries again every five seconds, and a
        // poll already waiting for a line gives up after one.
        CHECK(claim_ms(t,{gpio})<8000);t.run_ms(3000);
    }
    check_distinct(4);
}
// Off, a selection and a requested scan while adapters are still claiming.
static void used_while_claiming(){
    for(const int step:{0,1,2}){
        Theater t(wiring(4));add_main(t,4);configure(t);
        while(address_of(1)==15&&address_of(3)==15&&address_of(5)==15&&address_of(7)==15)t.run_ms(10);
        CHECK(!all_claimed({1,3,5,7}));
        lines[0].device(tv_name).on=true;latest_task=t.main->task;
        if(step==0)CHECK(t.main->hub.request_activity(-1)==ESP_OK);
        else if(step==1)CHECK(t.main->hub.request_activity(0)==ESP_OK);
        else CHECK(t.main->hub.discover());
        t.boot();check_distinct(4);
        t.run_ms(1000);CHECK(!t.main->hub.activity_setup_in_progress()); // It may have waited for the scan.
        if(step==1){CHECK(lines[0].device(tv_name).on);CHECK(lines[1].device("Player").on);}
        // The display works from every adapter's side afterwards.
        t.select(0);CHECK(lines[0].device(tv_name).on);
        t.select(-1);CHECK(!lines[0].device(tv_name).on);
    }
}
// A receiver with an output for each display joins them all into its line, so
// the adapters ahead of it meet there on their Source side. There are only two
// addresses for them. One that finds neither free keeps silent on that line.
static void displays_on_one_receiver(){
    for(const unsigned displays:{2u,3u,4u})for(const int gap:{10,25,60}){
        submission_gap_us=gap;std::vector<Line> wired(displays+1);std::vector<std::pair<int,int>> adapters;
        wired[0].devices={{"Receiver",5,0x1000,5},{"Player",4,0x1100,4}};
        for(int n=0;n<static_cast<int>(displays);++n){
            adapters.push_back({2*n+1,2*n+2});wired[0].gpios.push_back(2*n+2);
            wired[static_cast<size_t>(n+1)].gpios={2*n+1};wired[static_cast<size_t>(n+1)].devices={{tv_name,0,0,0}};
        }
        Theater t(std::move(wired));t.add_main(adapters);configure(t);t.boot();
        std::multiset<uint8_t> used;for(const auto& [display,receiver]:adapters){CHECK(address_of(display)==4);used.insert(address_of(receiver));}
        CHECK(used.count(0)==1&&used.count(14)==1&&used.size()==used.count(15)+2);
        t.run_ms(45000);passed.clear();t.run_ms(20000);CHECK(passed.empty());
        t.select(0);CHECK(lines[0].device("Player").on&&lines[1].device(tv_name).on);
    }
}
// One activity per adapter, each with the display, a soundbar beside it and
// the player behind the adapter.
static void check_every_adapter(Theater& t,unsigned adapters){
    for(unsigned n=0;n<adapters;++n){
        t.select(static_cast<int>(n));
        CHECK(lines[0].device(tv_name).on&&lines[0].device("Soundbar").on&&lines[n+1].device("Player").on);
        t.select(-1);
        CHECK(!lines[0].device(tv_name).on&&!lines[0].device("Soundbar").on&&!lines[n+1].device("Player").on);
    }
}
// Adapters that wait for an address overhear what the display's devices tell
// the first one, but not their names. Each must still ask for them, also when
// all of them scan the display at once.
static void every_adapter_knows_the_display(){
    for(const unsigned adapters:{2u,3u,4u})for(const int gap:{10,40}){
        submission_gap_us=gap;Theater t(wiring(adapters));add_main(t,adapters);
        std::vector<Activity> activities;std::vector<m::ScopedSelector> names;
        for(uint8_t n=0;n<adapters;++n){
            const auto id=std::to_string(n);activities.push_back({"Play "+id,"tv"+id,"player"+id,"bar"+id,"",0});
            names.push_back({"tv"+id,t.main->name(n,m::Side::front,tv_name)});names.push_back({"bar"+id,t.main->name(n,m::Side::front,"Soundbar")});
            names.push_back({"player"+id,t.main->name(n,m::Side::back,"Player")});
        }
        t.configure(std::move(activities),std::move(names));
        t.boot();check_every_adapter(t,adapters);
        t.scan();check_every_adapter(t,adapters);
    }
}
// A device tells its vendor, or its type, before the adapter has an address to
// ask it from. The scan asks for all of it itself nevertheless, and asks once.
static void introduced_before_the_scan(){
    for(const bool typed:{false,true})for(const bool located:{false,true}){ // Whether the soundbar and the TV told their HDMI addresses.
        Theater t(wiring(1));t.add_main({{1,2}});configure(t);
        lines[0].from_devices={frame({0x0f,0x87,0,0,0x10}),typed?physical_report(lines[0].device("Soundbar")):frame({0x5f,0x87,0,0,0x10})};
        if(located)lines[0].from_devices.push_back(physical_report(lines[0].device(tv_name)));
        while(!lines[0].from_devices.empty()||std::any_of(lines[0].devices.begin(),lines[0].devices.end(),[](const auto& d){return !d.port->queue.empty()||d.port->active;}))t.run_ms(1);
        CHECK(address_of(1)==15);t.boot();
        for(const uint8_t to:{0x45,0x40})for(const uint8_t question:{0x46,0x83})CHECK(count(1,{to,question},0)==1);
        t.select(0);CHECK(lines[0].device(tv_name).on);
    }
}
// An adapter has its address on the display's line before it knows its HDMI
// address. Asked for that one, it says nothing until then, and never a wrong
// one. To all else it answers, so another Amity does not take it for equipment.
static void asked_before_the_address(){
    for(const int other:{-1,0,300,600}){ // When another Amity starts, in ms.
        auto wired=wiring(2);wired[1].devices[0].physical=0x2000;wired[2].devices[0].physical=0x3000;
        Theater t(std::move(wired));t.add_main({{1,2}});configure(t);
        while(address_of(1)==15)t.run_ms(1);
        if(other>=0){t.run_ms(other);t.add_other({{3,4}},2);}
        const auto own=address_of(1);
        const auto said=[&](uint8_t to,std::initializer_list<uint8_t> bytes){return std::count_if(passed.begin(),passed.end(),[&](const Passed& sent){
            return sent.gpio==1&&sent.frame.data[0]==(own<<4|to)&&sent.frame.size>bytes.size()&&std::equal(bytes.begin(),bytes.end(),sent.frame.data+1);});};
        for(const uint8_t question:{0x83,0x8c,0x46,0x8f,0xa5})say(lines[0].device(tv_name),frame({own,question}));
        const auto answered=[&]{return said(15,{0x87})&&said(0,{0x47,'a','m','i','t','y'})&&said(0,{0x90,1})&&said(15,{0xa6});};
        const auto start=fixture_time;while(!answered()){t.run_ms(10);CHECK(fixture_time<start+2000000);}
        CHECK(count(0,{0x04,0x83},0)==1&&said(15,{0x84})==0);
        t.run_ms(30000);
        CHECK(said(15,{0x84})>=1&&said(15,{0x84})==said(15,{0x84,0x20,0,4}));
        if(other<0)continue;
        for(const auto* amity:{t.main.get(),t.others[0].get()})for(const auto& report:amity->hub.owned_snapshots())if(report.owner==amity->id&&!report.adapter){
            CHECK(std::count_if(report.neighbors.begin(),report.neighbors.end(),[](const auto& one){return one.side==m::Side::front&&one.amity;})==1);
            CHECK(std::count_if(report.devices.begin(),report.devices.end(),[](const auto& one){return one.side==m::Side::front&&one.resolved&&!m::is_amity_vendor_id(one.vendor_id);})==2);
        }
    }
}
// The Source side tells the HDMI address. How much is said on the display's line
// meanwhile makes no difference to when the adapter knows it.
static void display_line_in_use(){
    for(const auto vendor:{VendorId::tells,VendorId::ignores}){
        int64_t undisturbed=0;
        for(const bool in_use:{false,true}){
            auto wired=wiring(1);wired[1].devices[0].physical=0x2000;wired[1].devices[0].answers_vendor=vendor;
            Theater t(std::move(wired));t.add_main({{1,2}});configure(t);const auto start=fixture_time;
            while(!count(1,{0x4f,0x84,0x20,0,4},0)){
                if(in_use)say(lines[0].device(tv_name),frame({0x0f,0x87,0,0,0x10}));
                t.run_ms(250);CHECK(fixture_time<start+15000000);
            }
            if(!in_use)undisturbed=fixture_time-start;
            CHECK(fixture_time-start<=undisturbed+500000);
        }
    }
}
// What devices ask each other is none of a scan's business. On either line, a
// message a second between two of them does not hold up its end.
static void devices_talk_to_each_other(){
    for(const unsigned seed:{1u,2u,3u}){
        int64_t undisturbed=0;
        for(const bool talking:{false,true}){
            auto wired=wiring(1);wired[1].devices.push_back({"Receiver",5,0x2000,5});
            Theater t(std::move(wired),seed);t.add_main({{1,2}});configure(t);t.boot();
            const auto before=t.main->hub.snapshot().discovery_generation;const auto start=fixture_time;
            latest_task=t.main->task;CHECK(t.main->hub.discover());
            for(int ms=0;t.main->hub.snapshot().discovery_generation==before;ms+=100){
                if(talking&&ms%1000==0)for(const size_t line:{0u,1u}){const auto& from=lines[line].devices[0];say(from,frame({static_cast<uint8_t>(from.address<<4|5),0x8f}));}
                t.run_ms(100);CHECK(ms<30000);
            }
            if(!talking)undisturbed=fixture_time-start;
            CHECK(fixture_time-start<=undisturbed+500000);
        }
    }
}
// Every report on a display's line reaches all the adapters there. Each scan still
// asks every device itself, but only once, or several adapters would keep the
// line busy for long.
static void each_device_asked_once(){
    for(const auto& [first,second]:{std::pair<unsigned,unsigned>{2,0},{3,0},{4,0},{1,1},{2,2},{1,3}})for(const unsigned seed:{1u,2u,3u}){
        const auto adapters=first+second;std::vector<std::pair<int,int>> pins[2];
        for(unsigned n=0;n<adapters;++n)pins[n<first?0:1].push_back({static_cast<int>(2*n+1),static_cast<int>(2*n+2)});
        Theater t(wiring(adapters),seed);t.add_main(pins[0]);if(second)t.add_other(pins[1],2);
        configure(t);t.run_ms(30000);CHECK(!t.scanning());
        for(const bool again:{false,true}){
            if(again){passed.clear();latest_task=t.main->task;CHECK(t.main->hub.discover());t.run_ms(30000);}
            for(unsigned n=0;n<(again?first:adapters);++n){
                const auto gpio=static_cast<int>(2*n+1);const auto own=address_of(gpio);CHECK(own!=15);
                std::set<uint8_t> there{0,5};for(unsigned other=0;other<adapters;++other)if(other!=n)there.insert(address_of(static_cast<int>(2*other+1)));
                CHECK(there.size()==adapters+1);
                for(uint8_t to=0;to<15;++to)for(const uint8_t question:{0x83,0x8c,0x46}){
                    const auto times=count(gpio,{static_cast<uint8_t>(own<<4|to),question},0);
                    CHECK(times<=1);if(question!=0x8c)CHECK(times==there.count(to));
                }
            }
        }
    }
}
// A TV may really be called "TV". Only a scan asks it again.
static void tv_called_tv(){
    auto wired=wiring(2);wired[0].devices[0].name="TV";
    Theater t(std::move(wired));add_main(t,2);configure(t);t.boot();
    auto& tv=lines[0].device("TV");const auto asked=[](int gpio){return count(gpio,{static_cast<uint8_t>(address_of(gpio)<<4),0x46},0);};
    passed.clear();
    for(unsigned i=0;i<5;++i){say(tv,physical_report(tv));t.run_ms(1500);say(tv,active_source(0,0));t.run_ms(1500);}
    CHECK(asked(1)==0&&asked(3)==0);
    t.scan();CHECK(asked(1)>=1&&asked(1)<=2&&asked(3)>=1&&asked(3)<=2);
}
// Adapters on two displays share nothing. While those of one take turns for
// its line, or find it busy all the time, the others get their addresses.
static void separate_displays(){
    enum {alone,shared,busy};
    int64_t undisturbed=0;
    for(const int other:{alone,shared,busy}){
        auto wired=wiring(4);wired.push_back(wired[0]);wired[0].gpios.clear();if(other!=alone)wired[0].gpios={1,3};wired.back().gpios={5,7};
        for(auto& device:wired.back().devices)device.port=std::make_shared<Port>();
        Theater t(std::move(wired));add_main(t,4);configure(t);
        auto& tv=*lines[0].device(tv_name).port;const auto start=fixture_time;
        while(!all_claimed({5,7})){
            if(other==busy&&tv.queue.empty()){tv.queue.push_back({frame({0x0f,0x87,0,0,0x10}),1,{},nullptr});if(tv.service_at<0)tv.service_at=fixture_time;}
            t.run_ms(10);CHECK(fixture_time<start+30000000);
        }
        const auto took=(fixture_time-start)/1000;if(other==alone)undisturbed=took;
        CHECK(took<=undisturbed+1000);CHECK(other!=busy||!all_claimed({1,3}));
    }
}
// The adapters of an Amity have one OSD name, and those whose players tell no
// physical address share a default one. They must not take each other for one
// device that moved: they would introduce themselves over and over and leave
// the display no room for commands.
static void check_quiet(Theater& t){
    t.run_ms(45000);passed.clear();t.run_ms(20000);CHECK(passed.empty());
    CHECK(address_of(1)!=15);t.select(0);CHECK(lines[0].device(tv_name).on);t.select(-1);CHECK(!lines[0].device(tv_name).on);
}
static void falls_quiet(){
    for(const unsigned main_adapters:{2u,3u})for(const unsigned silent:{0u,2u,3u,4u}){
        auto wired=wiring(4);for(unsigned n=0;n<silent;++n)wired[n+1].devices.clear();
        Theater t(std::move(wired));
        if(main_adapters==2)t.add_main({{1,2},{3,4}});else t.add_main({{1,2},{3,4},{5,6}});
        t.run_ms(700);if(main_adapters==2)t.add_member({{5,6},{7,8}});else t.add_member({{7,8}});
        t.configure({{"Look","tv","","","",0}},{{"tv",t.main->name(0,m::Side::front,tv_name)}});
        check_quiet(t);check_distinct(4);
    }
}
// One adapter ahead of a receiver, and others that each isolate a component on
// one of the receiver's inputs. The receiver may have the default address too.
static void isolating_adapters_fall_quiet(){
    for(const uint16_t receiver:{uint16_t(0x1000),uint16_t(0x2000)})for(const unsigned silent:{0u,1u,2u,3u}){
        std::vector<Line> out(5);
        out[0].gpios={1};out[0].devices={{tv_name,0,0,0}};
        out[1].gpios={2,3,5,7};out[1].devices={{"Receiver",5,receiver,5},{"Streamer",4,static_cast<uint16_t>(receiver|0x100),4}};
        for(unsigned n=0;n<3;++n){out[2+n].gpios={static_cast<int>(2*n+4)};if(n>=silent)out[2+n].devices={{"Console",4,static_cast<uint16_t>(receiver|(n+2)<<8),4}};}
        Theater t(std::move(out));t.add_main({{1,2},{3,4}});t.run_ms(700);t.add_member({{5,6},{7,8}});
        t.configure({{"Listen","tv","","receiver","",0}},{{"tv",t.main->name(0,m::Side::front,tv_name)},{"receiver",t.main->name(0,m::Side::back,"Receiver")}});
        check_quiet(t);
        t.select(0);CHECK(lines[1].device("Receiver").on);
    }
}

// Runs until this poll is next on the wire of `gpio`, and waits for it to be free.
static const Port& await_poll(Theater& t,int gpio,uint8_t header){
    const auto& port=*ports.at(gpio);
    for(const auto until=fixture_time+15000000;!(port.active&&port.on_wire&&!port.pulls_low&&port.work.frame.size==1&&port.work.frame.data[0]==header);t.step(fixture_time+1000))CHECK(fixture_time<until);
    return port;
}
static void finish_poll(Theater& t,int gpio,uint8_t header){const auto& port=await_poll(t,gpio,header);while(port.on_wire)t.step(fixture_time+1000);}
// Holds up the timer of its board in the middle of the poll, long enough to cut it short.
static void cut_poll(Theater& t,int gpio,uint8_t header){
    const auto& port=await_poll(t,gpio,header);while(!port.pulls_low)t.step(fixture_time+1000);
    const auto start=fixture_time;t.run_ms(12);
    timer_held_until[static_cast<size_t>(port.board)]=fixture_time+400;while(port.on_wire)t.step(fixture_time+1000);
    CHECK(fixture_time<start+13000);
}
// Keeps its line busy for longer than the poll waits.
static void block_poll(Theater& t,size_t line,int gpio,uint8_t header){
    await_poll(t,gpio,header);lines[line].dead=true;t.run_ms(1100);lines[line].dead=false;
}
static bool found(const Theater& t,const char* name){
    for(const auto& report:t.main->hub.owned_snapshots())for(const auto& device:report.devices)if(device.osd_name==name)return true;
    return false;
}
// Work at boot can hold up the timer that times every poll for a moment. An
// adapter that polls just then still gets the first free address on each side.
static void timer_held_up_in_a_claim(){
    for(const bool second:{false,true})for(const auto& [gpio,header]:{std::pair<int,uint8_t>{2,0x00},{1,0x44}}){
        Theater t(wiring(1));t.add_main({{1,2}});configure(t);
        if(second)finish_poll(t,gpio,header);
        cut_poll(t,gpio,header);
        t.boot();CHECK(address_of(2)==0&&address_of(1)==4);
    }
}
// Equipment whose poll was cut short is found in the same scan.
static void timer_held_up_in_a_scan(){
    Theater t(wiring(1));t.add_main({{1,2}});configure(t);
    cut_poll(t,2,0x04);cut_poll(t,1,0x40);cut_poll(t,1,0x45);
    t.boot();CHECK(found(t,"Player")&&found(t,tv_name)&&found(t,"Soundbar"));
}
// What a device answers can get lost. The scan asks once more before it ends,
// and waits for that answer as well.
static int losing=0; // The adapter's GPIO, until it has lost one.
static bool answer_lost(int gpio,const cec::Frame& frame){
    // The soundbar's name, or the player's HDMI address.
    const bool lost=gpio==losing&&(gpio==1?frame.source()==5&&frame.data[1]==0x47:frame.source()==4&&frame.data[1]==0x84);
    if(lost)losing=0;
    return lost;
}
static void answer_lost_in_a_scan(){
    for(const int gpio:{1,2}){
        losing=gpio;missed=answer_lost;
        auto wired=wiring(1);wired[1].devices[0].physical=0x2000;
        Theater t(std::move(wired));t.add_main({{1,2}});configure(t);
        while(!t.main->hub.snapshot().discovery_generation)t.run_ms(10);
        missed=nullptr;CHECK(!losing);
        CHECK(found(t,"Soundbar")&&found(t,"Player")&&found(t,tv_name));
        CHECK(count(1,{0x4f,0x84,0x20,0,4},0)==1&&count(1,{0x4f,0x84,0x10,0,4},0)==0);
    }
}
// Several Amities that ask one display at the same time leave a poll no room.
static void line_busy_in_a_claim(){
    for(const auto& [line,gpio,header]:{std::tuple<size_t,int,uint8_t>{1,2,0x00},{0,1,0x44}}){
        Theater t(wiring(1));t.add_main({{1,2}});configure(t);
        finish_poll(t,gpio,header);block_poll(t,line,gpio,header);
        t.boot();CHECK(address_of(2)==0&&address_of(1)==4&&found(t,tv_name));t.select(0);CHECK(lines[0].device(tv_name).on);
    }
}
static void line_busy_in_a_scan(){
    Theater t(wiring(1));t.add_main({{1,2}});configure(t);
    block_poll(t,1,2,0x04);block_poll(t,0,1,0x40);
    t.boot();CHECK(found(t,"Player"));CHECK(found(t,tv_name)&&found(t,"Soundbar"));t.select(0);CHECK(lines[0].device(tv_name).on);
}
// The first polls of several adapters fall together. Their second ones must
// not, also when the line was busy in between.
static void line_busy_between_two_polls(){
    for(const unsigned adapters:{2u,3u,4u})for(const int gap:{10,25,60}){
        submission_gap_us=gap;Theater t(wiring(adapters));add_main(t,adapters);configure(t);
        finish_poll(t,1,0x44);block_poll(t,0,1,0x44);t.boot();check_distinct(adapters);
    }
}
// A wire that spoils every poll keeps no adapter from going on. Each claim and
// each scan of a side has its own five repeats. An unused side takes no longer
// than one second for each address.
static void polls_repeated_with_an_end(){
    // The timer times both sides, so what cuts one claim short can cut the other.
    for(const bool front:{false,true}){
        Theater t(wiring(1));t.add_main({{1,2}});configure(t);
        for(unsigned n=0;n<(front?5:6);++n)cut_poll(t,front?1:2,front?0x44:0x00);
        while(address_of(1)==15||address_of(2)==15)t.run_ms(10);
        CHECK(front?address_of(1)==4:address_of(2)==14);
        for(const int gpio:{2,1}){const auto header=static_cast<uint8_t>(address_of(gpio)<<4|(gpio==2?4:0));for(unsigned n=0;n<5;++n)cut_poll(t,gpio,header);}
        t.boot();CHECK(found(t,"Player")&&found(t,tv_name));
    }
    Theater t(wiring(1));t.add_main({{1,2}});lines[1].dead=true;configure(t);
    CHECK(claim_ms(t,{1})<20000);CHECK(address_of(2)==15);
}
int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"one-display",one_display},{"display-gets-power",display_gets_power},{"nothing-attached",nothing_attached},
        {"plugged-in-later",plugged_in_later},{"used-while-claiming",used_while_claiming},{"displays-on-one-receiver",displays_on_one_receiver},
        {"every-adapter-knows-the-display",every_adapter_knows_the_display},{"introduced-before-the-scan",introduced_before_the_scan},{"asked-before-the-address",asked_before_the_address},{"display-line-in-use",display_line_in_use},{"devices-talk-to-each-other",devices_talk_to_each_other},{"each-device-asked-once",each_device_asked_once},{"tv-called-tv",tv_called_tv},{"separate-displays",separate_displays},
        {"falls-quiet",falls_quiet},{"isolating-adapters-fall-quiet",isolating_adapters_fall_quiet},
        {"timer-held-up-in-a-claim",timer_held_up_in_a_claim},{"timer-held-up-in-a-scan",timer_held_up_in_a_scan},{"answer-lost-in-a-scan",answer_lost_in_a_scan},{"line-busy-in-a-claim",line_busy_in_a_claim},{"line-busy-in-a-scan",line_busy_in_a_scan},
        {"line-busy-between-two-polls",line_busy_between_two_polls},{"polls-repeated-with-an-end",polls_repeated_with_an_end}});
}
