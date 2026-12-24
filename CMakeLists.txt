# Copyright 2026.
# This file is part of Amity-esp32.
# Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
# GNU General Public License as published by the Free Software Foundation, either version 3 of the
# License, or (at your option) any later version.

cmake_minimum_required(VERSION 3.22)
set(PROJECT_VER "0.1.183")
set(PROJECT_VER_NUMBER 184)
if(NOT DEFINED ENV{ESP_MATTER_PATH})
    message(FATAL_ERROR "Source tools/env.sh before building")
endif()
set(ESP_MATTER_PATH $ENV{ESP_MATTER_PATH})
set(MATTER_SDK_PATH ${ESP_MATTER_PATH}/connectedhomeip/connectedhomeip)
set(EXTRA_COMPONENT_DIRS "${ESP_MATTER_PATH}/components" "${MATTER_SDK_PATH}/config/esp32/components")
foreach(HAP_COMPONENT esp_hap_core esp_hap_platform esp_hap_apple_profiles hkdf-sha mu_srp)
    list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_SOURCE_DIR}/third_party/esp-homekit-sdk/components/${HAP_COMPONENT}")
endforeach()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(amity)
idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-DCHIP_HAVE_CONFIG_H;-Wno-overloaded-virtual" APPEND)

# Keep the SDK's AES DMA implementation and release its first bounce buffer
# when the second allocation fails. Compile a checked generated copy without
# modifying the installed SDK or changing crypto modes and allocation sizes.
if(CONFIG_SOC_AES_SUPPORT_DMA)
    set(AMITY_AES_DMA_SOURCE "$ENV{IDF_PATH}/components/mbedtls/port/aes/dma/esp_aes_dma_core.c")
    set(AMITY_AES_DMA_PATCH "${CMAKE_SOURCE_DIR}/tools/patch_esp_aes_dma.py")
    set(AMITY_AES_DMA_FIXED "${CMAKE_BINARY_DIR}/sdk-fixes/esp_aes_dma_core.c")
    get_target_property(AMITY_CRYPTO_SOURCES tfpsacrypto SOURCES)
    list(FIND AMITY_CRYPTO_SOURCES "${AMITY_AES_DMA_SOURCE}" AMITY_AES_DMA_INDEX)
    if(AMITY_AES_DMA_INDEX LESS 0)
        message(FATAL_ERROR "The SDK AES DMA source changed; review its cleanup fix")
    endif()
    execute_process(COMMAND ${PYTHON} "${AMITY_AES_DMA_PATCH}"
        --input "${AMITY_AES_DMA_SOURCE}" --output "${AMITY_AES_DMA_FIXED}"
        COMMAND_ERROR_IS_FATAL ANY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${AMITY_AES_DMA_SOURCE}" "${AMITY_AES_DMA_PATCH}")
    list(REMOVE_AT AMITY_CRYPTO_SOURCES ${AMITY_AES_DMA_INDEX})
    list(APPEND AMITY_CRYPTO_SOURCES "${AMITY_AES_DMA_FIXED}")
    set_property(TARGET tfpsacrypto PROPERTY SOURCES "${AMITY_CRYPTO_SOURCES}")
endif()

# A renamed Amity withdraws its previous hostname's address records. Compile a
# checked generated copy of the managed mDNS responder without modifying it.
idf_component_get_property(AMITY_MDNS_LIB espressif__mdns COMPONENT_LIB)
idf_component_get_property(AMITY_MDNS_DIR espressif__mdns COMPONENT_DIR)
set(AMITY_MDNS_SOURCE "${AMITY_MDNS_DIR}/mdns_responder.c")
set(AMITY_MDNS_PATCH "${CMAKE_SOURCE_DIR}/tools/patch_mdns_delegate_remove.py")
set(AMITY_MDNS_FIXED "${CMAKE_BINARY_DIR}/sdk-fixes/mdns_responder.c")
get_target_property(AMITY_MDNS_SOURCES ${AMITY_MDNS_LIB} SOURCES)
list(FIND AMITY_MDNS_SOURCES "${AMITY_MDNS_SOURCE}" AMITY_MDNS_INDEX)
if(AMITY_MDNS_INDEX LESS 0)
    message(FATAL_ERROR "The mDNS responder source changed; review its delegated-host goodbye")
endif()
execute_process(COMMAND ${PYTHON} "${AMITY_MDNS_PATCH}"
    --input "${AMITY_MDNS_SOURCE}" --output "${AMITY_MDNS_FIXED}"
    COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${AMITY_MDNS_SOURCE}" "${AMITY_MDNS_PATCH}")
list(REMOVE_AT AMITY_MDNS_SOURCES ${AMITY_MDNS_INDEX})
list(APPEND AMITY_MDNS_SOURCES "${AMITY_MDNS_FIXED}")
set_property(TARGET ${AMITY_MDNS_LIB} PROPERTY SOURCES "${AMITY_MDNS_SOURCES}")

# NimBLE pairs again on its own with a device that answers a saved remote's key
# with "key missing", and replaces the stored bond. Turn that off; only a
# compile definition reaches the option.
idf_component_get_property(AMITY_BT_LIB bt COMPONENT_LIB)
idf_component_get_property(AMITY_BT_DIR bt COMPONENT_DIR)
file(STRINGS "${AMITY_BT_DIR}/host/nimble/nimble/nimble/host/src/ble_sm.c" AMITY_RESTART_PAIR_USE
    REGEX "^#if MYNEWT_VAL\\(BLE_RESTART_PAIR\\)$")
file(STRINGS "${AMITY_BT_DIR}/host/nimble/port/include/esp_nimble_cfg.h" AMITY_RESTART_PAIR_DEFAULT
    REGEX "^#ifndef MYNEWT_VAL_BLE_RESTART_PAIR$")
if(NOT AMITY_RESTART_PAIR_USE OR NOT AMITY_RESTART_PAIR_DEFAULT)
    message(FATAL_ERROR "NimBLE's BLE_RESTART_PAIR option changed; review how a lost remote key is refused")
endif()
target_compile_definitions(${AMITY_BT_LIB} PUBLIC MYNEWT_VAL_BLE_RESTART_PAIR=0)
# Amity pairs with remotes; no device pairs with Amity. Matter setup and Add Amity
# do not pair, so NimBLE refuses such requests from its start. An existing
# sdkconfig would keep the option's old value.
target_compile_definitions(${AMITY_BT_LIB} PUBLIC MYNEWT_VAL_BLE_SM_LVL=1)

# The Matter SDK's log level in sdkconfig.defaults does not reach its lines that use
# ESP-IDF's log directly, such as two for every route that a home hub announces.
# Keep only warnings (2) and errors of those too.
idf_component_get_property(AMITY_CHIP_LIB chip COMPONENT_LIB)
target_compile_definitions(${AMITY_CHIP_LIB} PRIVATE LOG_LOCAL_LEVEL=2)

# Check public record layouts only when the ELF or the checker changes.
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/firmware-layouts.json
    COMMAND ${PYTHON} ${CMAKE_SOURCE_DIR}/tools/check_firmware_layouts.py
        --elf ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.elf
        --output ${CMAKE_BINARY_DIR}/firmware-layouts.json
    DEPENDS ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.elf ${CMAKE_SOURCE_DIR}/tools/check_firmware_layouts.py VERBATIM)
add_custom_target(check-firmware-layouts ALL DEPENDS ${CMAKE_BINARY_DIR}/firmware-layouts.json)

# Check that objects which must live in internal RAM or in PSRAM landed there.
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/firmware-placement.txt
    COMMAND ${PYTHON} ${CMAKE_SOURCE_DIR}/tools/check_firmware_placement.py
        --elf ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.elf
        --output ${CMAKE_BINARY_DIR}/firmware-placement.txt
    DEPENDS ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.elf ${CMAKE_SOURCE_DIR}/tools/check_firmware_placement.py VERBATIM)
add_custom_target(check-firmware-placement ALL DEPENDS ${CMAKE_BINARY_DIR}/firmware-placement.txt)

set(AMITY_RELEASE_SIGNING_KEY "" CACHE FILEPATH "Separate P-256 release-manifest signing key")
set(AMITY_RELEASE_ARGUMENTS)
set(AMITY_BUNDLE_ARGUMENTS)
if(CONFIG_AMITY_PRODUCTION_UPDATES)
    if(NOT EXISTS "${AMITY_RELEASE_SIGNING_KEY}")
        message(FATAL_ERROR "Production releases require AMITY_RELEASE_SIGNING_KEY; native boot signing uses its separate SDK key")
    endif()
    set(AMITY_RELEASE_ARGUMENTS --signing-key "${AMITY_RELEASE_SIGNING_KEY}")
    set(AMITY_BUNDLE_ARGUMENTS --signature "${CMAKE_BINARY_DIR}/${PROJECT_NAME}.release.sig")
endif()
add_custom_target(ota-release-manifest ALL
    COMMAND ${PYTHON} ${CMAKE_SOURCE_DIR}/tools/release_manifest.py
        --image ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.bin ${AMITY_RELEASE_ARGUMENTS}
    COMMAND ${PYTHON} ${CMAKE_SOURCE_DIR}/tools/update_bundle.py
        --image ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.bin
        --manifest ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.release.json
        --output ${CMAKE_BINARY_DIR}/amity-update.bin ${AMITY_BUNDLE_ARGUMENTS}
    COMMAND ${PYTHON} ${CMAKE_SOURCE_DIR}/tools/partition_image.py
        --image ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.bin
        --manifest ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.release.json
        --output ${CMAKE_BINARY_DIR}/${PROJECT_NAME}-partition.bin ${AMITY_BUNDLE_ARGUMENTS}
    BYPRODUCTS ${CMAKE_BINARY_DIR}/${PROJECT_NAME}-partition.bin
    DEPENDS gen_project_binary check-firmware-layouts check-firmware-placement VERBATIM)

# Direct USB flashing and provisioning must install the same self-contained OTA
# partition as remote staging, so a first-boot primary can update its members.
foreach(AMITY_FLASH_TARGET flash app-flash encrypted-flash encrypted-app-flash)
    if(TARGET ${AMITY_FLASH_TARGET})
        foreach(AMITY_FLASH_PROPERTY FLASH_FILE FLASH_ENTRY IMAGES ENCRYPTED_IMAGES NON_ENCRYPTED_IMAGES)
            get_property(AMITY_FLASH_VALUE TARGET ${AMITY_FLASH_TARGET} PROPERTY ${AMITY_FLASH_PROPERTY})
            if(AMITY_FLASH_VALUE)
                string(REPLACE "$<TARGET_PROPERTY:__idf_build_target,EXECUTABLE_NAME>.bin" "${PROJECT_NAME}-partition.bin" AMITY_FLASH_VALUE "${AMITY_FLASH_VALUE}")
                string(REPLACE "${PROJECT_NAME}.bin" "${PROJECT_NAME}-partition.bin" AMITY_FLASH_VALUE "${AMITY_FLASH_VALUE}")
                set_property(TARGET ${AMITY_FLASH_TARGET} PROPERTY ${AMITY_FLASH_PROPERTY} "${AMITY_FLASH_VALUE}")
            endif()
        endforeach()
        add_dependencies(${AMITY_FLASH_TARGET} ota-release-manifest)
    endif()
endforeach()

# Release package consumed by the standalone Go provisioning tool.
add_custom_target(provisioning-package
    COMMAND ${PYTHON} ${CMAKE_SOURCE_DIR}/tools/package_firmware.py --build ${CMAKE_BINARY_DIR}
    DEPENDS ota-release-manifest bootloader partition_table_bin ${CMAKE_BINARY_DIR}/ota_data_initial.bin
    VERBATIM)
