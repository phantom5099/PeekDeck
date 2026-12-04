#include "ui/window_ribbon.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/win32_raii.hpp"

#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

namespace peek::ui {

namespace {

constexpr wchar_t kRibbonClassName[] = L"PeekDeckWindowRibbonClass";
constexpr float kCardRadiusDip = 16.0f;
constexpr float kPreviewRadiusDip = 10.0f;
constexpr float kTopBarHeightDip = 42.0f;
constexpr float kTopBarYDip = 20.0f;
constexpr float kFilterPillWidthDip = 340.0f;
constexpr float kFilterPillHeightDip = 38.0f;
constexpr float kFilterPillYDip = 72.0f;
constexpr std::size_t kMaxWorkflows = 8;

D2D1_RECT_F ToD2D(core::DipRect r) noexcept {
    return D2D1::RectF(r.Left(), r.Top(), r.Right(), r.Bottom());
}

void DrawSnapVectorIcon(
    ID2D1DeviceContext* dc,
    core::DipRect rc,
    bool left_half,
    ID2D1Brush* brush) noexcept {
    const float w = 13.0f;
    const float h = 10.5f;
    const float x = rc.Center().x - w * 0.5f;
    const float y = rc.Center().y - h * 0.5f;
    const D2D1_ROUNDED_RECT outer = D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), 2.2f, 2.2f);
    dc->DrawRoundedRectangle(outer, brush, 1.25f);

    const float pad = 2.0f;
    const float half_w = (w - pad * 2.0f) * 0.48f;
    const D2D1_RECT_F fill_rc = left_half
        ? D2D1::RectF(x + pad, y + pad, x + pad + half_w, y + h - pad)
        : D2D1::RectF(x + w - pad - half_w, y + pad, x + w - pad, y + h - pad);
    dc->FillRoundedRectangle(D2D1::RoundedRect(fill_rc, 1.0f, 1.0f), brush);
}

void DrawMaximizeVectorIcon(
    ID2D1DeviceContext* dc,
    core::DipRect rc,
    bool is_maximized,
    ID2D1Brush* brush) noexcept {
    const float w = 11.5f;
    const float h = 9.5f;
    const float x = rc.Center().x - w * 0.5f;
    const float y = rc.Center().y - h * 0.5f;
    if (is_maximized) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + 2.0f, y, x + w, y + h - 2.0f), 1.6f, 1.6f),
            brush,
            1.15f);
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x, y + 2.0f, x + w - 2.0f, y + h), 1.6f, 1.6f),
            brush,
            1.25f);
    } else {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), 2.0f, 2.0f),
            brush,
            1.25f);
    }
}

} // namespace

WindowRibbonOverview::~WindowRibbonOverview() {
    slots_.clear();
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

core::Status WindowRibbonOverview::Create(HINSTANCE instance, render::GraphicsDevice& gfx) {
    instance_ = instance;
    gfx_ = &gfx;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &WindowRibbonOverview::WndProcStatic;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kRibbonClassName;
    RegisterClassExW(&wc);

    const core::PxRect screen_px = platform::DesktopHost::GetPrimaryMonitorRectPx();
    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kRibbonClassName,
        L"PeekDeck Overview",
        WS_POPUP,
        screen_px.x,
        screen_px.y,
        std::max(640, screen_px.width),
        std::max(400, screen_px.height),
        nullptr,
        nullptr,
        instance_,
        this);
    if (hwnd_ == nullptr) {
        return std::unexpected(platform::LastWin32Error("CreateWindowExW for WindowRibbonOverview failed"));
    }

    PEEK_TRY(surface_.Bind(*gfx_, hwnd_, {std::max(640, screen_px.width), std::max(400, screen_px.height)}));
    PEEK_TRY(EnsureResources());
    platform::DwmThumbnail::SetExcludedFromPeek(hwnd_, true);

    ShowWindow(hwnd_, SW_HIDE);
    visible_ = false;
    return {};
}

core::Status WindowRibbonOverview::EnsureResources() {
    ID2D1DeviceContext* dc = surface_.D2DContext();
    if (dc == nullptr) {
        return {};
    }

    auto tf_pill = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    if (!tf_pill) return std::unexpected(std::move(tf_pill.error()));
    pill_text_format_ = std::move(*tf_pill);
    pill_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    pill_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    auto tf_tab = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM);
    if (!tf_tab) return std::unexpected(std::move(tf_tab.error()));
    tab_text_format_ = std::move(*tf_tab);
    tab_text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tab_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tab_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    auto tf_card = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    if (!tf_card) return std::unexpected(std::move(tf_card.error()));
    card_title_format_ = std::move(*tf_card);
    card_title_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    card_title_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    DWRITE_TRIMMING trim{};
    trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
    platform::ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(gfx_->DWriteFactory()->CreateEllipsisTrimmingSign(card_title_format_.Get(), &ellipsis))) {
        card_title_format_->SetTrimming(&trim, ellipsis.Get());
    }

    auto tf_icon = gfx_->CreateTextFormat(L"Segoe Fluent Icons", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_icon) return std::unexpected(std::move(tf_icon.error()));
    icon_format_ = std::move(*tf_icon);
    icon_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    icon_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_empty_icon = gfx_->CreateTextFormat(L"Segoe Fluent Icons", 32.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_empty_icon) return std::unexpected(std::move(tf_empty_icon.error()));
    empty_icon_format_ = std::move(*tf_empty_icon);
    empty_icon_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    empty_icon_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    auto tf_empty = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 15.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_empty) return std::unexpected(std::move(tf_empty.error()));
    empty_format_ = std::move(*tf_empty);
    empty_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    empty_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    const float backdrop_alpha = surface_.HasLiveBackdropBlur() ? 0.50f : 0.88f;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.06f, 0.11f, backdrop_alpha), &backdrop_tint_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.12f, 0.19f, 0.76f), &pill_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.56f, 0.78f, 0.34f), &tab_active_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.13f, 0.20f, 0.80f), &card_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.06f, 0.10f, 0.86f), &preview_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.84f, 1.0f, 0.96f), &focus_border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.80f, 1.0f, 0.20f), &focus_glow_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f), &hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.28f, 0.30f, 0.32f), &danger_hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.56f, 0.56f, 0.98f), &danger_text_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.98f), &text_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.74f, 0.80f, 0.90f, 0.78f), &muted_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f), &shadow_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f), &dot_inactive_brush_);

    const float dashes[] = {5.0f, 5.0f};
    D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND,
        10.0f,
        D2D1_DASH_STYLE_CUSTOM,
        0.0f);
    gfx_->D2DFactory()->CreateStrokeStyle(props, dashes, 2, &dashed_stroke_);
    return {};
}

void WindowRibbonOverview::RefreshWindowList() {
    slots_.clear();
    card_entries_.clear();

    auto windows = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
    ID2D1DeviceContext* dc = surface_.D2DContext();

    slots_.reserve(windows.size());
    card_entries_.reserve(windows.size());
    for (auto& w : windows) {
        LiveWindowSlot slot{};
        slot.info = std::move(w);
        if (slot.thumb.Register(hwnd_, slot.info.hwnd)) {
            slot.source_px = slot.thumb.QuerySourceSize();
        }
        if (dc != nullptr) {
            if (auto hbmp = platform::WindowTracker::ExtractWindowIconBitmap(
                    slot.info.hwnd,
                    slot.info.exe_path_utf8,
                    48);
                hbmp) {
                if (auto bmp = gfx_->CreateBitmapFromHBitmap(dc, hbmp.get()); bmp) {
                    slot.icon_bmp = std::move(*bmp);
                }
            }
        }
        card_entries_.push_back(slot.info.ToCardEntry());
        slots_.push_back(std::move(slot));
    }

    workflows_.ReconcileWindows(card_entries_);
}

void WindowRibbonOverview::RecomputeCardGeometries() noexcept {
    card_geoms_.clear();
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t active_wf = workflows_.ActiveIndex();

    if (view_mode_ == core::OverviewViewMode::Grid) {
        if (active_wf < wf_filtered_indices_.size()) {
            card_geoms_ = core::RibbonLayoutEngine::ComputeGridLayout(
                vp,
                card_entries_,
                wf_filtered_indices_[active_wf],
                filter_bar_visible_,
                active_wf);
        }
        return;
    }

    const float wf_scroll = workflow_scroll_spring_.Value();
    for (std::size_t wf_i = 0; wf_i < workflows_.Count() && wf_i < wf_filtered_indices_.size(); ++wf_i) {
        const float row_delta = static_cast<float>(wf_i) - wf_scroll;
        if (std::fabs(row_delta) > 1.35f) {
            continue;
        }
        const float h_scroll = (wf_i == active_wf)
            ? scroll_spring_.Value()
            : workflows_.Workflows()[wf_i].scroll_pos;
        auto row_cards = core::RibbonLayoutEngine::ComputeRibbonLayout(
            vp,
            card_entries_,
            wf_filtered_indices_[wf_i],
            h_scroll,
            filter_bar_visible_,
            row_delta,
            wf_i);
        for (auto& c : row_cards) {
            card_geoms_.push_back(c);
        }
    }
}

void WindowRibbonOverview::RebuildFilterAndLayout(bool snap_horizontal_scroll, bool snap_vertical_scroll) {
    wf_filtered_indices_.clear();
    wf_filtered_indices_.resize(workflows_.Count());

    for (std::size_t i = 0; i < workflows_.Count(); ++i) {
        wf_filtered_indices_[i] = workflows_.FilterWorkflowEntries(i, card_entries_, filter_query_utf8_);
        auto& wf = workflows_.Workflows()[i];
        if (wf_filtered_indices_[i].empty()) {
            wf.selected_slot = 0;
            wf.scroll_pos = 0.0f;
        } else {
            wf.selected_slot = std::min(wf.selected_slot, wf_filtered_indices_[i].size() - 1);
            wf.scroll_pos = std::clamp(wf.scroll_pos, 0.0f, static_cast<float>(wf_filtered_indices_[i].size() - 1));
        }
    }

    const std::size_t active_wf = workflows_.ActiveIndex();
    const float target_v = static_cast<float>(active_wf);
    if (snap_vertical_scroll) {
        workflow_scroll_spring_.SnapTo(target_v);
    } else {
        workflow_scroll_spring_.SetTarget(target_v);
    }

    const float target_h = (active_wf < workflows_.Count() && !wf_filtered_indices_[active_wf].empty())
        ? static_cast<float>(workflows_.Workflows()[active_wf].selected_slot)
        : 0.0f;
    if (snap_horizontal_scroll) {
        scroll_spring_.SnapTo(target_h);
    } else {
        scroll_spring_.SetTarget(target_h);
    }

    RecomputeCardGeometries();
}

void WindowRibbonOverview::HideAllThumbnails() noexcept {
    for (auto& s : slots_) {
        s.thumb.Hide();
    }
}

void WindowRibbonOverview::SyncThumbnails() noexcept {
    if (!visible_ || closing_) {
        HideAllThumbnails();
        return;
    }

    std::vector<bool> shown(slots_.size(), false);
    const core::PxSize vp_px = surface_.SizePx();
    const float dpi = surface_.DpiScale();
    const float open_alpha = std::clamp(open_spring_.Value(), 0.0f, 1.0f);

    // Keep live DWM thumbnails strictly below the top workflow bar & optional filter bar!
    const float top_clip_dip = filter_bar_visible_ ? (kFilterPillYDip + kFilterPillHeightDip + 8.0f) : (kTopBarYDip + kTopBarHeightDip + 8.0f);
    const std::int32_t top_clip_px = std::clamp(
        static_cast<std::int32_t>(std::lround(top_clip_dip * dpi)),
        0,
        std::max(0, vp_px.height - 16));
    const core::PxSize clipped_vp{vp_px.width, vp_px.height - top_clip_px};

    const bool dragging_card =
        (drag_axis_ == DragAxis::MoveCardToWorkflow && drag_card_entry_idx_.has_value());

    for (const auto& g : card_geoms_) {
        if (!g.visible || g.entry_index >= slots_.size()) {
            continue;
        }
        // When lifting a card to drag across workflows, route its live DWM thumbnail to the floating ghost!
        if (dragging_card && g.entry_index == *drag_card_entry_idx_) {
            continue;
        }
        auto& slot = slots_[g.entry_index];
        if (!slot.thumb.IsValid()) {
            continue;
        }
        if (slot.source_px.width <= 0 || slot.source_px.height <= 0) {
            slot.source_px = slot.thumb.QuerySourceSize();
        }
        if (slot.source_px.width <= 0 || slot.source_px.height <= 0) {
            slot.thumb.Hide();
            continue;
        }

        core::PxRect preview_px = core::ToPx(g.preview_rect, dpi);
        preview_px.y -= top_clip_px;
        core::ClippedThumbRects clipped =
            core::RibbonLayoutEngine::ComputeClippedThumbnailRects(preview_px, clipped_vp, slot.source_px);
        if (!clipped.visible) {
            slot.thumb.Hide();
            continue;
        }
        clipped.dest_px.y += top_clip_px;

        const float alpha = std::clamp(g.opacity * open_alpha, 0.0f, 1.0f);
        const auto opacity_u8 = static_cast<std::uint8_t>(std::lround(alpha * 255.0f));
        slot.thumb.Update(clipped.dest_px, clipped.src_px, opacity_u8, opacity_u8 > 4U);
        shown[g.entry_index] = true;
    }

    // Mount the grabbed window's live GPU DWM thumbnail directly inside the floating cursor ghost card!
    if (dragging_card && *drag_card_entry_idx_ < slots_.size()) {
        auto& dslot = slots_[*drag_card_entry_idx_];
        if (dslot.thumb.IsValid()) {
            if (dslot.source_px.width <= 0 || dslot.source_px.height <= 0) {
                dslot.source_px = dslot.thumb.QuerySourceSize();
            }
            if (dslot.source_px.width > 0 && dslot.source_px.height > 0) {
                const core::PxRect ghost_px = core::ToPx(DragGhostPreviewRect(), dpi);
                const core::ClippedThumbRects gclip =
                    core::RibbonLayoutEngine::ComputeClippedThumbnailRects(ghost_px, vp_px, dslot.source_px);
                if (gclip.visible) {
                    const auto ghost_op = static_cast<std::uint8_t>(std::lround(std::clamp(0.95f * open_alpha, 0.0f, 1.0f) * 255.0f));
                    dslot.thumb.Update(gclip.dest_px, gclip.src_px, ghost_op, ghost_op > 4U);
                    shown[*drag_card_entry_idx_] = true;
                }
            }
        }
    }

    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (!shown[i]) {
            slots_[i].thumb.Hide();
        }
    }
}

void WindowRibbonOverview::Open() {
    if (hwnd_ == nullptr) {
        return;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    core::PxRect mon_px = platform::DesktopHost::GetPrimaryMonitorRectPx();
    if (GetMonitorInfoW(mon, &mi)) {
        mon_px = {
            mi.rcMonitor.left,
            mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
        };
    }

    SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        mon_px.x,
        mon_px.y,
        mon_px.width,
        mon_px.height,
        SWP_SHOWWINDOW);

    const float dpi = platform::DesktopHost::GetWindowDpiScale(hwnd_);
    surface_.SetDpiScale(dpi);
    (void)surface_.Resize({mon_px.width, mon_px.height});
    const core::DipSize vp_dip = core::ToDip(core::PxSize{mon_px.width, mon_px.height}, dpi);
    surface_.SetGlassCardRect({0.0f, 0.0f, vp_dip.width, vp_dip.height}, 0.0f);

    filter_query_utf8_.clear();
    filter_bar_visible_ = false;
    hovered_card_.reset();
    hovered_action_ = core::CardQuickAction::None;
    hovered_wf_tab_.reset();
    hovered_wf_close_.reset();
    pointer_down_ = false;
    drag_axis_ = DragAxis::None;
    drag_card_entry_idx_.reset();
    drag_origin_wf_ = 0;
    drag_drop_kind_ = CardDropTargetKind::None;
    drag_drop_wf_target_.reset();
    workflow_state_changed_ = false;
    wheel_accum_ = 0;
    last_wheel_tick_ms_ = 0;
    last_step_tick_ms_ = 0;
    closing_ = false;
    visible_ = true;

    RefreshWindowList();

    // If active workflow has >= 2 windows and the first is currently active, focus the 2nd for instant Alt+Tab feel
    const std::size_t active_wf = workflows_.ActiveIndex();
    auto active_list = workflows_.FilterWorkflowEntries(active_wf, card_entries_, "");
    if (active_list.size() >= 2 && active_list[0] < slots_.size() && slots_[active_list[0]].info.is_active) {
        workflows_.Workflows()[active_wf].selected_slot = 1;
    } else {
        workflows_.Workflows()[active_wf].selected_slot = 0;
    }
    RebuildFilterAndLayout(true, true);

    open_spring_.SnapTo(0.0f);
    open_spring_.SetTarget(1.0f);
    surface_.SetVisualTransform(
        1.0f,
        static_cast<float>(mon_px.width) * 0.5f,
        static_cast<float>(mon_px.height) * 0.5f,
        0.0f);

    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::Toggle() {
    if (visible_ && !closing_) {
        Close();
    } else {
        Open();
    }
}

void WindowRibbonOverview::Close() noexcept {
    if (!visible_) {
        return;
    }
    HideAllThumbnails();
    slots_.clear();
    card_entries_.clear();
    wf_filtered_indices_.clear();
    card_geoms_.clear();
    pointer_down_ = false;
    drag_axis_ = DragAxis::None;
    drag_card_entry_idx_.reset();
    drag_drop_kind_ = CardDropTargetKind::None;
    drag_drop_wf_target_.reset();
    workflow_state_changed_ = false;
    visible_ = false;
    closing_ = false;
    open_spring_.SnapTo(0.0f);
    if (hwnd_ != nullptr) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

bool WindowRibbonOverview::IsAnimating() const noexcept {
    if (!visible_) {
        return false;
    }
    return !scroll_spring_.IsSettled() ||
           !workflow_scroll_spring_.IsSettled() ||
           !open_spring_.IsSettled();
}

bool WindowRibbonOverview::TickAnimation(float dt_seconds) {
    if (!visible_) {
        return false;
    }
    const bool h_moved = scroll_spring_.Step(dt_seconds);
    const bool v_moved = workflow_scroll_spring_.Step(dt_seconds);
    const bool o_moved = open_spring_.Step(dt_seconds);
    if (h_moved || v_moved || o_moved || dirty_) {
        const core::PxSize sz = surface_.SizePx();
        const float op = std::clamp(open_spring_.Value(), 0.0f, 1.0f);
        surface_.SetVisualTransform(1.0f, static_cast<float>(sz.width) * 0.5f, static_cast<float>(sz.height) * 0.5f, op);

        const std::size_t active_wf = workflows_.ActiveIndex();
        if (active_wf < workflows_.Count()) {
            workflows_.Workflows()[active_wf].scroll_pos = scroll_spring_.Value();
        }
        RecomputeCardGeometries();
        if (drag_axis_ == DragAxis::MoveCardToWorkflow && v_moved) {
            UpdateCardDropTarget(drag_curr_dip_);
        }
        (void)Render();
    }
    return h_moved || v_moved || o_moved;
}

void WindowRibbonOverview::ComputeTopBarLayout(
    core::DipRect& out_bar,
    std::vector<WorkflowTabLayout>& out_tabs,
    core::DipRect& out_add_btn,
    core::DipRect& out_search_btn,
    core::DipRect& out_mode_btn) const noexcept {
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t count = workflows_.Count();
    const bool can_delete = count >= 2;
    const bool can_add = count < kMaxWorkflows;

    constexpr float kPadX = 7.0f;
    constexpr float kTabGap = 5.0f;
    constexpr float kTabH = 30.0f;
    constexpr float kBtnSz = 30.0f;
    const float tab_w = can_delete ? 96.0f : 86.0f;

    float content_w = kPadX * 2.0f +
                      static_cast<float>(count) * tab_w +
                      static_cast<float>(count > 0 ? count - 1 : 0) * kTabGap;
    if (can_add) {
        content_w += kTabGap + kBtnSz;
    }
    // Divider + Search + ViewMode
    content_w += 14.0f + kBtnSz + 4.0f + kBtnSz;

    const float bar_w = std::min(vp.width - 32.0f, content_w);
    out_bar = {(vp.width - bar_w) * 0.5f, kTopBarYDip, bar_w, kTopBarHeightDip};

    const float item_y = out_bar.y + (kTopBarHeightDip - kTabH) * 0.5f;
    float x = out_bar.x + kPadX;

    out_tabs.clear();
    out_tabs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        WorkflowTabLayout tl{};
        tl.workflow_index = i;
        tl.tab_rect = {x, item_y, tab_w, kTabH};
        tl.show_close = can_delete &&
                        (i == workflows_.ActiveIndex() ||
                         (hovered_wf_tab_.has_value() && *hovered_wf_tab_ == i));
        tl.close_rect = {tl.tab_rect.Right() - 22.0f, item_y + 5.0f, 18.0f, 20.0f};
        out_tabs.push_back(tl);
        x += tab_w + kTabGap;
    }

    if (can_add) {
        out_add_btn = {x, item_y, kBtnSz, kBtnSz};
    } else {
        out_add_btn = {};
    }

    out_mode_btn = {out_bar.Right() - kPadX - kBtnSz, item_y, kBtnSz, kBtnSz};
    out_search_btn = {out_mode_btn.x - 4.0f - kBtnSz, item_y, kBtnSz, kBtnSz};
}

core::DipRect WindowRibbonOverview::FilterPillRect() const noexcept {
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    return {(vp.width - kFilterPillWidthDip) * 0.5f, kFilterPillYDip, kFilterPillWidthDip, kFilterPillHeightDip};
}

core::DipRect WindowRibbonOverview::FilterClearBtnRect() const noexcept {
    const core::DipRect fp = FilterPillRect();
    return {fp.Right() - 32.0f, fp.y + 5.0f, 26.0f, 28.0f};
}

std::optional<std::size_t> WindowRibbonOverview::HitTestHorizontalDot(core::DipPoint pt) const noexcept {
    const std::size_t active_wf = workflows_.ActiveIndex();
    if (view_mode_ != core::OverviewViewMode::Ribbon || active_wf >= wf_filtered_indices_.size()) {
        return std::nullopt;
    }
    const std::size_t n = wf_filtered_indices_[active_wf].size();
    if (n < 2) {
        return std::nullopt;
    }
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t sel = workflows_.Workflows()[active_wf].selected_slot;
    constexpr float kDot = 7.0f;
    constexpr float kActiveW = 24.0f;
    constexpr float kGap = 8.0f;
    const float total_w = static_cast<float>(n - 1) * (kDot + kGap) + kActiveW;
    float x = (vp.width - total_w) * 0.5f;
    const float cy = vp.height - 28.0f;
    for (std::size_t i = 0; i < n; ++i) {
        const float w = (i == sel) ? kActiveW : kDot;
        if (core::DipRect{x - 3.0f, cy - 10.0f, w + 6.0f, 20.0f}.Contains(pt)) {
            return i;
        }
        x += w + kGap;
    }
    return std::nullopt;
}

std::optional<std::size_t> WindowRibbonOverview::HitTestVerticalWorkflowDot(core::DipPoint pt) const noexcept {
    const std::size_t n = workflows_.Count();
    if (n < 2) {
        return std::nullopt;
    }
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t active = workflows_.ActiveIndex();
    constexpr float kDot = 7.0f;
    constexpr float kActiveH = 24.0f;
    constexpr float kGap = 8.0f;
    const float total_h = static_cast<float>(n - 1) * (kDot + kGap) + kActiveH;
    float y = (vp.height - total_h) * 0.5f;
    const float cx = vp.width - 24.0f;
    for (std::size_t i = 0; i < n; ++i) {
        const float h = (i == active) ? kActiveH : kDot;
        if (core::DipRect{cx - 12.0f, y - 3.0f, 24.0f, h + 6.0f}.Contains(pt)) {
            return i;
        }
        y += h + kGap;
    }
    return std::nullopt;
}

core::DipRect WindowRibbonOverview::DragGhostCardRect() const noexcept {
    constexpr float kGhostW = 264.0f;
    constexpr float kGhostH = 158.0f;
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const float gx = std::clamp(drag_curr_dip_.x - kGhostW * 0.5f, 8.0f, std::max(8.0f, vp.width - kGhostW - 8.0f));
    const float gy = std::clamp(drag_curr_dip_.y - 48.0f, 6.0f, std::max(6.0f, vp.height - kGhostH - 6.0f));
    return {gx, gy, kGhostW, kGhostH};
}

core::DipRect WindowRibbonOverview::DragGhostPreviewRect() const noexcept {
    const core::DipRect rc = DragGhostCardRect();
    return {rc.x + 8.0f, rc.y + 32.0f, rc.width - 16.0f, rc.height - 62.0f};
}

void WindowRibbonOverview::UpdateCardDropTarget(core::DipPoint pt) noexcept {
    drag_drop_kind_ = CardDropTargetKind::None;
    drag_drop_wf_target_.reset();

    core::DipRect bar{};
    std::vector<WorkflowTabLayout> tabs;
    core::DipRect add_btn{};
    core::DipRect search_btn{};
    core::DipRect mode_btn{};
    ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

    // 1. Top "+" Add Workflow button -> auto-creates new workflow & moves card in!
    if (add_btn.width > 1.0f && workflows_.Count() < kMaxWorkflows) {
        const core::DipRect add_hit{add_btn.x - 4.0f, add_btn.y - 4.0f, add_btn.width + 8.0f, add_btn.height + 8.0f};
        if (add_hit.Contains(pt)) {
            drag_drop_kind_ = CardDropTargetKind::CreateNewWorkflow;
            return;
        }
    }

    // 2. Top Workflow Tabs
    for (const auto& tl : tabs) {
        if (tl.tab_rect.Contains(pt)) {
            if (tl.workflow_index != drag_origin_wf_) {
                drag_drop_kind_ = CardDropTargetKind::WorkflowIndex;
                drag_drop_wf_target_ = tl.workflow_index;
            }
            return;
        }
    }

    // 3. Right-edge vertical workflow indicator dots
    if (const auto vdot = HitTestVerticalWorkflowDot(pt); vdot.has_value()) {
        if (*vdot != drag_origin_wf_) {
            drag_drop_kind_ = CardDropTargetKind::WorkflowIndex;
            drag_drop_wf_target_ = *vdot;
        }
        return;
    }

    // 4. Workflow rows in main viewport (peeking upper/lower rows OR active row switched via mouse wheel!)
    const float top_clip_dip = filter_bar_visible_
        ? (kFilterPillYDip + kFilterPillHeightDip + 6.0f)
        : (kTopBarYDip + kTopBarHeightDip + 6.0f);
    if (pt.y <= top_clip_dip || workflows_.Count() < 2) {
        return;
    }

    if (view_mode_ == core::OverviewViewMode::Grid) {
        const std::size_t active_wf = workflows_.ActiveIndex();
        if (active_wf != drag_origin_wf_) {
            drag_drop_kind_ = CardDropTargetKind::WorkflowIndex;
            drag_drop_wf_target_ = active_wf;
        }
        return;
    }

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const float top_offset = filter_bar_visible_ ? 128.0f : 86.0f;
    const float band_h = std::max(180.0f, vp.height - top_offset - 56.0f);
    const float active_cy = top_offset + band_h * 0.5f;
    const float row_step_y = core::RibbonLayoutEngine::RibbonRowStepHeightDip(vp, filter_bar_visible_);
    const float wf_scroll = workflow_scroll_spring_.Value();

    std::optional<std::size_t> best_wf;
    float best_dist = 1e9f;
    for (std::size_t wf_i = 0; wf_i < workflows_.Count(); ++wf_i) {
        const float row_delta = static_cast<float>(wf_i) - wf_scroll;
        if (std::fabs(row_delta) > 1.30f) {
            continue;
        }
        const float row_cy = active_cy + row_delta * row_step_y;
        const float dist = std::fabs(pt.y - row_cy);
        if (dist < best_dist) {
            best_dist = dist;
            best_wf = wf_i;
        }
    }

    if (best_wf.has_value() && *best_wf != drag_origin_wf_) {
        drag_drop_kind_ = CardDropTargetKind::WorkflowIndex;
        drag_drop_wf_target_ = *best_wf;
    }
}

void WindowRibbonOverview::CloseAndSyncWorkflowIfChanged() noexcept {
    if (!visible_) {
        return;
    }
    const bool apply_switch = workflow_state_changed_ && (workflows_.Count() >= 2);
    const std::size_t active_wf = workflows_.ActiveIndex();
    std::vector<HWND> active_hwnds;
    std::vector<HWND> other_hwnds;
    if (apply_switch) {
        for (const auto& s : slots_) {
            const auto owner = workflows_.FindWorkflowForWindow(
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(s.info.hwnd)));
            if (owner.has_value() && *owner == active_wf) {
                active_hwnds.push_back(s.info.hwnd);
            } else {
                other_hwnds.push_back(s.info.hwnd);
            }
        }
    }
    Close();
    if (apply_switch) {
        platform::WindowTracker::ApplyWorkflowSwitch(active_hwnds, other_hwnds, nullptr);
    }
}

core::Status WindowRibbonOverview::Render() {
    if (!visible_) {
        return {};
    }
    const auto t0 = std::chrono::steady_clock::now();

    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) {
        return {};
    }

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t active_wf = workflows_.ActiveIndex();
    const bool multi_wf = workflows_.Count() >= 2;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Identity());

    // 1. Full-screen smoked glass tint over real-time GPU HostBackdropBrush blur
    dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, vp.width, vp.height), backdrop_tint_brush_.Get());

    // 2. Render Window Cards & Empty Workflow Placeholders (clipped below top bar!)
    const float top_clip_dip = filter_bar_visible_
        ? (kFilterPillYDip + kFilterPillHeightDip + 6.0f)
        : (kTopBarYDip + kTopBarHeightDip + 6.0f);
    dc->PushAxisAlignedClip(
        D2D1::RectF(0.0f, top_clip_dip, vp.width, vp.height),
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // Draw empty workflow cards for visible empty workflows in Ribbon mode (or active empty workflow in Grid)
    const bool dragging_card =
        (drag_axis_ == DragAxis::MoveCardToWorkflow && drag_card_entry_idx_.has_value());
    const float wf_scroll = workflow_scroll_spring_.Value();

    // Highlight non-empty target workflow row band when dragging a card onto an adjacent/wheel-switched row
    if (dragging_card &&
        drag_drop_kind_ == CardDropTargetKind::WorkflowIndex &&
        drag_drop_wf_target_.has_value() &&
        *drag_drop_wf_target_ < wf_filtered_indices_.size() &&
        !wf_filtered_indices_[*drag_drop_wf_target_].empty()) {
        const std::size_t twf = *drag_drop_wf_target_;
        if (view_mode_ == core::OverviewViewMode::Ribbon) {
            const float rdelta = static_cast<float>(twf) - wf_scroll;
            if (std::fabs(rdelta) <= 1.30f) {
                const float top_offset = filter_bar_visible_ ? 128.0f : 86.0f;
                const float band_h = std::max(180.0f, vp.height - top_offset - 56.0f);
                const float rstep = core::RibbonLayoutEngine::RibbonRowStepHeightDip(vp, filter_bar_visible_);
                const float rcy = top_offset + band_h * 0.5f + rdelta * rstep;
                const float z_w = std::min(vp.width - 72.0f, 920.0f);
                const float z_h = std::min(band_h * 0.78f, rstep * 0.84f);
                const D2D1_ROUNDED_RECT zrr = D2D1::RoundedRect(
                    D2D1::RectF((vp.width - z_w) * 0.5f, rcy - z_h * 0.5f, (vp.width + z_w) * 0.5f, rcy + z_h * 0.5f),
                    22.0f,
                    22.0f);
                focus_glow_brush_->SetOpacity(0.14f);
                dc->FillRoundedRectangle(zrr, focus_glow_brush_.Get());
                focus_border_brush_->SetOpacity(0.75f);
                dc->DrawRoundedRectangle(zrr, focus_border_brush_.Get(), 1.6f, dashed_stroke_.Get());
                focus_border_brush_->SetOpacity(0.96f);
            }
        }
    }

    for (std::size_t wf_i = 0; wf_i < workflows_.Count() && wf_i < wf_filtered_indices_.size(); ++wf_i) {
        if (!wf_filtered_indices_[wf_i].empty()) {
            continue;
        }
        if (view_mode_ == core::OverviewViewMode::Grid && wf_i != active_wf) {
            continue;
        }
        const float row_delta = (view_mode_ == core::OverviewViewMode::Grid) ? 0.0f : (static_cast<float>(wf_i) - wf_scroll);
        if (std::fabs(row_delta) > 1.25f) {
            continue;
        }
        const bool is_row_drop_target =
            dragging_card &&
            drag_drop_kind_ == CardDropTargetKind::WorkflowIndex &&
            drag_drop_wf_target_.has_value() &&
            *drag_drop_wf_target_ == wf_i;
        const float row_focus = std::clamp(1.0f - std::fabs(row_delta), 0.0f, 1.0f);
        const core::DipRect erc = core::RibbonLayoutEngine::ComputeEmptyWorkflowCardRect(vp, filter_bar_visible_, row_delta);
        const D2D1_ROUNDED_RECT err = D2D1::RoundedRect(ToD2D(erc), kCardRadiusDip, kCardRadiusDip);

        if (is_row_drop_target) {
            focus_glow_brush_->SetOpacity(0.22f);
            dc->FillRoundedRectangle(err, focus_glow_brush_.Get());
            dc->DrawRoundedRectangle(err, focus_border_brush_.Get(), 2.0f);
        } else {
            card_bg_brush_->SetOpacity(0.55f * (0.4f + 0.6f * row_focus));
            dc->FillRoundedRectangle(err, card_bg_brush_.Get());
            border_brush_->SetOpacity(0.32f * (0.4f + 0.6f * row_focus));
            dc->DrawRoundedRectangle(err, wf_i == active_wf ? focus_border_brush_.Get() : border_brush_.Get(), 1.3f, dashed_stroke_.Get());
            border_brush_->SetOpacity(0.22f);
        }

        const wchar_t empty_glyph[] = L"\uE737";
        ID2D1SolidColorBrush* efg = is_row_drop_target ? focus_border_brush_.Get() : muted_brush_.Get();
        if (!is_row_drop_target) {
            muted_brush_->SetOpacity(0.75f * (0.4f + 0.6f * row_focus));
        }
        dc->DrawTextW(
            empty_glyph,
            1,
            empty_icon_format_.Get(),
            D2D1::RectF(erc.Left(), erc.Center().y - 34.0f, erc.Right(), erc.Center().y + 6.0f),
            efg);

        const std::string base_name = workflows_.Workflows()[wf_i].name_utf8;
        const std::wstring wname = platform::Utf8ToWide(
            is_row_drop_target ? ("松手移入 " + base_name) : (filter_query_utf8_.empty() ? base_name : "无匹配窗口"));
        dc->DrawTextW(
            wname.c_str(),
            static_cast<UINT32>(wname.size()),
            empty_format_.Get(),
            D2D1::RectF(erc.Left(), erc.Center().y + 10.0f, erc.Right(), erc.Center().y + 38.0f),
            is_row_drop_target ? text_brush_.Get() : muted_brush_.Get());
        muted_brush_->SetOpacity(0.78f);
    }

    // Sort cards by row_focus then horizontal focus so active focused card always draws cleanly on top
    if (!card_geoms_.empty()) {
        std::vector<std::size_t> draw_order(card_geoms_.size());
        for (std::size_t i = 0; i < draw_order.size(); ++i) draw_order[i] = i;
        std::stable_sort(draw_order.begin(), draw_order.end(), [&](std::size_t a, std::size_t b) {
            const float pa = card_geoms_[a].row_focus_weight * 2.0f + card_geoms_[a].focus_weight;
            const float pb = card_geoms_[b].row_focus_weight * 2.0f + card_geoms_[b].focus_weight;
            return pa < pb;
        });

        for (std::size_t gi : draw_order) {
            const auto& g = card_geoms_[gi];
            if (!g.visible || g.entry_index >= slots_.size()) {
                continue;
            }
            const auto& slot = slots_[g.entry_index];
            const bool is_grabbed_src = dragging_card && (g.entry_index == *drag_card_entry_idx_);
            const float eff_op = is_grabbed_src ? (g.opacity * 0.24f) : g.opacity;
            const bool in_active_wf = (g.workflow_index == active_wf);
            const bool is_selected = !is_grabbed_src && in_active_wf && (g.filtered_slot == workflows_.Workflows()[active_wf].selected_slot);
            const bool is_hovered = !is_grabbed_src && (hovered_card_.has_value() && *hovered_card_ == gi);
            const bool is_hero = !is_grabbed_src && in_active_wf && (is_selected || is_hovered || g.focus_weight > 0.72f);

            const int shadow_layers = is_hero ? 4 : 2;
            for (int layer = shadow_layers; layer >= 1; --layer) {
                const float sp = static_cast<float>(layer) * (is_hero ? 3.5f : 2.0f);
                const float yo = static_cast<float>(layer) * 2.4f;
                shadow_brush_->SetOpacity((is_hero ? 0.14f : 0.08f) * eff_op);
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            g.card_rect.Left() - sp,
                            g.card_rect.Top() - sp + yo,
                            g.card_rect.Right() + sp,
                            g.card_rect.Bottom() + sp + yo),
                        kCardRadiusDip + sp * 0.35f,
                        kCardRadiusDip + sp * 0.35f),
                    shadow_brush_.Get());
            }

            if (is_selected || (in_active_wf && is_hovered)) {
                focus_glow_brush_->SetOpacity(0.18f * eff_op);
                dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            g.card_rect.Left() - 2.0f,
                            g.card_rect.Top() - 2.0f,
                            g.card_rect.Right() + 2.0f,
                            g.card_rect.Bottom() + 2.0f),
                        kCardRadiusDip + 2.0f,
                        kCardRadiusDip + 2.0f),
                    focus_glow_brush_.Get(),
                    5.0f);
            }

            card_bg_brush_->SetOpacity(0.80f * eff_op);
            const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(ToD2D(g.card_rect), kCardRadiusDip, kCardRadiusDip);
            dc->FillRoundedRectangle(crr, card_bg_brush_.Get());

            const bool bright_rim = is_selected || (in_active_wf && is_hovered);
            ID2D1SolidColorBrush* rim = bright_rim ? focus_border_brush_.Get() : border_brush_.Get();
            rim->SetOpacity((bright_rim ? 0.96f : 0.24f) * eff_op);
            dc->DrawRoundedRectangle(
                crr,
                rim,
                bright_rim ? 1.8f : 1.0f,
                is_grabbed_src ? dashed_stroke_.Get() : nullptr);
            rim->SetOpacity(1.0f);

            preview_bg_brush_->SetOpacity(0.84f * eff_op);
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(ToD2D(g.preview_rect), kPreviewRadiusDip, kPreviewRadiusDip),
                preview_bg_brush_.Get());

            if ((is_grabbed_src || !slot.thumb.IsValid() || slot.source_px.width <= 0 || slot.source_px.height <= 0) &&
                slot.icon_bmp != nullptr) {
                constexpr float kBigIcon = 54.0f;
                const D2D1_RECT_F birc = D2D1::RectF(
                    g.preview_rect.Center().x - kBigIcon * 0.5f,
                    g.preview_rect.Center().y - kBigIcon * 0.5f,
                    g.preview_rect.Center().x + kBigIcon * 0.5f,
                    g.preview_rect.Center().y + kBigIcon * 0.5f);
                dc->DrawBitmap(slot.icon_bmp.Get(), birc, 0.92f * eff_op, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            }

            const float icon_sz = 20.0f;
            const float ix = g.header_rect.x + 12.0f;
            const float iy = g.header_rect.Center().y - icon_sz * 0.5f;
            if (slot.icon_bmp != nullptr) {
                dc->DrawBitmap(
                    slot.icon_bmp.Get(),
                    D2D1::RectF(ix, iy, ix + icon_sz, iy + icon_sz),
                    eff_op,
                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            }

            const float actions_reserve = is_hero ? (multi_wf ? 228.0f : 164.0f) : 16.0f;
            const std::wstring wtitle = platform::Utf8ToWide(slot.info.title_utf8);
            text_brush_->SetOpacity(0.96f * eff_op);
            dc->DrawTextW(
                wtitle.c_str(),
                static_cast<UINT32>(wtitle.size()),
                card_title_format_.Get(),
                D2D1::RectF(
                    ix + icon_sz + 8.0f,
                    g.header_rect.Top(),
                    std::max(ix + icon_sz + 40.0f, g.header_rect.Right() - actions_reserve),
                    g.header_rect.Bottom()),
                text_brush_.Get());
            text_brush_->SetOpacity(0.98f);

            if (is_hero) {
                // Up / Down workflow move buttons (disabled when no workflow exists in that direction!)
                if (multi_wf) {
                    const bool can_up = (g.workflow_index > 0);
                    const bool can_down = (g.workflow_index + 1 < workflows_.Count());

                    const core::DipRect up_rc = g.action_rects[5];
                    const bool up_hov = can_up && is_hovered && hovered_action_ == core::CardQuickAction::MoveUpWorkflow;
                    if (up_hov) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(up_rc), 7.0f, 7.0f), hover_brush_.Get());
                    }
                    const wchar_t up_g[] = L"\uE74A";
                    if (!can_up) {
                        muted_brush_->SetOpacity(0.24f * eff_op);
                        dc->DrawTextW(up_g, 1, icon_format_.Get(), ToD2D(up_rc), muted_brush_.Get());
                        muted_brush_->SetOpacity(0.78f);
                    } else {
                        dc->DrawTextW(up_g, 1, icon_format_.Get(), ToD2D(up_rc), up_hov ? focus_border_brush_.Get() : muted_brush_.Get());
                    }

                    const core::DipRect dn_rc = g.action_rects[6];
                    const bool dn_hov = can_down && is_hovered && hovered_action_ == core::CardQuickAction::MoveDownWorkflow;
                    if (dn_hov) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(dn_rc), 7.0f, 7.0f), hover_brush_.Get());
                    }
                    const wchar_t dn_g[] = L"\uE74B";
                    if (!can_down) {
                        muted_brush_->SetOpacity(0.24f * eff_op);
                        dc->DrawTextW(dn_g, 1, icon_format_.Get(), ToD2D(dn_rc), muted_brush_.Get());
                        muted_brush_->SetOpacity(0.78f);
                    } else {
                        dc->DrawTextW(dn_g, 1, icon_format_.Get(), ToD2D(dn_rc), dn_hov ? focus_border_brush_.Get() : muted_brush_.Get());
                    }

                    const float sep_x = (dn_rc.Right() + g.action_rects[0].Left()) * 0.5f;
                    border_brush_->SetOpacity(0.22f * eff_op);
                    dc->DrawLine(
                        D2D1::Point2F(sep_x, dn_rc.Top() + 4.0f),
                        D2D1::Point2F(sep_x, dn_rc.Bottom() - 4.0f),
                        border_brush_.Get(),
                        0.85f);
                    border_brush_->SetOpacity(0.22f);
                }

                static constexpr std::array<core::CardQuickAction, 5> kActs = {
                    core::CardQuickAction::SnapLeft,
                    core::CardQuickAction::SnapRight,
                    core::CardQuickAction::ToggleMaximize,
                    core::CardQuickAction::TogglePin,
                    core::CardQuickAction::Close,
                };
                for (std::size_t ai = 0; ai < 5; ++ai) {
                    const core::DipRect arc = g.action_rects[ai];
                    const bool act_hov = is_hovered && hovered_action_ == kActs[ai];
                    const bool is_close = (kActs[ai] == core::CardQuickAction::Close);
                    const bool is_pinned = (kActs[ai] == core::CardQuickAction::TogglePin && slot.info.is_topmost);

                    if (act_hov) {
                        dc->FillRoundedRectangle(
                            D2D1::RoundedRect(ToD2D(arc), 7.0f, 7.0f),
                            is_close ? danger_hover_brush_.Get() : hover_brush_.Get());
                    }

                    ID2D1SolidColorBrush* fg = is_pinned
                        ? focus_border_brush_.Get()
                        : (is_close && act_hov ? danger_text_brush_.Get() : (act_hov ? text_brush_.Get() : muted_brush_.Get()));

                    if (kActs[ai] == core::CardQuickAction::SnapLeft) {
                        DrawSnapVectorIcon(dc, arc, true, fg);
                    } else if (kActs[ai] == core::CardQuickAction::SnapRight) {
                        DrawSnapVectorIcon(dc, arc, false, fg);
                    } else if (kActs[ai] == core::CardQuickAction::ToggleMaximize) {
                        DrawMaximizeVectorIcon(dc, arc, slot.info.is_maximized, fg);
                    } else if (kActs[ai] == core::CardQuickAction::TogglePin) {
                        const wchar_t pin_g[] = L"\uE718";
                        dc->DrawTextW(pin_g, 1, icon_format_.Get(), ToD2D(arc), fg);
                    } else {
                        const wchar_t cls_g[] = L"\uE711";
                        dc->DrawTextW(cls_g, 1, icon_format_.Get(), ToD2D(arc), fg);
                    }
                }
            }
        }
    }

    dc->PopAxisAlignedClip();

    // 3. Top Floating Workflow Strip (Workflow Tabs + "+" Add + "x" Delete + Search + Grid Toggle)
    {
        core::DipRect bar{};
        std::vector<WorkflowTabLayout> tabs;
        core::DipRect add_btn{};
        core::DipRect search_btn{};
        core::DipRect mode_btn{};
        ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

        const D2D1_ROUNDED_RECT bar_rr = D2D1::RoundedRect(ToD2D(bar), bar.height * 0.5f, bar.height * 0.5f);
        dc->FillRoundedRectangle(bar_rr, pill_bg_brush_.Get());
        dc->DrawRoundedRectangle(bar_rr, border_brush_.Get(), 1.0f);

        for (const auto& tl : tabs) {
            const bool is_active = (tl.workflow_index == active_wf);
            const bool is_drop_target =
                dragging_card &&
                drag_drop_kind_ == CardDropTargetKind::WorkflowIndex &&
                drag_drop_wf_target_.has_value() &&
                *drag_drop_wf_target_ == tl.workflow_index;
            const bool is_hov = hovered_wf_tab_.has_value() && *hovered_wf_tab_ == tl.workflow_index;

            const D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(ToD2D(tl.tab_rect), 15.0f, 15.0f);
            if (is_drop_target || is_active) {
                dc->FillRoundedRectangle(trr, tab_active_bg_brush_.Get());
                dc->DrawRoundedRectangle(trr, focus_border_brush_.Get(), is_drop_target ? 2.0f : 1.15f);
            } else if (is_hov) {
                dc->FillRoundedRectangle(trr, hover_brush_.Get());
            }

            const std::wstring wlabel = platform::Utf8ToWide(workflows_.Workflows()[tl.workflow_index].name_utf8);
            const float right_pad = tl.show_close ? 22.0f : 6.0f;
            dc->DrawTextW(
                wlabel.c_str(),
                static_cast<UINT32>(wlabel.size()),
                tab_text_format_.Get(),
                D2D1::RectF(tl.tab_rect.Left() + 6.0f, tl.tab_rect.Top(), tl.tab_rect.Right() - right_pad, tl.tab_rect.Bottom()),
                (is_active || is_drop_target) ? text_brush_.Get() : muted_brush_.Get());

            if (tl.show_close) {
                const bool chov = hovered_wf_close_.has_value() && *hovered_wf_close_ == tl.workflow_index;
                if (chov) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(tl.close_rect), 6.0f, 6.0f), danger_hover_brush_.Get());
                }
                const wchar_t xg[] = L"\uE711";
                dc->DrawTextW(xg, 1, icon_format_.Get(), ToD2D(tl.close_rect), chov ? danger_text_brush_.Get() : muted_brush_.Get());
            }
        }

        if (add_btn.width > 1.0f) {
            const bool add_drop_target =
                dragging_card && (drag_drop_kind_ == CardDropTargetKind::CreateNewWorkflow);
            const D2D1_ROUNDED_RECT add_rr = D2D1::RoundedRect(ToD2D(add_btn), 15.0f, 15.0f);
            if (add_drop_target) {
                dc->FillRoundedRectangle(add_rr, tab_active_bg_brush_.Get());
                dc->DrawRoundedRectangle(add_rr, focus_border_brush_.Get(), 2.0f);
            } else if (hover_add_wf_btn_) {
                dc->FillRoundedRectangle(add_rr, hover_brush_.Get());
            }
            const wchar_t plus_g[] = L"\uE710";
            dc->DrawTextW(
                plus_g,
                1,
                icon_format_.Get(),
                ToD2D(add_btn),
                (add_drop_target || hover_add_wf_btn_) ? focus_border_brush_.Get() : text_brush_.Get());
        }

        // Divider before Search & View Mode buttons
        const float div_x = search_btn.x - 7.0f;
        dc->DrawLine(
            D2D1::Point2F(div_x, bar.y + 10.0f),
            D2D1::Point2F(div_x, bar.Bottom() - 10.0f),
            border_brush_.Get(),
            0.8f);

        if (hover_search_btn_ || filter_bar_visible_) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(search_btn), 15.0f, 15.0f), hover_brush_.Get());
        }
        const wchar_t search_g[] = L"\uE721";
        dc->DrawTextW(search_g, 1, icon_format_.Get(), ToD2D(search_btn), filter_bar_visible_ ? focus_border_brush_.Get() : text_brush_.Get());

        if (hover_mode_btn_) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(mode_btn), 15.0f, 15.0f), hover_brush_.Get());
        }
        const wchar_t mode_g[] = {view_mode_ == core::OverviewViewMode::Ribbon ? L'\uF0E2' : L'\uE8A9', L'\0'};
        dc->DrawTextW(mode_g, 1, icon_format_.Get(), ToD2D(mode_btn), text_brush_.Get());
    }

    // 4. On-Demand Minimal Filter Pill (hidden until user types or clicks Search)
    if (filter_bar_visible_) {
        const core::DipRect fp = FilterPillRect();
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2D(fp), fp.height * 0.5f, fp.height * 0.5f);
        dc->FillRoundedRectangle(rr, pill_bg_brush_.Get());
        dc->DrawRoundedRectangle(rr, focus_border_brush_.Get(), 1.15f);

        const wchar_t mag[] = L"\uE721";
        dc->DrawTextW(mag, 1, icon_format_.Get(), D2D1::RectF(fp.x + 10.0f, fp.y, fp.x + 34.0f, fp.Bottom()), muted_brush_.Get());

        const std::wstring wq = platform::Utf8ToWide(filter_query_utf8_) + L"|";
        dc->DrawTextW(wq.c_str(), static_cast<UINT32>(wq.size()), pill_text_format_.Get(), D2D1::RectF(fp.x + 36.0f, fp.y, fp.Right() - 36.0f, fp.Bottom()), text_brush_.Get());

        if (!filter_query_utf8_.empty()) {
            const core::DipRect cbtn = FilterClearBtnRect();
            if (hover_clear_btn_) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(cbtn), 7.0f, 7.0f), hover_brush_.Get());
            }
            const wchar_t clr[] = L"\uE711";
            dc->DrawTextW(clr, 1, icon_format_.Get(), ToD2D(cbtn), muted_brush_.Get());
        }
    }

    // 5. Lifted Floating Window Card Ghost (with live DWM thumbnail & drop target status badge)
    if (dragging_card && *drag_card_entry_idx_ < slots_.size()) {
        const auto& slot = slots_[*drag_card_entry_idx_];
        const core::DipRect grc = DragGhostCardRect();
        const core::DipRect gprev = DragGhostPreviewRect();
        const bool has_valid_drop = (drag_drop_kind_ != CardDropTargetKind::None);

        for (int layer = 4; layer >= 1; --layer) {
            const float sp = static_cast<float>(layer) * 3.8f;
            const float yo = static_cast<float>(layer) * 2.8f + 3.0f;
            shadow_brush_->SetOpacity(0.16f);
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(grc.Left() - sp, grc.Top() - sp + yo, grc.Right() + sp, grc.Bottom() + sp + yo),
                    16.0f + sp * 0.35f,
                    16.0f + sp * 0.35f),
                shadow_brush_.Get());
        }

        card_bg_brush_->SetOpacity(0.94f);
        const D2D1_ROUNDED_RECT grr = D2D1::RoundedRect(ToD2D(grc), 15.0f, 15.0f);
        dc->FillRoundedRectangle(grr, card_bg_brush_.Get());
        dc->DrawRoundedRectangle(
            grr,
            has_valid_drop ? focus_border_brush_.Get() : border_brush_.Get(),
            has_valid_drop ? 2.0f : 1.25f);

        if (slot.icon_bmp != nullptr) {
            dc->DrawBitmap(
                slot.icon_bmp.Get(),
                D2D1::RectF(grc.x + 10.0f, grc.y + 8.0f, grc.x + 26.0f, grc.y + 24.0f),
                1.0f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
        const std::wstring wt = platform::Utf8ToWide(slot.info.title_utf8);
        dc->DrawTextW(
            wt.c_str(),
            static_cast<UINT32>(wt.size()),
            card_title_format_.Get(),
            D2D1::RectF(grc.x + 32.0f, grc.y + 2.0f, grc.Right() - 10.0f, grc.y + 30.0f),
            text_brush_.Get());

        preview_bg_brush_->SetOpacity(0.90f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(gprev), 9.0f, 9.0f), preview_bg_brush_.Get());
        if ((!slot.thumb.IsValid() || slot.source_px.width <= 0 || slot.source_px.height <= 0) &&
            slot.icon_bmp != nullptr) {
            dc->DrawBitmap(
                slot.icon_bmp.Get(),
                D2D1::RectF(gprev.Center().x - 20.0f, gprev.Center().y - 20.0f, gprev.Center().x + 20.0f, gprev.Center().y + 20.0f),
                0.92f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }

        std::string badge_utf8 = "滚轮可切工作流 · 拖至目标松手";
        if (drag_drop_kind_ == CardDropTargetKind::CreateNewWorkflow) {
            badge_utf8 = "+ 松手新建工作流并移入";
        } else if (drag_drop_kind_ == CardDropTargetKind::WorkflowIndex &&
                   drag_drop_wf_target_.has_value() &&
                   *drag_drop_wf_target_ < workflows_.Count()) {
            badge_utf8 = "松手移入 " + workflows_.Workflows()[*drag_drop_wf_target_].name_utf8;
        }
        const std::wstring wbadge = platform::Utf8ToWide(badge_utf8);
        dc->DrawTextW(
            wbadge.c_str(),
            static_cast<UINT32>(wbadge.size()),
            tab_text_format_.Get(),
            D2D1::RectF(grc.x + 8.0f, gprev.Bottom() + 2.0f, grc.Right() - 8.0f, grc.Bottom() - 2.0f),
            has_valid_drop ? focus_border_brush_.Get() : muted_brush_.Get());
    }

    // 6. Bottom Minimal Horizontal Pagination Dots (active workflow windows)
    if (view_mode_ == core::OverviewViewMode::Ribbon &&
        active_wf < wf_filtered_indices_.size() &&
        wf_filtered_indices_[active_wf].size() >= 2) {
        const std::size_t n = wf_filtered_indices_[active_wf].size();
        const std::size_t sel = workflows_.Workflows()[active_wf].selected_slot;
        constexpr float kDot = 7.0f;
        constexpr float kActiveW = 24.0f;
        constexpr float kGap = 8.0f;
        const float total_w = static_cast<float>(n - 1) * (kDot + kGap) + kActiveW;
        float x = (vp.width - total_w) * 0.5f;
        const float cy = vp.height - 28.0f;

        for (std::size_t i = 0; i < n; ++i) {
            const bool active = (i == sel);
            const float w = active ? kActiveW : kDot;
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(x, cy - kDot * 0.5f, x + w, cy + kDot * 0.5f), kDot * 0.5f, kDot * 0.5f),
                active ? focus_border_brush_.Get() : dot_inactive_brush_.Get());
            x += w + kGap;
        }
    }

    // 7. Right-Edge Minimal Vertical Workflow Pagination Dots (when >= 2 workflows, zero text!)
    if (multi_wf) {
        const std::size_t n = workflows_.Count();
        constexpr float kDot = 7.0f;
        constexpr float kActiveH = 24.0f;
        constexpr float kGap = 8.0f;
        const float total_h = static_cast<float>(n - 1) * (kDot + kGap) + kActiveH;
        float y = (vp.height - total_h) * 0.5f;
        const float cx = vp.width - 24.0f;

        for (std::size_t i = 0; i < n; ++i) {
            const bool active = (i == active_wf);
            const float h = active ? kActiveH : kDot;
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx - kDot * 0.5f, y, cx + kDot * 0.5f, y + h), kDot * 0.5f, kDot * 0.5f),
                active ? focus_border_brush_.Get() : dot_inactive_brush_.Get());
            y += h + kGap;
        }
    }

    auto st = surface_.EndDrawAndPresent(false);
    SyncThumbnails();
    dirty_ = false;

    const auto t1 = std::chrono::steady_clock::now();
    last_render_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return st;
}

void WindowRibbonOverview::SelectWorkflow(std::size_t wf_idx, bool animate_vertical) noexcept {
    if (workflows_.Count() == 0) {
        return;
    }
    const std::size_t clamped = std::min(wf_idx, workflows_.Count() - 1);
    const std::size_t prev = workflows_.ActiveIndex();
    if (prev < workflows_.Count()) {
        workflows_.Workflows()[prev].scroll_pos = scroll_spring_.Value();
    }
    if (clamped != prev) {
        workflow_state_changed_ = true;
    }
    workflows_.SetActiveIndex(clamped);

    if (animate_vertical) {
        workflow_scroll_spring_.SetTarget(static_cast<float>(clamped));
    } else {
        workflow_scroll_spring_.SnapTo(static_cast<float>(clamped));
    }

    const float next_h = workflows_.Workflows()[clamped].scroll_pos;
    scroll_spring_.SnapTo(next_h);
    hovered_card_.reset();
    hovered_action_ = core::CardQuickAction::None;
    RecomputeCardGeometries();
    dirty_ = true;
}

void WindowRibbonOverview::StepWorkflow(int delta) noexcept {
    if (workflows_.Count() < 2) {
        return;
    }
    const int n = static_cast<int>(workflows_.Count());
    const int next = std::clamp(static_cast<int>(workflows_.ActiveIndex()) + delta, 0, n - 1);
    SelectWorkflow(static_cast<std::size_t>(next), true);
}

void WindowRibbonOverview::AddNewWorkflow() {
    if (workflows_.Count() >= kMaxWorkflows) {
        return;
    }
    const std::size_t new_idx = workflows_.AddWorkflow();
    workflows_.SetActiveIndex(new_idx);
    workflow_state_changed_ = true;
    RebuildFilterAndLayout(true, false);
    dirty_ = true;
    (void)Render();
}

std::vector<std::string> WindowRibbonOverview::WorkflowNames() const {
    std::vector<std::string> out;
    out.reserve(workflows_.Count());
    for (const auto& wf : workflows_.Workflows()) {
        out.push_back(wf.name_utf8);
    }
    return out;
}

std::string WindowRibbonOverview::ActiveWorkflowName() const {
    const std::size_t idx = workflows_.ActiveIndex();
    if (idx < workflows_.Count()) {
        return workflows_.Workflows()[idx].name_utf8;
    }
    return "工作流 1";
}

void WindowRibbonOverview::SwitchWorkflowExternal(std::size_t wf_idx) {
    if (wf_idx >= workflows_.Count()) return;
    workflows_.SetActiveIndex(wf_idx);
    if (workflows_.Count() >= 2) {
        auto live = platform::WindowTracker::EnumerateUserWindows(GetCurrentProcessId());
        std::vector<core::WindowCardEntry> entries;
        entries.reserve(live.size());
        for (const auto& w : live) entries.push_back(w.ToCardEntry());
        workflows_.ReconcileWindows(entries);

        std::vector<HWND> active_hwnds;
        std::vector<HWND> other_hwnds;
        for (const auto& w : live) {
            const auto owner = workflows_.FindWorkflowForWindow(
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(w.hwnd)));
            if (owner.has_value() && *owner == wf_idx) {
                active_hwnds.push_back(w.hwnd);
            } else {
                other_hwnds.push_back(w.hwnd);
            }
        }
        platform::WindowTracker::ApplyWorkflowSwitch(active_hwnds, other_hwnds, nullptr);
    }
}

void WindowRibbonOverview::AddWorkflowExternal() {
    if (workflows_.Count() < kMaxWorkflows) {
        (void)workflows_.AddWorkflow();
    }
}

void WindowRibbonOverview::DeleteWorkflow(std::size_t wf_idx) {
    if (!workflows_.RemoveWorkflow(wf_idx)) {
        return;
    }
    workflow_state_changed_ = true;
    hovered_wf_tab_.reset();
    hovered_wf_close_.reset();
    RebuildFilterAndLayout(true, false);
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::MoveWindowCardToWorkflow(std::size_t entry_idx, std::size_t target_wf_idx) {
    if (entry_idx >= card_entries_.size() || target_wf_idx >= workflows_.Count()) {
        return;
    }
    if (workflows_.MoveWindowToWorkflow(card_entries_[entry_idx].native_id, target_wf_idx)) {
        workflow_state_changed_ = true;
        hovered_card_.reset();
        hovered_action_ = core::CardQuickAction::None;
        RebuildFilterAndLayout(false, false);
        dirty_ = true;
        (void)Render();
    }
}

void WindowRibbonOverview::SelectSlot(std::size_t slot, bool animate_scroll) noexcept {
    const std::size_t active_wf = workflows_.ActiveIndex();
    if (active_wf >= wf_filtered_indices_.size() || wf_filtered_indices_[active_wf].empty()) {
        return;
    }
    const std::size_t clamped = std::min(slot, wf_filtered_indices_[active_wf].size() - 1);
    workflows_.Workflows()[active_wf].selected_slot = clamped;
    if (animate_scroll) {
        scroll_spring_.SetTarget(static_cast<float>(clamped));
    } else {
        scroll_spring_.SnapTo(static_cast<float>(clamped));
        workflows_.Workflows()[active_wf].scroll_pos = static_cast<float>(clamped);
    }
    dirty_ = true;
}

void WindowRibbonOverview::StepSelection(int delta) noexcept {
    const std::size_t active_wf = workflows_.ActiveIndex();
    if (active_wf >= wf_filtered_indices_.size() || wf_filtered_indices_[active_wf].empty()) {
        return;
    }
    const int n = static_cast<int>(wf_filtered_indices_[active_wf].size());
    const int cur = static_cast<int>(workflows_.Workflows()[active_wf].selected_slot);
    const int next = std::clamp(cur + delta, 0, n - 1);
    SelectSlot(static_cast<std::size_t>(next), true);
}

void WindowRibbonOverview::HandleWheelInput(int delta, bool horizontal) noexcept {
    if (delta == 0) {
        return;
    }

    const bool dragging_card =
        (drag_axis_ == DragAxis::MoveCardToWorkflow && drag_card_entry_idx_.has_value());
    if (dragging_card && (horizontal || workflows_.Count() < 2)) {
        return;
    }

    const bool shift_held = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool switch_workflow_axis =
        dragging_card || (!horizontal && !shift_held && workflows_.Count() >= 2);

    const std::uint64_t now_ms = GetTickCount64();
    const int signed_delta = horizontal ? delta : -delta;

    if (wheel_last_axis_vertical_ != switch_workflow_axis ||
        (now_ms - last_wheel_tick_ms_) > 240ULL ||
        (wheel_accum_ > 0 && signed_delta < 0) ||
        (wheel_accum_ < 0 && signed_delta > 0)) {
        wheel_accum_ = 0;
    }
    wheel_last_axis_vertical_ = switch_workflow_axis;
    last_wheel_tick_ms_ = now_ms;

    const bool high_res_input = (std::abs(delta) < WHEEL_DELTA) || horizontal;
    const int step_threshold = high_res_input ? 200 : WHEEL_DELTA;
    const std::uint64_t min_interval_ms = switch_workflow_axis ? 140ULL : (high_res_input ? 130ULL : 95ULL);

    wheel_accum_ += signed_delta;
    if (std::abs(wheel_accum_) >= step_threshold) {
        if ((now_ms - last_step_tick_ms_) >= min_interval_ms) {
            const int dir = wheel_accum_ > 0 ? +1 : -1;
            if (switch_workflow_axis) {
                StepWorkflow(dir);
                if (dragging_card) {
                    UpdateCardDropTarget(drag_curr_dip_);
                }
            } else {
                StepSelection(dir);
            }
            last_step_tick_ms_ = now_ms;
            wheel_accum_ = 0;
            (void)Render();
        } else {
            wheel_accum_ = std::clamp(wheel_accum_, -step_threshold, step_threshold);
        }
    }
}

void WindowRibbonOverview::ActivateEmptyWorkflow(std::size_t wf_idx) noexcept {
    workflows_.SetActiveIndex(wf_idx);
    std::vector<HWND> active_hwnds;
    std::vector<HWND> other_hwnds;
    for (const auto& s : slots_) {
        const auto owner = workflows_.FindWorkflowForWindow(
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(s.info.hwnd)));
        if (owner.has_value() && *owner == wf_idx) {
            active_hwnds.push_back(s.info.hwnd);
        } else {
            other_hwnds.push_back(s.info.hwnd);
        }
    }
    Close();
    if (workflows_.Count() >= 2) {
        platform::WindowTracker::ApplyWorkflowSwitch(active_hwnds, other_hwnds, nullptr);
    }
}

void WindowRibbonOverview::ActivateSelectedWindow() noexcept {
    const std::size_t active_wf = workflows_.ActiveIndex();
    if (active_wf >= wf_filtered_indices_.size() || wf_filtered_indices_[active_wf].empty()) {
        ActivateEmptyWorkflow(active_wf);
        return;
    }
    const std::size_t sel = std::min(
        workflows_.Workflows()[active_wf].selected_slot,
        wf_filtered_indices_[active_wf].size() - 1);
    const std::size_t entry_idx = wf_filtered_indices_[active_wf][sel];
    if (entry_idx >= slots_.size()) {
        Close();
        return;
    }

    HWND target = slots_[entry_idx].info.hwnd;
    const bool multi_wf = workflows_.Count() >= 2;
    std::vector<HWND> active_hwnds;
    std::vector<HWND> other_hwnds;
    if (multi_wf) {
        for (const auto& s : slots_) {
            const auto owner = workflows_.FindWorkflowForWindow(
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(s.info.hwnd)));
            if (owner.has_value() && *owner == active_wf) {
                active_hwnds.push_back(s.info.hwnd);
            } else {
                other_hwnds.push_back(s.info.hwnd);
            }
        }
    }

    Close();
    if (multi_wf) {
        platform::WindowTracker::ApplyWorkflowSwitch(active_hwnds, other_hwnds, target);
    } else {
        platform::WindowTracker::ActivateWindow(target);
    }
}

void WindowRibbonOverview::ExecuteQuickAction(std::size_t card_idx, core::CardQuickAction action) {
    if (card_idx >= card_geoms_.size()) {
        return;
    }
    const std::size_t entry_idx = card_geoms_[card_idx].entry_index;
    const std::size_t card_wf = card_geoms_[card_idx].workflow_index;
    if (entry_idx >= slots_.size()) {
        return;
    }

    if (action == core::CardQuickAction::MoveUpWorkflow) {
        if (card_wf > 0) {
            MoveWindowCardToWorkflow(entry_idx, card_wf - 1);
        }
        return;
    }
    if (action == core::CardQuickAction::MoveDownWorkflow) {
        if (card_wf + 1 < workflows_.Count()) {
            MoveWindowCardToWorkflow(entry_idx, card_wf + 1);
        }
        return;
    }

    HWND target = slots_[entry_idx].info.hwnd;
    suppress_deactivate_close_ = true;

    switch (action) {
        case core::CardQuickAction::SnapLeft:
            platform::WindowTracker::SnapWindowAesthetic(target, platform::WindowSnapSide::LeftHalf, 12.0f);
            slots_[entry_idx].info.is_maximized = false;
            card_entries_[entry_idx].is_maximized = false;
            slots_[entry_idx].source_px = slots_[entry_idx].thumb.QuerySourceSize();
            break;

        case core::CardQuickAction::SnapRight:
            platform::WindowTracker::SnapWindowAesthetic(target, platform::WindowSnapSide::RightHalf, 12.0f);
            slots_[entry_idx].info.is_maximized = false;
            card_entries_[entry_idx].is_maximized = false;
            slots_[entry_idx].source_px = slots_[entry_idx].thumb.QuerySourceSize();
            break;

        case core::CardQuickAction::ToggleMaximize:
            platform::WindowTracker::ToggleMaximizeWindow(target);
            slots_[entry_idx].info.is_maximized = IsZoomed(target) != FALSE;
            card_entries_[entry_idx].is_maximized = slots_[entry_idx].info.is_maximized;
            slots_[entry_idx].source_px = slots_[entry_idx].thumb.QuerySourceSize();
            break;

        case core::CardQuickAction::TogglePin: {
            const bool pinned = platform::WindowTracker::TogglePinWindowTopmost(target);
            slots_[entry_idx].info.is_topmost = pinned;
            card_entries_[entry_idx].is_topmost = pinned;
            break;
        }

        case core::CardQuickAction::Close:
            platform::WindowTracker::CloseWindowGracefully(target);
            slots_[entry_idx].thumb.Reset();
            slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(entry_idx));
            card_entries_.erase(card_entries_.begin() + static_cast<std::ptrdiff_t>(entry_idx));
            workflows_.ReconcileWindows(card_entries_);
            hovered_card_.reset();
            hovered_action_ = core::CardQuickAction::None;
            RebuildFilterAndLayout(false, false);
            break;

        case core::CardQuickAction::MoveUpWorkflow:
        case core::CardQuickAction::MoveDownWorkflow:
        case core::CardQuickAction::None:
            break;
    }

    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetForegroundWindow(hwnd_);
    suppress_deactivate_close_ = false;
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::PopBackUtf8Char(std::string& s) noexcept {
    if (s.empty()) {
        return;
    }
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0U) == 0x80U) {
        s.pop_back();
    }
    if (!s.empty()) {
        s.pop_back();
    }
}

LRESULT CALLBACK WindowRibbonOverview::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        auto* self = static_cast<WindowRibbonOverview*>(cs->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    auto* self = reinterpret_cast<WindowRibbonOverview*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        return self->HandleMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT WindowRibbonOverview::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE && visible_ && !suppress_deactivate_close_) {
                    Close();
                }
                return 0;

            case WM_KEYDOWN: {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                switch (wp) {
                    case VK_ESCAPE:
                        if (pointer_down_) {
                            pointer_down_ = false;
                            drag_axis_ = DragAxis::None;
                            drag_drop_kind_ = CardDropTargetKind::None;
                            drag_drop_wf_target_.reset();
                            drag_card_entry_idx_.reset();
                            ReleaseCapture();
                            dirty_ = true;
                            (void)Render();
                        } else if (filter_bar_visible_ || !filter_query_utf8_.empty()) {
                            filter_query_utf8_.clear();
                            filter_bar_visible_ = false;
                            RebuildFilterAndLayout(true, false);
                            (void)Render();
                        } else {
                            CloseAndSyncWorkflowIfChanged();
                        }
                        return 0;

                    case VK_RETURN:
                        ActivateSelectedWindow();
                        return 0;

                    case VK_UP:
                        StepWorkflow(-1);
                        if (drag_axis_ == DragAxis::MoveCardToWorkflow) {
                            UpdateCardDropTarget(drag_curr_dip_);
                        }
                        (void)Render();
                        return 0;

                    case VK_DOWN:
                        StepWorkflow(+1);
                        if (drag_axis_ == DragAxis::MoveCardToWorkflow) {
                            UpdateCardDropTarget(drag_curr_dip_);
                        }
                        (void)Render();
                        return 0;

                    case VK_LEFT:
                        StepSelection(-1);
                        (void)Render();
                        return 0;

                    case VK_RIGHT:
                        StepSelection(+1);
                        (void)Render();
                        return 0;

                    case VK_TAB:
                        StepSelection((GetKeyState(VK_SHIFT) & 0x8000) != 0 ? -1 : +1);
                        (void)Render();
                        return 0;

                    case 'N':
                        if (ctrl) {
                            AddNewWorkflow();
                            return 0;
                        }
                        break;

                    case VK_BACK:
                        if (ctrl && !filter_bar_visible_ && workflows_.Count() >= 2) {
                            DeleteWorkflow(workflows_.ActiveIndex());
                            return 0;
                        }
                        if (filter_bar_visible_) {
                            PopBackUtf8Char(filter_query_utf8_);
                            if (filter_query_utf8_.empty()) {
                                filter_bar_visible_ = false;
                            }
                            RebuildFilterAndLayout(true, false);
                            (void)Render();
                        }
                        return 0;

                    case 'G':
                        if (!filter_bar_visible_ || ctrl) {
                            view_mode_ = (view_mode_ == core::OverviewViewMode::Ribbon)
                                ? core::OverviewViewMode::Grid
                                : core::OverviewViewMode::Ribbon;
                            RebuildFilterAndLayout(true, false);
                            (void)Render();
                            return 0;
                        }
                        break;

                    default:
                        break;
                }
                break;
            }

            case WM_CHAR: {
                const wchar_t ch = static_cast<wchar_t>(wp);
                if (ch >= 0x20 && ch != 0x7F && (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
                    if (!filter_bar_visible_ && (ch == L'g' || ch == L'G')) {
                        return 0;
                    }
                    std::wstring wch(1, ch);
                    filter_query_utf8_ += platform::WideToUtf8(wch);
                    filter_bar_visible_ = true;
                    RebuildFilterAndLayout(true, false);
                    (void)Render();
                }
                return 0;
            }

            case WM_MOUSEWHEEL: {
                HandleWheelInput(GET_WHEEL_DELTA_WPARAM(wp), false);
                return 0;
            }

            case WM_MOUSEHWHEEL: {
                HandleWheelInput(GET_WHEEL_DELTA_WPARAM(wp), true);
                return 0;
            }

            case WM_LBUTTONDOWN: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

                if (bar.Contains(pt) ||
                    (filter_bar_visible_ && FilterPillRect().Contains(pt)) ||
                    HitTestHorizontalDot(pt).has_value() ||
                    HitTestVerticalWorkflowDot(pt).has_value()) {
                    return 0;
                }

                // Check if clicking a quick action button on a card (don't start drag);
                // otherwise pressing on ANY visible card arms instant lifted card drag!
                const auto hit = core::RibbonLayoutEngine::HitTestCard(card_geoms_, pt);
                if (hit.has_value()) {
                    if (card_geoms_[*hit].workflow_index == workflows_.ActiveIndex() &&
                        core::RibbonLayoutEngine::HitTestQuickAction(
                            card_geoms_[*hit],
                            pt,
                            workflows_.Count() >= 2) != core::CardQuickAction::None) {
                        return 0;
                    }
                    drag_card_entry_idx_ = card_geoms_[*hit].entry_index;
                    drag_origin_wf_ = card_geoms_[*hit].workflow_index;
                } else {
                    drag_card_entry_idx_.reset();
                }

                pointer_down_ = true;
                drag_axis_ = DragAxis::None;
                drag_start_dip_ = pt;
                drag_curr_dip_ = pt;
                drag_start_scroll_h_ = scroll_spring_.Value();
                drag_start_scroll_v_ = workflow_scroll_spring_.Value();
                drag_drop_kind_ = CardDropTargetKind::None;
                drag_drop_wf_target_.reset();
                SetCapture(hwnd_);
                return 0;
            }

            case WM_MOUSEMOVE: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

                if (pointer_down_) {
                    drag_curr_dip_ = pt;
                    const float dx = pt.x - drag_start_dip_.x;
                    const float dy = pt.y - drag_start_dip_.y;

                    if (drag_card_entry_idx_.has_value()) {
                        // Holding a window card: lift immediately in ANY 360° direction (> 8 DIP),
                        // NEVER auto-scroll on top/bottom screen edge (use mouse wheel to switch workflows)!
                        if (drag_axis_ == DragAxis::None && std::hypot(dx, dy) > 8.0f) {
                            drag_axis_ = DragAxis::MoveCardToWorkflow;
                            hovered_card_.reset();
                            hovered_action_ = core::CardQuickAction::None;
                        }
                        if (drag_axis_ == DragAxis::MoveCardToWorkflow) {
                            UpdateCardDropTarget(pt);
                            (void)Render();
                        }
                        return 0;
                    }

                    // Empty-space swipe navigation (when NOT dragging a window card)
                    if (drag_axis_ == DragAxis::None && std::hypot(dx, dy) > 14.0f) {
                        if (std::fabs(dx) >= std::fabs(dy) || workflows_.Count() < 2) {
                            drag_axis_ = DragAxis::HorizontalWindows;
                        } else {
                            drag_axis_ = DragAxis::VerticalWorkflows;
                        }
                    }

                    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                    const std::size_t active_wf = workflows_.ActiveIndex();

                    if (drag_axis_ == DragAxis::HorizontalWindows &&
                        view_mode_ == core::OverviewViewMode::Ribbon &&
                        active_wf < wf_filtered_indices_.size() &&
                        wf_filtered_indices_[active_wf].size() >= 2) {
                        const float step = std::max(140.0f, core::RibbonLayoutEngine::RibbonStepWidthDip(vp) * 1.25f);
                        const float max_idx = static_cast<float>(wf_filtered_indices_[active_wf].size() - 1);
                        const float next_h = std::clamp(drag_start_scroll_h_ - dx / step, -0.20f, max_idx + 0.20f);
                        scroll_spring_.SnapTo(next_h);
                        workflows_.Workflows()[active_wf].scroll_pos = next_h;
                        workflows_.Workflows()[active_wf].selected_slot = static_cast<std::size_t>(
                            std::clamp(static_cast<int>(std::lround(next_h)), 0, static_cast<int>(wf_filtered_indices_[active_wf].size() - 1)));
                        RecomputeCardGeometries();
                        (void)Render();
                    } else if (drag_axis_ == DragAxis::VerticalWorkflows && workflows_.Count() >= 2) {
                        const float row_step = std::max(160.0f, core::RibbonLayoutEngine::RibbonRowStepHeightDip(vp, filter_bar_visible_) * 1.15f);
                        const float max_v = static_cast<float>(workflows_.Count() - 1);
                        const float next_v = std::clamp(drag_start_scroll_v_ - dy / row_step, -0.20f, max_v + 0.20f);
                        workflow_scroll_spring_.SnapTo(next_v);
                        RecomputeCardGeometries();
                        (void)Render();
                    }
                    return 0;
                }

                std::optional<std::size_t> new_tab;
                std::optional<std::size_t> new_close;
                for (const auto& tl : tabs) {
                    if (tl.tab_rect.Contains(pt)) {
                        new_tab = tl.workflow_index;
                        if (tl.show_close && tl.close_rect.Contains(pt)) {
                            new_close = tl.workflow_index;
                        }
                        break;
                    }
                }
                const bool ha = add_btn.width > 1.0f && add_btn.Contains(pt);
                const bool hs = search_btn.Contains(pt);
                const bool hm = mode_btn.Contains(pt);
                const bool hc = filter_bar_visible_ && !filter_query_utf8_.empty() && FilterClearBtnRect().Contains(pt);
                const auto hit = bar.Contains(pt) ? std::nullopt : core::RibbonLayoutEngine::HitTestCard(card_geoms_, pt);
                core::CardQuickAction act = core::CardQuickAction::None;
                if (hit.has_value() && card_geoms_[*hit].workflow_index == workflows_.ActiveIndex()) {
                    act = core::RibbonLayoutEngine::HitTestQuickAction(card_geoms_[*hit], pt, workflows_.Count() >= 2);
                }

                if (new_tab != hovered_wf_tab_ || new_close != hovered_wf_close_ ||
                    ha != hover_add_wf_btn_ || hs != hover_search_btn_ ||
                    hm != hover_mode_btn_ || hc != hover_clear_btn_ ||
                    hit != hovered_card_ || act != hovered_action_) {
                    hovered_wf_tab_ = new_tab;
                    hovered_wf_close_ = new_close;
                    hover_add_wf_btn_ = ha;
                    hover_search_btn_ = hs;
                    hover_mode_btn_ = hm;
                    hover_clear_btn_ = hc;
                    hovered_card_ = hit;
                    hovered_action_ = act;
                    (void)Render();
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                if (pointer_down_) {
                    const DragAxis axis = drag_axis_;
                    if (axis == DragAxis::MoveCardToWorkflow) {
                        UpdateCardDropTarget(pt);
                    }
                    const CardDropTargetKind drop_kind = drag_drop_kind_;
                    const auto drop_wf = drag_drop_wf_target_;
                    const auto drag_entry = drag_card_entry_idx_;
                    pointer_down_ = false;
                    drag_axis_ = DragAxis::None;
                    drag_drop_kind_ = CardDropTargetKind::None;
                    drag_drop_wf_target_.reset();
                    drag_card_entry_idx_.reset();
                    ReleaseCapture();

                    if (axis == DragAxis::HorizontalWindows) {
                        const std::size_t active_wf = workflows_.ActiveIndex();
                        if (active_wf < wf_filtered_indices_.size() && !wf_filtered_indices_[active_wf].empty()) {
                            const int snapped = std::clamp(
                                static_cast<int>(std::lround(scroll_spring_.Value())),
                                0,
                                static_cast<int>(wf_filtered_indices_[active_wf].size() - 1));
                            SelectSlot(static_cast<std::size_t>(snapped), true);
                        }
                        (void)Render();
                        return 0;
                    }
                    if (axis == DragAxis::VerticalWorkflows) {
                        const int snapped_wf = std::clamp(
                            static_cast<int>(std::lround(workflow_scroll_spring_.Value())),
                            0,
                            static_cast<int>(workflows_.Count() - 1));
                        SelectWorkflow(static_cast<std::size_t>(snapped_wf), true);
                        (void)Render();
                        return 0;
                    }
                    if (axis == DragAxis::MoveCardToWorkflow) {
                        if (drop_kind == CardDropTargetKind::CreateNewWorkflow &&
                            drag_entry.has_value() &&
                            workflows_.Count() < kMaxWorkflows) {
                            const std::size_t new_wf = workflows_.AddWorkflow();
                            workflow_state_changed_ = true;
                            MoveWindowCardToWorkflow(*drag_entry, new_wf);
                        } else if (drop_kind == CardDropTargetKind::WorkflowIndex &&
                                   drop_wf.has_value() &&
                                   drag_entry.has_value()) {
                            MoveWindowCardToWorkflow(*drag_entry, *drop_wf);
                        } else {
                            dirty_ = true;
                            (void)Render();
                        }
                        return 0;
                    }
                }

                // Top workflow bar clicks
                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

                for (const auto& tl : tabs) {
                    if (tl.tab_rect.Contains(pt)) {
                        if (tl.show_close && tl.close_rect.Contains(pt)) {
                            DeleteWorkflow(tl.workflow_index);
                        } else {
                            SelectWorkflow(tl.workflow_index, true);
                            (void)Render();
                        }
                        return 0;
                    }
                }
                if (add_btn.width > 1.0f && add_btn.Contains(pt)) {
                    AddNewWorkflow();
                    return 0;
                }
                if (search_btn.Contains(pt)) {
                    filter_bar_visible_ = !filter_bar_visible_;
                    if (!filter_bar_visible_) {
                        filter_query_utf8_.clear();
                    }
                    RebuildFilterAndLayout(true, false);
                    (void)Render();
                    return 0;
                }
                if (mode_btn.Contains(pt)) {
                    view_mode_ = (view_mode_ == core::OverviewViewMode::Ribbon)
                        ? core::OverviewViewMode::Grid
                        : core::OverviewViewMode::Ribbon;
                    RebuildFilterAndLayout(true, false);
                    (void)Render();
                    return 0;
                }
                if (filter_bar_visible_ && FilterPillRect().Contains(pt)) {
                    if (!filter_query_utf8_.empty() && FilterClearBtnRect().Contains(pt)) {
                        filter_query_utf8_.clear();
                        RebuildFilterAndLayout(true, false);
                        (void)Render();
                    }
                    return 0;
                }

                if (const auto hdot = HitTestHorizontalDot(pt); hdot.has_value()) {
                    SelectSlot(*hdot, true);
                    (void)Render();
                    return 0;
                }
                if (const auto vdot = HitTestVerticalWorkflowDot(pt); vdot.has_value()) {
                    SelectWorkflow(*vdot, true);
                    (void)Render();
                    return 0;
                }

                if (const auto hit = core::RibbonLayoutEngine::HitTestCard(card_geoms_, pt); hit.has_value()) {
                    const auto& g = card_geoms_[*hit];
                    if (g.workflow_index != workflows_.ActiveIndex()) {
                        // Clicking a peeking adjacent workflow glides smoothly to that workflow!
                        SelectWorkflow(g.workflow_index, true);
                        (void)Render();
                        return 0;
                    }
                    const auto act = core::RibbonLayoutEngine::HitTestQuickAction(g, pt, workflows_.Count() >= 2);
                    if (act != core::CardQuickAction::None) {
                        ExecuteQuickAction(*hit, act);
                        return 0;
                    }
                    workflows_.Workflows()[g.workflow_index].selected_slot = g.filtered_slot;
                    ActivateSelectedWindow();
                    return 0;
                }

                // Check click on an empty workflow card
                const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                const float wf_scroll = workflow_scroll_spring_.Value();
                for (std::size_t wf_i = 0; wf_i < workflows_.Count() && wf_i < wf_filtered_indices_.size(); ++wf_i) {
                    if (!wf_filtered_indices_[wf_i].empty()) continue;
                    const float row_delta = (view_mode_ == core::OverviewViewMode::Grid) ? 0.0f : (static_cast<float>(wf_i) - wf_scroll);
                    if (std::fabs(row_delta) > 1.2f) continue;
                    if (core::RibbonLayoutEngine::ComputeEmptyWorkflowCardRect(vp, filter_bar_visible_, row_delta).Contains(pt)) {
                        if (wf_i == workflows_.ActiveIndex()) {
                            ActivateEmptyWorkflow(wf_i);
                        } else {
                            SelectWorkflow(wf_i, true);
                            (void)Render();
                        }
                        return 0;
                    }
                }

                CloseAndSyncWorkflowIfChanged();
                return 0;
            }

            case WM_RBUTTONUP: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());
                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);
                // Right-click a workflow tab -> quick delete (when >= 2 workflows)
                for (const auto& tl : tabs) {
                    if (tl.tab_rect.Contains(pt)) {
                        if (workflows_.Count() >= 2) {
                            DeleteWorkflow(tl.workflow_index);
                        }
                        return 0;
                    }
                }
                CloseAndSyncWorkflowIfChanged();
                return 0;
            }
        }
    } catch (...) {
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace peek::ui
