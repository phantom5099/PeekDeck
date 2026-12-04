#include "core/space_manager.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace peek::core {

namespace {

std::string EscapeJsonStr(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20U) {
                    out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string NormItemPathKey(std::string_view utf8) {
    std::string out(utf8);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return ch < 128U ? static_cast<char>(std::tolower(ch)) : static_cast<char>(ch);
    });
    return out;
}

class SpaceJsonParser {
public:
    explicit SpaceJsonParser(std::string_view src) noexcept : src_(src) {}

    void SkipWs() noexcept {
        while (pos_ < src_.size() &&
               (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\r' || src_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool Consume(char ch) noexcept {
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] char Peek() noexcept {
        SkipWs();
        return pos_ < src_.size() ? src_[pos_] : '\0';
    }

    Result<std::string> ParseString() {
        SkipWs();
        if (!Consume('"')) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '\"'"));
        }
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= src_.size()) {
                    return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Truncated escape"));
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Unterminated string"));
    }

    Result<std::int32_t> ParseInt() {
        SkipWs();
        const std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        if (pos_ == start) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected int"));
        }
        try {
            return static_cast<std::int32_t>(std::stoi(std::string(src_.substr(start, pos_ - start))));
        } catch (...) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Invalid int"));
        }
    }

    Result<bool> ParseBool() {
        SkipWs();
        if (src_.substr(pos_, 4) == "true") {
            pos_ += 4;
            return true;
        }
        if (src_.substr(pos_, 5) == "false") {
            pos_ += 5;
            return false;
        }
        return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected bool"));
    }

    Status SkipValue() {
        const char ch = Peek();
        if (ch == '"') {
            PEEK_TRY(ParseString());
            return {};
        }
        if (ch == '{') {
            ++pos_;
            if (Consume('}')) return {};
            for (;;) {
                PEEK_TRY(ParseString());
                if (!Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
                PEEK_TRY(SkipValue());
                if (Consume('}')) return {};
                if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
            }
        }
        if (ch == '[') {
            ++pos_;
            if (Consume(']')) return {};
            for (;;) {
                PEEK_TRY(SkipValue());
                if (Consume(']')) return {};
                if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
            }
        }
        while (pos_ < src_.size() && src_[pos_] != ',' && src_[pos_] != '}' && src_[pos_] != ']') {
            ++pos_;
        }
        return {};
    }

    Result<SavedLayoutSnapshot> ParsePageObject() {
        SavedLayoutSnapshot page{};
        if (!Consume('{')) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected page '{'"));
        }
        if (Consume('}')) return page;
        for (;;) {
            auto k = ParseString();
            if (!k) return std::unexpected(std::move(k.error()));
            if (!Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
            if (*k == "decks") {
                if (!Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
                if (!Consume(']')) {
                    for (;;) {
                        if (!Consume('{')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '{'"));
                        SavedDeckRecord rec{};
                        if (!Consume('}')) {
                            for (;;) {
                                auto dk = ParseString();
                                if (!dk) return std::unexpected(std::move(dk.error()));
                                if (!Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
                                if (*dk == "title") {
                                    auto s = ParseString();
                                    if (!s) return std::unexpected(std::move(s.error()));
                                    rec.title_utf8 = std::move(*s);
                                } else if (*dk == "col") {
                                    auto v = ParseInt();
                                    if (!v) return std::unexpected(std::move(v.error()));
                                    rec.col = *v;
                                } else if (*dk == "row") {
                                    auto v = ParseInt();
                                    if (!v) return std::unexpected(std::move(v.error()));
                                    rec.row = *v;
                                } else if (*dk == "items") {
                                    if (!Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
                                    if (!Consume(']')) {
                                        for (;;) {
                                            auto ip = ParseString();
                                            if (!ip) return std::unexpected(std::move(ip.error()));
                                            rec.item_paths_utf8.push_back(std::move(*ip));
                                            if (Consume(']')) break;
                                            if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                                        }
                                    }
                                } else {
                                    PEEK_TRY(SkipValue());
                                }
                                if (Consume('}')) break;
                                if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                            }
                        }
                        page.decks.push_back(std::move(rec));
                        if (Consume(']')) break;
                        if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                    }
                }
            } else if (*k == "standalone") {
                if (!Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
                if (!Consume(']')) {
                    for (;;) {
                        if (!Consume('{')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '{'"));
                        SavedStandaloneRecord rec{};
                        if (!Consume('}')) {
                            for (;;) {
                                auto sk = ParseString();
                                if (!sk) return std::unexpected(std::move(sk.error()));
                                if (!Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
                                if (*sk == "col") {
                                    auto v = ParseInt();
                                    if (!v) return std::unexpected(std::move(v.error()));
                                    rec.col = *v;
                                } else if (*sk == "row") {
                                    auto v = ParseInt();
                                    if (!v) return std::unexpected(std::move(v.error()));
                                    rec.row = *v;
                                } else if (*sk == "path") {
                                    auto s = ParseString();
                                    if (!s) return std::unexpected(std::move(s.error()));
                                    rec.item_path_utf8 = std::move(*s);
                                } else {
                                    PEEK_TRY(SkipValue());
                                }
                                if (Consume('}')) break;
                                if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                            }
                        }
                        page.standalone.push_back(std::move(rec));
                        if (Consume(']')) break;
                        if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                    }
                }
            } else {
                PEEK_TRY(SkipValue());
            }
            if (Consume('}')) break;
            if (!Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
        }
        return page;
    }

private:
    std::string_view src_;
    std::size_t pos_{0};
};

struct ParsedSpaceRecord {
    std::uint32_t id{1};
    std::string name_utf8;
    std::string storage_key_utf8;
    bool has_storage_key{false};
    int priority{50};
    bool is_safe_target{false};
    std::size_t active_page{0};
    std::vector<std::string> workflow_names;
    std::vector<SavedLayoutSnapshot> pages;
};

struct ParsedSpacesFile {
    std::size_t active_space{0};
    std::vector<ParsedSpaceRecord> spaces;
};

Result<ParsedSpacesFile> ParseSpacesJson(std::string_view json) {
    SpaceJsonParser p(json);
    ParsedSpacesFile out{};
    if (!p.Consume('{')) {
        return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected root '{'"));
    }
    if (p.Consume('}')) return out;

    for (;;) {
        auto k = p.ParseString();
        if (!k) return std::unexpected(std::move(k.error()));
        if (!p.Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));

        if (*k == "active_space") {
            auto v = p.ParseInt();
            if (!v) return std::unexpected(std::move(v.error()));
            out.active_space = static_cast<std::size_t>(std::max<std::int32_t>(0, *v));
        } else if (*k == "spaces") {
            if (!p.Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
            if (!p.Consume(']')) {
                for (;;) {
                    if (!p.Consume('{')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '{'"));
                    ParsedSpaceRecord sp{};
                    if (!p.Consume('}')) {
                        for (;;) {
                            auto sk = p.ParseString();
                            if (!sk) return std::unexpected(std::move(sk.error()));
                            if (!p.Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
                            if (*sk == "id") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                sp.id = static_cast<std::uint32_t>(std::max<std::int32_t>(1, *v));
                            } else if (*sk == "name") {
                                auto s = p.ParseString();
                                if (!s) return std::unexpected(std::move(s.error()));
                                sp.name_utf8 = std::move(*s);
                            } else if (*sk == "storage_key") {
                                auto s = p.ParseString();
                                if (!s) return std::unexpected(std::move(s.error()));
                                sp.storage_key_utf8 = std::move(*s);
                                sp.has_storage_key = true;
                            } else if (*sk == "priority") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                sp.priority = *v;
                            } else if (*sk == "safe_target") {
                                auto b = p.ParseBool();
                                if (!b) return std::unexpected(std::move(b.error()));
                                sp.is_safe_target = *b;
                            } else if (*sk == "active_page") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                sp.active_page = static_cast<std::size_t>(std::max<std::int32_t>(0, *v));
                            } else if (*sk == "workflows") {
                                if (!p.Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
                                if (!p.Consume(']')) {
                                    for (;;) {
                                        auto wn = p.ParseString();
                                        if (!wn) return std::unexpected(std::move(wn.error()));
                                        sp.workflow_names.push_back(std::move(*wn));
                                        if (p.Consume(']')) break;
                                        if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                                    }
                                }
                            } else if (*sk == "pages") {
                                if (!p.Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
                                if (!p.Consume(']')) {
                                    for (;;) {
                                        auto pg = p.ParsePageObject();
                                        if (!pg) return std::unexpected(std::move(pg.error()));
                                        sp.pages.push_back(std::move(*pg));
                                        if (p.Consume(']')) break;
                                        if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                                    }
                                }
                            } else {
                                PEEK_TRY(p.SkipValue());
                            }
                            if (p.Consume('}')) break;
                            if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                        }
                    }
                    out.spaces.push_back(std::move(sp));
                    if (p.Consume(']')) break;
                    if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                }
            }
        } else {
            PEEK_TRY(p.SkipValue());
        }

        if (p.Consume('}')) break;
        if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
    }
    return out;
}

} // namespace

DesktopWorkspace& IsolatedDesktop::CurrentPage() noexcept {
    EnsureValidPages();
    return pages[active_page];
}

const DesktopWorkspace& IsolatedDesktop::CurrentPage() const noexcept {
    const std::size_t idx = std::min(active_page, pages.size() - 1U);
    return pages[idx];
}

void IsolatedDesktop::EnsureValidPages() noexcept {
    if (pages.empty()) {
        pages.push_back(DesktopWorkspace{});
    }
    if (active_page >= pages.size()) {
        active_page = pages.size() - 1U;
    }
}

SpaceManager::SpaceManager() {
    IsolatedDesktop primary{};
    primary.id = 1;
    primary.name_utf8 = "学习桌面";
    primary.priority = 100;
    primary.is_safe_target = true;
    primary.pages.push_back(DesktopWorkspace{});
    primary.active_page = 0;
    spaces_.push_back(std::move(primary));
    active_space_ = 0;
    next_space_id_ = 2;
}

void SpaceManager::SetActiveSpaceIndex(std::size_t idx) noexcept {
    if (spaces_.empty()) {
        active_space_ = 0;
        return;
    }
    active_space_ = std::min(idx, spaces_.size() - 1U);
    spaces_[active_space_].EnsureValidPages();
}

std::size_t SpaceManager::AddSpace(std::string custom_name_utf8) {
    if (spaces_.size() >= kMaxSpaces) {
        return active_space_;
    }
    const std::uint32_t id = next_space_id_++;

    if (custom_name_utf8.empty()) {
        std::uint32_t display_num = 1;
        for (;; ++display_num) {
            const std::string candidate = std::format("桌面 {}", display_num);
            bool taken = false;
            for (const auto& existing : spaces_) {
                if (existing.name_utf8 == candidate ||
                    (display_num == 1U &&
                     (existing.IsPrimarySystemDesktop() || existing.name_utf8 == "学习桌面"))) {
                    taken = true;
                    break;
                }
            }
            if (!taken) {
                custom_name_utf8 = candidate;
                break;
            }
        }
    }

    IsolatedDesktop sp{};
    sp.id = id;
    sp.name_utf8 = std::move(custom_name_utf8);
    sp.storage_key_utf8 = std::format("space_{}", id);
    sp.priority = 50;
    sp.is_safe_target = false;
    sp.pages.push_back(DesktopWorkspace{});
    sp.active_page = 0;
    spaces_.push_back(std::move(sp));
    return spaces_.size() - 1U;
}

bool SpaceManager::RemoveSpace(std::size_t space_index) {
    if (spaces_.size() <= 1U || space_index >= spaces_.size()) {
        return false;
    }

    // Strict isolation: do NOT merge or evacuate folders, items, or windows into any other desktop!
    const bool was_safe = spaces_[space_index].is_safe_target;
    spaces_.erase(spaces_.begin() + static_cast<std::ptrdiff_t>(space_index));
    if (active_space_ >= spaces_.size()) {
        active_space_ = spaces_.size() - 1U;
    } else if (active_space_ > space_index) {
        --active_space_;
    }
    spaces_[active_space_].EnsureValidPages();

    if (was_safe) {
        SetSafeTargetSpace(SafeTargetSpaceIndex());
    }
    return true;
}

void SpaceManager::SetSafeTargetSpace(std::size_t space_index) noexcept {
    if (space_index >= spaces_.size()) {
        return;
    }
    for (std::size_t i = 0; i < spaces_.size(); ++i) {
        spaces_[i].is_safe_target = (i == space_index);
        if (i == space_index) {
            spaces_[i].priority = std::max(100, spaces_[i].priority);
        } else if (spaces_[i].priority >= 100) {
            spaces_[i].priority = 50;
        }
    }
}

std::size_t SpaceManager::SafeTargetSpaceIndex() const noexcept {
    for (std::size_t i = 0; i < spaces_.size(); ++i) {
        if (spaces_[i].is_safe_target) {
            return i;
        }
    }
    std::size_t best_idx = 0;
    int best_prio = -999999;
    for (std::size_t i = 0; i < spaces_.size(); ++i) {
        if (spaces_[i].priority > best_prio) {
            best_prio = spaces_[i].priority;
            best_idx = i;
        }
    }
    return best_idx;
}

std::size_t SpaceManager::AddPageToActiveSpace() {
    auto& sp = ActiveSpace();
    sp.EnsureValidPages();
    if (sp.pages.size() < SwipePager::kMaxPagesPerDesktop) {
        DesktopWorkspace next_ws{};
        next_ws.next_deck_id = sp.pages.back().next_deck_id + 10U;
        next_ws.next_item_id = sp.pages.back().next_item_id + 100U;
        sp.pages.push_back(std::move(next_ws));
    }
    return sp.pages.size() - 1U;
}

bool SpaceManager::RemoveEmptyPageFromActiveSpace(std::size_t page_index) {
    auto& sp = ActiveSpace();
    if (sp.pages.size() <= 1U || page_index >= sp.pages.size()) {
        return false;
    }
    if (!sp.pages[page_index].decks.empty() || !sp.pages[page_index].standalone_items.empty()) {
        return false;
    }
    sp.pages.erase(sp.pages.begin() + static_cast<std::ptrdiff_t>(page_index));
    if (sp.active_page >= sp.pages.size()) {
        sp.active_page = sp.pages.size() - 1U;
    }
    return true;
}

bool SpaceManager::MoveStandaloneToPage(
    std::size_t from_page,
    std::size_t standalone_index,
    std::size_t to_page,
    GridCell preferred_cell,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds) {
    auto& sp = ActiveSpace();
    if (from_page == to_page || from_page >= sp.pages.size() || to_page >= sp.pages.size()) {
        return false;
    }
    auto& src_ws = sp.pages[from_page];
    if (standalone_index >= src_ws.standalone_items.size()) {
        return false;
    }
    DeckItem item = std::move(src_ws.standalone_items[standalone_index].item);
    src_ws.standalone_items.erase(src_ws.standalone_items.begin() + static_cast<std::ptrdiff_t>(standalone_index));
    engine.PlaceNewItemAt(sp.pages[to_page], std::move(item), preferred_cell, max_bounds);
    return true;
}

bool SpaceManager::MoveDeckToPage(
    std::size_t from_page,
    std::size_t deck_index,
    std::size_t to_page,
    GridCell preferred_cell,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds) {
    auto& sp = ActiveSpace();
    if (from_page == to_page || from_page >= sp.pages.size() || to_page >= sp.pages.size()) {
        return false;
    }
    auto& src_ws = sp.pages[from_page];
    if (deck_index >= src_ws.decks.size()) {
        return false;
    }
    FolderDeck deck = std::move(src_ws.decks[deck_index]);
    src_ws.decks.erase(src_ws.decks.begin() + static_cast<std::ptrdiff_t>(deck_index));

    auto& dst_ws = sp.pages[to_page];
    const GridCell cell = engine.FindNearestFreeCell(dst_ws, preferred_cell, deck.col_span, deck.row_span, max_bounds);
    deck.id = DeckId{dst_ws.next_deck_id++};
    deck.grid_col = cell.col;
    deck.grid_row = cell.row;
    dst_ws.decks.push_back(std::move(deck));
    return true;
}

bool SpaceManager::MoveStandaloneToSpace(
    std::size_t from_space,
    std::size_t from_page,
    std::size_t standalone_index,
    std::size_t to_space,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds) {
    if (from_space == to_space || from_space >= spaces_.size() || to_space >= spaces_.size()) {
        return false;
    }
    auto& src_sp = spaces_[from_space];
    if (from_page >= src_sp.pages.size() || standalone_index >= src_sp.pages[from_page].standalone_items.size()) {
        return false;
    }
    DeckItem item = std::move(src_sp.pages[from_page].standalone_items[standalone_index].item);
    src_sp.pages[from_page].standalone_items.erase(
        src_sp.pages[from_page].standalone_items.begin() + static_cast<std::ptrdiff_t>(standalone_index));

    PlaceOverflowAwareItem(spaces_[to_space], std::move(item), engine, max_bounds);
    return true;
}

bool SpaceManager::MoveDeckToSpace(
    std::size_t from_space,
    std::size_t from_page,
    std::size_t deck_index,
    std::size_t to_space,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds) {
    if (from_space == to_space || from_space >= spaces_.size() || to_space >= spaces_.size()) {
        return false;
    }
    auto& src_sp = spaces_[from_space];
    if (from_page >= src_sp.pages.size() || deck_index >= src_sp.pages[from_page].decks.size()) {
        return false;
    }
    FolderDeck deck = std::move(src_sp.pages[from_page].decks[deck_index]);
    src_sp.pages[from_page].decks.erase(
        src_sp.pages[from_page].decks.begin() + static_cast<std::ptrdiff_t>(deck_index));

    auto& dst_sp = spaces_[to_space];
    dst_sp.EnsureValidPages();
    auto& dst_ws = dst_sp.pages[0];
    const GridCell pos = engine.FindNearestFreeCell(dst_ws, {deck.grid_col, deck.grid_row}, deck.col_span, deck.row_span, max_bounds);
    deck.id = DeckId{dst_ws.next_deck_id++};
    deck.grid_col = pos.col;
    deck.grid_row = pos.row;
    dst_ws.decks.push_back(std::move(deck));
    return true;
}

std::vector<std::uint32_t> SpaceManager::ReconcileAllWindows(const std::vector<WindowCardEntry>& live_entries) {
    std::vector<std::uint32_t> active_downgraded;
    std::unordered_set<std::uint64_t> globally_assigned;
    globally_assigned.reserve(live_entries.size());

    // 1. Reconcile existing window assignments per space without claiming newly spawned windows yet
    for (std::size_t si = 0; si < spaces_.size(); ++si) {
        auto downgraded = spaces_[si].workflows.ReconcileWindows(live_entries, false);
        if (si == active_space_) {
            active_downgraded = std::move(downgraded);
        }
        for (auto& wf : spaces_[si].workflows.Workflows()) {
            std::vector<std::uint64_t> unique_ids;
            unique_ids.reserve(wf.window_ids.size());
            for (std::uint64_t wid : wf.window_ids) {
                if (globally_assigned.insert(wid).second) {
                    unique_ids.push_back(wid);
                }
            }
            wf.window_ids = std::move(unique_ids);
        }
    }

    // 2. Assign brand-new windows exclusively to the CURRENT active space's active workflow!
    auto& cur_wfs = ActiveSpace().workflows;
    auto& active_wf = cur_wfs.Workflows()[cur_wfs.ActiveIndex()];
    for (const auto& e : live_entries) {
        if (globally_assigned.insert(e.native_id).second) {
            active_wf.window_ids.push_back(e.native_id);
        }
    }

    return active_downgraded;
}

bool SpaceManager::MoveWindowToSpace(std::uint64_t native_id, std::size_t target_space_index) {
    if (target_space_index >= spaces_.size() || native_id == 0) {
        return false;
    }
    const auto src_space_opt = FindSpaceForWindow(native_id);
    if (src_space_opt.has_value() && *src_space_opt == target_space_index) {
        return false;
    }

    std::optional<CompositeGroup> moved_composite;
    if (src_space_opt.has_value()) {
        auto& src_wfs = spaces_[*src_space_opt].workflows;
        if (const auto* cg = src_wfs.FindCompositeForWindow(native_id); cg != nullptr) {
            moved_composite = *cg;
            const std::uint32_t cid = cg->id;
            src_wfs.BreakComposite(cid);
            for (const auto& p : moved_composite->panes) {
                src_wfs.DetachWindowCompletely(p.native_id);
            }
        } else {
            src_wfs.DetachWindowCompletely(native_id);
        }
    }

    auto& dst_wfs = spaces_[target_space_index].workflows;
    auto& dst_wf = dst_wfs.Workflows()[dst_wfs.ActiveIndex()];
    if (moved_composite.has_value()) {
        for (const auto& p : moved_composite->panes) {
            if (std::find(dst_wf.window_ids.begin(), dst_wf.window_ids.end(), p.native_id) == dst_wf.window_ids.end()) {
                dst_wf.window_ids.push_back(p.native_id);
            }
        }
        dst_wf.composites.push_back(std::move(*moved_composite));
    } else {
        dst_wf.window_ids.push_back(native_id);
    }
    return true;
}

std::optional<std::size_t> SpaceManager::FindSpaceForWindow(std::uint64_t native_id) const noexcept {
    for (std::size_t i = 0; i < spaces_.size(); ++i) {
        if (spaces_[i].workflows.FindWorkflowForWindow(native_id).has_value()) {
            return i;
        }
    }
    return std::nullopt;
}

bool SpaceManager::IsWindowInActiveSpace(std::uint64_t native_id) const noexcept {
    const auto owner = FindSpaceForWindow(native_id);
    if (!owner.has_value()) {
        return true; // Newly created window not yet reconciled belongs to active space
    }
    return *owner == active_space_;
}

const CompositeGroup* SpaceManager::FindCompositeAnywhere(std::uint64_t native_id) const noexcept {
    for (const auto& sp : spaces_) {
        if (const auto* cg = sp.workflows.FindCompositeForWindow(native_id); cg != nullptr) {
            return cg;
        }
    }
    return nullptr;
}

CompositeGroup* SpaceManager::FindCompositeAnywhereMut(std::uint64_t native_id) noexcept {
    for (auto& sp : spaces_) {
        if (auto* cg = sp.workflows.FindCompositeForWindowMut(native_id); cg != nullptr) {
            return cg;
        }
    }
    return nullptr;
}

CompositeGroup* SpaceManager::FindCompositeByIdAnywhereMut(std::uint32_t composite_id) noexcept {
    for (auto& sp : spaces_) {
        if (auto* cg = sp.workflows.FindCompositeByIdMut(composite_id); cg != nullptr) {
            return cg;
        }
    }
    return nullptr;
}

SpaceSwitchPlan SpaceManager::BuildSwitchToSpacePlan(
    std::size_t target_space_index,
    const std::vector<WindowCardEntry>& live_entries,
    bool prefer_composite_workflow_for_panic) {
    (void)ReconcileAllWindows(live_entries);

    SpaceSwitchPlan plan{};
    plan.prev_space_index = active_space_;
    plan.next_space_index = std::min(target_space_index, spaces_.size() - 1U);

    if (plan.prev_space_index != plan.next_space_index) {
        for (const auto& wf : spaces_[plan.prev_space_index].workflows.Workflows()) {
            for (std::uint64_t wid : wf.window_ids) {
                plan.outgoing_space_window_ids.push_back(wid);
            }
        }
    }

    SetActiveSpaceIndex(plan.next_space_index);
    auto& dst_sp = spaces_[plan.next_space_index];

    if (prefer_composite_workflow_for_panic) {
        // If the safe target space has a workflow containing a Composite Page (e.g. 1x2 / 2x2 terminals),
        // or a non-empty workflow when current active workflow is empty, prefer it so screen is covered!
        std::size_t chosen_wf = dst_sp.workflows.ActiveIndex();
        if (dst_sp.workflows.Workflows()[chosen_wf].composites.empty()) {
            for (std::size_t wi = 0; wi < dst_sp.workflows.Count(); ++wi) {
                if (!dst_sp.workflows.Workflows()[wi].composites.empty()) {
                    chosen_wf = wi;
                    break;
                }
            }
        }
        if (dst_sp.workflows.Workflows()[chosen_wf].window_ids.empty()) {
            for (std::size_t wi = 0; wi < dst_sp.workflows.Count(); ++wi) {
                if (!dst_sp.workflows.Workflows()[wi].window_ids.empty()) {
                    chosen_wf = wi;
                    break;
                }
            }
        }
        dst_sp.workflows.SetActiveIndex(chosen_wf);
    }

    const std::size_t dst_wf_idx = dst_sp.workflows.ActiveIndex();
    const auto& dst_wf = dst_sp.workflows.Workflows()[dst_wf_idx];

    for (const auto& wf : dst_sp.workflows.Workflows()) {
        for (std::uint64_t wid : wf.window_ids) {
            plan.incoming_space_window_ids.push_back(wid);
        }
    }

    std::unordered_set<std::uint64_t> active_wf_set(dst_wf.window_ids.begin(), dst_wf.window_ids.end());

    // Preserve live Z-order when collecting windows
    for (const auto& e : live_entries) {
        if (active_wf_set.contains(e.native_id)) {
            plan.active_workflow_window_ids.push_back(e.native_id);
        } else {
            plan.inactive_window_ids.push_back(e.native_id);
        }
    }

    if (!dst_wf.composites.empty()) {
        const auto& cg = dst_wf.composites.front();
        plan.active_composite_id = cg.id;
        if (!cg.panes.empty()) {
            const std::size_t fp = std::min(cg.focused_pane, cg.panes.size() - 1U);
            plan.preferred_focus_window_id = cg.panes[fp].native_id;
        }
    } else if (!plan.active_workflow_window_ids.empty()) {
        plan.preferred_focus_window_id = plan.active_workflow_window_ids.front();
    }

    return plan;
}

void SpaceManager::PlaceOverflowAwareItem(
    IsolatedDesktop& space,
    DeckItem item,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds) {
    space.EnsureValidPages();
    const std::size_t max_cells_per_page = static_cast<std::size_t>(
        std::max<std::int32_t>(1, max_bounds.col) * std::max<std::int32_t>(1, max_bounds.row));

    for (std::size_t pi = 0; pi < space.pages.size(); ++pi) {
        auto& ws = space.pages[pi];
        const std::size_t occupied = ws.standalone_items.size() + ws.decks.size() * 4U;
        if (occupied < max_cells_per_page) {
            engine.PlaceNewItemAt(ws, std::move(item), {0, 0}, max_bounds);
            return;
        }
    }

    if (space.pages.size() < SwipePager::kMaxPagesPerDesktop) {
        DesktopWorkspace next_page{};
        next_page.next_deck_id = space.pages.back().next_deck_id + 10U;
        next_page.next_item_id = space.pages.back().next_item_id + 100U;
        engine.PlaceNewItemAt(next_page, std::move(item), {0, 0}, max_bounds);
        space.pages.push_back(std::move(next_page));
    } else {
        engine.PlaceNewItemAt(space.pages.back(), std::move(item), {0, 0}, max_bounds);
    }
}

std::string SpaceManager::SerializeJson() const {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"schema_version\": 2,\n";
    oss << "  \"active_space\": " << active_space_ << ",\n";
    oss << "  \"spaces\": [\n";
    for (std::size_t si = 0; si < spaces_.size(); ++si) {
        const auto& sp = spaces_[si];
        oss << "    {\n";
        oss << "      \"id\": " << sp.id << ",\n";
        oss << "      \"name\": \"" << EscapeJsonStr(sp.name_utf8) << "\",\n";
        oss << "      \"storage_key\": \"" << EscapeJsonStr(sp.storage_key_utf8) << "\",\n";
        oss << "      \"priority\": " << sp.priority << ",\n";
        oss << "      \"safe_target\": " << (sp.is_safe_target ? "true" : "false") << ",\n";
        oss << "      \"active_page\": " << sp.active_page << ",\n";
        oss << "      \"workflows\": [";
        for (std::size_t wi = 0; wi < sp.workflows.Count(); ++wi) {
            if (wi > 0) oss << ", ";
            oss << "\"" << EscapeJsonStr(sp.workflows.Workflows()[wi].name_utf8) << "\"";
        }
        oss << "],\n";
        oss << "      \"pages\": [\n";
        for (std::size_t pi = 0; pi < sp.pages.size(); ++pi) {
            const auto& ws = sp.pages[pi];
            oss << "        {\n";
            oss << "          \"decks\": [\n";
            for (std::size_t di = 0; di < ws.decks.size(); ++di) {
                const auto& d = ws.decks[di];
                oss << "            {\"title\": \"" << EscapeJsonStr(d.title_utf8) << "\", \"col\": "
                    << d.grid_col << ", \"row\": " << d.grid_row << ", \"items\": [";
                for (std::size_t k = 0; k < d.items.size(); ++k) {
                    if (k > 0) oss << ", ";
                    oss << "\"" << EscapeJsonStr(d.items[k].launch_path_utf8) << "\"";
                }
                oss << "]}" << (di + 1 < ws.decks.size() ? "," : "") << "\n";
            }
            oss << "          ],\n";
            oss << "          \"standalone\": [\n";
            for (std::size_t ii = 0; ii < ws.standalone_items.size(); ++ii) {
                const auto& s = ws.standalone_items[ii];
                oss << "            {\"col\": " << s.grid_col << ", \"row\": " << s.grid_row
                    << ", \"path\": \"" << EscapeJsonStr(s.item.launch_path_utf8) << "\"}"
                    << (ii + 1 < ws.standalone_items.size() ? "," : "") << "\n";
            }
            oss << "          ]\n";
            oss << "        }" << (pi + 1 < sp.pages.size() ? "," : "") << "\n";
        }
        oss << "      ]\n";
        oss << "    }" << (si + 1 < spaces_.size() ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";
    return oss.str();
}

void SpaceManager::LoadAndReconcileDesktopItems(
    std::string_view spaces_json_utf8,
    std::string_view legacy_layout_json_utf8,
    const std::vector<DeckItem>& primary_system_items,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds,
    const std::function<std::vector<DeckItem>(std::string_view)>& scan_isolated_dir_fn) {
    // Preserve live runtime window & composite assignments across file-watcher / F5 rescans!
    bool has_live_runtime_state = spaces_.size() > 1U;
    std::unordered_map<std::uint32_t, WorkflowManager> live_workflows_by_id;
    for (auto& existing : spaces_) {
        if (existing.workflows.Count() > 1U) {
            has_live_runtime_state = true;
        }
        for (const auto& wf : existing.workflows.Workflows()) {
            if (!wf.window_ids.empty() || !wf.composites.empty()) {
                has_live_runtime_state = true;
            }
        }
        live_workflows_by_id.emplace(existing.id, existing.workflows);
    }

    std::unordered_map<std::string, DeckItem> primary_by_path;
    std::uint64_t max_item_id = 1;
    for (const auto& item : primary_system_items) {
        primary_by_path.emplace(NormItemPathKey(item.launch_path_utf8), item);
        max_item_id = std::max(max_item_id, item.id.Raw() + 1U);
    }

    // Try Schema v2 `spaces.json` first
    if (!spaces_json_utf8.empty()) {
        if (auto parsed_res = ParseSpacesJson(spaces_json_utf8); parsed_res && !parsed_res->spaces.empty()) {
            std::unordered_set<std::string> primary_placed;
            std::vector<IsolatedDesktop> rebuilt;
            std::uint32_t max_space_id = 2;

            for (std::size_t si = 0; si < parsed_res->spaces.size(); ++si) {
                if (rebuilt.size() >= kMaxSpaces) break;
                const auto& rec = parsed_res->spaces[si];
                IsolatedDesktop sp{};
                sp.id = rec.id;
                max_space_id = std::max(max_space_id, rec.id + 1U);
                sp.name_utf8 = rec.name_utf8.empty() ? std::format("桌面 {}", rec.id) : rec.name_utf8;
                if (rec.has_storage_key) {
                    sp.storage_key_utf8 = rec.storage_key_utf8;
                } else {
                    sp.storage_key_utf8 = (si == 0U && rec.id == 1U) ? std::string{} : std::format("space_{}", rec.id);
                }
                if (sp.storage_key_utf8.starts_with("space_")) {
                    try {
                        const auto parsed_num = static_cast<std::uint32_t>(std::stoul(sp.storage_key_utf8.substr(6)));
                        max_space_id = std::max(max_space_id, parsed_num + 1U);
                    } catch (...) {
                    }
                }
                sp.priority = rec.priority;
                sp.is_safe_target = rec.is_safe_target;

                if (has_live_runtime_state && live_workflows_by_id.contains(sp.id)) {
                    sp.workflows = std::move(live_workflows_by_id[sp.id]);
                } else if (!rec.workflow_names.empty()) {
                    sp.workflows.Workflows()[0].name_utf8 = rec.workflow_names[0];
                    for (std::size_t wi = 1; wi < rec.workflow_names.size() && wi < 8U; ++wi) {
                        (void)sp.workflows.AddWorkflow(rec.workflow_names[wi]);
                    }
                }

                // Strictly separate Primary System Desktop items from Isolated Space folder items!
                std::vector<DeckItem> isolated_items;
                std::unordered_map<std::string, DeckItem> isolated_by_path;
                std::unordered_set<std::string> isolated_placed;
                std::uint64_t space_next_item_id = max_item_id;

                if (!sp.IsPrimarySystemDesktop() && scan_isolated_dir_fn) {
                    isolated_items = scan_isolated_dir_fn(sp.storage_key_utf8);
                    for (const auto& it : isolated_items) {
                        isolated_by_path.emplace(NormItemPathKey(it.launch_path_utf8), it);
                        space_next_item_id = std::max(space_next_item_id, it.id.Raw() + 1U);
                    }
                }

                auto& active_lookup = sp.IsPrimarySystemDesktop() ? primary_by_path : isolated_by_path;
                auto& active_placed = sp.IsPrimarySystemDesktop() ? primary_placed : isolated_placed;

                for (const auto& pg_snap : rec.pages) {
                    if (sp.pages.size() >= SwipePager::kMaxPagesPerDesktop) break;
                    DesktopWorkspace ws{};
                    ws.next_item_id = space_next_item_id;
                    for (const auto& sd : pg_snap.decks) {
                        const GridCell pos = engine.FindNearestFreeCell(ws, {sd.col, sd.row}, 2, 2, max_bounds);
                        FolderDeck deck{};
                        deck.id = DeckId{ws.next_deck_id++};
                        deck.title_utf8 = sd.title_utf8.empty() ? "文件夹" : sd.title_utf8;
                        deck.kind = DeckKind::VirtualGroup;
                        deck.grid_col = pos.col;
                        deck.grid_row = pos.row;
                        deck.col_span = 2;
                        deck.row_span = 2;
                        for (const auto& ip : sd.item_paths_utf8) {
                            const std::string key = NormItemPathKey(ip);
                            if (active_placed.contains(key)) continue;
                            if (auto it = active_lookup.find(key); it != active_lookup.end()) {
                                deck.items.push_back(it->second);
                                active_placed.insert(key);
                            }
                        }
                        ws.decks.push_back(std::move(deck));
                    }
                    for (const auto& ss : pg_snap.standalone) {
                        const std::string key = NormItemPathKey(ss.item_path_utf8);
                        if (active_placed.contains(key)) continue;
                        if (auto it = active_lookup.find(key); it != active_lookup.end()) {
                            const GridCell pos = engine.FindNearestFreeCell(ws, {ss.col, ss.row}, 1, 1, max_bounds);
                            ws.standalone_items.push_back({pos.col, pos.row, it->second});
                            active_placed.insert(key);
                        }
                    }
                    sp.pages.push_back(std::move(ws));
                }

                sp.active_page = rec.active_page;
                sp.EnsureValidPages();

                if (!sp.IsPrimarySystemDesktop()) {
                    for (const auto& item : isolated_items) {
                        const std::string key = NormItemPathKey(item.launch_path_utf8);
                        if (isolated_placed.contains(key)) continue;
                        PlaceOverflowAwareItem(sp, item, engine, max_bounds);
                        isolated_placed.insert(key);
                    }
                }

                rebuilt.push_back(std::move(sp));
            }

            spaces_ = std::move(rebuilt);
            next_space_id_ = std::max<std::uint32_t>(next_space_id_, max_space_id);
            SetActiveSpaceIndex(parsed_res->active_space);

            bool any_safe = false;
            for (const auto& sp : spaces_) {
                if (sp.is_safe_target) any_safe = true;
            }
            if (!any_safe) {
                SetSafeTargetSpace(SafeTargetSpaceIndex());
            }

            // Place any newly created system desktop files ONLY onto the Primary System Desktop!
            IsolatedDesktop* primary_target = nullptr;
            for (auto& sp : spaces_) {
                if (sp.IsPrimarySystemDesktop()) {
                    primary_target = &sp;
                    break;
                }
            }
            if (primary_target != nullptr) {
                for (const auto& item : primary_system_items) {
                    const std::string key = NormItemPathKey(item.launch_path_utf8);
                    if (primary_placed.contains(key)) continue;
                    PlaceOverflowAwareItem(*primary_target, item, engine, max_bounds);
                    primary_placed.insert(key);
                }
            }
            return;
        }
    }

    // Fallback / Seamless Migration from Schema v1 `layout.json` into Space 0 ("学习桌面 ★")
    spaces_.clear();
    IsolatedDesktop primary{};
    primary.id = 1;
    primary.name_utf8 = "学习桌面";
    primary.storage_key_utf8.clear();
    primary.priority = 100;
    primary.is_safe_target = true;

    if (!legacy_layout_json_utf8.empty()) {
        if (auto snap = LayoutSerializer::Deserialize(legacy_layout_json_utf8); snap) {
            primary.pages.push_back(LayoutSerializer::Reconcile(*snap, primary_system_items, engine, max_bounds));
        }
    }
    if (primary.pages.empty()) {
        primary.pages.push_back(DesktopWorkspace{});
        for (const auto& item : primary_system_items) {
            PlaceOverflowAwareItem(primary, item, engine, max_bounds);
        }
    }
    primary.EnsureValidPages();
    spaces_.push_back(std::move(primary));
    active_space_ = 0;
    next_space_id_ = 2;
}

} // namespace peek::core
