#!/usr/bin/env python3
"""Read the raw flash after a factory reset, as a new holder of the board could.

The pinned ESP-IDF's NVS code is compiled whole over a model of the flash chip,
in which a write can only clear bits. It stores secrets the way the firmware
does, including values that later ones replace, and then runs the firmware's own
reset. The reset is also cut short after each of its flash operations and resumed
at the next start. tests/factory_reset_test.cpp checks which records it clears.
"""
import csv
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IDF = Path(os.environ.get('IDF_PATH', Path.home() / '.espressif/v6.1/esp-idf')) / 'components'
NVS = IDF / 'nvs_flash'
NVS_SOURCES = ('api', 'handle_locked', 'handle_simple', 'item_hash_list', 'page', 'pagemanager', 'partition',
               'partition_lookup', 'partition_manager', 'platform', 'storage', 'types')

SUITE = r'''
#include "device_settings.hpp"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "nvs_partition_manager.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <random>
#include <set>
#include <string>
#include <vector>
#define CHECK(value) do {if(!(value)){std::cerr<<"FAIL line "<<__LINE__<<": " #value "\n";exit(1);}} while(0)
using Bytes=std::string;

// The flash chip. Every operation is kept, so that the test can stop after any of them.
struct Partition {esp_partition_t description{};Bytes flash;};
struct Operation {Partition* partition;size_t offset;Bytes data;}; // Without data, a sector erase.
static Partition partitions[2];
static std::vector<Operation> operations;
static void apply(const Operation& operation) {
    Bytes& flash=operation.partition->flash;
    if(operation.data.empty())std::fill_n(flash.begin()+operation.offset,SECTOR,'\xff');
    else for(size_t i=0;i<operation.data.size();++i)flash[operation.offset+i]&=operation.data[i];
}
static void perform(Operation operation) {apply(operation);operations.push_back(std::move(operation));}
static Partition& of(const esp_partition_t* description) {
    CHECK(description==&partitions[0].description||description==&partitions[1].description);
    return partitions[description==&partitions[1].description];
}
extern "C" {
const esp_partition_t* esp_partition_find_first(esp_partition_type_t type,esp_partition_subtype_t subtype,const char* label) {
    CHECK(type==ESP_PARTITION_TYPE_DATA&&subtype==ESP_PARTITION_SUBTYPE_DATA_NVS);
    for(auto& partition:partitions)if(!strcmp(partition.description.label,label))return &partition.description;
    return nullptr;
}
esp_err_t esp_partition_read_raw(const esp_partition_t* p,size_t offset,void* out,size_t size) {
    CHECK(offset+size<=p->size);memcpy(out,of(p).flash.data()+offset,size);return ESP_OK;
}
esp_err_t esp_partition_write_raw(const esp_partition_t* p,size_t offset,const void* in,size_t size) {
    CHECK(size&&offset+size<=p->size);perform({&of(p),offset,Bytes(static_cast<const char*>(in),size)});return ESP_OK;
}
esp_err_t esp_partition_read(const esp_partition_t* p,size_t offset,void* out,size_t size) {return esp_partition_read_raw(p,offset,out,size);}
esp_err_t esp_partition_write(const esp_partition_t* p,size_t offset,const void* in,size_t size) {return esp_partition_write_raw(p,offset,in,size);}
esp_err_t esp_partition_erase_range(const esp_partition_t* p,size_t offset,size_t size) {
    CHECK(offset%SECTOR==0&&size%SECTOR==0&&offset+size<=p->size);
    for(;size;offset+=SECTOR,size-=SECTOR)perform({&of(p),offset,{}});
    return ESP_OK;
}
uint32_t esp_rom_crc32_le(uint32_t crc,const uint8_t* data,uint32_t size) {
    crc=~crc;
    while(size--){crc^=*data++;for(int bit=0;bit<8;++bit)crc=crc>>1^(crc&1?0xedb88320u:0);}
    return ~crc;
}
}

// The host has no encrypted storage, and the released firmware does not use it.
esp_err_t nvs::NVSPartitionManager::secure_init_partition(const char*,nvs_sec_cfg_t*) {abort();}

struct Record {const char *partition,*space,*key;size_t size;int versions;};
// What the owner stored, and how often. The last version is the current one.
static const Record records[]={
    {"nvs","nvs.net80211","sta.pswd",64,2},{"nvs","chip-config","fabric",300,1},{"nvs","nimble_bond","peer_sec_1",80,2},
    {"nvs","hap_ctrl","controller",96,1},
    {"amity_cfg","amity","tls_cert",700,2},{"amity_cfg","amity","tls_key",240,2},{"amity_cfg","amity","admin_auth",97,4},
    {"amity_cfg","amity","hap_setup",404,2},{"amity_cfg","amity_group","identity",300,2},{"amity_cfg","amity_group","state",900,3},
    {"amity_cfg","amity_system","committed",48,2},{"amity_cfg","amity_config","c0",5000,3}};
struct Secret {std::string name;Bytes value;};
static std::vector<Secret> secrets;
static Bytes origin(48,'\0');
static Bytes random_bytes(size_t size) {
    static std::mt19937 generator(1);
    Bytes result(size,'\0');for(char& byte:result)byte=static_cast<char>(generator());return result;
}
static void write(const char* partition,const char* space,const char* key,const Bytes& value) {
    nvs_handle_t handle;
    CHECK(nvs_open_from_partition(partition,space,NVS_READWRITE,&handle)==ESP_OK);
    CHECK(nvs_set_blob(handle,key,value.data(),value.size())==ESP_OK&&nvs_commit(handle)==ESP_OK);
    nvs_close(handle);
}
static bool stored(const char* partition,const char* space,const char* key,const Bytes& expected) {
    nvs_handle_t handle;Bytes value(expected.size(),'\0');size_t size=value.size();
    if(nvs_open_from_partition(partition,space,NVS_READONLY,&handle)!=ESP_OK)return false;
    const auto result=nvs_get_blob(handle,key,value.data(),&size);
    nvs_close(handle);return result==ESP_OK&&size==expected.size()&&value==expected;
}
// The secrets with a part that can still be read from the flash chip.
static std::set<std::string> readable() {
    constexpr size_t part=16;
    std::set<std::string> found,present;
    for(const auto& partition:partitions)for(size_t i=0;i<partition.flash.size();i+=part)present.insert(partition.flash.substr(i,part));
    for(const auto& secret:secrets)for(size_t i=0;i+part<=secret.value.size();i+=part)
        if(present.count(secret.value.substr(i,part)))found.insert(secret.name);
    return found;
}
// The part of app_main() that comes before the reset.
static void start() {
    nvs_flash_deinit();nvs_flash_deinit_partition("amity_cfg");
    CHECK(nvs_flash_init_partition("amity_cfg")==ESP_OK);
}
static void check_empty() {
    CHECK(!device_settings::reset_pending()&&stored("amity_cfg","amity_origin","committed",origin));
    nvs_flash_init();
    for(const auto& record:records){
        nvs_handle_t handle;size_t size=0;
        if(nvs_open_from_partition(record.partition,record.space,NVS_READONLY,&handle)!=ESP_OK)continue;
        CHECK(nvs_get_blob(handle,record.key,nullptr,&size)==ESP_ERR_NVS_NOT_FOUND);nvs_close(handle);
    }
    // Nothing more to reset, and the storage works for the next owner.
    const auto count=operations.size();
    CHECK(device_settings::finish_factory_reset()==ESP_OK&&operations.size()==count);
    const Bytes next(97,'n');write("amity_cfg","amity","admin_auth",next);
    start();CHECK(stored("amity_cfg","amity","admin_auth",next)&&stored("amity_cfg","amity_origin","committed",origin));
}
static std::string list(const std::set<std::string>& names) {
    std::string text;for(const auto& name:names)text+=(text.empty()?"":", ")+name;return text;
}
int main() {
    const std::pair<const char*,size_t> layout[]={{"nvs",NVS_SIZE},{"amity_cfg",AMITY_CFG_SIZE}};
    for(int i=0;i<2;++i){
        auto& description=partitions[i].description;
        description.type=ESP_PARTITION_TYPE_DATA;description.subtype=ESP_PARTITION_SUBTYPE_DATA_NVS;
        description.size=layout[i].second;description.erase_size=SECTOR;strcpy(description.label,layout[i].first);
        partitions[i].flash.assign(layout[i].second,'\xff');
    }
    start();CHECK(nvs_flash_init()==ESP_OK);
    origin=random_bytes(origin.size());write("amity_cfg","amity_origin","committed",origin);
    for(int version=1;version<=4;++version)for(const auto& record:records)if(version<=record.versions){
        secrets.push_back({std::string(record.space)+"/"+record.key+" version "+std::to_string(version),random_bytes(record.size)});
        write(record.partition,record.space,record.key,secrets.back().value);
    }
    CHECK(readable().size()==secrets.size()); // Also the replaced ones.
    CHECK(device_settings::schedule_factory_reset()==ESP_OK);
    const Bytes before[]={partitions[0].flash,partitions[1].flash};
    operations.clear();
    start();CHECK(device_settings::finish_factory_reset()==ESP_OK);
    const auto left=readable();
    if(!left.empty()){
        std::cerr<<"FAIL after a factory reset the flash still holds "<<left.size()<<" of "<<secrets.size()<<" secrets: "<<list(left)<<"\n";
        return 1;
    }
    const auto reset=operations;
    check_empty();
    for(size_t cut=0;cut<reset.size();++cut){
        nvs_flash_deinit();nvs_flash_deinit_partition("amity_cfg");
        for(int i=0;i<2;++i)partitions[i].flash=before[i];
        for(size_t i=0;i<cut;++i)apply(reset[i]);
        start();CHECK(device_settings::finish_factory_reset()==ESP_OK);
        // NVS finds a value by its first entry, which it overwrites first. So when the
        // power goes during a value, the rest of that one value stays.
        const auto rest=readable();
        if(rest.size()>1){std::cerr<<"FAIL a reset resumed after "<<cut<<" flash operations left "<<list(rest)<<"\n";return 1;}
        check_empty();
    }
    std::cout<<"PASS a factory reset overwrites all "<<secrets.size()<<" current and replaced secrets. Cut short after any of its "
             <<reset.size()<<" flash operations and resumed, it leaves at most the rest of one\n";
}
'''


def main():
    with (ROOT / 'partitions.csv').open() as stream:
        sizes = {row[0].strip(): int(row[4], 0) for row in csv.reader(stream) if row and not row[0].startswith('#')}
    with tempfile.TemporaryDirectory(prefix='amity-factory-reset-flash-') as directory:
        work = Path(directory)
        (work / 'sdkconfig.h').write_text('#pragma once\n')
        (work / 'esp_heap_caps.h').write_text('#pragma once\n')
        (work / 'esp_log.h').write_text('#pragma once\n' + ''.join(f'#define ESP_LOG{level}(...) ((void)0)\n' for level in 'EWIDV'))
        (work / 'suite.cpp').write_text(SUITE)
        includes = [work, NVS / 'src', NVS / 'include', NVS / 'private_include', *(IDF / name / 'include' for name in (
            'esp_common', 'esp_partition', 'esp_blockdev', 'esp_rom', 'spi_flash')), *(ROOT / 'components' / name / 'include' for name in (
                'device_settings', 'amity_system'))]
        command = [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-g', '-O1', '-fsanitize=address,undefined',
                   '-DLINUX_TARGET', f'-DNVS_SIZE={sizes["nvs"]}', f'-DAMITY_CFG_SIZE={sizes["amity_cfg"]}', '-DSECTOR=4096',
                   *('-I' + str(path) for path in includes)]
        sources = {NVS / 'src' / f'nvs_{name}.cpp': ['-w'] for name in NVS_SOURCES}
        sources.update({ROOT / 'components/device_settings/factory_reset.cpp': [], work / 'suite.cpp': []})
        objects = [str(work / (source.stem + '.o')) for source in sources]
        builds = [subprocess.Popen([*command, *flags, '-c', str(source), '-o', output])
                  for (source, flags), output in zip(sources.items(), objects)]
        if any([build.wait() for build in builds]):
            sys.exit(1)
        subprocess.run([*command, *objects, '-o', str(work / 'test')], check=True)
        sys.exit(subprocess.run([str(work / 'test')], timeout=300).returncode)


if __name__ == '__main__':
    main()
