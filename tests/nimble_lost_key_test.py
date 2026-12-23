#!/usr/bin/env python3
"""Run the pinned NimBLE security code for a device that does not have a saved remote's key.

The unchanged SDK functions execute with recorded keys, pairings and events.
They show what the firmware's build makes NimBLE do when a device refuses the
stored key, that the SDK's own default pairs again, and that NimBLE pairs with
any device it holds no key for. tests/ble_transport_test.cpp models the same.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

from slice_support import named_function

ROOT = Path(__file__).resolve().parents[1]
IDF = Path(os.environ.get('IDF_PATH', Path.home() / '.espressif/v6.1/esp-idf'))
HOST = IDF / 'components/bt/host/nimble/nimble/nimble/host/src'
OPTION = 'MYNEWT_VAL_BLE_RESTART_PAIR'

PREFIX = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(value) do {if(!(value)){fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#value);exit(1);}} while(0)
#define MYNEWT_VAL(name) MYNEWT_VAL_ ## name
#define NIMBLE_BLE_SM 1
#define BLE_HS_DBG_ASSERT(value) CHECK(value)
#define STATS_INC(...) ((void)0)
#undef le16toh // glibc's stdlib.h defines it.
#define le16toh(value) (value)
#define BLE_HS_EALREADY 2
#define BLE_HS_ENOTCONN 7
#define BLE_HS_ENOENT 16
#define BLE_HS_EDISABLED 30
#define BLE_HS_HCI_ERR(code) ((code)?0x200+(code):0)
#define BLE_HS_SM_US_ERR(code) ((code)?0x400+(code):0)
#define BLE_ERR_PINKEY_MISSING 0x06
#define BLE_SM_ERR_CMD_NOT_SUPP 0x07
#define BLE_SM_ERR_UNSPECIFIED 0x08
#define BLE_HS_CONN_F_MASTER 0x01
#define BLE_SM_PROC_STATE_NONE ((uint8_t)-1)
enum {BLE_SM_PROC_STATE_PAIR,BLE_SM_PROC_STATE_ENC_START,BLE_SM_PROC_STATE_ENC_RESTORE,BLE_SM_PROC_STATE_KEY_EXCH};
#define BLE_SM_PROC_F_INITIATOR 0x01
#define BLE_SM_PROC_F_AUTHENTICATED 0x04
#define BLE_SM_PROC_F_BONDING 0x20
#define BLE_SM_PAIR_AUTHREQ_MITM 0x04
#define BLE_SM_PAIR_AUTHREQ_SC 0x08
#define BLE_SM_IOACT_NONE 0
typedef uint8_t ble_hs_conn_flags_t;
typedef struct {uint8_t type,val[6];} ble_addr_t;
struct os_mbuf {void *om_data;};
struct ble_gap_sec_state {unsigned encrypted:1;};
struct ble_hs_conn {ble_hs_conn_flags_t bhc_flags;struct ble_gap_sec_state bhc_sec_state;};
struct ble_hs_conn_addrs {ble_addr_t peer_id_addr;};
struct ble_store_key_sec {ble_addr_t peer_addr;};
struct ble_store_value_sec {uint8_t key_size,ltk[16];uint16_t ediv;uint64_t rand_num;unsigned ltk_present:1,authenticated:1,sc:1;};
struct ble_sm_sec_req {uint8_t authreq;};
struct ble_sm_proc {uint8_t flags,state,rx_key_flags,key_size;uint16_t conn_handle;};
struct ble_sm_result {
    int app_status;uint8_t sm_err;struct {uint8_t action;} passkey_params;void *state_arg;
    unsigned execute:1,enc_cb:1,bonded:1,restore:1,out_of_order:1;
};
struct ble_hci_ev_enrypt_chg {uint8_t status;uint16_t connection_handle;uint8_t enabled;};
struct ble_hs_conn link={BLE_HS_CONN_F_MASTER,{0}};
struct ble_sm_proc procedure,*running;
bool stored_key;
int pairings,encryptions,saved_keys,events,event_status;
static void ble_hs_lock(void) {}
static void ble_hs_unlock(void) {}
static int ble_hs_is_enabled(void) {return 1;}
static struct ble_hs_conn *ble_hs_conn_find(uint16_t handle) {return handle==1?&link:NULL;}
static struct ble_hs_conn *ble_hs_conn_find_assert(uint16_t handle) {CHECK(handle==1);return &link;}
static void ble_hs_conn_addrs(struct ble_hs_conn *conn,struct ble_hs_conn_addrs *addrs) {(void)conn;memset(addrs,0,sizeof(*addrs));}
static int ble_hs_mbuf_pullup_base(struct os_mbuf **om,int size) {(void)om;(void)size;return 0;}
static int ble_store_read_peer_sec(const struct ble_store_key_sec *key,struct ble_store_value_sec *value) {
    (void)key;memset(value,0,sizeof(*value));value->ltk_present=stored_key;return stored_key?0:BLE_HS_ENOENT;
}
static struct ble_sm_proc *ble_sm_proc_find(uint16_t handle,uint8_t state,int initiator,struct ble_sm_proc **previous) {
    (void)initiator;if(previous)*previous=NULL;
    return running&&running->conn_handle==handle&&(state==BLE_SM_PROC_STATE_NONE||state==running->state)?running:NULL;
}
static void ble_sm_proc_remove(struct ble_sm_proc *proc,struct ble_sm_proc *previous) {(void)previous;CHECK(proc==running);running=NULL;}
static void ble_sm_proc_free(struct ble_sm_proc *proc) {(void)proc;}
static void ble_sm_proc_set_timer(struct ble_sm_proc *proc) {(void)proc;}
static void ble_sm_exec(struct ble_sm_proc *proc,struct ble_sm_result *res,void *arg) {(void)proc;(void)res;(void)arg;CHECK(!"no step runs here");}
static void ble_sm_pair_fail_tx(uint16_t handle,uint8_t reason) {(void)handle;(void)reason;}
static void ble_sm_update_sec_state(uint16_t handle,int encrypted,int authenticated,int bonded,int size) {
    (void)handle;(void)authenticated;(void)bonded;(void)size;link.bhc_sec_state.encrypted=encrypted;
}
static void ble_sm_persist_keys(struct ble_sm_proc *proc) {(void)proc;++saved_keys;}
static void ble_gap_pairing_complete_event(uint16_t handle,int status) {(void)handle;(void)status;}
static void ble_gap_passkey_event(uint16_t handle,void *parameters) {(void)handle;(void)parameters;}
static void ble_gap_enc_event(uint16_t handle,int status,int restored,int bonded) {(void)handle;(void)restored;(void)bonded;++events;event_status=status;}
static int ble_sm_pair_initiate(uint16_t handle) {CHECK(handle==1);++pairings;return 0;}
static int ble_sm_slave_initiate(uint16_t handle) {(void)handle;CHECK(!"Amity is the central");return 0;}
static int ble_sm_enc_initiate(uint16_t handle,uint8_t size,const uint8_t *ltk,uint16_t ediv,uint64_t rand,int auth) {
    (void)size;(void)ltk;(void)ediv;(void)rand;(void)auth;++encryptions;
    procedure=(struct ble_sm_proc){.flags=BLE_SM_PROC_F_INITIATOR,.state=BLE_SM_PROC_STATE_ENC_RESTORE,.conn_handle=handle};
    running=&procedure;return 0;
}
static void reset(bool key) {
    running=NULL;stored_key=key;link.bhc_sec_state.encrypted=0;pairings=encryptions=saved_keys=events=event_status=0;
}
'''

SUITE = r'''
static void security_request(void) {
    struct ble_sm_sec_req request={0};struct os_mbuf buffer={&request},*om=&buffer;struct ble_sm_result result={0};
    ble_sm_sec_req_rx(1,&om,&result);
    CHECK(!result.app_status);
}
static void encryption_ends(uint8_t status) {
    const struct ble_hci_ev_enrypt_chg event={status,1,!status};
    ble_sm_enc_change_rx(&event);
}
int main(void) {
    // Amity and the device can each start security on the link.
    for(int by_device=0;by_device<2;++by_device) {
        // The device has the key.
        reset(true);
        if(by_device)security_request();else CHECK(!ble_gap_security_initiate(1));
        CHECK(encryptions==1&&!pairings);
        encryption_ends(0);
        CHECK(events==1&&!event_status&&link.bhc_sec_state.encrypted&&!pairings&&!saved_keys);
        // The device says that it does not have the key.
        reset(true);
        if(by_device)security_request();else CHECK(!ble_gap_security_initiate(1));
        encryption_ends(BLE_ERR_PINKEY_MISSING);
        CHECK(!running&&!saved_keys&&!link.bhc_sec_state.encrypted);
        if(MYNEWT_VAL(BLE_RESTART_PAIR))CHECK(pairings==1&&!events);
        else CHECK(!pairings&&events==1&&event_status==0x206);
        // The host holds no key: it pairs, whatever the option says.
        reset(false);
        if(by_device)security_request();else CHECK(!ble_gap_security_initiate(1));
        CHECK(pairings==1&&!encryptions);
    }
    puts(MYNEWT_VAL(BLE_RESTART_PAIR)?"PASS the SDK default pairs again after a refused key"
                                     :"PASS this firmware's NimBLE reports a refused key and keeps the stored one");
    return 0;
}
'''


def pairing_starters():
    """Return the NimBLE host functions that start pairing as the central."""
    starters = set()
    for path in sorted(HOST.glob('*.c')):
        name = None
        for line in path.read_text().split('\n'):
            definition = re.match(r'(\w+)\(', line)
            if definition:
                name = definition[1]
            elif re.search(r'\bble_sm_pair_initiate\(', line):
                starters.add(name)
    return starters


def main():
    build = (ROOT / 'CMakeLists.txt').read_text()
    option = re.search(r'^target_compile_definitions\(\$\{AMITY_BT_LIB\} PUBLIC ' + OPTION + r'=(\d)\)$', build, re.M)
    assert option and option[1] == '0', 'The firmware must build NimBLE without BLE_RESTART_PAIR'
    # A new way for NimBLE to start pairing needs a review of how remotes are refused.
    assert pairing_starters() == {'ble_gap_security_initiate', 'ble_gap_pair_initiate',
                                  'ble_sm_process_result', 'ble_sm_sec_req_rx'}, pairing_starters()
    sm, gap = (HOST / 'ble_sm.c').read_text(), (HOST / 'ble_gap.c').read_text()
    actual = ''.join('\nstatic void ' + named_function(sm, name) + '\n' for name in (
        'ble_sm_process_result', 'ble_sm_enc_event_rx', 'ble_sm_enc_change_rx', 'ble_sm_sec_req_rx'))
    actual += '\nstatic int ' + named_function(gap, 'ble_gap_security_initiate') + '\n'
    with tempfile.TemporaryDirectory(prefix='amity-nimble-lost-key-') as directory:
        source = Path(directory) / 'test.c'
        source.write_text(PREFIX + actual + SUITE)
        for value in (option[1], '1'):
            binary = Path(directory) / ('restart' + value)
            subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + [
                '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-g',
                '-fsanitize=address,undefined', f'-D{OPTION}={value}', str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
