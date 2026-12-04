#include "core/deck_model.hpp"
#include "core/error.hpp"
#include "core/layout_store.hpp"
#include "core/ribbon_layout.hpp"
#include "core/shell_models.hpp"
#include "core/spring.hpp"
#include "core/types.hpp"

#include <cmath>
#include <iostream>
#include <string>

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define EXPECT_TRUE(x) Expect(static_cast<bool>(x), #x, __LINE__)

peek::core::Result<int> FailingStep() {
    return std::unexpected(peek::core::Error::Make(
        peek::core::ErrorDomain::Config,
        peek::core::ErrorCode::ParseFailed,
        "bad json",
        42));
}

peek::core::Status PropagateWithTry() {
    PEEK_TRY(FailingStep());
    return {};
}

void TestStrongTypesAndDpi() {
    using namespace peek::core;
    const PxPoint px{300, 150};
    const DipPoint dip = ToDip(px, 1.5f);
    EXPECT_TRUE(std::abs(dip.x - 200.0f) < 0.001f);
    EXPECT_TRUE(std::abs(dip.y - 100.0f) < 0.001f);

    const PxPoint roundtrip = ToPx(dip, 1.5f);
    EXPECT_TRUE(roundtrip == px);

    const DeckId d1{10};
    const DeckId d2{10};
    const DeckId invalid{};
    EXPECT_TRUE(d1.Valid());
    EXPECT_TRUE(d1 == d2);
    EXPECT_TRUE(!invalid.Valid());
}

void TestExpectedErrorPropagation() {
    const auto st = PropagateWithTry();
    EXPECT_TRUE(!st.has_value());
    EXPECT_TRUE(st.error().domain == peek::core::ErrorDomain::Config);
    EXPECT_TRUE(st.error().code == peek::core::ErrorCode::ParseFailed);
    EXPECT_TRUE(st.error().native_code == 42);
    EXPECT_TRUE(st.error().Format().find("ParseFailed") != std::string::npos);
}

void TestSpringConvergenceAndInterruption() {
    peek::core::Spring1D sp(0.0f);
    EXPECT_TRUE(sp.IsSettled());

    sp.SetTarget(1.0f);
    EXPECT_TRUE(!sp.IsSettled());

    for (int i = 0; i < 15; ++i) {
        sp.Step(1.0f / 60.0f);
    }
    const float mid_val = sp.Value();
    EXPECT_TRUE(mid_val > 0.3f && mid_val < 1.05f);

    sp.SetTarget(0.0f);
    for (int i = 0; i < 180; ++i) {
        sp.Step(1.0f / 60.0f);
    }
    EXPECT_TRUE(sp.IsSettled());
    EXPECT_TRUE(std::abs(sp.Value() - 0.0f) < 0.001f);
}

void TestWorkspaceDragMergeExtractAndPersistence() {
    using namespace peek::core;
    DesktopLayoutEngine engine;
    const GridCell bounds{14, 8};

    DesktopWorkspace ws{};
    DeckItem a{ItemId{1}, IconKey{1}, "Notes.txt", "C:\\Desktop\\Notes.txt", RealFileItem{"C:\\Desktop\\Notes.txt"}};
    DeckItem b{ItemId{2}, IconKey{2}, "App.lnk", "C:\\Desktop\\App.lnk", AppShortcutItem{"C:\\Desktop\\App.lnk"}};
    DeckItem c{ItemId{3}, IconKey{3}, "NewFile.md", "C:\\Desktop\\NewFile.md", RealFileItem{"C:\\Desktop\\NewFile.md"}};

    ws.standalone_items.push_back({0, 0, a});
    ws.standalone_items.push_back({2, 0, b});

    // Drag standalone item 0 onto standalone item 1 -> merges into a 2x2 FolderDeck!
    const DipPoint target_center = engine.ComputeStandaloneRect(ws.standalone_items[1]).Center();
    EXPECT_TRUE(engine.DropStandaloneAt(ws, 0, target_center, bounds));
    EXPECT_TRUE(ws.standalone_items.empty());
    EXPECT_TRUE(ws.decks.size() == 1U);
    EXPECT_TRUE(ws.decks[0].items.size() == 2U);

    // Extract item 0 back out to desktop as standalone 1x1!
    EXPECT_TRUE(engine.ExtractItemFromDeckToDesktop(ws, 0, 0, {5, 1}, bounds));
    EXPECT_TRUE(ws.decks[0].items.size() == 1U);
    EXPECT_TRUE(ws.standalone_items.size() == 1U);
    EXPECT_TRUE(ws.standalone_items[0].grid_col == 5 && ws.standalone_items[0].grid_row == 1);

    // Serialize -> Deserialize -> Reconcile with a newly added file c!
    const std::string json = LayoutSerializer::Serialize(ws);
    auto snap_res = LayoutSerializer::Deserialize(json);
    EXPECT_TRUE(snap_res.has_value());
    EXPECT_TRUE(snap_res->schema_version == 1);
    EXPECT_TRUE(snap_res->decks.size() == 1U);
    EXPECT_TRUE(snap_res->standalone.size() == 1U);

    const DesktopWorkspace restored = LayoutSerializer::Reconcile(*snap_res, {a, b, c}, engine, bounds);
    EXPECT_TRUE(restored.decks.size() == 1U);
    EXPECT_TRUE(restored.decks[0].items.size() == 1U);
    EXPECT_TRUE(restored.standalone_items.size() == 2U); // saved standalone + newly arrived c!

    // Popup card must always open centered on the desktop work area regardless of folder position.
    const DipRect work_area{0.0f, 0.0f, 1920.0f, 1040.0f};
    const PopupGridLayout pop = engine.ComputePopupLayout(
        restored.decks[0],
        DipRect{40.0f, 40.0f, 180.0f, 180.0f},
        work_area);
    EXPECT_TRUE(std::abs(pop.card_rect.Center().x - work_area.Center().x) < 0.5f);
    EXPECT_TRUE(std::abs(pop.card_rect.Center().y - work_area.Center().y) < 0.5f);
}

void TestRibbonLayoutAndClipping() {
    using namespace peek::core;

    std::vector<WindowCardEntry> entries = {
        {1, "Visual Studio Code - PeekDeck", "Code", false, false, false, true, 1.6f},
        {2, "Google Chrome - Documentation", "chrome", false, false, false, false, 1.7f},
        {3, "Windows Terminal", "WindowsTerminal", false, true, false, false, 1.5f},
        {4, "Spotify Premium", "Spotify", true, false, false, false, 1.6f},
    };

    const auto all = RibbonLayoutEngine::FilterEntries(entries, "");
    EXPECT_TRUE(all.size() == 4);

    const auto filtered = RibbonLayoutEngine::FilterEntries(entries, "term");
    EXPECT_TRUE(filtered.size() == 1);
    EXPECT_TRUE(filtered[0] == 2);

    const auto fuzzy = RibbonLayoutEngine::FilterEntries(entries, "vsc");
    EXPECT_TRUE(!fuzzy.empty());
    EXPECT_TRUE(fuzzy[0] == 0);

    const DipSize vp{1920.0f, 1080.0f};
    const auto cards = RibbonLayoutEngine::ComputeRibbonLayout(vp, entries, all, 1.0f, false);
    EXPECT_TRUE(cards.size() == 4);
    EXPECT_TRUE(std::abs(cards[1].card_rect.Center().x - 960.0f) < 1.0f);
    EXPECT_TRUE(cards[1].focus_weight > 0.99f);
    EXPECT_TRUE(cards[0].card_rect.Right() < cards[1].card_rect.Left());
    EXPECT_TRUE(cards[2].card_rect.Left() > cards[1].card_rect.Right());
    EXPECT_TRUE(cards[1].preview_rect.Top() > cards[1].header_rect.Bottom());

    EXPECT_TRUE(
        RibbonLayoutEngine::HitTestQuickAction(cards[1], cards[1].action_rects[0].Center()) ==
        CardQuickAction::SnapLeft);
    EXPECT_TRUE(
        RibbonLayoutEngine::HitTestQuickAction(cards[1], cards[1].action_rects[4].Center()) ==
        CardQuickAction::Close);
    EXPECT_TRUE(
        RibbonLayoutEngine::HitTestQuickAction(cards[1], cards[1].action_rects[5].Center(), true) ==
        CardQuickAction::MoveUpWorkflow);
    EXPECT_TRUE(
        RibbonLayoutEngine::HitTestQuickAction(cards[1], cards[1].action_rects[6].Center(), true) ==
        CardQuickAction::MoveDownWorkflow);
    EXPECT_TRUE(cards[1].action_rects[5].Right() < cards[1].action_rects[6].Left());
    EXPECT_TRUE(cards[1].action_rects[6].Right() < cards[1].action_rects[0].Left());

    const auto grid = RibbonLayoutEngine::ComputeGridLayout(vp, entries, all, true);
    EXPECT_TRUE(grid.size() == 4);
    for (const auto& g : grid) {
        EXPECT_TRUE(g.card_rect.Left() >= 0.0f && g.card_rect.Right() <= vp.width);
        EXPECT_TRUE(g.card_rect.Top() >= 0.0f && g.card_rect.Bottom() <= vp.height);
    }

    const ClippedThumbRects clipped = RibbonLayoutEngine::ComputeClippedThumbnailRects(
        PxRect{-200, 100, 400, 200},
        PxSize{1920, 1080},
        PxSize{800, 400});
    EXPECT_TRUE(clipped.visible);
    EXPECT_TRUE(clipped.dest_px.x == 0);
    EXPECT_TRUE(clipped.dest_px.width == 200);
    EXPECT_TRUE(clipped.src_px.x == 400);
    EXPECT_TRUE(clipped.src_px.width == 400);

    // 7. WorkflowManager: reconcile, add, move, delete (evacuates windows safely), 2D vertical row layout
    WorkflowManager wf;
    EXPECT_TRUE(wf.Count() == 1);
    wf.ReconcileWindows(entries);
    EXPECT_TRUE(wf.FilterWorkflowEntries(0, entries, "").size() == 4);

    const std::size_t wf2 = wf.AddWorkflow();
    EXPECT_TRUE(wf.Count() == 2);
    EXPECT_TRUE(wf2 == 1);
    EXPECT_TRUE(wf.FilterWorkflowEntries(1, entries, "").empty());

    EXPECT_TRUE(wf.MoveWindowToWorkflow(2, wf2));
    EXPECT_TRUE(wf.FilterWorkflowEntries(0, entries, "").size() == 3);
    EXPECT_TRUE(wf.FilterWorkflowEntries(1, entries, "").size() == 1);
    EXPECT_TRUE(wf.FindWorkflowForWindow(2) == std::optional<std::size_t>{1});

    // Vertical row offset places workflow 1 cleanly below workflow 0
    const auto row0 = RibbonLayoutEngine::ComputeRibbonLayout(vp, entries, wf.FilterWorkflowEntries(0, entries, ""), 0.0f, false, 0.0f, 0);
    const auto row1 = RibbonLayoutEngine::ComputeRibbonLayout(vp, entries, wf.FilterWorkflowEntries(1, entries, ""), 0.0f, false, 1.0f, 1);
    EXPECT_TRUE(!row0.empty() && !row1.empty());
    EXPECT_TRUE(row1[0].card_rect.Center().y > row0[0].card_rect.Center().y + 150.0f);

    // Deleting workflow 2 evacuates window #2 back to workflow 1 safely (never dropped)
    EXPECT_TRUE(wf.RemoveWorkflow(wf2));
    EXPECT_TRUE(wf.Count() == 1);
    EXPECT_TRUE(wf.FilterWorkflowEntries(0, entries, "").size() == 4);
    EXPECT_TRUE(!wf.RemoveWorkflow(0)); // Cannot delete the last remaining workflow
}

void TestShellModels() {
    using namespace peek::core;

    // 1. ShellModulesConfig JSON round-trip
    ShellModulesConfig cfg{};
    cfg.enable_bottom_dock = true;
    cfg.auto_hide_native_taskbar = false;
    const std::string json = ShellConfigStore::SerializeJson(cfg);
    const ShellModulesConfig parsed = ShellConfigStore::DeserializeJson(json);
    EXPECT_TRUE(parsed.enable_bottom_dock == true);
    EXPECT_TRUE(parsed.auto_hide_native_taskbar == false);

    // 2. DockPinStore JSON round-trip
    std::vector<DockPinnedApp> pins = {
        {"code", "VS Code", "C:\\Program Files\\VS Code\\Code.exe"},
        {"notes", "每日笔记.md", "C:\\Users\\test\\Desktop\\每日笔记.md"},
    };
    const std::string pjson = DockPinStore::SerializeJson(pins);
    const auto parsed_pins = DockPinStore::DeserializeJson(pjson);
    EXPECT_TRUE(parsed_pins.size() == 2);
    EXPECT_TRUE(parsed_pins[0].key_lower == "code");
    EXPECT_TRUE(parsed_pins[1].label_utf8 == "每日笔记.md");

    // 3. Dock Gaussian magnification peaks at hovered icon
    const auto slots = DockLayoutMath::ComputeMagnifiedSlots(5, 16.0f, 42.0f, 13.0f, 52.0f, true, 16.0f + 2.0f * 55.0f + 21.0f, 1.24f, 74.0f);
    EXPECT_TRUE(slots.size() == 5);
    EXPECT_TRUE(slots[2].scale > 1.23f);
    EXPECT_TRUE(slots[2].scale > slots[1].scale);
    EXPECT_TRUE(slots[1].scale > slots[0].scale);
    EXPECT_TRUE(slots[2].lift_y_dip > slots[0].lift_y_dip);

    // 4. Multi-window thumbnail strip: proportional aspect-ratio widths + overflow compression
    const auto strip2 = DockLayoutMath::ComputeThumbnailStripLayout({{1920, 1080}, {900, 900}}, 1400.0f);
    EXPECT_TRUE(strip2.cards.size() == 2);
    // Wide 16:9 window gets wider card than square 1:1 window (matching Windows 11 TaskListThumbnailWnd!)
    EXPECT_TRUE(strip2.cards[0].card_rect.width > strip2.cards[1].card_rect.width + 40.0f);
    EXPECT_TRUE(strip2.cards[1].card_rect.x > strip2.cards[0].card_rect.Right());

    const auto strip_crowded = DockLayoutMath::ComputeThumbnailStripLayout(
        {{1920, 1080}, {1920, 1080}, {1920, 1080}, {1920, 1080}, {1920, 1080}, {1920, 1080}},
        900.0f);
    EXPECT_TRUE(strip_crowded.cards.size() == 6);
    EXPECT_TRUE(strip_crowded.strip_size_dip.width <= 900.0f + 1.0f);
}

} // namespace

int main() {
    TestStrongTypesAndDpi();
    TestExpectedErrorPropagation();
    TestSpringConvergenceAndInterruption();
    TestWorkspaceDragMergeExtractAndPersistence();
    TestRibbonLayoutAndClipping();
    TestShellModels();

    if (g_failures == 0) {
        std::cout << "[PASS] All peek_core unit tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " test assertions failed.\n";
    return 1;
}
