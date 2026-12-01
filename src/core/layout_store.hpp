#pragma once

#include "core/deck_model.hpp"
#include "core/error.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace peek::core {

struct SavedDeckRecord {
    std::string title_utf8;
    std::int32_t col{0};
    std::int32_t row{0};
    std::vector<std::string> item_paths_utf8;
};

struct SavedStandaloneRecord {
    std::int32_t col{0};
    std::int32_t row{0};
    std::string item_path_utf8;
};

struct SavedLayoutSnapshot {
    int schema_version{1};
    std::vector<SavedDeckRecord> decks;
    std::vector<SavedStandaloneRecord> standalone;
};

class LayoutSerializer {
public:
    [[nodiscard]] static std::string Serialize(const DesktopWorkspace& ws);
    [[nodiscard]] static Result<SavedLayoutSnapshot> Deserialize(std::string_view json_utf8);

    // Reconciles saved user layout with live scanned desktop items:
    // - Keeps user's deck groupings & grid positions
    // - Drops items deleted from disk
    // - Places newly created/downloaded desktop items as standalone 1x1 icons in free cells
    [[nodiscard]] static DesktopWorkspace Reconcile(
        const SavedLayoutSnapshot& saved,
        const std::vector<DeckItem>& live_items,
        const DesktopLayoutEngine& engine,
        GridCell max_bounds);
};

} // namespace peek::core
