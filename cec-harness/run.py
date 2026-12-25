#!/usr/bin/env python3
"""Run Amity functional tests on the Pi CEC harness."""

from amity_harness.runner import main, prepare_main, reset_main
from functional_tests.activity import (test_activity, test_activity_without_status_replies,
                                       test_activity_no_display, test_activity_switch_input,
                                       test_activity_without_receiver, test_activity_without_receiver_secondary,
                                       test_activity_nondefault_inputs,
                                       test_activity_manual_component,
                                       test_activity_manual_component_secondary,
                                       test_activity_same_osd_locations,
                                       test_activity_unselected_equipment_announcement,
                                       test_activity_keys, test_activity_keys_secondary)
from functional_tests.activity_start import test_activity_start_traffic
from functional_tests.qualified_names import test_qualified_names
from functional_tests.missing_equipment import test_missing_equipment
from functional_tests.source_without_address import test_source_without_address
from functional_tests.equipment_fields import test_equipment_audio_after_switch, test_equipment_display_after_audio
from functional_tests.removal_cascade import test_removal_cascade, test_removal_replacement
from functional_tests.amity_replacement import (test_amity_replacement, test_amity_replacement_same_amity,
                                                test_amity_replacement_same_equipment)
from functional_tests.default_physical_address import (
    test_default_physical_address_local, test_default_physical_address_local_scanned,
    test_default_physical_address_remote, test_default_physical_address_remote_scanned)
from functional_tests.ble_keyboard import (test_ble_keyboard_lifecycle, test_ble_keyboard_local,
                                         test_ble_keyboard_remote, test_ble_keyboard_early_link_loss,
                                         test_ble_keyboard_two_remotes, test_ble_keyboard_battery_cycles)
from functional_tests.held_button import test_held_button_local, test_held_button_remote
from functional_tests.keyboard_layouts import test_keyboard_page_last, test_keyboard_pointer
from functional_tests.lost_remote import (test_remote_forgot_pairing, test_remote_imitated,
                                          test_two_remotes_one_forgot_pairing)
from functional_tests.abandoned_search import test_abandoned_search
from functional_tests.stopped_search import test_stopped_search
from functional_tests.matter import test_matter_accessory_local, test_matter_accessory_remote
from functional_tests.matter_pairing import (test_matter_pairing_remote_asleep, test_matter_pairing_one_remote_asleep,
                                             test_matter_pairing_unpair_remote, test_matter_pairing_silent_device,
                                             test_matter_setup_at_boot_paired_remote)
from functional_tests.matter_playback import test_matter_playback_state
from functional_tests.lost_playback_press import test_lost_playback_press
from functional_tests.matter_setup_after_add import test_matter_setup_after_add
from functional_tests.homekit import test_homekit_accessory_local, test_homekit_accessory_remote
from functional_tests.homekit_devices import test_homekit_devices
from functional_tests.homekit_names import test_homekit_edits_in_one_request, test_homekit_names
from functional_tests.homekit_stalled import (test_homekit_slow_request, test_homekit_unread_answers,
                                              test_homekit_vanished_device)
from functional_tests.homekit_power_input import test_homekit_power_and_input
from functional_tests.volume_steps import (test_homekit_volume_burst, test_homekit_volume_reversal,
                                           test_matter_volume_step_size, test_matter_volume_step_zero)
from functional_tests.home_inputs import test_home_inputs_after_sixteen_activities
from functional_tests.backup_restore import test_backup_restore_after_factory_reset
from functional_tests.add_amity import (test_add_amity, test_add_amity_after_factory_reset,
                                        test_add_amity_beside_silent_device)
from functional_tests.hdmi_scan import test_hdmi_scan
from functional_tests.hdmi_scan_traffic import test_hdmi_scan_traffic
from functional_tests.usb_reboot import test_usb_reboot
from functional_tests.http_redirect import test_http_redirect
from functional_tests.silent_connections import test_silent_connections
from functional_tests.member_reboot import test_activity_member_reboot
from functional_tests.main_reboot import test_activity_main_reboot
from functional_tests.main_absence import test_main_absence
from functional_tests.hostname import test_hostname_local, test_hostname_consortium
from functional_tests.firmware_upgrade import (
    test_firmware_abandoned, test_firmware_save, test_firmware_upgrade, test_firmware_upgrade_main4,
)
from functional_tests.reply_timing import test_reply_timing
from functional_tests.source_theft import (test_source_theft, test_source_theft_isolated,
                                           test_source_theft_isolated_local)
from functional_tests.dual_display import test_dual_display, test_dual_display_local
from functional_tests.shared_wire import (test_shared_wire, test_shared_wire_consortium, test_shared_wire_quick_choice,
                                          test_shared_wire_theft, test_shared_wire_theft_behind_switch,
                                          test_shared_wire_theft_consortium)
from functional_tests.split_theater import test_split_theater_main_source, test_split_theater_member_source
from functional_tests.soak import test_soak
from functional_tests.consortium import (
    test_consortium, test_consortium_three_duts, test_consortium_four_duts,
    test_consortium_four_duts_main4)

if __name__ == "__main__":
    raise SystemExit(main({"hdmi_scan": test_hdmi_scan,
                           "hdmi_scan_traffic": test_hdmi_scan_traffic,
                           "reply_timing": test_reply_timing,
                           "usb_reboot": test_usb_reboot,
                           "http_redirect": test_http_redirect,
                           "silent_connections": test_silent_connections,
                           "matter": (test_matter_accessory_local, test_matter_accessory_remote),
                           "matter_playback": test_matter_playback_state,
                           "lost_playback_press": test_lost_playback_press,
                           "matter_setup_after_add": test_matter_setup_after_add,
                           "homekit": (test_homekit_accessory_local, test_homekit_accessory_remote),
                           "homekit_devices": test_homekit_devices,
                           "homekit_stalled": (test_homekit_slow_request, test_homekit_vanished_device,
                                               test_homekit_unread_answers),
                           "homekit_power_input": test_homekit_power_and_input,
                           "homekit_names": (test_homekit_names, test_homekit_edits_in_one_request),
                           "volume_steps": (test_matter_volume_step_size, test_matter_volume_step_zero,
                                            test_homekit_volume_burst, test_homekit_volume_reversal),
                           "saved_configuration": (test_home_inputs_after_sixteen_activities,
                                                   test_backup_restore_after_factory_reset),
                           "activity_member_reboot": test_activity_member_reboot,
                           "activity_main_reboot": test_activity_main_reboot,
                           "main_absence": test_main_absence,
                           "activity": (test_activity, test_activity_without_status_replies, test_activity_no_display,
                                        test_activity_without_receiver, test_activity_without_receiver_secondary,
                                        test_activity_nondefault_inputs,
                                        test_activity_switch_input,
                                        test_activity_manual_component,
                                        test_activity_manual_component_secondary,
                                        test_activity_same_osd_locations,
                                        test_activity_unselected_equipment_announcement,
                                        test_activity_keys, test_activity_keys_secondary),
                           "activity_start_traffic": test_activity_start_traffic,
                           "source_theft": test_source_theft,
                           "add_amity": (test_add_amity, test_add_amity_beside_silent_device,
                                         test_add_amity_after_factory_reset),
                           "consortium": test_consortium,
                           "consortium_three_duts": test_consortium_three_duts,
                           "consortium_four_duts": test_consortium_four_duts,
                           "hostname": (test_hostname_local, test_hostname_consortium),
                           "dual_display": (test_dual_display, test_dual_display_local),
                           "split_theater": (test_split_theater_main_source, test_split_theater_member_source),
                           "source_theft_isolated": (test_source_theft_isolated,
                                                     test_source_theft_isolated_local),
                           "shared_wire": (test_shared_wire, test_shared_wire_consortium),
                           "shared_wire_theft": (test_shared_wire_theft, test_shared_wire_theft_consortium,
                                                 test_shared_wire_theft_behind_switch),
                           "shared_wire_quick_choice": test_shared_wire_quick_choice,
                           "qualified_names": test_qualified_names,
                           "missing_equipment": test_missing_equipment,
                           "source_without_address": test_source_without_address,
                           "equipment_fields": (test_equipment_display_after_audio, test_equipment_audio_after_switch),
                           "removal_cascade": test_removal_cascade,
                           "removal_replacement": test_removal_replacement,
                           "amity_replacement": test_amity_replacement,
                           "amity_replacement_same_equipment": test_amity_replacement_same_equipment,
                           "amity_replacement_same_amity": test_amity_replacement_same_amity,
                           "default_physical_address": (
                               test_default_physical_address_local, test_default_physical_address_local_scanned,
                               test_default_physical_address_remote, test_default_physical_address_remote_scanned),
                           "ble_keyboard": (test_ble_keyboard_lifecycle, test_ble_keyboard_local, test_ble_keyboard_remote,
                                            test_ble_keyboard_early_link_loss, test_ble_keyboard_two_remotes,
                                            test_ble_keyboard_battery_cycles),
                           "held_button": (test_held_button_local, test_held_button_remote),
                           "keyboard_layouts": (test_keyboard_page_last, test_keyboard_pointer),
                           "lost_remote": (test_remote_forgot_pairing, test_remote_imitated,
                                           test_two_remotes_one_forgot_pairing),
                           "abandoned_search": test_abandoned_search,
                           "stopped_search": test_stopped_search,
                           # Last: it replaces the bench's own Matter pairing.
                           "matter_pairing": (test_matter_pairing_remote_asleep, test_matter_pairing_one_remote_asleep,
                                              test_matter_pairing_unpair_remote, test_matter_pairing_silent_device,
                                              test_matter_setup_at_boot_paired_remote)},
                          opt_in_tests={"soak": test_soak,
                                        "consortium_four_duts_main4": test_consortium_four_duts_main4},
                          main_duts={"consortium_four_duts_main4": "amity-dut-4",
                                     "firmware_upgrade_main4": "amity-dut-4"},
                          firmware_variants={"firmware_upgrade_main4": test_firmware_upgrade_main4},
                          firmware_only={"firmware_save": test_firmware_save,
                                         "firmware_abandoned": test_firmware_abandoned},
                          firmware_upgrade=test_firmware_upgrade, prepare=prepare_main, finish=reset_main))
