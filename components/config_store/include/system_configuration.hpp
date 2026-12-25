#pragma once
#include "amity/system/discovery.hpp"
#include "identity_journal.hpp"
#include "esp_err.h"
#include <array>
#include <memory>

namespace config_store {
namespace model = amity::system;
struct RevisionPair {
    uint64_t config_revision = 0, presentation_revision = 0;
    friend bool operator==(const RevisionPair& a, const RevisionPair& b) { return a.config_revision == b.config_revision && a.presentation_revision == b.presentation_revision; }
    friend bool operator!=(const RevisionPair& a, const RevisionPair& b) { return !(a == b); }
};
// An activity names its equipment itself. No other equipment is saved: what
// else there is to choose from is what the Amities currently hear.
struct ConfiguredActivity {
    model::ActivityId activity_id;
    std::string label;
    std::optional<model::QualifiedDeviceName> source, display, audio, switch_device;
    uint8_t switch_input = 0;
    std::array<const std::optional<model::QualifiedDeviceName>*, 4> equipment() const { return {&source, &display, &audio, &switch_device}; }
    std::array<std::optional<model::QualifiedDeviceName>*, 4> equipment() { return {&source, &display, &audio, &switch_device}; }
    bool uses(model::OctopusId owner) const {
        for (const auto* name : equipment()) if (*name && (*name)->port.octopus_id == owner) return true;
        return false;
    }
};
// The number home apps know an activity by. A tombstone is a free slot that a
// deleted activity used.
struct ExternalSlot {
    uint16_t slot = 0;
    model::ActivityId activity_id;
    bool tombstone = false, hidden = false;
    std::string alias;
};
struct ConfiguredOctopus {
    model::OctopusId octopus_id;
    uint8_t supported_tentacles = 1;
};
struct Configuration {
    model::ConsortiumId consortium_id;
    uint64_t config_revision = 1, presentation_revision = 1;
    std::vector<ConfiguredOctopus> octopuses;
    std::vector<ConfiguredActivity> activities;
    std::vector<ExternalSlot> external_slots;
    // Immutable first-setup controller; required in every saved configuration.
    std::optional<model::OctopusId> controller_octopus_id;
    // Global presentation order; external integration slots remain independent.
    std::vector<model::ActivityId> activity_order;
    RevisionPair revisions() const { return {config_revision, presentation_revision}; }
};
// One prepared immutable value is shared by persistence, control, and readers.
// Old readers may retain an earlier revision while a candidate is committed.
class PreparedConfiguration;
using ConfigurationSnapshot = std::shared_ptr<const PreparedConfiguration>;
class PreparedConfiguration {
public:
    const Configuration configuration;
    const std::string canonical, policy_hash, presentation_hash;
private:
    PreparedConfiguration(Configuration value, std::string bytes, std::string policy, std::string presentation)
        : configuration(std::move(value)), canonical(std::move(bytes)), policy_hash(std::move(policy)),
          presentation_hash(std::move(presentation)) {}
    friend class ConfigurationStore;
};
// The current saved format is the only readable and writable format.
constexpr unsigned current_configuration_version = 5;
// This board/112KiB NVS profile admits16KiB complete configuration payloads.
constexpr size_t configuration_payload_limit = 16384;
// The activity editor's limit; it also bounds activity_order.
constexpr size_t max_configured_activities = 16;
// Every configured activity has a slot, so home apps can show all of them.
constexpr size_t external_slot_count = 16;
static_assert(external_slot_count >= max_configured_activities);
// What a saved activity or input name can be.
inline bool valid_label(std::string_view text) {
    return text.size() <= 128 && std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; });
}
bool validate_configuration(const Configuration&, std::string& error);
bool parse_configuration(const std::string&, Configuration&, std::string& error);
std::string serialize_configuration(const Configuration&, bool executable_policy_only = false);
std::string sha256_hex(std::string_view);
std::string executable_policy_hash(const Configuration&);
std::string presentation_hash(const Configuration&);
const ConfiguredActivity* activity_for_slot(const Configuration&, unsigned slot);
// A home app input: a live external slot. Its name is the slot alias, or the
// activity label without one.
struct ExternalInput {
    uint16_t slot = 0;
    model::ActivityId activity_id;
    std::string name;
    bool hidden = false;
};
// The only source of home app input names and visibility, in slot order.
std::vector<ExternalInput> external_inputs(const Configuration&);
std::vector<model::ActivityId> ordered_activities(const Configuration&);
// A running activity keeps its saved recipe and selected equipment.
// Presentation order and changes to other activities do not change that intent.
bool retains_activity(const Configuration& previous,const Configuration& candidate,model::ActivityId);
// Give each candidate activity its slot and free the slots of deleted ones. An
// activity keeps its slot while it exists. Repeating this changes nothing.
void reconcile_external_slots(const Configuration& previous, Configuration& candidate);
// Explicit user removal deletes every activity that uses this owner's
// equipment. Ordinary missing/offline equipment keeps its saved selections.
bool propose_octopus_removal(const Configuration&, model::OctopusId,
    Configuration& candidate, std::vector<model::ActivityId>& affected, std::string& error);
enum class ConfigResult { ok, missing, conflict, invalid, storage_error, recovery_required, not_ready, capacity };
struct ConfigBackend : IdentityBackend { virtual bool erase(const char* key) = 0; };
class ConfigurationStore {
public:
    explicit ConfigurationStore(ConfigBackend& backend) : backend_(backend) {}
    ConfigResult recover(ConfigurationSnapshot&, std::string& error);
    ConfigResult stage(Configuration candidate, RevisionPair expected, std::string& error);
    ConfigResult commit(ConfigurationSnapshot&, std::string& error);
    void cancel_stage();
    ConfigurationSnapshot staged() const { return candidate_; }
private:
    ConfigResult write_verified(const char*, const std::string&);
    ConfigBackend& backend_;
    ConfigurationSnapshot active_, candidate_;
    std::string candidate_record_hash_;
    uint64_t generation_ = 0;
    unsigned active_slot_ = 1;
    bool initialized_ = false;
};

// Create a fresh empty configuration using current records and hardware capacity.
// The caller owns storage and activation.
bool initialize_configuration(model::ConsortiumId, model::OctopusId, uint8_t supported_tentacles,
    Configuration&, std::string& error);


// Real NVS-backed entrypoints. They share amity_config's two-generation journal;
// callers reserve the live owner-queue transaction before invoking activation.
esp_err_t load_system_configuration(ConfigurationSnapshot&, std::string& error);
esp_err_t stage_system_configuration(Configuration, RevisionPair expected, std::string& error);
esp_err_t activate_system_configuration(ConfigurationSnapshot&, std::string& error);
esp_err_t staged_system_configuration(ConfigurationSnapshot&);
esp_err_t cancel_staged_configuration();


} // namespace config_store
