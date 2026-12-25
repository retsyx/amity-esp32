# Copyright 2026.
# This file is part of Amity-esp32.
# Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
# GNU General Public License as published by the Free Software Foundation, either version 3 of the
# License, or (at your option) any later version.

# HomeKit and the HomeKit SDK fork.

# The tests that build components/amity_homekit/homekit.cpp share a recording
# fake of the HomeKit SDK and strict seams for the rest of what it calls.
set(homekit_includes "${T}/homekit_fakes" "${T}/core_fakes" "${T}/crypto_fakes" "${T}"
    "${C}/amity_homekit" "${C}/amity_homekit/include" "${C}/amity_matter/include" "${C}/device_settings/include"
    "${C}/config_store/include" "${C}/system_sync/include" "${C}/amity_hub/include" "${C}/cec/include"
    "${C}/amity_system/include" "${C}/ble_remote/include" "${HAP}/esp_hap_core/include"
    "${HAP}/esp_hap_apple_profiles/include")
if(NOT TARGET homekit_harness)
    add_library(homekit_harness OBJECT "${T}/homekit_fakes/hap_fake.cpp" "${T}/homekit_fakes/homekit_seams.cpp")
    target_include_directories(homekit_harness PRIVATE ${homekit_includes} "${T}/fakes")
    target_compile_options(homekit_harness PRIVATE ${amity_seam_warnings})
    target_link_libraries(homekit_harness PRIVATE strict)
endif()

if(AMITY_TEST_TIER STREQUAL standalone)
    amity_host_compile(homekit_host
        SOURCES "${C}/amity_homekit/homekit.cpp"
        INCLUDES ${homekit_includes})
    add_library(homekit_configuration_seams OBJECT "${T}/homekit_fakes/system_configuration_seams.cpp")
    target_include_directories(homekit_configuration_seams PRIVATE ${homekit_includes} "${T}/fakes")
    target_compile_options(homekit_configuration_seams PRIVATE ${amity_seam_warnings})
    target_link_libraries(homekit_configuration_seams PRIVATE strict)
    amity_test(homekit_test PTHREAD RACE
        SOURCES "${T}/homekit_test.cpp"
        INCLUDES ${homekit_includes}
        LIBS homekit_harness homekit_configuration_seams core_fakes system_control_seams hub_service_seams
            device_settings_seams ble_remote_seams amity_model
        REGISTRY
        SCENARIOS start-worker init-failure task-creation-failure startup-timeout startup-error
            startup-initialize-error stop-before-start stop-during-start restore-saved-setup accessory open-pairing
            full-command-queue pairing-expiry paired-closes-window open-while-paired open-refused open-failures
            reopen-with-saved-setup stop-clears-pairing stop-ignores-queued-open failed-stop remote-battery
            remote-battery-earliest read-values write-dispatch write-power-and-input disabled-callbacks rename-hostname)

    # amity_hap.c, the Amity side of the HomeKit SDK fork, compiled whole as C11
    set(amity_hap_includes "${T}/homekit_fakes" "${T}/core_fakes" "${T}/web_request_fakes"
        "${HAP}/esp_hap_core/src/priv_includes" "${HAP}/esp_hap_core/include" "${HAP}/esp_hap_platform/include")
    amity_host_compile(amity_hap_host
        SOURCES "${HAP}/esp_hap_core/src/amity_hap.c"
        INCLUDES ${amity_hap_includes})
    set_target_properties(amity_hap_host PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    add_library(amity_hap_seams OBJECT "${T}/homekit_fakes/hap_core_seams.cpp")
    target_include_directories(amity_hap_seams PRIVATE ${amity_hap_includes} "${T}" "${T}/fakes")
    target_compile_options(amity_hap_seams PRIVATE ${amity_seam_warnings})
    target_link_libraries(amity_hap_seams PRIVATE strict)
    amity_test(amity_hap_test
        SOURCES "${T}/amity_hap_test.cpp"
        INCLUDES ${amity_hap_includes} "${T}"
        LIBS amity_hap_host amity_hap_seams core_fakes
        REGISTRY
        SCENARIOS init init-without-lock lock pairing-window refresh-mdns rename-hostname rename-withdrawal-failure
            rename-announcement-failure remove-pairings remove-pairings-failure stop stop-server-failure stop-failures
            connection-last-used)

    # HomeKit SDK fork
    amity_test(homekit_input_test
        SOURCES "${T}/homekit_input_test.cpp"
            "${HAP}/esp_hap_core/src/esp_hap_pair_common.c" "${HAP}/esp_hap_core/src/esp_hap_pairings.c"
        INCLUDES "${T}/homekit_input_fakes" "${HAP}/esp_hap_core/src/priv_includes")
    set_target_properties(homekit_input_test PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
    set_source_files_properties(
        "${HAP}/esp_hap_core/src/esp_hap_pair_common.c" "${HAP}/esp_hap_core/src/esp_hap_pairings.c"
        PROPERTIES COMPILE_OPTIONS -Wno-unused-parameter)
    amity_test(hap_http_test
        SOURCES "${HAP}/esp_hap_core/src/amity_hap_http.c" "${T}/hap_http_test.c"
        INCLUDES "${T}/hap_http_fakes" "${HAP}/esp_hap_core/src/priv_includes")
    set_target_properties(hap_http_test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    add_library(homekit_platform_httpd OBJECT "${HAP}/esp_hap_platform/src/hap_platform_httpd.c")
    target_include_directories(homekit_platform_httpd PRIVATE "${T}/homekit_platform_fakes" "${HAP}/esp_hap_core/include"
        "${C}/web/include")
    target_compile_options(homekit_platform_httpd PRIVATE -Wno-unused-function)
    target_link_libraries(homekit_platform_httpd PRIVATE strict)
    set_target_properties(homekit_platform_httpd PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    foreach(encryption plain encrypted)
        set(defines)
        if(encryption STREQUAL encrypted)
            set(defines CONFIG_NVS_ENCRYPTION=1)
        endif()
        amity_test(homekit_platform_test_${encryption} PTHREAD
            SOURCES "${HAP}/esp_hap_platform/src/hap_platform_keystore.cpp" "${T}/homekit_platform_test.cpp"
                $<TARGET_OBJECTS:homekit_platform_httpd>
            INCLUDES "${T}/homekit_platform_fakes" "${HAP}/esp_hap_platform/include" "${C}/web/include"
            DEFINES ${defines})
    endforeach()
    amity_python_tests(
        homekit_http_test.py
        homekit_worker_test.py
    )
elseif(AMITY_TEST_TIER STREQUAL sdk)
    amity_test(homekit_refresh_test
        SOURCES "${T}/homekit_refresh_test.cpp" "${C}/amity_hub/system_control.cpp" "${C}/amity_hub/remote_control.cpp"
            "${C}/config_store/system_configuration.cpp" "${C}/config_store/configuration_journal.cpp"
        INCLUDES ${homekit_includes} "${json}"
        LIBS homekit_harness core_fakes hub_service_seams device_settings_seams ble_remote_seams amity_model cjson
            OpenSSL::Crypto
        REGISTRY
        SCENARIOS saved-names cheap-refresh presentation-edits replacement-and-tombstone display-order home-app-edits
            escaped-names edits-in-one-request edits-beside-commands edits-refused rejected-save no-request-id input-selection slot-reuse)

    # The HomeKit HTTP server: the pinned SDK's server and the fork's sessions,
    # with the connection limits of sdkconfig.defaults
    set(homekit_idf "$ENV{IDF_PATH}")
    if(NOT homekit_idf)
        set(homekit_idf "$ENV{HOME}/.espressif/v6.1/esp-idf")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ROOT}/sdkconfig.defaults")
    file(STRINGS "${ROOT}/sdkconfig.defaults" homekit_limits
        REGEX "^CONFIG_(HAP_HTTP_MAX_OPEN_SOCKETS|LWIP_MAX_SOCKETS)=[0-9]+$")
    set(homekit_ip_services "${CMAKE_CURRENT_BINARY_DIR}/homekit_connections_sdk.c")
    add_custom_command(OUTPUT "${homekit_ip_services}"
        COMMAND "${PYTHON3}" "${T}/extract_sdk_functions.py" "${T}/homekit_connections_sdk.json"
            "${homekit_ip_services}" --idf "${ROOT}"
        DEPENDS "${T}/extract_sdk_functions.py" "${T}/homekit_connections_sdk.json"
            "${HAP}/esp_hap_core/src/esp_hap_ip_services.c"
        VERBATIM)
    set(homekit_http "${homekit_idf}/components/esp_http_server")
    set(homekit_connections_includes "${T}/homekit_connections_fakes" "${T}/homekit_fakes" "${T}/core_fakes"
        "${T}" "${homekit_http}/include" "${homekit_http}/src" "${homekit_http}/src/util"
        "${homekit_http}/src/port/esp32" "${homekit_idf}/components/http_parser" "${C}/web" "${C}/web/include"
        "${HAP}/esp_hap_core/src/priv_includes" "${HAP}/esp_hap_core/include" "${HAP}/esp_hap_platform/include"
        "${ROOT}/managed_components/espressif__libsodium/libsodium/src/libsodium/include")
    amity_guarded_httpd(homekit homekit_httpd INCLUDES ${homekit_connections_includes} DEFINES ${homekit_limits})
    add_library(homekit_connections_sdk OBJECT
        "${HAP}/esp_hap_platform/src/hap_platform_httpd.c" "${HAP}/esp_hap_core/src/amity_hap.c"
        "${HAP}/esp_hap_core/src/esp_hap_controllers.c" "${HAP}/esp_hap_core/src/esp_hap_network_io.c"
        "${HAP}/esp_hap_core/src/esp_hap_pair_common.c" "${HAP}/esp_hap_core/src/esp_hap_pair_verify.c"
        "${HAP}/esp_hap_core/src/esp_hap_pairings.c" "${HAP}/esp_hap_core/src/byte_convert.c"
        "${homekit_ip_services}")
    target_include_directories(homekit_connections_sdk PRIVATE ${homekit_connections_includes})
    target_compile_definitions(homekit_connections_sdk PRIVATE ${homekit_limits})
    # The SDK's formats and comparisons assume the target's 32-bit types.
    target_compile_options(homekit_connections_sdk PRIVATE -Wno-format -Wno-pointer-bool-conversion)
    target_link_libraries(homekit_connections_sdk PRIVATE sanitized)
    amity_test(homekit_connections_test PTHREAD
        SOURCES "${T}/homekit_connections_test.cpp" "${C}/web/stall.cpp"
        INCLUDES ${homekit_connections_includes}
        LIBS homekit_connections_sdk ${homekit_httpd} core_fakes
        DEFINES ${homekit_limits}
        REGISTRY
        SCENARIOS idle-strangers oldest-stranger place-of-older pipelined-stranger pipelined-controller
            quietest-controller home-removed controller-removed closed-requests queue-full place-reused
            unread-response unread-identify-paired unread-identify-unpaired slow-heads slow-controller)

    amity_python_tests(
        homekit_crypto_test.py
        homekit_notifications_test.py
        homekit_write_test.py
    )
    amity_host_mbedtls_python_tests(homekit_crypto_test.py)
endif()
