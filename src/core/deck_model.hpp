#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace peek::core {

struct AppShortcutItem {
    std::string target_path_utf8;
};

struct RealFileItem {
    std::string full_path_utf8;
};

struct DirectoryRefItem {
    std::string dir_path_utf8;
    bool live_sync{true};
};

using DeckEntryPayload = std::variant<AppShortcutItem, RealFileItem, DirectoryRefItem>;

struct DeckItem {
    ItemId id{};
    IconKey icon_key{};
    std::string display_name_utf8;
    std::string launch_path_utf8;
    DeckEntryPayload payload;
};

enum class DeckKind : std::uint8_t {
    VirtualGroup = 0,
    LiveDirectory,
};

struct FolderDeck {
    DeckId id{};
    std::string title_utf8;
    DeckKind kind{DeckKind::VirtualGroup};
    std::int32_t grid_col{0};
    std::int32_t grid_row{0};
    std::int32_t col_span{2};
    std::int32_t row_span{2};
    std::vector<DeckItem> items;
};

struct StandaloneDesktopItem {
    std::int32_t grid_col{0};
    std::int32_t grid_row{0};
    DeckItem item;
};

struct DesktopWorkspace {
    std::vector<FolderDeck> decks;
    std::vector<StandaloneDesktopItem> standalone_items;
    std::uint64_t next_deck_id{1};
    std::uint64_t next_item_id{1};
};

struct GridCell {
    std::int32_t col{0};
    std::int32_t row{0};

    constexpr auto operator<=>(const GridCell&) const = default;
};

enum class DesktopHitKind : std::uint8_t {
    None = 0,
    Deck,
    Standalone,
};

struct DesktopHit {
    DesktopHitKind kind{DesktopHitKind::None};
    std::size_t index{0};

    constexpr auto operator<=>(const DesktopHit&) const = default;
};

struct DesktopGridConfig {
    float margin_left_dip{36.0f};
    float margin_top_dip{36.0f};
    float cell_width_dip{92.0f};
    float cell_height_dip{96.0f};
    float cell_gap_dip{16.0f};
    float label_height_dip{24.0f};
};

struct PopupGridLayout {
    DipRect card_rect{};
    DipRect header_rect{};
    std::vector<DipRect> item_rects;
    int columns{4};
    int rows{1};
};

class DesktopLayoutEngine {
public:
    explicit DesktopLayoutEngine(DesktopGridConfig cfg = {}) noexcept : config_(cfg) {}

    [[nodiscard]] DipRect ComputeCellSpanRect(
        std::int32_t col,
        std::int32_t row,
        std::int32_t col_span,
        std::int32_t row_span) const noexcept;

    [[nodiscard]] DipRect ComputeDeckCardRect(const FolderDeck& deck) const noexcept;
    [[nodiscard]] DipRect ComputeDeckLabelRect(const FolderDeck& deck) const noexcept;
    [[nodiscard]] DipRect ComputeStandaloneRect(const StandaloneDesktopItem& entry) const noexcept;
    [[nodiscard]] DipRect ComputeStandaloneCellRect(GridCell cell) const noexcept;

    [[nodiscard]] GridCell PointToGridCell(DipPoint pt) const noexcept;
    [[nodiscard]] GridCell ComputeMaxGridBounds(DipSize work_area_dip) const noexcept;

    [[nodiscard]] std::optional<std::size_t> HitTestDeck(
        const std::vector<FolderDeck>& decks,
        DipPoint pt) const noexcept;

    [[nodiscard]] DesktopHit HitTestWorkspace(
        const DesktopWorkspace& ws,
        DipPoint pt) const noexcept;

    [[nodiscard]] bool IsAreaFree(
        const DesktopWorkspace& ws,
        std::int32_t col,
        std::int32_t row,
        std::int32_t col_span,
        std::int32_t row_span,
        DesktopHit ignore = {}) const noexcept;

    [[nodiscard]] GridCell FindNearestFreeCell(
        const DesktopWorkspace& ws,
        GridCell preferred,
        std::int32_t col_span,
        std::int32_t row_span,
        GridCell max_bounds,
        DesktopHit ignore = {}) const noexcept;

    [[nodiscard]] PopupGridLayout ComputePopupLayout(
        const FolderDeck& deck,
        DipRect anchor_card_rect,
        DipRect work_area_dip) const;

    [[nodiscard]] std::optional<std::size_t> HitTestPopupItem(
        const PopupGridLayout& layout,
        DipPoint local_pt) const noexcept;

    // Workspace mutation operations (all pure C++23, deterministic, unit-tested).
    bool MoveDeck(
        DesktopWorkspace& ws,
        std::size_t deck_index,
        GridCell target_cell,
        GridCell max_bounds) const noexcept;

    // Moves a standalone item: to free cell, into a deck, or merges with another standalone into a new deck.
    bool DropStandaloneAt(
        DesktopWorkspace& ws,
        std::size_t standalone_index,
        DipPoint drop_pt,
        GridCell max_bounds) const;

    bool MoveStandaloneIntoDeck(
        DesktopWorkspace& ws,
        std::size_t standalone_index,
        std::size_t deck_index) const;

    bool ExtractItemFromDeckToDesktop(
        DesktopWorkspace& ws,
        std::size_t deck_index,
        std::size_t item_index,
        GridCell preferred_cell,
        GridCell max_bounds) const;

    std::size_t CreateEmptyDeckAt(
        DesktopWorkspace& ws,
        GridCell preferred_cell,
        std::string title_utf8,
        GridCell max_bounds) const;

    bool DissolveDeckToDesktop(
        DesktopWorkspace& ws,
        std::size_t deck_index,
        GridCell max_bounds) const;

    void PlaceNewItemAt(
        DesktopWorkspace& ws,
        DeckItem item,
        GridCell preferred_cell,
        GridCell max_bounds) const;

    [[nodiscard]] const DesktopGridConfig& Config() const noexcept { return config_; }

private:
    DesktopGridConfig config_{};
};

} // namespace peek::core
