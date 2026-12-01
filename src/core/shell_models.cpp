#include "core/shell_models.hpp"

#include <cctype>
#include <cmath>
#include <format>

namespace peek::core {

namespace {

bool ParseBoolField(std::string_view json, std::string_view key, bool fallback) noexcept {
    const std::string needle = std::string("\"") + std::string(key) + "\"";
    const std::size_t kpos = json.find(needle);
    if (kpos == std::string_view::npos) {
        return fallback;
    }
    const std::size_t colon = json.find(':', kpos + needle.size());
    if (colon == std::string_view::npos) {
        return fallback;
    }
    std::size_t p = colon + 1;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) {
        ++p;
    }
    if (json.substr(p, 4) == "true") return true;
    if (json.substr(p, 5) == "false") return false;
    return fallback;
}

std::string EscapeJson(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

std::string ExtractStringField(std::string_view obj, std::string_view key) {
    const std::string needle = std::string("\"") + std::string(key) + "\"";
    const std::size_t kpos = obj.find(needle);
    if (kpos == std::string_view::npos) return {};
    const std::size_t colon = obj.find(':', kpos + needle.size());
    if (colon == std::string_view::npos) return {};
    const std::size_t q0 = obj.find('"', colon + 1);
    if (q0 == std::string_view::npos) return {};

    std::string out;
    for (std::size_t i = q0 + 1; i < obj.size(); ++i) {
        const char c = obj[i];
        if (c == '\\' && i + 1 < obj.size()) {
            const char n = obj[++i];
            if (n == '\\' || n == '"') out.push_back(n);
            else if (n == 'n') out.push_back('\n');
            else if (n == 'r') out.push_back('\r');
            else if (n == 't') out.push_back('\t');
            else out.push_back(n);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

std::string ShellConfigStore::SerializeJson(const ShellModulesConfig& cfg) {
    return std::format(
        "{{\n"
        "  \"schema_version\": 3,\n"
        "  \"enable_bottom_dock\": {},\n"
        "  \"auto_hide_native_taskbar\": {}\n"
        "}}\n",
        cfg.enable_bottom_dock ? "true" : "false",
        cfg.auto_hide_native_taskbar ? "true" : "false");
}

ShellModulesConfig ShellConfigStore::DeserializeJson(std::string_view json) noexcept {
    ShellModulesConfig cfg{};
    cfg.enable_bottom_dock = ParseBoolField(json, "enable_bottom_dock", true);
    cfg.auto_hide_native_taskbar = ParseBoolField(json, "auto_hide_native_taskbar", true);
    return cfg;
}

std::string DockPinStore::NormalizePathKey(std::string_view path_utf8) {
    std::string out;
    out.reserve(path_utf8.size());
    for (unsigned char c : path_utf8) {
        if (c == '/') out.push_back('\\');
        else if (c < 128U) out.push_back(static_cast<char>(std::tolower(c)));
        else out.push_back(static_cast<char>(c));
    }
    while (out.size() > 3 && out.back() == '\\') {
        out.pop_back();
    }
    return out;
}

std::string DockPinStore::SerializeJson(const std::vector<DockPinnedApp>& pins) {
    std::string out = "{\n  \"schema_version\": 1,\n  \"pins\": [\n";
    for (std::size_t i = 0; i < pins.size(); ++i) {
        out += std::format(
            "    {{ \"key\": \"{}\", \"label\": \"{}\", \"path\": \"{}\" }}{}\n",
            EscapeJson(pins[i].key_lower),
            EscapeJson(pins[i].label_utf8),
            EscapeJson(pins[i].launch_path_utf8),
            (i + 1 < pins.size()) ? "," : "");
    }
    out += "  ]\n}\n";
    return out;
}

std::vector<DockPinnedApp> DockPinStore::DeserializeJson(std::string_view json) {
    std::vector<DockPinnedApp> pins;
    const std::size_t arr = json.find("\"pins\"");
    if (arr == std::string_view::npos) return pins;
    std::size_t pos = json.find('[', arr);
    if (pos == std::string_view::npos) return pins;

    while (pos < json.size()) {
        const std::size_t b0 = json.find('{', pos);
        if (b0 == std::string_view::npos) break;
        const std::size_t b1 = json.find('}', b0 + 1);
        if (b1 == std::string_view::npos) break;
        const std::string_view obj = json.substr(b0, b1 - b0 + 1);
        DockPinnedApp item{};
        item.label_utf8 = ExtractStringField(obj, "label");
        item.launch_path_utf8 = ExtractStringField(obj, "path");
        item.key_lower = ExtractStringField(obj, "key");
        if (item.key_lower.empty() && !item.launch_path_utf8.empty()) {
            item.key_lower = NormalizePathKey(item.launch_path_utf8);
        }
        if (!item.launch_path_utf8.empty()) {
            pins.push_back(std::move(item));
        }
        pos = b1 + 1;
    }
    return pins;
}

std::vector<DockIconSlot> DockLayoutMath::ComputeMagnifiedSlots(
    std::size_t item_count,
    float start_x_dip,
    float base_icon_dip,
    float gap_dip,
    float baseline_y_dip,
    bool pointer_hovering,
    float pointer_x_dip,
    float max_scale,
    float sigma_dip) noexcept {
    std::vector<DockIconSlot> slots;
    slots.reserve(item_count);
    const float inv_2sigma2 = (sigma_dip > 1.0f) ? (1.0f / (2.0f * sigma_dip * sigma_dip)) : 0.0f;

    for (std::size_t i = 0; i < item_count; ++i) {
        const float cx = start_x_dip + static_cast<float>(i) * (base_icon_dip + gap_dip) + base_icon_dip * 0.5f;
        float sc = 1.0f;
        if (pointer_hovering && max_scale > 1.0f && inv_2sigma2 > 0.0f) {
            const float dx = cx - pointer_x_dip;
            const float influence = std::exp(-(dx * dx) * inv_2sigma2);
            sc = 1.0f + (max_scale - 1.0f) * influence;
        }
        const float sz = base_icon_dip * sc;
        const float lift = (sz - base_icon_dip) * 0.72f;
        DockIconSlot s{};
        s.center_x_dip = cx;
        s.scale = sc;
        s.lift_y_dip = lift;
        s.rect_dip = {cx - sz * 0.5f, baseline_y_dip - sz - lift, sz, sz};
        slots.push_back(s);
    }
    return slots;
}

} // namespace peek::core
