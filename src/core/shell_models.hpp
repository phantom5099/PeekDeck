#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace peek::core {

struct ShellModulesConfig {
    bool enable_bottom_dock{true};
    bool auto_hide_native_taskbar{true};
};

class ShellConfigStore {
public:
    [[nodiscard]] static std::string SerializeJson(const ShellModulesConfig& cfg);
    [[nodiscard]] static ShellModulesConfig DeserializeJson(std::string_view json) noexcept;
};

struct DockPinnedApp {
    std::string key_lower;
    std::string label_utf8;
    std::string launch_path_utf8;
};

class DockPinStore {
public:
    [[nodiscard]] static std::string NormalizePathKey(std::string_view path_utf8);
    [[nodiscard]] static std::string SerializeJson(const std::vector<DockPinnedApp>& pins);
    [[nodiscard]] static std::vector<DockPinnedApp> DeserializeJson(std::string_view json);
};

struct DockIconSlot {
    float center_x_dip{0.0f};
    float scale{1.0f};
    float lift_y_dip{0.0f};
    DipRect rect_dip{};
};

struct DockThumbnailCardSlot {
    DipRect card_rect{};
    DipRect close_rect{};
    DipRect thumb_box_rect{};
    DipRect fitted_thumb_rect{};
};

struct DockThumbnailStripLayout {
    DipSize strip_size_dip{};
    std::vector<DockThumbnailCardSlot> cards;
};

class DockLayoutMath {
public:
    // Computes smooth macOS Tahoe-inspired Gaussian magnetic magnification along horizontal dock icons.
    [[nodiscard]] static std::vector<DockIconSlot> ComputeMagnifiedSlots(
        std::size_t item_count,
        float start_x_dip,
        float base_icon_dip,
        float gap_dip,
        float baseline_y_dip,
        bool pointer_hovering,
        float pointer_x_dip,
        float max_scale = 1.24f,
        float sigma_dip = 74.0f) noexcept;

    // Computes Windows 11 TaskListThumbnailWnd-style horizontal multi-window thumbnail strip
    // with uniform height, proportional aspect-ratio widths, screen-edge compression, and fitted rects.
    [[nodiscard]] static DockThumbnailStripLayout ComputeThumbnailStripLayout(
        const std::vector<PxSize>& source_sizes,
        float max_strip_width_dip) noexcept;
};

} // namespace peek::core
