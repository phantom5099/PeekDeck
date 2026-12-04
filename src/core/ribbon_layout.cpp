#include "core/ribbon_layout.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <unordered_map>
#include <unordered_set>

namespace peek::core {

namespace {

std::string ToLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input) {
        if (c < 128U) {
            out.push_back(static_cast<char>(std::tolower(c)));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

int ScoreMatch(std::string_view haystack_lower, std::string_view needle_lower) noexcept {
    if (needle_lower.empty()) {
        return 100;
    }
    if (haystack_lower.empty()) {
        return 0;
    }

    const std::size_t pos = haystack_lower.find(needle_lower);
    if (pos != std::string_view::npos) {
        return pos == 0 ? 1000 : (600 - static_cast<int>(std::min<std::size_t>(pos, 250)));
    }

    std::size_t ni = 0;
    int consecutive = 0;
    int bonus = 0;
    for (std::size_t hi = 0; hi < haystack_lower.size() && ni < needle_lower.size(); ++hi) {
        if (haystack_lower[hi] == needle_lower[ni]) {
            ++ni;
            ++consecutive;
            bonus += consecutive * 6;
        } else {
            consecutive = 0;
        }
    }
    if (ni == needle_lower.size()) {
        return 150 + std::min(bonus, 200);
    }
    return 0;
}

DipSize BaseRibbonCardSize(DipSize viewport_dip, bool filter_bar_visible) noexcept {
    const float w = std::clamp(viewport_dip.width * 0.43f, 400.0f, 760.0f);
    const float reserved_v = filter_bar_visible ? 268.0f : 220.0f;
    const float avail_h = std::max(240.0f, viewport_dip.height - reserved_v);
    const float h = std::clamp(std::min(avail_h * 0.80f, w / 1.56f), 250.0f, 490.0f);
    return {w, h};
}

} // namespace

WorkflowManager::WorkflowManager() {
    workflows_.push_back(WorkflowGroup{1, "工作流 1", {}, {}, 0, 0.0f});
    active_index_ = 0;
    next_id_ = 2;
    next_composite_id_ = 1;
}

void WorkflowManager::SetActiveIndex(std::size_t idx) noexcept {
    if (workflows_.empty()) {
        active_index_ = 0;
        return;
    }
    active_index_ = std::min(idx, workflows_.size() - 1);
}

std::vector<std::uint32_t> WorkflowManager::ReconcileWindows(
    const std::vector<WindowCardEntry>& live_entries,
    bool assign_unowned_windows) {
    std::vector<std::uint32_t> downgraded_composites;

    if (workflows_.empty()) {
        workflows_.push_back(WorkflowGroup{1, "工作流 1", {}, {}, 0, 0.0f});
        active_index_ = 0;
    }
    active_index_ = std::min(active_index_, workflows_.size() - 1);

    std::unordered_set<std::uint64_t> live_ids;
    live_ids.reserve(live_entries.size());
    for (const auto& e : live_entries) {
        live_ids.insert(e.native_id);
    }

    // Remove closed windows, deduplicate across workflows, and auto-downgrade affected composites!
    std::unordered_set<std::uint64_t> assigned;
    assigned.reserve(live_entries.size());
    for (auto& wf : workflows_) {
        std::vector<std::uint64_t> removed_ids;
        std::vector<std::uint64_t> kept;
        kept.reserve(wf.window_ids.size());
        for (std::uint64_t id : wf.window_ids) {
            if (live_ids.contains(id) && assigned.insert(id).second) {
                kept.push_back(id);
            } else {
                removed_ids.push_back(id);
            }
        }
        wf.window_ids = std::move(kept);

        if (!wf.composites.empty()) {
            std::unordered_set<std::uint64_t> wf_set(wf.window_ids.begin(), wf.window_ids.end());
            for (auto it = wf.composites.begin(); it != wf.composites.end();) {
                std::vector<std::uint64_t> dead_panes = removed_ids;
                for (const auto& p : it->panes) {
                    if (!wf_set.contains(p.native_id)) {
                        dead_panes.push_back(p.native_id);
                    }
                }
                const auto outcome = CompositeLayoutEngine::RemoveAndAutoDowngrade(*it, dead_panes);
                if (it->panes.size() < CompositeLayoutEngine::kMinCompositePanes ||
                    outcome == CompositeDemoteOutcome::DissolvedToStandalone) {
                    it = wf.composites.erase(it);
                } else {
                    if (outcome == CompositeDemoteOutcome::DowngradedKeepComposite) {
                        downgraded_composites.push_back(it->id);
                    }
                    ++it;
                }
            }
        }
    }

    if (assign_unowned_windows) {
        for (const auto& e : live_entries) {
            if (!assigned.contains(e.native_id)) {
                workflows_[active_index_].window_ids.push_back(e.native_id);
                assigned.insert(e.native_id);
            }
        }
    }

    for (auto& wf : workflows_) {
        if (wf.window_ids.empty()) {
            wf.selected_slot = 0;
            wf.scroll_pos = 0.0f;
        } else {
            wf.selected_slot = std::min(wf.selected_slot, wf.window_ids.size() - 1);
            wf.scroll_pos = std::clamp(wf.scroll_pos, 0.0f, static_cast<float>(wf.window_ids.size() - 1));
        }
    }
    return downgraded_composites;
}

std::size_t WorkflowManager::AddWorkflow(std::string custom_name_utf8) {
    const std::uint32_t id = next_id_++;
    std::string name = std::move(custom_name_utf8);
    if (name.empty()) {
        for (std::uint32_t num = 1; num <= 99; ++num) {
            std::string candidate = std::format("工作流 {}", num);
            const bool used = std::any_of(workflows_.begin(), workflows_.end(), [&](const WorkflowGroup& g) {
                return g.name_utf8 == candidate;
            });
            if (!used) {
                name = std::move(candidate);
                break;
            }
        }
        if (name.empty()) {
            name = std::format("工作流 {}", id);
        }
    }
    workflows_.push_back(WorkflowGroup{id, std::move(name), {}, {}, 0, 0.0f});
    return workflows_.size() - 1;
}

bool WorkflowManager::RemoveWorkflow(std::size_t workflow_index) {
    if (workflows_.size() <= 1 || workflow_index >= workflows_.size()) {
        return false;
    }

    const std::size_t target = (workflow_index > 0) ? (workflow_index - 1) : 1;
    auto& dst = workflows_[target].window_ids;
    for (std::uint64_t id : workflows_[workflow_index].window_ids) {
        if (std::find(dst.begin(), dst.end(), id) == dst.end()) {
            dst.push_back(id);
        }
    }
    for (auto& cg : workflows_[workflow_index].composites) {
        workflows_[target].composites.push_back(std::move(cg));
    }

    workflows_.erase(workflows_.begin() + static_cast<std::ptrdiff_t>(workflow_index));
    if (active_index_ >= workflows_.size()) {
        active_index_ = workflows_.size() - 1;
    } else if (active_index_ > workflow_index) {
        --active_index_;
    }
    return true;
}

void WorkflowManager::DetachWindowCompletely(
    std::uint64_t native_id,
    std::vector<std::uint32_t>* out_downgraded) {
    for (auto& wf : workflows_) {
        std::erase(wf.window_ids, native_id);
        for (auto it = wf.composites.begin(); it != wf.composites.end();) {
            if (it->ContainsWindow(native_id)) {
                const auto outcome = CompositeLayoutEngine::RemoveAndAutoDowngrade(*it, {native_id});
                if (outcome == CompositeDemoteOutcome::DissolvedToStandalone ||
                    it->panes.size() < CompositeLayoutEngine::kMinCompositePanes) {
                    it = wf.composites.erase(it);
                } else {
                    if (outcome == CompositeDemoteOutcome::DowngradedKeepComposite && out_downgraded != nullptr) {
                        out_downgraded->push_back(it->id);
                    }
                    ++it;
                }
            } else {
                ++it;
            }
        }
    }
}

bool WorkflowManager::MoveWindowToWorkflow(std::uint64_t native_id, std::size_t target_workflow_index) {
    if (target_workflow_index >= workflows_.size()) {
        return false;
    }
    if (const auto* cg = FindCompositeForWindow(native_id); cg != nullptr) {
        return MoveCompositeToWorkflow(cg->id, target_workflow_index);
    }
    DetachWindowCompletely(native_id);
    workflows_[target_workflow_index].window_ids.push_back(native_id);
    return true;
}

bool WorkflowManager::MoveCompositeToWorkflow(std::uint32_t composite_id, std::size_t target_workflow_index) {
    if (target_workflow_index >= workflows_.size()) {
        return false;
    }
    const auto src_wf_opt = FindWorkflowForComposite(composite_id);
    if (!src_wf_opt.has_value() || *src_wf_opt == target_workflow_index) {
        return false;
    }

    auto& src_wf = workflows_[*src_wf_opt];
    auto& dst_wf = workflows_[target_workflow_index];

    auto it = std::find_if(src_wf.composites.begin(), src_wf.composites.end(), [&](const CompositeGroup& c) {
        return c.id == composite_id;
    });
    if (it == src_wf.composites.end()) {
        return false;
    }

    CompositeGroup moved = std::move(*it);
    src_wf.composites.erase(it);

    for (const auto& pane : moved.panes) {
        std::erase(src_wf.window_ids, pane.native_id);
        if (std::find(dst_wf.window_ids.begin(), dst_wf.window_ids.end(), pane.native_id) == dst_wf.window_ids.end()) {
            dst_wf.window_ids.push_back(pane.native_id);
        }
    }
    dst_wf.composites.push_back(std::move(moved));
    return true;
}

std::optional<std::uint32_t> WorkflowManager::MergeWindowsIntoComposite(
    std::size_t target_workflow_index,
    std::uint64_t anchor_window_id,
    std::uint64_t incoming_window_id) {
    if (target_workflow_index >= workflows_.size() ||
        anchor_window_id == 0 || incoming_window_id == 0 ||
        anchor_window_id == incoming_window_id) {
        return std::nullopt;
    }

    // If incoming window belongs to another composite, cleanly detach/downgrade that old composite first
    auto& dst_wf = workflows_[target_workflow_index];
    if (const auto* existing_anchor_cg = FindCompositeForWindow(anchor_window_id);
        existing_anchor_cg != nullptr && existing_anchor_cg->ContainsWindow(incoming_window_id)) {
        return std::nullopt;
    }
    if (const auto* existing_anchor_cg = FindCompositeForWindow(anchor_window_id);
        existing_anchor_cg != nullptr &&
        existing_anchor_cg->panes.size() >= CompositeLayoutEngine::kMaxCompositePanes) {
        return std::nullopt;
    }

    DetachWindowCompletely(incoming_window_id);
    if (std::find(dst_wf.window_ids.begin(), dst_wf.window_ids.end(), anchor_window_id) == dst_wf.window_ids.end()) {
        DetachWindowCompletely(anchor_window_id);
        dst_wf.window_ids.push_back(anchor_window_id);
    }
    dst_wf.window_ids.push_back(incoming_window_id);

    // Case 1: Anchor is already in a CompositeGroup (< 4 panes) -> upgrade 2->3 or 3->4!
    for (auto& cg : dst_wf.composites) {
        if (cg.ContainsWindow(anchor_window_id)) {
            if (cg.panes.size() >= CompositeLayoutEngine::kMaxCompositePanes) {
                return std::nullopt;
            }
            cg.panes.push_back(CompositePaneSlot{incoming_window_id, {}, {}, false});
            cg.spec = CompositeLayoutEngine::DefaultSpecForCount(cg.panes.size());
            for (auto& p : cg.panes) {
                p.has_calibrated = false;
            }
            cg.focused_pane = cg.panes.size() - 1U;
            return cg.id;
        }
    }

    // Case 2: Both are standalone windows -> create a new 1x2 Left/Right CompositeGroup!
    CompositeGroup fresh{};
    fresh.id = next_composite_id_++;
    fresh.spec = CompositeSpecKind::Split1x2;
    fresh.panes = {
        CompositePaneSlot{anchor_window_id, {}, {}, false},
        CompositePaneSlot{incoming_window_id, {}, {}, false},
    };
    fresh.focused_pane = 1U;
    const std::uint32_t new_id = fresh.id;
    dst_wf.composites.push_back(std::move(fresh));
    return new_id;
}

bool WorkflowManager::BreakComposite(std::uint32_t composite_id) {
    for (auto& wf : workflows_) {
        const auto erased = std::erase_if(wf.composites, [&](const CompositeGroup& cg) {
            return cg.id == composite_id;
        });
        if (erased > 0) {
            return true;
        }
    }
    return false;
}

bool WorkflowManager::ToggleTwoPaneOrientation(std::uint32_t composite_id) {
    auto* cg = FindCompositeByIdMut(composite_id);
    if (cg == nullptr) {
        return false;
    }
    if (cg->panes.size() == 2U) {
        cg->spec = (cg->spec == CompositeSpecKind::Split1x2)
            ? CompositeSpecKind::Split2x1
            : CompositeSpecKind::Split1x2;
    }
    for (auto& p : cg->panes) {
        p.has_calibrated = false;
    }
    return true;
}

CompositeDemoteOutcome WorkflowManager::HandleWindowSpecViolation(
    std::uint64_t violating_window_id,
    std::uint32_t* out_affected_composite_id) {
    for (auto& wf : workflows_) {
        for (auto it = wf.composites.begin(); it != wf.composites.end(); ++it) {
            if (!it->ContainsWindow(violating_window_id)) {
                continue;
            }
            const std::uint32_t cid = it->id;
            if (out_affected_composite_id != nullptr) {
                *out_affected_composite_id = cid;
            }
            const auto outcome = CompositeLayoutEngine::RemoveAndAutoDowngrade(*it, {violating_window_id});
            if (outcome == CompositeDemoteOutcome::DissolvedToStandalone ||
                it->panes.size() < CompositeLayoutEngine::kMinCompositePanes) {
                wf.composites.erase(it);
                return CompositeDemoteOutcome::DissolvedToStandalone;
            }
            return outcome;
        }
    }
    return CompositeDemoteOutcome::Unchanged;
}

const CompositeGroup* WorkflowManager::FindCompositeForWindow(std::uint64_t native_id) const noexcept {
    for (const auto& wf : workflows_) {
        for (const auto& cg : wf.composites) {
            if (cg.ContainsWindow(native_id)) {
                return &cg;
            }
        }
    }
    return nullptr;
}

CompositeGroup* WorkflowManager::FindCompositeForWindowMut(std::uint64_t native_id) noexcept {
    for (auto& wf : workflows_) {
        for (auto& cg : wf.composites) {
            if (cg.ContainsWindow(native_id)) {
                return &cg;
            }
        }
    }
    return nullptr;
}

const CompositeGroup* WorkflowManager::FindCompositeById(std::uint32_t composite_id) const noexcept {
    for (const auto& wf : workflows_) {
        for (const auto& cg : wf.composites) {
            if (cg.id == composite_id) {
                return &cg;
            }
        }
    }
    return nullptr;
}

CompositeGroup* WorkflowManager::FindCompositeByIdMut(std::uint32_t composite_id) noexcept {
    for (auto& wf : workflows_) {
        for (auto& cg : wf.composites) {
            if (cg.id == composite_id) {
                return &cg;
            }
        }
    }
    return nullptr;
}

std::optional<std::size_t> WorkflowManager::FindWorkflowForWindow(std::uint64_t native_id) const noexcept {
    for (std::size_t i = 0; i < workflows_.size(); ++i) {
        const auto& ids = workflows_[i].window_ids;
        if (std::find(ids.begin(), ids.end(), native_id) != ids.end()) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> WorkflowManager::FindWorkflowForComposite(std::uint32_t composite_id) const noexcept {
    for (std::size_t i = 0; i < workflows_.size(); ++i) {
        for (const auto& cg : workflows_[i].composites) {
            if (cg.id == composite_id) {
                return i;
            }
        }
    }
    return std::nullopt;
}

std::vector<std::size_t> WorkflowManager::FilterWorkflowEntries(
    std::size_t workflow_index,
    const std::vector<WindowCardEntry>& entries,
    std::string_view query_utf8) const {
    if (workflow_index >= workflows_.size()) {
        return {};
    }

    // Preserve live Z-order for entries belonging to this workflow
    std::unordered_set<std::uint64_t> wf_set(
        workflows_[workflow_index].window_ids.begin(),
        workflows_[workflow_index].window_ids.end());

    std::vector<std::size_t> in_wf;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (wf_set.contains(entries[i].native_id)) {
            in_wf.push_back(i);
        }
    }

    while (!query_utf8.empty() && query_utf8.front() == ' ') query_utf8.remove_prefix(1);
    while (!query_utf8.empty() && query_utf8.back() == ' ') query_utf8.remove_suffix(1);
    if (query_utf8.empty()) {
        return in_wf;
    }

    const std::string needle = ToLowerAscii(query_utf8);
    struct Scored {
        std::size_t index{0};
        int score{0};
    };
    std::vector<Scored> scored;
    scored.reserve(in_wf.size());
    for (std::size_t idx : in_wf) {
        const int s_title = ScoreMatch(ToLowerAscii(entries[idx].title_utf8), needle);
        const int s_proc = ScoreMatch(ToLowerAscii(entries[idx].process_name_utf8), needle);
        const int best = std::max(s_title, s_proc);
        if (best > 0) {
            scored.push_back({idx, best});
        }
    }
    std::stable_sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });

    std::vector<std::size_t> out;
    out.reserve(scored.size());
    for (const auto& s : scored) {
        out.push_back(s.index);
    }
    return out;
}

std::vector<WorkflowDisplaySlot> WorkflowManager::BuildDisplaySlots(
    std::size_t workflow_index,
    const std::vector<WindowCardEntry>& entries,
    std::string_view query_utf8) const {
    if (workflow_index >= workflows_.size()) {
        return {};
    }

    while (!query_utf8.empty() && query_utf8.front() == ' ') query_utf8.remove_prefix(1);
    while (!query_utf8.empty() && query_utf8.back() == ' ') query_utf8.remove_suffix(1);
    const std::string needle = ToLowerAscii(query_utf8);

    const auto& wf = workflows_[workflow_index];
    std::unordered_set<std::uint64_t> wf_set(wf.window_ids.begin(), wf.window_ids.end());

    std::unordered_map<std::uint64_t, std::size_t> id_to_entry;
    id_to_entry.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (wf_set.contains(entries[i].native_id)) {
            id_to_entry.emplace(entries[i].native_id, i);
        }
    }

    struct ScoredSlot {
        WorkflowDisplaySlot slot;
        int score{100};
    };
    std::vector<ScoredSlot> candidates;
    std::unordered_set<std::uint32_t> emitted_composites;

    // Walk live Z-order (`entries`), emitting a CompositeGroup card at the position of its most-recent pane
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::uint64_t wid = entries[i].native_id;
        if (!wf_set.contains(wid)) {
            continue;
        }

        const CompositeGroup* cg = nullptr;
        for (const auto& c : wf.composites) {
            if (c.ContainsWindow(wid)) {
                cg = &c;
                break;
            }
        }

        if (cg != nullptr) {
            if (!emitted_composites.insert(cg->id).second) {
                continue;
            }
            WorkflowDisplaySlot ds{};
            ds.composite_id = cg->id;
            ds.composite_spec = cg->spec;
            int best_score = needle.empty() ? 100 : 0;
            for (const auto& pane : cg->panes) {
                if (auto it = id_to_entry.find(pane.native_id); it != id_to_entry.end()) {
                    ds.entry_indices.push_back(it->second);
                    if (!needle.empty()) {
                        const auto& ent = entries[it->second];
                        best_score = std::max(
                            best_score,
                            std::max(
                                ScoreMatch(ToLowerAscii(ent.title_utf8), needle),
                                ScoreMatch(ToLowerAscii(ent.process_name_utf8), needle)));
                    }
                }
            }
            if (ds.entry_indices.size() >= 2U) {
                if (best_score > 0) {
                    candidates.push_back({std::move(ds), best_score});
                }
            } else if (ds.entry_indices.size() == 1U) {
                WorkflowDisplaySlot fallback{};
                fallback.entry_indices = ds.entry_indices;
                if (best_score > 0) {
                    candidates.push_back({std::move(fallback), best_score});
                }
            }
        } else {
            int score = 100;
            if (!needle.empty()) {
                score = std::max(
                    ScoreMatch(ToLowerAscii(entries[i].title_utf8), needle),
                    ScoreMatch(ToLowerAscii(entries[i].process_name_utf8), needle));
            }
            if (score > 0) {
                WorkflowDisplaySlot ds{};
                ds.entry_indices = {i};
                candidates.push_back({std::move(ds), score});
            }
        }
    }

    if (!needle.empty()) {
        std::stable_sort(candidates.begin(), candidates.end(), [](const ScoredSlot& a, const ScoredSlot& b) {
            return a.score > b.score;
        });
    }

    std::vector<WorkflowDisplaySlot> out;
    out.reserve(candidates.size());
    for (auto& c : candidates) {
        out.push_back(std::move(c.slot));
    }
    return out;
}

std::vector<std::size_t> RibbonLayoutEngine::FilterEntries(
    const std::vector<WindowCardEntry>& entries,
    std::string_view query_utf8) {
    while (!query_utf8.empty() && query_utf8.front() == ' ') query_utf8.remove_prefix(1);
    while (!query_utf8.empty() && query_utf8.back() == ' ') query_utf8.remove_suffix(1);

    std::vector<std::size_t> result;
    if (query_utf8.empty()) {
        result.reserve(entries.size());
        for (std::size_t i = 0; i < entries.size(); ++i) {
            result.push_back(i);
        }
        return result;
    }

    const std::string needle = ToLowerAscii(query_utf8);
    struct Scored {
        std::size_t index{0};
        int score{0};
    };
    std::vector<Scored> scored;
    scored.reserve(entries.size());

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const int s_title = ScoreMatch(ToLowerAscii(entries[i].title_utf8), needle);
        const int s_proc = ScoreMatch(ToLowerAscii(entries[i].process_name_utf8), needle);
        const int best = std::max(s_title, s_proc);
        if (best > 0) {
            scored.push_back({i, best});
        }
    }

    std::stable_sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });

    result.reserve(scored.size());
    for (const auto& s : scored) {
        result.push_back(s.index);
    }
    return result;
}

void RibbonLayoutEngine::PopulateCardSubRects(RibbonCardGeometry& card) {
    const DipRect r = card.card_rect;
    card.header_rect = {r.x, r.y, r.width, kCardHeaderHeightDip};
    card.preview_rect = {
        r.x + kCardInnerPadDip,
        r.y + kCardHeaderHeightDip + 2.0f,
        std::max(16.0f, r.width - kCardInnerPadDip * 2.0f),
        std::max(16.0f, r.height - kCardHeaderHeightDip - kCardInnerPadDip - 2.0f),
    };

    const float btn_y = r.y + (kCardHeaderHeightDip - kActionBtnSizeDip) * 0.5f;
    const float right_edge = r.Right() - kCardInnerPadDip;
    for (std::size_t i = 0; i < 5; ++i) {
        // Indices 0..4: SnapLeft, SnapRight, Maximize, Pin/CycleSpec, Close/BreakComposite (left-to-right)
        const std::size_t from_right = 4 - i;
        const float bx =
            right_edge - kActionBtnSizeDip -
            static_cast<float>(from_right) * (kActionBtnSizeDip + kActionBtnGapDip);
        card.action_rects[i] = {bx, btn_y, kActionBtnSizeDip, kActionBtnSizeDip};
    }
    // Index 6: MoveDownWorkflow (↓) placed to the left of SnapLeft with an 8 DIP group gap
    card.action_rects[6] = {
        card.action_rects[0].x - (kActionBtnSizeDip + 8.0f),
        btn_y,
        kActionBtnSizeDip,
        kActionBtnSizeDip,
    };
    // Index 5: MoveUpWorkflow (↑) placed immediately to the left of MoveDownWorkflow
    card.action_rects[5] = {
        card.action_rects[6].x - (kActionBtnSizeDip + kActionBtnGapDip),
        btn_y,
        kActionBtnSizeDip,
        kActionBtnSizeDip,
    };

    if (card.IsComposite()) {
        card.sub_preview_rects =
            CompositeLayoutEngine::ComputeCardSubPreviewRects(card.composite_spec, card.preview_rect, 5.0f);
    } else {
        card.sub_preview_rects.clear();
    }
}

float RibbonLayoutEngine::RibbonStepWidthDip(DipSize viewport_dip) noexcept {
    const DipSize base = BaseRibbonCardSize(viewport_dip, false);
    return base.width + kRibbonGapDip;
}

float RibbonLayoutEngine::RibbonRowStepHeightDip(DipSize viewport_dip, bool filter_bar_visible) noexcept {
    const DipSize base = BaseRibbonCardSize(viewport_dip, filter_bar_visible);
    return base.height * 0.86f + 64.0f;
}

DipRect RibbonLayoutEngine::ComputeEmptyWorkflowCardRect(
    DipSize viewport_dip,
    bool filter_bar_visible,
    float vertical_row_delta) noexcept {
    const DipSize base = BaseRibbonCardSize(viewport_dip, filter_bar_visible);
    const float row_focus = std::clamp(1.0f - std::fabs(vertical_row_delta), 0.0f, 1.0f);
    const float row_scale = 0.78f + 0.22f * row_focus;
    const float top_offset = filter_bar_visible ? 162.0f : 118.0f;
    const float bottom_margin = 56.0f;
    const float band_h = std::max(base.height, viewport_dip.height - top_offset - bottom_margin);
    const float row_step_y = RibbonRowStepHeightDip(viewport_dip, filter_bar_visible);

    const float cw = base.width * 0.72f * row_scale;
    const float ch = base.height * 0.68f * row_scale;
    const float cx = viewport_dip.width * 0.5f;
    const float cy = top_offset + band_h * 0.5f + vertical_row_delta * row_step_y;
    return {cx - cw * 0.5f, cy - ch * 0.5f, cw, ch};
}

std::vector<RibbonCardGeometry> RibbonLayoutEngine::ComputeRibbonLayout(
    DipSize viewport_dip,
    const std::vector<WindowCardEntry>& entries,
    const std::vector<std::size_t>& filtered_indices,
    float scroll_index,
    bool filter_bar_visible,
    float vertical_row_delta,
    std::size_t workflow_index) noexcept {
    std::vector<WorkflowDisplaySlot> slots;
    slots.reserve(filtered_indices.size());
    for (std::size_t idx : filtered_indices) {
        slots.push_back(WorkflowDisplaySlot{0, CompositeSpecKind::Split1x2, {idx}});
    }
    return ComputeRibbonSlotLayout(
        viewport_dip,
        entries,
        slots,
        scroll_index,
        filter_bar_visible,
        vertical_row_delta,
        workflow_index);
}

std::vector<RibbonCardGeometry> RibbonLayoutEngine::ComputeRibbonSlotLayout(
    DipSize viewport_dip,
    const std::vector<WindowCardEntry>& entries,
    const std::vector<WorkflowDisplaySlot>& display_slots,
    float scroll_index,
    bool filter_bar_visible,
    float vertical_row_delta,
    std::size_t workflow_index) {
    std::vector<RibbonCardGeometry> out;
    if (display_slots.empty() || viewport_dip.width <= 1.0f || viewport_dip.height <= 1.0f) {
        return out;
    }

    const float abs_row = std::fabs(vertical_row_delta);
    if (abs_row > 1.35f) {
        return out;
    }

    const DipSize base = BaseRibbonCardSize(viewport_dip, filter_bar_visible);
    const float row_focus = std::clamp(1.0f - abs_row, 0.0f, 1.0f);
    const float row_scale = 0.76f + 0.24f * row_focus;
    const float row_opacity = std::clamp(0.36f + 0.64f * row_focus, 0.0f, 1.0f);

    const float step_x = (base.width + kRibbonGapDip) * (0.86f + 0.14f * row_focus);
    const float center_x = viewport_dip.width * 0.5f;
    const float top_offset = filter_bar_visible ? 162.0f : 118.0f;
    const float bottom_margin = 56.0f;
    const float band_h = std::max(base.height, viewport_dip.height - top_offset - bottom_margin);
    const float row_step_y = RibbonRowStepHeightDip(viewport_dip, filter_bar_visible);
    const float center_y = top_offset + band_h * 0.5f + vertical_row_delta * row_step_y;

    out.reserve(display_slots.size());
    for (std::size_t slot = 0; slot < display_slots.size(); ++slot) {
        const auto& ds = display_slots[slot];
        if (ds.entry_indices.empty() || ds.entry_indices.front() >= entries.size()) {
            continue;
        }

        const float delta = static_cast<float>(slot) - scroll_index;
        const float abs_delta = std::fabs(delta);
        const float focus = std::clamp(1.0f - abs_delta, 0.0f, 1.0f);
        const float scale = (0.90f + 0.10f * focus) * row_scale;

        const float cw = base.width * scale;
        const float ch = base.height * scale;
        const float cx = center_x + delta * step_x;
        const float cy = center_y + (1.0f - focus) * 10.0f * row_focus;

        RibbonCardGeometry g{};
        g.workflow_index = workflow_index;
        g.entry_index = ds.entry_indices.front();
        g.filtered_slot = slot;
        g.composite_id = ds.composite_id;
        g.composite_spec = ds.composite_spec;
        g.member_entries = ds.entry_indices;
        g.card_rect = {cx - cw * 0.5f, cy - ch * 0.5f, cw, ch};
        g.focus_weight = focus * row_focus;
        g.row_focus_weight = row_focus;
        const float col_opacity = std::clamp(1.0f - std::max(0.0f, abs_delta - 0.85f) * 0.35f, 0.35f, 1.0f);
        g.opacity = col_opacity * row_opacity;
        g.visible =
            (g.card_rect.Right() > -8.0f) &&
            (g.card_rect.Left() < viewport_dip.width + 8.0f) &&
            (g.card_rect.Bottom() > top_offset - 12.0f) &&
            (g.card_rect.Top() < viewport_dip.height + 12.0f);
        PopulateCardSubRects(g);
        out.push_back(std::move(g));
    }

    return out;
}

std::vector<RibbonCardGeometry> RibbonLayoutEngine::ComputeGridLayout(
    DipSize viewport_dip,
    const std::vector<WindowCardEntry>& entries,
    const std::vector<std::size_t>& filtered_indices,
    bool filter_bar_visible,
    std::size_t workflow_index) noexcept {
    std::vector<WorkflowDisplaySlot> slots;
    slots.reserve(filtered_indices.size());
    for (std::size_t idx : filtered_indices) {
        slots.push_back(WorkflowDisplaySlot{0, CompositeSpecKind::Split1x2, {idx}});
    }
    return ComputeGridSlotLayout(viewport_dip, entries, slots, filter_bar_visible, workflow_index);
}

std::vector<RibbonCardGeometry> RibbonLayoutEngine::ComputeGridSlotLayout(
    DipSize viewport_dip,
    const std::vector<WindowCardEntry>& entries,
    const std::vector<WorkflowDisplaySlot>& display_slots,
    bool filter_bar_visible,
    std::size_t workflow_index) {
    std::vector<RibbonCardGeometry> out;
    const std::size_t n = display_slots.size();
    if (n == 0 || viewport_dip.width <= 1.0f || viewport_dip.height <= 1.0f) {
        return out;
    }

    std::size_t cols = 1;
    if (n == 2) cols = 2;
    else if (n <= 6) cols = 3;
    else if (n <= 12) cols = 4;
    else cols = 5;

    const std::size_t rows = (n + cols - 1) / cols;
    const float margin_x = std::clamp(viewport_dip.width * 0.06f, 36.0f, 96.0f);
    const float top_y = filter_bar_visible ? 166.0f : 122.0f;
    const float bottom_margin = 58.0f;
    constexpr float kGap = 20.0f;

    const float avail_w = std::max(260.0f, viewport_dip.width - margin_x * 2.0f);
    const float avail_h = std::max(200.0f, viewport_dip.height - top_y - bottom_margin);

    const float max_cw = (avail_w - kGap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float max_ch = (avail_h - kGap * static_cast<float>(rows - 1)) / static_cast<float>(rows);

    const float cw = std::clamp(std::min(max_cw, max_ch * 1.56f), 200.0f, 520.0f);
    const float ch = std::clamp(std::min(max_ch, cw / 1.56f), 150.0f, 340.0f);

    const float total_h = static_cast<float>(rows) * ch + static_cast<float>(rows - 1) * kGap;
    const float start_y = top_y + std::max(0.0f, (avail_h - total_h) * 0.5f);

    out.reserve(n);
    for (std::size_t slot = 0; slot < n; ++slot) {
        const auto& ds = display_slots[slot];
        if (ds.entry_indices.empty() || ds.entry_indices.front() >= entries.size()) continue;

        const std::size_t r = slot / cols;
        const std::size_t c = slot % cols;
        const std::size_t items_in_row = (r + 1 == rows) ? (n - r * cols) : cols;
        const float row_w =
            static_cast<float>(items_in_row) * cw +
            static_cast<float>(items_in_row > 0 ? items_in_row - 1 : 0) * kGap;
        const float start_x = (viewport_dip.width - row_w) * 0.5f;

        RibbonCardGeometry g{};
        g.workflow_index = workflow_index;
        g.entry_index = ds.entry_indices.front();
        g.filtered_slot = slot;
        g.composite_id = ds.composite_id;
        g.composite_spec = ds.composite_spec;
        g.member_entries = ds.entry_indices;
        g.card_rect = {
            start_x + static_cast<float>(c) * (cw + kGap),
            start_y + static_cast<float>(r) * (ch + kGap),
            cw,
            ch,
        };
        g.focus_weight = 0.0f;
        g.row_focus_weight = 1.0f;
        g.opacity = 1.0f;
        g.visible = true;
        PopulateCardSubRects(g);
        out.push_back(std::move(g));
    }
    return out;
}

ClippedThumbRects RibbonLayoutEngine::ComputeClippedThumbnailRects(
    PxRect preview_px,
    PxSize viewport_px,
    PxSize source_px) noexcept {
    ClippedThumbRects out{};
    if (preview_px.width <= 2 || preview_px.height <= 2 ||
        viewport_px.width <= 0 || viewport_px.height <= 0 ||
        source_px.width <= 0 || source_px.height <= 0) {
        return out;
    }

    const double scale_x = static_cast<double>(preview_px.width) / static_cast<double>(source_px.width);
    const double scale_y = static_cast<double>(preview_px.height) / static_cast<double>(source_px.height);
    const double scale = std::min(scale_x, scale_y);

    const double fit_w = static_cast<double>(source_px.width) * scale;
    const double fit_h = static_cast<double>(source_px.height) * scale;
    const double fit_left = static_cast<double>(preview_px.x) + (static_cast<double>(preview_px.width) - fit_w) * 0.5;
    const double fit_top = static_cast<double>(preview_px.y) + (static_cast<double>(preview_px.height) - fit_h) * 0.5;
    const double fit_right = fit_left + fit_w;
    const double fit_bottom = fit_top + fit_h;

    const double clip_left = std::max(0.0, fit_left);
    const double clip_top = std::max(0.0, fit_top);
    const double clip_right = std::min(static_cast<double>(viewport_px.width), fit_right);
    const double clip_bottom = std::min(static_cast<double>(viewport_px.height), fit_bottom);

    if (clip_right - clip_left < 4.0 || clip_bottom - clip_top < 4.0) {
        return out;
    }

    const double u0 = (clip_left - fit_left) / fit_w;
    const double v0 = (clip_top - fit_top) / fit_h;
    const double u1 = (clip_right - fit_left) / fit_w;
    const double v1 = (clip_bottom - fit_top) / fit_h;

    const std::int32_t sx0 = std::clamp(
        static_cast<std::int32_t>(std::lround(u0 * static_cast<double>(source_px.width))),
        0,
        source_px.width - 1);
    const std::int32_t sy0 = std::clamp(
        static_cast<std::int32_t>(std::lround(v0 * static_cast<double>(source_px.height))),
        0,
        source_px.height - 1);
    const std::int32_t sx1 = std::clamp(
        static_cast<std::int32_t>(std::lround(u1 * static_cast<double>(source_px.width))),
        sx0 + 1,
        source_px.width);
    const std::int32_t sy1 = std::clamp(
        static_cast<std::int32_t>(std::lround(v1 * static_cast<double>(source_px.height))),
        sy0 + 1,
        source_px.height);

    const std::int32_t dx0 = static_cast<std::int32_t>(std::lround(clip_left));
    const std::int32_t dy0 = static_cast<std::int32_t>(std::lround(clip_top));
    const std::int32_t dx1 = static_cast<std::int32_t>(std::lround(clip_right));
    const std::int32_t dy1 = static_cast<std::int32_t>(std::lround(clip_bottom));

    out.dest_px = {dx0, dy0, dx1 - dx0, dy1 - dy0};
    out.src_px = {sx0, sy0, sx1 - sx0, sy1 - sy0};
    out.visible = (out.dest_px.width >= 4 && out.dest_px.height >= 4);
    return out;
}

std::optional<std::size_t> RibbonLayoutEngine::HitTestCard(
    const std::vector<RibbonCardGeometry>& cards,
    DipPoint pt) noexcept {
    std::optional<std::size_t> best;
    float best_priority = -1.0f;
    for (std::size_t i = 0; i < cards.size(); ++i) {
        if (!cards[i].visible || !cards[i].card_rect.Contains(pt)) {
            continue;
        }
        const float priority = cards[i].row_focus_weight * 2.0f + cards[i].focus_weight;
        if (priority >= best_priority) {
            best = i;
            best_priority = priority;
        }
    }
    return best;
}

CardQuickAction RibbonLayoutEngine::HitTestQuickAction(
    const RibbonCardGeometry& card,
    DipPoint pt,
    bool include_move_workflow) noexcept {
    if (include_move_workflow) {
        if (card.action_rects[5].Contains(pt)) {
            return CardQuickAction::MoveUpWorkflow;
        }
        if (card.action_rects[6].Contains(pt)) {
            return CardQuickAction::MoveDownWorkflow;
        }
    }
    if (card.IsComposite()) {
        if (card.action_rects[3].Contains(pt)) {
            return CardQuickAction::CycleCompositeSpec;
        }
        if (card.action_rects[4].Contains(pt)) {
            return CardQuickAction::BreakComposite;
        }
        return CardQuickAction::None;
    }
    static constexpr std::array<CardQuickAction, 5> kActions = {
        CardQuickAction::SnapLeft,
        CardQuickAction::SnapRight,
        CardQuickAction::ToggleMaximize,
        CardQuickAction::TogglePin,
        CardQuickAction::Close,
    };
    for (std::size_t i = 0; i < kActions.size(); ++i) {
        if (card.action_rects[i].Contains(pt)) {
            return kActions[i];
        }
    }
    return CardQuickAction::None;
}

} // namespace peek::core
