// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#include "cec_hub_fixture.hpp"
#include <utility>

using namespace amity;
namespace m=amity::system;
template<class T> T identity(char digit){return *T::parse(std::string(32,digit));}
static const auto group=identity<m::ConsortiumId>('1');
static const auto controller=identity<m::OctopusId>('2');
static const auto member=identity<m::OctopusId>('3');
static const auto controller_boot=identity<m::BootId>('4');
static const auto member_boot=identity<m::BootId>('5');
static const auto link=identity<m::LinkId>('6');
static m::QualifiedDeviceName name(m::OctopusId owner,m::Side side,const char* osd,uint8_t adapter=0){return {{group,owner,adapter,side},osd};}
static cec::Frame active(uint8_t address){return {{static_cast<uint8_t>((address<<4)|15),0x82,static_cast<uint8_t>(address==4?0x10:address==8?0x20:0x30),0},4};}
struct Wire:Transport {
    struct Item{BusSide side;uint8_t destination;std::vector<uint8_t> data;};
    std::vector<Item> sent;unsigned stolen=0;bool decides=true,follows=false;
    uint16_t selected=0xffff; // By another adapter, for the source.
    uint16_t reported=0xffff; // Where the main knows the other Amity's source.
    std::optional<m::EquipmentRole> heard;
    void path_stolen()override{++stolen;}
    bool knows_source_at(uint16_t physical)const override{return physical==selected;}
    uint16_t reported_at(const m::QualifiedDeviceName& equipment)const override{return equipment==name(controller,m::Side::back,"Other",1)?reported:0xffff;}
    bool hears(m::EquipmentRole role,BusSide side)const override{return role==heard&&side==BusSide::Back;}
    bool decides_activity()const override{return decides;}
    bool follows_main()const override{return follows;}
    bool send(BusSide side,uint8_t destination,const uint8_t* data,size_t size)override{sent.push_back({side,destination,{data,data+size}});return true;}
};
// Everything tells its vendor ID before its name.
static void identified(Hub& hub,BusSide side,uint8_t address,uint32_t vendor=0x10){
    hub.receive(side,{{static_cast<uint8_t>((address<<4)|15),0x87,static_cast<uint8_t>(vendor>>16),static_cast<uint8_t>(vendor>>8),static_cast<uint8_t>(vendor)},5});
}
static void device(Hub& hub,BusSide side,uint8_t address,const char* osd,uint32_t vendor=0x10){
    hub.discovered(side,address);
    cec::Frame pa{{static_cast<uint8_t>((address<<4)|15),0x84,static_cast<uint8_t>(address==4?0x10:address==8?0x20:0x30),0,4},5};hub.receive(side,pa);identified(hub,side,address,vendor);
    cec::Frame label;label.data[0]=static_cast<uint8_t>((address<<4)|(side==BusSide::Back?0:4));label.data[1]=0x47;label.size=2;
    while(*osd)label.data[label.size++]=static_cast<uint8_t>(*osd++);
    hub.receive(side,label);
}
// The thief goes to Standby, and its adapter leaves the rest to the steps that
// set up the activity's path.
static void one_standby(Wire& wire,uint8_t destination){
    assert(std::exchange(wire.stolen,0)==1&&wire.sent.size()==1&&wire.sent[0].side==BusSide::Back&&wire.sent[0].destination==destination&&wire.sent[0].data==std::vector<uint8_t>{0x36});
}
static void context_source_comparison(){
    Wire wire;Hub hub(wire);hub.set_addresses(4,0);
    device(hub,BusSide::Back,4,"Source");device(hub,BusSide::Back,8,"Other");
    device(hub,BusSide::Front,8,"Front Source");
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.selected=true;
    context.source=name(member,m::Side::back,"Source");assert(hub.execute_owned(context));wire.sent.clear();
    hub.receive(BusSide::Back,active(8));one_standby(wire,8);
    wire.sent.clear();hub.receive(BusSide::Back,active(4));assert(wire.sent.empty()&&!wire.stolen);

    // Equal OSD and logical address cannot make a source on another owner or
    // adapter match this wire's source.
    for(const auto& source:{name(controller,m::Side::back,"Source"),name(member,m::Side::back,"Source",1)}){
        context.source=source;assert(hub.execute_owned(context));wire.sent.clear();hub.receive(BusSide::Back,active(4));one_standby(wire,4);
        // Repair keeps the context selected: a repeated theft is repaired the same way.
        wire.sent.clear();hub.receive(BusSide::Back,active(4));one_standby(wire,4);
    }
    context.source=name(member,m::Side::front,"Front Source");assert(hub.execute_owned(context));
    wire.sent.clear();hub.receive(BusSide::Back,active(8));one_standby(wire,8);
    context.source=name(member,m::Side::back,"Source");assert(hub.execute_owned(context));
    wire.sent.clear();hub.receive(BusSide::Back,active(4));assert(wire.sent.empty());
    hub.receive(BusSide::Back,active(8));one_standby(wire,8);
    // Preserve the original configured-but-unresolved local-source no-op. The
    // activity itself looked the source up.
    context.source=name(member,m::Side::back,"Missing");assert(hub.execute_owned(context));hub.source_not_found();
    wire.sent.clear();hub.receive(BusSide::Back,active(4));assert(wire.sent.empty());
    context.source=name(member,m::Side::front,"Missing");assert(hub.execute_owned(context));hub.source_not_found();
    wire.sent.clear();hub.receive(BusSide::Back,active(8));assert(wire.sent.empty()&&!wire.stolen);
    // A real, short OSD name sharing the reserved prefix remains ordinary.
    device(hub,BusSide::Back,11,"@foreign:Foo");context.source=name(member,m::Side::back,"@foreign:Foo");assert(hub.execute_owned(context));
    wire.sent.clear();hub.receive(BusSide::Back,active(11));assert(wire.sent.empty()&&!wire.stolen);
    // Without a source every announcement is another's, wherever the display
    // and the switch are.
    context.source.reset();context.switch_device=name(member,m::Side::back,"Source");context.input=3;context.display=name(member,m::Side::front,"TV");assert(hub.execute_owned(context));
    wire.sent.clear();hub.receive(BusSide::Back,active(8));one_standby(wire,8);
    for(const auto& display:std::vector<std::optional<m::QualifiedDeviceName>>{std::nullopt,name(controller,m::Side::front,"TV"),name(member,m::Side::front,"TV",1)}){
        context.display=display;context.switch_device=name(member,m::Side::back,"Source");assert(hub.execute_owned(context));
        wire.sent.clear();hub.receive(BusSide::Back,active(8));one_standby(wire,8);
        context.switch_device=name(controller,m::Side::back,"Source");assert(hub.execute_owned(context));
        wire.sent.clear();hub.receive(BusSide::Back,active(8));one_standby(wire,8);
    }
    context.selected=false;assert(hub.execute_owned(context));wire.sent.clear();hub.receive(BusSide::Back,active(4));
    assert(!wire.stolen&&wire.sent.size()==2&&wire.sent[0].side==BusSide::Front&&wire.sent[1].side==BusSide::Back&&wire.sent[0].destination==15&&wire.sent[1].destination==15&&wire.sent[0].data==std::vector<uint8_t>{0x36}&&wire.sent[1].data==std::vector<uint8_t>{0x36});
}

// The activity's own lookup tells where the source is. At that input it needs
// no name, and any address will do. Elsewhere only its name identifies it.
static void source_input_comparison(){
    Wire wire;Hub hub(wire);hub.set_addresses(4,0);
    device(hub,BusSide::Back,4,"Source");device(hub,BusSide::Back,8,"Other");
    const auto at=[](uint8_t address,uint8_t input){return cec::Frame{{static_cast<uint8_t>(address<<4|15),0x82,input,0},4};};
    const auto quiet=[&](const cec::Frame& frame){wire.sent.clear();hub.receive(BusSide::Back,frame);
        assert(!wire.stolen&&std::none_of(wire.sent.begin(),wire.sent.end(),[](const auto& sent){return sent.data[0]==0x36;}));};
    const auto stolen=[&](const cec::Frame& frame){wire.sent.clear();hub.receive(BusSide::Back,frame);
        assert(std::exchange(wire.stolen,0)==1&&std::count_if(wire.sent.begin(),wire.sent.end(),[&](const auto& sent){return sent.destination==frame.source()&&sent.data[0]==0x36;})==1);};
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.selected=true;context.generation=1;
    context.source=name(member,m::Side::back,"Source");assert(hub.execute_owned(context));
    for(const uint8_t address:{3,9,11})identified(hub,BusSide::Back,address);
    // Not looked up yet: one without a name could be the source.
    quiet(at(9,0x30));stolen(at(8,0x20));
    auto route=context;route.kind=m::OwnedIntentKind::source_input;route.target=*context.source;assert(hub.execute_owned(route));
    stolen(at(9,0x30));stolen(at(8,0x20));quiet(at(4,0x10));
    // It woke up at another address. It has not told its name there, and the
    // message that wakes the display does not tell its input.
    quiet({{0xb0,0x04},2});quiet(at(11,0x10));stolen(at(9,0x30));
    device(hub,BusSide::Back,4,"Source");quiet(at(4,0x40)); // It moved, and follows with its name.
    stolen(at(8,0x10));quiet(at(9,0x40));
    // Another adapter has the source. The answer to its request is the source's
    // when the request was heard here too. An input of another display can have
    // the same address.
    context.source=name(member,m::Side::back,"Source",1);context.generation=2;assert(hub.execute_owned(context));wire.selected=0x5000;
    stolen(at(3,0x50));quiet({{0xef,0x86,0x50,0},4});quiet(at(3,0x50));stolen(at(8,0x20));
    quiet({{0xef,0x86,0x60,0},4});stolen(at(9,0x60));
    // This wire is known to be the source's as well. Once it has told its name
    // here, its input is known as on its own.
    wire.heard=m::EquipmentRole::source;device(hub,BusSide::Back,4,"Source");quiet(at(9,0x30));quiet(at(4,0x10));stolen(at(9,0x30));quiet(at(3,0x10));wire.heard.reset();
    // The next activity knows nothing about it any more.
    context.generation=3;assert(hub.execute_owned(context));stolen(at(3,0x50));
}

// A receiver or switch that the current activity goes through is no thief, but
// one of the same name on another wire is, and so is one beside the path.
static void what_the_activity_goes_through(){
    Wire wire;Hub hub(wire);hub.set_addresses(4,0);
    device(hub,BusSide::Back,14,"den",m::added_amity_vendor_id);device(hub,BusSide::Back,4,"Source");device(hub,BusSide::Back,5,"Receiver");
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.selected=true;
    const auto start=[&]{++context.generation;assert(hub.execute_owned(context));};
    enum class Answer{none,repair,standby};
    const auto answer=[&](uint16_t physical){wire.sent.clear();hub.receive(BusSide::Back,{{0x5f,0x82,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical)},4});
        const bool standby=std::any_of(wire.sent.begin(),wire.sent.end(),[](const auto& sent){return sent.data[0]==0x36;}),stolen=std::exchange(wire.stolen,0)==1;
        assert(stolen||!standby);return standby?Answer::standby:stolen?Answer::repair:Answer::none;};
    const auto thief=[&](uint16_t physical){return answer(physical)==Answer::standby;};
    const auto asks=[&](uint8_t from,uint16_t physical){hub.receive(BusSide::Back,{{static_cast<uint8_t>(from<<4|15),0x86,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical)},4});return std::exchange(wire.stolen,0)==1;};
    // The switch of an activity without a source, or only the sound.
    for(const auto kind:{m::EquipmentRole::switch_device,m::EquipmentRole::audio}){
        auto& role=kind==m::EquipmentRole::audio?context.audio:context.switch_device;
        role=name(member,m::Side::back,"Receiver");start();assert(answer(0x1000)==Answer::none);
        // A scan asks for its name again.
        device(hub,BusSide::Front,5,"Other");hub.begin_discovery(2);assert(answer(0x1000)==Answer::none);assert(thief(0x2000));
        // Another device at its place, or its name at another place or an Amity's.
        device(hub,BusSide::Back,5,"Other");assert(thief(0x1000));hub.finish_discovery();
        device(hub,BusSide::Back,5,"Receiver",m::added_amity_vendor_id);hub.begin_discovery(2);identified(hub,BusSide::Back,5);assert(thief(0x3000));hub.finish_discovery();
        device(hub,BusSide::Front,5,"Receiver");hub.begin_discovery(3);assert(thief(0x3000));hub.finish_discovery();
        device(hub,BusSide::Back,6,"Receiver");hub.begin_discovery(2);assert(thief(0x3000));hub.finish_discovery();device(hub,BusSide::Back,5,"Receiver");
        role=name(member,m::Side::front,"Receiver");start();assert(thief(0x1000));
        role=name(member,m::Side::front,"Receiver",1);start();assert(thief(0x1000));
        wire.heard=kind;assert(answer(0x1000)==Answer::none);wire.heard.reset();role.reset();
    }
    // Just switched on by the activity, it is not turned off again before an
    // input is selected on its wire. Another device is.
    device(hub,BusSide::Back,14,"den",m::added_amity_vendor_id);device(hub,BusSide::Back,4,"Source");device(hub,BusSide::Back,5,"Receiver");
    context.source=name(member,m::Side::back,"Source");
    for(const auto kind:{m::EquipmentRole::audio,m::EquipmentRole::display}){
        auto& role=kind==m::EquipmentRole::audio?context.audio:context.display;
        start();assert(thief(0x3000));
        role=name(member,m::Side::back,"Receiver");start();assert(answer(0x3000)==Answer::repair&&answer(0x3000)==Answer::repair);
        role=name(member,m::Side::front,"Receiver");start();assert(thief(0x3000));
        role=name(member,m::Side::front,"Receiver",1);start();assert(thief(0x3000));
        wire.heard=kind;assert(answer(0x3000)==Answer::repair);wire.heard.reset();role.reset();
    }
    // Once an input is selected, that is over for the sound device. A display can
    // announce itself at any time, for its own menu.
    for(const auto kind:{m::EquipmentRole::audio,m::EquipmentRole::display}){
        auto& role=kind==m::EquipmentRole::audio?context.audio:context.display;const bool display=kind==m::EquipmentRole::display;
        role=name(member,m::Side::back,"Receiver");start();auto route=context;route.kind=m::OwnedIntentKind::source_input;route.target=*context.source;assert(hub.execute_owned(route));
        for(unsigned n=0;n<2;++n)assert(answer(0x3000)==(display?Answer::repair:Answer::standby));
        role.reset();
    }
    // On the way to the source, wherever that is known from. The sound can come
    // from a device beside it.
    context.audio=name(member,m::Side::back,"Receiver");start();
    auto route=context;route.kind=m::OwnedIntentKind::source_input;route.target=*context.source;assert(hub.execute_owned(route));
    assert(thief(0x2000));
    hub.receive(BusSide::Back,{{0x4f,0x82,0x12,0x30},4});
    assert(answer(0x1000)==Answer::none&&answer(0x1200)==Answer::none&&thief(0x1100)&&thief(0x1210)&&thief(0x2000));
    // Another Amity still has the last activity.
    for(const uint16_t physical:{0x2100,0x1230,0x2100}){asks(14,physical);assert(answer(0x1000)==Answer::none&&thief(0x2000));}
    // Asked for again, the display answers again.
    hub.tick(10000000);assert(answer(0)!=Answer::none);asks(14,0x2100);assert(answer(0)!=Answer::none);asks(14,0x1230);assert(answer(0)==Answer::none);
    // Beside a switch, the sound device does not pass the picture on.
    context.source.reset();context.switch_device=name(member,m::Side::back,"Other");start();assert(answer(0x1000)==Answer::repair);
    context.switch_device.reset();context.audio.reset();
    // Another Amity has the source.
    context.source=name(controller,m::Side::back,"Source");start();assert(thief(0x1000)); // Known for the last activity only.
    asks(0,0x1100);assert(thief(0x1000)); // The display's user chose something else.
    asks(14,0x2100);asks(14,0x1100);assert(answer(0x1000)==Answer::none&&thief(0x1200)); // The last activity's comes first.
    device(hub,BusSide::Back,4,"Source");wire.heard=m::EquipmentRole::source;hub.receive(BusSide::Back,{{0x4f,0x82,0x12,0x30},4});
    asks(14,0x2100);assert(answer(0x1200)==Answer::none&&thief(0x2000));wire.heard.reset(); // The source told its input here.
    // Another adapter of this Amity has it, and has not told its name here yet.
    context.source=name(member,m::Side::back,"Source",1);start();asks(9,0x1100);assert(thief(0x1000));
    wire.selected=0x1100;asks(9,0x1100);assert(answer(0x1000)==Answer::none);
    // The activity's switch is on an input as well, whether this adapter told it
    // which or another one did. What is ahead of that passes the sound on.
    wire.selected=0xffff;context.audio=name(member,m::Side::back,"Receiver");context.input=5;
    const auto told=[&]{auto step=context;step.kind=m::OwnedIntentKind::switch_input;step.target=*context.switch_device;assert(hub.execute_owned(step));};
    const auto speaks=[&](uint8_t op){hub.receive(BusSide::Back,{{0x8f,op,0x23,0,5},static_cast<uint8_t>(op==0x84?5:4)});};
    device(hub,BusSide::Back,8,"Switch");speaks(0x84);context.switch_device=name(member,m::Side::back,"Switch");
    for(const bool here:{true,false}){
        context.source.reset();start();assert(answer(0x2000)==Answer::repair);
        wire.selected=0x1200;asks(9,0x1200); // Still for the last activity.
        if(here)told();else speaks(0x82);
        assert(answer(0x2000)==Answer::none&&thief(0x1000)&&thief(0x2400));
        for(const uint8_t adapter:{14,9}){wire.selected=adapter==9?0x1200:0xffff;asks(adapter,0x1200);assert(thief(0x1000));}
        wire.selected=0xffff;
        // A display answers it, for a while.
        hub.tick(20000000+!here*20000000);assert(answer(0)!=Answer::none);if(here)told();else speaks(0x82);assert(answer(0)==Answer::none);
        // Where the source is tells more.
        context.source=name(controller,m::Side::back,"Source");start();if(here)told();else speaks(0x82);assert(answer(0x2000)==Answer::none);
        asks(14,0x1200);assert(answer(0x1000)==Answer::none&&thief(0x2000));if(here)told();else speaks(0x82);assert(answer(0x1000)==Answer::none&&thief(0x2000));
    }
    // It has not told its place.
    device(hub,BusSide::Back,5,"Receiver");hub.receive(BusSide::Back,{{0x8f,0x84,0xff,0xff,5},5});context.source.reset();start();told();assert(answer(0x2000)!=Answer::none);
    context.audio.reset();
    // Without a source nobody selects an input like that.
    wire.selected=0xffff;context.source.reset();context.switch_device=name(member,m::Side::back,"Other");start();asks(14,0x1100);asks(9,0x1100);assert(thief(0x1000));
}

// Another Amity asks for a player that the current activity does not use, or
// announces an input of its own. Only the main takes the input back every time.
static void another_amity_disagrees(){
    enum class Role{main,connected,lost};
    for(const auto role:{Role::main,Role::connected,Role::lost})for(const bool added:{false,true}){
        if(role==Role::main&&!added)continue;
        Wire wire;Hub hub(wire);hub.set_addresses(4,0);wire.decides=role==Role::main;wire.follows=role==Role::connected;
        device(hub,BusSide::Back,4,"Source");device(hub,BusSide::Back,8,"Other");device(hub,BusSide::Back,9,"Third");device(hub,BusSide::Back,14,"den",added?m::added_amity_vendor_id:m::main_amity_vendor_id);
        m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.selected=true;context.source=name(member,m::Side::back,"Source");
        const auto start=[&]{++context.generation;assert(hub.execute_owned(context));auto route=context;route.kind=m::OwnedIntentKind::source_input;route.target=*context.source;assert(hub.execute_owned(route));};
        const auto taken_back=[&](const cec::Frame& frame){wire.sent.clear();hub.receive(BusSide::Back,frame);return std::exchange(wire.stolen,0)==1;};
        const unsigned times=role==Role::main?10:role==Role::connected&&added?3:0;
        // Taken back when it asks, and again when the player answers. The player
        // can be the source of the next activity, so only the main turns it off.
        // Both together are one disagreement, and another answer is the next.
        const auto asks=[&]{const bool taken=taken_back({{0xef,0x86,0x20,0},4});assert(wire.sent.empty());return taken;};
        const auto answers=[&]{const bool taken=taken_back(active(8));assert(wire.sent.size()==(role==Role::main));return taken;};
        const auto announces=[&]{const bool taken=taken_back(active(14));assert(wire.sent.empty());return taken;}; // An adapter gets no Standby.
        start();for(unsigned n=0;n<10;++n)assert(asks()==(n<times)&&answers()==(n<std::max(times,1u)));
        // Another source in between is a new theft. The rest is not forgotten.
        assert(taken_back(active(9)));for(unsigned n=0;n<10;++n)assert(asks()==(n<times)&&answers()==(n<times));
        assert(taken_back(active(9)));assert(asks()==(times>0));for(unsigned n=0;n<10;++n)assert(answers()==(n<times));
        // Who asked has the new activity soon. Later it is a thief like any other.
        hub.tick(4000000);assert(taken_back(active(8))==(role==Role::main));
        hub.tick(6000000);for(unsigned n=0;n<10;++n)assert(taken_back(active(8))&&wire.sent.size()==1);
        for(unsigned round=0;round<2;++round){start();for(unsigned n=0;n<10;++n)assert(announces()==(n<times));} // Each activity has its own disagreements.
    }
}

// Around a quick second choice the Amities have different activities for a
// moment, and what one has sent already reaches the shared line late.
static void news_of_a_choice_is_on_its_way(){
    Wire wire;Hub hub(wire);hub.set_addresses(4,0);hub.tick(10000000);
    for(const auto side:{BusSide::Front,BusSide::Back})device(hub,side,14,"den",m::added_amity_vendor_id);
    device(hub,BusSide::Back,4,"Source");device(hub,BusSide::Back,8,"Other");device(hub,BusSide::Back,9,"Third");device(hub,BusSide::Back,5,"Receiver");device(hub,BusSide::Front,5,"Receiver");
    using Data=std::vector<uint8_t>;
    m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};context.selected=true;
    const auto start=[&]{wire.sent.clear();++context.generation;assert(hub.execute_owned(context));};
    const auto step=[&](m::OwnedIntentKind kind,const m::QualifiedDeviceName& target){auto intent=context;intent.kind=kind;intent.target=target;assert(hub.execute_owned(intent));wire.sent.clear();};
    const auto hears=[&](BusSide side,uint8_t from,uint8_t op,uint16_t physical){wire.sent.clear();
        hub.receive(side,{{static_cast<uint8_t>(from<<4|15),op,static_cast<uint8_t>(physical>>8),static_cast<uint8_t>(physical)},4});return std::exchange(wire.stolen,0)==1;};
    const auto standbys=[&]{return std::count_if(wire.sent.begin(),wire.sent.end(),[](const auto& sent){return sent.data==Data{0x36};});};
    const auto asked_again=[&](BusSide side,Data path){return wire.sent.size()==1&&wire.sent[0].side==side&&wire.sent[0].destination==15&&wire.sent[0].data==path;};
    // The main takes the input back from a request for another one: before it
    // has selected its own, and after. What is ahead of its own is on the way.
    context.source=name(member,m::Side::back,"Source");start();assert(hears(BusSide::Back,14,0x86,0x1100));
    step(m::OwnedIntentKind::source_input,*context.source);
    assert(!hears(BusSide::Back,14,0x86,0x1000)&&hears(BusSide::Back,14,0x86,0x1100)&&hears(BusSide::Back,14,0x86,0x2000)&&wire.sent.empty());
    assert(!hears(BusSide::Back,8,0x86,0x2000)); // Not an Amity's.
    assert(!hears(BusSide::Front,14,0x86,0x2000)); // Nor is an input that the activity does not use.
    hears(BusSide::Back,4,0x82,0x1230);for(const uint16_t ahead:{0x1000,0x1200})assert(!hears(BusSide::Back,14,0x86,ahead));assert(hears(BusSide::Back,14,0x86,0x1100));
    context.source=name(controller,m::Side::back,"Source",1);start();assert(!hears(BusSide::Back,14,0x86,0x2000)); // The source's own Amity knows better.
    // Another adapter of this Amity asks for the activity's source, once at each start.
    for(const bool main:{true,false}){
        wire.decides=main;wire.follows=!main;context.source=name(member,m::Side::front,"Source",1);start();
        wire.selected=0x1100;assert(!hears(BusSide::Back,14,0x86,0x1100)&&hears(BusSide::Back,14,0x86,0x2000)&&!hears(BusSide::Back,14,0x86,0x1100));wire.selected=0xffff;
    }
    wire.decides=true;wire.follows=false;
    context.selected=false;context.source.reset();start();assert(!hears(BusSide::Back,14,0x86,0x2000));context.selected=true;
    // The display's own source, and the switch of an activity without one.
    context.display=name(member,m::Side::front,"TV");context.source=name(member,m::Side::front,"Receiver");hub.set_addresses(4,0,0x3100);start();
    assert(hears(BusSide::Front,14,0x86,0x3200)&&!hears(BusSide::Front,14,0x86,0x4000));
    // This adapter's own input stays the selected one, whatever is asked for.
    context.source=name(member,m::Side::back,"Source");start();assert(hub.announce_owned_input());
    for(unsigned n=0;n<2;++n)assert(hears(BusSide::Front,14,0x86,0x3200));
    assert(!hears(BusSide::Front,14,0x86,0x3100));
    // The switch is known through this adapter, and its source through the other one.
    context.source=name(member,m::Side::back,"Source",1);context.switch_device=name(member,m::Side::front,"Receiver");context.input=5;start();
    wire.selected=0x3200;assert(!hears(BusSide::Front,14,0x86,0x3200)&&hears(BusSide::Front,14,0x86,0x3300));wire.selected=0xffff;
    context.source.reset();context.display.reset();context.switch_device=name(member,m::Side::back,"Receiver");context.input=5;start();
    step(m::OwnedIntentKind::switch_input,*context.switch_device);assert(!hears(BusSide::Back,14,0x86,0x3000)&&hears(BusSide::Back,14,0x86,0x1100));

    // An added Amity turns off no source that was asked for just before it
    // heard of the activity. That can be the one of the activity after it.
    wire.decides=false;wire.follows=true;context.switch_device.reset();context.source=name(member,m::Side::back,"Source");device(hub,BusSide::Back,14,"amity",m::main_amity_vendor_id);device(hub,BusSide::Back,5,"Receiver");
    hub.tick(20000000);start();for(unsigned n=0;n<2;++n)assert(!hears(BusSide::Back,14,0x86,0x2000));start();step(m::OwnedIntentKind::source_input,*context.source);
    assert(hears(BusSide::Back,8,0x82,0x2000)&&standbys()==0);assert(hears(BusSide::Back,9,0x82,0x4000)&&standbys()==1);
    hub.tick(26000000);assert(hears(BusSide::Back,8,0x82,0x2000)&&standbys()==1);
    // What another device asked for is off again.
    hears(BusSide::Back,9,0x86,0x2000);assert(hears(BusSide::Back,8,0x82,0x2000)&&standbys()==1);
    // Nor does it turn everything off because an activity has begun elsewhere.
    context.selected=false;context.source.reset();start();
    hears(BusSide::Back,14,0x82,0x2000);assert(standbys()==0);hears(BusSide::Back,8,0x82,0x2000);assert(standbys()==2);
    wire.decides=true;hears(BusSide::Back,14,0x82,0x2000);assert(standbys()==2);wire.decides=false;context.selected=true;

    // Only the adapter that told the switch its input knows that this was after
    // another Amity had selected the next activity's source. It asks again. The
    // main knows if that was for an activity that is over by now.
    uint64_t now=30000000;
    enum class Heard{before_both,between,after};
    for(const auto heard:{Heard::before_both,Heard::between,Heard::after})for(const uint8_t op:{0x82,0x86})for(const auto side:{BusSide::Back,BusSide::Front})for(const bool late:{false,true})for(const uint16_t at:{0xffff,0x2000,0x2100,0x3000}){
        hub.tick(now+=10000000);const Data path{0x86,0x20,0};wire.reported=at;const bool outdated=at==0x3000;
        const auto elsewhere=[&]{context.switch_device.reset();context.source=name(controller,m::Side::back,"Other",1);start();};
        const auto selects=[&]{hears(side,14,op,0x2000);assert(heard==Heard::after||wire.sent.empty());};
        if(heard==Heard::before_both)selects();
        context.source.reset();context.switch_device=name(member,side==BusSide::Back?m::Side::back:m::Side::front,"Receiver");start();assert(wire.sent.empty());
        if(heard==Heard::between)selects();
        step(m::OwnedIntentKind::switch_input,*context.switch_device);
        hub.tick(now+=late?1000000:900000);
        elsewhere();if(heard==Heard::after)selects();
        assert(late||outdated?wire.sent.empty():asked_again(side,path));
        // Once is enough. The source's own input can still be selected.
        hears(side,14,op,0x2000);assert(wire.sent.empty());
        hears(side,14,op,0x3000);assert(late||!outdated?wire.sent.empty():asked_again(side,{0x86,0x30,0}));
    }
    wire.reported=0xffff;
    // Its own source needs no such request, nor does one that no Amity selected.
    hub.tick(now+=10000000);
    for(const bool here:{false,true}){
        context.source.reset();context.switch_device=name(member,m::Side::back,"Receiver");start();hears(BusSide::Back,here?14:8,0x86,0x2000);step(m::OwnedIntentKind::switch_input,*context.switch_device);
        context.switch_device.reset();context.source=here?name(member,m::Side::back,"Source"):name(controller,m::Side::back,"Other",1);start();assert(wire.sent.empty());
        hub.tick(now+=10000000);
    }
}

// An added Amity is still off when an activity begins elsewhere, and hears its
// source answer the request for its input before the news of the activity.
static void source_answers_before_the_news(){
    for(const bool follows:{true,false})for(const auto id:{m::main_amity_vendor_id,m::added_amity_vendor_id}){
        Wire wire;Hub hub(wire);hub.set_addresses(4,0);wire.decides=false;wire.follows=follows;uint64_t now=10000000;hub.tick(now);
        device(hub,BusSide::Back,14,"den",id);device(hub,BusSide::Back,8,"Other");device(hub,BusSide::Back,9,"Third");
        m::OwnedIntent context;context.kind=m::OwnedIntentKind::context;context.target.port={group,member,0,m::Side::front};
        const auto turned_off=[&]{hub.tick(now+=100000);++context.generation;assert(hub.execute_owned(context));};
        const auto asks=[&](uint8_t from){hub.receive(BusSide::Back,{{static_cast<uint8_t>(from<<4|15),0x86,0x20,0},4});};
        const auto all_off=[&](uint8_t from){wire.sent.clear();hub.receive(BusSide::Back,active(from));
            const auto count=std::count_if(wire.sent.begin(),wire.sent.end(),[](const auto& sent){return sent.destination==15&&sent.data[0]==0x36;});assert(!wire.stolen&&(!count||count==2));return count==2;};
        turned_off();assert(all_off(8)); // Nobody asked for it.
        asks(14);hub.tick(now+=4999999);for(unsigned n=0;n<2;++n)assert(!all_off(8));
        assert(all_off(9));hub.tick(++now);assert(all_off(8)); // Another source, and one that was asked for long ago.
        asks(14);asks(9);assert(all_off(8)); // Another device asked for it since.
        asks(14);assert(!all_off(8));turned_off();assert(all_off(8)); // That activity is over.
        asks(14);assert(!all_off(8));wire.decides=true;assert(all_off(8)); // The main knows of every activity.
    }
}

// The main offers a selection again when it learned more names of its source.
// The member takes them over. Nothing it has started is started again, and a
// held button stays held.
static void names_added_to_a_selection(){
    for(const bool waiting:{false,true}){
        fixture_present=true;fixture_tick=100000;fixture_async_autocomplete=true;
        HubService hub;hub.set_system_identity(group,member);hub.set_boot_identity(member_boot);hub.set_coordinator_authority(false);
        assert(fixture_start(hub,1,2)==ESP_OK&&hub.bind_owned_controller(controller,1,controller_boot)==ESP_OK);fixture_finish_discovery(hub);
        const m::OwnedAuthorization auth{controller,controller_boot,member_boot,link,1,0};
        const auto finish=[&]{for(unsigned pass=0;pass<64&&(!pass||hub.activity_setup_in_progress());++pass)run_idle(1);assert(!hub.activity_setup_in_progress());};
        const auto volume=[&](bool down,uint64_t generation){const std::array<m::KeyEdge,2> edge{{{0x41,down},{}}};return hub.submit_key_edges(edge,1,generation,link,0).code;};
        m::OwnedIntent activity;activity.kind=m::OwnedIntentKind::activity;activity.target.port={group,member,0,m::Side::front};activity.generation=1;activity.config_revision=1;activity.selected=true;
        activity.display=name(member,m::Side::front,"TV");activity.source=name(controller,m::Side::front,"Source",1);activity.audio=name(member,m::Side::back,"Source");
        assert(hub.submit_owned(activity,auth));finish();
        fixture_tick=0;fixture_async_autocomplete=false;fixture_sent.clear();
        assert(volume(true,1)==m::AdmissionCode::accepted);run_idle(1);
        const auto sent=[](int gpio,uint8_t opcode){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& tx){return tx.gpio==gpio&&tx.frame.size>1&&tx.frame.data[1]==opcode;});};
        assert(sent(2,0x44)==1);
        if(waiting){++activity.generation;assert(hub.submit_owned(activity,auth));run_idle(2);assert(hub.activity_setup_in_progress());} // Behind the button's release.
        const auto before=fixture_sent.size();const auto generation=hub.activity_generation();
        activity.aliases={{name(member,m::Side::back,"Source"),m::EquipmentRole::source}};
        assert(hub.submit_owned(activity,auth));run_idle(4);
        assert(fixture_sent.size()==before&&hub.activity_generation()==generation&&hub.activity_setup_in_progress()==waiting);
        fixture_complete_all();fixture_async_autocomplete=true;
        if(waiting)finish();
        else{assert(!sent(2,0x45));assert(volume(false,1)==m::AdmissionCode::accepted);run_idle(4);assert(sent(2,0x45)==1);}
        fixture_sent.clear();fixture_incoming.push_back({2,active(4)});run_idle(6);
        assert(!sent(2,0x36)&&!sent(1,0x82));
        fixture_incoming.push_back({2,{{0x8f,0x87,0,0,0x10},5}});fixture_incoming.push_back({2,active(8)});run_idle(6);
        // The member turns the thief off. The main has the activity repaired.
        assert(sent(2,0x36)==1&&!sent(1,0x82));
        const auto reports=hub.owned_snapshots();assert(reports.size()==1&&reports[0].thefts==1);
        fixture_tick=100000;
    }
}

static void distributed_source_comparison(){
    fixture_present=true;fixture_peer_address=[](int gpio)->uint8_t{return gpio==1||gpio==3?0:4;};
    HubService primary,other;
    primary.set_system_identity(group,controller);primary.set_boot_identity(controller_boot);assert(fixture_start(primary,1,2)==ESP_OK);auto* primary_task=latest_task;
    other.set_system_identity(group,member);other.set_boot_identity(member_boot);other.set_coordinator_authority(false);assert(fixture_start(other,3,4)==ESP_OK);auto* other_task=latest_task;
    assert(other.bind_owned_controller(controller,1,controller_boot)==ESP_OK);
    other.set_owned_observer([&](const auto& report){assert(primary.update_owned_snapshot(report));});
    latest_task=primary_task;
    assert(primary.configure_scoped({{"Main","tv-a","player-a","","",0},{"Member","tv-b","player-b","","",0}},
        {{"tv-a",name(controller,m::Side::front,"TV")},{"player-a",name(controller,m::Side::back,"Source")},{"tv-b",name(member,m::Side::front,"TV")},{"player-b",name(member,m::Side::back,"Source")}},
        [&](const m::OwnedIntent& intent){
            assert(intent.target.port.octopus_id==member);auto* previous=latest_task;latest_task=other_task;
            m::OwnedAuthorization auth{controller,controller_boot,member_boot,link,1,0};
            const auto result=(intent.kind==m::OwnedIntentKind::key_edges?other.submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):other.submit_owned(intent,auth));latest_task=previous;
            return result.code==m::AdmissionCode::accepted||result.code==m::AdmissionCode::pending||result.code==m::AdmissionCode::overloaded||result.code==m::AdmissionCode::unresolved;
        },controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(primary);latest_task=other_task;fixture_finish_discovery(other);latest_task=primary_task;run_idle(2);
    auto advance=[&](unsigned passes){
        for(unsigned pass=0;pass<passes;++pass)for(auto* task:{primary_task,other_task}){latest_task=task;run_idle(1);}
        latest_task=primary_task;
    };
    auto finish_activity=[&](int selected){
        for(unsigned pass=0;pass<64&&(primary.activity_setup_in_progress()||other.activity_setup_in_progress()||primary.snapshot().current_activity!=selected);++pass)advance(1);
        assert(primary.snapshot().current_activity==selected&&!primary.activity_setup_in_progress()&&!other.activity_setup_in_progress());
    };
    auto count=[](int gpio,uint8_t destination,uint8_t opcode){return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& sent){return sent.gpio==gpio&&sent.frame.destination()==destination&&sent.frame.size>=2&&sent.frame.data[1]==opcode;});};
    for(int selected:{0,1}){
        fixture_sent.clear();
        if(selected)fixture_async_autocomplete=false;
        assert(fixture_select(primary,selected));run_one_command();advance(2);
        if(selected){
            // The new owner progresses while the previous owner's Standby
            // is still physically pending. There is no cross-Amity CEC gate.
            assert(count(1,0,0x36)==1&&count(2,4,0x36)==0);
            assert(count(3,0,0x04)==1&&count(4,4,0x44)==0);
            assert(fixture_complete_next(cec::TxResult::Success,3));advance(2);
            assert(count(4,4,0x44)==1&&count(2,4,0x36)==0);
            assert(fixture_complete_next(cec::TxResult::Success,4));advance(2);
            assert(fixture_complete_next(cec::TxResult::Success,4));advance(2);
            assert(count(3,15,0x82)==1&&count(4,15,0x86)==0&&count(2,4,0x36)==0);
            assert(fixture_complete_next(cec::TxResult::Success,3));advance(2);
            assert(count(4,15,0x86)==1&&count(2,4,0x36)==0);
            assert(fixture_complete_next(cec::TxResult::Success,4));advance(2);
            assert(count(3,0,0x71)==1&&count(2,4,0x36)==0);
            assert(fixture_complete_next(cec::TxResult::Success,3));advance(2);
            assert(!other.activity_setup_in_progress()&&count(2,4,0x36)==0);
            assert(fixture_complete_next(cec::TxResult::Success,1));advance(2);
            assert(count(2,4,0x36)==1&&count(3,0,0x04)==1);
            fixture_complete_all();fixture_async_autocomplete=true;
        }
        finish_activity(selected);const auto generation=primary.activity_generation();
        const int thief_gpio=selected?2:4;const int source_gpio=selected?4:2;
        fixture_sent.clear();fixture_incoming.push_back({thief_gpio,active(4)});
        latest_task=selected?primary_task:other_task;run_idle(1);latest_task=primary_task;run_idle(1);
        // The main repairs the activity, whoever heard the theft. Nothing of the
        // other activity takes part in that.
        advance(32);
        assert(count(thief_gpio,4,0x36)==1&&count(source_gpio,15,0x86)==1&&count(thief_gpio,15,0x86)==0);
        assert(count(selected?1:3,15,0x82)==0&&count(selected?3:1,15,0x82)==1);
        assert(primary.snapshot().current_activity==selected&&primary.activity_generation()==generation);
        fixture_sent.clear();fixture_incoming.push_back({source_gpio,active(4)});
        latest_task=selected?other_task:primary_task;run_idle(1);latest_task=primary_task;run_idle(1);
        assert(count(source_gpio,4,0x36)==0&&count(source_gpio,15,0x86)==0);
    }
    fixture_sent.clear();assert(primary.standby());run_one_command();finish_activity(-1);
    assert(count(3,0,0x36)==1&&count(4,4,0x36)==1&&count(1,0,0x36)==0&&count(2,4,0x36)==0);
    fixture_sent.clear();fixture_incoming.push_back({2,active(4)});run_idle(1);
    assert(count(1,15,0x36)==1&&count(2,15,0x36)==1); // Existing global standby response.
    fixture_peer_address={};
}
static void three_owner_standby_cycles(){
    const auto third=identity<m::OctopusId>('7');
    const auto third_boot=identity<m::BootId>('8');
    const auto third_link=identity<m::LinkId>('9');
    fixture_present=true;fixture_peer_address=[](int gpio)->uint8_t{return gpio%2?0:4;};
    HubService primary,second,tertiary;
    primary.set_system_identity(group,controller);primary.set_boot_identity(controller_boot);assert(fixture_start(primary,1,2)==ESP_OK);auto* primary_task=latest_task;
    second.set_system_identity(group,member);second.set_boot_identity(member_boot);second.set_coordinator_authority(false);assert(fixture_start(second,3,4)==ESP_OK);auto* second_task=latest_task;assert(second.bind_owned_controller(controller,1,controller_boot)==ESP_OK);
    tertiary.set_system_identity(group,third);tertiary.set_boot_identity(third_boot);tertiary.set_coordinator_authority(false);assert(fixture_start(tertiary,5,6)==ESP_OK);auto* third_task=latest_task;assert(tertiary.bind_owned_controller(controller,1,controller_boot)==ESP_OK);
    for(auto* owner:{&second,&tertiary})owner->set_owned_observer([&](const auto& report){assert(primary.update_owned_snapshot(report));});
    latest_task=primary_task;
    // All three activities exist before the first cycle, just as on the bench.
    assert(primary.configure_scoped({{"Main","tv-a","player-a","avr-a","",0},{"Member2","tv-b","player-b","avr-b","",0},{"Member3","tv-c","player-c","avr-c","",0}},
       {{"tv-a",name(controller,m::Side::front,"TV")},{"player-a",name(controller,m::Side::back,"Source")},{"avr-a",name(controller,m::Side::back,"AVR")},
        {"tv-b",name(member,m::Side::front,"TV")},{"player-b",name(member,m::Side::back,"Source")},{"avr-b",name(member,m::Side::back,"AVR")},
        {"tv-c",name(third,m::Side::front,"TV")},{"player-c",name(third,m::Side::back,"Source")},{"avr-c",name(third,m::Side::back,"AVR")}},
       [&](const m::OwnedIntent& intent){
          const bool is_third=intent.target.port.octopus_id==third;assert(is_third||intent.target.port.octopus_id==member);
          auto* previous=latest_task;latest_task=is_third?third_task:second_task;
          m::OwnedAuthorization auth{controller,controller_boot,is_third?third_boot:member_boot,is_third?third_link:link,1,0};
          const auto result=(intent.kind==m::OwnedIntentKind::key_edges?(is_third?tertiary:second).submit_key_edges(intent.edges,intent.edge_count,intent.generation,link,0):(is_third?tertiary:second).submit_owned(intent,auth));latest_task=previous;
          return result.code==m::AdmissionCode::accepted||result.code==m::AdmissionCode::pending||result.code==m::AdmissionCode::overloaded||result.code==m::AdmissionCode::unresolved;
       },controller,1)==ESP_OK);
    run_one_command();fixture_finish_discovery(primary);
    latest_task=second_task;fixture_finish_discovery(second);
    latest_task=third_task;fixture_finish_discovery(tertiary);
    auto advance=[&](unsigned passes){
        for(unsigned i=0;i<passes;++i)for(auto* task:{primary_task,second_task,third_task}){latest_task=task;run_idle(1);}
        latest_task=primary_task;
    };
    auto finish_activity=[&](int selected){
        const auto pending=[&]{return primary.activity_setup_in_progress()||second.activity_setup_in_progress()||tertiary.activity_setup_in_progress();};
        for(unsigned pass=0;pass<96&&(pending()||primary.snapshot().current_activity!=selected);++pass)advance(1);
        assert(primary.snapshot().current_activity==selected&&!pending());
    };
    // Each isolated back bus has an AVR at 1.0.0.0 and its player at 1.1.0.0.
    for(int gpio:{2,4,6}){
        fixture_incoming.push_back({gpio,{{0x4f,0x84,0x11,0,4},5}});
        fixture_incoming.push_back({gpio,{{0x5f,0x84,0x10,0,5},5}});
        fixture_incoming.push_back({gpio,{{0x50,0x47,'A','V','R'},5}});
    }
    advance(4);assert(primary.snapshot().devices.size()==9);
    auto count=[](int gpio,uint8_t destination,uint8_t opcode){
        return std::count_if(fixture_sent.begin(),fixture_sent.end(),[&](const auto& sent){
            return sent.gpio==gpio&&sent.frame.destination()==destination&&sent.frame.size>=2&&sent.frame.data[1]==opcode;
        });
    };
    const cec::Frame player_active{{0x4f,0x82,0x11,0},4};
    for(int selected:{0,1,2}){
        fixture_sent.clear();assert(fixture_select(primary,selected));run_one_command();finish_activity(selected);
        assert(primary.snapshot().current_activity==selected);
        const auto generation=primary.activity_generation();
        for(int owner:{0,1,2}){
            const int front=1+2*owner,back=2+2*owner;
            assert(count(front,0,0x04)==(owner==selected));
            assert(count(back,4,0x44)==(owner==selected));
            assert(count(back,5,0x44)==(owner==selected));
            assert(count(back,15,0x86)==(owner==selected));
        }
        for(int thief:{0,1,2})if(thief!=selected){
            fixture_sent.clear();fixture_incoming.push_back({2+2*thief,player_active});advance(40);
            for(int owner:{0,1,2}){
                assert(count(2+2*owner,4,0x36)==(owner==thief));
                assert(count(2+2*owner,15,0x86)==(owner==selected));
                assert(count(1+2*owner,15,0x82)==(owner==selected));
            }
            assert(primary.snapshot().current_activity==selected&&primary.activity_generation()==generation);
        }
        fixture_sent.clear();fixture_incoming.push_back({2+2*selected,player_active});advance(2);
        for(int owner:{0,1,2})assert(count(2+2*owner,4,0x36)==0&&count(2+2*owner,15,0x86)==0);
        assert(primary.snapshot().current_activity==selected&&primary.activity_generation()==generation);
        assert(primary.snapshot().devices.size()==9);
        fixture_sent.clear();assert(primary.standby());run_one_command();finish_activity(-1);
        assert(primary.snapshot().current_activity==-1);
        for(int owner:{0,1,2}){
            assert(count(1+2*owner,0,0x36)==(owner==selected));
            assert(count(2+2*owner,4,0x36)==(owner==selected));
            assert(count(2+2*owner,5,0x36)==(owner==selected));
        }
    }
    fixture_peer_address={};
}
int main(){context_source_comparison();source_input_comparison();what_the_activity_goes_through();another_amity_disagrees();news_of_a_choice_is_on_its_way();source_answers_before_the_news();names_added_to_a_selection();distributed_source_comparison();three_owner_standby_cycles();std::puts("PASS assigned-source comparison: same-name/LA cross-owner/adapter/side suppression, no foreign route repair, local absence/fallback and original global standby");}
