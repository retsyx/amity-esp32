#!/usr/bin/env python3
"""Run the pinned NimBLE's key store and security code with Amity's remote component.

The SDK's store, configuration and security files are compiled whole, with
the firmware's NimBLE options and the component's own sources. The test ends
pairings, sends pairing requests, fills the store and restarts the host. It
checks which keys stay. tests/ble_transport_test.cpp models the same for whole pairings.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

from slice_support import named_function

ROOT = Path(__file__).resolve().parents[1]
IDF = Path(os.environ.get('IDF_PATH', Path.home() / '.espressif/v6.1/esp-idf'))
MATTER = Path(os.environ.get('ESP_MATTER_PATH', Path.home() / '.espressif/v6.1/esp-matter')) / 'connectedhomeip/connectedhomeip'
NIMBLE = IDF / 'components/bt/host/nimble'
HOST = NIMBLE / 'nimble/nimble/host'
REMOTE = ROOT / 'components/ble_remote'
SDK_SOURCES = ('src/ble_store.c', 'src/ble_store_util.c', 'src/ble_hs_cfg.c', 'store/config/src/ble_store_config.c')

# NimBLE's Kconfig defaults that the build uses. sdkconfig.defaults adds Amity's.
KCONFIG = {name: 1 for name in (
    'ENABLED ROLE_CENTRAL ROLE_PERIPHERAL ROLE_BROADCASTER ROLE_OBSERVER GATT_CLIENT GATT_SERVER SECURITY_ENABLE SM_LEGACY '
    'SM_SC NVS_PERSIST HS_PVCY STATIC_TO_DYNAMIC SM_SIGN_CNT LOG_LEVEL L2CAP_COC_SDU_BUFF_COUNT').split()}
KCONFIG.update(SM_LVL=0, SM_SC_ONLY=0, EATT_CHAN_NUM=0, L2CAP_COC_MAX_NUM=0, WHITELIST_SIZE=12, GATT_MAX_PROCS=4, MAX_CCCDS=8)

# Nothing here may reach these.
UNUSED = '''
ble_att_set_preferred_mtu ble_gap_conn_active ble_gap_connect ble_gap_disc
ble_gap_disc_cancel ble_gap_wl_set ble_att_mtu ble_gattc_disc_all_chrs
ble_gattc_disc_all_dscs ble_gattc_disc_all_svcs ble_gattc_exchange_mtu ble_gattc_read_long ble_gattc_write_flat
ble_gattc_write_no_rsp_flat ble_hs_adv_parse_fields ble_hs_id_copy_addr ble_uuid_u16
ble_gap_passkey_event ble_gap_repeat_pairing_event ble_hs_conn_exists ble_hs_hci_cmd_tx ble_hs_hci_util_rand
ble_hs_pvcy_our_irk ble_hs_timer_resched ble_l2cap_chan_alloc ble_l2cap_get_conn_handle
ble_npl_time_get ble_sm_cmd_get ble_sm_lgcy_confirm_exec ble_sm_lgcy_io_action
ble_sm_lgcy_random_exec ble_sm_lgcy_random_rx ble_sm_sc_confirm_exec ble_sm_sc_deinit ble_sm_sc_dhkey_check_exec
ble_sm_sc_dhkey_check_rx ble_sm_sc_oob_confirm ble_sm_sc_oob_data_check ble_sm_sc_public_key_exec
ble_sm_sc_public_key_rx ble_sm_sc_random_exec ble_sm_sc_random_rx ble_sm_tx ble_transport_to_hs_acl_impl
ble_transport_to_hs_evt_impl ble_transport_to_hs_iso_impl ble_transport_to_ll_acl_impl ble_transport_to_ll_cmd_impl
ble_transport_to_ll_iso_impl os_mbuf_adj os_mbuf_copydata os_mbuf_free_chain os_mempool_unregister
'''.split()

INTERFACE = r'''
#pragma once
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(value) do {if(!(value)){fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#value);exit(1);}} while(0)
#ifdef __cplusplus
extern "C" {
#endif
void ble_store_config_init(void);
extern int host_locked,resolver_adds;
// The host starts again, as after a fault. This writes the keys that are in flash.
void restart_host(void (*keys_in_flash)(void));
void start_security(void);
// A link to a device that uses this private address. The callback gets the link's events.
void open_link_to(uint16_t handle,const ble_addr_t *address,int central,ble_gap_event_fn *callback,void *argument);
// The device asks to pair. Returns the answer: zero, or why NimBLE refuses.
int pairing_request(uint16_t handle);
// A pairing succeeds. The device sent this identity and keys made of this byte.
void pairing_succeeds(uint16_t handle,const ble_addr_t *identity,uint8_t key);
#ifdef __cplusplus
}
#endif
'''

# The rest of the NimBLE host. ble_sm.c is included for its static functions.
HOST_SIDE = r'''
#include <sys/queue.h>
#ifndef STAILQ_REMOVE_AFTER // The GNU C library does not have it.
#define STAILQ_REMOVE_AFTER(head,element,field) do { \
    if(!((element)->field.stqe_next=(element)->field.stqe_next->field.stqe_next))(head)->stqh_last=&(element)->field.stqe_next; \
} while(0)
#endif
#include "ble_sm.c"
#include "test.h"
int host_locked,resolver_adds;
static struct ble_hs_conn links[4];
static struct ble_sm_proc procedure;
void ble_hs_lock(void) {CHECK(!host_locked);host_locked=1;}
void ble_hs_unlock(void) {CHECK(host_locked);host_locked=0;}
int ble_hs_is_enabled(void) {return 1;}
int ble_hs_synced(void) {return 1;}
void *nimble_mem_calloc(size_t count,size_t size) {return calloc(count,size);}
void nimble_mem_free(void *memory) {free(memory);}
os_error_t os_mempool_init(struct os_mempool *pool,uint16_t blocks,uint32_t size,void *memory,const char *name) {
    (void)pool;(void)blocks;(void)size;(void)memory;(void)name;return 0;
}
void *os_memblock_get(struct os_mempool *pool) {(void)pool;return &procedure;}
os_error_t os_memblock_put(struct os_mempool *pool,void *block) {(void)pool;CHECK(block==&procedure);return 0;}
void ble_hs_log_flat_buf(const void *data,int length) {(void)data;(void)length;}
void ble_sm_sc_init(void) {}
int ble_sm_sc_io_action(struct ble_sm_proc *proc,uint8_t *action) {(void)proc;*action=BLE_SM_IOACT_NONE;return 0;}
int ble_hs_mbuf_pullup_base(struct os_mbuf **om,int size) {(void)om;(void)size;return 0;}
struct ble_hs_conn *ble_hs_conn_find(uint16_t handle) {return handle<4&&links[handle].bhc_cb?&links[handle]:NULL;}
struct ble_hs_conn *ble_hs_conn_find_assert(uint16_t handle) {CHECK(ble_hs_conn_find(handle));return &links[handle];}
struct ble_hs_conn *ble_hs_conn_find_by_addr(const ble_addr_t *address) {(void)address;return NULL;}
void ble_hs_conn_addrs(const struct ble_hs_conn *conn,struct ble_hs_conn_addrs *addrs) {
    memset(addrs,0,sizeof *addrs);addrs->peer_id_addr=addrs->peer_ota_addr=conn->bhc_peer_addr;
}
uint8_t ble_hs_misc_peer_addr_type_to_id(uint8_t type) {return type&1;}
int ble_hs_pvcy_add_entry(const uint8_t *address,uint8_t type,const uint8_t *irk) {(void)address;(void)type;(void)irk;++resolver_adds;return 0;}
int ble_hs_pvcy_remove_entry(uint8_t type,const uint8_t *address) {(void)type;(void)address;return 0;}
int ble_gap_terminate_with_conn(struct ble_hs_conn *conn,uint8_t reason) {(void)conn;(void)reason;CHECK(!"no link is closed");return 0;}
int ble_gap_adv_active(void) {return 0;}
int ble_gap_disc_active(void) {return 0;}
int ble_gap_conn_find(uint16_t handle,struct ble_gap_conn_desc *out) {
    const struct ble_hs_conn *conn=ble_hs_conn_find(handle);
    if(!conn)return BLE_HS_ENOTCONN;
    memset(out,0,sizeof *out);
    out->conn_handle=handle;out->peer_id_addr=out->peer_ota_addr=conn->bhc_peer_addr;out->sec_state=conn->bhc_sec_state;
    return 0;
}
static void (*read_flash)(void);
void ble_store_config_conf_init(void) {if(read_flash)read_flash();}
static ble_hs_state_ctx_t host_state;
ble_hs_state_ctx_t *ble_hs_state_ctx=&host_state;
#define BLE_HS_SYNC_RETRY_TIMEOUT_MS 100
uint32_t ble_npl_time_ms_to_ticks32(uint32_t ms) {return ms;}
static void ble_hs_timer_sched(int32_t ticks) {(void)ticks;}
int ble_hs_misc_restore_irks(void) {return 0;}
int ble_hs_startup_go(void) {ble_store_config_init();return 0;} // main() below checks this.
static int ble_hs_sync(void);
void restart_host(void (*keys_in_flash)(void)) {read_flash=keys_in_flash;CHECK(!ble_hs_sync());read_flash=NULL;}
int ble_store_config_persist_cccds(void) {return 0;}
int ble_store_config_persist_csfcs(void) {return 0;}
int ble_store_config_persist_local_irk(void) {return 0;}
int ble_store_config_persist_our_secs(void) {return 0;}
int ble_store_config_persist_peer_secs(void) {return 0;}
int ble_store_config_persist_rpa_recs(void) {return 0;}
static void deliver(struct ble_gap_event *event,uint16_t handle) {
    struct ble_hs_conn *conn=ble_hs_conn_find_assert(handle);
    CHECK(!host_locked);conn->bhc_cb(event,conn->bhc_cb_arg);
}
void ble_gap_identity_event(uint16_t handle,const ble_addr_t *address) {
    struct ble_gap_event event={.type=BLE_GAP_EVENT_IDENTITY_RESOLVED};
    event.identity_resolved.conn_handle=handle;event.identity_resolved.peer_id_addr=*address;deliver(&event,handle);
}
void ble_gap_pairing_complete_event(uint16_t handle,int status) {
    struct ble_gap_event event={.type=BLE_GAP_EVENT_PARING_COMPLETE};
    event.pairing_complete.conn_handle=handle;event.pairing_complete.status=status;deliver(&event,handle);
}
void ble_gap_enc_event(uint16_t handle,int status,int restored,int bonded) {
    struct ble_gap_event event={.type=BLE_GAP_EVENT_ENC_CHANGE};
    (void)restored;(void)bonded;event.enc_change.conn_handle=handle;event.enc_change.status=status;deliver(&event,handle);
}
void start_security(void) {CHECK(!ble_sm_init());}
void open_link_to(uint16_t handle,const ble_addr_t *address,int central,ble_gap_event_fn *callback,void *argument) {
    CHECK(handle&&handle<4);links[handle]=(struct ble_hs_conn){0};
    links[handle].bhc_handle=handle;links[handle].bhc_peer_addr=links[handle].bhc_peer_rpa_addr=*address;
    links[handle].bhc_flags=central?BLE_HS_CONN_F_MASTER:0;links[handle].bhc_cb=callback;links[handle].bhc_cb_arg=argument;
}
int pairing_request(uint16_t handle) {
    struct ble_sm_pair_cmd request={BLE_SM_IO_CAP_NO_IO,BLE_SM_PAIR_OOB_NO,BLE_SM_PAIR_AUTHREQ_BOND|BLE_SM_PAIR_AUTHREQ_SC,16,
        BLE_SM_PAIR_KEY_DIST_ENC|BLE_SM_PAIR_KEY_DIST_ID,BLE_SM_PAIR_KEY_DIST_ENC|BLE_SM_PAIR_KEY_DIST_ID};
    struct os_mbuf buffer={.om_data=(uint8_t *)&request,.om_len=sizeof request},*om=&buffer;
    struct ble_sm_result result={0};
    ble_sm_pair_req_rx(handle,&om,&result);
    CHECK(!!result.execute==!result.app_status);
    ble_sm_proc_remove(&procedure,NULL);
    return result.app_status;
}
void pairing_succeeds(uint16_t handle,const ble_addr_t *identity,uint8_t key) {
    struct ble_hs_conn *conn=ble_hs_conn_find_assert(handle);
    struct ble_sm_proc *proc=ble_sm_proc_alloc();
    struct ble_sm_result result={0};
    proc->conn_handle=handle;proc->key_size=16;
    proc->flags=BLE_SM_PROC_F_INITIATOR|BLE_SM_PROC_F_BONDING|BLE_SM_PROC_F_SC;
    struct ble_sm_keys keys={.ltk_valid=1,.ediv_rand_valid=1,.irk_valid=1,.addr_valid=1,.key_size=16,.addr_type=identity->type};
    memset(keys.ltk,key,sizeof keys.ltk);memset(keys.irk,key,sizeof keys.irk);memcpy(keys.addr,identity->val,sizeof keys.addr);
    proc->our_keys=proc->peer_keys=keys;
    conn->bhc_sec_state.encrypted=1;
    ble_sm_insert(proc);
    ble_sm_key_exch_success(proc,&result);
    ble_sm_process_result(handle,&result,true);
}
'''

SUITE = r'''
#include "components/ble_remote/ble_remote.cpp"
#include "test.h"
#include <initializer_list>
struct TestSemaphore {int depth;};
struct TestQueue {int unused;};
static std::vector<uint8_t> saved_remotes;
// NimBLE calls the store under its lock, and the component calls NimBLE under its own.
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t semaphore,TickType_t) {CHECK(!host_locked);++semaphore->depth;return pdTRUE;}
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t semaphore) {--semaphore->depth;return pdTRUE;}
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex() {static TestSemaphore semaphore;return &semaphore;}
SemaphoreHandle_t xSemaphoreCreateBinary() {static TestSemaphore semaphore;return &semaphore;}
BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore,TickType_t) {return semaphore->depth&&semaphore->depth--?pdTRUE:pdFALSE;}
BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {semaphore->depth=1;return pdTRUE;}
QueueHandle_t xQueueCreate(unsigned,unsigned) {static TestQueue queue;return &queue;}
BaseType_t xQueueSend(QueueHandle_t,const void *,TickType_t) {return pdTRUE;}
BaseType_t xQueueReceive(QueueHandle_t,void *,TickType_t) {return pdFALSE;}
BaseType_t xTaskCreate(TaskFunction_t,const char *,uint32_t,void *,unsigned,TaskHandle_t *) {return pdPASS;}
void vTaskDelay(TickType_t) {}
int64_t esp_timer_get_time() {return 0;}
void test_ble_log(bool,const char *,...) {}
void esp_log_level_set(const char *,esp_log_level_t) {}
esp_log_level_t esp_log_level_get(const char *) {return ESP_LOG_INFO;}
esp_err_t nvs_open(const char *,nvs_open_mode_t,nvs_handle_t *) {return ESP_OK;}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_get_blob(nvs_handle_t,const char *,void *data,size_t *size) {
    if(data)memcpy(data,saved_remotes.data(),saved_remotes.size());
    *size=saved_remotes.size();return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t,const char *,const void *,size_t) {CHECK(!"nothing is saved");return ESP_FAIL;}
esp_err_t nvs_erase_key(nvs_handle_t,const char *) {return ESP_OK;}
esp_err_t nvs_commit(nvs_handle_t) {return ESP_OK;}

static ble_addr_t address(uint8_t last) {return {BLE_ADDR_RANDOM,{last,2,3,4,5,0xc6}};}
static const ble_addr_t saved=address(1);
// The key byte stored for an identity, or zero. Both halves of a key come and go together.
static int key_of(const ble_addr_t &identity) {
    ble_store_key_sec key{};ble_store_value_sec peer{},our{};
    key.peer_addr=identity;
    const int result=ble_store_read_peer_sec(&key,&peer);
    CHECK(result==ble_store_read_our_sec(&key,&our)&&(!result||result==BLE_HS_ENOENT)&&peer.ltk[0]==our.ltk[0]);
    return peer.ltk[0];
}
static int records(int type) {int count=0;CHECK(!ble_store_util_count(type,&count));return count;}
// Whether NimBLE keeps an identity for the private address of the device that pairs below.
static bool address_kept() {
    ble_store_key_rpa_rec key{};ble_store_value_rpa_rec value{};
    key.peer_rpa_addr=address(0x77);
    return !ble_store_read_rpa_rec(&key,&value);
}
static void store_key(const ble_addr_t &identity,uint8_t key) {
    ble_store_value_sec value{};
    value.peer_addr=identity;value.ltk_present=1;memset(value.ltk,key,sizeof value.ltk);
    CHECK(!ble_store_write_our_sec(&value)&&!ble_store_write_peer_sec(&value));
}
// A full store whose oldest key is the saved remote's.
static void fill_store() {
    ble_store_config_init();
    store_key(saved,0xa1);
    for(uint8_t i=2;i<=MYNEWT_VAL(BLE_STORE_MAX_BONDS);++i)store_key(address(i),i);
}
static int write_subscription(const ble_addr_t &peer,uint16_t handle) {
    ble_store_value_cccd value{};value.peer_addr=peer;value.chr_val_handle=handle;value.flags=2;
    return ble_store_write_cccd(&value);
}
static void fill_subscriptions() {
    for(uint16_t i=1;i<=MYNEWT_VAL(BLE_STORE_MAX_CCCDS);++i)CHECK(!write_subscription(address(2),i));
}
// Matter setup and Add Amity have links of their own.
static int other_events(ble_gap_event *,void *) {return 0;}
// Another device pairs on such a link.
static void pairs_elsewhere(const ble_addr_t &identity,uint8_t key) {
    const ble_addr_t device=address(0x77);
    open_link_to(1,&device,1,other_events,nullptr);
    pairing_succeeds(1,&identity,key);
}
// A device pairs on a link of the component: the one that the user is pairing, or a saved remote's own.
static void pairs_with_component(Remote *remote,const ble_addr_t &identity,uint8_t key) {
    const ble_addr_t device=remote?remote->address:address(0x77);
    open_link_to(2,&device,1,on_gap_event,nullptr);
    const int index=open_slot(remote);
    open_link(index,2,remote);
    if(remote)remote->link=index;
    links[index].setup=state.connecting=!remote;
    pairing_succeeds(2,&identity,key);
    // Whatever was stored, the link now has the identity that the device sent.
    ble_gap_conn_desc description{};
    CHECK(!ble_gap_conn_find(2,&description)&&same_address(description.peer_id_addr,identity)&&links[index].encrypted);
    if(remote)remote->link=-1;
    state.connecting=false;
    reset_link(index);
}

// The user pairs a device that sends this identity, and its setup then fails.
static ble_addr_t sent;
int ble_gap_security_initiate(uint16_t handle) {pairing_succeeds(handle,&sent,0xb5);return 0;}
int ble_gap_conn_rssi(uint16_t,int8_t *) {return BLE_HS_ENOTCONN;}
int ble_gap_conn_cancel() {return BLE_HS_EALREADY;}
int ble_gap_terminate(uint16_t,uint8_t) {return 0;}
static void setup_fails(const ble_addr_t &identity) {
    const ble_addr_t device=address(0x77);
    open_link_to(2,&device,1,on_gap_event,nullptr);
    const int index=open_slot(nullptr);
    open_link(index,2,nullptr);
    links[index].setup=state.connecting=true;
    sent=identity;
    finish_setup(0,ble::SiriGeneration::Unsupported);
    CHECK(state.last_error==BLE_HS_ENOTSUP&&!attempt_cleanup_failed);
    reset_link(index);
}

static void incoming_pairing() {
    // Before the component starts, as during Matter setup right after a boot.
    CHECK(ble_hs_cfg.sm_sec_lvl==MYNEWT_VAL(BLE_SM_LVL));
    const ble_addr_t phone=address(9);
    open_link_to(1,&phone,0,other_events,nullptr);
    CHECK(pairing_request(1)==BLE_HS_SM_US_ERR(BLE_SM_ERR_CMD_NOT_SUPP));
    // The SDK's default accepts any device.
    ble_hs_cfg.sm_sec_lvl=0;
    CHECK(!pairing_request(1));
    ble_hs_cfg.sm_sec_lvl=MYNEWT_VAL(BLE_SM_LVL);
}
static bool only_saved_key() {
    return key_of(saved)==0xa1&&records(BLE_STORE_OBJ_TYPE_OUR_SEC)==1&&records(BLE_STORE_OBJ_TYPE_PEER_SEC)==1;
}
static void full_store() {
    // With the handler that Matter sets, one more key or subscription removes the saved remote's key.
    CHECK(ble_hs_cfg.store_status_cb==ble_store_util_status_rr);
    ble_store_config_init();store_key(saved,0xa1);
    pairs_elsewhere(saved,0xb0);
    CHECK(key_of(saved)==0xb0); // NimBLE alone lets any pairing replace it.
    fill_store();store_key(address(9),9);
    CHECK(!key_of(saved)&&key_of(address(9))==9);
    fill_store();fill_subscriptions();
    CHECK(!write_subscription(address(3),1)&&!key_of(saved));
    // The component's handler refuses them and removes nothing.
    fill_store();
    CHECK(ble_remote_start(nullptr,nullptr)==ESP_OK&&remotes.size()==1);
    CHECK(!ble_store_full_event(BLE_STORE_OBJ_TYPE_PEER_SEC,1)); // A pairing may still begin.
    fill_subscriptions();
    CHECK(write_subscription(address(3),1)&&key_of(saved)==0xa1&&records(BLE_STORE_OBJ_TYPE_PEER_SEC)==4);
    const ble_addr_t added=address(9);
    pairs_with_component(nullptr,added,9);
    CHECK(!key_of(added)&&key_of(saved)==0xa1&&key_of(address(2))==2&&records(BLE_STORE_OBJ_TYPE_OUR_SEC)==4);
    // Pair makes room first. Only the saved remote needs its key.
    CHECK(!retry_bond_cleanup()&&only_saved_key());
    CHECK(!retry_bond_cleanup()&&only_saved_key());
    pairs_with_component(nullptr,added,9);
    CHECK(key_of(added)==9&&key_of(saved)==0xa1&&address_kept());
    // The new remote is saved under the identity of its link, whose type says
    // that it was resolved from a private address. Its stored key is still its own.
    Remote paired_remote;
    paired_remote.address=added;paired_remote.address.type=BLE_ADDR_RANDOM_ID;
    remotes.push_back(paired_remote);
    CHECK(!retry_bond_cleanup()&&key_of(added)==9&&key_of(saved)==0xa1);
    remotes.pop_back();
    CHECK(!retry_bond_cleanup()&&only_saved_key()&&!address_kept());
    for(const uint8_t i:{3,4}) {
        ble_store_value value{};
        value.sec.peer_addr=address(i);value.sec.ltk_present=1;memset(value.sec.ltk,i,sizeof value.sec.ltk);
        CHECK(!store_write(BLE_STORE_OBJ_TYPE_OUR_SEC,&value)&&!store_write(BLE_STORE_OBJ_TYPE_PEER_SEC,&value));
    }
}
static bool three_keys() {return records(BLE_STORE_OBJ_TYPE_OUR_SEC)==3&&records(BLE_STORE_OBJ_TYPE_PEER_SEC)==3;}
static void claimed_identity() {
    const auto unchanged=[added=resolver_adds]() {
        return key_of(saved)==0xa1&&three_keys()&&!address_kept()&&resolver_adds==added;
    };
    CHECK(unchanged());
    // The device that the user is pairing sends the saved remote's identity.
    pairs_with_component(nullptr,saved,0xb1);CHECK(unchanged());
    // Nothing is stored for a pairing on another link, also while a remote is being paired.
    for(const bool pairing:{false,true}) {
        state.connecting=pairing;
        pairs_elsewhere(saved,0xb2);CHECK(unchanged());
        pairs_elsewhere(address(9),0xb3);CHECK(unchanged());
        state.connecting=false;
    }
    // Nor once the user stopped the pairing.
    pairing_stopped.store(true);
    pairs_with_component(nullptr,address(9),0xb4);CHECK(unchanged());
    pairing_stopped.store(false);
    // The saved remote itself may renew its key.
    pairs_with_component(&remotes[0],saved,0xa2);
    CHECK(key_of(saved)==0xa2&&three_keys());
}
// NimBLE takes any identity that a device sends. These two are not an address of a device.
static void invalid_identity() {
    for(const uint8_t i:{3,4}) {
        Remote other;
        other.address=address(i);
        remotes.push_back(other);
    }
    const auto unchanged=[] {return key_of(saved)==0xa2&&key_of(address(3))==3&&key_of(address(4))==4&&three_keys();};
    CHECK(unchanged());
    // To NimBLE's store, an all-zero address is the first peer, or every peer.
    for(const uint8_t type:{BLE_ADDR_PUBLIC,BLE_ADDR_RANDOM,BLE_ADDR_PUBLIC_ID,BLE_ADDR_RANDOM_ID}) {
        setup_fails({type,{}});CHECK(unchanged());
        CHECK(!has_key({type,{}}));
    }
    // A key of a type that no device has could not be removed. In time such keys would fill the store.
    for(uint8_t i=0;i<=MYNEWT_VAL(BLE_STORE_MAX_BONDS);++i) {
        ble_addr_t identity=address(0x20+i);
        identity.type=i&1?BLE_ADDR_RANDOM_ID:0xfe;
        setup_fails(identity);CHECK(unchanged());
        CHECK(!retry_bond_cleanup());
    }
    CHECK(unchanged());
    remotes.resize(1);
}
static int matter_syncs;
static void host_restart() {
    const int syncs=matter_syncs;
    for(int restart=1;restart<=2;++restart) {
        restart_host([] {store_key(saved,0xa1);store_key(address(3),3);store_key(address(4),4);});
        CHECK(matter_syncs==syncs+restart);
        claimed_identity();
    }
}
int main() {
    ble::SavedRemote remote;
    remote.type=saved.type;memcpy(remote.address.data(),saved.val,sizeof saved.val);
    saved_remotes=ble::encode_saved_remotes({remote});
    ble_hs_cfg.store_status_cb=ble_store_util_status_rr;
    ble_hs_cfg.sync_cb=[] {++matter_syncs;};
    start_security();
    ble_store_config_init();
    incoming_pairing();
    full_store();
    claimed_identity();
    invalid_identity();
    host_restart();
    puts("PASS NimBLE refuses devices that ask to pair, and only a saved remote replaces its own key");
    return 0;
}
'''


def options():
    """Return the NimBLE options of the firmware's build, as compiler definitions and as sdkconfig.h."""
    build = (ROOT / 'CMakeLists.txt').read_text()
    definitions = re.findall(r'^target_compile_definitions\(\$\{AMITY_BT_LIB\} PUBLIC (MYNEWT_VAL_\w+=\d)\)$', build, re.M)
    assert definitions, 'The top CMakeLists.txt sets NimBLE options'
    values = dict(KCONFIG)
    for name, value in re.findall(r'^CONFIG_BT_NIMBLE_(\w+)=(\w+)$', (ROOT / 'sdkconfig.defaults').read_text(), re.M):
        values[name] = {'y': 1, 'n': 0}.get(value, value)
    return definitions, ''.join(f'#define CONFIG_BT_NIMBLE_{name} {value}\n' for name, value in values.items() if value != 0
                                or name in ('SM_LVL', 'SM_SC_ONLY', 'EATT_CHAN_NUM', 'L2CAP_COC_MAX_NUM'))


def check_no_other_pairing():
    """Matter setup and Add Amity must not need pairing, because NimBLE refuses it."""
    for path in (MATTER / 'src/platform/ESP32/nimble/BLEManagerImpl.cpp', ROOT / 'components/consortium/gatt_transport.cpp'):
        source = path.read_text()
        flags = set(re.findall(r'BLE_GATT_CHR_F_\w+', source))
        assert flags and flags <= {'BLE_GATT_CHR_F_READ', 'BLE_GATT_CHR_F_WRITE', 'BLE_GATT_CHR_F_INDICATE'}, (path, flags)
        assert not re.search(r'ble_gap_(security|pair)_initiate|ble_sm_|ble_gap_unpair|ble_store_util_delete', source), path


def main():
    check_no_other_pairing()
    definitions, configuration = options()
    gap = (HOST / 'src/ble_gap.c').read_text()
    unpair = ''.join('\nint ' + named_function(gap, name) + '\n' for name in (
        'ble_gap_unpair', 'ble_gap_unpair_oldest_peer', 'ble_gap_unpair_oldest_except'))
    # Every start of the host initialises the store again, before it calls sync_cb.
    assert 'ble_store_config_init();' in named_function((HOST / 'src/ble_hs_pvcy.c').read_text(), 'ble_hs_pvcy_set_default_irk')
    assert 'ble_hs_pvcy_set_default_irk();' in named_function((HOST / 'src/ble_hs_startup.c').read_text(), 'ble_hs_startup_go')
    sync = '\nstatic int ' + named_function((HOST / 'src/ble_hs.c').read_text(), 'ble_hs_sync') + '\n'
    porting = NIMBLE / 'nimble/porting'
    with tempfile.TemporaryDirectory(prefix='amity-nimble-key-store-') as directory:
        work = Path(directory)
        (work / 'c').mkdir()
        (work / 'c/esp_err.h').write_text('#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n')
        (work / 'c/esp_log.h').write_text('#pragma once\n#define LOG_LOCAL_LEVEL 0\n#define ESP_LOG_LEVEL_LOCAL(...) ((void)0)\n')
        (work / 'sdkconfig.h').write_text('#pragma once\n' + configuration)
        (work / 'test.h').write_text(INTERFACE)
        (work / 'host.c').write_text(HOST_SIDE + unpair + sync)
        (work / 'unused.c').write_text('#include <stdio.h>\n#include <stdlib.h>\n' + ''.join(
            f'void {name}(void) {{fputs("{name} was called\\n",stderr);abort();}}\n' for name in UNUSED))
        (work / 'suite.cpp').write_text(SUITE)
        includes = [work, NIMBLE / 'port/include', porting / 'npl/dummy/include', IDF / 'components/bt/porting/include',
                    porting / 'nimble/include', NIMBLE / 'nimble/nimble/include', HOST / 'include', HOST / 'util/include',
                    HOST / 'store/config/include', NIMBLE / 'nimble/nimble/transport/include']
        common = ['-w', '-DESP_PLATFORM', *('-D' + definition for definition in definitions), '-g', '-fsanitize=address,undefined',
                  *('-I' + str(path) for path in includes)]
        private = ['-I' + str(HOST / 'src'), '-I' + str(HOST / 'services/gap/include'), '-I' + str(NIMBLE / 'nimble/ext/tinycrypt/include')]
        last = ['-idirafter', str(IDF / 'components/esp_common/include')]
        c, cxx = shlex.split(os.environ.get('CC', 'cc')), shlex.split(os.environ.get('CXX', 'c++'))
        objects = []

        def build(command, source):
            objects.append(str(work / (source.stem + '.o')))
            subprocess.run([*command, '-c', str(source), '-o', objects[-1]], check=True)

        for source in [*(HOST / name for name in SDK_SOURCES), work / 'host.c', work / 'unused.c']:
            build([*c, '-std=gnu11', *common, *private, '-I' + str(work / 'c'), '-include', 'esp_err.h', *last], source)
        firmware = [*cxx, '-std=gnu++17', *common, '-I' + str(REMOTE / 'include'), '-I' + str(ROOT),
                    '-I' + str(ROOT / 'tests/ble_transport_fakes'), *last]
        build(firmware, work / 'suite.cpp')
        for name in ('hid_keyboard.cpp', 'siri_remote.cpp', 'remote_input.cpp', 'gatt_layout.cpp'):
            build(firmware, REMOTE / name)
        subprocess.run([*cxx, '-fsanitize=address,undefined', *objects, '-o', str(work / 'test')], check=True)
        sys.exit(subprocess.run([str(work / 'test')], timeout=60).returncode)


if __name__ == '__main__':
    main()
