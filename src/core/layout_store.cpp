#include "core/layout_store.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace peek::core {

namespace {

std::string EscapeJson(std::string_view s) {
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
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string NormalizePathKey(std::string_view utf8) {
    std::string out(utf8);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return ch < 128 ? static_cast<char>(std::tolower(ch)) : static_cast<char>(ch);
    });
    return out;
}

class MiniJsonParser {
public:
    explicit MiniJsonParser(std::string_view src) noexcept : src_(src) {}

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
            if (c == '"') {
                return out;
            }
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
        if (pos_ < src_.size() && src_[pos_] == '-') {
            ++pos_;
        }
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
            ++pos_;
        }
        if (pos_ == start) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected integer"));
        }
        try {
            return static_cast<std::int32_t>(std::stoi(std::string(src_.substr(start, pos_ - start))));
        } catch (...) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Invalid integer"));
        }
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

private:
    std::string_view src_;
    std::size_t pos_{0};
};

} // namespace

std::string LayoutSerializer::Serialize(const DesktopWorkspace& ws) {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"schema_version\": 1,\n";
    oss << "  \"decks\": [\n";
    for (std::size_t i = 0; i < ws.decks.size(); ++i) {
        const auto& d = ws.decks[i];
        oss << "    {\n";
        oss << "      \"title\": \"" << EscapeJson(d.title_utf8) << "\",\n";
        oss << "      \"col\": " << d.grid_col << ",\n";
        oss << "      \"row\": " << d.grid_row << ",\n";
        oss << "      \"items\": [";
        for (std::size_t k = 0; k < d.items.size(); ++k) {
            if (k > 0) oss << ", ";
            oss << "\"" << EscapeJson(d.items[k].launch_path_utf8) << "\"";
        }
        oss << "]\n";
        oss << "    }" << (i + 1 < ws.decks.size() ? "," : "") << "\n";
    }
    oss << "  ],\n";
    oss << "  \"standalone\": [\n";
    for (std::size_t i = 0; i < ws.standalone_items.size(); ++i) {
        const auto& s = ws.standalone_items[i];
        oss << "    {\"col\": " << s.grid_col << ", \"row\": " << s.grid_row
            << ", \"path\": \"" << EscapeJson(s.item.launch_path_utf8) << "\"}"
            << (i + 1 < ws.standalone_items.size() ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";
    return oss.str();
}

Result<SavedLayoutSnapshot> LayoutSerializer::Deserialize(std::string_view json_utf8) {
    MiniJsonParser p(json_utf8);
    SavedLayoutSnapshot snap{};

    if (!p.Consume('{')) {
        return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected root '{'"));
    }
    if (p.Consume('}')) {
        return snap;
    }

    for (;;) {
        auto key_res = p.ParseString();
        if (!key_res) return std::unexpected(std::move(key_res.error()));
        if (!p.Consume(':')) {
            return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
        }

        if (*key_res == "schema_version") {
            auto v = p.ParseInt();
            if (!v) return std::unexpected(std::move(v.error()));
            snap.schema_version = *v;
        } else if (*key_res == "decks") {
            if (!p.Consume('[')) {
                return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '[' for decks"));
            }
            if (!p.Consume(']')) {
                for (;;) {
                    if (!p.Consume('{')) {
                        return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '{' for deck"));
                    }
                    SavedDeckRecord rec{};
                    if (!p.Consume('}')) {
                        for (;;) {
                            auto fk = p.ParseString();
                            if (!fk) return std::unexpected(std::move(fk.error()));
                            if (!p.Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
                            if (*fk == "title") {
                                auto s = p.ParseString();
                                if (!s) return std::unexpected(std::move(s.error()));
                                rec.title_utf8 = std::move(*s);
                            } else if (*fk == "col") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                rec.col = *v;
                            } else if (*fk == "row") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                rec.row = *v;
                            } else if (*fk == "items") {
                                if (!p.Consume('[')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '['"));
                                if (!p.Consume(']')) {
                                    for (;;) {
                                        auto path = p.ParseString();
                                        if (!path) return std::unexpected(std::move(path.error()));
                                        rec.item_paths_utf8.push_back(std::move(*path));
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
                    snap.decks.push_back(std::move(rec));
                    if (p.Consume(']')) break;
                    if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                }
            }
        } else if (*key_res == "standalone") {
            if (!p.Consume('[')) {
                return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '[' for standalone"));
            }
            if (!p.Consume(']')) {
                for (;;) {
                    if (!p.Consume('{')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected '{'"));
                    SavedStandaloneRecord rec{};
                    if (!p.Consume('}')) {
                        for (;;) {
                            auto fk = p.ParseString();
                            if (!fk) return std::unexpected(std::move(fk.error()));
                            if (!p.Consume(':')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ':'"));
                            if (*fk == "col") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                rec.col = *v;
                            } else if (*fk == "row") {
                                auto v = p.ParseInt();
                                if (!v) return std::unexpected(std::move(v.error()));
                                rec.row = *v;
                            } else if (*fk == "path") {
                                auto s = p.ParseString();
                                if (!s) return std::unexpected(std::move(s.error()));
                                rec.item_path_utf8 = std::move(*s);
                            } else {
                                PEEK_TRY(p.SkipValue());
                            }
                            if (p.Consume('}')) break;
                            if (!p.Consume(',')) return std::unexpected(Error::Make(ErrorDomain::Config, ErrorCode::ParseFailed, "Expected ','"));
                        }
                    }
                    snap.standalone.push_back(std::move(rec));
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

    return snap;
}

DesktopWorkspace LayoutSerializer::Reconcile(
    const SavedLayoutSnapshot& saved,
    const std::vector<DeckItem>& live_items,
    const DesktopLayoutEngine& engine,
    GridCell max_bounds) {
    DesktopWorkspace ws{};
    std::unordered_map<std::string, DeckItem> by_path;
    for (const auto& item : live_items) {
        by_path.emplace(NormalizePathKey(item.launch_path_utf8), item);
        ws.next_item_id = std::max(ws.next_item_id, item.id.Raw() + 1);
    }

    std::unordered_set<std::string> placed;

    for (const auto& sd : saved.decks) {
        const GridCell pos = engine.FindNearestFreeCell(ws, {sd.col, sd.row}, 2, 2, max_bounds);
        FolderDeck deck{};
        deck.id = DeckId{ws.next_deck_id++};
        deck.title_utf8 = sd.title_utf8.empty() ? "文件夹" : sd.title_utf8;
        deck.kind = DeckKind::VirtualGroup;
        deck.grid_col = pos.col;
        deck.grid_row = pos.row;
        deck.col_span = 2;
        deck.row_span = 2;

        for (const auto& p : sd.item_paths_utf8) {
            const std::string key = NormalizePathKey(p);
            if (placed.contains(key)) continue;
            if (auto it = by_path.find(key); it != by_path.end()) {
                deck.items.push_back(it->second);
                placed.insert(key);
            }
        }
        ws.decks.push_back(std::move(deck));
    }

    for (const auto& ss : saved.standalone) {
        const std::string key = NormalizePathKey(ss.item_path_utf8);
        if (placed.contains(key)) continue;
        if (auto it = by_path.find(key); it != by_path.end()) {
            const GridCell pos = engine.FindNearestFreeCell(ws, {ss.col, ss.row}, 1, 1, max_bounds);
            ws.standalone_items.push_back({pos.col, pos.row, it->second});
            placed.insert(key);
        }
    }

    // Any newly created/downloaded desktop items appear directly as standalone 1x1 icons!
    for (const auto& item : live_items) {
        const std::string key = NormalizePathKey(item.launch_path_utf8);
        if (placed.contains(key)) continue;
        engine.PlaceNewItemAt(ws, item, {0, 2}, max_bounds);
        placed.insert(key);
    }

    return ws;
}

} // namespace peek::core
