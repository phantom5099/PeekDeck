#pragma once

#include "core/error.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"
#include "render/frosted_surface.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace peek::ui {

struct QuickMenuAction {
    std::uint32_t id{0};
    std::wstring icon_glyph; // Segoe Fluent Icons glyph
    std::string tooltip_utf8;
    bool enabled{true};
    bool destructive{false};
};

struct ContextMenuItem {
    std::uint32_t id{0};
    std::wstring icon_glyph;
    std::string label_utf8;
    std::string shortcut_utf8;
    bool is_separator{false};
    bool checked{false};
    bool enabled{true};
    bool destructive{false};
    std::vector<ContextMenuItem> submenu;

    static ContextMenuItem Separator() {
        ContextMenuItem item{};
        item.is_separator = true;
        return item;
    }
};

struct ContextMenuModel {
    std::vector<QuickMenuAction> quick_actions;
    std::vector<ContextMenuItem> items;
};

// Style 1: Nilesoft Shell / Win11 Fluent GPU Frosted Glass Context Menu
// - Real-time GPU HostBackdropBrush blur + exact rounded clip
// - Top horizontal quick-action monochrome icon bar
// - Inset rounded capsule hover highlight + shortcut labels + cascading frosted submenu
class FrostedContextMenu {
public:
    using CommandCallback = std::function<void(std::uint32_t cmd_id)>;

    FrostedContextMenu() = default;
    ~FrostedContextMenu();

    FrostedContextMenu(const FrostedContextMenu&) = delete;
    FrostedContextMenu& operator=(const FrostedContextMenu&) = delete;

    [[nodiscard]] core::Status Create(HINSTANCE instance, render::GraphicsDevice& gfx);

    void Open(
        ContextMenuModel model,
        core::PxPoint screen_pt,
        CommandCallback on_command,
        std::function<void()> on_closed = nullptr);

    void Close() noexcept;
    bool TickAnimation(float dt_seconds);

    [[nodiscard]] bool IsVisible() const noexcept { return main_panel_.visible; }
    [[nodiscard]] bool IsAnimating() const noexcept {
        return !main_panel_.scale_spring.IsSettled() || !main_panel_.opacity_spring.IsSettled();
    }

private:
    struct MenuPanel {
        HWND hwnd{nullptr};
        render::FrostedGlassWindow surface;
        ContextMenuModel model{};
        core::DipSize card_size_dip{};
        core::DipRect screen_card_dip{};
        std::vector<core::DipRect> quick_rects;
        std::vector<core::DipRect> row_rects;

        std::optional<std::size_t> hovered_quick;
        std::optional<std::size_t> hovered_row;
        bool is_submenu{false};
        bool visible{false};
        bool dirty{true};

        core::Spring1D scale_spring{0.94f, {580.0f, 36.0f, 1.0f, 0.001f, 0.002f}};
        core::Spring1D opacity_spring{0.0f, {520.0f, 36.0f, 1.0f, 0.002f, 0.002f}};

        platform::ComPtr<ID2D1SolidColorBrush> shadow_brush;
        platform::ComPtr<ID2D1SolidColorBrush> bg_brush;
        platform::ComPtr<ID2D1SolidColorBrush> border_brush;
        platform::ComPtr<ID2D1SolidColorBrush> divider_brush;
        platform::ComPtr<ID2D1SolidColorBrush> hover_brush;
        platform::ComPtr<ID2D1SolidColorBrush> danger_hover_brush;
        platform::ComPtr<ID2D1SolidColorBrush> text_brush;
        platform::ComPtr<ID2D1SolidColorBrush> muted_brush;
        platform::ComPtr<ID2D1SolidColorBrush> disabled_brush;
        platform::ComPtr<ID2D1SolidColorBrush> danger_text_brush;
        platform::ComPtr<ID2D1SolidColorBrush> accent_brush;
    };

    static LRESULT CALLBACK MainWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT CALLBACK SubWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandlePanelMessage(MenuPanel& panel, UINT msg, WPARAM wp, LPARAM lp) noexcept;

    [[nodiscard]] core::Status CreatePanel(MenuPanel& panel, bool is_submenu);
    [[nodiscard]] core::Status EnsurePanelBrushes(MenuPanel& panel);
    void LayoutPanel(MenuPanel& panel) noexcept;
    void PositionAndShowPanel(MenuPanel& panel, core::PxPoint screen_pt, bool activate);
    void OpenSubmenuForRow(std::size_t row_index);
    void CloseSubmenu() noexcept;
    void RenderPanel(MenuPanel& panel);
    void DispatchCommand(std::uint32_t cmd_id);

    HINSTANCE instance_{nullptr};
    render::GraphicsDevice* gfx_{nullptr};

    MenuPanel main_panel_;
    MenuPanel sub_panel_;
    std::optional<std::size_t> open_submenu_row_;
    std::uint64_t open_tick_ms_{0};
    HWND initial_fg_hwnd_{nullptr};
    bool prev_mouse_down_{false};

    CommandCallback on_command_;
    std::function<void()> on_closed_;

    platform::ComPtr<IDWriteTextFormat> icon_format_;
    platform::ComPtr<IDWriteTextFormat> quick_icon_format_;
    platform::ComPtr<IDWriteTextFormat> quick_tip_format_;
    platform::ComPtr<IDWriteTextFormat> label_format_;
    platform::ComPtr<IDWriteTextFormat> shortcut_format_;
    platform::ComPtr<IDWriteTextFormat> chevron_format_;
};

} // namespace peek::ui
