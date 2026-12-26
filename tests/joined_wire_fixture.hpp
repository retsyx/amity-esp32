// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// HDMI-CEC lines that several adapters share. A TV or receiver joins its
// connectors into one line, so every adapter and device there hears the others
// and competes with them for it. The shipped hub, hub service and bit engine
// run unchanged on open-drain lines sampled every 25 us.
#define CEC_HUB_FIXTURE_OWN_BUS
#include "cec_hub_fixture.hpp"
#include "cec/engine.hpp"
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>

namespace joined {
inline std::mt19937 random_source;
inline int random(int low,int high){return low+static_cast<int>(random_source()%static_cast<unsigned>(high-low+1));}

// One CEC connection: the bit engine and the bus worker's FIFO in front of it.
struct Port {
    struct Work{cec::Frame frame;unsigned attempts;cec::ExecutionFence fence;cec::TxCompletion* completion;};
    int gpio=0,board=0;      // Connections of one board share its timer tick.
    cec::Engine engine;bool pulls_low=false;uint8_t address=15;
    std::deque<Work> queue;bool active=false,on_wire=false;Work work{};unsigned attempt=0,collisions=0;
    int64_t begun=0,service_at=-1;cec::TxResult result=cec::TxResult::Pending;
    std::deque<cec::Frame> received;
};
inline std::map<int,Port*> ports; // The Amities' connections by GPIO.
inline std::array<Port*,64> port_at{}; // The same ones, for every tick.
inline int starting_board=0;
// The bus worker begins frames submitted in one owner pass this far apart.
inline int submission_gap_us=25;
inline void completed(const Port&,const cec::Frame&,cec::TxResult);
// Until then a board's timer does not tick, and its pins stay as they are.
inline std::array<int64_t,5> timer_held_until{};
// Messages one of the Amities' connections misses.
inline bool (*missed)(int gpio,const cec::Frame&)=nullptr;

// Bus::Impl::service() without its queues' memory management.
inline void service(Port& p){
    for(;;){
        if(!p.active){if(p.queue.empty())return;p.work=p.queue.front();p.queue.pop_front();p.active=true;p.on_wire=false;p.attempt=p.collisions=0;}
        auto outcome=cec::TxResult::Pending;
        if(p.on_wire){if(p.result==cec::TxResult::Pending)return;outcome=p.result;p.on_wire=false;}
        const bool collided=outcome==cec::TxResult::ArbitrationLost;
        if(collided){--p.attempt;++p.collisions;}
        if(outcome!=cec::TxResult::Success&&outcome!=cec::TxResult::Cancelled&&p.collisions<15&&p.attempt<p.work.attempts){
            p.result=cec::TxResult::Pending;
            if(!cec::fence_current(p.work.fence))outcome=cec::TxResult::Cancelled;
            else if(p.engine.begin(p.work.frame,fixture_time,collided||p.attempt?cec::FreeTime::Retry:cec::FreeTime::NewFrame,p.work.fence)){++p.attempt;p.on_wire=true;return;}
            else outcome=cec::TxResult::LineError;
        }
        p.active=false;completed(p,p.work.frame,outcome);
        if(p.work.completion)p.work.completion->result.store(outcome,std::memory_order_release);
    }
}
inline bool submit(Port& p,const cec::Frame& frame,cec::ExecutionFence fence,cec::TxCompletion* completion,unsigned attempts){
    if(!frame.size||frame.size>16||!attempts||!cec::fence_current(fence)||p.queue.size()+p.active>=16)return false;
    if(completion)completion->result.store(cec::TxResult::Pending,std::memory_order_relaxed);
    p.queue.push_back({frame,attempts,fence,completion});
    if(p.service_at<0){
        auto last=fixture_time;for(const auto& [gpio,other]:ports)if(other->board==p.board)last=std::max(last,other->service_at);
        p.service_at=last+submission_gap_us;
    }
    return true;
}
}
namespace cec {
struct Bus::Impl:joined::Port{};
Bus::Bus():impl_(new Impl){}
static void disconnect(int gpio){joined::ports.erase(gpio);if(gpio>=0)joined::port_at.at(static_cast<size_t>(gpio))=nullptr;}
Bus::~Bus(){if(impl_)disconnect(impl_->gpio);}
esp_err_t Bus::start(int gpio){impl_->gpio=gpio;impl_->board=joined::starting_board;joined::ports[gpio]=joined::port_at.at(static_cast<size_t>(gpio))=impl_.get();return ESP_OK;}
void Bus::stop(){disconnect(impl_->gpio);impl_.reset(new Impl);}
void Bus::set_address(uint8_t address){impl_->address=address;impl_->engine.set_address(address);}
bool Bus::install_receive_policy(ReceivePolicy policy){impl_->address=policy.ack_address;return impl_->engine.install_receive_policy(policy);}
bool Bus::send_guarded(const Frame& frame,ExecutionFence fence,unsigned attempts){return joined::submit(*impl_,frame,fence,nullptr,attempts);}
bool Bus::send_async_guarded(const Frame& frame,ExecutionFence fence,TxCompletion& completion,unsigned attempts){return joined::submit(*impl_,frame,fence,&completion,attempts);}
bool Bus::receive(Frame& frame,uint32_t){if(impl_->received.empty())return false;frame=impl_->received.front();impl_->received.pop_front();return true;}
void Bus::log_fifo_full(const Frame&)const{}
Statistics Bus::statistics()const{return {};}
bool Bus::idle()const{return !impl_->engine.busy()&&!impl_->active&&impl_->queue.empty();}
}
namespace joined {
namespace m=amity::system;
template<class T> T identity(char digit){return *T::parse(std::string(32,digit));}
inline const auto group=identity<m::ConsortiumId>('1');

enum class VendorId {tells,refuses,ignores};
struct Device {
    std::string name;uint8_t address;uint16_t physical;uint8_t type;uint32_t vendor=0x10;
    bool on=false,answers_name=true,answers_address=true;
    VendorId answers_vendor=VendorId::tells; // When somebody asks for it.
    bool answers_route=false; // Wakes and announces itself when Set Stream Path selects it.
    unsigned speaks_after=0;  // A switch or display that announces itself after these.
    unsigned standbys=0,power_ons=0;
    std::shared_ptr<Port> port=std::make_shared<Port>();
};
struct Line {
    std::vector<int> gpios;std::vector<Device> devices;
    uint16_t route=0xffff;                // Input last selected by 82, 86 or 44 69.
    std::deque<cec::Frame> from_devices;  // Frames the devices still have to send.
    bool dead=false;                      // Held low: nothing here is powered.
    Device& device(const std::string& name){for(auto& d:devices)if(d.name==name)return d;assert(false&&"No such device");return devices.front();}
};
struct Passed {int64_t time;size_t line;int gpio;cec::Frame frame;}; // GPIO 0 is a device.
struct Reply {int64_t due;std::shared_ptr<Port> port;cec::Frame frame;};

inline std::vector<Line> lines;
inline std::vector<Passed> passed; // Every message that completed, in order.
inline std::vector<Reply> replies;
inline int64_t last_low=0;

inline Line& line_of(int gpio){for(auto& line:lines)for(const int pin:line.gpios)if(pin==gpio)return line;assert(false&&"GPIO is on no line");return lines.front();}
inline uint8_t address_of(int gpio){return ports.at(gpio)->address;}
inline cec::Frame frame(std::initializer_list<uint8_t> bytes){cec::Frame out;for(const auto byte:bytes)out.data[out.size++]=byte;return out;}
inline cec::Frame physical_report(const Device& d){return frame({static_cast<uint8_t>(d.address<<4|15),0x84,static_cast<uint8_t>(d.physical>>8),static_cast<uint8_t>(d.physical),d.type});}
inline cec::Frame active_source(uint8_t address,uint16_t physical){return frame({static_cast<uint8_t>(address<<4|15),0x82,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical)});}

enum {set_stream_path=1,input_command=2,active_source_heard=4,switched_on=8};
inline bool input_of_device(const Device& device,uint16_t physical){
    if(!device.physical)return physical!=0;
    uint16_t own=0xffff;while(!(device.physical&~static_cast<uint16_t>(own<<4)&own))own=static_cast<uint16_t>(own<<4);
    return physical!=device.physical&&(physical&own)==device.physical;
}
inline void attached(const Device& device){device.port->address=device.address;device.port->engine.set_address(device.address);}
inline void say(const Device& device,const cec::Frame& frame){replies.push_back({fixture_time+random(3000,40000),device.port,frame});}
inline void hear(Line& line,Device& device,const cec::Frame& heard){
    if(heard.size<2)return;
    const auto op=heard.data[1];
    if(op==0x36){device.on=false;++device.standbys;}
    if(op==0x04||(op==0x44&&heard.data[2]==0x6d)){
        if(!device.on&&(device.speaks_after&switched_on))say(device,active_source(device.address,device.physical));
        device.on=true;++device.power_ons;
    }
    if(op==0x44&&heard.data[2]==0x69)line.route=static_cast<uint16_t>(device.physical|heard.data[3]<<8);
    if(op==0x86&&device.answers_route&&heard.data[2]==device.physical>>8&&heard.data[3]==(device.physical&255)){device.on=true;say(device,active_source(device.address,device.physical));}
    const auto input=heard.size>=4?static_cast<uint16_t>(heard.data[2]<<8|heard.data[3]):device.physical;
    if((op==0x86&&(device.speaks_after&set_stream_path)&&input_of_device(device,input))||(op==0x44&&heard.data[2]==0x69&&(device.speaks_after&input_command))||
       (op==0x82&&(device.speaks_after&active_source_heard)&&input_of_device(device,input)))say(device,active_source(device.address,device.physical));
    if(heard.destination()==15)return;
    if(op==0x83&&device.answers_address)say(device,physical_report(device));
    if(op==0x46&&device.answers_name){auto reply=frame({static_cast<uint8_t>(device.address<<4|heard.source()),0x47});for(const char c:device.name)reply.data[reply.size++]=static_cast<uint8_t>(c);say(device,reply);}
    if(op==0x8c&&device.answers_vendor==VendorId::refuses)say(device,frame({static_cast<uint8_t>(device.address<<4|heard.source()),0x00,0x8c,0}));
    if(op==0x8c&&device.answers_vendor==VendorId::tells)say(device,frame({static_cast<uint8_t>(device.address<<4|15),0x87,static_cast<uint8_t>(device.vendor>>16),static_cast<uint8_t>(device.vendor>>8),static_cast<uint8_t>(device.vendor)}));
}
inline void completed(const Port& port,const cec::Frame& sent,cec::TxResult result){
    if(result!=cec::TxResult::Success||sent.size<2)return;
    for(auto& line:lines){
        const bool here=std::any_of(line.gpios.begin(),line.gpios.end(),[&](int gpio){return gpio==port.gpio;})||
            std::any_of(line.devices.begin(),line.devices.end(),[&](const Device& d){return d.port.get()==&port;});
        if(!here)continue;
        passed.push_back({fixture_time,static_cast<size_t>(&line-lines.data()),port.gpio,sent});
        // Such a switch stays on the input it was told.
        const bool own=sent.data[1]==0x82&&std::any_of(line.devices.begin(),line.devices.end(),[&](const Device& d){return d.port.get()==&port&&d.speaks_after;});
        if(!own&&(sent.data[1]==0x82||sent.data[1]==0x86))line.route=static_cast<uint16_t>(sent.data[2]<<8|sent.data[3]);
    }
}
// A board's timer ticks every 50 us, and each board has its own phase. Every
// engine of a board samples its line before any of them changes its output.
// 25 us steps keep two boards apart; 10 us steps keep five apart.
inline int step_us=25;
inline void tick(){
    fixture_time+=step_us;const int board=static_cast<int>(fixture_time/step_us%(50/step_us));
    for(size_t i=0;i<replies.size();)if(replies[i].due<=fixture_time){auto& port=*replies[i].port;port.queue.push_back({replies[i].frame,4,{},nullptr});if(port.service_at<0)port.service_at=fixture_time;replies.erase(replies.begin()+static_cast<long>(i));}else ++i;
    static std::array<std::pair<Port*,bool>,64> outputs;size_t output_count=0;
    const auto run=[&](Port& port,bool low,Line* line,Device* device){
        if(port.service_at>=0&&port.service_at<=fixture_time){port.service_at=-1;service(port);}
        if(port.board!=board||(port.gpio&&fixture_time<timer_held_until[static_cast<size_t>(board)]))return;
        outputs.at(output_count++)={&port,port.engine.tick(static_cast<uint64_t>(fixture_time),!low)};
        cec::Frame heard;if(port.engine.take_received(heard)){if(device)hear(*line,*device,heard);else if(!(missed&&missed(port.gpio,heard))&&port.received.size()<32)port.received.push_back(heard);}
        if(const auto result=port.engine.take_result();result!=cec::TxResult::Pending){port.result=result;port.service_at=fixture_time+25;}
    };
    static std::array<Port*,64> wired;size_t wired_count=0;
    for(auto& line:lines){
        while(!line.dead&&!line.from_devices.empty()){for(const auto& d:line.devices)if(d.address==line.from_devices.front().source())say(d,line.from_devices.front());line.from_devices.pop_front();}
        bool low=line.dead;
        for(const auto& d:line.devices)low=low||d.port->pulls_low;
        const auto first=wired_count;
        for(const int gpio:line.gpios)if(auto* port=port_at[static_cast<size_t>(gpio)]){wired.at(wired_count++)=port;low=low||port->pulls_low;}
        if(low)last_low=fixture_time;
        for(size_t i=first;i<wired_count;++i)run(*wired[i],low,&line,nullptr);
        for(auto& d:line.devices)run(*d.port,low,&line,&d);
    }
    // An adapter with nothing attached never sees its line go high.
    for(auto& [gpio,port]:ports)if(const auto end=wired.begin()+wired_count;std::find(wired.begin(),end,port)==end)run(*port,true,nullptr,nullptr);
    for(size_t i=0;i<output_count;++i)outputs[i].first->pulls_low=outputs[i].second;
}
// No frame is on any line and none is about to start.
inline bool quiet(){
    const auto resting=[](const Port& p){return p.service_at<0&&!p.engine.busy()&&!p.pulls_low;};
    if(fixture_time-last_low<5000||!std::all_of(ports.begin(),ports.end(),[&](const auto& p){return resting(*p.second);}))return false;
    for(const auto& line:lines)if(line.dead||!line.from_devices.empty()||!std::all_of(line.devices.begin(),line.devices.end(),[&](const Device& d){return resting(*d.port);}))return false;
    return true;
}

// Hostnames of the main and the Amities added to it, as the user chose them.
inline std::function<std::string(unsigned)> hostname=[](unsigned number){return number==1?std::string("amity"):"room-"+std::to_string(number);};
struct Amity {
    amity::HubService hub;FakeTask* task=nullptr;m::OctopusId id;m::BootId boot;int64_t next_pass=0;
    std::vector<std::pair<int,int>> adapters;
    bool follows=false,reached=true; // Of the further ones: gets the activities, and is connected.
    // Each pair is one adapter's Display-side and Source-side GPIO.
    // The first is the main.
    Amity(m::OctopusId owner,m::BootId started,std::vector<std::pair<int,int>> wired,unsigned number):id(owner),boot(started),adapters(std::move(wired)){
        const bool main=number==1;starting_board=static_cast<int>(number-1)%(50/step_us);
        hub.set_system_identity(group,id);hub.set_boot_identity(boot);hub.set_osd_name([number]{return hostname(number);});if(!main)hub.set_coordinator_authority(false);
        cec::BoardProfile profile{cec::BoardProfileId::Development4Tentacle,1,amity::max_tentacles,{},-1,-1};
        for(uint8_t slot=0;slot<amity::max_tentacles;++slot){
            const auto pins=slot<adapters.size()?adapters[slot]:std::pair<int,int>{-1,-1};
            profile.ports[2u*slot]={slot,cec::Side::Front,pins.first};profile.ports[2u*slot+1u]={slot,cec::Side::Back,pins.second};
        }
        assert(fixture_start(hub,profile)==ESP_OK);task=latest_task;next_pass=fixture_time+random(0,9999);
    }
    m::QualifiedDeviceName name(uint8_t adapter,m::Side side,const char* osd)const{return {{group,id,adapter,side},osd};}
};

// One main Amity, optionally with one added Amity behind a delayed link. They
// can start in either order.
struct Theater {
    std::unique_ptr<Amity> main,member;
    std::vector<std::unique_ptr<Amity>> others; // More added Amities. Most only share the wires.
    int64_t link_delay_us=10000,others_delay_us=-1;bool linked=true; // The others' delay, if it is another one.
    template<class T> static void queue(std::deque<T>& items,T item){items.insert(std::find_if(items.begin(),items.end(),[&](const T& later){return later.due>item.due;}),std::move(item));}
    int64_t delay_of(const Amity* other)const{return other&&others_delay_us>=0?others_delay_us:link_delay_us;}
    m::LinkId link=identity<m::LinkId>('6');uint64_t revision=1;
    const m::OctopusId main_id=identity<m::OctopusId>('2'),member_id=identity<m::OctopusId>('3');
    m::BootId main_boot=identity<m::BootId>('4');const m::BootId member_boot=identity<m::BootId>('5');
    struct Delivery{int64_t due;m::OwnedIntent intent;};std::deque<Delivery> deliveries;
    struct Report{int64_t due;m::OwnedAdapterSnapshot report;};std::deque<Report> reports;
    // The seed decides when devices reply and how the owners' passes align.
    explicit Theater(std::vector<Line> wiring,unsigned seed=1){
        random_source.seed(seed);fixture_time=last_low=1000000;fixture_tick=0;fixture_present=false;timer_held_until={};
        lines=std::move(wiring);passed.clear();replies.clear();
        for(auto& line:lines)for(size_t i=0;i<line.devices.size();++i){line.devices[i].port->board=static_cast<int>(i%2);attached(line.devices[i]);}
    }
    ~Theater(){main.reset();member.reset();others.clear();fixture_tick=100000;}
    void add_main(std::vector<std::pair<int,int>> adapters){
        main=std::make_unique<Amity>(main_id,main_boot,adapters,1);
        if(member)report_member();
    }
    void add_member(std::vector<std::pair<int,int>> adapters){
        member=std::make_unique<Amity>(member_id,member_boot,adapters,2);
        member->hub.set_owned_observer([this](const auto& report){if(linked&&main)reports.push_back({fixture_time+link_delay_us,report});});
        bind(*member);
    }
    Amity& add_other(std::vector<std::pair<int,int>> adapters,unsigned number,bool follows=false){
        const auto digit=static_cast<char>('a'+others.size());
        others.push_back(std::make_unique<Amity>(identity<m::OctopusId>(digit),identity<m::BootId>(digit),adapters,number));
        auto& other=*others.back();other.follows=follows;
        if(follows)other.hub.set_owned_observer([this,&other](const auto& report){if(other.reached&&main)queue(reports,{fixture_time+delay_of(&other),report});});
        bind(other);
        return other;
    }
    // The connection's task waits for the reply. The wires and the other Amities go on.
    void bind(Amity& amity){
        bool going_on=false;
        fixture_delay=[&]{
            if(std::exchange(going_on,true))return;
            const auto passes=std::exchange(idle_passes,-1),receives=std::exchange(worker_receives,-1);amity.next_pass=std::numeric_limits<int64_t>::max();
            run_ms(10);amity.next_pass=fixture_time+10000;idle_passes=passes;worker_receives=receives;latest_task=amity.task;going_on=false;
        };
        latest_task=amity.task;const auto passes=std::exchange(fixture_reply_passes,500); // It waits for five seconds.
        const auto bound=amity.hub.bind_owned_controller(main_id,revision,main_boot);
        fixture_delay={};fixture_reply_passes=passes;assert(bound==ESP_OK);
    }
    Amity* follower(m::OctopusId id){for(auto& other:others)if(other->follows&&other->id==id)return other.get();return nullptr;}
    void report_member(){for(const auto& report:member->hub.owned_snapshots())if(report.owner==member_id)reports.push_back({fixture_time+link_delay_us,report});}
    void step(int64_t until){
        auto next=until;
        for(const auto* amity:{main.get(),member.get()})if(amity)next=std::min(next,amity->next_pass);
        for(const auto& amity:others)next=std::min(next,amity->next_pass);
        if(!deliveries.empty())next=std::min(next,deliveries.front().due);
        if(!reports.empty())next=std::min(next,reports.front().due);
        for(const auto& reply:replies)next=std::min(next,reply.due);
        if(next>fixture_time+50&&quiet())fixture_time=next-next%step_us-step_us;
        tick();
        while(!deliveries.empty()&&deliveries.front().due<=fixture_time){
            const auto intent=deliveries.front().intent;deliveries.pop_front();
            auto* other=follower(intent.target.port.octopus_id);auto& to=other?*other:*member;
            const m::OwnedAuthorization auth{main_id,main_boot,to.boot,link,revision,0};
            latest_task=to.task;
            if(intent.kind==m::OwnedIntentKind::key_edges)assert(to.hub.submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0));
            else assert(to.hub.submit_owned(intent,auth,0));
        }
        while(!reports.empty()&&reports.front().due<=fixture_time){assert(main->hub.update_owned_snapshot(reports.front().report));reports.pop_front();}
        const auto pass=[](Amity* amity){if(amity&&amity->next_pass<=fixture_time){latest_task=amity->task;run_idle(1);amity->next_pass=fixture_time+10000;}};
        pass(main.get());pass(member.get());for(const auto& amity:others)pass(amity.get());
        if(main)latest_task=main->task;
    }
    void run_ms(int64_t ms){for(const auto until=fixture_time+ms*1000;fixture_time<until;)step(until);}
    void configure(std::vector<amity::Activity> activities,std::vector<m::ScopedSelector> selectors){
        for(size_t i=0;i<activities.size();++i)activities[i].activity_id=fixture_local::id<m::ActivityId>(100+i);
        apply(std::move(activities),std::move(selectors));
    }
    // Saved activities that already have their identities.
    void apply(std::vector<amity::Activity> activities,std::vector<m::ScopedSelector> selectors){
        latest_task=main->task;
        // Every activity goes to every Amity, whether or not it uses its equipment.
        std::vector<m::OctopusId> owners{main_id};if(member)owners.push_back(member_id);
        for(const auto& other:others)if(other->follows)owners.push_back(other->id);
        assert(main->hub.configure_scoped(std::move(activities),std::move(selectors),[this](const m::OwnedIntent& intent){
            const auto* other=follower(intent.target.port.octopus_id);
            if(other?!other->reached:!linked)return false;
            queue(deliveries,{fixture_time+delay_of(other),intent});return true;
        },main_id,revision,{},1,std::move(owners))==ESP_OK);
    }
    bool scanning()const{
        for(const auto* amity:{main.get(),member.get()})if(amity&&(amity->hub.snapshot().discovering||!amity->hub.snapshot().discovery_generation))return true;
        return false;
    }
    // Boot scans finish and every line falls quiet.
    void boot(){
        run_ms(1000);
        for(unsigned pass=0;pass<120;++pass){run_ms(500);if(!scanning()){run_ms(1000);return;}}
        assert(false&&"Boot scan did not finish");
    }
    void scan(){
        for(auto* amity:{main.get(),member.get()})if(amity){latest_task=amity->task;assert(amity->hub.discover());}
        latest_task=main->task;run_ms(100);boot();
    }
    // What both Amities' link tasks do when their connection is lost and when a
    // new one is ready. The member's observations of equipment go with the link.
    void lose_link(){
        linked=false;deliveries.clear();reports.clear();
        latest_task=member->task;assert(member->hub.fence_owned(main_id,link));
        latest_task=main->task;assert(main->hub.fence_owned(member_id,link));
        for(auto report:main->hub.owned_snapshots())if(report.owner==member_id){
            report.ready=report.discovering=false;report.devices.clear();assert(main->hub.update_owned_snapshot(std::move(report)));
        }
        run_ms(100);
    }
    void lose(Amity& other){
        other.reached=false;latest_task=other.task;assert(other.hub.fence_owned(main_id,link));
        latest_task=main->task;assert(main->hub.fence_owned(other.id,link));
        for(auto report:main->hub.owned_snapshots())if(report.owner==other.id){
            report.ready=report.discovering=false;report.devices.clear();assert(main->hub.update_owned_snapshot(std::move(report)));
        }
        run_ms(100);
    }
    void restore_link(){
        link=identity<m::LinkId>('7');linked=true;
        latest_task=member->task;assert(member->hub.bind_owned_controller(main_id,revision,main_boot)==ESP_OK);
        // The missed selection is offered again before the member's reports arrive.
        latest_task=main->task;assert(main->hub.refresh_owned_context(member_id,revision,{}));
        run_ms(500);report_member();run_ms(3000);
    }
    // The main boots again on the same connections, with a new boot identity
    // and nothing current. The link must be lost already.
    void restart_main(){
        const auto adapters=main->adapters;main.reset();main_boot=identity<m::BootId>('8');
        main=std::make_unique<Amity>(main_id,main_boot,adapters,1);latest_task=main->task;
    }
    // Select one activity (-1 for Off) and let it and its consequences finish.
    void select(int index){
        latest_task=main->task;passed.clear();assert(main->hub.request_activity(index)==ESP_OK);
        for(unsigned pass=0;pass<40;++pass){
            run_ms(500);
            if(main->hub.snapshot().current_activity==index&&!main->hub.activity_setup_in_progress()&&(!member||(deliveries.empty()&&!member->hub.activity_setup_in_progress()))){run_ms(1000);return;}
        }
        assert(false&&"Activity did not finish");
    }
};
inline unsigned count(int gpio,std::initializer_list<uint8_t> bytes,unsigned skip=1){
    return static_cast<unsigned>(std::count_if(passed.begin(),passed.end(),[&](const Passed& sent){
        return sent.gpio==gpio&&sent.frame.size==bytes.size()+skip&&std::equal(bytes.begin(),bytes.end(),sent.frame.data+skip);}));
}
inline void print(const char* label){
    std::printf("--- %s\n",label);
    for(const auto& sent:passed){std::printf("  %9.3f line %zu gpio %d:",static_cast<double>(sent.time)/1e6,sent.line,sent.gpio);for(unsigned i=0;i<sent.frame.size;++i)std::printf(" %02x",sent.frame.data[i]);std::printf("\n");}
}
}
