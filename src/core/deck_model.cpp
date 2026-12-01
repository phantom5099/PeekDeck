#include "core/deck_model.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace peek::core {

namespace {

bool RectsOverlapGrid(
    std::int32_t c1,
    std::int32_t r1,
    std::int32_t w1,
    std::int32_t h1,
    std::int32_t c2,
    std::int32_t r2,
    std::int32_t w2,
    std::int32_t h2) noexcept {
    return c1 < (c2 + w2) && (c1 + w1) > c2 && r1 < (r2 + h2) && (r1 + h1) > r2;
}

} // namespace

DipRect DesktopLayoutEngine::ComputeCellSpanRect(
    std::int32_t col,
    std::int32_t row,
    std::int32_t col_span,
    std::int32_t row_span) const noexcept {
    const float stride_x = config_.cell_width_dip + config_.cell_gap_dip;
    const float stride_y = config_.cell_height_dip + config_.cell_gap_dip;

    const float x = config_.margin_left_dip + static_cast<float>(col) * stride_x;
    const float y = config_.margin_top_dip + static_cast<float>(row) * stride_y;
    const float w =
        static_cast<float>(col_span) * config_.cell_width_dip +
        static_cast<float>(std::max(0, col_span - 1)) * config_.cell_gap_dip;
    const float h =
        static_cast<float>(row_span) * config_.cell_height_dip +
        static_cast<float>(std::max(0, row_span - 1)) * config_.cell_gap_dip;
    return {x, y, std::max(64.0f, w), std::max(64.0f, h)};
}

DipRect DesktopLayoutEngine::ComputeDeckCardRect(const FolderDeck& deck) const noexcept {
    DipRect span = ComputeCellSpanRect(deck.grid_col, deck.grid_row, deck.col_span, deck.row_span);
    span.height = std::max(64.0f, span.height - config_.label_height_dip);
    return span;
}

DipRect DesktopLayoutEngine::ComputeDeckLabelRect(const FolderDeck& deck) const noexcept {
    const DipRect card = ComputeDeckCardRect(deck);
    return {card.x, card.Bottom() + 4.0f, card.width, config_.label_height_dip};
}

DipRect DesktopLayoutEngine::ComputeStandaloneCellRect(GridCell cell) const noexcept {
    return ComputeCellSpanRect(cell.col, cell.row, 1, 1);
}

DipRect DesktopLayoutEngine::ComputeStandaloneRect(const StandaloneDesktopItem& entry) const noexcept {
    return ComputeStandaloneCellRect({entry.grid_col, entry.grid_row});
}

GridCell DesktopLayoutEngine::PointToGridCell(DipPoint pt) const noexcept {
    const float stride_x = config_.cell_width_dip + config_.cell_gap_dip;
    const float stride_y = config_.cell_height_dip + config_.cell_gap_dip;
    const int col = static_cast<int>(std::floor((pt.x - config_.margin_left_dip + config_.cell_gap_dip * 0.5f) / stride_x));
    const int row = static_cast<int>(std::floor((pt.y - config_.margin_top_dip + config_.cell_gap_dip * 0.5f) / stride_y));
    return {std::max(0, col), std::max(0, row)};
}

GridCell DesktopLayoutEngine::ComputeMaxGridBounds(DipSize work_area_dip) const noexcept {
    const float stride_x = config_.cell_width_dip + config_.cell_gap_dip;
    const float stride_y = config_.cell_height_dip + config_.cell_gap_dip;
    const float usable_w = std::max(config_.cell_width_dip, work_area_dip.width - config_.margin_left_dip * 2.0f);
    const float usable_h = std::max(config_.cell_height_dip, work_area_dip.height - config_.margin_top_dip * 2.0f);
    const int max_cols = std::max(4, static_cast<int>(std::floor((usable_w + config_.cell_gap_dip) / stride_x)));
    const int max_rows = std::max(4, static_cast<int>(std::floor((usable_h + config_.cell_gap_dip) / stride_y)));
    return {max_cols, max_rows};
}

std::optional<std::size_t> DesktopLayoutEngine::HitTestDeck(
    const std::vector<FolderDeck>& decks,
    DipPoint pt) const noexcept {
    for (std::size_t i = 0; i < decks.size(); ++i) {
        if (ComputeDeckCardRect(decks[i]).Contains(pt)) {
            return i;
        }
    }
    return std::nullopt;
}

DesktopHit DesktopLayoutEngine::HitTestWorkspace(
    const DesktopWorkspace& ws,
    DipPoint pt) const noexcept {
    for (std::size_t i = 0; i < ws.decks.size(); ++i) {
        if (ComputeDeckCardRect(ws.decks[i]).Contains(pt)) {
            return {DesktopHitKind::Deck, i};
        }
    }
    for (std::size_t i = 0; i < ws.standalone_items.size(); ++i) {
        if (ComputeStandaloneRect(ws.standalone_items[i]).Contains(pt)) {
            return {DesktopHitKind::Standalone, i};
        }
    }
    return {};
}

bool DesktopLayoutEngine::IsAreaFree(
    const DesktopWorkspace& ws,
    std::int32_t col,
    std::int32_t row,
    std::int32_t col_span,
    std::int32_t row_span,
    DesktopHit ignore) const noexcept {
    if (col < 0 || row < 0) {
        return false;
    }
    for (std::size_t i = 0; i < ws.decks.size(); ++i) {
        if (ignore.kind == DesktopHitKind::Deck && ignore.index == i) {
            continue;
        }
        const auto& d = ws.decks[i];
        if (RectsOverlapGrid(col, row, col_span, row_span, d.grid_col, d.grid_row, d.col_span, d.row_span)) {
            return false;
        }
    }
    for (std::size_t i = 0; i < ws.standalone_items.size(); ++i) {
        if (ignore.kind == DesktopHitKind::Standalone && ignore.index == i) {
            continue;
        }
        const auto& s = ws.standalone_items[i];
        if (RectsOverlapGrid(col, row, col_span, row_span, s.grid_col, s.grid_row, 1, 1)) {
            return false;
        }
    }
    return true;
}

GridCell DesktopLayoutEngine::FindNearestFreeCell(
    const DesktopWorkspace& ws,
    GridCell preferred,
    std::int32_t col_span,
    std::int32_t row_span,
    GridCell max_bounds,
    DesktopHit ignore) const noexcept {
    const int max_c = std::max(0, max_bounds.col - col_span);
    const int max_r = std::max(0, max_bounds.row - row_span);

    const GridCell clamped{
        std::clamp(preferred.col, 0, max_c),
        std::clamp(preferred.row, 0, max_r),
    };
    if (IsAreaFree(ws, clamped.col, clamped.row, col_span, row_span, ignore)) {
        return clamped;
    }

    int best_dist = std::numeric_limits<int>::max();
    GridCell best = clamped;
    bool found = false;

    for (int r = 0; r <= max_r; ++r) {
        for (int c = 0; c <= max_c; ++c) {
            if (!IsAreaFree(ws, c, r, col_span, row_span, ignore)) {
                continue;
            }
            const int dc = c - clamped.col;
            const int dr = r - clamped.row;
            const int d2 = dc * dc + dr * dr;
            if (d2 < best_dist) {
                best_dist = d2;
                best = {c, r};
                found = true;
            }
        }
    }
    return found ? best : clamped;
}

PopupGridLayout DesktopLayoutEngine::ComputePopupLayout(
    const FolderDeck& deck,
    DipRect anchor_card_rect,
    DipRect work_area_dip) const {
    PopupGridLayout layout{};

    const int count = static_cast<int>(deck.items.size());
    const int cols = std::clamp(count <= 4 ? std::max(2, count) : (count <= 9 ? 3 : 4), 2, 5);
    const int rows = std::max(1, (count + cols - 1) / cols);
    const int visible_rows = std::min(rows, 5);

    constexpr float kPadding = 22.0f;
    constexpr float kHeaderH = 44.0f;
    constexpr float kTileW = 92.0f;
    constexpr float kTileH = 98.0f;
    constexpr float kGap = 12.0f;
    constexpr float kOuterMargin = 16.0f;

    const float card_w = kPadding * 2.0f + static_cast<float>(cols) * kTileW +
                         static_cast<float>(cols - 1) * kGap;
    const float card_h = kPadding * 2.0f + kHeaderH + static_cast<float>(visible_rows) * kTileH +
                         static_cast<float>(visible_rows - 1) * kGap;

    (void)anchor_card_rect;
    const DipPoint work_center = work_area_dip.Center();
    float x = work_center.x - card_w * 0.5f;
    float y = work_center.y - card_h * 0.5f;

    const float min_x = work_area_dip.Left() + kOuterMargin;
    const float max_x = std::max(min_x, work_area_dip.Right() - card_w - kOuterMargin);
    const float min_y = work_area_dip.Top() + kOuterMargin;
    const float max_y = std::max(min_y, work_area_dip.Bottom() - card_h - kOuterMargin);

    x = std::clamp(x, min_x, max_x);
    y = std::clamp(y, min_y, max_y);

    layout.columns = cols;
    layout.rows = rows;
    layout.card_rect = {x, y, card_w, card_h};
    layout.header_rect = {kPadding, kPadding * 0.7f, card_w - kPadding * 2.0f, kHeaderH};

    layout.item_rects.reserve(deck.items.size());
    for (int i = 0; i < count; ++i) {
        const int r = i / cols;
        const int c = i % cols;
        const float ix = kPadding + static_cast<float>(c) * (kTileW + kGap);
        const float iy = kPadding + kHeaderH + static_cast<float>(r) * (kTileH + kGap);
        layout.item_rects.push_back({ix, iy, kTileW, kTileH});
    }

    return layout;
}

std::optional<std::size_t> DesktopLayoutEngine::HitTestPopupItem(
    const PopupGridLayout& layout,
    DipPoint local_pt) const noexcept {
    for (std::size_t i = 0; i < layout.item_rects.size(); ++i) {
        if (layout.item_rects[i].Contains(local_pt)) {
            return i;
        }
    }
    return std::nullopt;
}

bool DesktopLayoutEngine::MoveDeck(
    DesktopWorkspace& ws,
    std::size_t deck_index,
    GridCell target_cell,
    GridCell max_bounds) const noexcept {
    if (deck_index >= ws.decks.size()) {
        return false;
    }
    auto& deck = ws.decks[deck_index];
    const GridCell dest = FindNearestFreeCell(
        ws,
        target_cell,
        deck.col_span,
        deck.row_span,
        max_bounds,
        {DesktopHitKind::Deck, deck_index});
    if (dest.col == deck.grid_col && dest.row == deck.grid_row) {
        return false;
    }
    deck.grid_col = dest.col;
    deck.grid_row = dest.row;
    return true;
}

bool DesktopLayoutEngine::MoveStandaloneIntoDeck(
    DesktopWorkspace& ws,
    std::size_t standalone_index,
    std::size_t deck_index) const {
    if (standalone_index >= ws.standalone_items.size() || deck_index >= ws.decks.size()) {
        return false;
    }
    ws.decks[deck_index].items.push_back(std::move(ws.standalone_items[standalone_index].item));
    ws.standalone_items.erase(ws.standalone_items.begin() + static_cast<std::ptrdiff_t>(standalone_index));
    return true;
}

bool DesktopLayoutEngine::DropStandaloneAt(
    DesktopWorkspace& ws,
    std::size_t standalone_index,
    DipPoint drop_pt,
    GridCell max_bounds) const {
    if (standalone_index >= ws.standalone_items.size()) {
        return false;
    }

    // 1. Dropped onto an existing FolderDeck -> add inside that deck!
    if (const auto deck_hit = HitTestDeck(ws.decks, drop_pt); deck_hit.has_value()) {
        return MoveStandaloneIntoDeck(ws, standalone_index, *deck_hit);
    }

    // 2. Dropped onto another StandaloneDesktopItem -> auto-merge into a new 2x2 FolderDeck (iOS/HarmonyOS style)!
    for (std::size_t i = 0; i < ws.standalone_items.size(); ++i) {
        if (i == standalone_index) {
            continue;
        }
        if (ComputeStandaloneRect(ws.standalone_items[i]).Contains(drop_pt)) {
            const GridCell anchor{ws.standalone_items[i].grid_col, ws.standalone_items[i].grid_row};
            DeckItem target_item = std::move(ws.standalone_items[i].item);
            DeckItem dragged_item = std::move(ws.standalone_items[standalone_index].item);

            // Erase higher index first so lower index stays valid.
            const std::size_t hi = std::max(i, standalone_index);
            const std::size_t lo = std::min(i, standalone_index);
            ws.standalone_items.erase(ws.standalone_items.begin() + static_cast<std::ptrdiff_t>(hi));
            ws.standalone_items.erase(ws.standalone_items.begin() + static_cast<std::ptrdiff_t>(lo));

            const GridCell free_cell = FindNearestFreeCell(ws, anchor, 2, 2, max_bounds);
            FolderDeck merged{};
            merged.id = DeckId{ws.next_deck_id++};
            merged.title_utf8 = "新建收纳盒";
            merged.kind = DeckKind::VirtualGroup;
            merged.grid_col = free_cell.col;
            merged.grid_row = free_cell.row;
            merged.col_span = 2;
            merged.row_span = 2;
            merged.items.push_back(std::move(target_item));
            merged.items.push_back(std::move(dragged_item));
            ws.decks.push_back(std::move(merged));
            return true;
        }
    }

    // 3. Dropped onto empty grid area -> snap to nearest free 1x1 cell.
    const GridCell target = PointToGridCell(drop_pt);
    const GridCell dest = FindNearestFreeCell(
        ws,
        target,
        1,
        1,
        max_bounds,
        {DesktopHitKind::Standalone, standalone_index});
    auto& entry = ws.standalone_items[standalone_index];
    if (entry.grid_col == dest.col && entry.grid_row == dest.row) {
        return false;
    }
    entry.grid_col = dest.col;
    entry.grid_row = dest.row;
    return true;
}

bool DesktopLayoutEngine::ExtractItemFromDeckToDesktop(
    DesktopWorkspace& ws,
    std::size_t deck_index,
    std::size_t item_index,
    GridCell preferred_cell,
    GridCell max_bounds) const {
    if (deck_index >= ws.decks.size() || item_index >= ws.decks[deck_index].items.size()) {
        return false;
    }

    DeckItem item = std::move(ws.decks[deck_index].items[item_index]);
    ws.decks[deck_index].items.erase(
        ws.decks[deck_index].items.begin() + static_cast<std::ptrdiff_t>(item_index));

    const GridCell dest = FindNearestFreeCell(ws, preferred_cell, 1, 1, max_bounds);
    ws.standalone_items.push_back({dest.col, dest.row, std::move(item)});
    return true;
}

std::size_t DesktopLayoutEngine::CreateEmptyDeckAt(
    DesktopWorkspace& ws,
    GridCell preferred_cell,
    std::string title_utf8,
    GridCell max_bounds) const {
    const GridCell dest = FindNearestFreeCell(ws, preferred_cell, 2, 2, max_bounds);
    FolderDeck deck{};
    deck.id = DeckId{ws.next_deck_id++};
    deck.title_utf8 = std::move(title_utf8);
    deck.kind = DeckKind::VirtualGroup;
    deck.grid_col = dest.col;
    deck.grid_row = dest.row;
    deck.col_span = 2;
    deck.row_span = 2;
    ws.decks.push_back(std::move(deck));
    return ws.decks.size() - 1;
}

bool DesktopLayoutEngine::DissolveDeckToDesktop(
    DesktopWorkspace& ws,
    std::size_t deck_index,
    GridCell max_bounds) const {
    if (deck_index >= ws.decks.size()) {
        return false;
    }
    const GridCell anchor{ws.decks[deck_index].grid_col, ws.decks[deck_index].grid_row};
    std::vector<DeckItem> items = std::move(ws.decks[deck_index].items);
    ws.decks.erase(ws.decks.begin() + static_cast<std::ptrdiff_t>(deck_index));

    for (auto& it : items) {
        PlaceNewItemAt(ws, std::move(it), anchor, max_bounds);
    }
    return true;
}

void DesktopLayoutEngine::PlaceNewItemAt(
    DesktopWorkspace& ws,
    DeckItem item,
    GridCell preferred_cell,
    GridCell max_bounds) const {
    const GridCell dest = FindNearestFreeCell(ws, preferred_cell, 1, 1, max_bounds);
    ws.standalone_items.push_back({dest.col, dest.row, std::move(item)});
}

} // namespace peek::core
