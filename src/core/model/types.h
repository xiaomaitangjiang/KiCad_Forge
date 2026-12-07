#pragma once

#include <cstdint>
#include <string>
#include <filesystem>
#include <vector>
#include <optional>
#include <unordered_map>

namespace kforge::core {

// ============================================================
// ID types
// ============================================================
using Uuid = std::string;  // QUuid-compatible string format

// ============================================================
// Component type classification
// ============================================================
enum class ComponentType {
    Resistor,
    Capacitor,
    Inductor,
    Diode,
    LED,
    Transistor,
    MOSFET,
    JFET,
    OpAmp,
    Comparator,
    LogicGate,
    Microcontroller,
    FPGA,
    Memory,
    Connector,
    Switch,
    Fuse,
    Crystal,
    Oscillator,
    Transformer,
    Relay,
    Jumper,
    TestPoint,
    MountingHole,
    FerriteBead,
    Varistor,
    Thermistor,
    Photodiode,
    Phototransistor,
    TRIAC,
    SCR,
    PowerManagement,
    Sensor,
    Interface,
    Isolator,
    Driver,
    AnalogSwitch,
    AnalogIC,
    RF,
    Filter,
    AudioVideo,
    Display,
    Timer,
    Processor,
    Motor,
    Battery,
    PowerSymbol,
    Mechanical,
    Graphic,
    Simulation,
    OPTO,
    ESD,
    PWRMOD,
    POT,
    ADC,
    DAC,
    LINREG,
    LDO,
    BUCK,
    BOOST,
    BUCKBOOST,
    VREF,
    Unknown,
};

// ============================================================
// Value types
// ============================================================
struct ValueRange {
    double min{0.0};
    double max{0.0};
    std::string unit;
};

struct PinDefinition {
    std::string number;
    std::string name;
    std::string electrical_type;  // input, output, bidirectional, power_in, etc.
    double x{0.0};
    double y{0.0};
};

// ============================================================
// Library metadata
// ============================================================
struct LibraryMeta {
    Uuid id;
    std::string name;
    std::filesystem::path file_path;
    std::string description;
    std::string component_library_id;
    /// 已落盘来源的规范路径标识（见 core/db/source_key.h）；未落盘的虚拟库为空
    std::string source_key;
    int symbol_count{0};
    int footprint_count{0};
};

// ============================================================
// Generic component library container
// ============================================================
template <typename T>
struct Library {
    std::string name;
    std::filesystem::path file_path;
    std::vector<T> items;

    size_t size() const { return items.size(); }
    bool empty() const { return items.empty(); }
};

}  // namespace kforge::core
