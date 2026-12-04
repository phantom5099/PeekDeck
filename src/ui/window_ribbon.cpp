#include "ui/window_ribbon.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/win32_raii.hpp"

#include <dwmapi.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <numbers>

namespace peek::ui {

namespace {

constexpr wchar_t kRibbonClassName[] = L"PeekDeckWindowRibbonClass";
constexpr float kCardRadiusDip = 16.0f;
constexpr float kPreviewRadiusDip = 10.0f;

constexpr float kSpaceBarYDip = 14.0f;
constexpr float kSpaceBarHeightDip = 36.0f;

constexpr float kTopBarYDip = 58.0f;
constexpr float kTopBarHeightDip = 40.0f;

constexpr float kFilterPillWidthDip = 340.0f;
constexpr float kFilterPillHeightDip = 36.0f;
constexpr float kFilterPillYDip = 106.0f;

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

void DrawStarVectorIcon(
    ID2D1DeviceContext* dc,
    ID2D1Factory* factory,
    core::DipRect rc,
    bool filled,
    ID2D1Brush* brush) noexcept {
    if (dc == nullptr || factory == nullptr || brush == nullptr) {
        return;
    }
    platform::ComPtr<ID2D1PathGeometry> geom;
    if (FAILED(factory->CreatePathGeometry(&geom)) || !geom) {
        return;
    }
    platform::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(&sink)) || !sink) {
        return;
    }

    const float cx = rc.Center().x;
    const float cy = rc.Center().y;
    const float r_outer = 6.2f;
    const float r_inner = 2.65f;
    constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;

    for (int i = 0; i < 10; ++i) {
        const float angle = (-90.0f + static_cast<float>(i) * 36.0f) * kDegToRad;
        const float r = (i % 2 == 0) ? r_outer : r_inner;
        const D2D1_POINT_2F pt = D2D1::Point2F(cx + std::cos(angle) * r, cy + std::sin(angle) * r);
        if (i == 0) {
            sink->BeginFigure(pt, filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        } else {
            sink->AddLine(pt);
        }
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    (void)sink->Close();

    if (filled) {
        dc->FillGeometry(geom.Get(), brush);
    } else {
        dc->DrawGeometry(geom.Get(), brush, 1.2f);
    }
}

float EstimateUtf8LabelWidthDip(std::string_view utf8) noexcept {
    float w = 0.0f;
    for (std::size_t i = 0; i < utf8.size();) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80U) {
            w += 7.2f;
            ++i;
        } else if ((c & 0xE0U) == 0xC0U) {
            w += 9.5f;
            i += 2U;
        } else if ((c & 0xF0U) == 0xE0U) {
            w += 13.0f;
            i += 3U;
        } else {
            w += 13.0f;
            i += 4U;
        }
    }
    return w;
}

} // namespace

WindowRibbonOverview::~WindowRibbonOverview() {
    FinishInlineTabRename(false);
    slots_.clear();
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

core::WorkflowManager& WindowRibbonOverview::ActiveWorkflows() noexcept {
    return spaces_->ActiveSpace().workflows;
}

const core::WorkflowManager& WindowRibbonOverview::ActiveWorkflows() const noexcept {
    return spaces_->ActiveSpace().workflows;
}

core::Status WindowRibbonOverview::Create(
    HINSTANCE instance,
    render::GraphicsDevice& gfx,
    core::SpaceManager& spaces,
    WindowRibbonCallbacks callbacks) {
    instance_ = instance;
    gfx_ = &gfx;
    spaces_ = &spaces;
    callbacks_ = std::move(callbacks);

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

    auto tf_tab = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    if (!tf_tab) return std::unexpected(std::move(tf_tab.error()));
    tab_text_format_ = std::move(*tf_tab);
    tab_text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tab_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tab_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    auto tf_badge = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (!tf_badge) return std::unexpected(std::move(tf_badge.error()));
    badge_text_format_ = std::move(*tf_badge);
    badge_text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    badge_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    badge_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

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

    auto tf_modal_body = gfx_->CreateTextFormat(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (!tf_modal_body) return std::unexpected(std::move(tf_modal_body.error()));
    modal_body_format_ = std::move(*tf_modal_body);
    modal_body_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    modal_body_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    modal_body_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

    const float backdrop_alpha = surface_.HasLiveBackdropBlur() ? 0.50f : 0.88f;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.06f, 0.11f, backdrop_alpha), &backdrop_tint_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.12f, 0.19f, 0.78f), &pill_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.56f, 0.78f, 0.34f), &tab_active_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.80f, 0.24f, 0.98f), &safe_star_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.88f, 0.68f, 0.24f), &merge_glow_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.94f, 0.76f, 0.96f), &merge_border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.13f, 0.20f, 0.80f), &card_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.06f, 0.10f, 0.86f), &preview_bg_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.84f, 1.0f, 0.96f), &focus_border_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.80f, 1.0f, 0.20f), &focus_glow_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f), &hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.28f, 0.30f, 0.32f), &danger_hover_brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.22f, 0.26f, 0.94f), &danger_solid_brush_);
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
    if (spaces_ == nullptr) return;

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

    (void)spaces_->ReconcileAllWindows(card_entries_);
}

void WindowRibbonOverview::NotifyExternalCompositeChange() {
    if (!visible_ || spaces_ == nullptr) {
        return;
    }
    RefreshWindowList();
    RebuildFilterAndLayout(false, false);
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::RecomputeCardGeometries() noexcept {
    card_geoms_.clear();
    if (spaces_ == nullptr) return;

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();

    if (view_mode_ == core::OverviewViewMode::Grid) {
        if (active_wf < wf_display_slots_.size()) {
            card_geoms_ = core::RibbonLayoutEngine::ComputeGridSlotLayout(
                vp,
                card_entries_,
                wf_display_slots_[active_wf],
                filter_bar_visible_,
                active_wf);
        }
        return;
    }

    const float wf_scroll = workflow_scroll_spring_.Value();
    for (std::size_t wf_i = 0; wf_i < workflows.Count() && wf_i < wf_display_slots_.size(); ++wf_i) {
        const float row_delta = static_cast<float>(wf_i) - wf_scroll;
        if (std::fabs(row_delta) > 1.35f) {
            continue;
        }
        const float h_scroll = (wf_i == active_wf)
            ? scroll_spring_.Value()
            : workflows.Workflows()[wf_i].scroll_pos;
        auto row_cards = core::RibbonLayoutEngine::ComputeRibbonSlotLayout(
            vp,
            card_entries_,
            wf_display_slots_[wf_i],
            h_scroll,
            filter_bar_visible_,
            row_delta,
            wf_i);
        for (auto& c : row_cards) {
            card_geoms_.push_back(std::move(c));
        }
    }
}

void WindowRibbonOverview::RebuildFilterAndLayout(bool snap_horizontal_scroll, bool snap_vertical_scroll) {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();

    wf_display_slots_.clear();
    wf_display_slots_.resize(workflows.Count());

    for (std::size_t i = 0; i < workflows.Count(); ++i) {
        wf_display_slots_[i] = workflows.BuildDisplaySlots(i, card_entries_, filter_query_utf8_);
        auto& wf = workflows.Workflows()[i];
        if (wf_display_slots_[i].empty()) {
            wf.selected_slot = 0;
            wf.scroll_pos = 0.0f;
        } else {
            wf.selected_slot = std::min(wf.selected_slot, wf_display_slots_[i].size() - 1U);
            wf.scroll_pos = std::clamp(wf.scroll_pos, 0.0f, static_cast<float>(wf_display_slots_[i].size() - 1U));
        }
    }

    const std::size_t active_wf = workflows.ActiveIndex();
    const float target_v = static_cast<float>(active_wf);
    if (snap_vertical_scroll) {
        workflow_scroll_spring_.SnapTo(target_v);
    } else {
        workflow_scroll_spring_.SetTarget(target_v);
    }

    const float target_h = (active_wf < workflows.Count() && !wf_display_slots_[active_wf].empty())
        ? static_cast<float>(workflows.Workflows()[active_wf].selected_slot)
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
    if (!visible_ || closing_ || pending_delete_space_idx_.has_value()) {
        HideAllThumbnails();
        return;
    }

    std::vector<bool> shown(slots_.size(), false);
    const core::PxSize vp_px = surface_.SizePx();
    const float dpi = surface_.DpiScale();
    const float open_alpha = std::clamp(open_spring_.Value(), 0.0f, 1.0f);

    // Keep live DWM thumbnails strictly below the Space Bar + Workflow Bar + optional Filter Bar!
    const float top_clip_dip = filter_bar_visible_
        ? (kFilterPillYDip + kFilterPillHeightDip + 8.0f)
        : (kTopBarYDip + kTopBarHeightDip + 8.0f);
    const std::int32_t top_clip_px = std::clamp(
        static_cast<std::int32_t>(std::lround(top_clip_dip * dpi)),
        0,
        std::max(0, vp_px.height - 16));
    const core::PxSize clipped_vp{vp_px.width, vp_px.height - top_clip_px};

    const bool dragging_card =
        (drag_axis_ == DragAxis::MoveCardToWorkflow && drag_card_entry_idx_.has_value());

    auto mount_one_thumb = [&](std::size_t entry_idx, core::DipRect target_dip, float opacity_factor) {
        if (entry_idx >= slots_.size()) return;
        auto& slot = slots_[entry_idx];
        if (!slot.thumb.IsValid()) return;
        if (slot.source_px.width <= 0 || slot.source_px.height <= 0) {
            slot.source_px = slot.thumb.QuerySourceSize();
        }
        if (slot.source_px.width <= 0 || slot.source_px.height <= 0) {
            slot.thumb.Hide();
            return;
        }
        core::PxRect preview_px = core::ToPx(target_dip, dpi);
        preview_px.y -= top_clip_px;
        core::ClippedThumbRects clipped =
            core::RibbonLayoutEngine::ComputeClippedThumbnailRects(preview_px, clipped_vp, slot.source_px);
        if (!clipped.visible) {
            slot.thumb.Hide();
            return;
        }
        clipped.dest_px.y += top_clip_px;
        const float alpha = std::clamp(opacity_factor * open_alpha, 0.0f, 1.0f);
        const auto opacity_u8 = static_cast<std::uint8_t>(std::lround(alpha * 255.0f));
        slot.thumb.Update(clipped.dest_px, clipped.src_px, opacity_u8, opacity_u8 > 4U);
        shown[entry_idx] = true;
    };

    for (const auto& g : card_geoms_) {
        if (!g.visible) continue;

        const bool is_grabbed_card = dragging_card &&
            ((drag_composite_id_ != 0 && g.composite_id == drag_composite_id_) ||
             (drag_composite_id_ == 0 && !g.IsComposite() && g.entry_index == *drag_card_entry_idx_));
        if (is_grabbed_card) {
            continue;
        }

        if (g.IsComposite()) {
            const std::size_t pane_cnt = std::min(g.member_entries.size(), g.sub_preview_rects.size());
            for (std::size_t k = 0; k < pane_cnt; ++k) {
                core::DipRect inner = g.sub_preview_rects[k];
                inner.x += 2.0f;
                inner.y += 2.0f;
                inner.width = std::max(8.0f, inner.width - 4.0f);
                inner.height = std::max(8.0f, inner.height - 4.0f);
                mount_one_thumb(g.member_entries[k], inner, g.opacity);
            }
        } else {
            mount_one_thumb(g.entry_index, g.preview_rect, g.opacity);
        }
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
    if (hwnd_ == nullptr || spaces_ == nullptr) {
        return;
    }

    opened_origin_space_ = spaces_->ActiveSpaceIndex();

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
    hovered_space_tab_.reset();
    hovered_space_star_.reset();
    hovered_space_close_.reset();
    hover_add_space_btn_ = false;
    pending_delete_space_idx_.reset();
    hover_confirm_cancel_ = false;
    hover_confirm_ok_ = false;
    FinishInlineTabRename(false);
    hovered_wf_tab_.reset();
    hovered_wf_close_.reset();
    pointer_down_ = false;
    drag_axis_ = DragAxis::None;
    drag_card_entry_idx_.reset();
    drag_composite_id_ = 0;
    drag_origin_wf_ = 0;
    drag_drop_kind_ = CardDropTargetKind::None;
    drag_drop_wf_target_.reset();
    drag_drop_space_target_.reset();
    drag_drop_card_geom_idx_.reset();
    pending_delete_space_idx_.reset();
    hover_confirm_cancel_ = false;
    hover_confirm_ok_ = false;
    workflow_state_changed_ = false;
    wheel_accum_ = 0;
    last_wheel_tick_ms_ = 0;
    last_step_tick_ms_ = 0;
    closing_ = false;
    visible_ = true;

    RefreshWindowList();

    auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();
    const auto active_slots = workflows.BuildDisplaySlots(active_wf, card_entries_, "");
    if (active_slots.size() >= 2U &&
        !active_slots[0].entry_indices.empty() &&
        active_slots[0].entry_indices[0] < slots_.size() &&
        slots_[active_slots[0].entry_indices[0]].info.is_active &&
        !active_slots[0].IsComposite()) {
        workflows.Workflows()[active_wf].selected_slot = 1U;
    } else {
        workflows.Workflows()[active_wf].selected_slot = 0U;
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
        CloseAndSyncWorkflowIfChanged();
    } else {
        Open();
    }
}

void WindowRibbonOverview::Close() noexcept {
    if (!visible_) {
        return;
    }
    FinishInlineTabRename(false);
    HideAllThumbnails();
    slots_.clear();
    card_entries_.clear();
    wf_display_slots_.clear();
    card_geoms_.clear();
    pointer_down_ = false;
    drag_axis_ = DragAxis::None;
    drag_card_entry_idx_.reset();
    drag_composite_id_ = 0;
    drag_drop_kind_ = CardDropTargetKind::None;
    drag_drop_wf_target_.reset();
    drag_drop_space_target_.reset();
    drag_drop_card_geom_idx_.reset();
    pending_delete_space_idx_.reset();
    hover_confirm_cancel_ = false;
    hover_confirm_ok_ = false;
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
    if (!visible_ || spaces_ == nullptr) {
        return false;
    }
    const bool h_moved = scroll_spring_.Step(dt_seconds);
    const bool v_moved = workflow_scroll_spring_.Step(dt_seconds);
    const bool o_moved = open_spring_.Step(dt_seconds);
    if (h_moved || v_moved || o_moved || dirty_) {
        const core::PxSize sz = surface_.SizePx();
        const float op = std::clamp(open_spring_.Value(), 0.0f, 1.0f);
        surface_.SetVisualTransform(1.0f, static_cast<float>(sz.width) * 0.5f, static_cast<float>(sz.height) * 0.5f, op);

        auto& workflows = ActiveWorkflows();
        const std::size_t active_wf = workflows.ActiveIndex();
        if (active_wf < workflows.Count()) {
            workflows.Workflows()[active_wf].scroll_pos = scroll_spring_.Value();
        }
        RecomputeCardGeometries();
        if (drag_axis_ == DragAxis::MoveCardToWorkflow && (v_moved || h_moved)) {
            UpdateCardDropTarget(drag_curr_dip_);
        }
        (void)Render();
    }
    return h_moved || v_moved || o_moved;
}

void WindowRibbonOverview::ComputeSpaceBarLayout(
    core::DipRect& out_bar,
    std::vector<SpaceTabLayout>& out_tabs,
    core::DipRect& out_add_space_btn) const noexcept {
    out_tabs.clear();
    out_add_space_btn = {};
    if (spaces_ == nullptr) {
        out_bar = {};
        return;
    }

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t count = spaces_->Count();
    const bool can_delete = count >= 2U;
    const bool can_add = count < core::SpaceManager::kMaxSpaces;

    constexpr float kPadX = 6.0f;
    constexpr float kGap = 5.0f;
    constexpr float kItemH = 26.0f;
    constexpr float kAddW = 78.0f;

    std::vector<float> tab_widths(count, can_delete ? 132.0f : 118.0f);
    float tabs_sum_w = 0.0f;
    for (std::size_t i = 0; i < count; ++i) {
        float text_w = EstimateUtf8LabelWidthDip(spaces_->Spaces()[i].name_utf8);
        if (renaming_kind_ == RenameTabKind::Space && renaming_index_ == i) {
            const std::string live_utf8 = platform::WideToUtf8(rename_buffer_w_ + rename_ime_comp_w_);
            text_w = std::max(text_w, EstimateUtf8LabelWidthDip(live_utf8));
        }
        const float action_pad = can_delete ? 56.0f : 38.0f; // fixed star + optional close + symmetric margin
        tab_widths[i] = std::clamp(text_w + action_pad, can_delete ? 128.0f : 114.0f, 224.0f);
        tabs_sum_w += tab_widths[i];
    }

    const float fixed_extra = kPadX * 2.0f +
                              static_cast<float>(count > 0 ? count - 1U : 0U) * kGap +
                              (can_add ? (kGap + kAddW) : 0.0f);
    const float max_bar_w = std::max(240.0f, vp.width - 32.0f);
    if (tabs_sum_w + fixed_extra > max_bar_w && tabs_sum_w > 1.0f) {
        const float scale = std::max(0.45f, (max_bar_w - fixed_extra) / tabs_sum_w);
        tabs_sum_w = 0.0f;
        for (float& tw : tab_widths) {
            tw *= scale;
            tabs_sum_w += tw;
        }
    }

    const float bar_w = std::min(max_bar_w, tabs_sum_w + fixed_extra);
    out_bar = {(vp.width - bar_w) * 0.5f, kSpaceBarYDip, bar_w, kSpaceBarHeightDip};

    const float item_y = out_bar.y + (kSpaceBarHeightDip - kItemH) * 0.5f;
    float x = out_bar.x + kPadX;

    out_tabs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const float tw = tab_widths[i];
        const bool active_or_hov =
            (i == spaces_->ActiveSpaceIndex()) ||
            (hovered_space_tab_.has_value() && *hovered_space_tab_ == i);

        SpaceTabLayout st{};
        st.space_index = i;
        st.tab_rect = {x, item_y, tw, kItemH};
        st.star_rect = {x + 5.0f, item_y + 3.0f, 20.0f, 20.0f};
        st.show_close = can_delete && active_or_hov;
        st.close_rect = {st.tab_rect.Right() - 21.0f, item_y + 3.0f, 17.0f, 20.0f};

        // Constant label_rect across ALL states (inactive, hovered, active, and renaming) -> 0.0px text shift!
        const float left_pad = 26.0f;
        const float right_pad = can_delete ? 24.0f : 8.0f;
        st.label_rect = {
            x + left_pad,
            item_y,
            std::max(36.0f, tw - left_pad - right_pad),
            kItemH,
        };
        st.edit_box_rect = {
            st.label_rect.x,
            item_y + 2.5f,
            st.label_rect.width,
            kItemH - 5.0f,
        };
        out_tabs.push_back(st);
        x += tw + kGap;
    }

    if (can_add) {
        out_add_space_btn = {x, item_y, kAddW, kItemH};
    }
}

void WindowRibbonOverview::ComputeTopBarLayout(
    core::DipRect& out_bar,
    std::vector<WorkflowTabLayout>& out_tabs,
    core::DipRect& out_add_btn,
    core::DipRect& out_search_btn,
    core::DipRect& out_mode_btn) const noexcept {
    out_tabs.clear();
    out_add_btn = {};
    out_search_btn = {};
    out_mode_btn = {};
    if (spaces_ == nullptr) {
        out_bar = {};
        return;
    }

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const auto& workflows = ActiveWorkflows();
    const std::size_t count = workflows.Count();
    const bool can_delete = count >= 2U;
    const bool can_add = count < kMaxWorkflows;

    constexpr float kPadX = 7.0f;
    constexpr float kTabGap = 5.0f;
    constexpr float kTabH = 28.0f;
    constexpr float kBtnSz = 28.0f;

    std::vector<float> tab_widths(count, can_delete ? 100.0f : 88.0f);
    float tabs_sum_w = 0.0f;
    for (std::size_t i = 0; i < count; ++i) {
        float text_w = EstimateUtf8LabelWidthDip(workflows.Workflows()[i].name_utf8);
        if (renaming_kind_ == RenameTabKind::Workflow && renaming_index_ == i) {
            const std::string live_utf8 = platform::WideToUtf8(rename_buffer_w_ + rename_ime_comp_w_);
            text_w = std::max(text_w, EstimateUtf8LabelWidthDip(live_utf8));
        }
        const float action_pad = can_delete ? 38.0f : 22.0f;
        tab_widths[i] = std::clamp(text_w + action_pad, can_delete ? 96.0f : 86.0f, 204.0f);
        tabs_sum_w += tab_widths[i];
    }

    float fixed_extra = kPadX * 2.0f +
                        static_cast<float>(count > 0 ? count - 1U : 0U) * kTabGap +
                        14.0f + kBtnSz + 4.0f + kBtnSz;
    if (can_add) {
        fixed_extra += kTabGap + kBtnSz;
    }

    const float max_bar_w = std::max(280.0f, vp.width - 32.0f);
    if (tabs_sum_w + fixed_extra > max_bar_w && tabs_sum_w > 1.0f) {
        const float scale = std::max(0.45f, (max_bar_w - fixed_extra) / tabs_sum_w);
        tabs_sum_w = 0.0f;
        for (float& tw : tab_widths) {
            tw *= scale;
            tabs_sum_w += tw;
        }
    }

    const float bar_w = std::min(max_bar_w, tabs_sum_w + fixed_extra);
    out_bar = {(vp.width - bar_w) * 0.5f, kTopBarYDip, bar_w, kTopBarHeightDip};

    const float item_y = out_bar.y + (kTopBarHeightDip - kTabH) * 0.5f;
    float x = out_bar.x + kPadX;

    out_tabs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const float tw = tab_widths[i];
        const bool active_or_hov =
            (i == workflows.ActiveIndex()) ||
            (hovered_wf_tab_.has_value() && *hovered_wf_tab_ == i);

        WorkflowTabLayout tl{};
        tl.workflow_index = i;
        tl.tab_rect = {x, item_y, tw, kTabH};
        tl.show_close = can_delete && active_or_hov;
        tl.close_rect = {tl.tab_rect.Right() - 22.0f, item_y + 4.0f, 18.0f, 20.0f};

        // Constant label_rect across ALL states (inactive, hovered, active, and renaming) -> 0.0px text shift!
        const float left_pad = 10.0f;
        const float right_pad = can_delete ? 24.0f : 10.0f;
        tl.label_rect = {
            x + left_pad,
            item_y,
            std::max(36.0f, tw - left_pad - right_pad),
            kTabH,
        };
        tl.edit_box_rect = {
            tl.label_rect.x,
            item_y + 2.5f,
            tl.label_rect.width,
            kTabH - 5.0f,
        };
        out_tabs.push_back(tl);
        x += tw + kTabGap;
    }

    if (can_add) {
        out_add_btn = {x, item_y, kBtnSz, kBtnSz};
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
    return {fp.Right() - 32.0f, fp.y + 4.0f, 26.0f, 28.0f};
}

std::optional<std::size_t> WindowRibbonOverview::HitTestHorizontalDot(core::DipPoint pt) const noexcept {
    if (spaces_ == nullptr) return std::nullopt;
    const auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();
    if (view_mode_ != core::OverviewViewMode::Ribbon || active_wf >= wf_display_slots_.size()) {
        return std::nullopt;
    }
    const std::size_t n = wf_display_slots_[active_wf].size();
    if (n < 2U) {
        return std::nullopt;
    }
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t sel = workflows.Workflows()[active_wf].selected_slot;
    constexpr float kDot = 7.0f;
    constexpr float kActiveW = 24.0f;
    constexpr float kGap = 8.0f;
    const float total_w = static_cast<float>(n - 1U) * (kDot + kGap) + kActiveW;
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
    if (spaces_ == nullptr) return std::nullopt;
    const auto& workflows = ActiveWorkflows();
    const std::size_t n = workflows.Count();
    if (n < 2U) {
        return std::nullopt;
    }
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const std::size_t active = workflows.ActiveIndex();
    constexpr float kDot = 7.0f;
    constexpr float kActiveH = 24.0f;
    constexpr float kGap = 8.0f;
    const float total_h = static_cast<float>(n - 1U) * (kDot + kGap) + kActiveH;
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
    constexpr float kGhostW = 276.0f;
    constexpr float kGhostH = 162.0f;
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
    drag_drop_space_target_.reset();
    drag_drop_card_geom_idx_.reset();
    if (spaces_ == nullptr) return;

    // 1. Top Isolated Desktop Space Bar (move window/composite across isolated desktops!)
    core::DipRect space_bar{};
    std::vector<SpaceTabLayout> space_tabs;
    core::DipRect add_space_btn{};
    ComputeSpaceBarLayout(space_bar, space_tabs, add_space_btn);

    if (add_space_btn.width > 1.0f && spaces_->Count() < core::SpaceManager::kMaxSpaces) {
        if (add_space_btn.Contains(pt)) {
            drag_drop_kind_ = CardDropTargetKind::CreateNewSpace;
            return;
        }
    }
    for (const auto& st : space_tabs) {
        if (st.tab_rect.Contains(pt)) {
            if (st.space_index != spaces_->ActiveSpaceIndex()) {
                drag_drop_kind_ = CardDropTargetKind::SpaceIndex;
                drag_drop_space_target_ = st.space_index;
            }
            return;
        }
    }

    // 2. Workflow Bar ("+" Add Workflow or Workflow Tabs)
    core::DipRect bar{};
    std::vector<WorkflowTabLayout> tabs;
    core::DipRect add_btn{};
    core::DipRect search_btn{};
    core::DipRect mode_btn{};
    ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

    auto& workflows = ActiveWorkflows();
    if (add_btn.width > 1.0f && workflows.Count() < kMaxWorkflows) {
        const core::DipRect add_hit{add_btn.x - 4.0f, add_btn.y - 4.0f, add_btn.width + 8.0f, add_btn.height + 8.0f};
        if (add_hit.Contains(pt)) {
            drag_drop_kind_ = CardDropTargetKind::CreateNewWorkflow;
            return;
        }
    }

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

    const float top_clip_dip = filter_bar_visible_
        ? (kFilterPillYDip + kFilterPillHeightDip + 6.0f)
        : (kTopBarYDip + kTopBarHeightDip + 6.0f);
    if (pt.y <= top_clip_dip) {
        return;
    }

    // 4. Dragging a standalone card directly onto another card -> Merge into 1x2 / 1+2 / 2x2 Composite Spec Page!
    if (drag_composite_id_ == 0 && drag_card_entry_idx_.has_value()) {
        const std::size_t active_wf = workflows.ActiveIndex();
        for (std::size_t gi = 0; gi < card_geoms_.size(); ++gi) {
            const auto& g = card_geoms_[gi];
            if (!g.visible || g.workflow_index != active_wf) continue;
            if (!g.IsComposite() && g.entry_index == *drag_card_entry_idx_) continue;
            if (g.IsComposite() &&
                std::find(g.member_entries.begin(), g.member_entries.end(), *drag_card_entry_idx_) != g.member_entries.end()) {
                continue;
            }
            if (g.member_entries.size() >= core::CompositeLayoutEngine::kMaxCompositePanes) {
                continue;
            }

            // Inner 76% body merge zone so brushing outer rims still feels crisp
            const float pad_x = g.card_rect.width * 0.12f;
            const float pad_y = g.card_rect.height * 0.10f;
            const core::DipRect merge_zone{
                g.card_rect.x + pad_x,
                g.card_rect.y + pad_y,
                std::max(32.0f, g.card_rect.width - pad_x * 2.0f),
                std::max(32.0f, g.card_rect.height - pad_y * 2.0f),
            };
            if (merge_zone.Contains(pt)) {
                drag_drop_kind_ = CardDropTargetKind::MergeIntoCard;
                drag_drop_card_geom_idx_ = gi;
                return;
            }
        }
    }

    // 5. Workflow rows in main viewport
    if (workflows.Count() < 2U) {
        return;
    }

    if (view_mode_ == core::OverviewViewMode::Grid) {
        const std::size_t active_wf = workflows.ActiveIndex();
        if (active_wf != drag_origin_wf_) {
            drag_drop_kind_ = CardDropTargetKind::WorkflowIndex;
            drag_drop_wf_target_ = active_wf;
        }
        return;
    }

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const float top_offset = filter_bar_visible_ ? 162.0f : 118.0f;
    const float band_h = std::max(180.0f, vp.height - top_offset - 56.0f);
    const float active_cy = top_offset + band_h * 0.5f;
    const float row_step_y = core::RibbonLayoutEngine::RibbonRowStepHeightDip(vp, filter_bar_visible_);
    const float wf_scroll = workflow_scroll_spring_.Value();

    std::optional<std::size_t> best_wf;
    float best_dist = 1e9f;
    for (std::size_t wf_i = 0; wf_i < workflows.Count(); ++wf_i) {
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

void WindowRibbonOverview::SelectSpaceInOverview(std::size_t space_idx) noexcept {
    if (spaces_ == nullptr || space_idx >= spaces_->Count()) {
        return;
    }
    if (space_idx == spaces_->ActiveSpaceIndex()) {
        return;
    }
    spaces_->SetActiveSpaceIndex(space_idx);
    workflow_state_changed_ = true;
    hovered_card_.reset();
    hovered_action_ = core::CardQuickAction::None;
    hovered_wf_tab_.reset();
    hovered_wf_close_.reset();
    RebuildFilterAndLayout(true, true);
    if (callbacks_.on_state_mutated) {
        callbacks_.on_state_mutated();
    }
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::AddNewSpaceInOverview() {
    if (spaces_ == nullptr || spaces_->Count() >= core::SpaceManager::kMaxSpaces) {
        return;
    }
    const std::size_t new_sp = spaces_->AddSpace();
    spaces_->SetActiveSpaceIndex(new_sp);
    workflow_state_changed_ = true;
    RebuildFilterAndLayout(true, true);
    if (callbacks_.on_state_mutated) {
        callbacks_.on_state_mutated();
    }
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::RequestCloseSpaceConfirmation(std::size_t space_idx) noexcept {
    if (spaces_ == nullptr || spaces_->Count() < 2U || space_idx >= spaces_->Count()) {
        return;
    }
    pending_delete_space_idx_ = space_idx;
    hover_confirm_cancel_ = false;
    hover_confirm_ok_ = false;
    pointer_down_ = false;
    drag_axis_ = DragAxis::None;
    drag_card_entry_idx_.reset();
    drag_composite_id_ = 0;
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::ComputeDeleteConfirmModalLayout(
    core::DipRect& out_card,
    core::DipRect& out_cancel_btn,
    core::DipRect& out_confirm_btn) const noexcept {
    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    constexpr float kModalW = 432.0f;
    constexpr float kModalH = 204.0f;
    constexpr float kBtnW = 156.0f;
    constexpr float kBtnH = 36.0f;
    out_card = {
        (vp.width - kModalW) * 0.5f,
        (vp.height - kModalH) * 0.5f,
        kModalW,
        kModalH,
    };
    out_cancel_btn = {
        out_card.x + 48.0f,
        out_card.Bottom() - 52.0f,
        kBtnW,
        kBtnH,
    };
    out_confirm_btn = {
        out_card.Right() - 48.0f - kBtnW,
        out_card.Bottom() - 52.0f,
        kBtnW,
        kBtnH,
    };
}

void WindowRibbonOverview::DeleteSpaceInOverview(std::size_t space_idx) {
    FinishInlineTabRename(false);
    pending_delete_space_idx_.reset();
    hover_confirm_cancel_ = false;
    hover_confirm_ok_ = false;

    if (spaces_ == nullptr || spaces_->Count() < 2U || space_idx >= spaces_->Count()) {
        return;
    }

    suppress_deactivate_close_ = true;
    if (callbacks_.on_destroy_space_confirmed) {
        callbacks_.on_destroy_space_confirmed(space_idx);
    } else {
        (void)spaces_->RemoveSpace(space_idx);
    }

    if (opened_origin_space_ == space_idx || opened_origin_space_ >= spaces_->Count()) {
        opened_origin_space_ = spaces_->ActiveSpaceIndex();
    } else if (opened_origin_space_ > space_idx) {
        --opened_origin_space_;
    }

    workflow_state_changed_ = true;
    hovered_space_tab_.reset();
    hovered_space_star_.reset();
    hovered_space_close_.reset();

    RefreshWindowList();
    RebuildFilterAndLayout(true, true);
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(hwnd_);
    }
    suppress_deactivate_close_ = false;

    if (callbacks_.on_state_mutated) {
        callbacks_.on_state_mutated();
    }
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::UpdateRenameImeWindowPos() const noexcept {
    if (hwnd_ == nullptr || spaces_ == nullptr || renaming_kind_ == RenameTabKind::None) {
        return;
    }

    core::DipRect edit_dip{};
    if (renaming_kind_ == RenameTabKind::Space) {
        core::DipRect sbar{};
        std::vector<SpaceTabLayout> stabs;
        core::DipRect add_sp_btn{};
        ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);
        if (renaming_index_ < stabs.size()) {
            edit_dip = stabs[renaming_index_].edit_box_rect;
        }
    } else if (renaming_kind_ == RenameTabKind::Workflow) {
        core::DipRect bar{};
        std::vector<WorkflowTabLayout> tabs;
        core::DipRect add_btn{};
        core::DipRect search_btn{};
        core::DipRect mode_btn{};
        ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);
        if (renaming_index_ < tabs.size()) {
            edit_dip = tabs[renaming_index_].edit_box_rect;
        }
    }

    if (edit_dip.width <= 1.0f) {
        return;
    }

    if (HIMC himc = ImmGetContext(hwnd_); himc != nullptr) {
        const core::PxRect px = core::ToPx(edit_dip, surface_.DpiScale());
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = POINT{px.x + px.width / 2, px.y + px.height + 2};
        (void)ImmSetCompositionWindow(himc, &cf);

        CANDIDATEFORM cand{};
        cand.dwIndex = 0;
        cand.dwStyle = CFS_EXCLUDE;
        cand.ptCurrentPos = POINT{px.x, px.y + px.height + 2};
        cand.rcArea = RECT{px.x, px.y, px.x + px.width, px.y + px.height};
        (void)ImmSetCandidateWindow(himc, &cand);
        (void)ImmReleaseContext(hwnd_, himc);
    }
}

void WindowRibbonOverview::BeginInlineTabRename(RenameTabKind kind, std::size_t index) noexcept {
    if (spaces_ == nullptr || hwnd_ == nullptr || !visible_ || kind == RenameTabKind::None) {
        return;
    }
    if (renaming_kind_ != RenameTabKind::None) {
        FinishInlineTabRename(true);
    }

    std::string current_name_utf8;
    if (kind == RenameTabKind::Space) {
        if (index >= spaces_->Count()) {
            return;
        }
        current_name_utf8 = spaces_->Spaces()[index].name_utf8;
    } else if (kind == RenameTabKind::Workflow) {
        const auto& workflows = ActiveWorkflows();
        if (index >= workflows.Count()) {
            return;
        }
        current_name_utf8 = workflows.Workflows()[index].name_utf8;
    }

    renaming_kind_ = kind;
    renaming_index_ = index;
    rename_buffer_w_ = platform::Utf8ToWide(current_name_utf8);
    rename_ime_comp_w_.clear();
    rename_caret_pos_ = rename_buffer_w_.size();
    rename_select_all_ = true;

    SetFocus(hwnd_);
    UpdateRenameImeWindowPos();

    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::FinishInlineTabRename(bool commit) noexcept {
    if (renaming_kind_ == RenameTabKind::None) {
        return;
    }

    if (hwnd_ != nullptr && !rename_ime_comp_w_.empty()) {
        if (HIMC himc = ImmGetContext(hwnd_); himc != nullptr) {
            (void)ImmNotifyIME(himc, NI_COMPOSITIONSTR, commit ? CPS_COMPLETE : CPS_CANCEL, 0);
            (void)ImmReleaseContext(hwnd_, himc);
        }
    }

    bool mutated = false;
    if (commit && spaces_ != nullptr) {
        std::wstring wnew = rename_buffer_w_;
        while (!wnew.empty() && (wnew.front() == L' ' || wnew.front() == L'\t')) wnew.erase(wnew.begin());
        while (!wnew.empty() && (wnew.back() == L' ' || wnew.back() == L'\t')) wnew.pop_back();
        if (!wnew.empty()) {
            const std::string new_utf8 = platform::WideToUtf8(wnew);
            if (renaming_kind_ == RenameTabKind::Space && renaming_index_ < spaces_->Count()) {
                if (spaces_->Spaces()[renaming_index_].name_utf8 != new_utf8) {
                    spaces_->Spaces()[renaming_index_].name_utf8 = new_utf8;
                    mutated = true;
                }
            } else if (renaming_kind_ == RenameTabKind::Workflow) {
                auto& workflows = ActiveWorkflows();
                if (renaming_index_ < workflows.Count() &&
                    workflows.Workflows()[renaming_index_].name_utf8 != new_utf8) {
                    workflows.Workflows()[renaming_index_].name_utf8 = new_utf8;
                    mutated = true;
                }
            }
        }
    }

    renaming_kind_ = RenameTabKind::None;
    renaming_index_ = 0;
    rename_buffer_w_.clear();
    rename_ime_comp_w_.clear();
    rename_caret_pos_ = 0;
    rename_select_all_ = false;

    if (mutated && callbacks_.on_state_mutated) {
        callbacks_.on_state_mutated();
    }
    if (visible_) {
        dirty_ = true;
        (void)Render();
    }
}

void WindowRibbonOverview::DrawInlineRenameLabel(
    ID2D1DeviceContext* dc,
    core::DipRect label_rect,
    core::DipRect edit_box_rect) noexcept {
    if (dc == nullptr || gfx_ == nullptr || tab_text_format_ == nullptr) {
        return;
    }

    // 1. Rounded-rectangle frame with 100% transparent background!
    const D2D1_ROUNDED_RECT box_rr = D2D1::RoundedRect(ToD2D(edit_box_rect), 6.0f, 6.0f);
    focus_border_brush_->SetOpacity(0.88f);
    dc->DrawRoundedRectangle(box_rr, focus_border_brush_.Get(), 1.15f);
    focus_border_brush_->SetOpacity(0.96f);

    const std::size_t clamped_pos = std::min(rename_caret_pos_, rename_buffer_w_.size());
    const std::wstring display_w =
        rename_buffer_w_.substr(0, clamped_pos) +
        rename_ime_comp_w_ +
        rename_buffer_w_.substr(clamped_pos);

    platform::ComPtr<IDWriteTextLayout> layout;
    const HRESULT hr = gfx_->DWriteFactory()->CreateTextLayout(
        display_w.c_str(),
        static_cast<UINT32>(display_w.size()),
        tab_text_format_.Get(),
        label_rect.width,
        label_rect.height,
        &layout);
    if (FAILED(hr) || !layout) {
        return;
    }

    if (!rename_ime_comp_w_.empty()) {
        const DWRITE_TEXT_RANGE comp_range{
            static_cast<UINT32>(clamped_pos),
            static_cast<UINT32>(rename_ime_comp_w_.size()),
        };
        (void)layout->SetUnderline(TRUE, comp_range);
    }

    dc->PushAxisAlignedClip(ToD2D(edit_box_rect), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // 2. Soft translucent glass selection highlight (replaces ugly GDI solid blue)
    if (rename_select_all_ && !display_w.empty()) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm)) && tm.width > 0.5f) {
            const D2D1_ROUNDED_RECT sel_rr = D2D1::RoundedRect(
                D2D1::RectF(
                    label_rect.x + tm.left - 2.5f,
                    label_rect.y + tm.top - 0.5f,
                    label_rect.x + tm.left + tm.width + 2.5f,
                    label_rect.y + tm.top + tm.height + 0.5f),
                4.0f,
                4.0f);
            focus_glow_brush_->SetOpacity(0.34f);
            dc->FillRoundedRectangle(sel_rr, focus_glow_brush_.Get());
            focus_glow_brush_->SetOpacity(0.20f);
        }
    }

    // 3. Draw text at the EXACT same `label_rect` origin & DirectWrite format -> 0.0px position change!
    dc->DrawTextLayout(D2D1::Point2F(label_rect.x, label_rect.y), layout.Get(), text_brush_.Get());

    // 4. Crisp Direct2D Caret
    float caret_x = label_rect.width * 0.5f;
    float caret_y = (label_rect.height - 14.0f) * 0.5f;
    float caret_h = 14.0f;
    if (!display_w.empty()) {
        DWRITE_HIT_TEST_METRICS htm{};
        const auto caret_idx = static_cast<UINT32>(clamped_pos + rename_ime_comp_w_.size());
        if (SUCCEEDED(layout->HitTestTextPosition(caret_idx, FALSE, &caret_x, &caret_y, &htm))) {
            caret_h = std::max(12.0f, htm.height);
        }
    }
    const float abs_cx = std::clamp(label_rect.x + caret_x, edit_box_rect.x + 3.0f, edit_box_rect.Right() - 3.0f);
    dc->DrawLine(
        D2D1::Point2F(abs_cx, label_rect.y + caret_y + 1.0f),
        D2D1::Point2F(abs_cx, label_rect.y + caret_y + caret_h - 1.0f),
        focus_border_brush_.Get(),
        1.4f);

    dc->PopAxisAlignedClip();
}

void WindowRibbonOverview::CloseAndSyncWorkflowIfChanged() noexcept {
    if (!visible_ || spaces_ == nullptr) {
        return;
    }
    const std::size_t origin_sp = opened_origin_space_;
    const bool changed = workflow_state_changed_ || (origin_sp != spaces_->ActiveSpaceIndex());
    Close();
    if (changed && callbacks_.on_commit_transition) {
        callbacks_.on_commit_transition(origin_sp, true, 0, std::nullopt);
    }
}

core::Status WindowRibbonOverview::Render() {
    if (!visible_ || spaces_ == nullptr) {
        return {};
    }
    const auto t0 = std::chrono::steady_clock::now();

    ID2D1DeviceContext* dc = surface_.BeginDraw();
    if (dc == nullptr) {
        return {};
    }

    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
    const auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();
    const bool multi_wf = workflows.Count() >= 2U;

    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    dc->SetTransform(D2D1::Matrix3x2F::Identity());

    // 1. Full-screen smoked glass tint over real-time GPU HostBackdropBrush blur
    dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, vp.width, vp.height), backdrop_tint_brush_.Get());

    // 2. Render Window Cards, Composite Spec Cards & Empty Workflow Placeholders (clipped below header bars!)
    const float top_clip_dip = filter_bar_visible_
        ? (kFilterPillYDip + kFilterPillHeightDip + 6.0f)
        : (kTopBarYDip + kTopBarHeightDip + 6.0f);
    dc->PushAxisAlignedClip(
        D2D1::RectF(0.0f, top_clip_dip, vp.width, vp.height),
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    const bool dragging_card =
        (drag_axis_ == DragAxis::MoveCardToWorkflow && drag_card_entry_idx_.has_value());
    const float wf_scroll = workflow_scroll_spring_.Value();

    // Highlight non-empty target workflow row band when dragging a card onto an adjacent/wheel-switched row
    if (dragging_card &&
        drag_drop_kind_ == CardDropTargetKind::WorkflowIndex &&
        drag_drop_wf_target_.has_value() &&
        *drag_drop_wf_target_ < wf_display_slots_.size() &&
        !wf_display_slots_[*drag_drop_wf_target_].empty()) {
        const std::size_t twf = *drag_drop_wf_target_;
        if (view_mode_ == core::OverviewViewMode::Ribbon) {
            const float rdelta = static_cast<float>(twf) - wf_scroll;
            if (std::fabs(rdelta) <= 1.30f) {
                const float top_offset = filter_bar_visible_ ? 162.0f : 118.0f;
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

    for (std::size_t wf_i = 0; wf_i < workflows.Count() && wf_i < wf_display_slots_.size(); ++wf_i) {
        if (!wf_display_slots_[wf_i].empty()) {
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

        const std::string base_name = spaces_->ActiveSpace().name_utf8 + " · " + workflows.Workflows()[wf_i].name_utf8;
        const std::wstring wname = platform::Utf8ToWide(
            is_row_drop_target ? ("松手移入 " + base_name) : (filter_query_utf8_.empty() ? (base_name + "（暂无窗口）") : "无匹配窗口"));
        dc->DrawTextW(
            wname.c_str(),
            static_cast<UINT32>(wname.size()),
            empty_format_.Get(),
            D2D1::RectF(erc.Left(), erc.Center().y + 10.0f, erc.Right(), erc.Center().y + 38.0f),
            is_row_drop_target ? text_brush_.Get() : muted_brush_.Get());
        muted_brush_->SetOpacity(0.78f);
    }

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
            const auto& primary_slot = slots_[g.entry_index];
            const bool is_grabbed_src = dragging_card &&
                ((drag_composite_id_ != 0 && g.composite_id == drag_composite_id_) ||
                 (drag_composite_id_ == 0 && !g.IsComposite() && g.entry_index == *drag_card_entry_idx_));
            const bool is_merge_target =
                dragging_card &&
                drag_drop_kind_ == CardDropTargetKind::MergeIntoCard &&
                drag_drop_card_geom_idx_.has_value() &&
                *drag_drop_card_geom_idx_ == gi;

            const float eff_op = is_grabbed_src ? (g.opacity * 0.24f) : g.opacity;
            const bool in_active_wf = (g.workflow_index == active_wf);
            const bool is_selected = !is_grabbed_src && in_active_wf && (g.filtered_slot == workflows.Workflows()[active_wf].selected_slot);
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

            if (is_merge_target) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            g.card_rect.Left() - 5.0f,
                            g.card_rect.Top() - 5.0f,
                            g.card_rect.Right() + 5.0f,
                            g.card_rect.Bottom() + 5.0f),
                        kCardRadiusDip + 4.0f,
                        kCardRadiusDip + 4.0f),
                    merge_glow_brush_.Get());
            } else if (is_selected || (in_active_wf && is_hovered)) {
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

            const bool bright_rim = is_merge_target || is_selected || (in_active_wf && is_hovered);
            ID2D1SolidColorBrush* rim = is_merge_target
                ? merge_border_brush_.Get()
                : (g.IsComposite() && bright_rim ? merge_border_brush_.Get()
                                                 : (bright_rim ? focus_border_brush_.Get() : border_brush_.Get()));
            rim->SetOpacity((bright_rim ? 0.96f : 0.28f) * eff_op);
            dc->DrawRoundedRectangle(
                crr,
                rim,
                is_merge_target ? 2.4f : (bright_rim ? 1.8f : 1.0f),
                is_grabbed_src ? dashed_stroke_.Get() : nullptr);
            rim->SetOpacity(1.0f);

            if (g.IsComposite()) {
                // Draw distinct rounded sub-wells for each pane in the 1x2 / 1+2 / 2x2 Composite Card!
                const std::size_t sub_cnt = std::min(g.member_entries.size(), g.sub_preview_rects.size());
                for (std::size_t k = 0; k < sub_cnt; ++k) {
                    const core::DipRect sub = g.sub_preview_rects[k];
                    const D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(ToD2D(sub), 8.0f, 8.0f);
                    preview_bg_brush_->SetOpacity(0.86f * eff_op);
                    dc->FillRoundedRectangle(srr, preview_bg_brush_.Get());
                    border_brush_->SetOpacity(0.28f * eff_op);
                    dc->DrawRoundedRectangle(srr, border_brush_.Get(), 0.95f);
                    border_brush_->SetOpacity(0.22f);

                    const auto& sub_slot = slots_[g.member_entries[k]];
                    if ((is_grabbed_src || !sub_slot.thumb.IsValid() || sub_slot.source_px.width <= 0) &&
                        sub_slot.icon_bmp != nullptr) {
                        constexpr float kSubIcon = 36.0f;
                        dc->DrawBitmap(
                            sub_slot.icon_bmp.Get(),
                            D2D1::RectF(
                                sub.Center().x - kSubIcon * 0.5f,
                                sub.Center().y - kSubIcon * 0.5f,
                                sub.Center().x + kSubIcon * 0.5f,
                                sub.Center().y + kSubIcon * 0.5f),
                            0.90f * eff_op,
                            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    }
                }
            } else {
                preview_bg_brush_->SetOpacity(0.84f * eff_op);
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(ToD2D(g.preview_rect), kPreviewRadiusDip, kPreviewRadiusDip),
                    preview_bg_brush_.Get());

                if ((is_grabbed_src || !primary_slot.thumb.IsValid() ||
                     primary_slot.source_px.width <= 0 || primary_slot.source_px.height <= 0) &&
                    primary_slot.icon_bmp != nullptr) {
                    constexpr float kBigIcon = 54.0f;
                    const D2D1_RECT_F birc = D2D1::RectF(
                        g.preview_rect.Center().x - kBigIcon * 0.5f,
                        g.preview_rect.Center().y - kBigIcon * 0.5f,
                        g.preview_rect.Center().x + kBigIcon * 0.5f,
                        g.preview_rect.Center().y + kBigIcon * 0.5f);
                    dc->DrawBitmap(primary_slot.icon_bmp.Get(), birc, 0.92f * eff_op, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                }
            }

            // Card Header: Icon(s) + Spec Badge (for composites) + Title
            float title_left = g.header_rect.x + 12.0f;
            if (g.IsComposite()) {
                const float icon_sz = 18.0f;
                const float iy = g.header_rect.Center().y - icon_sz * 0.5f;
                const std::size_t max_icons = std::min<std::size_t>(g.member_entries.size(), 4U);
                for (std::size_t k = 0; k < max_icons; ++k) {
                    const auto& ms = slots_[g.member_entries[k]];
                    if (ms.icon_bmp != nullptr) {
                        dc->DrawBitmap(
                            ms.icon_bmp.Get(),
                            D2D1::RectF(title_left, iy, title_left + icon_sz, iy + icon_sz),
                            eff_op,
                            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                        title_left += 14.0f;
                    }
                }
                title_left += 8.0f;

                const std::wstring wspec = platform::Utf8ToWide(core::CompositeLayoutEngine::SpecBadgeLabel(g.composite_spec));
                const float badge_w = 104.0f;
                const core::DipRect brc{title_left, g.header_rect.Center().y - 10.5f, badge_w, 21.0f};
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(brc), 10.0f, 10.0f), merge_glow_brush_.Get());
                dc->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(brc), 10.0f, 10.0f), merge_border_brush_.Get(), 0.9f);
                dc->DrawTextW(
                    wspec.c_str(),
                    static_cast<UINT32>(wspec.size()),
                    badge_text_format_.Get(),
                    ToD2D(brc),
                    merge_border_brush_.Get());
                title_left = brc.Right() + 8.0f;
            } else {
                const float icon_sz = 20.0f;
                const float iy = g.header_rect.Center().y - icon_sz * 0.5f;
                if (primary_slot.icon_bmp != nullptr) {
                    dc->DrawBitmap(
                        primary_slot.icon_bmp.Get(),
                        D2D1::RectF(title_left, iy, title_left + icon_sz, iy + icon_sz),
                        eff_op,
                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                }
                title_left += icon_sz + 8.0f;
            }

            std::string display_title = primary_slot.info.title_utf8;
            if (g.IsComposite()) {
                display_title.clear();
                for (std::size_t k = 0; k < g.member_entries.size(); ++k) {
                    if (k > 0) display_title += " + ";
                    const auto& ms = slots_[g.member_entries[k]].info;
                    display_title += !ms.process_name_utf8.empty() ? ms.process_name_utf8 : ms.title_utf8;
                }
            }

            const float actions_reserve = is_hero ? (multi_wf ? 228.0f : 164.0f) : 16.0f;
            const std::wstring wtitle = platform::Utf8ToWide(display_title);
            text_brush_->SetOpacity(0.96f * eff_op);
            dc->DrawTextW(
                wtitle.c_str(),
                static_cast<UINT32>(wtitle.size()),
                card_title_format_.Get(),
                D2D1::RectF(
                    title_left,
                    g.header_rect.Top(),
                    std::max(title_left + 32.0f, g.header_rect.Right() - actions_reserve),
                    g.header_rect.Bottom()),
                text_brush_.Get());
            text_brush_->SetOpacity(0.98f);

            if (is_hero) {
                if (multi_wf) {
                    const bool can_up = (g.workflow_index > 0);
                    const bool can_down = (g.workflow_index + 1U < workflows.Count());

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
                }

                if (g.IsComposite()) {
                    // Composite card buttons: [3]=CycleSpec / Re-align, [4]=BreakComposite (Dissolve)
                    const core::DipRect spec_rc = g.action_rects[3];
                    const bool spec_hov = is_hovered && hovered_action_ == core::CardQuickAction::CycleCompositeSpec;
                    if (spec_hov) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(spec_rc), 7.0f, 7.0f), hover_brush_.Get());
                    }
                    const wchar_t spec_g[] = L"\uE8AB";
                    dc->DrawTextW(spec_g, 1, icon_format_.Get(), ToD2D(spec_rc), spec_hov ? merge_border_brush_.Get() : muted_brush_.Get());

                    const core::DipRect brk_rc = g.action_rects[4];
                    const bool brk_hov = is_hovered && hovered_action_ == core::CardQuickAction::BreakComposite;
                    if (brk_hov) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(brk_rc), 7.0f, 7.0f), danger_hover_brush_.Get());
                    }
                    const wchar_t brk_g[] = L"\uE8DE";
                    dc->DrawTextW(brk_g, 1, icon_format_.Get(), ToD2D(brk_rc), brk_hov ? danger_text_brush_.Get() : muted_brush_.Get());
                } else {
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
                        const bool is_pinned = (kActs[ai] == core::CardQuickAction::TogglePin && primary_slot.info.is_topmost);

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
                            DrawMaximizeVectorIcon(dc, arc, primary_slot.info.is_maximized, fg);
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
    }

    dc->PopAxisAlignedClip();

    // 3A. Top Row 1: Isolated Desktop Space Switcher & Safe Target Star Capsule
    {
        core::DipRect sbar{};
        std::vector<SpaceTabLayout> stabs;
        core::DipRect add_sp_btn{};
        ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);

        const D2D1_ROUNDED_RECT sbar_rr = D2D1::RoundedRect(ToD2D(sbar), sbar.height * 0.5f, sbar.height * 0.5f);
        dc->FillRoundedRectangle(sbar_rr, pill_bg_brush_.Get());
        dc->DrawRoundedRectangle(sbar_rr, border_brush_.Get(), 1.0f);

        for (const auto& st : stabs) {
            const auto& sp_obj = spaces_->Spaces()[st.space_index];
            const bool is_active = (st.space_index == spaces_->ActiveSpaceIndex());
            const bool is_drop =
                dragging_card &&
                drag_drop_kind_ == CardDropTargetKind::SpaceIndex &&
                drag_drop_space_target_.has_value() &&
                *drag_drop_space_target_ == st.space_index;
            const bool is_hov = hovered_space_tab_.has_value() && *hovered_space_tab_ == st.space_index;

            const D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(ToD2D(st.tab_rect), 13.0f, 13.0f);
            if (is_drop || is_active) {
                dc->FillRoundedRectangle(trr, tab_active_bg_brush_.Get());
                dc->DrawRoundedRectangle(trr, focus_border_brush_.Get(), is_drop ? 2.0f : 1.15f);
            } else if (is_hov) {
                dc->FillRoundedRectangle(trr, hover_brush_.Get());
            }

            // Safe Target Star (★ = current Panic Switch target; click ☆ on any space to promote it!)
            const bool star_hov = hovered_space_star_.has_value() && *hovered_space_star_ == st.space_index;
            if (star_hov) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st.star_rect), 6.0f, 6.0f), hover_brush_.Get());
            }
            DrawStarVectorIcon(
                dc,
                gfx_->D2DFactory(),
                st.star_rect,
                sp_obj.is_safe_target,
                (sp_obj.is_safe_target || star_hov) ? safe_star_brush_.Get() : muted_brush_.Get());

            const bool is_renaming_this_space =
                (renaming_kind_ == RenameTabKind::Space && renaming_index_ == st.space_index);

            if (is_renaming_this_space) {
                DrawInlineRenameLabel(dc, st.label_rect, st.edit_box_rect);
            } else {
                const std::wstring wsname = platform::Utf8ToWide(sp_obj.name_utf8);
                dc->DrawTextW(
                    wsname.c_str(),
                    static_cast<UINT32>(wsname.size()),
                    tab_text_format_.Get(),
                    ToD2D(st.label_rect),
                    (is_active || is_drop) ? text_brush_.Get() : muted_brush_.Get());
            }

            if (st.show_close) {
                const bool chov = hovered_space_close_.has_value() && *hovered_space_close_ == st.space_index;
                if (chov) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(st.close_rect), 6.0f, 6.0f), danger_hover_brush_.Get());
                }
                const wchar_t xg[] = L"\uE711";
                dc->DrawTextW(xg, 1, icon_format_.Get(), ToD2D(st.close_rect), chov ? danger_text_brush_.Get() : muted_brush_.Get());
            }
        }

        if (add_sp_btn.width > 1.0f) {
            const bool sp_add_drop =
                dragging_card && (drag_drop_kind_ == CardDropTargetKind::CreateNewSpace);
            const D2D1_ROUNDED_RECT arr = D2D1::RoundedRect(ToD2D(add_sp_btn), 13.0f, 13.0f);
            if (sp_add_drop) {
                dc->FillRoundedRectangle(arr, tab_active_bg_brush_.Get());
                dc->DrawRoundedRectangle(arr, focus_border_brush_.Get(), 2.0f);
            } else if (hover_add_space_btn_) {
                dc->FillRoundedRectangle(arr, hover_brush_.Get());
            }
            const wchar_t add_txt[] = L"+ 新桌面";
            dc->DrawTextW(
                add_txt,
                static_cast<UINT32>(std::char_traits<wchar_t>::length(add_txt)),
                badge_text_format_.Get(),
                ToD2D(add_sp_btn),
                (sp_add_drop || hover_add_space_btn_) ? focus_border_brush_.Get() : muted_brush_.Get());
        }
    }

    // 3B. Top Row 2: Workflow Strip (Workflow Tabs + "+" Add + Search + Grid Toggle)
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

            const D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(ToD2D(tl.tab_rect), 14.0f, 14.0f);
            if (is_drop_target || is_active) {
                dc->FillRoundedRectangle(trr, tab_active_bg_brush_.Get());
                dc->DrawRoundedRectangle(trr, focus_border_brush_.Get(), is_drop_target ? 2.0f : 1.15f);
            } else if (is_hov) {
                dc->FillRoundedRectangle(trr, hover_brush_.Get());
            }

            const bool is_renaming_this_wf =
                (renaming_kind_ == RenameTabKind::Workflow && renaming_index_ == tl.workflow_index);

            if (is_renaming_this_wf) {
                DrawInlineRenameLabel(dc, tl.label_rect, tl.edit_box_rect);
            } else {
                const std::wstring wlabel = platform::Utf8ToWide(workflows.Workflows()[tl.workflow_index].name_utf8);
                dc->DrawTextW(
                    wlabel.c_str(),
                    static_cast<UINT32>(wlabel.size()),
                    tab_text_format_.Get(),
                    ToD2D(tl.label_rect),
                    (is_active || is_drop_target) ? text_brush_.Get() : muted_brush_.Get());
            }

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
            const D2D1_ROUNDED_RECT add_rr = D2D1::RoundedRect(ToD2D(add_btn), 14.0f, 14.0f);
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

        const float div_x = search_btn.x - 7.0f;
        dc->DrawLine(
            D2D1::Point2F(div_x, bar.y + 9.0f),
            D2D1::Point2F(div_x, bar.Bottom() - 9.0f),
            border_brush_.Get(),
            0.8f);

        if (hover_search_btn_ || filter_bar_visible_) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(search_btn), 14.0f, 14.0f), hover_brush_.Get());
        }
        const wchar_t search_g[] = L"\uE721";
        dc->DrawTextW(search_g, 1, icon_format_.Get(), ToD2D(search_btn), filter_bar_visible_ ? focus_border_brush_.Get() : text_brush_.Get());

        if (hover_mode_btn_) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(mode_btn), 14.0f, 14.0f), hover_brush_.Get());
        }
        const wchar_t mode_g[] = {view_mode_ == core::OverviewViewMode::Ribbon ? L'\uF0E2' : L'\uE8A9', L'\0'};
        dc->DrawTextW(mode_g, 1, icon_format_.Get(), ToD2D(mode_btn), text_brush_.Get());
    }

    // 4. On-Demand Minimal Filter Pill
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

    // 5. Lifted Floating Window Card Ghost (with live DWM thumbnail & merge / space / workflow drop badge)
    if (dragging_card && *drag_card_entry_idx_ < slots_.size()) {
        const auto& slot = slots_[*drag_card_entry_idx_];
        const core::DipRect grc = DragGhostCardRect();
        const core::DipRect gprev = DragGhostPreviewRect();
        const bool is_merge_drop = (drag_drop_kind_ == CardDropTargetKind::MergeIntoCard);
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
            is_merge_drop ? merge_border_brush_.Get() : (has_valid_drop ? focus_border_brush_.Get() : border_brush_.Get()),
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

        std::string badge_utf8 = "拖至另一卡片合成分屏 · 拖至顶栏移桌面/工作流";
        if (drag_drop_kind_ == CardDropTargetKind::MergeIntoCard &&
            drag_drop_card_geom_idx_.has_value() &&
            *drag_drop_card_geom_idx_ < card_geoms_.size()) {
            const std::size_t next_cnt = card_geoms_[*drag_drop_card_geom_idx_].member_entries.size() + 1U;
            const auto next_spec = core::CompositeLayoutEngine::DefaultSpecForCount(next_cnt);
            badge_utf8 = std::string("松手合成为 ") + std::string(core::CompositeLayoutEngine::SpecBadgeLabel(next_spec));
        } else if (drag_drop_kind_ == CardDropTargetKind::CreateNewSpace) {
            badge_utf8 = "+ 松手新建隔离桌面并移入";
        } else if (drag_drop_kind_ == CardDropTargetKind::SpaceIndex &&
                   drag_drop_space_target_.has_value() &&
                   *drag_drop_space_target_ < spaces_->Count()) {
            badge_utf8 = "松手移入隔离桌面：" + spaces_->Spaces()[*drag_drop_space_target_].name_utf8;
        } else if (drag_drop_kind_ == CardDropTargetKind::CreateNewWorkflow) {
            badge_utf8 = "+ 松手新建工作流并移入";
        } else if (drag_drop_kind_ == CardDropTargetKind::WorkflowIndex &&
                   drag_drop_wf_target_.has_value() &&
                   *drag_drop_wf_target_ < workflows.Count()) {
            badge_utf8 = "松手移入 " + workflows.Workflows()[*drag_drop_wf_target_].name_utf8;
        }

        const std::wstring wbadge = platform::Utf8ToWide(badge_utf8);
        dc->DrawTextW(
            wbadge.c_str(),
            static_cast<UINT32>(wbadge.size()),
            badge_text_format_.Get(),
            D2D1::RectF(grc.x + 6.0f, gprev.Bottom() + 2.0f, grc.Right() - 6.0f, grc.Bottom() - 2.0f),
            is_merge_drop ? merge_border_brush_.Get() : (has_valid_drop ? focus_border_brush_.Get() : muted_brush_.Get()));
    }

    // 6. Bottom Minimal Horizontal Pagination Dots (active workflow display slots)
    if (view_mode_ == core::OverviewViewMode::Ribbon &&
        active_wf < wf_display_slots_.size() &&
        wf_display_slots_[active_wf].size() >= 2U) {
        const std::size_t n = wf_display_slots_[active_wf].size();
        const std::size_t sel = workflows.Workflows()[active_wf].selected_slot;
        constexpr float kDot = 7.0f;
        constexpr float kActiveW = 24.0f;
        constexpr float kGap = 8.0f;
        const float total_w = static_cast<float>(n - 1U) * (kDot + kGap) + kActiveW;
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

    // 7. Right-Edge Minimal Vertical Workflow Pagination Dots
    if (multi_wf) {
        const std::size_t n = workflows.Count();
        constexpr float kDot = 7.0f;
        constexpr float kActiveH = 24.0f;
        constexpr float kGap = 8.0f;
        const float total_h = static_cast<float>(n - 1U) * (kDot + kGap) + kActiveH;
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

    // 8. Modal Confirmation Dialog before Closing Any Isolated Desktop
    if (pending_delete_space_idx_.has_value() && *pending_delete_space_idx_ < spaces_->Count()) {
        const auto& target_sp = spaces_->Spaces()[*pending_delete_space_idx_];

        // Darkened full-viewport modal scrim
        shadow_brush_->SetOpacity(0.64f);
        dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, vp.width, vp.height), shadow_brush_.Get());

        core::DipRect mcard{};
        core::DipRect cancel_btn{};
        core::DipRect confirm_btn{};
        ComputeDeleteConfirmModalLayout(mcard, cancel_btn, confirm_btn);

        for (int layer = 4; layer >= 1; --layer) {
            const float sp = static_cast<float>(layer) * 4.5f;
            const float yo = static_cast<float>(layer) * 3.2f + 4.0f;
            shadow_brush_->SetOpacity(0.20f);
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(mcard.Left() - sp, mcard.Top() - sp + yo, mcard.Right() + sp, mcard.Bottom() + sp + yo),
                    20.0f + sp * 0.35f,
                    20.0f + sp * 0.35f),
                shadow_brush_.Get());
        }
        shadow_brush_->SetOpacity(0.22f);

        pill_bg_brush_->SetOpacity(0.97f);
        const D2D1_ROUNDED_RECT mrr = D2D1::RoundedRect(ToD2D(mcard), 20.0f, 20.0f);
        dc->FillRoundedRectangle(mrr, pill_bg_brush_.Get());
        dc->DrawRoundedRectangle(mrr, danger_text_brush_.Get(), 1.35f);
        pill_bg_brush_->SetOpacity(0.78f);

        const std::string title_utf8 = std::format("确认关闭「{}」？", target_sp.name_utf8);
        const std::wstring wtitle = platform::Utf8ToWide(title_utf8);
        dc->DrawTextW(
            wtitle.c_str(),
            static_cast<UINT32>(wtitle.size()),
            empty_format_.Get(),
            D2D1::RectF(mcard.x + 24.0f, mcard.y + 22.0f, mcard.Right() - 24.0f, mcard.y + 56.0f),
            text_brush_.Get());

        const std::wstring wdesc = target_sp.IsPrimarySystemDesktop()
            ? L"关闭后将关闭该桌面的所有窗口与大文件夹视图（系统桌面原文件保留），绝不会合并到其他桌面。"
            : L"关闭后将关闭该桌面的所有窗口，大文件夹将被移除，专属文件移入回收站，绝不会合并到其他桌面。";
        dc->DrawTextW(
            wdesc.c_str(),
            static_cast<UINT32>(wdesc.size()),
            modal_body_format_.Get(),
            D2D1::RectF(mcard.x + 28.0f, mcard.y + 62.0f, mcard.Right() - 28.0f, mcard.Bottom() - 66.0f),
            muted_brush_.Get());

        // Cancel button
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(ToD2D(cancel_btn), 11.0f, 11.0f);
        dc->FillRoundedRectangle(crr, hover_confirm_cancel_ ? hover_brush_.Get() : card_bg_brush_.Get());
        dc->DrawRoundedRectangle(crr, border_brush_.Get(), 1.0f);
        const wchar_t cancel_txt[] = L"取消 (Esc)";
        dc->DrawTextW(
            cancel_txt,
            static_cast<UINT32>(std::char_traits<wchar_t>::length(cancel_txt)),
            tab_text_format_.Get(),
            ToD2D(cancel_btn),
            text_brush_.Get());

        // Confirm Close button
        const D2D1_ROUNDED_RECT okrr = D2D1::RoundedRect(ToD2D(confirm_btn), 11.0f, 11.0f);
        danger_solid_brush_->SetOpacity(hover_confirm_ok_ ? 1.0f : 0.86f);
        dc->FillRoundedRectangle(okrr, danger_solid_brush_.Get());
        dc->DrawRoundedRectangle(okrr, danger_text_brush_.Get(), hover_confirm_ok_ ? 1.5f : 1.0f);
        const wchar_t ok_txt[] = L"确认关闭";
        dc->DrawTextW(
            ok_txt,
            static_cast<UINT32>(std::char_traits<wchar_t>::length(ok_txt)),
            tab_text_format_.Get(),
            ToD2D(confirm_btn),
            text_brush_.Get());
    }

    auto st = surface_.EndDrawAndPresent(false);
    SyncThumbnails();
    dirty_ = false;

    const auto t1 = std::chrono::steady_clock::now();
    last_render_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return st;
}

void WindowRibbonOverview::SelectWorkflow(std::size_t wf_idx, bool animate_vertical) noexcept {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();
    if (workflows.Count() == 0) {
        return;
    }
    const std::size_t clamped = std::min(wf_idx, workflows.Count() - 1U);
    const std::size_t prev = workflows.ActiveIndex();
    if (prev < workflows.Count()) {
        workflows.Workflows()[prev].scroll_pos = scroll_spring_.Value();
    }
    if (clamped != prev) {
        workflow_state_changed_ = true;
    }
    workflows.SetActiveIndex(clamped);

    if (animate_vertical) {
        workflow_scroll_spring_.SetTarget(static_cast<float>(clamped));
    } else {
        workflow_scroll_spring_.SnapTo(static_cast<float>(clamped));
    }

    const float next_h = workflows.Workflows()[clamped].scroll_pos;
    scroll_spring_.SnapTo(next_h);
    hovered_card_.reset();
    hovered_action_ = core::CardQuickAction::None;
    RecomputeCardGeometries();
    dirty_ = true;
}

void WindowRibbonOverview::StepWorkflow(int delta) noexcept {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();
    if (workflows.Count() < 2U) {
        return;
    }
    const int n = static_cast<int>(workflows.Count());
    const int next = std::clamp(static_cast<int>(workflows.ActiveIndex()) + delta, 0, n - 1);
    SelectWorkflow(static_cast<std::size_t>(next), true);
}

void WindowRibbonOverview::AddNewWorkflow() {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();
    if (workflows.Count() >= kMaxWorkflows) {
        return;
    }
    const std::size_t new_idx = workflows.AddWorkflow();
    workflows.SetActiveIndex(new_idx);
    workflow_state_changed_ = true;
    RebuildFilterAndLayout(true, false);
    if (callbacks_.on_state_mutated) {
        callbacks_.on_state_mutated();
    }
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::DeleteWorkflow(std::size_t wf_idx) {
    if (spaces_ == nullptr) return;
    if (!ActiveWorkflows().RemoveWorkflow(wf_idx)) {
        return;
    }
    workflow_state_changed_ = true;
    hovered_wf_tab_.reset();
    hovered_wf_close_.reset();
    RebuildFilterAndLayout(true, false);
    if (callbacks_.on_state_mutated) {
        callbacks_.on_state_mutated();
    }
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::MoveDraggedSelectionToWorkflow(std::size_t target_wf_idx) {
    if (spaces_ == nullptr || !drag_card_entry_idx_.has_value()) {
        return;
    }
    const std::size_t entry_idx = *drag_card_entry_idx_;
    if (entry_idx >= card_entries_.size()) {
        return;
    }

    bool moved = false;
    if (drag_composite_id_ != 0) {
        moved = ActiveWorkflows().MoveCompositeToWorkflow(drag_composite_id_, target_wf_idx);
    } else {
        moved = ActiveWorkflows().MoveWindowToWorkflow(card_entries_[entry_idx].native_id, target_wf_idx);
    }

    if (moved) {
        workflow_state_changed_ = true;
        hovered_card_.reset();
        hovered_action_ = core::CardQuickAction::None;
        RebuildFilterAndLayout(false, false);
        if (callbacks_.on_state_mutated) {
            callbacks_.on_state_mutated();
        }
        dirty_ = true;
        (void)Render();
    }
}

void WindowRibbonOverview::MoveDraggedSelectionToSpace(std::size_t target_space_idx) {
    if (spaces_ == nullptr || !drag_card_entry_idx_.has_value()) {
        return;
    }
    const std::size_t entry_idx = *drag_card_entry_idx_;
    if (entry_idx >= card_entries_.size()) {
        return;
    }

    if (spaces_->MoveWindowToSpace(card_entries_[entry_idx].native_id, target_space_idx)) {
        workflow_state_changed_ = true;
        hovered_card_.reset();
        hovered_action_ = core::CardQuickAction::None;
        RebuildFilterAndLayout(false, false);
        if (callbacks_.on_state_mutated) {
            callbacks_.on_state_mutated();
        }
        dirty_ = true;
        (void)Render();
    }
}

void WindowRibbonOverview::MergeDraggedCardOntoCard(std::size_t target_card_geom_idx) {
    if (spaces_ == nullptr || !drag_card_entry_idx_.has_value() ||
        target_card_geom_idx >= card_geoms_.size()) {
        return;
    }
    const std::size_t src_entry = *drag_card_entry_idx_;
    const auto& dst_geom = card_geoms_[target_card_geom_idx];
    if (src_entry >= card_entries_.size() || dst_geom.entry_index >= card_entries_.size()) {
        return;
    }

    const std::uint64_t anchor_wid = card_entries_[dst_geom.entry_index].native_id;
    const std::uint64_t incoming_wid = card_entries_[src_entry].native_id;

    suppress_deactivate_close_ = true;
    const auto new_cid = ActiveWorkflows().MergeWindowsIntoComposite(
        dst_geom.workflow_index,
        anchor_wid,
        incoming_wid);

    if (new_cid.has_value()) {
        workflow_state_changed_ = true;
        if (callbacks_.on_snap_composite_preview) {
            callbacks_.on_snap_composite_preview(*new_cid);
        }
        // Refresh live thumbnail source dimensions now that panes snapped to 1x2 / 1+2 / 2x2!
        for (auto& s : slots_) {
            if (s.thumb.IsValid()) {
                s.source_px = s.thumb.QuerySourceSize();
            }
        }
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(hwnd_);

        hovered_card_.reset();
        hovered_action_ = core::CardQuickAction::None;
        RebuildFilterAndLayout(false, false);
        if (callbacks_.on_state_mutated) {
            callbacks_.on_state_mutated();
        }
    }
    suppress_deactivate_close_ = false;
    dirty_ = true;
    (void)Render();
}

void WindowRibbonOverview::SelectSlot(std::size_t slot, bool animate_scroll) noexcept {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();
    if (active_wf >= wf_display_slots_.size() || wf_display_slots_[active_wf].empty()) {
        return;
    }
    const std::size_t clamped = std::min(slot, wf_display_slots_[active_wf].size() - 1U);
    workflows.Workflows()[active_wf].selected_slot = clamped;
    if (animate_scroll) {
        scroll_spring_.SetTarget(static_cast<float>(clamped));
    } else {
        scroll_spring_.SnapTo(static_cast<float>(clamped));
        workflows.Workflows()[active_wf].scroll_pos = static_cast<float>(clamped);
    }
    dirty_ = true;
}

void WindowRibbonOverview::StepSelection(int delta) noexcept {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();
    if (active_wf >= wf_display_slots_.size() || wf_display_slots_[active_wf].empty()) {
        return;
    }
    const int n = static_cast<int>(wf_display_slots_[active_wf].size());
    const int cur = static_cast<int>(workflows.Workflows()[active_wf].selected_slot);
    const int next = std::clamp(cur + delta, 0, n - 1);
    SelectSlot(static_cast<std::size_t>(next), true);
}

void WindowRibbonOverview::HandleWheelInput(int delta, bool horizontal) noexcept {
    if (delta == 0 || spaces_ == nullptr) {
        return;
    }

    auto& workflows = ActiveWorkflows();
    const bool dragging_card =
        (drag_axis_ == DragAxis::MoveCardToWorkflow && drag_card_entry_idx_.has_value());
    if (dragging_card && (horizontal || workflows.Count() < 2U)) {
        return;
    }

    const bool shift_held = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool switch_workflow_axis =
        dragging_card || (!horizontal && !shift_held && workflows.Count() >= 2U);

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
    if (spaces_ == nullptr) return;
    ActiveWorkflows().SetActiveIndex(wf_idx);
    const std::size_t origin_sp = opened_origin_space_;
    Close();
    if (callbacks_.on_commit_transition) {
        callbacks_.on_commit_transition(origin_sp, true, 0, std::nullopt);
    }
}

void WindowRibbonOverview::ActivateSelectedWindow() noexcept {
    if (spaces_ == nullptr) return;
    auto& workflows = ActiveWorkflows();
    const std::size_t active_wf = workflows.ActiveIndex();
    if (active_wf >= wf_display_slots_.size() || wf_display_slots_[active_wf].empty()) {
        ActivateEmptyWorkflow(active_wf);
        return;
    }

    const std::size_t sel = std::min(
        workflows.Workflows()[active_wf].selected_slot,
        wf_display_slots_[active_wf].size() - 1U);
    const auto& chosen_slot = wf_display_slots_[active_wf][sel];
    if (chosen_slot.entry_indices.empty() || chosen_slot.entry_indices.front() >= slots_.size()) {
        CloseAndSyncWorkflowIfChanged();
        return;
    }

    const std::size_t origin_sp = opened_origin_space_;
    const bool changed = workflow_state_changed_ || (origin_sp != spaces_->ActiveSpaceIndex());
    const std::uint64_t focus_wid = card_entries_[chosen_slot.entry_indices.front()].native_id;
    const std::optional<std::uint32_t> comp_id = chosen_slot.IsComposite()
        ? std::optional<std::uint32_t>{chosen_slot.composite_id}
        : std::nullopt;

    Close();
    if (callbacks_.on_commit_transition) {
        callbacks_.on_commit_transition(origin_sp, changed, focus_wid, comp_id);
    }
}

void WindowRibbonOverview::ExecuteQuickAction(std::size_t card_idx, core::CardQuickAction action) {
    if (spaces_ == nullptr || card_idx >= card_geoms_.size()) {
        return;
    }
    auto& workflows = ActiveWorkflows();
    const auto g = card_geoms_[card_idx];
    const std::size_t entry_idx = g.entry_index;
    const std::size_t card_wf = g.workflow_index;
    if (entry_idx >= slots_.size()) {
        return;
    }

    if (action == core::CardQuickAction::MoveUpWorkflow) {
        if (card_wf > 0) {
            if (g.IsComposite()) {
                (void)workflows.MoveCompositeToWorkflow(g.composite_id, card_wf - 1U);
            } else {
                (void)workflows.MoveWindowToWorkflow(card_entries_[entry_idx].native_id, card_wf - 1U);
            }
            workflow_state_changed_ = true;
            RebuildFilterAndLayout(false, false);
            if (callbacks_.on_state_mutated) callbacks_.on_state_mutated();
            dirty_ = true;
            (void)Render();
        }
        return;
    }
    if (action == core::CardQuickAction::MoveDownWorkflow) {
        if (card_wf + 1U < workflows.Count()) {
            if (g.IsComposite()) {
                (void)workflows.MoveCompositeToWorkflow(g.composite_id, card_wf + 1U);
            } else {
                (void)workflows.MoveWindowToWorkflow(card_entries_[entry_idx].native_id, card_wf + 1U);
            }
            workflow_state_changed_ = true;
            RebuildFilterAndLayout(false, false);
            if (callbacks_.on_state_mutated) callbacks_.on_state_mutated();
            dirty_ = true;
            (void)Render();
        }
        return;
    }

    if (action == core::CardQuickAction::CycleCompositeSpec && g.IsComposite()) {
        suppress_deactivate_close_ = true;
        if (workflows.ToggleTwoPaneOrientation(g.composite_id)) {
            if (callbacks_.on_snap_composite_preview) {
                callbacks_.on_snap_composite_preview(g.composite_id);
            }
            for (std::size_t mi : g.member_entries) {
                if (mi < slots_.size() && slots_[mi].thumb.IsValid()) {
                    slots_[mi].source_px = slots_[mi].thumb.QuerySourceSize();
                }
            }
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(hwnd_);
            RebuildFilterAndLayout(false, false);
        }
        suppress_deactivate_close_ = false;
        dirty_ = true;
        (void)Render();
        return;
    }

    if (action == core::CardQuickAction::BreakComposite && g.IsComposite()) {
        if (workflows.BreakComposite(g.composite_id)) {
            hovered_card_.reset();
            hovered_action_ = core::CardQuickAction::None;
            RebuildFilterAndLayout(false, false);
            if (callbacks_.on_state_mutated) callbacks_.on_state_mutated();
            dirty_ = true;
            (void)Render();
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
            (void)spaces_->ReconcileAllWindows(card_entries_);
            hovered_card_.reset();
            hovered_action_ = core::CardQuickAction::None;
            RebuildFilterAndLayout(false, false);
            if (callbacks_.on_state_mutated) callbacks_.on_state_mutated();
            break;

        case core::CardQuickAction::MoveUpWorkflow:
        case core::CardQuickAction::MoveDownWorkflow:
        case core::CardQuickAction::CycleCompositeSpec:
        case core::CardQuickAction::BreakComposite:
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
    if (spaces_ == nullptr) {
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    try {
        // Intercept all input when the "Confirm Close Desktop" modal is open!
        if (pending_delete_space_idx_.has_value()) {
            switch (msg) {
                case WM_ACTIVATE:
                    if (LOWORD(wp) == WA_INACTIVE && visible_ && !suppress_deactivate_close_) {
                        pending_delete_space_idx_.reset();
                        CloseAndSyncWorkflowIfChanged();
                    }
                    return 0;

                case WM_KEYDOWN:
                    if (wp == VK_ESCAPE) {
                        pending_delete_space_idx_.reset();
                        hover_confirm_cancel_ = false;
                        hover_confirm_ok_ = false;
                        dirty_ = true;
                        (void)Render();
                    } else if (wp == VK_RETURN) {
                        const std::size_t idx = *pending_delete_space_idx_;
                        DeleteSpaceInOverview(idx);
                    }
                    return 0;

                case WM_CHAR:
                case WM_MOUSEWHEEL:
                case WM_MOUSEHWHEEL:
                case WM_LBUTTONDOWN:
                    return 0;

                case WM_RBUTTONUP:
                    pending_delete_space_idx_.reset();
                    hover_confirm_cancel_ = false;
                    hover_confirm_ok_ = false;
                    dirty_ = true;
                    (void)Render();
                    return 0;

                case WM_MOUSEMOVE: {
                    const core::DipPoint pt = core::ToDip(
                        core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                        surface_.DpiScale());
                    core::DipRect mcard{};
                    core::DipRect cancel_btn{};
                    core::DipRect confirm_btn{};
                    ComputeDeleteConfirmModalLayout(mcard, cancel_btn, confirm_btn);
                    const bool hc = cancel_btn.Contains(pt);
                    const bool ho = confirm_btn.Contains(pt);
                    if (hc != hover_confirm_cancel_ || ho != hover_confirm_ok_) {
                        hover_confirm_cancel_ = hc;
                        hover_confirm_ok_ = ho;
                        dirty_ = true;
                        (void)Render();
                    }
                    return 0;
                }

                case WM_LBUTTONUP: {
                    const core::DipPoint pt = core::ToDip(
                        core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                        surface_.DpiScale());
                    core::DipRect mcard{};
                    core::DipRect cancel_btn{};
                    core::DipRect confirm_btn{};
                    ComputeDeleteConfirmModalLayout(mcard, cancel_btn, confirm_btn);
                    if (confirm_btn.Contains(pt)) {
                        const std::size_t idx = *pending_delete_space_idx_;
                        DeleteSpaceInOverview(idx);
                    } else if (cancel_btn.Contains(pt) || !mcard.Contains(pt)) {
                        pending_delete_space_idx_.reset();
                        hover_confirm_cancel_ = false;
                        hover_confirm_ok_ = false;
                        dirty_ = true;
                        (void)Render();
                    }
                    return 0;
                }

                default:
                    break;
            }
        }

        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE && visible_ && !suppress_deactivate_close_) {
                    FinishInlineTabRename(true);
                    CloseAndSyncWorkflowIfChanged();
                }
                return 0;

            case WM_IME_STARTCOMPOSITION:
                if (renaming_kind_ != RenameTabKind::None) {
                    UpdateRenameImeWindowPos();
                    return 0;
                }
                break;

            case WM_IME_COMPOSITION:
                if (renaming_kind_ != RenameTabKind::None) {
                    UpdateRenameImeWindowPos();
                    if (HIMC himc = ImmGetContext(hwnd_); himc != nullptr) {
                        if ((lp & GCS_RESULTSTR) != 0) {
                            const LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
                            if (bytes > 0) {
                                std::wstring res(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                                ImmGetCompositionStringW(himc, GCS_RESULTSTR, res.data(), static_cast<DWORD>(bytes));
                                if (rename_select_all_) {
                                    rename_buffer_w_.clear();
                                    rename_caret_pos_ = 0;
                                    rename_select_all_ = false;
                                }
                                rename_caret_pos_ = std::min(rename_caret_pos_, rename_buffer_w_.size());
                                if (rename_buffer_w_.size() < 24U) {
                                    const std::size_t room = 24U - rename_buffer_w_.size();
                                    if (res.size() > room) res.resize(room);
                                    rename_buffer_w_.insert(rename_caret_pos_, res);
                                    rename_caret_pos_ += res.size();
                                }
                            }
                            rename_ime_comp_w_.clear();
                        }
                        if ((lp & GCS_COMPSTR) != 0) {
                            const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                            if (bytes > 0) {
                                if (rename_select_all_) {
                                    rename_buffer_w_.clear();
                                    rename_caret_pos_ = 0;
                                    rename_select_all_ = false;
                                }
                                rename_ime_comp_w_.assign(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                                ImmGetCompositionStringW(himc, GCS_COMPSTR, rename_ime_comp_w_.data(), static_cast<DWORD>(bytes));
                            } else {
                                rename_ime_comp_w_.clear();
                            }
                        }
                        (void)ImmReleaseContext(hwnd_, himc);
                    }
                    dirty_ = true;
                    (void)Render();
                    return 0;
                }
                break;

            case WM_IME_ENDCOMPOSITION:
                if (renaming_kind_ != RenameTabKind::None) {
                    rename_ime_comp_w_.clear();
                    dirty_ = true;
                    (void)Render();
                    return 0;
                }
                break;

            case WM_KEYDOWN: {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                auto& workflows = ActiveWorkflows();

                if (renaming_kind_ != RenameTabKind::None) {
                    if (wp == VK_PROCESSKEY) {
                        break; // Let Windows IME handle active Pinyin composition keys
                    }
                    switch (wp) {
                        case VK_RETURN:
                            FinishInlineTabRename(true);
                            return 0;
                        case VK_ESCAPE:
                            FinishInlineTabRename(false);
                            return 0;
                        case VK_BACK:
                            if (rename_select_all_) {
                                rename_buffer_w_.clear();
                                rename_caret_pos_ = 0;
                                rename_select_all_ = false;
                            } else if (rename_caret_pos_ > 0 && rename_caret_pos_ <= rename_buffer_w_.size()) {
                                std::size_t step = 1U;
                                if (rename_caret_pos_ >= 2U &&
                                    rename_buffer_w_[rename_caret_pos_ - 1U] >= 0xDC00 &&
                                    rename_buffer_w_[rename_caret_pos_ - 1U] <= 0xDFFF) {
                                    step = 2U;
                                }
                                rename_buffer_w_.erase(rename_caret_pos_ - step, step);
                                rename_caret_pos_ -= step;
                            }
                            dirty_ = true;
                            (void)Render();
                            return 0;
                        case VK_DELETE:
                            if (rename_select_all_) {
                                rename_buffer_w_.clear();
                                rename_caret_pos_ = 0;
                                rename_select_all_ = false;
                            } else if (rename_caret_pos_ < rename_buffer_w_.size()) {
                                std::size_t step = 1U;
                                if (rename_caret_pos_ + 1U < rename_buffer_w_.size() &&
                                    rename_buffer_w_[rename_caret_pos_] >= 0xD800 &&
                                    rename_buffer_w_[rename_caret_pos_] <= 0xDBFF) {
                                    step = 2U;
                                }
                                rename_buffer_w_.erase(rename_caret_pos_, step);
                            }
                            dirty_ = true;
                            (void)Render();
                            return 0;
                        case VK_LEFT:
                            if (rename_select_all_) {
                                rename_select_all_ = false;
                                rename_caret_pos_ = 0;
                            } else if (rename_caret_pos_ > 0) {
                                --rename_caret_pos_;
                            }
                            dirty_ = true;
                            (void)Render();
                            return 0;
                        case VK_RIGHT:
                            if (rename_select_all_) {
                                rename_select_all_ = false;
                                rename_caret_pos_ = rename_buffer_w_.size();
                            } else if (rename_caret_pos_ < rename_buffer_w_.size()) {
                                ++rename_caret_pos_;
                            }
                            dirty_ = true;
                            (void)Render();
                            return 0;
                        case VK_HOME:
                            rename_select_all_ = false;
                            rename_caret_pos_ = 0;
                            dirty_ = true;
                            (void)Render();
                            return 0;
                        case VK_END:
                            rename_select_all_ = false;
                            rename_caret_pos_ = rename_buffer_w_.size();
                            dirty_ = true;
                            (void)Render();
                            return 0;
                        case 'A':
                            if (ctrl) {
                                rename_select_all_ = true;
                                rename_caret_pos_ = rename_buffer_w_.size();
                                dirty_ = true;
                                (void)Render();
                            }
                            return 0;
                        case 'V':
                            if (ctrl && OpenClipboard(hwnd_)) {
                                if (HANDLE hdata = GetClipboardData(CF_UNICODETEXT); hdata != nullptr) {
                                    if (const auto* wptr = static_cast<const wchar_t*>(GlobalLock(hdata)); wptr != nullptr) {
                                        std::wstring clip(wptr);
                                        GlobalUnlock(hdata);
                                        std::erase_if(clip, [](wchar_t c) { return c == L'\r' || c == L'\n' || c == L'\t'; });
                                        if (rename_select_all_) {
                                            rename_buffer_w_.clear();
                                            rename_caret_pos_ = 0;
                                            rename_select_all_ = false;
                                        }
                                        if (rename_buffer_w_.size() < 24U && !clip.empty()) {
                                            const std::size_t room = 24U - rename_buffer_w_.size();
                                            if (clip.size() > room) clip.resize(room);
                                            rename_buffer_w_.insert(rename_caret_pos_, clip);
                                            rename_caret_pos_ += clip.size();
                                        }
                                        dirty_ = true;
                                        (void)Render();
                                    }
                                }
                                CloseClipboard();
                            }
                            return 0;
                        default:
                            return 0;
                    }
                }

                switch (wp) {
                    case VK_ESCAPE:
                        if (pointer_down_) {
                            pointer_down_ = false;
                            drag_axis_ = DragAxis::None;
                            drag_drop_kind_ = CardDropTargetKind::None;
                            drag_drop_wf_target_.reset();
                            drag_drop_space_target_.reset();
                            drag_drop_card_geom_idx_.reset();
                            drag_card_entry_idx_.reset();
                            drag_composite_id_ = 0;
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
                        if (ctrl && spaces_->ActiveSpaceIndex() > 0U) {
                            SelectSpaceInOverview(spaces_->ActiveSpaceIndex() - 1U);
                        } else {
                            StepSelection(-1);
                            (void)Render();
                        }
                        return 0;

                    case VK_RIGHT:
                        if (ctrl && spaces_->ActiveSpaceIndex() + 1U < spaces_->Count()) {
                            SelectSpaceInOverview(spaces_->ActiveSpaceIndex() + 1U);
                        } else {
                            StepSelection(+1);
                            (void)Render();
                        }
                        return 0;

                    case VK_TAB:
                        StepSelection(shift ? -1 : +1);
                        (void)Render();
                        return 0;

                    case 'N':
                        if (ctrl && shift) {
                            AddNewSpaceInOverview();
                            return 0;
                        }
                        if (ctrl) {
                            AddNewWorkflow();
                            return 0;
                        }
                        break;

                    case VK_BACK:
                        if (ctrl && !filter_bar_visible_ && workflows.Count() >= 2U) {
                            DeleteWorkflow(workflows.ActiveIndex());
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

                    case VK_F2:
                        if (shift) {
                            BeginInlineTabRename(RenameTabKind::Workflow, workflows.ActiveIndex());
                        } else {
                            BeginInlineTabRename(RenameTabKind::Space, spaces_->ActiveSpaceIndex());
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
                if (renaming_kind_ != RenameTabKind::None) {
                    if (ch >= 0x20 && ch != 0x7F && (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
                        if (rename_select_all_) {
                            rename_buffer_w_.clear();
                            rename_caret_pos_ = 0;
                            rename_select_all_ = false;
                        }
                        if (rename_buffer_w_.size() < 24U) {
                            rename_caret_pos_ = std::min(rename_caret_pos_, rename_buffer_w_.size());
                            rename_buffer_w_.insert(rename_caret_pos_, 1U, ch);
                            ++rename_caret_pos_;
                            UpdateRenameImeWindowPos();
                            dirty_ = true;
                            (void)Render();
                        }
                    }
                    return 0;
                }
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

            case WM_MOUSEWHEEL:
                if (renaming_kind_ != RenameTabKind::None) {
                    FinishInlineTabRename(true);
                }
                HandleWheelInput(GET_WHEEL_DELTA_WPARAM(wp), false);
                return 0;

            case WM_MOUSEHWHEEL:
                if (renaming_kind_ != RenameTabKind::None) {
                    FinishInlineTabRename(true);
                }
                HandleWheelInput(GET_WHEEL_DELTA_WPARAM(wp), true);
                return 0;

            case WM_LBUTTONDOWN: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                core::DipRect sbar{};
                std::vector<SpaceTabLayout> stabs;
                core::DipRect add_sp_btn{};
                ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);

                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

                if (renaming_kind_ != RenameTabKind::None) {
                    core::DipRect active_lbl{};
                    core::DipRect active_edit{};
                    if (renaming_kind_ == RenameTabKind::Space && renaming_index_ < stabs.size()) {
                        active_lbl = stabs[renaming_index_].label_rect;
                        active_edit = stabs[renaming_index_].edit_box_rect;
                    } else if (renaming_kind_ == RenameTabKind::Workflow && renaming_index_ < tabs.size()) {
                        active_lbl = tabs[renaming_index_].label_rect;
                        active_edit = tabs[renaming_index_].edit_box_rect;
                    }

                    if (active_edit.width > 1.0f && active_edit.Contains(pt)) {
                        // Click inside active rename input: place caret at exact character without closing!
                        rename_select_all_ = false;
                        if (gfx_ != nullptr && tab_text_format_ != nullptr) {
                            platform::ComPtr<IDWriteTextLayout> layout;
                            if (SUCCEEDED(gfx_->DWriteFactory()->CreateTextLayout(
                                    rename_buffer_w_.c_str(),
                                    static_cast<UINT32>(rename_buffer_w_.size()),
                                    tab_text_format_.Get(),
                                    active_lbl.width,
                                    active_lbl.height,
                                    &layout)) &&
                                layout) {
                                BOOL trailing = FALSE;
                                BOOL inside = FALSE;
                                DWRITE_HIT_TEST_METRICS htm{};
                                if (SUCCEEDED(layout->HitTestPoint(
                                        pt.x - active_lbl.x,
                                        pt.y - active_lbl.y,
                                        &trailing,
                                        &inside,
                                        &htm))) {
                                    rename_caret_pos_ = std::min<std::size_t>(
                                        rename_buffer_w_.size(),
                                        static_cast<std::size_t>(htm.textPosition + (trailing ? htm.length : 0U)));
                                }
                            }
                        }
                        dirty_ = true;
                        (void)Render();
                        return 0;
                    }

                    FinishInlineTabRename(true);
                    ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);
                    ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);
                }

                if (sbar.Contains(pt) ||
                    bar.Contains(pt) ||
                    (filter_bar_visible_ && FilterPillRect().Contains(pt)) ||
                    HitTestHorizontalDot(pt).has_value() ||
                    HitTestVerticalWorkflowDot(pt).has_value()) {
                    return 0;
                }

                auto& workflows = ActiveWorkflows();
                const auto hit = core::RibbonLayoutEngine::HitTestCard(card_geoms_, pt);
                if (hit.has_value()) {
                    if (card_geoms_[*hit].workflow_index == workflows.ActiveIndex() &&
                        core::RibbonLayoutEngine::HitTestQuickAction(
                            card_geoms_[*hit],
                            pt,
                            workflows.Count() >= 2U) != core::CardQuickAction::None) {
                        return 0;
                    }
                    drag_card_entry_idx_ = card_geoms_[*hit].entry_index;
                    drag_composite_id_ = card_geoms_[*hit].composite_id;
                    drag_origin_wf_ = card_geoms_[*hit].workflow_index;
                } else {
                    drag_card_entry_idx_.reset();
                    drag_composite_id_ = 0;
                }

                pointer_down_ = true;
                drag_axis_ = DragAxis::None;
                drag_start_dip_ = pt;
                drag_curr_dip_ = pt;
                drag_start_scroll_h_ = scroll_spring_.Value();
                drag_start_scroll_v_ = workflow_scroll_spring_.Value();
                drag_drop_kind_ = CardDropTargetKind::None;
                drag_drop_wf_target_.reset();
                drag_drop_space_target_.reset();
                drag_drop_card_geom_idx_.reset();
                SetCapture(hwnd_);
                return 0;
            }

            case WM_MOUSEMOVE: {
                const core::DipPoint pt = core::ToDip(
                    core::PxPoint{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)},
                    surface_.DpiScale());

                auto& workflows = ActiveWorkflows();

                if (pointer_down_) {
                    drag_curr_dip_ = pt;
                    const float dx = pt.x - drag_start_dip_.x;
                    const float dy = pt.y - drag_start_dip_.y;

                    if (drag_card_entry_idx_.has_value()) {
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

                    if (drag_axis_ == DragAxis::None && std::hypot(dx, dy) > 14.0f) {
                        if (std::fabs(dx) >= std::fabs(dy) || workflows.Count() < 2U) {
                            drag_axis_ = DragAxis::HorizontalWindows;
                        } else {
                            drag_axis_ = DragAxis::VerticalWorkflows;
                        }
                    }

                    const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                    const std::size_t active_wf = workflows.ActiveIndex();

                    if (drag_axis_ == DragAxis::HorizontalWindows &&
                        view_mode_ == core::OverviewViewMode::Ribbon &&
                        active_wf < wf_display_slots_.size() &&
                        wf_display_slots_[active_wf].size() >= 2U) {
                        const float step = std::max(140.0f, core::RibbonLayoutEngine::RibbonStepWidthDip(vp) * 1.25f);
                        const float max_idx = static_cast<float>(wf_display_slots_[active_wf].size() - 1U);
                        const float next_h = std::clamp(drag_start_scroll_h_ - dx / step, -0.20f, max_idx + 0.20f);
                        scroll_spring_.SnapTo(next_h);
                        workflows.Workflows()[active_wf].scroll_pos = next_h;
                        workflows.Workflows()[active_wf].selected_slot = static_cast<std::size_t>(
                            std::clamp(static_cast<int>(std::lround(next_h)), 0, static_cast<int>(wf_display_slots_[active_wf].size() - 1U)));
                        RecomputeCardGeometries();
                        (void)Render();
                    } else if (drag_axis_ == DragAxis::VerticalWorkflows && workflows.Count() >= 2U) {
                        const float row_step = std::max(160.0f, core::RibbonLayoutEngine::RibbonRowStepHeightDip(vp, filter_bar_visible_) * 1.15f);
                        const float max_v = static_cast<float>(workflows.Count() - 1U);
                        const float next_v = std::clamp(drag_start_scroll_v_ - dy / row_step, -0.20f, max_v + 0.20f);
                        workflow_scroll_spring_.SnapTo(next_v);
                        RecomputeCardGeometries();
                        (void)Render();
                    }
                    return 0;
                }

                core::DipRect sbar{};
                std::vector<SpaceTabLayout> stabs;
                core::DipRect add_sp_btn{};
                ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);

                std::optional<std::size_t> new_sp_tab;
                std::optional<std::size_t> new_sp_star;
                std::optional<std::size_t> new_sp_close;
                for (const auto& st : stabs) {
                    if (st.tab_rect.Contains(pt)) {
                        new_sp_tab = st.space_index;
                        if (st.star_rect.Contains(pt)) {
                            new_sp_star = st.space_index;
                        } else if (st.show_close && st.close_rect.Contains(pt)) {
                            new_sp_close = st.space_index;
                        }
                        break;
                    }
                }
                const bool hasp = add_sp_btn.width > 1.0f && add_sp_btn.Contains(pt);

                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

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
                const auto hit = (sbar.Contains(pt) || bar.Contains(pt))
                    ? std::nullopt
                    : core::RibbonLayoutEngine::HitTestCard(card_geoms_, pt);
                core::CardQuickAction act = core::CardQuickAction::None;
                if (hit.has_value() && card_geoms_[*hit].workflow_index == workflows.ActiveIndex()) {
                    act = core::RibbonLayoutEngine::HitTestQuickAction(card_geoms_[*hit], pt, workflows.Count() >= 2U);
                }

                if (new_sp_tab != hovered_space_tab_ || new_sp_star != hovered_space_star_ ||
                    new_sp_close != hovered_space_close_ || hasp != hover_add_space_btn_ ||
                    new_tab != hovered_wf_tab_ || new_close != hovered_wf_close_ ||
                    ha != hover_add_wf_btn_ || hs != hover_search_btn_ ||
                    hm != hover_mode_btn_ || hc != hover_clear_btn_ ||
                    hit != hovered_card_ || act != hovered_action_) {
                    hovered_space_tab_ = new_sp_tab;
                    hovered_space_star_ = new_sp_star;
                    hovered_space_close_ = new_sp_close;
                    hover_add_space_btn_ = hasp;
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

                auto& workflows = ActiveWorkflows();

                if (pointer_down_) {
                    const DragAxis axis = drag_axis_;
                    if (axis == DragAxis::MoveCardToWorkflow) {
                        UpdateCardDropTarget(pt);
                    }
                    const CardDropTargetKind drop_kind = drag_drop_kind_;
                    const auto drop_wf = drag_drop_wf_target_;
                    const auto drop_sp = drag_drop_space_target_;
                    const auto drop_card_geom = drag_drop_card_geom_idx_;
                    pointer_down_ = false;
                    drag_axis_ = DragAxis::None;
                    drag_drop_kind_ = CardDropTargetKind::None;
                    drag_drop_wf_target_.reset();
                    drag_drop_space_target_.reset();
                    drag_drop_card_geom_idx_.reset();
                    ReleaseCapture();

                    if (axis == DragAxis::HorizontalWindows) {
                        drag_card_entry_idx_.reset();
                        drag_composite_id_ = 0;
                        const std::size_t active_wf = workflows.ActiveIndex();
                        if (active_wf < wf_display_slots_.size() && !wf_display_slots_[active_wf].empty()) {
                            const int snapped = std::clamp(
                                static_cast<int>(std::lround(scroll_spring_.Value())),
                                0,
                                static_cast<int>(wf_display_slots_[active_wf].size() - 1U));
                            SelectSlot(static_cast<std::size_t>(snapped), true);
                        }
                        (void)Render();
                        return 0;
                    }
                    if (axis == DragAxis::VerticalWorkflows) {
                        drag_card_entry_idx_.reset();
                        drag_composite_id_ = 0;
                        const int snapped_wf = std::clamp(
                            static_cast<int>(std::lround(workflow_scroll_spring_.Value())),
                            0,
                            static_cast<int>(workflows.Count() - 1U));
                        SelectWorkflow(static_cast<std::size_t>(snapped_wf), true);
                        (void)Render();
                        return 0;
                    }
                    if (axis == DragAxis::MoveCardToWorkflow) {
                        if (drop_kind == CardDropTargetKind::MergeIntoCard && drop_card_geom.has_value()) {
                            MergeDraggedCardOntoCard(*drop_card_geom);
                        } else if (drop_kind == CardDropTargetKind::CreateNewSpace &&
                                   spaces_->Count() < core::SpaceManager::kMaxSpaces) {
                            const std::size_t new_sp = spaces_->AddSpace();
                            MoveDraggedSelectionToSpace(new_sp);
                        } else if (drop_kind == CardDropTargetKind::SpaceIndex && drop_sp.has_value()) {
                            MoveDraggedSelectionToSpace(*drop_sp);
                        } else if (drop_kind == CardDropTargetKind::CreateNewWorkflow &&
                                   workflows.Count() < kMaxWorkflows) {
                            const std::size_t new_wf = workflows.AddWorkflow();
                            workflow_state_changed_ = true;
                            MoveDraggedSelectionToWorkflow(new_wf);
                        } else if (drop_kind == CardDropTargetKind::WorkflowIndex && drop_wf.has_value()) {
                            MoveDraggedSelectionToWorkflow(*drop_wf);
                        } else {
                            dirty_ = true;
                            (void)Render();
                        }
                        drag_card_entry_idx_.reset();
                        drag_composite_id_ = 0;
                        return 0;
                    }
                    drag_card_entry_idx_.reset();
                    drag_composite_id_ = 0;
                }

                // 1. Space Bar clicks (Switch Space / Single-Click Rename / Star Safe Target / Delete Space / Add Space)
                core::DipRect sbar{};
                std::vector<SpaceTabLayout> stabs;
                core::DipRect add_sp_btn{};
                ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);

                for (const auto& st : stabs) {
                    if (st.tab_rect.Contains(pt)) {
                        if (renaming_kind_ == RenameTabKind::Space && renaming_index_ == st.space_index &&
                            st.edit_box_rect.Contains(pt)) {
                            return 0; // Caret already positioned on WM_LBUTTONDOWN
                        }
                        if (st.star_rect.Contains(pt)) {
                            spaces_->SetSafeTargetSpace(st.space_index);
                            if (callbacks_.on_state_mutated) callbacks_.on_state_mutated();
                            dirty_ = true;
                            (void)Render();
                        } else if (st.show_close && st.close_rect.Contains(pt)) {
                            RequestCloseSpaceConfirmation(st.space_index);
                        } else if (st.space_index == spaces_->ActiveSpaceIndex()) {
                            // Single-click on the active desktop tab directly enters transparent rounded-rect rename!
                            BeginInlineTabRename(RenameTabKind::Space, st.space_index);
                        } else {
                            SelectSpaceInOverview(st.space_index);
                        }
                        return 0;
                    }
                }
                if (add_sp_btn.width > 1.0f && add_sp_btn.Contains(pt)) {
                    AddNewSpaceInOverview();
                    return 0;
                }

                // 2. Workflow Bar clicks (Switch Workflow / Single-Click Rename / Delete Workflow / Add Workflow)
                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);

                for (const auto& tl : tabs) {
                    if (tl.tab_rect.Contains(pt)) {
                        if (renaming_kind_ == RenameTabKind::Workflow && renaming_index_ == tl.workflow_index &&
                            tl.edit_box_rect.Contains(pt)) {
                            return 0; // Caret already positioned on WM_LBUTTONDOWN
                        }
                        if (tl.show_close && tl.close_rect.Contains(pt)) {
                            DeleteWorkflow(tl.workflow_index);
                        } else if (tl.workflow_index == workflows.ActiveIndex()) {
                            // Single-click on the active workflow tab directly enters transparent rounded-rect rename!
                            BeginInlineTabRename(RenameTabKind::Workflow, tl.workflow_index);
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
                    if (g.workflow_index != workflows.ActiveIndex()) {
                        SelectWorkflow(g.workflow_index, true);
                        (void)Render();
                        return 0;
                    }
                    const auto act = core::RibbonLayoutEngine::HitTestQuickAction(g, pt, workflows.Count() >= 2U);
                    if (act != core::CardQuickAction::None) {
                        ExecuteQuickAction(*hit, act);
                        return 0;
                    }
                    workflows.Workflows()[g.workflow_index].selected_slot = g.filtered_slot;
                    ActivateSelectedWindow();
                    return 0;
                }

                // Check click on an empty workflow card
                const core::DipSize vp = core::ToDip(surface_.SizePx(), surface_.DpiScale());
                const float wf_scroll = workflow_scroll_spring_.Value();
                for (std::size_t wf_i = 0; wf_i < workflows.Count() && wf_i < wf_display_slots_.size(); ++wf_i) {
                    if (!wf_display_slots_[wf_i].empty()) continue;
                    const float row_delta = (view_mode_ == core::OverviewViewMode::Grid) ? 0.0f : (static_cast<float>(wf_i) - wf_scroll);
                    if (std::fabs(row_delta) > 1.2f) continue;
                    if (core::RibbonLayoutEngine::ComputeEmptyWorkflowCardRect(vp, filter_bar_visible_, row_delta).Contains(pt)) {
                        if (wf_i == workflows.ActiveIndex()) {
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

                core::DipRect sbar{};
                std::vector<SpaceTabLayout> stabs;
                core::DipRect add_sp_btn{};
                ComputeSpaceBarLayout(sbar, stabs, add_sp_btn);
                for (const auto& st : stabs) {
                    if (st.tab_rect.Contains(pt)) {
                        // Right-click a space tab -> toggle it as ★ Safe Target!
                        spaces_->SetSafeTargetSpace(st.space_index);
                        if (callbacks_.on_state_mutated) callbacks_.on_state_mutated();
                        dirty_ = true;
                        (void)Render();
                        return 0;
                    }
                }

                core::DipRect bar{};
                std::vector<WorkflowTabLayout> tabs;
                core::DipRect add_btn{};
                core::DipRect search_btn{};
                core::DipRect mode_btn{};
                ComputeTopBarLayout(bar, tabs, add_btn, search_btn, mode_btn);
                for (const auto& tl : tabs) {
                    if (tl.tab_rect.Contains(pt)) {
                        if (ActiveWorkflows().Count() >= 2U) {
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
