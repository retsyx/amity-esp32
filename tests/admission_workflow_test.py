#!/usr/bin/env python3
"""Run actual discovery/admission runtime against deterministic task/radio seams."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
from legacy_fixtures.admission_workflow import PREFIX, RESET
from setup_timing_support import timing_support
from slice_support import AMITY_CONSORTIUM_SOURCES, function

ROOT = Path(__file__).resolve().parents[1]
SUITE = '\n' + RESET + r'''void run(){auto* arg=task_argument;task_argument=nullptr;invite_worker_work(arg);invitation_running=false;}
void select(){
    if(admission.view.phase!="found")return;
    assert(runtime_add_octopus(ident<model::MessageId>(99),"two","room")==ESP_ERR_INVALID_STATE);
    assert(runtime_add_octopus(ident<model::MessageId>(1),"absent","room")==ESP_ERR_INVALID_ARG);
    assert(runtime_add_octopus(ident<model::MessageId>(1),"two","Invalid Name")==ESP_ERR_INVALID_ARG);
    assert(runtime_add_octopus(ident<model::MessageId>(1),"two","main-amity")==ESP_ERR_INVALID_ARG);
    assert(runtime_add_octopus(ident<model::MessageId>(1),"two","room")==ESP_OK);
    assert(runtime_add_octopus(ident<model::MessageId>(1),"two","room")==ESP_ERR_INVALID_STATE);
}
void cancellation_waits_for_proposal_store(){
    reset();const auto scan=ident<model::MessageId>(1);assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;
    std::promise<void> entered,release,cancelling;auto released=release.get_future().share();
    during_save=[&]{entered.set_value();released.wait();};
    auto worker=std::async(std::launch::async,[]{run();});
    assert(entered.get_future().wait_for(2s)==std::future_status::ready);
    auto cancel=std::async(std::launch::async,[&]{cancelling.set_value();return runtime_cancel_admission(scan);});cancelling.get_future().wait();
    auto read=std::async(std::launch::async,[]{std::lock_guard<std::mutex> guard(lock);return !group.join_id&&admission.view.phase=="connecting";});
    assert(read.wait_for(2s)==std::future_status::ready&&read.get());
    assert(cancel.wait_for(50ms)==std::future_status::timeout);
    release.set_value();assert(cancel.get()==ESP_ERR_INVALID_STATE);worker.get();
    assert(group.join_id&&group.joining_id==ident<model::OctopusId>(3)&&!invitation_cancelled&&admission.view.phase=="finishing");
    std::cout<<"PASS actual Add cancellation waits for blocked proposal storage and cannot claim to cancel a durable enrollment; runtime readers remain responsive\n";
}
void proposal_record_lifetime(){
    reset();auto local=identity;Peer peer{ident<model::OctopusId>(3),"candidate-leaf",std::string(64,'c'),false};
    const auto bytes=proposal_json(ident<model::JoinId>(90),group.consortium,local,peer,2,"192.0.2.1","room");
    assert(!bytes.empty()&&certificates==0); // No repeat signature or global cache.
    local.der="changed-local";local.spki=std::string(64,'b');peer.der="changed-peer";peer.pin=std::string(64,'d');
    JoinProposal decoded;assert(decode_join_proposal(bytes,decoded));
    assert(decoded.coordinator_leaf=="controller-leaf"&&decoded.coordinator_pin==std::string(64,'a')&&decoded.candidate_leaf=="candidate-leaf"&&decoded.candidate_pin==std::string(64,'c'));
    peer.der="candidate-leaf";peer.pin.clear();
    assert(proposal_json(ident<model::JoinId>(90),group.consortium,identity,peer,2,"192.0.2.1","room").empty());
    peer.pin=identity.spki;assert(proposal_json(ident<model::JoinId>(90),group.consortium,identity,peer,2,"192.0.2.1","room").empty());
}
void roster_capacity(){
    reset();
    for(unsigned n=0;n<2;++n)group.peers.push_back({ident<model::OctopusId>(10+n),"existing-leaf",std::string(64,'e'+n),true});
    assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);
    during_wait=select;run();
    assert(group.peers.size()==3&&saves==1&&wifi_exports==1&&admission.view.phase=="finishing");
    group.join_id={};group.joining_id={};group.join_digest.clear();group.join_hostname.clear();group.join_revision=0;
    assert(runtime_scan_admission(ident<model::MessageId>(2))==ESP_ERR_INVALID_SIZE&&!invitation_running);
    assert(reservations==1&&saves==1&&wifi_exports==1); // A fourth Add never starts radio or transfers credentials.

    reset();assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);
    during_wait=[](){if(admission.view.phase=="found"){
        group.peers.resize(3);
        assert(runtime_add_octopus(ident<model::MessageId>(1),"two","room")==ESP_ERR_INVALID_STATE);
        assert(runtime_cancel_admission(ident<model::MessageId>(1))==ESP_OK);
    }};
    run();assert(!saves&&!wifi_exports&&!connections&&admission.view.phase=="cancelled");

    reset();assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);
    during_wait=select;during_connect=[](){group.peers.resize(3);};run();
    assert(!saves&&!wifi_exports&&group.peers.size()==3&&admission.view.phase=="failed");
    std::cout<<"PASS three secondary Amities admitted; fourth rejected before scan, submission and prepared membership storage\n";
}
void rename_name_reservation(){
    reset();invitation_running=true;admission.view.scan_id=ident<model::MessageId>(1);admission.view.phase="found";admission.deadline=1000;admission.view.candidates={{"two","Amity-654321"}};
    const auto owner=ident<model::OctopusId>(3);group.peers.push_back({owner,"leaf","pin",true});{std::lock_guard<std::mutex> persistence(persistence_lock);std::unique_lock<std::mutex> guard(lock);assert(remember_hostname(owner,"old-room",guard)==Error::none);}
    auto active=std::make_shared<Active>();active->peer=owner;active->ready=active->status.ready=true;active->status.hostname="live-room";links.push_back(active);
    assert(runtime_add_octopus(ident<model::MessageId>(1),"two","live-room")==ESP_ERR_INVALID_ARG); // Live authenticated name wins if its metadata storage failed.
    DeviceSettingsWrite rename;rename.expected_boot=ident<model::BootId>(7);rename.expected_hostname_revision=2;rename.hostname="room";
    settings_operations.push_back({owner,device_settings_write_json(rename),"admitted",500,rename.hostname});
    assert(runtime_add_octopus(ident<model::MessageId>(1),"two","room")==ESP_ERR_INVALID_ARG&&admission.view.phase=="found");
    assert(!connections&&!saves&&!wifi_exports&&!disconnects); // A rejected conflicting Add has no networking effect.
    clock_ms=500;assert(runtime_add_octopus(ident<model::MessageId>(1),"two","room")==ESP_OK&&admission.submitted);
    assert(settings_operations.front().stage=="unknown");
    std::cout<<"PASS Add preserves hostname uniqueness against current live names and admitted renames before any network or enrollment work\n";
}
// Only the LAN can finish an enrollment, so the new Amity joins the network
// before either side saves one.
void wifi_join_precedes_membership(){
    const auto scan=ident<model::MessageId>(1);
    reset();assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;
    during_wifi=[]{assert(saves==0&&!group.join_id&&group.peers.empty()&&hostnames.entries().empty());};run();
    assert(phases==std::vector<std::string>({"identify","wifi","prepare"})&&saves==1&&admission.view.phase=="finishing");
    // A refused password or a missing signal, a lost reply and a malformed one.
    for(unsigned failure=0;failure<3;++failure){
        reset();if(failure==0)wifi_reply="{\"phase\":\"networked\",\"ready\":false}";
        if(failure==1)fail_phase="wifi";
        if(failure==2)wifi_reply="{\"phase\":\"networked\"}";
        assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;run();
        assert(phases==std::vector<std::string>({"identify","wifi"})&&!saves&&!group.join_id&&group.peers.empty()&&hostnames.entries().empty());
        const auto failed=runtime_admission_status();assert(failed.phase=="failed"&&!failed.error.empty());
        assert((failed.error.find("could not join your Wi-Fi network")!=std::string::npos)==(failure==0));
        // The same Amity can be added at once.
        fail_phase.clear();wifi_reply="{\"phase\":\"networked\",\"ready\":true}";phases.clear();discoveries=0;
        assert(runtime_scan_admission(scan)==ESP_OK);run();
        assert(phases==std::vector<std::string>({"identify","wifi","prepare"})&&saves==1&&group.join_id&&admission.view.phase=="finishing"&&admission.view.error.empty());
    }
    // The membership can change while the new Amity joins the network.
    reset();group.peers.push_back({ident<model::OctopusId>(10),"existing-leaf",std::string(64,'e'),true});
    assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;during_wifi=[]{group.peers.clear();++group.revision;};run();
    assert(saves==1&&group.join_revision==3&&group.peers.size()==1&&group.peers[0].id==ident<model::OctopusId>(3)&&admission.view.phase=="finishing");
    // Nothing is saved yet, so the Add can still be cancelled.
    reset();assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;
    during_wifi=[]{assert(runtime_cancel_admission(ident<model::MessageId>(1))==ESP_OK);};run();
    assert(phases.back()=="wifi"&&!saves&&!group.join_id&&admission.view.phase=="cancelled");
    std::cout<<"PASS Wi-Fi join precedes saved membership; a failed or cancelled join saves nothing and the same Amity can be added again\n";
}
// A join can complete at any time. The person adding it learns in the meantime
// which entry waits and how to clear it.
void unfinished_join_is_explained(){
    const auto scan=ident<model::MessageId>(1);
    const auto explained=[](const std::string& text){return text.find("room has not finished joining.")==0&&text.find("Amity devices list")!=std::string::npos&&text.find("Reset button")!=std::string::npos;};
    for(bool confirmed:{true,false}){
        reset();assert(runtime_unfinished_addition().empty());
        if(!confirmed)fail_phase="prepare";
        assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;run();during_wait={};
        // An unconfirmed step is reported at once, a slow join after a minute.
        if(confirmed){
            const auto since=clock_ms;assert(runtime_admission_status().phase=="finishing"&&runtime_admission_status().error.empty());
            clock_ms=since+59999;assert(runtime_admission_status().error.empty());
            clock_ms=since+60000;
        }
        for(unsigned poll=0;poll<2;++poll){const auto waiting=runtime_admission_status();assert(waiting.phase=="finishing"&&explained(waiting.error));clock_ms+=400;}
        // Another Add waits for this one and says so, also after a new search or a restart cleared the view.
        assert(runtime_scan_admission(ident<model::MessageId>(2))==ESP_ERR_INVALID_STATE&&explained(runtime_unfinished_addition()));
        // The Amity joins late, restarts and connects.
        group.join_id={};group.joining_id={};group.join_digest.clear();group.join_hostname.clear();group.join_revision=0;group.peers.back().active=true;
        assert(runtime_unfinished_addition().empty());
        auto joined=runtime_admission_status();assert(joined.phase=="finishing"&&joined.error.empty());
        auto link=std::make_shared<Active>();link->peer=group.peers.back().id;link->ready=link->status.ready=true;link->status.hostname="room";links={link};
        joined=runtime_admission_status();assert(joined.phase=="complete"&&joined.error.empty());
    }
    std::cout<<"PASS an Add that does not finish names its Amity and the steps to clear it, and still completes when the Amity joins late\n";
}
// Removing the new Amity on another page ends its Add, before and after the
// explanation, whether it had joined or not.
void removed_addition_ends(){
    const auto scan=ident<model::MessageId>(1);
    for(bool joined:{false,true})for(unsigned waited:{0u,59999u,60000u}){
        reset();assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;run();during_wait={};
        clock_ms+=waited;const auto waiting=runtime_admission_status();
        assert(waiting.phase=="finishing"&&waiting.error.empty()==(waited<60000));
        group.join_id={};group.joining_id={};group.join_digest.clear();group.join_hostname.clear();group.join_revision=0;
        if(joined){group.peers.back().active=true;assert(runtime_admission_status().phase=="finishing");}
        group.peers.pop_back();
        for(unsigned poll=0;poll<2;++poll){const auto ended=runtime_admission_status();assert(ended.phase=="cancelled"&&ended.error=="This Amity was removed."&&ended.scan_id==scan&&ended.candidate_id==waiting.candidate_id);clock_ms+=60000;}
        assert(runtime_scan_admission(ident<model::MessageId>(2))==ESP_OK&&runtime_admission_status().phase=="scanning"&&runtime_admission_status().error.empty());
    }
    std::cout<<"PASS removing the new Amity ends an unfinished Add and says so\n";
}
// A factory reset keeps the identity of an Amity, and the main keeps its entry.
// The person adding it again learns which entry it is and how to keep it.
void listed_amity_is_explained(){
    const auto scan=ident<model::MessageId>(1);const auto owner=ident<model::OctopusId>(3);
    for(bool named:{true,false}){
        reset();group.peers.push_back({owner,"leaf-before-reset",std::string(64,'e'),true});
        if(named){std::lock_guard<std::mutex> persistence(persistence_lock);std::unique_lock<std::mutex> guard(lock);assert(remember_hostname(owner,"bedroom",guard)==Error::none);}
        assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;run();
        const auto refused=runtime_admission_status();
        assert(refused.phase=="failed"&&phases==std::vector<std::string>({"identify"})&&!saves&&!wifi_exports&&group.peers.size()==1&&!group.join_id);
        assert(refused.error==std::string("This Amity is already added")+(named?" as bedroom":"")+". To connect it again, choose Replace for "+(named?"bedroom":"it")+" in the Amity devices list.");
        group.peers.clear();hostnames={};++group.revision;phases.clear();discoveries=0;
        assert(runtime_scan_admission(scan)==ESP_OK);run();
        assert(saves==1&&group.join_id&&admission.view.phase=="finishing"&&admission.view.error.empty());
    }
    std::cout<<"PASS an Amity that is still listed is refused with its entry, and can be added once that is gone\n";
}
// Replace accepts the same Amity after a factory reset. The reset erased its old
// credential, so its entry gets the new one with the saved join and keeps the rest.
const auto owner=ident<model::OctopusId>(3),other=ident<model::OctopusId>(10);
void name(model::OctopusId id,const std::string& value){std::lock_guard<std::mutex> persistence(persistence_lock);std::unique_lock<std::mutex> guard(lock);assert(remember_hostname(id,value,guard)==Error::none);}
void listed(){
    reset();candidate_label="Amity 000003";group.revision=7;
    group.peers={{other,"other-leaf",std::string(64,'f'),true},{owner,"leaf-before-reset",std::string(64,'e'),true}};
    name(owner,"bedroom");name(other,"den");
}
bool entry_is(const std::string& leaf,char pin){return group.peers.size()==2&&group.peers[0].der=="other-leaf"&&group.peers[1].id==owner&&group.peers[1].der==leaf&&group.peers[1].pin==std::string(64,pin)&&group.peers[1].active&&hostnames.lookup(owner)=="bedroom"&&hostnames.lookup(other)=="den";}
bool untouched(){return entry_is("leaf-before-reset",'e')&&group.revision==7&&!group.join_id&&!saves;}
bool renewed(uint64_t revision=8){return entry_is("candidate-leaf",'c')&&group.revision==revision&&group.join_revision==revision&&status.membership_revision==revision&&group.join_id==ident<model::JoinId>(90)&&group.joining_id==owner&&group.join_hostname=="bedroom";}
void choose(const std::string& name){during_wait=[name]{if(admission.view.phase=="found"&&!admission.submitted&&admission.view.candidates.size()>1)assert(runtime_add_octopus(ident<model::MessageId>(1),"two",name)==ESP_OK);};}
void same_amity_keeps_its_entry(){
    const auto scan=ident<model::MessageId>(1);
    for(bool full:{false,true}){
        listed();const Peer third{ident<model::OctopusId>(11),"third-leaf",std::string(64,'d'),true};if(full)group.peers.push_back(third);
        if(full)assert(runtime_scan_admission(scan)==ESP_ERR_INVALID_SIZE&&runtime_scan_admission(scan,ident<model::OctopusId>(12))==ESP_ERR_INVALID_SIZE);
        assert(runtime_scan_admission(scan,owner)==ESP_OK);
        during_wait=[full]{
            if(admission.view.phase!="found"||admission.submitted||admission.view.candidates.size()<2)return;
            const auto& found=admission.view.candidates;assert(!found[0].previous&&found[1].previous);
            // Its own name belongs to it alone, and a full system has no room for another Amity.
            assert(runtime_add_octopus(ident<model::MessageId>(1),"one","bedroom")==(full?ESP_ERR_INVALID_STATE:ESP_ERR_INVALID_ARG));
            assert(runtime_add_octopus(ident<model::MessageId>(1),"two","den")==ESP_ERR_INVALID_ARG);
            assert(runtime_add_octopus(ident<model::MessageId>(1),"two","bedroom")==ESP_OK);
        };
        during_wifi=[]{assert(group.peers[1].der=="leaf-before-reset"&&!group.join_id&&!saves);}; // Nothing changes before the join is saved.
        run();
        if(full){assert(group.peers.size()==3&&group.peers.back().id==third.id);group.peers.pop_back();}
        assert(phases==std::vector<std::string>({"identify","wifi","prepare"})&&saves==1&&renewed());
        // A connection from before the reset does not complete it, the new one does.
        auto link=std::make_shared<Active>();link->peer=owner;link->ready=link->status.ready=true;link->status.hostname="bedroom";link->credential_current=false;links={link};
        assert(runtime_admission_status().phase=="finishing"&&runtime_admission_status().error.empty());
        link->credential_current=true;assert(runtime_admission_status().phase=="complete");
    }
    std::cout<<"PASS Replace accepts the same Amity, also on a full system: its entry stays and only its credential is new\n";
}
void failed_renewal_can_be_repeated(){
    const auto scan=ident<model::MessageId>(1);
    // Nothing was saved: the failure is reported as one.
    for(unsigned kind=0;kind<4;++kind){
        listed();if(kind==0)wifi_reply="{\"phase\":\"networked\",\"ready\":false}";
        if(kind==1)fail_phase="identify";
        if(kind==2)fail_phase="wifi";
        if(kind==3)during_wifi=[]{assert(runtime_cancel_admission(ident<model::MessageId>(1))==ESP_OK);};
        assert(runtime_scan_admission(scan,owner)==ESP_OK);choose("bedroom");run();
        const auto ended=runtime_admission_status();
        assert(ended.phase==(kind==3?"cancelled":"failed")&&!ended.error.empty()&&untouched());
        fail_phase.clear();wifi_reply="{\"phase\":\"networked\",\"ready\":true}";during_wifi={};discoveries=0;
        assert(runtime_scan_admission(scan,owner)==ESP_OK);run();assert(saves==1&&renewed()&&admission.view.phase=="finishing");
    }
    // It was saved, but the Amity never connects. After another reset the same Amity can start over.
    listed();fail_phase="prepare";assert(runtime_scan_admission(scan,owner)==ESP_OK);choose("bedroom");run();
    const auto waiting=runtime_admission_status();
    assert(waiting.phase=="finishing"&&waiting.error.find("bedroom has not finished joining.")==0&&waiting.error.find("choose Replace for it")!=std::string::npos&&waiting.error.find("remove it")==std::string::npos&&renewed());
    const auto unfinished=ident<model::JoinId>(5);group.join_id=unfinished;
    // Every other Add has to wait.
    assert(runtime_scan_admission(scan)==ESP_ERR_INVALID_STATE&&runtime_scan_admission(scan,other)==ESP_ERR_INVALID_STATE&&runtime_unfinished_addition()==waiting.error);
    // A new attempt that fails or is cancelled leaves the unfinished join alone.
    fail_phase="wifi";discoveries=0;assert(runtime_scan_admission(scan,owner)==ESP_OK);run();
    assert(runtime_admission_status().phase=="failed"&&saves==1&&group.join_id==unfinished&&group.revision==8);
    discoveries=0;assert(runtime_scan_admission(scan,owner)==ESP_OK&&runtime_cancel_admission(scan)==ESP_OK);run();
    assert(runtime_admission_status().phase=="cancelled"&&saves==1&&group.join_id==unfinished&&group.revision==8);
    fail_phase.clear();discoveries=0;assert(runtime_scan_admission(scan,owner)==ESP_OK);run();
    assert(saves==2&&renewed(9)&&admission.view.phase=="finishing"&&admission.view.error.empty());
    std::cout<<"PASS a failed or cancelled attempt changes nothing, and an unfinished one can be repeated\n";
}
// The same Amity may be beyond repair, so another one can still take its place.
// The join of an Amity that was never added blocks Replace as well.
void another_amity_after_an_unfinished_renewal(){
    const auto scan=ident<model::MessageId>(1);const auto broken=ident<model::OctopusId>(20);const std::string leaf="broken-leaf",pin(64,'b');
    for(bool added:{true,false}){
        listed();group.peers.pop_back();hostnames={};name(other,"den");name(broken,"bedroom");group.peers.push_back({broken,leaf,pin,added});
        group.join_id=ident<model::JoinId>(5);group.joining_id=broken;group.join_digest=std::string(64,'a');group.join_hostname="bedroom";group.join_revision=group.revision;
        assert(runtime_scan_admission(scan)==ESP_ERR_INVALID_STATE&&runtime_scan_admission(scan,other)==ESP_ERR_INVALID_STATE);
        assert((runtime_unfinished_addition().find("choose Replace for it")!=std::string::npos)==added&&(runtime_unfinished_addition().find("remove it from the Amity devices list")!=std::string::npos)==!added);
        if(!added){assert(runtime_scan_admission(scan,broken)==ESP_ERR_INVALID_STATE&&!invitation_running);continue;}
        assert(runtime_scan_admission(scan,broken)==ESP_OK);choose("kitchen");run();
        assert(saves==1&&group.peers.size()==3&&group.peers[1].id==broken&&group.peers[1].der==leaf&&group.peers[1].active&&group.peers[2].id==owner&&!group.peers[2].active);
        assert(group.join_id==ident<model::JoinId>(90)&&group.joining_id==owner&&group.join_hostname=="kitchen"&&admission.view.phase=="finishing");
        // This new Amity was never added before, so nothing can replace it yet.
        assert(runtime_scan_admission(scan,broken)==ESP_ERR_INVALID_STATE&&runtime_scan_admission(scan,owner)==ESP_ERR_INVALID_STATE);
    }
    std::cout<<"PASS another Amity can replace one that did not finish joining again; a new Amity's unfinished join blocks every Add\n";
}
// The announced digits are not proof. An Amity with another identity does not
// get the entry or its name, and an Amity that Replace was not opened for does
// not lose its own entry.
void another_amity_does_not_take_the_entry(){
    const auto scan=ident<model::MessageId>(1);const auto alike=ident<model::OctopusId>(0x5000003);
    listed();group.peers.pop_back();hostnames={};name(other,"den");name(alike,"bedroom");group.peers.push_back({alike,"leaf-before-reset",std::string(64,'e'),true});
    assert(runtime_scan_admission(scan,alike)==ESP_OK);choose("bedroom");run();
    assert(runtime_admission_status().phase=="failed"&&runtime_admission_status().error.find("already used")!=std::string::npos&&!saves&&!group.join_id&&group.revision==7&&group.peers.size()==2);
    listed();assert(runtime_scan_admission(scan,other)==ESP_OK);choose("kitchen");run();
    assert(runtime_admission_status().phase=="failed"&&runtime_admission_status().error.find("choose Replace for bedroom")!=std::string::npos&&untouched());
    std::cout<<"PASS only the Amity that Replace was opened for keeps its entry\n";
}
// A closed tab, a crashed browser and a lost session cannot cancel their search.
// An open page asks about it every 0.4 s, and once a second in the background.
void unwatched_search_ends(){
    const auto scan=ident<model::MessageId>(1),next=ident<model::MessageId>(2);
    const auto page=[](uint64_t every,uint64_t closed){
        during_wait=[every,closed,asked=clock_ms]()mutable{
            if(clock_ms<closed&&clock_ms-asked>=every){asked=clock_ms;runtime_admission_status();}
            end_unwatched_search();
        };
    };
    for(bool found:{true,false}){
        reset();discover_ok=found;discoveries=found?1:0;
        assert(runtime_scan_admission(scan)==ESP_OK&&runtime_scan_admission(next)==ESP_ERR_INVALID_STATE);
        page(400,found?5000:0);run();
        const auto ended=runtime_admission_status();
        assert(ended.scan_id==scan&&ended.phase=="cancelled"&&ended.error.find("in the background")!=std::string::npos);
        assert(clock_ms<21000&&releases==1&&!connections&&!saves&&!wifi_exports);
        // Both the radio and the next search are free again.
        assert(runtime_scan_admission(next)==ESP_OK&&runtime_admission_status().phase=="scanning"&&runtime_admission_status().error.empty());
    }
    for(uint64_t every:{400,1000,5000}){
        reset();discoveries=1;assert(runtime_scan_admission(scan)==ESP_OK);page(every,UINT64_MAX);run();
        assert(clock_ms>=enrollment_window_ms&&admission.view.phase=="failed"&&admission.view.error.find("before setup expired")!=std::string::npos);
    }
    // Nobody has to watch an Amity that was chosen.
    reset();assert(runtime_scan_admission(scan)==ESP_OK);during_wait=select;
    during_connect=during_wifi=[]{clock_ms+=60000;end_unwatched_search();};run();
    clock_ms+=60000;end_unwatched_search();
    assert(!invitation_cancelled&&saves==1&&group.join_id&&admission.view.phase=="finishing");
    std::cout<<"PASS a search that no page follows returns the radio within seconds; a page in the background keeps its search, and a chosen Amity needs no page\n";
}
int run_tests(){
    unwatched_search_ends();
    listed_amity_is_explained();
    same_amity_keeps_its_entry();
    failed_renewal_can_be_repeated();
    another_amity_after_an_unfinished_renewal();
    another_amity_does_not_take_the_entry();
    unfinished_join_is_explained();
    removed_addition_ends();
    wifi_join_precedes_membership();
    rename_name_reservation();
    proposal_record_lifetime();
    roster_capacity();
    {
        reset();assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);
        assert(runtime_admission_status().phase=="scanning");
        assert(runtime_scan_admission(ident<model::MessageId>(2))==ESP_ERR_INVALID_STATE);
        during_wait=select;run();assert(discoveries==2&&reservations==1&&releases==1&&wifi_exports==1&&encrypted_exchanges==3&&saves==1);
        assert(connections==1&&handshakes==1);
        assert(early_candidate_published&&candidate_snapshots>=2&&clock_ms<21000); // Later candidate remained selectable without another full scan.
        assert(certificates==1); // Verify the untrusted candidate once, reuse exact validated records.
        for(const char* stage:{"worker_selected","selected_total","gatt_connect","crypto_handshake","identify_rpc","peer_validation","proposal_store","prepare_rpc","prepare_ack","wifi_rpc","finishing"}){
            const auto found=std::find_if(platform::recorded_setup_timings.begin(),platform::recorded_setup_timings.end(),[&](const auto& row){return std::string(row.area)=="invite"&&std::string(row.entry.stage)==stage;});
            assert(found!=platform::recorded_setup_timings.end()&&std::string(found->entry.result)=="ok"&&found->scan==ident<model::MessageId>(1)&&found->peer==ident<model::OctopusId>(3));
        }
        assert(admission.view.phase=="finishing"&&group.joining_id==ident<model::OctopusId>(3)&&hostnames.lookup(group.joining_id)=="room");
        assert(runtime_cancel_admission(ident<model::MessageId>(1))==ESP_ERR_INVALID_STATE);
        auto link=std::make_shared<Active>();links={link};admission.view.error="The result was not confirmed yet.";
        for(unsigned failure=0;failure<5;++failure){
            link->peer=group.joining_id;link->ready=link->status.ready=true;link->cancelled=false;link->status.hostname="room";
            switch(failure){case 0:link->peer=ident<model::OctopusId>(99);break;case 1:link->ready=false;break;case 2:link->status.ready=false;break;case 3:link->cancelled=true;break;case 4:link->status.hostname="wrong";break;}
            const auto pending=runtime_admission_status();assert(pending.phase=="finishing"&&!pending.error.empty()&&admission.view.phase=="finishing");
        }
        link->status.hostname="room";assert(runtime_admission_status().phase=="complete"&&admission.view.phase=="complete"&&admission.view.error.empty());
        const auto completed=runtime_admission_status();
        link->cancelled=true;link->ready=link->status.ready=false;links.clear();group.peers.clear();group.join_id={};group.joining_id={};group.join_digest.clear();group.join_hostname.clear();group.join_revision=0;
        const auto removed=runtime_admission_status();assert(removed.phase=="complete"&&removed.error.empty()&&removed.candidate_id==completed.candidate_id&&removed.scan_id==completed.scan_id);
        assert(runtime_scan_admission(ident<model::MessageId>(2))==ESP_OK);
        const auto next=runtime_admission_status();assert(next.phase=="scanning"&&next.scan_id==ident<model::MessageId>(2)&&!next.candidate_id&&next.error.empty());
        std::cout<<"PASS actual discovery-before-button, exact selection/name, encrypted setup, membership and readiness\n";
    }
    reset();assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);assert(runtime_cancel_admission(ident<model::MessageId>(2))==ESP_ERR_INVALID_STATE);assert(!invitation_cancelled);
    assert(runtime_cancel_admission(ident<model::MessageId>(1))==ESP_OK);run();assert(reservations==0&&saves==0&&wifi_exports==0&&admission.view.phase=="cancelled");
    reset();assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);during_wait=[](){if(admission.view.phase=="found")assert(runtime_cancel_admission(ident<model::MessageId>(1))==ESP_OK);};run();assert(releases==1&&saves==0&&encrypted_exchanges==0&&connections==0);
    reset();discover_ok=false;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);run();assert(admission.view.phase=="failed"&&releases==1&&saves==0&&wifi_exports==0&&discoveries<=9);
    reset();bad_identity=true;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);during_wait=select;run();assert(admission.view.phase=="failed"&&saves==0&&wifi_exports==0);
    reset();bad_certificate=true;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);during_wait=select;run();assert(certificates==1&&admission.view.phase=="failed"&&saves==0&&wifi_exports==0);
    reset();networked=true;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);during_wait=select;run();assert(admission.view.phase=="finishing"&&wifi_exports==0&&encrypted_exchanges==2);
    {
        reset();fail_phase="prepare";assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_OK);during_wait=select;run();
        assert(saves==1&&group.join_id&&admission.view.phase=="finishing"&&!admission.view.error.empty());
        auto link=std::make_shared<Active>();link->peer=group.joining_id;link->ready=link->status.ready=true;link->status.hostname="room";links={link};
        assert(runtime_admission_status().phase=="complete"&&runtime_admission_status().error.empty());
        links.clear();assert(runtime_admission_status().phase=="complete"&&admission.view.error.empty());
    }
    reset();spawn_ok=false;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_ERR_NO_MEM);assert(!invitation_running&&admission.view.phase=="failed");
    reset();group.role=Group::member;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_ERR_INVALID_STATE&&!invitation_running);
    for(unsigned unavailable=0;unavailable<2;++unavailable){reset();if(unavailable)status.credential_ready=false;else status.initialized=false;assert(runtime_scan_admission(ident<model::MessageId>(1))==ESP_ERR_INVALID_STATE&&!invitation_running);}
    std::cout<<"PASS actual stale IDs/tokens, invalid inputs, pre-scan/found cancellation, timeout, identity mismatch, configured network preservation and task/role rejection; exact readiness latches transient completion across removal until a new scan\n";
    cancellation_waits_for_proposal_store();
    return 0;
}
}
int main(){return amity::consortium::run_tests();}
'''


def main():
    source = (ROOT / 'components/consortium/runtime.cpp').read_text()
    names = ['std::string proposal_json(', 'bool joins_again(', 'bool join_blocks(', 'std::string unfinished_addition(', 'std::string runtime_unfinished_addition(', 'void end_unwatched_search(', 'void admission_failed(', 'void publish_candidates(', 'void invite_worker_work(', 'RuntimeAdmissionStatus runtime_admission_status(',
             'esp_err_t runtime_scan_admission(', 'esp_err_t runtime_cancel_admission(', 'esp_err_t runtime_add_octopus(']
    actual = function((ROOT / 'components/consortium/settings_runtime.inc').read_text(), 'bool settings_hostname_pending(') + ''.join(function(source, name) for name in names)
    with tempfile.TemporaryDirectory(prefix='amity-admission-workflow-') as directory:
        cpp = Path(directory) / 'test.cpp'
        binary = Path(directory) / 'test'
        cpp.write_text(timing_support() + PREFIX + actual + SUITE)
        include = ['tests/reset_fakes', 'components/consortium', 'components/consortium/include',
                   'components/amity_system/include', 'components/device_settings/include']
        sources = AMITY_CONSORTIUM_SOURCES + [ROOT / 'components/amity_system/model.cpp']
        subprocess.run(shlex.split(os.environ.get('CXX', 'c++')) +
                       ['-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined'] +
                       ['-I' + str(ROOT / path) for path in include] +
                       [str(cpp)] + [str(path) for path in sources] + ['-o', str(binary)], check=True)
        return subprocess.run([str(binary)], check=False).returncode


if __name__ == '__main__':
    raise SystemExit(main())
