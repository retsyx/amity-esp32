# Copyright 2026.
# This file is part of Amity-esp32.
# Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
# GNU General Public License as published by the Free Software Foundation, either version 3 of the
# License, or (at your option) any later version.

# Tests that belong to no other area.
if(AMITY_TEST_TIER STREQUAL standalone)
    # Storage and device settings
    amity_test(config_store_test
        SOURCES "${C}/config_store/config_store.cpp" "${T}/config_store_test.cpp"
        INCLUDES "${T}/reset_fakes" "${C}/config_store/include")
    amity_test(identity_journal_test
        SOURCES "${T}/identity_journal_test.cpp"
        INCLUDES "${C}/config_store/include" "${C}/amity_system/include")
    amity_test(reset_button_test
        SOURCES "${C}/device_settings/reset_button.cpp" "${T}/reset_button_test.cpp"
        INCLUDES "${T}/reset_fakes" "${C}/amity_system/include" "${C}/device_settings/include")
    amity_test(reset_button_interrupt_test
        SOURCES "${C}/device_settings/reset_button.cpp" "${T}/reset_button_interrupt_test.cpp"
        INCLUDES "${T}/reset_button_fakes" "${T}/reset_fakes" "${C}/amity_system/include"
            "${C}/device_settings/include"
        SCENARIOS idle boot-held hold short cancel boot-release-hold latched-edge retry
            allocation-failure shared-service-failure handler-failure setup-short setup-before-three-seconds
            setup-three-seconds setup-release-bounce setup-press-bounce-short setup-press-bounce-three-seconds
            setup-before-reset setup-reset-release setup-after-reset setup-long setup-boot-held)
    amity_test(physical_address_test
        SOURCES "${T}/physical_address_test.cpp"
        INCLUDES "${C}/amity_system/include" "${C}/device_settings/include")
    amity_test(device_settings_test
        SOURCES "${C}/device_settings/device_settings.cpp" "${T}/device_settings_test.cpp"
        INCLUDES "${T}/device_settings_fakes" "${T}/reset_fakes" "${T}/cec_hub_fakes" "${C}/amity_system/include"
            "${C}/device_settings/include" "${C}/config_store/include")
    amity_test(adapter_settings_test
        SOURCES "${C}/system_services/adapter_settings.cpp" "${C}/device_settings/device_settings.cpp"
            "${T}/adapter_settings_test.cpp"
        INCLUDES "${T}/adapter_settings_fakes" "${T}/device_settings_fakes" "${T}/reset_fakes" "${T}/cec_hub_fakes"
            "${T}/cohort_fakes" "${C}/system_services/include" "${C}/device_settings/include"
            "${C}/config_store/include" "${C}/consortium/include" "${C}/amity_system/include"
        LIBS amity_model amity_consortium)
    amity_test(member_removal_reset_test
        SOURCES "${C}/system_services/member_removal.cpp" "${C}/device_settings/factory_reset.cpp"
            "${T}/member_removal_reset_test.cpp"
        INCLUDES "${T}/member_removal_fakes" "${T}/reset_fakes" "${T}/cohort_fakes" "${C}/system_services/include"
            "${C}/device_settings/include" "${C}/config_store/include" "${C}/amity_system/include"
            "${C}/consortium/include"
        LIBS amity_model)
    amity_test(factory_credentials_test
        SOURCES "${T}/factory_credentials_test.cpp"
        INCLUDES "${C}/amity_system/include" "${C}/device_settings/include"
        ARGS "${ROOT}/amity-provision/testdata/factory-v3.hex")
    amity_test(factory_reset_test
        SOURCES "${C}/device_settings/factory_reset.cpp" "${T}/factory_reset_test.cpp"
        INCLUDES "${T}/reset_fakes" "${C}/amity_system/include" "${C}/device_settings/include")
    amity_python_tests(
        board_profile_config_test.py
        hardware_capacity_test.py
    )

    # Activities, HDMI-CEC and the hub
    set(hub_includes "${T}/cec_hub_fakes" "${C}/amity_system/include" "${C}/config_store/include"
        "${C}/cec/include" "${C}/amity_hub/include")
    amity_test(cec_hub_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${T}/cec_hub_test.cpp"
        INCLUDES "${C}/amity_system/include" "${C}/config_store/include" "${C}/cec/include"
            "${C}/amity_hub/include")
    foreach(test cec_hub_commit_test cec_front_physical_test cec_hub_settling_test owned_hub_test
            owned_configuration_revision_test cec_scan_policy_test owned_source_theft_test
            owned_hub_settling_test device_announcement_test native_ports_test)
        amity_test(${test}
            SOURCES "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/${test}.cpp"
            INCLUDES ${hub_includes}
            LIBS amity_model)
    endforeach()
    amity_test(local_activity_step_test
        SOURCES "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/local_activity_step_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS settings-commit ipc-full ipc-slots fifo-full-drop wires-full-drop display-other-adapter source-other-adapter reaction-frame
            authority-loss authority-kept lookup-waiter-first lookup-step-first route-policy audio-key-released audio-key-held
            audio-key-held-deferred press-lookup-keys press-lookup-repair press-lookup-selection
            lookup-choice-same lookup-choice-other lookup-choice-no-source lookup-choice-off lookup-choice-repair)
    amity_test(source_policy_wire_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/source_policy_wire_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS current-at-once display-asks-questions source-announces-itself source-announces-itself-during-lookup one-amity
            two-isolating-adapters two-amities foreign-player no-cec-source)
    target_compile_options(source_policy_wire_test PRIVATE -O2) # Hours of modelled wire time.
    amity_test(scan_command_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/scan_command_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS start off before-the-first-scan-ends off-at-boot no-address-left held-volume another-tv volume-at-boot
            unused-ports settings-after-off activity-after-off off-replaced)
    target_compile_options(scan_command_test PRIVATE -O2) # Minutes of modelled wire time.
    amity_test(source_theft_wire_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/source_theft_wire_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS one-theft two-thieves adapters-without-ids source-heard-twice path-through-two-adapters display-is-the-switch
            switch-ahead-of-an-adapter switch-shares-its-name same-name-on-another-wire display-shows-something-else
            displays-on-one-receiver adapter-takes-over-an-address two-players-on-one-input receiver-announces-itself
            receiver-announces-its-power-on receiver-announces-itself-in-a-scan amities-named-like-equipment
            scan-with-such-names request-from-the-last-activity everything-answers-the-switch
            switch-box-announces-itself display-on-the-receivers-line player-with-something-behind-it during-a-start
            quick-second-choice second-choice-for-another-amity second-choice-of-three-amities third-amity-is-late during-a-scan while-off
            source-answers-before-the-news off-before-the-source-answers
            selection-arrives-late member-is-out-of-reach one-of-two-members-is-lost thief-after-a-request main-restarts-before-a-choice
            source-behind-a-switch source-goes-to-standby switch-ahead-of-the-source-announces-itself quick-second-choice-behind-a-switch
            source-without-an-address)
    target_compile_options(source_theft_wire_test PRIVATE -O2) # Hours of modelled wire time.
    amity_test(main_reboot_member_test
        SOURCES "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/main_reboot_member_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS one-adapter one-adapter-hold two-adapters unreferenced-adapter roster-only reselect-after-forced-standby
            member-settings shared-after-forced-standby reboot-mid-recipe standby-after-reboot unconfigured-context dropped-equipment
            outage-keeps-activity release-before-adoption context-during-repair connection-lost-before-start)
    amity_test(shared_equipment_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/shared_equipment_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS one-tv-one-amity one-tv-two-amities several-adapters receiver-ahead-and-behind started-soon-after tv-and-projector
            two-rooms what-shows-one-wire identical-receivers twice-in-one-activity repeated member-returns off-while-member-away adapter-moves remembered
            evidence-lost edited remembered-name-not-saved on-again-soon selected-twice main-restarts chosen-before-member-is-back member-removed)
    target_compile_options(shared_equipment_test PRIVATE -O2) # Hours of modelled wire time.
    amity_test(address_claim_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/address_claim_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS one-display display-gets-power nothing-attached plugged-in-later used-while-claiming displays-on-one-receiver
            every-adapter-knows-the-display introduced-before-the-scan asked-before-the-address display-line-in-use devices-talk-to-each-other each-device-asked-once tv-called-tv separate-displays falls-quiet isolating-adapters-fall-quiet
            timer-held-up-in-a-claim timer-held-up-in-a-scan answer-lost-in-a-scan line-busy-in-a-claim line-busy-in-a-scan line-busy-between-two-polls
            polls-repeated-with-an-end)
    target_compile_options(address_claim_test PRIVATE -O2) # Hours of modelled wire time.
    amity_test(osd_name_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/osd_name_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS its-hostname every-adapter-has-it renamed-while-running becomes-the-main display-falls-quiet asked-before-the-name not-known-yet
            asked-by-the-scan silent-in-a-scan address-of-an-amity-that-left no-amity-replaces-another device-with-the-name-of-an-amity theft-waits-for-the-vendor-id
            announced-while-off request-before-the-vendor-id answer-before-the-vendor-id switch-told-before-the-vendor-id
            address-waits-for-the-vendor-id activity-with-such-a-device reported-by-another-amity)
    target_compile_options(osd_name_test PRIVATE -O2) # Hours of modelled wire time.
    amity_test(adapter_address_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/adapter_address_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS found-by-a-start announced-later player-before-receiver corrected-report stays-after-detection during-an-activity source-ahead-of-the-adapter
            on-an-added-amity guess-of-another-adapter receiver-stays several-consoles receiver-later console-wakes one-receiver-through-two-adapters
            display-without-address two-displays-without-address default-withdrawn-during-an-activity default-in-use)
    target_compile_options(adapter_address_test PRIVATE -O2) # Hours of modelled wire time.
    amity_test(activity_sequence_test
        SOURCES "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${C}/ble_remote/remote_input.cpp"
            "${C}/ble_remote/siri_remote.cpp" "${T}/activity_sequence_test.cpp"
        INCLUDES ${hub_includes} "${C}/ble_remote/include"
        LIBS amity_model)
    amity_test(cec_activity_sequence_test
        SOURCES "${C}/amity_hub/hub.cpp" "${T}/cec_activity_sequence_test.cpp"
        INCLUDES "${T}/cec_hub_fakes" "${C}/amity_system/include" "${C}/cec/include" "${C}/amity_hub/include"
        LIBS amity_model)
    amity_test(addressing_test
        SOURCES "${T}/addressing_test.cpp"
        INCLUDES "${C}/amity_system/include"
        LIBS amity_model)
    amity_test(cec_runtime_test
        SOURCES "${C}/cec/engine.cpp" "${C}/cec/scheduler.cpp" "${T}/cec_runtime_test.cpp"
        INCLUDES "${C}/amity_system/include" "${C}/cec/include")
    amity_test(cec_waveform_test REGISTRY
        SOURCES "${C}/cec/engine.cpp" "${T}/cec_waveform_test.cpp"
        INCLUDES "${C}/cec/include"
        SCENARIOS start-together long-acknowledgement timing-limits disturbed-bit free-after-signal ignored-signal no-false-signal
            signalled-by-another)
    target_compile_options(cec_waveform_test PRIVATE -O2) # Minutes of modelled wire time.
    amity_test(cec_runtime_driver_test
        SOURCES "${C}/cec/engine.cpp" "${C}/cec/scheduler.cpp" "${C}/cec/bus.cpp" "${T}/cec_runtime_driver_test.cpp"
        INCLUDES "${T}/cec_runtime_fakes" "${C}/amity_system/include" "${C}/cec/include")

    amity_test(lost_collision_test
        SOURCES "${C}/cec/engine.cpp" "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${T}/lost_collision_test.cpp"
        INCLUDES ${hub_includes}
        LIBS amity_model
        SCENARIOS held-volume power-on scan)
    target_compile_options(lost_collision_test PRIVATE -O2) # Minutes of modelled wire time.

    # Bluetooth remotes
    amity_test(ble_keyboard_test
        SOURCES "${C}/ble_remote/hid_keyboard.cpp" "${C}/ble_remote/atomic_remote.cpp"
            "${C}/ble_remote/remote_input.cpp" "${T}/ble_keyboard_test.cpp"
        INCLUDES "${C}/ble_remote/include")
    amity_test(ble_controller_test
        SOURCES "${C}/ble_remote/atomic_remote.cpp" "${C}/ble_remote/remote_input.cpp" "${T}/ble_controller_test.cpp"
        INCLUDES "${C}/ble_remote/include")
    amity_test(siri_remote_test
        SOURCES "${C}/ble_remote/siri_remote.cpp" "${C}/ble_remote/remote_input.cpp" "${T}/siri_remote_test.cpp"
        INCLUDES "${C}/ble_remote/include")
    amity_test(remote_input_test
        SOURCES "${T}/remote_input_test.cpp" "${C}/ble_remote/atomic_remote.cpp" "${C}/ble_remote/siri_remote.cpp"
            "${C}/ble_remote/remote_input.cpp"
        INCLUDES "${C}/ble_remote/include")
    amity_test(key_sequence_test SOURCES "${T}/key_sequence_test.cpp" INCLUDES "${ROOT}/main")
    amity_test(pairing_policy_test SOURCES "${T}/pairing_policy_test.cpp" INCLUDES "${C}/ble_remote/include")
    amity_test(gatt_layout_test
        SOURCES "${C}/ble_remote/gatt_layout.cpp" "${T}/gatt_layout_test.cpp"
        INCLUDES "${C}/ble_remote/include")
    amity_test(battery_status_test SOURCES "${T}/battery_status_test.cpp" INCLUDES "${C}/ble_remote/include")
    set(ble_transport_sources "${T}/ble_transport_test.cpp" "${C}/ble_remote/hid_keyboard.cpp"
        "${C}/ble_remote/siri_remote.cpp" "${C}/ble_remote/remote_input.cpp" "${C}/ble_remote/gatt_layout.cpp")
    amity_test(ble_transport_test
        SOURCES ${ble_transport_sources}
        INCLUDES "${T}/ble_transport_fakes" "${C}/ble_remote/include"
        DEFINES ${nimble_options}
        SCENARIOS unpair-privacy unpair-privacy-cancel unpair-privacy-error unpair-privacy-connected
            unpair-during-setup unpair-during-setup-connected
            pairing-cleanup-privacy pairing-cleanup-privacy-error pairing-disconnected-privacy
            pairing-disconnected-before-security pairing-resolved-identity-error pairing-resolved-random-error
            pairing-cleanup-retry pairing-retry-establishment pairing-retry-supervision pairing-retry-unencrypted
            pairing-retry-exhausted pairing-retry-refusal pairing-retry-deadline pairing-retry-search-end
            pairing-retry-late-remote pairing-retry-connect-timeout pairing-retry-setup-failure
            pairing-retry-cleanup-failure
            key-refused key-refused-then-other-error key-refused-beside-other key-refused-unpair-pair key-gone
            pairing-claims-saved-remote pairing-claims-connected-remote pairing-claims-any-remote pair-again-after-reset
            other-link-pairs remote-renews-key remote-renews-gone-key stop-pairing-late-keys pairing-failure-late-keys
            key-store-full key-store-full-half-keys key-store-full-pair-again key-store-full-error key-store-fills
            key-gone-while-listening key-refused-asks-first key-refused-beside-other-asks-first
            pairing-key-refused-early pairing-key-refused-late pairing-stale-result-late
            absence success unpair unpair-delete-error unpair-storage-error
            unpair-before-completion unpair-pairing unpair-cancel-error connect-error async-error
            discovery-error disconnect-before-setup unreported-link-lost reconnect-backoff host-reset pairing
            pairing-mid-turn pairing-while-paused stop-pairing-unstarted stop-pairing-pair-again
            saved-list-open-error saved-list-read-error saved-list-unknown-format
            unsaved-bond unsaved-bond-alone unsaved-bond-advertising saved-bonds-at-start
            stop-pairing-storing-keys stop-pairing-storing-keys-matter stop-pairing-saved storing-keys-beside-sleeping
            stop-pairing-search stop-pairing-connect stop-pairing-security stop-pairing-closing-reasons saved-layout disconnect-held-key
            changed-layout lost-layout-validation layout-without-hash short-reports long-reports long-reports-raised
            mtu-refused mtu-unanswered idle-link idle-link-battery-read idle-link-battery-notified
            two-remotes remote-keeps-index unpair-one-keeps-other
            unpair-beside-sleeping unpair-first-order pairing-full pairing-while-connected
            pairing-resumes-background restart-order earlier-firmware-bond remote-backoff unpair-while-searching reconnect-setup-loss
            reconnect-remote-asks-first reconnect-encryption-fails reconnect-encryption-stuck
            pairing-remote-asks-first pairing-remote-asks-first-fails pairing-remote-asks-first-stale-bond late-due)
    amity_test(ble_transport_no_privacy_test
        SOURCES ${ble_transport_sources}
        INCLUDES "${T}/ble_transport_fakes" "${C}/ble_remote/include"
        DEFINES ${nimble_options} MYNEWT_VAL_BLE_HS_PVCY=0
        SCENARIOS unpair-no-privacy)

    # Release tooling
    amity_python_tests(
        release_hardware_test.py
        release_scripts_test.py
    )

    # Setup tool
    amity_command_test(provisioning_go_test "${GO}" test ./...)
    amity_command_test(provisioning_go_vet "${GO}" vet ./...)
    amity_command_test(provisioning_tool_build "${GO}" build -o "${CMAKE_BINARY_DIR}/bin/amity-provision-test" .)
    set_tests_properties(provisioning_go_test provisioning_go_vet provisioning_tool_build PROPERTIES
        WORKING_DIRECTORY "${ROOT}/amity-provision"
        ENVIRONMENT "GOCACHE=${ROOT}/.cache/go-build;GOMODCACHE=${ROOT}/.cache/go-mod")
    set_tests_properties(provisioning_tool_build PROPERTIES FIXTURES_SETUP provisioning_tool)
    # The terminal prompt needs a pseudo-terminal, which the Go tests cannot open.
    amity_command_test(provisioning_prompt.py "${PYTHON3}" -S "${T}/provisioning_prompt.py"
        "${CMAKE_BINARY_DIR}/bin/amity-provision-test")
    set_tests_properties(provisioning_prompt.py PROPERTIES FIXTURES_REQUIRED provisioning_tool)

    # Network diagnostics
    amity_python_tests(
        wifi_signal_test.py
    )

    # Scenario test support. The WILL_FAIL tests are the cases that must fail.
    amity_test(scenario_main_test PTHREAD RACE
        SOURCES "${T}/scenario_main_test.cpp"
        REGISTRY
        SCENARIOS checks threads no-checks failed-check finisher-failure)
    amity_command_test(scenario_main_test.unknown-scenario scenario_main_test unknown)
    amity_command_test(scenario_main_test.unregistered-scenario
        scenario_main_test --verify-scenarios checks threads no-checks failed-check)
    amity_command_test(scenario_main_test.missing-scenario
        scenario_main_test --verify-scenarios checks threads no-checks failed-check finisher-failure missing)
    set_tests_properties(scenario_main_test.no-checks scenario_main_test.failed-check
        scenario_main_test.unknown-scenario scenario_main_test.unregistered-scenario
        scenario_main_test.missing-scenario PROPERTIES WILL_FAIL TRUE)
    set_tests_properties(scenario_main_test.finisher-failure PROPERTIES
        PASS_REGULAR_EXPRESSION "a finisher found unused input")

    # Shared SDK fakes. The scenarios with a pass expression are the cases that must fail.
    amity_test(core_fakes_test PTHREAD RACE
        SOURCES "${T}/core_fakes_test.cpp"
        INCLUDES "${T}/core_fakes"
        LIBS core_fakes
        REGISTRY
        SCENARIOS clock-timers periodic-timer timer-failures delay-leave task-records task-return
            task-caps-mismatch static-queue queue-timeouts semaphores mutex-ownership timer-wakes-wait
            blocking-threads endless-wait notifications logs restart-and-checks heap strict-seam
            seam-behaviour critical-sections wait-in-critical-section unused-failure app-description)
    set_tests_properties(core_fakes_test.task-return PROPERTIES
        PASS_REGULAR_EXPRESSION "task returns returned from its function without deleting itself")
    set_tests_properties(core_fakes_test.task-caps-mismatch PROPERTIES
        PASS_REGULAR_EXPRESSION "task caps was created with capabilities but deleted with vTaskDelete")
    set_tests_properties(core_fakes_test.endless-wait PROPERTIES
        PASS_REGULAR_EXPRESSION "an endless wait on a semaphore that nothing in this thread can end")
    set_tests_properties(core_fakes_test.strict-seam PROPERTIES
        PASS_REGULAR_EXPRESSION "seam heap_caps_get_free_size was called without a behaviour")
    set_tests_properties(core_fakes_test.wait-in-critical-section PROPERTIES
        PASS_REGULAR_EXPRESSION "xSemaphoreTake with a wait inside a critical section")
    set_tests_properties(core_fakes_test.unused-failure PROPERTIES
        PASS_REGULAR_EXPRESSION "scripted failures were never used: task creations allocations")
    amity_test(httpd_fake_test
        SOURCES "${T}/httpd_fake_test.cpp"
        INCLUDES "${T}/core_fakes" "${T}/web_request_fakes"
        LIBS httpd_fake
        REGISTRY
        SCENARIOS request-reads header-lookup response-head chunked send-after-send asynchronous
            complete-original handlers wildcard-seam)
    set_tests_properties(httpd_fake_test.send-after-send PROPERTIES
        PASS_REGULAR_EXPRESSION "httpd_resp_send after the response head was sent")
    set_tests_properties(httpd_fake_test.complete-original PROPERTIES
        PASS_REGULAR_EXPRESSION "httpd_req_async_handler_complete of a request that is not an asynchronous copy")

    # Strict seams for firmware files a harness does not build
    amity_test(component_seams_test
        SOURCES "${T}/component_seams_test.cpp"
        INCLUDES "${T}/core_fakes" "${T}/crypto_fakes" "${T}/web_request_fakes" "${C}/consortium"
            "${C}/consortium/include" "${C}/amity_system/include" "${C}/device_settings/include"
            "${C}/system_services/include" "${C}/network_diagnostics/include" "${C}/web/include"
            "${C}/config_store/include" "${C}/amity_hub/include" "${C}/cec/include" "${C}/amity_matter/include"
            "${C}/amity_homekit/include" "${C}/ble_remote/include" "${C}/radio_control/include"
            "${C}/web_admin/include"
        LIBS ${amity_component_seams} core_fakes crypto_fakes httpd_fake amity_model amity_consortium
        REGISTRY
        SCENARIOS complete strict runtime credentials services settings web system-control radios)
    set_tests_properties(component_seams_test.strict PROPERTIES
        PASS_REGULAR_EXPRESSION "seam amity::consortium::runtime_status was called without a behaviour")

    # Python tests that read code from several areas
    amity_python_tests(
        controller_integration_test.py
        hostname_services_test.py
        matter_input_names_test.py
        matter_state_publication_test.py
        matter_step_command_test.py
    )

    # Python tests that read firmware sources
    amity_python_tests(
        slicing_ratchet_test.py
    )
elseif(AMITY_TEST_TIER STREQUAL sdk)
    # Configuration, synchronization and the system remote control
    set(configuration_includes "${json}" "${T}/reset_fakes" "${C}/config_store/include" "${C}/amity_system/include")
    set(configuration_sources "${C}/config_store/system_configuration.cpp"
        "${C}/config_store/configuration_journal.cpp")
    foreach(test system_configuration_test configuration_replacement_test activity_editor_test)
        set(sources ${configuration_sources} "${C}/config_store/configuration_replacement.cpp" "${T}/${test}.cpp")
        if(test STREQUAL activity_editor_test)
            list(APPEND sources "${C}/web_admin/activity_editor_model.cpp")
        endif()
        set(arguments)
        if(test STREQUAL system_configuration_test)
            set(arguments ARGS "${ROOT}/example-config.json")
        endif()
        amity_test(${test}
            SOURCES ${sources}
            INCLUDES ${configuration_includes} "${C}/system_sync/include" "${C}/consortium/include"
            LIBS amity_model cjson OpenSSL::Crypto
            ${arguments})
    endforeach()
    # Rename only this translation unit's digest entry point; the test wrapper
    # calls the real SHA256 whenever the selected failure is not reached.
    add_library(configuration_failure_storage OBJECT "${C}/config_store/system_configuration.cpp")
    target_include_directories(configuration_failure_storage PRIVATE ${configuration_includes} "${T}/fakes")
    target_compile_definitions(configuration_failure_storage PRIVATE SHA256=amity_failure_sha256)
    target_link_libraries(configuration_failure_storage PRIVATE strict OpenSSL::Crypto)
    amity_test(configuration_failure_test
        SOURCES "${C}/config_store/configuration_journal.cpp" "${T}/configuration_failure_test.cpp"
            $<TARGET_OBJECTS:configuration_failure_storage>
        INCLUDES ${configuration_includes}
        LIBS amity_model cjson OpenSSL::Crypto)
    amity_test(system_sync_protocol_test PTHREAD
        SOURCES ${configuration_sources} "${T}/system_sync_protocol_test.cpp"
        INCLUDES "${json}" "${T}/system_sync_fakes" "${T}/cec_hub_fakes" "${T}/reset_fakes"
            "${C}/config_store/include" "${C}/amity_system/include" "${C}/system_sync/include"
            "${C}/consortium/include"
        LIBS amity_model amity_consortium cjson OpenSSL::Crypto)
    amity_test(system_remote_control_test
        SOURCES "${C}/amity_hub/hub.cpp" "${C}/amity_hub/hub_service.cpp" "${C}/amity_hub/system_control.cpp"
            "${C}/amity_hub/remote_control.cpp" ${configuration_sources} "${T}/system_remote_control_test.cpp"
        INCLUDES "${json}" "${T}/cec_hub_fakes" "${C}/config_store/include" "${C}/cec/include"
            "${C}/amity_hub/include" "${C}/amity_system/include" "${C}/web_admin" "${C}/web_admin/include"
        DEFINES SHA256=amity_test_sha256
        LIBS amity_model cjson OpenSSL::Crypto)
    amity_python_tests(
        json_memory_test.py
        membership_capacity_api_test.py
        production_profile_test.py
        system_nvs_budget_test.py
        system_peer_record_test.py
    )

    # The shared SDK fakes against the pinned SDK headers
    amity_python_tests(
        sdk_fake_parity_test.py
    )
endif()
