#include "ui/popup_card.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/shell_context_menu.hpp"
#include "platform/win32_raii.hpp"
#include "platform/window_tracker.hpp"

#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace peek::ui {

namespace {

constexpr wchar_t kPopupClassName[] = L"PeekDeckPopupCardWindowClass";
constexpr float kShadowPadDip = 22.0f;
constexpr float kDragThresholdDip = 8.0f;

D2D1_RECT_F ToD2DRect(core::DipRect r) noexcept {
    return D2D1::RectF(r.Left(), r.Top(), r.Right(), r.Bottom());
}

} // namespace

PopupCardWindow::~PopupCardWindow() {
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

core::Status PopupCardWindow::Create(
    HINSTANCE instance,
    render::GraphicsDevice& gfx,
    PopupCallbacks callbacks) {
    instance_ = instance;
    gfx_ = &gfx;
    callbacks_ = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &PopupCardWindow::WndProcStatic;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPopupClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kPopupClassName,
        L"PeekDeck Popup",
        WS_POPUP,
        0,
        0,
        460,
        360,
        nullptr,
        nullptr,
        instance_,
        this);

    if (hwnd_ == nullptr) {
        return std::unexpected(platform::LastWin32Error("CreateWindowExW for PopupCardWindow failed"));
    }

    PEEK_TRY(surface_.Bind(*gfx_, hwnd_, {460, 360}));
    PEEK_TRY(EnsureResources());

    ShowWindow(hwnd_, SW_HIDE);
    visible_ = false;
    return {};
}

core::Status PopupCardWindow::EnsureResources() {
    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) {
        return {};
    }

    auto tf_title = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (!tf_title) return std::unexpected(std::move(tf_title.error()));
    title_format_ = std::move(*tf_title);
    title_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_label = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_label) return std::unexpected(std::move(tf_label.error()));
    label_format_ = std::move(*tf_label);
    label_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    label_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    DWRITE_TRIMMING trim{};
    trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
    platform::ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(gfx_->DWriteFactory()->CreateEllipsisTrimmingSign(label_format_.Get(), &ellipsis))) {
        label_format_->SetTrimming(&trim, ellipsis.Get());
    }

    auto tf_hint = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    if (!tf_hint) return std::unexpected(std::move(tf_hint.error()));
    hint_format_ = std::move(*tf_hint);
    hint_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    hint_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f), &shadow_brush_);
    const float tint_alpha = surface_.HasLiveBackdropBlur() ? 0.44f : 0.88f;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.10f, 0.15f, tint_alpha), &bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f), &border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.99f), &text_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.48f, 0.88f, 0.80f), &placeholder_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f), &scrollbar_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.72f, 1.0f, 0.92f), &drag_accent_brush_);
    return {};
}

void PopupCardWindow::OpenForDeck(
    std::size_t deck_index,
    const core::FolderDeck& deck,
    core::DipRect anchor_card_rect,
    core::DipRect work_area_dip,
    const IconAtlas& icons) {
    active_deck_index_ = deck_index;
    active_deck_ = deck;
    icons_ = &icons;
    hovered_item_.reset();
    press_item_.reset();
    dragging_item_ = false;
    scroll_offset_dip_ = 0.0f;
    closing_ = false;

    layout_ = layout_engine_.ComputePopupLayout(active_deck_, anchor_card_rect, work_area_dip);

    float content_bottom = layout_.header_rect.Bottom() + 16.0f;
    for (const auto& rc : layout_.item_rects) {
        content_bottom = std::max(content_bottom, rc.Bottom() + 18.0f);
    }
    max_scroll_dip_ = std::max(0.0f, content_bottom - layout_.card_rect.height);

    const float dpi_scale = platform::DesktopHost::GetWindowDpiScale(hwnd_);
    surface_.SetDpiScale(dpi_scale);

    const core::DipRect outer_dip{
        layout_.card_rect.x - kShadowPadDip,
        layout_.card_rect.y - kShadowPadDip,
        layout_.card_rect.width + kShadowPadDip * 2.0f,
        layout_.card_rect.height + kShadowPadDip * 2.0f,
    };
    const core::PxRect px_rect = core::ToPx(outer_dip, dpi_scale);

    SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        px_rect.x,
        px_rect.y,
        px_rect.width,
        px_rect.height,
        SWP_SHOWWINDOW);

    (void)surface_.Resize({px_rect.width, px_rect.height});
    surface_.SetGlassCardRect(
        {kShadowPadDip, kShadowPadDip, layout_.card_rect.width, layout_.card_rect.height},
        24.0f);

    scale_spring_.SnapTo(0.88f);
    scale_spring_.SetTarget(1.0f);
    opacity_spring_.SnapTo(0.0f);
    opacity_spring_.SetTarget(1.0f);

    visible_ = true;
    dirty_ = true;
    UpdateVisualTransform();
    (void)Render();

    platform::WindowTracker::ActivateWindow(hwnd_);
    if (GetForegroundWindow() == hwnd_) {
        SetFocus(hwnd_);
    }
}

void PopupCardWindow::RefreshDeck(const core::FolderDeck& deck, const IconAtlas& icons) {
    if (!visible_) return;
    active_deck_ = deck;
    icons_ = &icons;
    hovered_item_.reset();
    const core::DipRect dummy_anchor = layout_.card_rect;
    const float dpi = surface_.DpiScale();
    const core::PxRect work_px = platform::DesktopHost::GetPrimaryWorkAreaPx();
    const core::DipRect work_dip = core::ToDip(work_px, dpi);
    layout_ = layout_engine_.ComputePopupLayout(active_deck_, dummy_anchor, work_dip);
    float content_bottom = layout_.header_rect.Bottom() + 16.0f;
    for (const auto& rc : layout_.item_rects) {
        content_bottom = std::max(content_bottom, rc.Bottom() + 18.0f);
    }
    max_scroll_dip_ = std::max(0.0f, content_bottom - layout_.card_rect.height);
    scroll_offset_dip_ = std::clamp(scroll_offset_dip_, 0.0f, max_scroll_dip_);

    const core::DipRect outer_dip{
        layout_.card_rect.x - kShadowPadDip,
        layout_.card_rect.y - kShadowPadDip,
        layout_.card_rect.width + kShadowPadDip * 2.0f,
        layout_.card_rect.height + kShadowPadDip * 2.0f,
    };
    const core::PxRect px_rect = core::ToPx(outer_dip, dpi);
    SetWindowPos(
        hwnd_,
        nullptr,
        px_rect.x,
        px_rect.y,
        px_rect.width,
        px_rect.height,
        SWP_NOZORDER | SWP_NOACTIVATE);
    (void)surface_.Resize({px_rect.width, px_rect.height});
    surface_.SetGlassCardRect(
        {kShadowPadDip, kShadowPadDip, layout_.card_rect.width, layout_.card_rect.height},
        24.0f);
    UpdateVisualTransform();

    dirty_ = true;
    (void)Render();
}

void PopupCardWindow::CloseAnimated() noexcept {
    if (!visible_ || closing_) {
        return;
    }
    if (dragging_item_) {
        ReleaseCapture();
        dragging_item_ = false;
        press_item_.reset();
        if (callbacks_.on_drag_end) callbacks_.on_drag_end();
    }
    closing_ = true;
    scale_spring_.SetTarget(0.88f);
    opacity_spring_.SetTarget(0.0f);
}

void PopupCardWindow::HideImmediate() noexcept {
    if (dragging_item_) {
        ReleaseCapture();
        if (callbacks_.on_drag_end) callbacks_.on_drag_end();
    }
    visible_ = false;
    closing_ = false;
    dragging_item_ = false;
    press_item_.reset();
    hovered_item_.reset();
    scroll_offset_dip_ = 0.0f;
    scale_spring_.SnapTo(0.88f);
    opacity_spring_.SnapTo(0.0f);
    surface_.SetVisualTransform(0.88f, 0.0f, 0.0f, 0.0f);
    if (hwnd_ != nullptr) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void PopupCardWindow::UpdateVisualTransform() noexcept {
    const core::PxSize sz = surface_.SizePx();
    const float scale = std::clamp(scale_spring_.Value(), 0.72f, 1.12f);
    const float pivot_x = static_cast<float>(sz.width) * 0.5f;
    const float pivot_y = static_cast<float>(sz.height) * 0.5f;
    surface_.SetVisualTransform(scale, pivot_x, pivot_y, std::clamp(opacity_spring_.Value(), 0.0f, 1.0f));
}

bool PopupCardWindow::TickAnimation(float dt_seconds) {
    if (!visible_) {
        return false;
    }

    const bool s_active = scale_spring_.Step(dt_seconds);
    const bool o_active = opacity_spring_.Step(dt_seconds);
    UpdateVisualTransform();

    if (dirty_) {
        (void)Render();
    }

    if (closing_ && !s_active && !o_active) {
        HideImmediate();
        return false;
    }
    return s_active || o_active;
}

core::Status PopupCardWindow::Render() {
    if (!visible_) {
        return {};
    }

    const auto t0 = std::chrono::steady_clock::now();
    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) {
        return {};
    }

    const float w = layout_.card_rect.width;
    const float h = layout_.card_rect.height;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Translation(kShadowPadDip, kShadowPadDip));

    // Soft multi-layer ambient drop shadow
    for (int layer = 4; layer >= 1; --layer) {
        const float spread = static_cast<float>(layer) * 3.5f;
        const float y_off = static_cast<float>(layer) * 2.2f;
        shadow_brush_->SetOpacity(0.11f - static_cast<float>(layer) * 0.018f);
        const D2D1_ROUNDED_RECT sh_rr = D2D1::RoundedRect(
            D2D1::RectF(-spread, -spread + y_off, w + spread, h + spread + y_off),
            24.0f + spread * 0.5f,
            24.0f + spread * 0.5f);
        dc->FillRoundedRectangle(sh_rr, shadow_brush_.Get());
    }

    // Uniform frosted glass card body (clean, no top banner)
    const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), 24.0f, 24.0f);
    dc->FillRoundedRectangle(bg_rr, bg_brush_.Get());
    dc->DrawRoundedRectangle(
        bg_rr,
        dragging_item_ ? drag_accent_brush_.Get() : border_brush_.Get(),
        dragging_item_ ? 1.8f : 1.15f);

    // Header title
    const std::wstring wtitle = platform::Utf8ToWide(active_deck_.title_utf8);
    const D2D1_RECT_F header_rc = ToD2DRect(layout_.header_rect);
    dc->DrawTextW(wtitle.c_str(), static_cast<UINT32>(wtitle.size()), title_format_.Get(), header_rc, text_brush_.Get());

    const float div_y = layout_.header_rect.Bottom() + 4.0f;
    dc->DrawLine(
        D2D1::Point2F(20.0f, div_y),
        D2D1::Point2F(w - 20.0f, div_y),
        border_brush_.Get(),
        0.75f);

    const D2D1_RECT_F clip_rc = D2D1::RectF(8.0f, div_y + 4.0f, w - 8.0f, h - 10.0f);
    dc->PushAxisAlignedClip(clip_rc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    for (std::size_t i = 0; i < active_deck_.items.size() && i < layout_.item_rects.size(); ++i) {
        core::DipRect tile = layout_.item_rects[i];
        tile.y -= scroll_offset_dip_;

        if (tile.Bottom() < div_y || tile.Top() > h) {
            continue;
        }

        const bool is_dragged_src = dragging_item_ && press_item_.has_value() && *press_item_ == i;
        if (!dragging_item_ && hovered_item_.has_value() && *hovered_item_ == i) {
            const D2D1_ROUNDED_RECT hover_rr = D2D1::RoundedRect(ToD2DRect(tile), 14.0f, 14.0f);
            dc->FillRoundedRectangle(hover_rr, hover_brush_.Get());
        }

        constexpr float kIconSize = 46.0f;
        const float icon_x = tile.x + (tile.width - kIconSize) * 0.5f;
        const float icon_y = tile.y + 10.0f;
        const D2D1_RECT_F icon_rc = D2D1::RectF(icon_x, icon_y, icon_x + kIconSize, icon_y + kIconSize);
        const float item_alpha = is_dragged_src ? 0.30f : 1.0f;

        ID2D1Bitmap1* bmp = nullptr;
        if (icons_ != nullptr) {
            if (auto it = icons_->find(active_deck_.items[i].icon_key.Raw()); it != icons_->end()) {
                bmp = it->second.Get();
            }
        }

        if (bmp != nullptr) {
            dc->DrawBitmap(bmp, icon_rc, item_alpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            placeholder_brush_->SetOpacity(item_alpha);
            const D2D1_ROUNDED_RECT ph = D2D1::RoundedRect(icon_rc, 10.0f, 10.0f);
            dc->FillRoundedRectangle(ph, placeholder_brush_.Get());
            placeholder_brush_->SetOpacity(1.0f);
        }

        text_brush_->SetOpacity(item_alpha);
        const std::wstring item_name = platform::Utf8ToWide(active_deck_.items[i].display_name_utf8);
        const D2D1_RECT_F label_rc =
            D2D1::RectF(tile.x + 4.0f, icon_y + kIconSize + 8.0f, tile.Right() - 4.0f, tile.Bottom() - 4.0f);
        dc->DrawTextW(
            item_name.c_str(),
            static_cast<UINT32>(item_name.size()),
            label_format_.Get(),
            label_rc,
            text_brush_.Get());
        text_brush_->SetOpacity(1.0f);
    }

    dc->PopAxisAlignedClip();

    if (active_deck_.items.empty()) {
        const std::wstring empty_msg = L"空文件夹 · 可拖入桌面文件";
        const D2D1_RECT_F empty_rc = D2D1::RectF(20.0f, div_y + 20.0f, w - 20.0f, h - 20.0f);
        dc->DrawTextW(empty_msg.c_str(), static_cast<UINT32>(empty_msg.size()), hint_format_.Get(), empty_rc, text_brush_.Get());
    }

    if (max_scroll_dip_ > 1.0f) {
        const float track_top = div_y + 10.0f;
        const float track_h = std::max(24.0f, (h - 18.0f) - track_top);
        const float ratio = h / (h + max_scroll_dip_);
        const float thumb_h = std::max(28.0f, track_h * ratio);
        const float scroll_frac = scroll_offset_dip_ / max_scroll_dip_;
        const float thumb_y = track_top + (track_h - thumb_h) * scroll_frac;
        const D2D1_ROUNDED_RECT sb_rr =
            D2D1::RoundedRect(D2D1::RectF(w - 9.0f, thumb_y, w - 5.0f, thumb_y + thumb_h), 2.0f, 2.0f);
        dc->FillRoundedRectangle(sb_rr, scrollbar_brush_.Get());
    }

    // Visual lifted ghost & hint when dragging an item inside/out of the popup card
    if (dragging_item_ && press_item_.has_value() && *press_item_ < active_deck_.items.size()) {
        const auto& dragged = active_deck_.items[*press_item_];
        const core::DipRect card_local{0.0f, 0.0f, w, h};
        const bool outside = !card_local.Contains(drag_cursor_dip_);

        // Draw lifted icon ghost while cursor is still within the popup window bounds
        if (!outside) {
            constexpr float kGhostW = 86.0f;
            constexpr float kGhostH = 88.0f;
            const float gx = drag_cursor_dip_.x - kGhostW * 0.5f;
            const float gy = drag_cursor_dip_.y - kGhostH * 0.5f;

            // Soft elevated shadow under grabbed tile
            for (int layer = 3; layer >= 1; --layer) {
                const float sp = static_cast<float>(layer) * 3.0f;
                const float yo = static_cast<float>(layer) * 2.5f + 4.0f;
                shadow_brush_->SetOpacity(0.14f - static_cast<float>(layer) * 0.025f);
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(gx - sp, gy - sp + yo, gx + kGhostW + sp, gy + kGhostH + sp + yo), 18.0f, 18.0f),
                    shadow_brush_.Get());
            }

            const D2D1_ROUNDED_RECT grr = D2D1::RoundedRect(D2D1::RectF(gx, gy, gx + kGhostW, gy + kGhostH), 16.0f, 16.0f);
            dc->FillRoundedRectangle(grr, hover_brush_.Get());
            dc->DrawRoundedRectangle(grr, drag_accent_brush_.Get(), 1.5f);

            constexpr float kGIcon = 50.0f;
            const D2D1_RECT_F girc = D2D1::RectF(
                gx + (kGhostW - kGIcon) * 0.5f,
                gy + 8.0f,
                gx + (kGhostW + kGIcon) * 0.5f,
                gy + 8.0f + kGIcon);
            if (icons_ != nullptr) {
                if (auto it = icons_->find(dragged.icon_key.Raw()); it != icons_->end()) {
                    dc->DrawBitmap(it->second.Get(), girc, 0.96f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                }
            }
            const std::wstring gname = platform::Utf8ToWide(dragged.display_name_utf8);
            const D2D1_RECT_F glbl = D2D1::RectF(gx + 4.0f, gy + 62.0f, gx + kGhostW - 4.0f, gy + kGhostH - 4.0f);
            dc->DrawTextW(gname.c_str(), static_cast<UINT32>(gname.size()), label_format_.Get(), glbl, text_brush_.Get());
        }

        const std::wstring drag_hint = outside ? L"松手放到桌面" : L"拖出卡片外可放到桌面";
        const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
            D2D1::RectF(w * 0.5f - 96.0f, h - 34.0f, w * 0.5f + 96.0f, h - 10.0f),
            12.0f,
            12.0f);
        dc->FillRoundedRectangle(pill, drag_accent_brush_.Get());
        dc->DrawTextW(drag_hint.c_str(), static_cast<UINT32>(drag_hint.size()), hint_format_.Get(), pill.rect, text_brush_.Get());
    }

    auto st = surface_.EndDrawAndPresent(false);
    dirty_ = false;

    const auto t1 = std::chrono::steady_clock::now();
    last_render_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return st;
}

void PopupCardWindow::ShowItemContextMenu(std::size_t item_index) noexcept {
    if (item_index >= active_deck_.items.size()) {
        return;
    }

    POINT screen_pt{};
    GetCursorPos(&screen_pt);
    if (callbacks_.on_request_item_menu) {
        context_menu_open_ = true;
        callbacks_.on_request_item_menu(active_deck_index_, item_index, {screen_pt.x, screen_pt.y});
    }
}

LRESULT CALLBACK PopupCardWindow::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        auto* self = static_cast<PopupCardWindow*>(cs->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    auto* self = reinterpret_cast<PopupCardWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        return self->HandleMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT PopupCardWindow::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE && !context_menu_open_ && !dragging_item_) {
                    CloseAnimated();
                }
                return 0;

            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) {
                    CloseAnimated();
                }
                return 0;

            case WM_MOUSEWHEEL: {
                if (max_scroll_dip_ > 0.0f) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                    const float next = std::clamp(
                        scroll_offset_dip_ - static_cast<float>(delta) * 0.45f,
                        0.0f,
                        max_scroll_dip_);
                    if (next != scroll_offset_dip_) {
                        scroll_offset_dip_ = next;
                        dirty_ = true;
                        (void)Render();
                    }
                }
                return 0;
            }

            case WM_LBUTTONDOWN: {
                const core::DipPoint raw_pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DipPoint card_pt{raw_pt.x - kShadowPadDip, raw_pt.y - kShadowPadDip};
                if (card_pt.y > layout_.header_rect.Bottom() + 4.0f && card_pt.y < layout_.card_rect.height - 8.0f) {
                    if (const auto hit = layout_engine_.HitTestPopupItem(
                            layout_,
                            {card_pt.x, card_pt.y + scroll_offset_dip_});
                        hit.has_value() && *hit < active_deck_.items.size()) {
                        press_item_ = hit;
                        press_dip_ = card_pt;
                        drag_cursor_dip_ = card_pt;
                        dragging_item_ = false;
                        SetCapture(hwnd_);
                    }
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                const float dpi_scale = surface_.DpiScale();
                const core::DipPoint raw_pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    dpi_scale);
                const core::DipPoint card_pt{raw_pt.x - kShadowPadDip, raw_pt.y - kShadowPadDip};

                if (press_item_.has_value()) {
                    drag_cursor_dip_ = card_pt;
                    const float dx = card_pt.x - press_dip_.x;
                    const float dy = card_pt.y - press_dip_.y;
                    if (!dragging_item_ && std::hypot(dx, dy) > kDragThresholdDip) {
                        dragging_item_ = true;
                        dirty_ = true;
                    }
                    if (dragging_item_) {
                        const core::DipRect card_local{0.0f, 0.0f, layout_.card_rect.width, layout_.card_rect.height};
                        if (!card_local.Contains(card_pt) && callbacks_.on_drag_move &&
                            *press_item_ < active_deck_.items.size()) {
                            POINT sp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                            ClientToScreen(hwnd_, &sp);
                            callbacks_.on_drag_move(active_deck_.items[*press_item_], {sp.x, sp.y});
                        } else if (callbacks_.on_drag_end) {
                            callbacks_.on_drag_end();
                        }
                        dirty_ = true;
                        (void)Render();
                    }
                    return 0;
                }

                std::optional<std::size_t> hit;
                if (card_pt.y > layout_.header_rect.Bottom() + 4.0f && card_pt.y < layout_.card_rect.height - 8.0f) {
                    hit = layout_engine_.HitTestPopupItem(layout_, {card_pt.x, card_pt.y + scroll_offset_dip_});
                }
                if (hit != hovered_item_) {
                    hovered_item_ = hit;
                    dirty_ = true;
                    (void)Render();
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (!dragging_item_ && hovered_item_.has_value()) {
                    hovered_item_.reset();
                    dirty_ = true;
                    (void)Render();
                }
                return 0;

            case WM_LBUTTONUP: {
                const float dpi_scale = surface_.DpiScale();
                const core::DipPoint raw_pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    dpi_scale);
                const core::DipPoint card_pt{raw_pt.x - kShadowPadDip, raw_pt.y - kShadowPadDip};
                const core::DipRect card_local{0.0f, 0.0f, layout_.card_rect.width, layout_.card_rect.height};

                if (press_item_.has_value()) {
                    const std::size_t idx = *press_item_;
                    const bool was_drag = dragging_item_;
                    press_item_.reset();
                    dragging_item_ = false;
                    ReleaseCapture();

                    if (was_drag) {
                        if (callbacks_.on_drag_end) callbacks_.on_drag_end();
                        if (!card_local.Contains(card_pt) && callbacks_.on_extract_to_desktop) {
                            POINT sp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                            ClientToScreen(hwnd_, &sp);
                            HideImmediate();
                            callbacks_.on_extract_to_desktop(active_deck_index_, idx, {sp.x, sp.y});
                        } else {
                            dirty_ = true;
                            (void)Render();
                        }
                        return 0;
                    }

                    // Clean click inside popup -> launch item immediately!
                    if (idx < active_deck_.items.size()) {
                        const core::DeckItem chosen = active_deck_.items[idx];
                        CloseAnimated();
                        if (callbacks_.on_launch_item) {
                            callbacks_.on_launch_item(chosen);
                        }
                    }
                    return 0;
                }

                if (!card_local.Contains(card_pt)) {
                    CloseAnimated();
                }
                return 0;
            }

            case WM_RBUTTONUP: {
                const core::DipPoint raw_pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                const core::DipPoint card_pt{raw_pt.x - kShadowPadDip, raw_pt.y - kShadowPadDip};
                if (card_pt.y > layout_.header_rect.Bottom() + 4.0f && card_pt.y < layout_.card_rect.height - 8.0f) {
                    if (const auto hit = layout_engine_.HitTestPopupItem(
                            layout_,
                            {card_pt.x, card_pt.y + scroll_offset_dip_});
                        hit.has_value() && *hit < active_deck_.items.size()) {
                        ShowItemContextMenu(*hit);
                    }
                }
                return 0;
            }

            case WM_DPICHANGED: {
                const UINT new_dpi = HIWORD(wp);
                if (new_dpi > 0U) {
                    surface_.SetDpiScale(static_cast<float>(new_dpi) / 96.0f);
                    dirty_ = true;
                    (void)Render();
                }
                return 0;
            }
        }
    } catch (...) {
        // Never allow C++ exceptions to cross Win32 WndProc ABI boundary.
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace peek::ui
