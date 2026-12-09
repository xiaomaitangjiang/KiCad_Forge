#pragma once

#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/model/types.h"

namespace kforge::core {

/// Represents a single schematic symbol from a .kicad_sym library.
class Symbol {
public:
    // --- Identity ---
    Uuid id() const { return id_; }
    void set_id(Uuid id) { id_ = std::move(id); }

    const std::string& name() const { return name_; }
    void set_name(std::string name) { name_ = std::move(name); }

    const std::string& lib_id() const { return lib_id_; }
    void set_lib_id(std::string id) { lib_id_ = std::move(id); }

    // --- Reference ---
    bool is_power() const { return is_power_; }
    void set_power(bool p) { is_power_ = p; }

    const std::string& reference_prefix() const { return ref_prefix_; }
    void set_reference_prefix(std::string p) { ref_prefix_ = std::move(p); }

    // --- Properties ---
    /// Default value shown on schematic (e.g. "100nF", "10k")
    const std::string& default_value() const { return default_value_; }
    void set_default_value(std::string v) { default_value_ = std::move(v); }

    /// Default footprint (can be empty)
    const std::string& footprint() const { return footprint_; }
    void set_footprint(std::string f) { footprint_ = std::move(f); }

    /// Datasheet URL
    const std::string& datasheet() const { return datasheet_; }
    void set_datasheet(std::string d) { datasheet_ = std::move(d); }

    /// Description
    const std::string& description() const { return description_; }
    void set_description(std::string d) { description_ = std::move(d); }

    /// Manufacturer part number
    const std::string& mpn() const { return mpn_; }
    void set_mpn(std::string m) { mpn_ = std::move(m); }

    // --- Kicad_Forge version tracking ---
    const std::string& Kicad_Forge_ID() const { return kf_id_; }
    void set_Kicad_Forge_ID(std::string id) { kf_id_ = std::move(id); }

    const std::string& Pre_Kicad_Forge_ID() const { return pre_kf_id_; }
    void set_Pre_Kicad_Forge_ID(std::string id) { pre_kf_id_ = std::move(id); }

    /// Recompute the identity fingerprint and store it. When it differs from
    /// the current Kicad_Forge_ID, the old value moves to Pre_Kicad_Forge_ID
    /// first; an unchanged identity leaves both fields untouched so Pre always
    /// means "the previous version".
    void refresh_Kicad_Forge_ID();

    /// Unconditional "move current value to Pre, then recompute". Kept for
    /// callers that want that exact behaviour.
    void regenerate_Kicad_Forge_ID();

    /// Identity fingerprint: symbol name + pin signature (number/name/electrical
    /// type in declaration order) + footprint reference. Value, description,
    /// datasheet, MPN and custom properties are metadata and deliberately
    /// excluded: editing them must not produce a new Kicad_Forge_ID. Object
    /// identity remains the UUID; this is only a version-tracking fingerprint.
    static std::string compute_hash(const Symbol& sym);

    // --- Pins ---
    const std::vector<PinDefinition>& pins() const { return pins_; }
    std::vector<PinDefinition>& pins() { return pins_; }
    void add_pin(PinDefinition pin) { pins_.push_back(std::move(pin)); }
    int pin_count() const {
        if (!pins_.empty()) return static_cast<int>(pins_.size());
        // Fallback: use stored _pin_count property when pins_ vector wasn't restored
        auto pc = property("_pin_count");
        if (pc) { try { return std::stoi(*pc); } catch (...) {} }
        return 0;
    }

    // --- Custom properties (key-value) ---
    std::optional<std::string> property(const std::string& key) const {
        auto it = properties_.find(key);
        if (it != properties_.end()) return it->second;
        return std::nullopt;
    }
    void set_property(std::string key, std::string value) {
        properties_[std::move(key)] = std::move(value);
    }
    const std::unordered_map<std::string, std::string>& properties() const {
        return properties_;
    }
    std::unordered_map<std::string, std::string>& properties() {
        return properties_;
    }

    // --- Classification metadata ---
    // 存的是类型 ID（见 core/model/type_registry.h），不是枚举序号：
    // 注册表增删/重排类型不会改变这里已有值的含义。
    // 认不出的 ID 原样保留，不做自动改写。
    std::string component_type_id;
    std::string package_type_id;
    std::optional<ValueRange> value_range;

    // --- Parent library reference ---
    Uuid library_id() const { return library_id_.empty() ? "default" : library_id_; }
    void set_library_id(Uuid id) { library_id_ = std::move(id); }

private:
    Uuid id_;
    Uuid library_id_{"default"};
    std::string name_;
    std::string lib_id_;
    bool is_power_{false};
    std::string ref_prefix_{"U"};
    std::string default_value_;
    std::string footprint_;
    std::string datasheet_;
    std::string description_;
    std::string mpn_;
    std::vector<PinDefinition> pins_;
    std::unordered_map<std::string, std::string> properties_;
    std::string kf_id_;
    std::string pre_kf_id_;
};

/// 唯一共享的封装/3D检查豁免判定：电源符号与非 PCB 物理元件不要求分配封装。
inline bool is_exempt_from_footprint_check(const Symbol& sym) {
    if (sym.is_power()) return true;

    auto iequals_ascii = [](std::string_view left, std::string_view right) {
        if (left.size() != right.size()) return false;
        for (size_t i = 0; i < left.size(); ++i) {
            if (std::toupper(static_cast<unsigned char>(left[i])) !=
                std::toupper(static_cast<unsigned char>(right[i]))) {
                return false;
            }
        }
        return true;
    };

    const auto& prefix = sym.reference_prefix();
    if (iequals_ascii(prefix, "#PWR") || iequals_ascii(prefix, "#FLG") ||
        iequals_ascii(prefix, "#SYM")) {
        return true;
    }

    if (sym.component_type_id == "PowerSymbol" || sym.component_type_id == "Graphic" ||
        sym.component_type_id == "Simulation") {
        return true;
    }

    if (sym.footprint().empty()) {
        if (const auto on_board = sym.property("_on_board");
            on_board && iequals_ascii(*on_board, "no")) {
            return true;
        }
    }

    return false;
}

}  // namespace kforge::core
