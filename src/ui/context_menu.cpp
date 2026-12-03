#include "ui/context_menu.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/system_controls.hpp"
#include "platform/window_tracker.hpp"
#include "platform/win32_raii.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>

namespace peek::ui {

namespace {

constexpr wchar_t kMenuMainClass[] = L"PeekDeckFrostedMenuMainClass";
constexpr wchar_t kMenuSubClass[] = L"PeekDeckFrostedMenuSubClass";

constexpr float kMenuShadowPad = 18.0f;
constexpr float kMenuRadius = 15.0f;
constexpr float kMenuPaddingX = 7.0f;
constexpr float kMenuPaddingY = 7.0f;
constexpr float kQuickBarHeight = 52.0f;
constexpr float kRowHeight = 34.0f;
constexpr float kSepHeight = 11.0f;
constexpr float kMinMenuWidth = 248.0f;
constexpr float kSubMenuWidth = 224.0f;
constexpr UINT_PTR kTimerMenuWatch = 9101;

D2D1_RECT_F ToD2D(core::DipRect r) noexcept {
    return D2D1::RectF(r.Left(), r.Top(), r.Right(), r.Bottom());
}

} // namespace

FrostedContextMenu::~FrostedContextMenu() {
    if (sub_panel_.hwnd != nullptr && IsWindow(sub_panel_.hwnd)) {
        DestroyWindow(sub_panel_.hwnd);
        sub_panel_.hwnd = nullptr;
    }
    if (main_panel_.hwnd != nullptr && IsWindow(main_panel_.hwnd)) {
        KillTimer(main_panel_.hwnd, kTimerMenuWatch);
        DestroyWindow(main_panel_.hwnd);
        main_panel_.hwnd = nullptr;
    }
}

core::Status FrostedContextMenu::Create(HINSTANCE instance, render::GraphicsDevice& gfx) {
    instance_ = instance;
    gfx_ = &gfx;

    auto tf_icon = gfx_->CreateTextFormat(L"Segoe Fluent Icons", 14.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_icon) return std::unexpected(std::move(tf_icon.error()));
    icon_format_ = std::move(*tf_icon);
    icon_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    icon_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_qicon = gfx_->CreateTextFormat(L"Segoe Fluent Icons", 16.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_qicon) return std::unexpected(std::move(tf_qicon.error()));
    quick_icon_format_ = std::move(*tf_qicon);
    quick_icon_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    quick_icon_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_qtip = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 10.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_qtip) return std::unexpected(std::move(tf_qtip.error()));
    quick_tip_format_ = std::move(*tf_qtip);
    quick_tip_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    quick_tip_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_label = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_label) return std::unexpected(std::move(tf_label.error()));
    label_format_ = std::move(*tf_label);
    label_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    label_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    auto tf_sc = gfx_->CreateTextFormat(L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_sc) return std::unexpected(std::move(tf_sc.error()));
    shortcut_format_ = std::move(*tf_sc);
    shortcut_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    shortcut_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_chev = gfx_->CreateTextFormat(L"Segoe Fluent Icons", 10.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_chev) return std::unexpected(std::move(tf_chev.error()));
    chevron_format_ = std::move(*tf_chev);
    chevron_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    chevron_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    PEEK_TRY(CreatePanel(main_panel_, false));
    PEEK_TRY(CreatePanel(sub_panel_, true));
    return {};
}

core::Status FrostedContextMenu::CreatePanel(MenuPanel& panel, bool is_submenu) {
    panel.is_submenu = is_submenu;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = is_submenu ? &FrostedContextMenu::SubWndProcStatic : &FrostedContextMenu::MainWndProcStatic;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = is_submenu ? kMenuSubClass : kMenuMainClass;
    RegisterClassExW(&wc);

    const DWORD ex_style =
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
        (is_submenu ? WS_EX_NOACTIVATE : 0U);

    panel.hwnd = CreateWindowExW(
        ex_style,
        wc.lpszClassName,
        L"PeekDeck Menu",
        WS_POPUP,
        0,
        0,
        300,
        240,
        nullptr,
        nullptr,
        instance_,
        this);
    if (panel.hwnd == nullptr) {
        return std::unexpected(platform::LastWin32Error("CreateWindowExW for FrostedContextMenu failed"));
    }

    PEEK_TRY(panel.surface.Bind(*gfx_, panel.hwnd, {300, 240}));
    PEEK_TRY(EnsurePanelBrushes(panel));
    ShowWindow(panel.hwnd, SW_HIDE);
    panel.visible = false;
    return {};
}

core::Status FrostedContextMenu::EnsurePanelBrushes(MenuPanel& panel) {
    ID2D1DeviceContext* dc = panel.surface.D2DContext();
    if (dc == nullptr) return {};

    const float tint_alpha = panel.surface.HasLiveBackdropBlur() ? 0.56f : 0.92f;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f), &panel.shadow_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.11f, 0.16f, tint_alpha), &panel.bg_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), &panel.border_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &panel.divider_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f), &panel.hover_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.26f, 0.28f, 0.24f), &panel.danger_hover_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.97f), &panel.text_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.72f, 0.77f, 0.86f, 0.80f), &panel.muted_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.55f, 0.60f, 0.68f, 0.45f), &panel.disabled_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.52f, 0.52f, 0.96f), &panel.danger_text_brush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.36f, 0.78f, 1.0f, 0.95f), &panel.accent_brush);
    return {};
}

void FrostedContextMenu::LayoutPanel(MenuPanel& panel) noexcept {
    const float width = panel.is_submenu ? kSubMenuWidth : kMinMenuWidth;
    float y = kMenuPaddingY;

    panel.quick_rects.clear();
    if (!panel.model.quick_actions.empty()) {
        const std::size_t n = panel.model.quick_actions.size();
        constexpr float kGap = 4.0f;
        const float avail_w = width - kMenuPaddingX * 2.0f;
        const float btn_w = (avail_w - kGap * static_cast<float>(n > 0 ? n - 1 : 0)) / static_cast<float>(n);
        for (std::size_t i = 0; i < n; ++i) {
            const float bx = kMenuPaddingX + static_cast<float>(i) * (btn_w + kGap);
            panel.quick_rects.push_back({bx, y, btn_w, kQuickBarHeight});
        }
        y += kQuickBarHeight + 8.0f; // includes divider below quick bar
    }

    panel.row_rects.clear();
    panel.row_rects.reserve(panel.model.items.size());
    for (const auto& item : panel.model.items) {
        if (item.is_separator) {
            panel.row_rects.push_back({kMenuPaddingX, y, width - kMenuPaddingX * 2.0f, kSepHeight});
            y += kSepHeight;
        } else {
            panel.row_rects.push_back({kMenuPaddingX, y, width - kMenuPaddingX * 2.0f, kRowHeight});
            y += kRowHeight;
        }
    }

    y += kMenuPaddingY;
    panel.card_size_dip = {width, std::max(48.0f, y)};
}

void FrostedContextMenu::PositionAndShowPanel(MenuPanel& panel, core::PxPoint screen_pt, bool activate) {
    LayoutPanel(panel);
    const float dpi = platform::DesktopHost::GetWindowDpiScale(panel.hwnd);
    panel.surface.SetDpiScale(dpi);

    const core::PxRect work_px = platform::SystemControls::IsNativeTaskbarHidden()
        ? platform::DesktopHost::GetPrimaryMonitorRectPx()
        : platform::DesktopHost::GetPrimaryWorkAreaPx();
    const core::DipRect work_dip = core::ToDip(work_px, dpi);
    const core::DipPoint cursor_dip = core::ToDip(screen_pt, dpi);

    float card_x = cursor_dip.x;
    float card_y = cursor_dip.y;
    // When right-clicking on the Bottom Dock / bottom edge, place the menu cleanly ABOVE the Dock!
    if (!panel.is_submenu && cursor_dip.y > work_dip.Bottom() - 74.0f) {
        card_y = std::min(cursor_dip.y, work_dip.Bottom() - 56.0f) - panel.card_size_dip.height - 8.0f;
    }
    if (card_x + panel.card_size_dip.width > work_dip.Right() - 8.0f) {
        card_x = std::max(work_dip.Left() + 8.0f, cursor_dip.x - panel.card_size_dip.width);
    }
    if (card_y + panel.card_size_dip.height > work_dip.Bottom() - 8.0f) {
        card_y = std::max(work_dip.Top() + 8.0f, work_dip.Bottom() - panel.card_size_dip.height - 8.0f);
    }
    card_y = std::max(work_dip.Top() + 8.0f, card_y);

    panel.screen_card_dip = {card_x, card_y, panel.card_size_dip.width, panel.card_size_dip.height};

    const core::DipRect outer_dip{
        card_x - kMenuShadowPad,
        card_y - kMenuShadowPad,
        panel.card_size_dip.width + kMenuShadowPad * 2.0f,
        panel.card_size_dip.height + kMenuShadowPad * 2.0f,
    };
    const core::PxRect outer_px = core::ToPx(outer_dip, dpi);

    // Show with SWP_NOACTIVATE so focus/UIPI bounces can never prematurely kill the menu!
    SetWindowPos(
        panel.hwnd,
        HWND_TOPMOST,
        outer_px.x,
        outer_px.y,
        outer_px.width,
        outer_px.height,
        SWP_SHOWWINDOW | SWP_NOACTIVATE);

    (void)panel.surface.Resize({outer_px.width, outer_px.height});
    panel.surface.SetGlassCardRect(
        {kMenuShadowPad, kMenuShadowPad, panel.card_size_dip.width, panel.card_size_dip.height},
        kMenuRadius);

    panel.hovered_quick.reset();
    panel.hovered_row.reset();
    panel.visible = true;
    panel.dirty = true;

    if (activate) {
        open_tick_ms_ = GetTickCount64();
        prev_mouse_down_ =
            (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
        panel.scale_spring.SnapTo(0.94f);
        panel.scale_spring.SetTarget(1.0f);
        panel.opacity_spring.SnapTo(0.0f);
        panel.opacity_spring.SetTarget(1.0f);
        const core::PxSize sz = panel.surface.SizePx();
        panel.surface.SetVisualTransform(0.94f, static_cast<float>(sz.width) * 0.5f, 18.0f, 0.0f);
        platform::WindowTracker::ActivateWindow(panel.hwnd);
        if (GetForegroundWindow() == panel.hwnd) {
            SetFocus(panel.hwnd);
        }
        initial_fg_hwnd_ = GetForegroundWindow();
        SetTimer(panel.hwnd, kTimerMenuWatch, 35, nullptr);
    } else {
        panel.scale_spring.SnapTo(1.0f);
        panel.opacity_spring.SnapTo(1.0f);
        const core::PxSize sz = panel.surface.SizePx();
        panel.surface.SetVisualTransform(1.0f, static_cast<float>(sz.width) * 0.5f, static_cast<float>(sz.height) * 0.5f, 1.0f);
    }

    RenderPanel(panel);
}

void FrostedContextMenu::Open(
    ContextMenuModel model,
    core::PxPoint screen_pt,
    CommandCallback on_command,
    std::function<void()> on_closed) {
    CloseSubmenu();
    main_panel_.model = std::move(model);
    on_command_ = std::move(on_command);
    on_closed_ = std::move(on_closed);
    PositionAndShowPanel(main_panel_, screen_pt, true);
}

void FrostedContextMenu::OpenSubmenuForRow(std::size_t row_index) {
    if (row_index >= main_panel_.model.items.size() || main_panel_.model.items[row_index].submenu.empty()) {
        CloseSubmenu();
        return;
    }
    if (open_submenu_row_.has_value() && *open_submenu_row_ == row_index && sub_panel_.visible) {
        return;
    }

    open_submenu_row_ = row_index;
    sub_panel_.model = {};
    sub_panel_.model.items = main_panel_.model.items[row_index].submenu;

    const float dpi = main_panel_.surface.DpiScale();
    const core::PxRect work_px = platform::DesktopHost::GetPrimaryWorkAreaPx();
    const core::DipRect work_dip = core::ToDip(work_px, dpi);
    const core::DipRect row = main_panel_.row_rects[row_index];

    float sub_x = main_panel_.screen_card_dip.Right() + 4.0f;
    if (sub_x + kSubMenuWidth > work_dip.Right() - 8.0f) {
        sub_x = main_panel_.screen_card_dip.Left() - kSubMenuWidth - 4.0f;
    }
    const float sub_y = main_panel_.screen_card_dip.Top() + row.Top() - kMenuPaddingY;
    const core::PxPoint sub_px = core::ToPx(core::DipPoint{sub_x, sub_y}, dpi);

    PositionAndShowPanel(sub_panel_, sub_px, false);
}

void FrostedContextMenu::CloseSubmenu() noexcept {
    open_submenu_row_.reset();
    sub_panel_.visible = false;
    sub_panel_.hovered_row.reset();
    sub_panel_.hovered_quick.reset();
    if (sub_panel_.hwnd != nullptr) {
        ShowWindow(sub_panel_.hwnd, SW_HIDE);
    }
}

void FrostedContextMenu::Close() noexcept {
    const bool was_visible = main_panel_.visible;
    CloseSubmenu();
    main_panel_.visible = false;
    main_panel_.hovered_row.reset();
    main_panel_.hovered_quick.reset();
    main_panel_.scale_spring.SnapTo(1.0f);
    main_panel_.opacity_spring.SnapTo(0.0f);
    if (main_panel_.hwnd != nullptr) {
        KillTimer(main_panel_.hwnd, kTimerMenuWatch);
        ShowWindow(main_panel_.hwnd, SW_HIDE);
    }
    if (was_visible && on_closed_) {
        auto cb = std::move(on_closed_);
        on_closed_ = nullptr;
        cb();
    }
}

bool FrostedContextMenu::TickAnimation(float dt_seconds) {
    if (!main_panel_.visible) {
        return false;
    }
    const bool s = main_panel_.scale_spring.Step(dt_seconds);
    const bool o = main_panel_.opacity_spring.Step(dt_seconds);
    if (s || o) {
        const core::PxSize sz = main_panel_.surface.SizePx();
        main_panel_.surface.SetVisualTransform(
            std::clamp(main_panel_.scale_spring.Value(), 0.85f, 1.05f),
            static_cast<float>(sz.width) * 0.5f,
            18.0f,
            std::clamp(main_panel_.opacity_spring.Value(), 0.0f, 1.0f));
    }
    return s || o;
}

void FrostedContextMenu::RenderPanel(MenuPanel& panel) {
    if (!panel.visible) return;
    ID2D1DeviceContext* dc = panel.surface.BeginDraw();
    if (dc == nullptr) return;

    const float w = panel.card_size_dip.width;
    const float h = panel.card_size_dip.height;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kMenuShadowPad, kMenuShadowPad));

    // Soft ambient shadow around frosted glass menu
    for (int layer = 4; layer >= 1; --layer) {
        const float sp = static_cast<float>(layer) * 2.8f;
        const float yo = static_cast<float>(layer) * 2.0f;
        panel.shadow_brush->SetOpacity(0.11f - static_cast<float>(layer) * 0.018f);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(-sp, -sp + yo, w + sp, h + sp + yo), kMenuRadius + sp * 0.4f, kMenuRadius + sp * 0.4f),
            panel.shadow_brush.Get());
    }

    // Translucent smoked glass body + 1px specular border
    const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), kMenuRadius, kMenuRadius);
    dc->FillRoundedRectangle(bg_rr, panel.bg_brush.Get());
    dc->DrawRoundedRectangle(bg_rr, panel.border_brush.Get(), 1.05f);

    // 1. Top Horizontal Quick-Action Icon Bar (Style 1 signature!)
    if (!panel.model.quick_actions.empty()) {
        for (std::size_t i = 0; i < panel.model.quick_actions.size() && i < panel.quick_rects.size(); ++i) {
            const auto& qa = panel.model.quick_actions[i];
            const core::DipRect rc = panel.quick_rects[i];
            const bool hov = qa.enabled && panel.hovered_quick.has_value() && *panel.hovered_quick == i;

            if (hov) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(ToD2D(rc), 10.0f, 10.0f),
                    qa.destructive ? panel.danger_hover_brush.Get() : panel.hover_brush.Get());
            }

            ID2D1SolidColorBrush* fg = !qa.enabled
                ? panel.disabled_brush.Get()
                : (qa.destructive && hov ? panel.danger_text_brush.Get() : panel.text_brush.Get());

            const D2D1_RECT_F icon_rc = D2D1::RectF(rc.Left(), rc.Top() + 4.0f, rc.Right(), rc.Top() + 31.0f);
            dc->DrawTextW(
                qa.icon_glyph.c_str(),
                static_cast<UINT32>(qa.icon_glyph.size()),
                quick_icon_format_.Get(),
                icon_rc,
                fg);

            const std::wstring tip = platform::Utf8ToWide(qa.tooltip_utf8);
            const D2D1_RECT_F tip_rc = D2D1::RectF(rc.Left(), rc.Top() + 31.0f, rc.Right(), rc.Bottom() - 2.0f);
            dc->DrawTextW(
                tip.c_str(),
                static_cast<UINT32>(tip.size()),
                quick_tip_format_.Get(),
                tip_rc,
                qa.enabled ? (hov ? fg : panel.muted_brush.Get()) : panel.disabled_brush.Get());
        }

        const float div_y = kMenuPaddingY + kQuickBarHeight + 4.0f;
        dc->DrawLine(D2D1::Point2F(12.0f, div_y), D2D1::Point2F(w - 12.0f, div_y), panel.divider_brush.Get(), 0.8f);
    }

    // 2. Vertical Menu Rows with inset rounded capsule hover highlight
    for (std::size_t i = 0; i < panel.model.items.size() && i < panel.row_rects.size(); ++i) {
        const auto& item = panel.model.items[i];
        const core::DipRect rc = panel.row_rects[i];

        if (item.is_separator) {
            const float sy = rc.Top() + rc.height * 0.5f;
            dc->DrawLine(D2D1::Point2F(12.0f, sy), D2D1::Point2F(w - 12.0f, sy), panel.divider_brush.Get(), 0.8f);
            continue;
        }

        const bool is_open_sub = !panel.is_submenu && open_submenu_row_.has_value() && *open_submenu_row_ == i;
        const bool hov = item.enabled && ((panel.hovered_row.has_value() && *panel.hovered_row == i) || is_open_sub);
        if (hov) {
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(ToD2D(rc), 8.5f, 8.5f),
                item.destructive ? panel.danger_hover_brush.Get() : panel.hover_brush.Get());
        }

        ID2D1SolidColorBrush* fg = !item.enabled
            ? panel.disabled_brush.Get()
            : (item.destructive ? panel.danger_text_brush.Get() : panel.text_brush.Get());

        // Left monochrome vector icon (or checkmark if checked)
        const std::wstring glyph = item.checked ? L"\uE73E" : item.icon_glyph;
        if (!glyph.empty()) {
            const D2D1_RECT_F irc = D2D1::RectF(rc.Left() + 6.0f, rc.Top(), rc.Left() + 30.0f, rc.Bottom());
            dc->DrawTextW(
                glyph.c_str(),
                static_cast<UINT32>(glyph.size()),
                icon_format_.Get(),
                irc,
                item.checked ? panel.accent_brush.Get() : fg);
        }

        // Main label
        const std::wstring wlabel = platform::Utf8ToWide(item.label_utf8);
        const D2D1_RECT_F lrc = D2D1::RectF(rc.Left() + 34.0f, rc.Top(), rc.Right() - 28.0f, rc.Bottom());
        dc->DrawTextW(wlabel.c_str(), static_cast<UINT32>(wlabel.size()), label_format_.Get(), lrc, fg);

        // Right chevron (submenu) or muted shortcut hint
        if (!item.submenu.empty()) {
            const wchar_t chev[] = L"\uE76C";
            const D2D1_RECT_F crc = D2D1::RectF(rc.Right() - 26.0f, rc.Top(), rc.Right() - 10.0f, rc.Bottom());
            dc->DrawTextW(chev, 1, chevron_format_.Get(), crc, panel.muted_brush.Get());
        } else if (!item.shortcut_utf8.empty()) {
            const std::wstring wsc = platform::Utf8ToWide(item.shortcut_utf8);
            const D2D1_RECT_F src = D2D1::RectF(rc.Left() + 100.0f, rc.Top(), rc.Right() - 10.0f, rc.Bottom());
            dc->DrawTextW(wsc.c_str(), static_cast<UINT32>(wsc.size()), shortcut_format_.Get(), src, panel.muted_brush.Get());
        }
    }

    (void)panel.surface.EndDrawAndPresent(false);
    panel.dirty = false;
}

void FrostedContextMenu::DispatchCommand(std::uint32_t cmd_id) {
    auto cb = on_command_;
    Close();
    if (cb && cmd_id != 0) {
        cb(cmd_id);
    }
}

LRESULT CALLBACK FrostedContextMenu::MainWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        auto* self = static_cast<FrostedContextMenu*>(cs->lpCreateParams);
        if (self != nullptr) self->main_panel_.hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    auto* self = reinterpret_cast<FrostedContextMenu*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        return self->HandlePanelMessage(self->main_panel_, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK FrostedContextMenu::SubWndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        auto* self = static_cast<FrostedContextMenu*>(cs->lpCreateParams);
        if (self != nullptr) self->sub_panel_.hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    auto* self = reinterpret_cast<FrostedContextMenu*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        return self->HandlePanelMessage(self->sub_panel_, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FrostedContextMenu::HandlePanelMessage(MenuPanel& panel, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                // Never activate/bounce focus on click so menus invoked from WS_EX_NOACTIVATE Dock
                // or over elevated windows stay 100% stable and dispatch clicks cleanly.
                return MA_NOACTIVATE;

            case WM_TIMER:
                if (!panel.is_submenu && wp == kTimerMenuWatch && main_panel_.visible) {
                    if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                        Close();
                        return 0;
                    }

                    const bool cur_down =
                        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
                    if (cur_down && !prev_mouse_down_) {
                        POINT pt{};
                        if (GetCursorPos(&pt)) {
                            const core::DipPoint p_dip =
                                core::ToDip(core::PxPoint{pt.x, pt.y}, main_panel_.surface.DpiScale());
                            const bool in_main = main_panel_.screen_card_dip.Contains(p_dip);
                            const bool in_sub = sub_panel_.visible && sub_panel_.screen_card_dip.Contains(p_dip);
                            if (!in_main && !in_sub) {
                                Close();
                                return 0;
                            }
                        }
                    }
                    prev_mouse_down_ = cur_down;

                    const HWND cur_fg = GetForegroundWindow();
                    const std::uint64_t elapsed = GetTickCount64() - open_tick_ms_;
                    if (elapsed < 260ULL) {
                        if (initial_fg_hwnd_ == nullptr && cur_fg != nullptr) {
                            initial_fg_hwnd_ = cur_fg;
                        }
                    } else if (cur_fg != nullptr &&
                               cur_fg != initial_fg_hwnd_ &&
                               cur_fg != main_panel_.hwnd &&
                               cur_fg != sub_panel_.hwnd) {
                        Close();
                        return 0;
                    }
                    return 0;
                }
                break;

            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) {
                    Close();
                }
                return 0;

            case WM_MOUSEMOVE: {
                const core::DipPoint raw = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    panel.surface.DpiScale());
                const core::DipPoint pt{raw.x - kMenuShadowPad, raw.y - kMenuShadowPad};

                std::optional<std::size_t> new_q;
                for (std::size_t i = 0; i < panel.quick_rects.size(); ++i) {
                    if (panel.quick_rects[i].Contains(pt)) {
                        new_q = i;
                        break;
                    }
                }

                std::optional<std::size_t> new_r;
                if (!new_q.has_value()) {
                    for (std::size_t i = 0; i < panel.row_rects.size(); ++i) {
                        if (!panel.model.items[i].is_separator && panel.row_rects[i].Contains(pt)) {
                            new_r = i;
                            break;
                        }
                    }
                }

                if (new_q != panel.hovered_quick || new_r != panel.hovered_row) {
                    panel.hovered_quick = new_q;
                    panel.hovered_row = new_r;
                    if (!panel.is_submenu) {
                        if (new_r.has_value() && !panel.model.items[*new_r].submenu.empty()) {
                            OpenSubmenuForRow(*new_r);
                        } else if (new_q.has_value() || new_r.has_value()) {
                            CloseSubmenu();
                        }
                    }
                    RenderPanel(panel);
                }

                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, panel.hwnd, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (panel.hovered_quick.has_value() || panel.hovered_row.has_value()) {
                    panel.hovered_quick.reset();
                    panel.hovered_row.reset();
                    RenderPanel(panel);
                }
                return 0;

            case WM_LBUTTONUP: {
                const core::DipPoint raw = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    panel.surface.DpiScale());
                const core::DipPoint pt{raw.x - kMenuShadowPad, raw.y - kMenuShadowPad};

                for (std::size_t i = 0; i < panel.quick_rects.size(); ++i) {
                    if (panel.quick_rects[i].Contains(pt)) {
                        const auto& qa = panel.model.quick_actions[i];
                        if (qa.enabled) DispatchCommand(qa.id);
                        return 0;
                    }
                }

                for (std::size_t i = 0; i < panel.row_rects.size(); ++i) {
                    if (!panel.model.items[i].is_separator && panel.row_rects[i].Contains(pt)) {
                        const auto& it = panel.model.items[i];
                        if (it.enabled && it.submenu.empty()) {
                            DispatchCommand(it.id);
                        }
                        return 0;
                    }
                }

                // Clicked outside the glass card inside transparent shadow padding -> dismiss
                const core::DipRect card_local{0.0f, 0.0f, panel.card_size_dip.width, panel.card_size_dip.height};
                if (!card_local.Contains(pt)) {
                    Close();
                }
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(panel.hwnd, msg, wp, lp);
}

} // namespace peek::ui
