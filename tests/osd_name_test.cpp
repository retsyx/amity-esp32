// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// Each Amity's CEC name is the start of its hostname, and its vendor ID tells
// what it is. Several Amities, and several adapters of one, can share a
// display's or receiver's line. There they must never take each other for one
// device that moved: each would then introduce itself over and over and leave
// the line no room for commands. Names do not tell them apart, because Amities
// and equipment can have the same one.
#include "joined_wire_fixture.hpp"
#include "scenario_main.hpp"
#include <utility>
using namespace joined;
using amity::BusSide;
constexpr auto F=BusSide::Front,B=BusSide::Back;
constexpr uint32_t main_id=m::main_amity_vendor_id,added_id=m::added_amity_vendor_id,maker=0x10;

static std::string three_rooms(unsigned number){
    return number==1?"amity":number==2?"den":number==3?"loft-14-letter":"living-room-behind-the-sofa-2026";
}
static std::string same_start(unsigned number){return "living-room-to-the-"+std::string(number%2?"left":"right")+std::to_string(number);}
struct Named {
    std::function<std::string(unsigned)> before=hostname;
    explicit Named(std::function<std::string(unsigned)> names){hostname=std::move(names);}
    ~Named(){hostname=before;missed=nullptr;}
};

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
// What this GPIO's adapter answers to a question from this address on its line.
static cec::Frame answer(Theater& t,int gpio,uint8_t question,uint8_t from){
    passed.clear();line_of(gpio).from_devices.push_back(frame({static_cast<uint8_t>(from<<4|(address_of(gpio)&15)),question}));t.run_ms(1000);
    cec::Frame found{};unsigned answers=0;
    for(const auto& sent:passed)if(sent.gpio==gpio&&sent.frame.data[1]==question+(question==0x46?1:-5)){++answers;found=sent.frame;}
    CHECK(answers==1);return found;
}
static std::string name_at(Theater& t,int gpio,uint8_t from=0){
    const auto told=answer(t,gpio,0x46,from);CHECK(told.destination()==from);
    return {reinterpret_cast<const char*>(told.data)+2,told.size-2u};
}
static uint32_t vendor_at(Theater& t,int gpio,uint8_t from=0){
    const auto told=answer(t,gpio,0x8c,from);CHECK(told.destination()==15&&told.size==5);
    return static_cast<uint32_t>(told.data[2]<<16|told.data[3]<<8|told.data[4]);
}
static void its_hostname(){
    const Named names(three_rooms);const auto t=theater({1,1,1,1},0,1);t->run_ms(30000);
    CHECK(name_at(*t,1)=="amity");CHECK(name_at(*t,3)=="den");CHECK(name_at(*t,5)=="loft-14-letter");CHECK(name_at(*t,7)=="living-room-be");
    CHECK(vendor_at(*t,1)==main_id);for(const int gpio:{3,5,7})CHECK(vendor_at(*t,gpio)==added_id);
}
static void every_adapter_has_it(){
    const auto t=theater({1,3},0,1);t->run_ms(30000);
    for(const int gpio:{3,5,7})CHECK(name_at(*t,gpio)=="room-2"&&vendor_at(*t,gpio)==added_id);
    // An added Amity's Source sides are the TV of the players there.
    for(const int gpio:{4,6,8})CHECK(name_at(*t,gpio,4)=="room-2"&&vendor_at(*t,gpio,4)==added_id);
    CHECK(name_at(*t,2,4)=="amity"&&vendor_at(*t,2,4)==main_id);
}
// The user can rename an Amity at any time. It tells the new name to whoever
// asks from then on, and nothing to anybody who does not.
static void renamed_while_running(){
    std::array<std::string,3> now{"","amity","den"};const Named names([&](unsigned number){return now.at(number);});
    const auto t=theater({2,2},0,1);t->run_ms(30000);
    CHECK(name_at(*t,1)=="amity"&&name_at(*t,5)=="den");
    now={"","theater","living-room-behind-the-sofa-2026"};passed.clear();t->run_ms(20000);CHECK(passed.empty());
    for(const int gpio:{1,3})CHECK(name_at(*t,gpio)=="theater"&&name_at(*t,gpio+1,4)=="theater");
    for(const int gpio:{5,7})CHECK(name_at(*t,gpio)=="living-room-be"&&name_at(*t,gpio+1,4)=="living-room-be");
}
static void a_member_becomes_the_main(){
    // An Amity that starts its own system does so without a restart.
    Theater t(wiring(1,0));t.add_main({{1,2}});t.configure({{"Play","tv","","","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")}});auto& amity=*t.main;t.boot();CHECK(vendor_at(t,1)==main_id);
    latest_task=amity.task;CHECK(amity.hub.transition_coordinator_authority(false)==ESP_OK);CHECK(vendor_at(t,1)==added_id);
    latest_task=amity.task;CHECK(amity.hub.transition_coordinator_authority(true)==ESP_OK);CHECK(vendor_at(t,1)==main_id&&vendor_at(t,2,4)==main_id);
}
static bool missed_for_a_while(int,const cec::Frame& frame){return fixture_time<12000000&&frame.data[1]==0x87&&frame.data[2]==0xa2;}
static void display_falls_quiet(){
    struct Layout {std::vector<unsigned> boards;unsigned silent;};
    for(const auto& layout:std::vector<Layout>{{{1,1,1,1},0},{{1,1,1,1},4},{{2,2},4},{{3,1},2},{{4},4}})
    for(const auto& names:{three_rooms,same_start})for(const bool late:{false,true}){
        const Named named(names);if(late)missed=missed_for_a_while; // Their names get through long before their vendor IDs.
        const auto t=theater(layout.boards,layout.silent,1);t->run_ms(40000);
        passed.clear();t->run_ms(20000);
        CHECK(std::none_of(passed.begin(),passed.end(),[](const Passed& sent){return sent.line==0;}));
        // Each adapter knows the others for what they are, and keeps its address.
        unsigned adapters=0;for(const auto count:layout.boards)adapters+=count;
        std::vector<Amity*> amities{t->main.get()};for(const auto& other:t->others)amities.push_back(other.get());
        unsigned n=0;
        for(const auto* amity:amities)for(const auto& report:amity->hub.owned_snapshots())if(report.owner==amity->id&&report.adapter<amity->adapters.size()){
            CHECK(std::count_if(report.neighbors.begin(),report.neighbors.end(),[](const auto& one){return one.side==m::Side::front&&one.amity;})==adapters-1);
            CHECK(std::count_if(report.devices.begin(),report.devices.end(),[](const auto& one){return one.side==m::Side::front&&one.resolved&&!m::is_amity_vendor_id(one.vendor_id);})==2);
            const auto expected=n<layout.silent?0x1000:(n+1)<<12;++n;
            CHECK(amity->hub.adapter_runtime_snapshot().at(report.adapter).effective_front_physical==expected);
        }
        CHECK(n==adapters);
        // The line has room for a command again.
        latest_task=t->main->task;CHECK(t->main->hub.request_activity(0)==ESP_OK);t->run_ms(5000);
        CHECK(t->main->hub.snapshot().current_activity==0&&!t->main->hub.activity_setup_in_progress());
    }
}

// The rules of one adapter, message by message.
struct Wire:amity::Transport {
    struct Sent{BusSide side;uint8_t destination;std::vector<uint8_t> data;};
    std::vector<Sent> sent;unsigned stolen=0;bool busy=false,full=false;
    bool decides=true,follows=false; // This is the main, or is connected to it.
    std::optional<uint16_t> own; // Where this Amity's other adapter is.
    std::optional<uint16_t> source; // Where that one selected the source.
    bool own_adapter(uint8_t,uint16_t physical)const override{return physical==own;}
    bool knows_source_at(uint16_t physical)const override{return physical==source;}
    bool send(BusSide side,uint8_t destination,const uint8_t* data,size_t size)override{if(!full)sent.push_back({side,destination,{data,data+size}});return !full;}
    bool activity_step_pending()const override{return busy;}
    void path_stolen()override{++stolen;}
    bool decides_activity()const override{return decides;}
    bool follows_main()const override{return follows;}
};
struct Alone {
    Wire wire;amity::Hub hub{wire};uint64_t now=1000000,generation=1;
    m::OwnedIntent step; // Selects the input that the activity needs here.
    explicit Alone(bool scanned=true){
        hub.tick(now);hub.set_addresses(4,0,0xffff);hub.begin_discovery();
        if(scanned){end_scan();CHECK(hub.front_physical_address()==0x1000);wire.sent.clear();}
    }
    void end_scan(){hub.determine_front_physical_address(0x1000);hub.finish_discovery();}
    void hear(BusSide side,uint8_t from,uint8_t to,std::vector<uint8_t> data){
        cec::Frame out{{static_cast<uint8_t>(from<<4|to)},1};for(const auto byte:data)out.data[out.size++]=byte;hub.receive(side,out);
    }
    uint8_t own(BusSide side)const{return side==F?4:0;}
    void input(BusSide side,uint8_t from,uint16_t at){hear(side,from,15,{0x84,static_cast<uint8_t>(at>>8),static_cast<uint8_t>(at),4});}
    void active(BusSide side,uint8_t from,uint16_t at){hear(side,from,15,{0x82,static_cast<uint8_t>(at>>8),static_cast<uint8_t>(at)});}
    void asks(BusSide side,uint8_t from,uint16_t for_input){hear(side,from,15,{0x86,static_cast<uint8_t>(for_input>>8),static_cast<uint8_t>(for_input)});}
    void name(BusSide side,uint8_t from,const std::string& name){std::vector<uint8_t> data{0x47};data.insert(data.end(),name.begin(),name.end());hear(side,from,own(side),data);}
    void vendor(BusSide side,uint8_t from,uint32_t id){hear(side,from,15,{0x87,static_cast<uint8_t>(id>>16),static_cast<uint8_t>(id>>8),static_cast<uint8_t>(id)});}
    // What an adapter does with one that left the question for its vendor ID open.
    void wait(uint64_t us){
        now+=us;hub.tick(now);
        for(const auto side:{F,B}){cec::Frame left;for(unsigned n=0;hub.unanswered(side,left);++n){CHECK(n<15);hub.receive(side,left,amity::Hub::ReceiveStep::Silence);}}
    }
    unsigned count(BusSide side,uint8_t to,uint8_t op)const{return static_cast<unsigned>(std::count_if(wire.sent.begin(),wire.sent.end(),[&](const auto& one){return one.side==side&&one.destination==to&&one.data[0]==op;}));}
    m::OwnedAdapterSnapshot report()const{m::OwnedAdapterSnapshot out;hub.update_observation(out);return out;}
    // The addresses of what can be offered as equipment, and of the Amities.
    std::vector<unsigned> equipment()const{std::vector<unsigned> out;for(const auto& one:report().devices)if(one.resolved&&!m::is_amity_vendor_id(one.vendor_id))out.push_back(one.logical_address);return out;}
    std::vector<unsigned> amities()const{std::vector<unsigned> out;for(const auto& one:report().neighbors)if(one.amity)out.push_back(one.logical_address);return out;}
};
using Addresses=std::vector<unsigned>;
// How a device can take the question for its vendor ID.
enum class Says {id,none,nothing};
static constexpr std::array<Says,3> device_says{Says::id,Says::none,Says::nothing};
static void settle(Alone& one,BusSide side,uint8_t from,Says says){
    if(says==Says::id)one.vendor(side,from,maker);
    else if(says==Says::none)one.hear(side,from,one.own(side),{0x00,0x8c,0});
    else for(const auto us:{2000000,5000000})one.wait(us);
}

// The vendor ID is asked for ahead of the name, so an Amity tells it first.
static void asked_before_the_name(){
    Alone one;one.input(B,8,0x2000);
    std::vector<uint8_t> asked;for(const auto& sent:one.wire.sent)if(sent.destination==8)asked.push_back(sent.data[0]);
    CHECK((asked==std::vector<uint8_t>{0x83,0x8c,0x46}));
}
// Until it is known, a device is no equipment. It does not stay so for good.
static void not_known_yet(){
    for(const auto says:device_says)for(const auto side:{F,B}){
        Alone one;one.input(side,8,0x2000);one.name(side,8,"Player");
        CHECK(one.equipment().empty()&&one.amities().empty());
        one.hear(side,8,one.own(side),{0x00,0x83,0});CHECK(one.equipment().empty()); // It refuses something else.
        // An answer can get lost, so the question is asked once more. Its answer can
        // take longer, while other Amities start and scan.
        one.wire.sent.clear();one.wait(1900000);CHECK(!one.count(side,8,0x8c));one.wait(200000);CHECK(one.count(side,8,0x8c)==1);
        one.wait(4900000);CHECK(one.equipment().empty()&&one.wire.sent.size()==1);
        if(says==Says::nothing){
            // A busy wire can hold an answer up.
            one.wire.busy=true;one.wait(9000000);one.wire.busy=false;CHECK(one.equipment().empty());
            one.hub.begin_discovery();one.wait(9000000);one.input(side,8,0x2000);one.name(side,8,"Player");one.hub.finish_discovery();
            one.wait(2000000);CHECK(one.equipment().empty()); // Its end was no quiet one, so all starts again.
        }
        settle(one,side,8,says);CHECK(one.equipment()==Addresses{8}&&one.amities().empty());
        // An Amity whose answer was lost tells it again whenever it starts.
        for(const auto id:{main_id,added_id}){one.vendor(side,8,id);CHECK(one.equipment().empty()&&one.amities()==Addresses{8});}
        // Another device took its address without a scan in between.
        one.vendor(side,8,maker);CHECK(one.equipment()==Addresses{8}&&one.amities().empty());
        one.hub.vacant(side,8);one.input(side,8,0x2000);CHECK(one.equipment().empty()&&one.amities().empty());
    }
}
// While a scan runs it asks every device itself, once, and once more at its end
// for what is still missing.
static void asked_by_the_scan(){
    using Asked=std::vector<uint8_t>;const Asked all{0x83,0x8c,0x46};
    for(const auto side:{F,B}){
        const uint8_t sides=side==F?1:2;
        const auto questions=[side](Alone& one){Asked out;for(const auto& sent:one.wire.sent)if(sent.side==side&&sent.destination==8)out.push_back(sent.data[0]);one.wire.sent.clear();return out;};
        const auto other_amity=[side](Alone& one){one.input(side,11,0x3000);one.vendor(side,11,main_id);one.name(side,11,"amity");};
        {   // Before the scan comes to it, and after.
            Alone one;one.hub.begin_discovery(sides);other_amity(one);one.input(side,8,0x2000);CHECK(questions(one).empty());
            one.hub.discovered(side,8);CHECK((questions(one)==Asked{0x8c,0x46,0x83}));
            for(unsigned n=0;n<3;++n){one.wait(1000000);one.input(side,8,0x2000);}CHECK(questions(one).empty());
            CHECK(!one.hub.answers_over(side));CHECK((questions(one)==Asked{0x8c,0x46}));
            one.vendor(side,8,added_id);CHECK(one.hub.answers_over(side)&&questions(one).empty());
            one.hub.finish_discovery();CHECK(one.equipment().empty()&&(one.amities()==Addresses{8,11}));
            // Its name got lost twice. The next report is another chance.
            one.wait(1000000);one.input(side,8,0x2000);CHECK((questions(one)==Asked{0x46}));
            // In the next scan the Amity's vendor ID gets lost.
            one.wait(1000000);one.hub.begin_discovery(sides);one.input(side,8,0x2000);one.name(side,8,"den");one.hub.discovered(side,8);CHECK((questions(one)==Asked{0x8c,0x46,0x83}));
            CHECK(!one.hub.answers_over(side));CHECK((questions(one)==Asked{0x8c}));CHECK(one.hub.answers_over(side));
            one.hub.finish_discovery();CHECK(one.equipment().empty()&&(one.amities()==Addresses{8,11}));
        }
        {   // Neither its answers nor its reports got through.
            Alone one;one.hub.begin_discovery(sides);one.hub.discovered(side,8);CHECK(questions(one)==all);
            CHECK(!one.hub.answers_over(side));CHECK((questions(one)==Asked{0x46,0x83}));
        }
        for(const bool other:{false,true}){ // Equipment that leaves the question open costs no time without a reason, and none in later scans.
            Alone one;for(const bool again:{false,true}){
                one.hub.begin_discovery(sides);if(other)other_amity(one);one.input(side,8,0x2000);one.name(side,8,"Player");one.hub.discovered(side,8);CHECK((questions(one)==Asked{0x8c,0x46,0x83}));
                if(other&&!again){CHECK(!one.hub.answers_over(side));CHECK((questions(one)==Asked{0x8c}));}
                CHECK(one.hub.answers_over(side)&&questions(one).empty());one.hub.finish_discovery();
                CHECK(one.equipment()==Addresses{8});one.wait(1000000);
            }
        }
        {   // It comes only after the scan found nobody at its address.
            Alone one;one.hub.begin_discovery(sides);one.hub.vacant(side,8);one.input(side,8,0x2000);CHECK(questions(one)==all);
        }
        {   // The scan does not come to this side.
            Alone one;one.hub.begin_discovery(sides^3);one.input(side,8,0x2000);CHECK(questions(one)==all);
            one.wait(1000000);one.input(side,8,0x2000);CHECK((questions(one)==Asked{0x8c,0x46}));
        }
        {   // Asked shortly before the scan. An answer to that is not one to the scan.
            Alone one;one.input(side,8,0x2000);CHECK(questions(one)==all);
            one.hub.begin_discovery(sides);one.input(side,8,0x2000);one.name(side,8,"Player");one.hub.discovered(side,8);CHECK((questions(one)==Asked{0x46,0x83}));
        }
        for(const bool answered:{false,true}){ // Asked in this scan already, for its input.
            Alone one;one.hub.begin_discovery(sides);one.active(side,8,0x2000);CHECK(questions(one)==all);
            if(answered){one.vendor(side,8,0x123456);one.input(side,8,0x2000);one.name(side,8,"Player");one.wait(1000000);}
            one.hub.discovered(side,8);CHECK(questions(one).empty());
        }
        for(const bool active:{false,true})for(const bool known:{false,true}){ // What an input leads to waits for the sender's vendor ID.
            Alone one;one.hub.begin_discovery(sides);if(known)one.input(side,8,0x2000);
            const auto request=[&]{if(active)one.active(side,8,0x2000);else one.asks(side,8,0x2000);};
            request();const auto asked=questions(one);CHECK(std::count(asked.begin(),asked.end(),0x8c)==1);
            one.wait(1000000);request();CHECK(questions(one).empty());
        }
    }
}
// Whoever did not answer in a whole scan is equipment from then on. A display in
// Standby often answers nothing, and the user must be able to choose it.
static void silent_in_a_whole_scan(int noisy){ // The line that something else keeps busy, or -1.
    std::vector<Line> wired(2);wired[0].gpios={1};wired[0].devices={{"TV",0,0,0}};wired[1].gpios={2};wired[1].devices={{"Player",4,0x2000,4}};
    wired[0].devices[0].answers_name=false;for(auto& line:wired)line.devices[0].answers_vendor=VendorId::ignores;
    step_us=25;Theater t(std::move(wired));t.add_main({{1,2}});t.configure({{"Play","tv","","","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")}});
    const auto offered=[&](const char* name){for(const auto& report:t.main->hub.owned_snapshots())for(const auto& device:report.devices)if(device.resolved&&device.osd_name==name)return true;return false;};
    // An answer on a busy wire could have had to wait.
    for(unsigned n=0;!t.main->hub.snapshot().discovery_generation;++n){
        if(noisy>=0&&n%50==0){const auto& device=lines[static_cast<size_t>(noisy)].devices[0];say(device,frame({static_cast<uint8_t>(device.address<<4|15),0xa0,0,0,1,2}));}
        t.run_ms(10);
    }
    if(noisy>=0){CHECK(!offered(noisy?"Player":"TV")&&(noisy||offered("Player")));t.run_ms(12000);CHECK(offered("TV")&&offered("Player"));return;}
    CHECK(offered("TV")&&offered("Player"));CHECK(t.main->hub.adapter_runtime_snapshot().at(0).effective_front_physical==0x2000&&!count(1,{0x84,0x10,0x00,4}));
    // The answer can have been lost, so the question is asked once more.
    passed.clear();t.run_ms(30000);CHECK(count(1,{0x8c})==1&&count(2,{0x8c})==1&&passed.size()==2);
}
static void silent_in_a_scan(){
    for(const int noisy:{-1,0,1})silent_in_a_whole_scan(noisy);
    // Nothing could be asked when it introduced itself, and the scan finds it later, or not.
    {Alone one;one.hub.begin_discovery();one.wire.full=true;one.input(B,8,0x2000);one.wire.full=false;one.hub.discovered(B,8);CHECK(one.count(B,8,0x8c)==1);}
    Alone one;one.hub.begin_discovery();one.wire.full=true;one.input(B,8,0x2000);one.name(B,8,"Player");
    CHECK(one.hub.answers_over(B));one.wire.full=false;one.hub.finish_discovery();CHECK(one.equipment().empty());
    one.wait(2000000);CHECK(one.count(B,8,0x8c)==1);one.vendor(B,8,added_id);CHECK(one.equipment().empty()&&one.amities()==Addresses{8});
    // A later scan does not hear its vendor ID again.
    one.hub.begin_discovery();one.input(B,8,0x2000);one.name(B,8,"Player");one.hub.finish_discovery();
    CHECK(one.report().devices.size()==1&&one.equipment().empty()&&one.amities()==Addresses{8});
}
// An Amity left, and a device that ignores the question took its address before a
// poll found nobody there. The next scan finds that out. An Amity stays one if
// its answer in that scan gets lost.
static void address_of_an_amity_that_left(){
    for(const auto side:{F,B})for(const auto id:{main_id,added_id}){
        Alone one;one.input(side,8,0x2000);one.vendor(side,8,id);one.name(side,8,"den");
        const auto scan=[&](const char* name){
            one.hub.begin_discovery();one.input(side,8,0x2000);one.name(side,8,name);one.hub.answers_over(side);one.hub.finish_discovery();one.wire.sent.clear();
            CHECK(one.equipment().empty()&&one.amities()==Addresses{8});
        };
        for(unsigned n=0;n<2;++n){
            scan("den");for(const auto us:{2000000,4900000})one.wait(us);CHECK(one.count(side,8,0x8c)==1&&one.equipment().empty()&&one.amities()==Addresses{8});one.vendor(side,8,id);
            for(unsigned later=0;later<3;++later)one.wait(9000000);
            CHECK(one.count(side,8,0x8c)==1&&one.equipment().empty()&&one.amities()==Addresses{8});
        }
        scan("Player");for(const auto us:{2000000,5000000})one.wait(us);
        CHECK(one.count(side,8,0x8c)==1&&one.equipment()==Addresses{8}&&one.amities().empty());
    }
}
// One name or HDMI input for two is one device that moved, unless either is an
// Amity or could be one.
static void no_amity_replaces_another(){
    for(const auto side:{F,B})for(const bool same_name:{false,true})for(const bool same_input:{false,true})for(const auto first:{maker,main_id,added_id})for(const auto second:{maker,main_id,added_id}){
        Alone one;const uint16_t other=same_input?0x2000:0x3000;
        one.input(side,8,0x2000);one.vendor(side,8,first);one.name(side,8,"den");
        one.input(side,11,other);one.name(side,11,same_name?"den":"loft");
        CHECK(one.report().devices.size()==2);
        one.vendor(side,11,second);
        const bool moved=first==maker&&second==maker&&(same_name||same_input);
        CHECK(one.report().devices.size()==(moved?1u:2u));
        // Nobody is asked again for what it told, which would never end.
        one.wire.sent.clear();for(unsigned n=0;n<9&&!moved;++n){one.wait(2000000);one.input(side,8,0x2000);one.input(side,11,other);}
        CHECK(one.wire.sent.empty()&&one.report().devices.size()==(moved?1u:2u));
    }
}
// Commands for a device go to it, not to an Amity that has its name.
static void device_with_the_name_of_an_amity(){
    for(const auto side:{F,B})for(const bool amity_first:{false,true})for(const auto id:{main_id,added_id}){
        Alone one;const uint8_t device=11,amity=8;
        const auto introduce=[&](uint8_t from,uint32_t vendor){one.input(side,from,static_cast<uint16_t>(from<<12));one.vendor(side,from,vendor);one.name(side,from,"den");};
        if(amity_first)introduce(amity,id);else introduce(device,maker);
        CHECK((one.hub.find_device("den",side)!=nullptr)==!amity_first);
        if(amity_first)introduce(device,maker);else introduce(amity,id);
        const auto* found=one.hub.find_device("den",side);CHECK(found&&found->address==device);
        CHECK(one.equipment()==Addresses{device}&&one.amities()==Addresses{amity});
        one.hub.vacant(side,device);one.hub.begin_discovery();introduce(amity,id);one.hub.finish_discovery();CHECK(!one.hub.find_device("den",side));
    }
}

// The current activity's source is at HDMI input 1, or was not found so far, or
// is at another adapter.
static void playing(Alone& one,bool found=true,uint8_t adapter=0){
    if(found){one.input(B,4,0x1000);one.vendor(B,4,maker);one.name(B,4,"Source");}
    m::OwnedIntent intent;intent.kind=m::OwnedIntentKind::context;intent.selected=true;intent.generation=1;intent.source=m::QualifiedDeviceName{{{},{},adapter,m::Side::back},"Source"};
    CHECK(one.hub.execute_owned(intent));intent.kind=m::OwnedIntentKind::source_input;intent.target=*intent.source;if(found)CHECK(one.hub.execute_owned(intent));
    one.wire.sent.clear();one.wire.stolen=0;
}
// Whoever puts itself on the display is judged once it is known what it is. An
// Amity never gets a Standby, however late its vendor ID is.
static void theft_waits_for_the_vendor_id(){
    for(const bool named:{false,true})for(const auto says:device_says){
        Alone one;playing(one);
        one.active(B,8,0x2000);if(named)one.name(B,8,"Player");
        CHECK(!one.count(B,8,0x36)&&!one.wire.stolen);
        settle(one,B,8,says);CHECK(one.count(B,8,0x36)==1&&one.wire.stolen==1);
        for(unsigned n=0;n<3;++n)one.wait(9000000);
        one.vendor(B,8,added_id);one.vendor(B,8,maker);
        CHECK(one.count(B,8,0x36)==1&&one.wire.stolen==1); // Only once.
    }
    for(const auto id:{main_id,added_id}){
        Alone one;playing(one);one.active(B,14,0x2000);one.name(B,14,"Source");CHECK(!one.wire.stolen);
        // It has the source's name, but is not the source.
        one.vendor(B,14,id);CHECK(!one.count(B,14,0x36)&&one.wire.stolen==1);
        one.active(B,14,0x2000);CHECK(!one.count(B,14,0x36)&&one.wire.stolen==2);
    }
    // The activity's sound device is new here and announces itself before the
    // activity selects its input, or right after that. It is not turned off for
    // the first, also if it is known only later.
    for(const auto says:device_says)for(const bool known:{true,false})for(const bool before:{true,false}){
        Alone one;one.input(B,4,0x1000);one.vendor(B,4,maker);one.name(B,4,"Source");one.input(B,9,0x2000);one.name(B,9,"Speaker");if(known)settle(one,B,9,says);
        m::OwnedIntent intent;intent.kind=m::OwnedIntentKind::context;intent.selected=true;intent.generation=1;
        intent.source=m::QualifiedDeviceName{{{},{},0,m::Side::back},"Source"};intent.audio=m::QualifiedDeviceName{{{},{},0,m::Side::back},"Speaker"};CHECK(one.hub.execute_owned(intent));
        if(before){one.active(B,9,0x2000);one.wait(100000);}
        intent.kind=m::OwnedIntentKind::source_input;intent.target=*intent.source;CHECK(one.hub.execute_owned(intent));
        if(!before)one.active(B,9,0x2000);
        if(!known)settle(one,B,9,says);
        CHECK(one.count(B,9,0x36)==!before);
    }
    {   // The source itself wakes up and tells its name late.
        Alone one;playing(one,false);one.active(B,8,0x2000);one.name(B,8,"Source");one.vendor(B,8,maker);
        CHECK(!one.count(B,8,0x36)&&!one.wire.stolen);
    }
    // One of this Amity's own adapters is at the same address, on another wire or
    // since then. A device that told what it is gets asked again.
    for(const auto says:device_says){
        Alone one;playing(one);one.input(B,8,0x2000);settle(one,B,8,says);one.wire.own=0x2000;one.now+=2000000;one.hub.tick(one.now);one.wire.sent.clear();
        const unsigned told=says!=Says::nothing;
        one.active(B,8,0x2000);CHECK(one.count(B,8,0x8c)==1&&one.count(B,8,0x36)==told&&one.wire.stolen==told);
        one.vendor(B,8,main_id);one.active(B,8,0x2000);CHECK(one.count(B,8,0x36)==told&&one.wire.stolen==told);
    }
    {   // The input that one of them announces counts at once. The receiver on the way there is no thief.
        Alone one;playing(one,false,1);one.input(B,5,0x2000);one.vendor(B,5,maker);one.wire.own=0x2100;
        one.active(B,14,0x2100);one.active(B,5,0x2000);CHECK(!one.count(B,5,0x36)&&!one.wire.stolen);
    }
    {   // Two of them at once, and the source answers in between.
        Alone one;playing(one);one.active(B,8,0x2000);one.active(B,11,0x3000);one.active(B,4,0x1000);
        for(const uint8_t thief:{8,11}){one.vendor(B,thief,maker);CHECK(one.count(B,thief,0x36)==1);}
        CHECK(one.wire.stolen==2&&!one.count(B,4,0x36));
    }
    // The source comes back and gets its input again once it is known what it is,
    // also if it moved. An Amity with its name does not.
    for(const auto says:device_says)for(const uint16_t at:{0x1000,0x2000}){
        Alone one;playing(one);one.hub.vacant(B,4);one.input(B,4,at);one.name(B,4,"Source");CHECK(!one.count(B,15,0x86));
        settle(one,B,4,says);CHECK(one.count(B,15,0x86)==1&&one.wire.sent.back().data==(std::vector<uint8_t>{0x86,static_cast<uint8_t>(at>>8),0}));
    }
    for(const auto id:{main_id,added_id}){
        Alone one;playing(one);one.hub.vacant(B,4);one.input(B,4,0x2000);one.name(B,4,"Source");one.vendor(B,4,id);CHECK(!one.count(B,15,0x86));
    }
    {   // It is gone, and something else has its address.
        Alone one;playing(one);one.active(B,8,0x2000);one.hub.vacant(B,8);one.vendor(B,8,maker);CHECK(!one.count(B,8,0x36)&&!one.wire.stolen);
    }
}
// Another activity begins. Its source is here or at another Amity, or it has
// none and only this adapter's switch, or that and a source elsewhere.
enum class Begins {source_here,source_elsewhere,only_a_switch,elsewhere_and_a_switch,off};
static void selects_its_input(Alone& one){CHECK(one.hub.execute_owned(one.step));one.wire.sent.clear();}
static void begins(Alone& one,Begins what){
    m::OwnedIntent intent;intent.kind=m::OwnedIntentKind::context;intent.selected=what!=Begins::off;intent.generation=++one.generation;
    const m::QualifiedDeviceName here{{{},{},0,m::Side::back},"Source"},box{{{},{},0,m::Side::back},"Receiver"},elsewhere{{{},identity<m::OctopusId>('3'),0,m::Side::back},"Source"};
    if(what==Begins::source_here)intent.source=here;
    if(what==Begins::source_elsewhere||what==Begins::elsewhere_and_a_switch)intent.source=elsewhere;
    if(what==Begins::only_a_switch||what==Begins::elsewhere_and_a_switch){intent.switch_device=box;intent.input=5;}
    CHECK(one.hub.execute_owned(intent));one.wire.sent.clear();one.wire.stolen=0;
    one.step=intent;one.step.kind=intent.switch_device?m::OwnedIntentKind::switch_input:m::OwnedIntentKind::source_input;one.step.target=intent.switch_device?box:here;
    if(what==Begins::source_here||what==Begins::only_a_switch)selects_its_input(one);
}
static void passes(Alone& one,uint64_t us){one.now+=us;one.hub.tick(one.now);}
enum class Role {main,connected,lost};
static constexpr std::array<Role,3> roles{Role::main,Role::connected,Role::lost};
static void as(Alone& one,Role role){one.wire.decides=role==Role::main;one.wire.follows=role==Role::connected;}
// An added Amity that is off can hear another one's adapter before it hears of
// the activity. The main knows of every activity, so for it that is a source.
static void announced_while_off(){
    const auto all_off=[](const Alone& one){CHECK(one.count(F,15,0x36)==one.count(B,15,0x36));return one.count(B,15,0x36);};
    for(const auto says:device_says)for(const bool wakes:{false,true}){
        Alone one;as(one,Role::connected);
        // One that never introduced itself is asked, too.
        if(wakes)one.hear(B,8,0,{0x04});else one.active(B,8,0x2000);
        CHECK(!all_off(one)&&one.count(B,8,0x8c)==1);
        settle(one,B,8,says);CHECK(all_off(one)==1);
        for(unsigned n=0;n<3;++n)one.wait(9000000);
        one.vendor(B,8,added_id);one.vendor(B,8,maker);CHECK(all_off(one)==1);
    }
    for(const auto role:{Role::connected,Role::lost})for(const auto id:{main_id,added_id}){
        Alone one;as(one,role);one.active(B,14,0x2000);one.vendor(B,14,id);one.active(B,14,0x2000);CHECK(!all_off(one));
        one.active(F,8,0x2000);one.vendor(F,8,maker);CHECK(!all_off(one)); // The display's side is not its concern.
    }
    {Alone one;one.active(B,14,0x2000);CHECK(all_off(one)==1);one.vendor(B,14,added_id);CHECK(all_off(one)==1);}
    {   // One of this Amity's own adapters.
        Alone one;as(one,Role::connected);one.wire.own=0x2000;one.active(B,14,0x2000);for(unsigned n=0;n<3;++n)one.wait(9000000);one.active(B,14,0x2000);CHECK(!all_off(one));
    }
    // An activity begins before it is known. Its path was selected later.
    for(const auto id:{maker,main_id,added_id}){
        Alone one;as(one,Role::connected);one.input(B,4,0x1000);one.vendor(B,4,maker);one.name(B,4,"Source");
        one.active(B,8,0x2000);passes(one,100000);begins(one,Begins::source_here);one.vendor(B,8,id);
        CHECK(!all_off(one)&&one.count(B,8,0x36)==(id==maker)&&!one.wire.stolen);
    }
    // This adapter selects its input again, or another Amity asks for one.
    for(const auto id:{maker,main_id,added_id})for(const bool asks:{false,true}){
        Alone one;as(one,Role::connected);one.input(B,4,0x1000);one.vendor(B,4,maker);one.name(B,4,"Source");one.input(B,11,0x4000);one.vendor(B,11,main_id);
        begins(one,Begins::source_here);one.active(B,8,0x2000);passes(one,100000);
        if(asks)one.asks(B,11,0x3000);else selects_its_input(one);
        one.vendor(B,8,id);CHECK(one.count(B,8,0x36)==(id==maker)&&!one.wire.stolen);
    }
    // Or the activity ends. An Amity's adapter leaves nothing to turn off.
    for(const auto role:roles)for(const auto id:{maker,main_id,added_id}){
        Alone one;as(one,role);playing(one);one.active(B,8,0x2000);passes(one,100000);begins(one,Begins::off);one.vendor(B,8,id);CHECK(all_off(one)==(id==maker));
    }
}
// Another Amity asks for an input before its vendor ID is known. That counts from
// when it asked, unless something else was selected since.
static void request_before_the_vendor_id(){
    for(const auto role:roles)for(const auto id:{maker,main_id,added_id}){
        if(role==Role::main&&id==main_id)continue;
        const bool insists=id!=maker&&(role==Role::main||(role==Role::connected&&id==added_id));
        const auto taken_back=[&](uint16_t input,const std::function<void(Alone&)>& meanwhile){
            Alone one;as(one,role);playing(one);one.asks(B,14,input);CHECK(!one.wire.stolen&&one.count(B,14,0x8c)==1);
            passes(one,500000);one.wire.stolen=0;meanwhile(one);one.wire.stolen=0;one.vendor(B,14,id);CHECK(!one.count(B,15,0x36)&&!one.count(B,14,0x36));
            const bool taken=std::exchange(one.wire.stolen,0)==1;
            one.vendor(B,14,maker);one.vendor(B,14,id);CHECK(!one.wire.stolen);return taken; // Only once.
        };
        const auto nothing=[](Alone&){};
        CHECK(taken_back(0x2000,nothing)==insists);CHECK(taken_back(0x1100,nothing)==insists);CHECK(!taken_back(0x1000,nothing));
        CHECK(taken_back(0x2000,[](Alone& one){one.wait(1500000);one.wait(4000000);})==insists);
        // Another activity or a later request has the display.
        CHECK(!taken_back(0x2000,[](Alone& one){begins(one,Begins::source_here);}));
        CHECK(!taken_back(0x2000,[](Alone& one){begins(one,Begins::source_elsewhere);}));
        CHECK(!taken_back(0x2000,[](Alone& one){one.input(B,8,0x3000);one.vendor(B,8,maker);one.asks(B,8,0x3000);}));
        CHECK(!taken_back(0x2000,[](Alone& one){begins(one,Begins::off);}));
    }
    // An added Amity gives in the fourth time in a row, also if it learns late whom it is up against.
    Alone one;as(one,Role::connected);playing(one);one.asks(B,14,0x2000);one.vendor(B,14,added_id);CHECK(one.wire.stolen==1);
    for(unsigned n=0;n<5;++n)one.asks(B,14,0x2000);
    CHECK(one.wire.stolen==3);
    {   // What it asked for is this activity's. What it announces after that is not.
        Alone other;playing(other);other.asks(B,14,0x1000);passes(other,100000);other.active(B,14,0x2000);passes(other,100000);other.vendor(B,14,added_id);CHECK(other.wire.stolen==1);
    }
    // Another adapter of this Amity asks for the source, and is new here. It may
    // have no address to tell.
    for(const auto role:roles)for(const bool tells:{true,false}){
        Alone own;as(own,role);playing(own,false,1);own.wire.source=0x2000;if(tells)own.wire.own=0x1200;
        own.asks(B,14,0x2000);if(tells)own.input(B,14,0x1200);own.vendor(B,14,role==Role::main?main_id:added_id);own.asks(B,14,0x2000);CHECK(!own.wire.stolen);
    }
    {   // While another Amity has the source, its request tells where that is.
        Alone other;as(other,Role::connected);other.input(B,5,0x2000);other.vendor(B,5,maker);begins(other,Begins::source_elsewhere);
        other.asks(B,14,0x2100);passes(other,500000);other.vendor(B,14,added_id);other.active(B,5,0x2000);CHECK(!other.count(B,5,0x36)&&!other.wire.stolen);
    }
}
// The source that was asked for answers. It is off again if a device asked for
// it. If it was another Amity, only the main turns it off.
static void answer_before_the_vendor_id(){
    enum class Unknown {asker,source,both};
    for(const auto role:roles)for(const auto unknown:{Unknown::asker,Unknown::source,Unknown::both})for(const bool asker_first:{true,false})for(const auto id:{maker,main_id,added_id})for(const auto late:{100000,5900000}){
        if(role==Role::main&&id==main_id)continue;
        Alone one;as(one,role);playing(one);
        if(unknown!=Unknown::asker)passes(one,1000000);else{one.input(B,8,0x2000);one.vendor(B,8,maker);}
        if(unknown==Unknown::source){one.input(B,14,0x3000);one.vendor(B,14,id);}
        one.asks(B,14,0x2000);one.active(B,8,0x2000);
        const bool waits=unknown!=Unknown::asker||role!=Role::main;
        if(waits)CHECK(!one.count(B,8,0x36));
        if(late>2000000){one.wait(2000000);one.wait(static_cast<uint64_t>(late)-2000000);}else one.wait(static_cast<uint64_t>(late));
        if(waits)CHECK(!one.count(B,8,0x36));
        const auto tell=[&](bool asker){if(asker&&unknown!=Unknown::source)one.vendor(B,14,id);if(!asker&&unknown!=Unknown::asker)one.vendor(B,8,maker);};
        tell(asker_first);tell(!asker_first);
        CHECK(one.count(B,8,0x36)==(role==Role::main||id==maker)&&!one.count(B,14,0x36)&&one.wire.stolen>=1);
        // The next request does not judge it again. It is a thief like any other later.
        passes(one,100000);begins(one,Begins::source_here);one.asks(B,14,0x2000);CHECK(!one.count(B,8,0x36));passes(one,6000000);one.active(B,8,0x2000);CHECK(one.count(B,8,0x36)==1);
    }
    // An added Amity that is still off turns nothing off, or everything.
    for(const auto role:{Role::connected,Role::lost})for(const auto unknown:{Unknown::asker,Unknown::source,Unknown::both})for(const bool asker_first:{true,false})for(const auto id:{maker,main_id,added_id})for(const auto late:{100000,5900000}){
        Alone one;as(one,role);passes(one,1000000);
        if(unknown==Unknown::asker){one.input(B,8,0x2000);one.vendor(B,8,maker);}
        if(unknown==Unknown::source){one.input(B,14,0x3000);one.vendor(B,14,id);}
        one.asks(B,14,0x2000);one.active(B,8,0x2000);
        if(late>2000000){one.wait(2000000);one.wait(static_cast<uint64_t>(late)-2000000);}else one.wait(static_cast<uint64_t>(late));
        CHECK(!one.count(B,15,0x36)&&!one.count(F,15,0x36));
        const auto tell=[&](bool asker){if(asker&&unknown!=Unknown::source)one.vendor(B,14,id);if(!asker&&unknown!=Unknown::asker)one.vendor(B,8,maker);};
        tell(asker_first);tell(!asker_first);
        CHECK(one.count(B,15,0x36)==(id==maker)&&one.count(F,15,0x36)==(id==maker)&&!one.wire.stolen);
    }
    for(const auto next:{Begins::off,Begins::source_here}){ // Off or an activity comes before it is known who asked.
        for(const auto id:{maker,main_id,added_id}){
            Alone one;as(one,Role::connected);one.input(B,4,0x1000);one.vendor(B,4,maker);one.name(B,4,"Source");one.input(B,8,0x2000);one.vendor(B,8,maker);
            one.asks(B,14,0x2000);one.active(B,8,0x2000);passes(one,100000);begins(one,next);one.vendor(B,14,id);
            CHECK(one.count(B,15,0x36)==(id==maker&&next==Begins::off)&&one.count(B,8,0x36)==(id==maker&&next!=Begins::off)&&!one.wire.stolen);
        }
    }
    {   // One from before Off is over, whoever sent it. Nothing has to wait.
        Alone one;as(one,Role::connected);one.input(B,8,0x2000);one.vendor(B,8,maker);one.asks(B,14,0x2000);passes(one,100000);begins(one,Begins::off);one.active(B,8,0x2000);
        CHECK(one.count(B,15,0x36)==1&&one.count(F,15,0x36)==1);one.vendor(B,14,maker);CHECK(one.count(B,15,0x36)==1);
    }
    const auto waiting=[](Alone& one){as(one,Role::connected);playing(one);one.input(B,8,0x2000);one.vendor(B,8,maker);one.asks(B,14,0x2000);one.active(B,8,0x2000);CHECK(!one.count(B,8,0x36)&&!one.wire.stolen);};
    {Alone one;waiting(one);one.hub.vacant(B,14);CHECK(one.count(B,8,0x36)==1&&one.wire.stolen==1);one.vendor(B,14,maker);CHECK(one.count(B,8,0x36)==1&&one.wire.stolen==1);} // Whoever asked is gone.
    {Alone one;waiting(one);one.hub.vacant(B,8);one.vendor(B,14,maker);one.vendor(B,8,maker);CHECK(!one.count(B,8,0x36)&&!one.wire.stolen);} // The source is, and something else has its address.
    {Alone one;waiting(one);passes(one,100000);begins(one,Begins::off);one.vendor(B,14,main_id);CHECK(!one.count(B,15,0x36)&&!one.count(F,15,0x36));} // It can be the next activity's.
    {   // Nobody can find out what is at the address that several can have.
        Alone one;as(one,Role::connected);playing(one);one.input(B,8,0x2000);one.vendor(B,8,maker);one.asks(B,15,0x2000);one.active(B,8,0x2000);CHECK(one.count(B,8,0x36)==1&&one.wire.stolen==1);
    }
    {   // A display answers a selection, also if it takes longer until it is known what it is.
        Alone one;playing(one);one.hub.set_addresses(4,14,0x1000);one.active(B,0,0);one.wait(2000000);one.wait(4000000);one.vendor(B,0,maker);CHECK(!one.count(B,0,0x36)&&!one.wire.stolen);
        one.active(B,0,0);CHECK(one.count(B,0,0x36)==1&&one.wire.stolen==1);
    }
}
// Another Amity selects its source, and this adapter tells the switch its input
// for the activity before. It asks for that source again once it knows that it
// was an Amity.
static void switch_told_before_the_vendor_id(){
    enum class Heard {before_the_switch,before_the_activity,after_both};
    for(const auto role:roles)for(const auto heard:{Heard::before_the_switch,Heard::before_the_activity,Heard::after_both})for(const bool announces:{false,true})for(const auto id:{maker,main_id,added_id})for(const bool close:{true,false})for(const auto late:{100000,3000000}){
        Alone one;as(one,role);one.input(B,5,0x1000);one.vendor(B,5,maker);one.name(B,5,"Receiver");begins(one,Begins::only_a_switch);passes(one,5000000);
        const auto selects=[&]{if(announces)one.active(B,14,0x2000);else one.asks(B,14,0x2000);};
        const auto apart=[&]{passes(one,close?400000:1100000);};
        if(heard==Heard::before_the_switch){selects();apart();}
        begins(one,Begins::only_a_switch);
        if(heard==Heard::before_the_activity){apart();selects();}
        if(heard!=Heard::after_both&&!close)passes(one,1000);
        passes(one,100000);begins(one,Begins::source_elsewhere);
        if(heard==Heard::after_both){apart();selects();}
        one.wire.sent.clear();passes(one,static_cast<uint64_t>(late));CHECK(!one.count(B,15,0x86));
        one.vendor(B,14,id);
        const bool again=id!=maker&&close;
        CHECK(one.count(B,15,0x86)==again);if(again)CHECK(std::any_of(one.wire.sent.begin(),one.wire.sent.end(),[](const auto& sent){return sent.data==std::vector<uint8_t>{0x86,0x20,0};}));
        if(again){selects();CHECK(one.count(B,15,0x86)==1);} // Once is enough.
    }
    {   // The current activity's own switch belongs to its path.
        Alone one;one.input(B,5,0x1000);one.vendor(B,5,maker);one.name(B,5,"Receiver");begins(one,Begins::elsewhere_and_a_switch);passes(one,5000000);
        one.asks(B,14,0x2000);passes(one,100000);selects_its_input(one);passes(one,100000);one.vendor(B,14,added_id);CHECK(!one.count(B,15,0x86));
    }
    for(const bool announces_first:{true,false}){ // The last input counts.
        Alone one;one.input(B,5,0x1000);one.vendor(B,5,maker);one.name(B,5,"Receiver");begins(one,Begins::only_a_switch);passes(one,5000000);
        for(unsigned n=0;n<2;++n){if(announces_first==(n==0))one.active(B,14,0x3000);else one.asks(B,14,0x2000);passes(one,100000);}
        begins(one,Begins::only_a_switch);passes(one,100000);begins(one,Begins::source_elsewhere);one.vendor(B,14,added_id);
        CHECK(one.count(B,15,0x86)==1&&one.wire.sent.back().data==(std::vector<uint8_t>{0x86,static_cast<uint8_t>(announces_first?0x20:0x30),0}));
    }
}
// A default address gives way to a device that has it or knows better, and
// comes back when the device is gone. Another Amity's is no reason for either.
static void address_waits_for_the_vendor_id(){
    for(const auto says:device_says){
        Alone one;const auto address=[&]{return one.hub.front_physical_address();};
        one.input(F,8,0x1000);one.name(F,8,"Player");CHECK(address()==0x1000);
        settle(one,F,8,says);CHECK(address()==0xffff&&one.count(F,15,0x84)==0);
        one.hub.vacant(F,8);one.input(F,8,0x1000);CHECK(address()==0xffff); // Whoever is there now.
        one.vendor(F,8,added_id);CHECK(address()==0x1000&&one.count(F,15,0x84)==1);
    }
    for(const auto says:device_says){
        Alone one;const auto address=[&]{return one.hub.front_physical_address();};
        one.input(B,5,0x2000);one.name(B,5,"Receiver");CHECK(address()==0x1000);
        settle(one,B,5,says);CHECK(address()==0x2000&&one.count(F,15,0x84)==1);
    }
    // A player corrects its address and is then behind something at another one.
    for(const auto id:{main_id,maker}){
        Alone one;one.input(B,8,0x3100);one.vendor(B,8,maker);one.input(B,5,0x2000);one.input(B,8,0x2100);CHECK(one.hub.front_physical_address()==0x2100);
        one.vendor(B,5,id);CHECK(one.hub.front_physical_address()==(id==maker?0x2000:0x2100));
    }
    // The boot scan ends, or the settings are saved, before it is known what is
    // ahead of the player that told its address.
    for(const bool in_the_scan:{true,false})for(const bool saved:{false,true}){
        const auto told=[&](Alone& one){
            one.input(B,5,0x2000);one.input(B,8,0x2100);one.vendor(B,8,maker);if(in_the_scan)one.end_scan();
            CHECK(one.hub.front_physical_address()==0x2100);if(saved)CHECK(!one.hub.apply_default_front_physical_address(0x4000));one.wire.sent.clear();
        };
        for(const auto says:device_says){Alone one(!in_the_scan);told(one);settle(one,B,5,says);CHECK(one.hub.front_physical_address()==0x2000&&one.count(F,15,0x84)==1);}
        for(const auto id:{main_id,added_id}){Alone one(!in_the_scan);told(one);one.vendor(B,5,id);CHECK(one.hub.front_physical_address()==0x2100&&!one.count(F,15,0x84));}
        // Until then the player can correct what it told. Another one cannot.
        Alone one(!in_the_scan);told(one);one.input(B,11,0x3200);one.vendor(B,11,maker);CHECK(one.hub.front_physical_address()==0x2100);
        one.input(B,8,0x3100);CHECK(one.hub.front_physical_address()==0x3100);
    }
    {   // With nothing unknown ahead of it the address stays.
        Alone one(false);one.input(B,5,0x3000);one.input(B,8,0x2100);one.vendor(B,8,maker);one.end_scan();one.input(B,4,0x2000);one.vendor(B,4,maker);CHECK(one.hub.front_physical_address()==0x2100);
    }
    for(const auto id:{main_id,added_id})for(const auto side:{F,B}){
        Alone one;one.input(side,8,side==F?0x1000:0x2000);one.name(side,8,"den");one.wait(3000000);one.vendor(side,8,id);for(unsigned n=0;n<3;++n)one.wait(9000000);
        CHECK(one.hub.front_physical_address()==0x1000&&!one.count(F,15,0x84));
    }
    // The same in a scan. Amities count neither before nor after they are known.
    for(const bool first:{true,false})for(const auto id:{main_id,added_id,maker,0u}){
        Alone one(!first);if(!first)one.hub.begin_discovery();
        one.input(B,14,0x2000);if(id)one.vendor(B,14,id);one.input(B,8,0x3000);one.vendor(B,8,maker);one.end_scan();
        CHECK(one.hub.front_physical_address()==(id==maker?0x2000:0x3000));
    }
}

// The activity's player has the hostname of the Amity whose adapter is beside
// it on the receiver.
static void activity_with_such_a_device(){
    for(const unsigned seed:{1u,2u,3u}){
        step_us=25;std::vector<Line> wired(3);
        wired[0].gpios={1};wired[0].devices={{"TV",0,0,0}};
        wired[1].gpios={2,3};wired[1].devices={{"Receiver",5,0x1000,5},{"room-2",4,0x1100,4},{"Disc",11,0x1300,4}};
        wired[2].gpios={4};wired[2].devices={{"Console",4,0x1200,4}};
        for(auto& device:wired[1].devices)device.answers_route=device.type==4;
        Theater t(std::move(wired),seed);t.add_main({{1,2}});t.add_member({{3,4}});
        t.configure({{"Watch","tv","player","receiver","",0},{"Game","tv","console","receiver","",0}},{{"tv",t.main->name(0,m::Side::front,"TV")},{"receiver",t.main->name(0,m::Side::back,"Receiver")},
            {"player",t.main->name(0,m::Side::back,"room-2")},{"console",t.member->name(0,m::Side::back,"Console")}});
        t.boot();CHECK(name_at(t,3,5)=="room-2");auto &player=lines[1].device("room-2"),&disc=lines[1].device("Disc");
        const auto to_the_adapter=[&]{return std::count_if(passed.begin(),passed.end(),[](const Passed& sent){
            return sent.gpio==2&&sent.frame.destination()==address_of(3)&&(sent.frame.data[1]==0x36||sent.frame.data[1]==0x44||sent.frame.data[1]==0x04);});};
        for(unsigned n=0;n<2;++n){
            passed.clear();t.select(1);CHECK(!player.on&&lines[1].route==0x1200);t.select(0);
            CHECK(player.on&&lines[1].route==0x1100&&lines[0].route==0x1000&&!to_the_adapter());
            latest_task=t.main->task;CHECK(t.main->hub.press_key(4,true));t.run_ms(300);latest_task=t.main->task;t.main->hub.release_key(4);t.run_ms(500);
            CHECK(std::any_of(passed.begin(),passed.end(),[&](const Passed& sent){return sent.gpio==2&&sent.frame.destination()==player.address&&sent.frame.data[1]==0x44;})&&!to_the_adapter());
            disc.on=true;say(disc,active_source(disc.address,disc.physical));t.run_ms(3000);
            CHECK(!disc.on&&player.on&&lines[1].route==0x1100&&!to_the_adapter());
        }
        t.scan();const auto generation=t.main->hub.snapshot().discovery_generation;t.select(-1);CHECK(!player.on);t.select(0);CHECK(player.on&&t.main->hub.snapshot().discovery_generation==generation);
    }
}
// What another Amity reports from its own wires follows the same rule.
static void reported_by_another_amity(){
    lines.clear();fixture_time=last_low=1000000;starting_board=0;amity::HubService hub;const auto me=identity<m::OctopusId>('2'),other=identity<m::OctopusId>('3');
    hub.set_system_identity(group,me);hub.set_boot_identity(identity<m::BootId>('4'));
    cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,{},-1,-1};
    for(uint8_t slot=0;slot<amity::max_tentacles;++slot){profile.ports[2u*slot]={slot,cec::Side::Front,-1};profile.ports[2u*slot+1u]={slot,cec::Side::Back,-1};}
    CHECK(fixture_start(hub,profile)==ESP_OK);auto* task=latest_task;
    std::vector<amity::Activity> activities{{"Watch","","player","","",0}};activities[0].activity_id=fixture_local::id<m::ActivityId>(100);
    CHECK(hub.configure_scoped(activities,{{"player",{{group,other,0,m::Side::back},"den"}}},[](const m::OwnedIntent&){return true;},me,1,{},1,{me,other})==ESP_OK);
    const auto known=[&](std::vector<std::pair<uint8_t,uint32_t>> devices){
        m::OwnedAdapterSnapshot report;report.owner=other;report.boot=identity<m::BootId>('5');report.ready=true;report.front_address=4;report.back_address=0;
        for(const auto& [address,vendor]:devices)report.devices.push_back({m::Side::back,"den",address,4,0x1000,vendor,true});
        CHECK(hub.update_owned_snapshot(report));for(unsigned i=0;i<4;++i){fixture_time+=10000;latest_task=task;run_idle(1);}
        const auto found=hub.snapshot().devices;CHECK(found.size()<=1);return found.empty()?-1:static_cast<int>(found[0].address);
    };
    CHECK(known({{14,added_id}})==-1);CHECK(known({{14,added_id},{4,maker}})==4);CHECK(known({{4,maker},{14,main_id}})==4);CHECK(known({{14,main_id}})==-1);
    fixture_tick=100000;
}

int main(int argc,char** argv){
    return amity_test::run(argc,argv,{{"its-hostname",its_hostname},{"every-adapter-has-it",every_adapter_has_it},{"renamed-while-running",renamed_while_running},
        {"becomes-the-main",a_member_becomes_the_main},{"display-falls-quiet",display_falls_quiet},{"asked-before-the-name",asked_before_the_name},{"not-known-yet",not_known_yet},
        {"asked-by-the-scan",asked_by_the_scan},{"silent-in-a-scan",silent_in_a_scan},{"address-of-an-amity-that-left",address_of_an_amity_that_left},{"no-amity-replaces-another",no_amity_replaces_another},{"device-with-the-name-of-an-amity",device_with_the_name_of_an_amity},{"theft-waits-for-the-vendor-id",theft_waits_for_the_vendor_id},
        {"announced-while-off",announced_while_off},{"request-before-the-vendor-id",request_before_the_vendor_id},{"answer-before-the-vendor-id",answer_before_the_vendor_id},{"switch-told-before-the-vendor-id",switch_told_before_the_vendor_id},
        {"address-waits-for-the-vendor-id",address_waits_for_the_vendor_id},{"activity-with-such-a-device",activity_with_such_a_device},{"reported-by-another-amity",reported_by_another_amity}});
}
