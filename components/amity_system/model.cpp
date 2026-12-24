#include "amity/system/model.hpp"

#include <limits>
#include <map>

namespace amity::system {

std::optional<uint64_t> parse_uint64(std::string_view text) {
    if (text.empty() || (text.size() > 1 && text[0] == '0')) return {};
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return {};
        auto digit = static_cast<uint64_t>(c - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) return {};
        value = value * 10 + digit;
    }
    return value;
}
std::string format_uint64(uint64_t value) { return std::to_string(value); }
std::optional<Side> parse_side(std::string_view text) {
    if (text == "front") return Side::front;
    if (text == "back") return Side::back;
    return {};
}
const char* side_name(Side side) { return side == Side::front ? "front" : "back"; }
bool CecPortRef::valid() const {
    return consortium_id.valid() && octopus_id.valid() && tentacle_id <= amity::last_tentacle_id &&
           (side == Side::front || side == Side::back);
}
bool QualifiedDeviceName::valid() const { return port.valid() && valid_osd_name(osd_name); }
namespace {
struct JsonValue { std::string text; bool quoted = false; };
// Small strict decoder for the flat qualified-name object. Duplicate/unknown fields,
// number coercions and trailing data are never accepted.
class ObjectReader {
public:
    explicit ObjectReader(std::string_view input) : input_(input) {}
    std::optional<std::map<std::string, JsonValue>> read() {
        std::map<std::string, JsonValue> out;
        if (!take('{')) return {};
        if (take('}')) { skip(); return input_.empty() ? std::optional(out) : std::nullopt; }
        do {
            auto key = string(); if (!key || !take(':')) return {};
            JsonValue value;
            skip();
            if (!input_.empty() && input_[0] == '"') {
                auto decoded = string(); if (!decoded) return {};
                value = {*decoded, true};
            } else {
                size_t count = 0;
                while (count < input_.size() && input_[count] >= '0' && input_[count] <= '9') ++count;
                if (!count) return {};
                value.text = std::string(input_.substr(0, count)); input_.remove_prefix(count);
            }
            if (!out.emplace(*key, value).second) return {};
        } while (take(','));
        if (!take('}')) return {};
        skip(); if (!input_.empty()) return {};
        return out;
    }
private:
    void skip() { while (!input_.empty() && (input_[0] == ' ' || input_[0] == '\n' || input_[0] == '\r' || input_[0] == '\t')) input_.remove_prefix(1); }
    bool take(char c) { skip(); if (input_.empty() || input_[0] != c) return false; input_.remove_prefix(1); return true; }
    std::optional<std::string> string() {
        if (!take('"')) return {};
        std::string out;
        while (!input_.empty()) {
            unsigned char c = input_[0]; input_.remove_prefix(1);
            if (c == '"') return out;
            if (c < 32) return {};
            if (c == '\\') {
                if (input_.empty()) return {};
                c = input_[0]; input_.remove_prefix(1);
                switch (c) {
                case '"': case '\\': case '/': break;
                case 'b': c = '\b'; break; case 'f': c = '\f'; break;
                case 'n': c = '\n'; break; case 'r': c = '\r'; break; case 't': c = '\t'; break;
                default: return {}; // CEC's OSD byte decoder, not escaped Unicode, defines names.
                }
            }
            out += static_cast<char>(c);
        }
        return {};
    }
    std::string_view input_;
};
std::string port_json_prefix(const CecPortRef& p) {
    return "{\"consortium_id\":" + json_quote(p.consortium_id.str()) + ",\"octopus_id\":" + json_quote(p.octopus_id.str()) +
           ",\"tentacle_id\":" + std::to_string(p.tentacle_id) + ",\"side\":" + json_quote(side_name(p.side));
}
std::optional<CecPortRef> decode_port(const std::map<std::string, JsonValue>& fields) {
    for (const auto* key : {"consortium_id", "octopus_id", "side"}) {
        auto it = fields.find(key); if (it == fields.end() || !it->second.quoted) return {};
    }
    auto ti = fields.find("tentacle_id"); if (ti == fields.end() || ti->second.quoted) return {};
    auto cid = ConsortiumId::parse(fields.at("consortium_id").text); auto oid = OctopusId::parse(fields.at("octopus_id").text);
    auto side = parse_side(fields.at("side").text); auto tentacle = parse_uint64(ti->second.text);
    if (!cid || !oid || !side || !tentacle || *tentacle > amity::last_tentacle_id) return {};
    return CecPortRef{*cid, *oid, static_cast<uint8_t>(*tentacle), *side};
}
}
std::string name_json(const QualifiedDeviceName& n) {
    return n.valid() ? port_json_prefix(n.port) + ",\"osd_name\":" + json_quote(n.osd_name) + "}" : std::string{};
}
std::string name_key(const QualifiedDeviceName& n) {
    return n.valid() ? n.port.octopus_id.str() + ":" + std::to_string(n.port.tentacle_id) + ":" + side_name(n.port.side) + ":" + n.osd_name : std::string{};
}
std::optional<QualifiedDeviceName> parse_name_key(ConsortiumId consortium, std::string_view text) {
    std::array<std::string_view, 3> port;
    for (auto& part : port) {
        const auto end = text.find(':'); if (end == std::string_view::npos) return {};
        part = text.substr(0, end); text.remove_prefix(end + 1);
    }
    const auto owner = OctopusId::parse(port[0]); const auto tentacle = parse_uint64(port[1]); const auto side = parse_side(port[2]);
    if (!owner || !tentacle || *tentacle > amity::last_tentacle_id || !side) return {};
    QualifiedDeviceName name{{consortium, *owner, static_cast<uint8_t>(*tentacle), *side}, std::string(text)};
    return name.valid() ? std::optional(name) : std::nullopt;
}
std::string address_json(const FullyQualifiedCecAddress& a) {
    return a.valid() ? port_json_prefix(a.port) + ",\"logical_address\":" + std::to_string(a.logical_address) + "}" : std::string{};
}
std::optional<QualifiedDeviceName> parse_name_json(std::string_view text) {
    if (text.size() > 512) return {};
    auto fields = ObjectReader(text).read(); if (!fields || fields->size() != 5) return {};
    auto port = decode_port(*fields); auto name = fields->find("osd_name");
    if (!port || name == fields->end() || !name->second.quoted) return {};
    QualifiedDeviceName n{*port, name->second.text}; return n.valid() ? std::optional(n) : std::nullopt;
}
} // namespace amity::system
