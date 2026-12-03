#pragma once

#include "core/deck_model.hpp"
#include "core/error.hpp"
#include "core/spring.hpp"
#include "render/frosted_surface.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <functional>
#include <optional>
#include <unordered_map>

namespace peek::ui {

using IconAtlas = std::unordered_map<std::uint64_t, platform::ComPtr<ID2D1Bitmap1>>;

struct PopupCallbacks {
    std::function<void(const core::DeckItem&)> on_launch_item;
    std::function<void(const core::DeckItem&, core::PxPoint screen_pt)> on_drag_move;
    std::function<void()> on_drag_end;
    std::function<void(std::size_t deck_index, std::size_t item_index, core::PxPoint screen_drop_pt)>
        on_extract_to_desktop;
    std::function<void(std::size_t deck_index, std::size_t item_index, core::PxPoint screen_pt)>
        on_request_item_menu;
};

class PopupCardWindow {
public:
    PopupCardWindow() = default;
    ~PopupCardWindow();

    PopupCardWindow(const PopupCardWindow&) = delete;
    PopupCardWindow& operator=(const PopupCardWindow&) = delete;

    [[nodiscard]] core::Status Create(
        HINSTANCE instance,
        render::GraphicsDevice& gfx,
        PopupCallbacks callbacks);

    void OpenForDeck(
        std::size_t deck_index,
        const core::FolderDeck& deck,
        core::DipRect anchor_card_rect,
        core::DipRect work_area_dip,
        const IconAtlas& icons);

    void RefreshDeck(const core::FolderDeck& deck, const IconAtlas& icons);
    void SetContextMenuOpen(bool open) noexcept { context_menu_open_ = open; }
    void CloseAnimated() noexcept;
    void HideImmediate() noexcept;

    bool TickAnimation(float dt_seconds);
    [[nodiscard]] core::Status Render();

    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] bool IsClosing() const noexcept { return closing_; }
    [[nodiscard]] bool IsAnimating() const noexcept { return !scale_spring_.IsSettled() || !opacity_spring_.IsSettled(); }
    [[nodiscard]] std::size_t ActiveDeckIndex() const noexcept { return active_deck_index_; }
    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] double LastRenderMs() const noexcept { return last_render_ms_; }

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept;

    [[nodiscard]] core::Status EnsureResources();
    void UpdateVisualTransform() noexcept;
    void ShowItemContextMenu(std::size_t item_index) noexcept;

    HINSTANCE instance_{nullptr};
    HWND hwnd_{nullptr};
    render::GraphicsDevice* gfx_{nullptr};
    render::FrostedGlassWindow surface_;

    core::DesktopLayoutEngine layout_engine_{};
    std::size_t active_deck_index_{0};
    core::FolderDeck active_deck_{};
    core::PopupGridLayout layout_{};
    const IconAtlas* icons_{nullptr};
    PopupCallbacks callbacks_{};

    std::optional<std::size_t> hovered_item_;
    std::optional<std::size_t> press_item_;
    core::DipPoint press_dip_{};
    core::DipPoint drag_cursor_dip_{};
    bool dragging_item_{false};
    bool context_menu_open_{false};

    float scroll_offset_dip_{0.0f};
    float max_scroll_dip_{0.0f};
    bool visible_{false};
    bool closing_{false};
    bool dirty_{true};
    double last_render_ms_{0.0};

    core::Spring1D scale_spring_{0.88f, {420.0f, 30.0f, 1.0f, 0.001f, 0.002f}};
    core::Spring1D opacity_spring_{0.0f, {380.0f, 32.0f, 1.0f, 0.002f, 0.002f}};

    platform::ComPtr<IDWriteTextFormat> title_format_;
    platform::ComPtr<IDWriteTextFormat> label_format_;
    platform::ComPtr<IDWriteTextFormat> hint_format_;
    platform::ComPtr<ID2D1SolidColorBrush> shadow_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> bg_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> border_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> hover_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> text_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> placeholder_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> scrollbar_brush_;
    platform::ComPtr<ID2D1SolidColorBrush> drag_accent_brush_;
};

} // namespace peek::ui
