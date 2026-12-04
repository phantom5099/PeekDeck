#pragma once

#include "core/deck_model.hpp"
#include "core/error.hpp"
#include "core/layout_store.hpp"
#include "core/ribbon_layout.hpp"
#include "core/swipe_pager.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace peek::core {

struct IsolatedDesktop {
    std::uint32_t id{1};
    std::string name_utf8;
    std::string storage_key_utf8; // Empty = Primary System Desktop; Non-empty = Isolated disk folder!
    int priority{50};
    bool is_safe_target{false};
    std::vector<DesktopWorkspace> pages;
    std::size_t active_page{0};
    WorkflowManager workflows;

    [[nodiscard]] bool IsPrimarySystemDesktop() const noexcept { return storage_key_utf8.empty(); }
    [[nodiscard]] DesktopWorkspace& CurrentPage() noexcept;
    [[nodiscard]] const DesktopWorkspace& CurrentPage() const noexcept;
    void EnsureValidPages() noexcept;
};

struct SpaceSwitchPlan {
    std::size_t prev_space_index{0};
    std::size_t next_space_index{0};
    std::vector<std::uint64_t> active_workflow_window_ids;
    std::vector<std::uint64_t> inactive_window_ids;
    std::vector<std::uint64_t> outgoing_space_window_ids; // For per-process audio muting!
    std::vector<std::uint64_t> incoming_space_window_ids; // For restoring muted processes!
    std::optional<std::uint32_t> active_composite_id;
    std::uint64_t preferred_focus_window_id{0};
};

class SpaceManager {
public:
    static constexpr std::size_t kMaxSpaces = 6;

    SpaceManager();

    [[nodiscard]] std::size_t Count() const noexcept { return spaces_.size(); }
    [[nodiscard]] std::size_t ActiveSpaceIndex() const noexcept { return active_space_; }
    void SetActiveSpaceIndex(std::size_t idx) noexcept;

    [[nodiscard]] IsolatedDesktop& ActiveSpace() noexcept { return spaces_[active_space_]; }
    [[nodiscard]] const IsolatedDesktop& ActiveSpace() const noexcept { return spaces_[active_space_]; }
    [[nodiscard]] std::vector<IsolatedDesktop>& Spaces() noexcept { return spaces_; }
    [[nodiscard]] const std::vector<IsolatedDesktop>& Spaces() const noexcept { return spaces_; }

    std::size_t AddSpace(std::string custom_name_utf8 = {});

    // Strictly isolated removal: destroys this desktop and its virtual folders/state WITHOUT
    // dumping its folders, items, or windows onto any other desktop!
    bool RemoveSpace(std::size_t space_index);

    void SetSafeTargetSpace(std::size_t space_index) noexcept;
    [[nodiscard]] std::size_t SafeTargetSpaceIndex() const noexcept;

    // Intra-space multi-page operations (strictly inside a single IsolatedDesktop!)
    std::size_t AddPageToActiveSpace();
    bool RemoveEmptyPageFromActiveSpace(std::size_t page_index);
    bool MoveStandaloneToPage(
        std::size_t from_page,
        std::size_t standalone_index,
        std::size_t to_page,
        GridCell preferred_cell,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds);
    bool MoveDeckToPage(
        std::size_t from_page,
        std::size_t deck_index,
        std::size_t to_page,
        GridCell preferred_cell,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds);

    // Cross-space desktop icon / deck isolation transfer (via right-click menu)
    bool MoveStandaloneToSpace(
        std::size_t from_space,
        std::size_t from_page,
        std::size_t standalone_index,
        std::size_t to_space,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds);
    bool MoveDeckToSpace(
        std::size_t from_space,
        std::size_t from_page,
        std::size_t deck_index,
        std::size_t to_space,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds);

    // Global window ownership & isolation across spaces
    // Returns IDs of any CompositeGroups in the active space that downgraded and need re-snapping.
    std::vector<std::uint32_t> ReconcileAllWindows(const std::vector<WindowCardEntry>& live_entries);

    bool MoveWindowToSpace(std::uint64_t native_id, std::size_t target_space_index);
    [[nodiscard]] std::optional<std::size_t> FindSpaceForWindow(std::uint64_t native_id) const noexcept;
    [[nodiscard]] bool IsWindowInActiveSpace(std::uint64_t native_id) const noexcept;
    [[nodiscard]] const CompositeGroup* FindCompositeAnywhere(std::uint64_t native_id) const noexcept;
    [[nodiscard]] CompositeGroup* FindCompositeAnywhereMut(std::uint64_t native_id) noexcept;
    [[nodiscard]] CompositeGroup* FindCompositeByIdAnywhereMut(std::uint32_t composite_id) noexcept;

    // Builds an atomic transition plan when switching isolated desktops (or triggering Panic Switch!)
    SpaceSwitchPlan BuildSwitchToSpacePlan(
        std::size_t target_space_index,
        const std::vector<WindowCardEntry>& live_entries,
        bool prefer_composite_workflow_for_panic = false);

    // Serialization & seamless upgrade from v1 layout.json -> v2 spaces.json
    [[nodiscard]] std::string SerializeJson() const;
    void LoadAndReconcileDesktopItems(
        std::string_view spaces_json_utf8,
        std::string_view legacy_layout_json_utf8,
        const std::vector<DeckItem>& primary_system_items,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds,
        const std::function<std::vector<DeckItem>(std::string_view)>& scan_isolated_dir_fn = {});

private:
    void PlaceOverflowAwareItem(
        IsolatedDesktop& space,
        DeckItem item,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds);

    std::vector<IsolatedDesktop> spaces_;
    std::size_t active_space_{0};
    std::uint32_t next_space_id_{2};
};

} // namespace peek::core
