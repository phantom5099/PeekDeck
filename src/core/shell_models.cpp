#include "core/shell_models.hpp"

#include <algorithm>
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

DockThumbnailStripLayout DockLayoutMath::ComputeThumbnailStripLayout(
    const std::vector<PxSize>& source_sizes,
    float max_strip_width_dip) noexcept {
    DockThumbnailStripLayout out{};
    if (source_sizes.empty()) {
        return out;
    }

    constexpr float kStripPad = 8.0f;
    constexpr float kCardGap = 8.0f;
    constexpr float kHeaderH = 30.0f;
    constexpr float kThumbInsetX = 6.0f;
    constexpr float kThumbBottomPad = 6.0f;
    constexpr float kThumbContentH = 118.0f;
    constexpr float kCardH = kHeaderH + kThumbContentH + kThumbBottomPad; // 154 DIP
    constexpr float kStripH = kCardH + kStripPad * 2.0f;                 // 170 DIP

    const std::size_t n = source_sizes.size();
    std::vector<float> card_widths(n, 196.0f);
    float sum_cards_w = 0.0f;

    for (std::size_t i = 0; i < n; ++i) {
        const PxSize src = source_sizes[i];
        const float aspect = (src.width > 0 && src.height > 0)
            ? (static_cast<float>(src.width) / static_cast<float>(src.height))
            : (16.0f / 10.0f);
        const float thumb_w = std::clamp(kThumbContentH * aspect, 136.0f, 228.0f);
        card_widths[i] = thumb_w + kThumbInsetX * 2.0f;
        sum_cards_w += card_widths[i];
    }

    const float fixed_overhead = kStripPad * 2.0f + static_cast<float>(n - 1) * kCardGap;
    const float max_cards_budget = std::max(120.0f, max_strip_width_dip - fixed_overhead);
    if (sum_cards_w > max_cards_budget && sum_cards_w > 1.0f) {
        const float compress = max_cards_budget / sum_cards_w;
        sum_cards_w = 0.0f;
        for (float& cw : card_widths) {
            cw = std::max(108.0f, std::floor(cw * compress));
            sum_cards_w += cw;
        }
    }

    out.strip_size_dip = {fixed_overhead + sum_cards_w, kStripH};
    out.cards.reserve(n);

    float cur_x = kStripPad;
    for (std::size_t i = 0; i < n; ++i) {
        const float cw = card_widths[i];
        DockThumbnailCardSlot slot{};
        slot.card_rect = {cur_x, kStripPad, cw, kCardH};
        slot.close_rect = {cur_x + cw - 26.0f, kStripPad + 4.0f, 22.0f, 22.0f};
        slot.thumb_box_rect = {
            cur_x + kThumbInsetX,
            kStripPad + kHeaderH,
            std::max(16.0f, cw - kThumbInsetX * 2.0f),
            kThumbContentH,
        };

        const PxSize src = source_sizes[i];
        if (src.width > 0 && src.height > 0) {
            const float sc = std::min(
                slot.thumb_box_rect.width / static_cast<float>(src.width),
                slot.thumb_box_rect.height / static_cast<float>(src.height));
            const float fw = std::max(4.0f, static_cast<float>(src.width) * sc);
            const float fh = std::max(4.0f, static_cast<float>(src.height) * sc);
            slot.fitted_thumb_rect = {
                slot.thumb_box_rect.x + (slot.thumb_box_rect.width - fw) * 0.5f,
                slot.thumb_box_rect.y + (slot.thumb_box_rect.height - fh) * 0.5f,
                fw,
                fh,
            };
        } else {
            slot.fitted_thumb_rect = slot.thumb_box_rect;
        }

        out.cards.push_back(slot);
        cur_x += cw + kCardGap;
    }

    return out;
}

} // namespace peek::core
