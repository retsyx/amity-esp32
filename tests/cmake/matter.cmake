# Copyright 2026.
# This file is part of Amity-esp32.
# Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
# GNU General Public License as published by the Free Software Foundation, either version 3 of the
# License, or (at your option) any later version.

# Matter, the radio handoff and the consortium network hooks.

# The CHIP fakes: the CHIP task and its stack lock, System Layer timers, and
# strict seams for the SDK calls that answer questions. Tests list
# matter_includes first among their INCLUDES.
if(NOT TARGET amity_matter_fakes)
    add_library(amity_matter_fakes OBJECT "${T}/amity_matter_fakes/amity_matter_fakes.cpp")
    target_include_directories(amity_matter_fakes PRIVATE "${T}/core_fakes" "${T}/amity_matter_fakes" "${T}")
    target_compile_options(amity_matter_fakes PRIVATE ${amity_seam_warnings})
    target_link_libraries(amity_matter_fakes PRIVATE strict)
endif()
set(matter_includes "${T}/core_fakes" "${T}/amity_matter_fakes")

if(AMITY_TEST_TIER STREQUAL standalone)
    amity_test(diagnostics_test SOURCES "${T}/diagnostics_test.cpp" INCLUDES "${C}/amity_matter/include")
    amity_test(apple_fabric_cleanup_test SOURCES "${T}/apple_fabric_cleanup_test.cpp"
        INCLUDES "${C}/amity_matter/include")

    amity_host_compile(apple_fabrics
        SOURCES "${C}/amity_matter/apple_fabrics.cpp"
        INCLUDES ${matter_includes} "${C}/amity_matter/include")
    amity_test(apple_fabrics_test
        SOURCES "${T}/apple_fabrics_test.cpp"
        INCLUDES ${matter_includes} "${C}/amity_matter/include"
        LIBS amity_matter_fakes core_fakes
        REGISTRY
        SCENARIOS stop-fences-queued-work fail-safe-retry cleanup public-functions storage-errors delegate-refused
            scheduling-retry deletion-retry last-home-removed home-committed commit-reschedules pending-fabric-ignored)

    # Clang warns about the CHIP_ERROR returned by the extern "C" link
    # wrappers; GCC, which builds the firmware, accepts them.
    set(radio_includes ${matter_includes} "${T}/radio_control_fakes" "${C}/radio_control/include"
        "${C}/consortium/include" "${C}/amity_system/include" "${C}/ble_remote/include")
    set_source_files_properties("${C}/radio_control/radio_control.cpp" "${T}/radio_matter_handoff_test.cpp"
        PROPERTIES COMPILE_OPTIONS $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-return-type-c-linkage>)
    amity_host_compile(radio_control SOURCES "${C}/radio_control/radio_control.cpp" INCLUDES ${radio_includes})
    amity_test(radio_matter_handoff_test
        SOURCES "${T}/radio_matter_handoff_test.cpp"
        INCLUDES ${radio_includes}
        LIBS amity_matter_fakes core_fakes consortium_runtime_seams ble_remote_seams amity_consortium amity_model
        REGISTRY
        SCENARIOS idle-handoff-candidate idle-handoff-inviter active-denied other-busy stale-disable stale-cleanup
            bounded-timeout shared-budget peripheral-during-disable disable-refused handoff-after-other-owner
            late-cleanup-handoff late-cleanup-release late-cleanup-result late-advertising-cleanup ordinary hold-again
            worker-consumes-disable worker-finishes-cleanup disable-before-disconnect silent-links adding-link
            disconnect-before-disable unrelated-events ip-state-releases ip-state-admits committed-disable-retry
            disable-fences-generation late-peripheral-in-transition expired-workflow disable-before-matter-owns
            invalid-role table-overflow hci-connection-forms hci-minimum-lengths hci-before-delivery
            hci-under-radio-mutex controller-reset start start-failures remote-hooks advertising-refused)

    # Matter setup, remotes and Add Amity sharing one radio. The remote builds
    # on its own fake NimBLE headers, the rest on the consortium's.
    amity_host_compile(radio_sharing_remote
        SOURCES "${T}/radio_sharing_remote.cpp" "${C}/ble_remote/hid_keyboard.cpp" "${C}/ble_remote/siri_remote.cpp"
            "${C}/ble_remote/remote_input.cpp" "${C}/ble_remote/gatt_layout.cpp"
        INCLUDES "${T}/core_fakes" "${T}" "${T}/fakes" "${T}/ble_transport_fakes" "${C}/ble_remote/include"
        DEFINES CONFIG_BT_NIMBLE_ENABLED=1 CONFIG_BT_NIMBLE_ROLE_CENTRAL=1 CONFIG_AMITY_REMOTE_PAIRING_MIN_RSSI=-60
            ${nimble_options})
    set_source_files_properties("${T}/radio_sharing_test.cpp"
        PROPERTIES COMPILE_OPTIONS $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-return-type-c-linkage>)
    amity_test(radio_sharing_test PTHREAD
        SOURCES "${T}/radio_sharing_test.cpp" "${C}/amity_matter/controller.cpp"
        INCLUDES ${matter_includes} "${T}/consortium_gatt_fakes" "${T}/crypto_fakes" ${radio_includes}
            "${C}/consortium" "${C}/amity_matter/include" "${T}"
        LIBS radio_sharing_remote amity_matter_fakes consortium_gatt_fakes consortium_admission_server_seams
            consortium_credentials_seams consortium_runtime_seams core_fakes amity_consortium amity_model
        REGISTRY
        SCENARIOS sleeping-remotes no-remote start-again already-open network-window fail-safe-armed
            disabled-meanwhile opened-meanwhile window-expires phone-connects silent-device-stop silent-device-expiry
            cancel-stuck unpair-during-setup pairing-search pairing-connect pairing-security adding-window
            adding-window-refused adding-window-again adding-scan adding-connect adding-ending adding-released
            adding-cancelled-candidate adding-cancelled-inviter adding-reopened-candidate adding-reopened-inviter)

    # As in the firmware build, the hooks' aggregate initializer may leave the
    # hostname hooks to the assignments that follow it.
    set(network_includes ${matter_includes} "${T}/crypto_fakes" "${C}/amity_matter/include"
        "${C}/consortium/include" "${C}/amity_system/include" "${C}/device_settings/include")
    set_source_files_properties("${C}/amity_matter/consortium_network.cpp" "${T}/consortium_network_test.cpp"
        PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    amity_host_compile(consortium_network
        SOURCES "${C}/amity_matter/consortium_network.cpp"
        INCLUDES ${network_includes})
    amity_test(consortium_network_test PTHREAD
        SOURCES "${T}/consortium_network_test.cpp"
        INCLUDES ${network_includes}
        LIBS amity_matter_fakes core_fakes crypto_fakes consortium_runtime_seams device_settings_seams amity_consortium
            amity_model
        REGISTRY
        SCENARIOS address-at-6s address-at-34900ms immediate-address failed-association absent-callback address-never
            address-at-deadline address-after-deadline single-budget deadline-between-polls remove-failure add-failure
            stored-networks refused commit-and-rollback transaction-busy driver-calls exported-credentials
            replaceable-network abandoned-connect fail-safe-ended hostname-hooks install-failure)

    # The CHIP-free controller logic of amity_matter, built against a port the
    # test implements.
    set(controller_includes "${T}/core_fakes" "${C}/amity_matter/include" "${C}/radio_control/include"
        "${C}/consortium/include")
    amity_host_compile(matter_controller SOURCES "${C}/amity_matter/controller.cpp" INCLUDES ${controller_includes})
    amity_test(matter_controller_test PTHREAD RACE
        SOURCES "${T}/matter_controller_test.cpp"
        INCLUDES ${controller_includes}
        LIBS core_fakes
        REGISTRY
        SCENARIOS before-start coalesced playback-ends refused-publication reentrant-publication revoked-publication
            revoked-retry input-list fenced-entry-points volume-steps enrollment enrollment-fenced
            replaceable-network revocation revocation-before-start revocation-during-startup open-commissioning
            open-commissioning-open open-commissioning-busy open-commissioning-twice)
elseif(AMITY_TEST_TIER STREQUAL sdk)
    # Amity's network change on the pinned SDK's Wi-Fi driver, whose functions
    # are cut with #line directives that name their SDK files.
    if(DEFINED ENV{ESP_MATTER_PATH})
        set(matter_sdk "$ENV{ESP_MATTER_PATH}")
    else()
        set(matter_sdk "$ENV{HOME}/.espressif/v6.1/esp-matter")
    endif()
    set(matter_sdk "${matter_sdk}/connectedhomeip/connectedhomeip")
    set(matter_sdk_functions "${CMAKE_CURRENT_BINARY_DIR}/matter_wifi_driver_sdk.cpp")
    add_custom_command(OUTPUT "${matter_sdk_functions}"
        COMMAND "${PYTHON3}" "${T}/extract_sdk_functions.py" "${T}/matter_wifi_driver_sdk.json"
            "${matter_sdk_functions}" --idf "${matter_sdk}"
        DEPENDS "${T}/extract_sdk_functions.py" "${T}/matter_wifi_driver_sdk.json"
            "${matter_sdk}/src/platform/ESP32/NetworkCommissioningDriver.cpp"
            "${matter_sdk}/src/platform/ESP32/ESP32Utils.cpp"
        VERBATIM)
    set_source_files_properties("${T}/matter_network_change_test.cpp"
        PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    set_source_files_properties("${matter_sdk_functions}" PROPERTIES COMPILE_OPTIONS -Wno-unused-parameter)
    amity_test(matter_network_change_test PTHREAD
        SOURCES "${T}/matter_network_change_test.cpp" "${matter_sdk_functions}" "${C}/amity_matter/controller.cpp"
        INCLUDES ${matter_includes} "${T}/crypto_fakes" "${T}" "${C}/amity_matter/include" "${C}/consortium/include"
            "${C}/amity_system/include" "${C}/device_settings/include" "${C}/radio_control/include"
        LIBS amity_matter_fakes core_fakes crypto_fakes consortium_runtime_seams device_settings_seams amity_consortium
            amity_model
        REGISTRY
        SCENARIOS another-network abandoned abandoned-connecting session-ends-during-add power-loss connected
            briefly-away new-password paired-home first-network no-backup)
    unset(matter_sdk)
    unset(matter_sdk_functions)
endif()
