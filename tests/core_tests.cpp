#include "core/composite_group.hpp"
#include "core/deck_model.hpp"
#include "core/error.hpp"
#include "core/layout_store.hpp"
#include "core/ribbon_layout.hpp"
#include "core/shell_models.hpp"
#include "core/space_manager.hpp"
#include "core/spring.hpp"
#include "core/swipe_pager.hpp"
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

void TestSwipePagerAndEdgeBoundary() {
    using namespace peek::core;

    SwipePager pager;
    pager.SetPageCount(3);
    EXPECT_TRUE(pager.ActivePage() == 0U);

    // 1. Rubber-banding on Page 0 when dragging right (must NEVER cross isolated desktop boundary!)
    pager.BeginPointer({500.0f, 400.0f}, 0.0);
    EXPECT_TRUE(pager.UpdatePointer({900.0f, 402.0f}, 1920.0f, 0.05));
    EXPECT_TRUE(pager.VisualPagePosition() < 0.0f);
    EXPECT_TRUE(pager.VisualPagePosition() >= -SwipePager::kMaxOverscrollPages - 0.01f);
    EXPECT_TRUE(!pager.EndPointer(1920.0f));
    EXPECT_TRUE(pager.ActivePage() == 0U);

    // 2. Fast flick left advances Page 0 -> Page 1
    pager.JumpToPage(0, false);
    pager.BeginPointer({1000.0f, 500.0f}, 1.00);
    EXPECT_TRUE(pager.UpdatePointer({920.0f, 500.0f}, 1920.0f, 1.05)); // -1600 DIP/s flick!
    EXPECT_TRUE(pager.EndPointer(1920.0f));
    EXPECT_TRUE(pager.ActivePage() == 1U);

    for (int i = 0; i < 120; ++i) {
        pager.StepAnimation(1.0f / 60.0f);
    }
    EXPECT_TRUE(!pager.IsAnimating());
    EXPECT_TRUE(std::abs(pager.VisualPagePosition() - 1.0f) < 0.01f);

    // 3. Dragging an icon to right screen edge on last page requests creating a new trailing page
    pager.JumpToPage(2, false);
    EXPECT_TRUE(pager.UpdateIconEdgeDwell({1910.0f, 500.0f}, 1920.0f, 0.10f, true) == EdgeFlipAction::None);
    EXPECT_TRUE(pager.UpdateIconEdgeDwell({1910.0f, 500.0f}, 1920.0f, 0.10f, true) == EdgeFlipAction::None);
    EXPECT_TRUE(pager.UpdateIconEdgeDwell({1910.0f, 500.0f}, 1920.0f, 0.10f, true) == EdgeFlipAction::None);
    EXPECT_TRUE(pager.UpdateIconEdgeDwell({1910.0f, 500.0f}, 1920.0f, 0.12f, true) == EdgeFlipAction::RequestCreateNextPage);

    // 4. Page indicator dots hit-testing
    const PageDotsLayout dots = pager.ComputeDotsLayout({1920.0f, 1080.0f}, 76.0f);
    EXPECT_TRUE(dots.dot_visual_rects.size() == 3U);
    EXPECT_TRUE(SwipePager::HitTestDot(dots, dots.dot_visual_rects[1].Center()) == std::optional<std::size_t>{1U});
}

void TestCompositeSpecAndAutoDowngrade() {
    using namespace peek::core;

    std::vector<WindowCardEntry> entries = {
        {101, "PowerShell 1", "WindowsTerminal", false, false, false, true, 1.6f},
        {102, "PowerShell 2", "WindowsTerminal", false, false, false, false, 1.6f},
        {103, "WSL Ubuntu 3", "WindowsTerminal", false, false, false, false, 1.6f},
        {104, "Cargo Watch 4", "WindowsTerminal", false, false, false, false, 1.6f},
        {205, "Chrome Docs", "chrome", false, false, false, false, 1.6f},
    };

    WorkflowManager wfm;
    (void)wfm.ReconcileWindows(entries);
    EXPECT_TRUE(wfm.BuildDisplaySlots(0, entries, "").size() == 5U);

    // Merge 101 + 102 -> 1x2 Left/Right Composite Page
    const auto cid1 = wfm.MergeWindowsIntoComposite(0, 101, 102);
    EXPECT_TRUE(cid1.has_value());
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->spec == CompositeSpecKind::Split1x2);
    EXPECT_TRUE(wfm.BuildDisplaySlots(0, entries, "").size() == 4U);

    // Merge 103 into same composite -> upgrades to 1+2 (3-pane)
    const auto cid2 = wfm.MergeWindowsIntoComposite(0, 101, 103);
    EXPECT_TRUE(cid2 == cid1);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->spec == CompositeSpecKind::SplitLeft1Right2);
    EXPECT_TRUE(wfm.BuildDisplaySlots(0, entries, "").size() == 3U);

    // Merge 104 into same composite -> upgrades to 2x2 Quad Grid (4-pane)!
    const auto cid3 = wfm.MergeWindowsIntoComposite(0, 102, 104);
    EXPECT_TRUE(cid3 == cid1);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->spec == CompositeSpecKind::Grid2x2);

    const auto slots_4 = wfm.BuildDisplaySlots(0, entries, "");
    EXPECT_TRUE(slots_4.size() == 2U); // [Composite(101,102,103,104), Single(205)]
    EXPECT_TRUE(slots_4[0].IsComposite());
    EXPECT_TRUE(slots_4[0].entry_indices.size() == 4U);

    const auto geoms = RibbonLayoutEngine::ComputeRibbonSlotLayout({1920.0f, 1080.0f}, entries, slots_4, 0.0f, false);
    EXPECT_TRUE(geoms.size() == 2U);
    EXPECT_TRUE(geoms[0].IsComposite());
    EXPECT_TRUE(geoms[0].sub_preview_rects.size() == 4U);
    EXPECT_TRUE(
        RibbonLayoutEngine::HitTestQuickAction(geoms[0], geoms[0].action_rects[4].Center()) ==
        CardQuickAction::BreakComposite);

    // Target work area visual bounds check & calibration tolerance
    const auto target_rects = CompositeLayoutEngine::ComputeTargetVisualRects(
        CompositeSpecKind::Grid2x2,
        PxRect{0, 0, 1920, 1040},
        10);
    EXPECT_TRUE(target_rects.size() == 4U);
    CompositePaneSlot sample_pane{101, target_rects[0], {}, false};
    EXPECT_TRUE(CompositeLayoutEngine::SatisfiesPaneSpec(sample_pane, target_rects[0]));
    // User drags border by 80px -> violates spec!
    PxRect dragged = target_rects[0];
    dragged.width -= 80;
    EXPECT_TRUE(!CompositeLayoutEngine::SatisfiesPaneSpec(sample_pane, dragged));

    // Auto-Downgrade Ladder:
    // Step A: Terminal 104 is manually resized by user -> detaches 104, remaining 3 stay composed as 1+2!
    std::uint32_t affected = 0;
    EXPECT_TRUE(wfm.HandleWindowSpecViolation(104, &affected) == CompositeDemoteOutcome::DowngradedKeepComposite);
    EXPECT_TRUE(affected == *cid1);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->panes.size() == 3U);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->spec == CompositeSpecKind::SplitLeft1Right2);
    // Terminal 104 was NOT closed, so it stays in the workflow as a standalone card!
    EXPECT_TRUE(wfm.BuildDisplaySlots(0, entries, "").size() == 3U);

    // Step B: Terminal 103 closes (removed from live_entries) -> auto-downgrades 3 -> 2 (Split1x2)!
    entries.erase(entries.begin() + 2); // erase 103
    const auto downgraded = wfm.ReconcileWindows(entries);
    EXPECT_TRUE(downgraded.size() == 1U && downgraded[0] == *cid1);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->panes.size() == 2U);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1)->spec == CompositeSpecKind::Split1x2);

    // Step C: Terminal 102 violates spec -> only 1 pane (101) left -> automatically cancels composite!
    EXPECT_TRUE(wfm.HandleWindowSpecViolation(102, &affected) == CompositeDemoteOutcome::DissolvedToStandalone);
    EXPECT_TRUE(wfm.FindCompositeById(*cid1) == nullptr);
    // Both 101 and 102 remain intact as standalone windows!
    for (const auto& ds : wfm.BuildDisplaySlots(0, entries, "")) {
        EXPECT_TRUE(!ds.IsComposite());
    }
}

void TestSpaceIsolationPanicPlanAndSchemaV2() {
    using namespace peek::core;

    DesktopLayoutEngine engine;
    const GridCell bounds{14, 8};

    DeckItem study_doc{ItemId{1}, IconKey{1}, "Paper.pdf", "C:\\Desktop\\Paper.pdf", RealFileItem{"C:\\Desktop\\Paper.pdf"}};
    DeckItem game_lnk{ItemId{2}, IconKey{2}, "Game.lnk", "C:\\Desktop\\Game.lnk", AppShortcutItem{"C:\\Desktop\\Game.lnk"}};

    SpaceManager sm;
    EXPECT_TRUE(sm.Count() == 1U);
    EXPECT_TRUE(sm.SafeTargetSpaceIndex() == 0U);

    sm.LoadAndReconcileDesktopItems("", "", {study_doc, game_lnk}, engine, bounds);
    EXPECT_TRUE(sm.ActiveSpace().CurrentPage().standalone_items.size() == 2U);

    // Create Space 2 ("娱乐桌面") and isolate Game.lnk onto Space 2!
    const std::size_t game_space = sm.AddSpace("娱乐桌面");
    EXPECT_TRUE(game_space == 1U);
    EXPECT_TRUE(sm.MoveStandaloneToSpace(0, 0, 1, game_space, engine, bounds));
    EXPECT_TRUE(sm.Spaces()[0].pages[0].standalone_items.size() == 1U);
    EXPECT_TRUE(sm.Spaces()[1].pages[0].standalone_items.size() == 1U);

    // Study windows on Space 0 (with a 1x2 composite!), Game window on Space 1
    std::vector<WindowCardEntry> study_wins = {
        {501, "Terminal Left", "WindowsTerminal", false, false, false, false, 1.6f},
        {502, "Terminal Right", "WindowsTerminal", false, false, false, false, 1.6f},
    };
    (void)sm.ReconcileAllWindows(study_wins);
    (void)sm.ActiveSpace().workflows.MergeWindowsIntoComposite(0, 501, 502);

    // Switch to Gaming Space (Space 1) and launch fullscreen game (window 999)
    sm.SetActiveSpaceIndex(game_space);
    std::vector<WindowCardEntry> all_wins = {
        {999, "CyberGame DX12", "CyberGame", false, false, false, true, 1.77f},
        {501, "Terminal Left", "WindowsTerminal", true, false, false, false, 1.6f},
        {502, "Terminal Right", "WindowsTerminal", true, false, false, false, 1.6f},
    };
    (void)sm.ReconcileAllWindows(all_wins);

    // BottomDock isolation check: while on Gaming Space, study terminals are hidden; game is visible!
    EXPECT_TRUE(sm.IsWindowInActiveSpace(999));
    EXPECT_TRUE(!sm.IsWindowInActiveSpace(501));

    // Trigger Emergency Panic Switch -> jumps straight to Safe Target (Space 0), mutes outgoing 999, activates 1x2 composite!
    const SpaceSwitchPlan panic_plan = sm.BuildSwitchToSpacePlan(sm.SafeTargetSpaceIndex(), all_wins, true);
    EXPECT_TRUE(panic_plan.prev_space_index == 1U);
    EXPECT_TRUE(panic_plan.next_space_index == 0U);
    EXPECT_TRUE(panic_plan.outgoing_space_window_ids.size() == 1U && panic_plan.outgoing_space_window_ids[0] == 999ULL);
    EXPECT_TRUE(panic_plan.active_composite_id.has_value());
    EXPECT_TRUE(!sm.IsWindowInActiveSpace(999)); // Game 999 is now 100% isolated from Study Space Dock!
    EXPECT_TRUE(sm.IsWindowInActiveSpace(501));

    // Schema v2 JSON persistence round-trip preserves strict per-space directory isolation & safe target
    sm.Spaces()[1].pages[0].standalone_items[0].item.launch_path_utf8 = "C:\\Isolated\\space_2\\Game.lnk";
    DeckItem iso_game_lnk{
        ItemId{200},
        IconKey{2},
        "Game.lnk",
        "C:\\Isolated\\space_2\\Game.lnk",
        AppShortcutItem{"C:\\Isolated\\space_2\\Game.lnk"}};

    const std::string v2_json = sm.SerializeJson();
    SpaceManager restored;
    restored.LoadAndReconcileDesktopItems(
        v2_json,
        "",
        {study_doc},
        engine,
        bounds,
        [&](std::string_view key) -> std::vector<DeckItem> {
            if (key == "space_2") {
                return {iso_game_lnk};
            }
            return {};
        });
    EXPECT_TRUE(restored.Count() == 2U);
    EXPECT_TRUE(restored.SafeTargetSpaceIndex() == 0U);
    EXPECT_TRUE(restored.Spaces()[0].pages[0].standalone_items.size() == 1U);
    EXPECT_TRUE(restored.Spaces()[0].pages[0].standalone_items[0].item.display_name_utf8 == "Paper.pdf");
    EXPECT_TRUE(restored.Spaces()[1].pages[0].standalone_items.size() == 1U);
    EXPECT_TRUE(restored.Spaces()[1].pages[0].standalone_items[0].item.display_name_utf8 == "Game.lnk");
}

void TestSpaceIsolatedDeletionAndNumberReuse() {
    using namespace peek::core;

    DesktopLayoutEngine engine;
    const GridCell bounds{14, 8};

    SpaceManager sm;
    EXPECT_TRUE(sm.Count() == 1U);
    EXPECT_TRUE(sm.Spaces()[0].name_utf8 == "学习桌面");
    EXPECT_TRUE(sm.Spaces()[0].pages[0].decks.empty());
    EXPECT_TRUE(sm.Spaces()[0].pages[0].standalone_items.empty());

    // 1. Add a new space -> named "桌面 2"
    const std::size_t sp2_idx = sm.AddSpace();
    EXPECT_TRUE(sp2_idx == 1U);
    EXPECT_TRUE(sm.Spaces()[sp2_idx].name_utf8 == "桌面 2");
    EXPECT_TRUE(!sm.Spaces()[sp2_idx].IsPrimarySystemDesktop());

    // 2. Populate "桌面 2" with a 2x2 FolderDeck, a standalone item, and an open window
    sm.SetActiveSpaceIndex(sp2_idx);
    engine.CreateEmptyDeckAt(sm.ActiveSpace().CurrentPage(), {0, 0}, "桌面2专属收纳盒", bounds);
    DeckItem secret_file{
        ItemId{77},
        IconKey{77},
        "Secret.txt",
        "C:\\Isolated\\space_2\\Secret.txt",
        RealFileItem{"C:\\Isolated\\space_2\\Secret.txt"}};
    engine.PlaceNewItemAt(sm.ActiveSpace().CurrentPage(), secret_file, {3, 0}, bounds);

    std::vector<WindowCardEntry> sp2_wins = {
        {888, "Desktop2 Terminal", "WindowsTerminal", false, false, false, true, 1.6f},
    };
    (void)sm.ReconcileAllWindows(sp2_wins);
    EXPECT_TRUE(sm.Spaces()[sp2_idx].pages[0].decks.size() == 1U);
    EXPECT_TRUE(sm.Spaces()[sp2_idx].pages[0].standalone_items.size() == 1U);
    EXPECT_TRUE(sm.FindSpaceForWindow(888) == std::optional<std::size_t>{1U});

    // 3. Close "桌面 2" -> MUST NOT leak its 2x2 FolderDeck, items, or windows into "学习桌面"!
    EXPECT_TRUE(sm.RemoveSpace(sp2_idx));
    EXPECT_TRUE(sm.Count() == 1U);
    EXPECT_TRUE(sm.Spaces()[0].pages[0].decks.empty());
    EXPECT_TRUE(sm.Spaces()[0].pages[0].standalone_items.empty());
    EXPECT_TRUE(!sm.FindSpaceForWindow(888).has_value());

    // 4. Add a new desktop again -> MUST reuse "桌面 2" (NOT skip to "桌面 3"!)
    const std::size_t sp2_again = sm.AddSpace();
    EXPECT_TRUE(sp2_again == 1U);
    EXPECT_TRUE(sm.Spaces()[sp2_again].name_utf8 == "桌面 2");
    EXPECT_TRUE(sm.Spaces()[sp2_again].pages[0].decks.empty());
    EXPECT_TRUE(sm.Spaces()[sp2_again].pages[0].standalone_items.empty());

    // 5. Add a third desktop ("桌面 3"), delete middle "桌面 2", and add again -> reuses "桌面 2"!
    const std::size_t sp3_idx = sm.AddSpace();
    EXPECT_TRUE(sm.Spaces()[sp3_idx].name_utf8 == "桌面 3");
    EXPECT_TRUE(sm.RemoveSpace(sp2_again)); // removes "桌面 2", leaving ["学习桌面", "桌面 3"]
    const std::size_t refilled = sm.AddSpace();
    EXPECT_TRUE(sm.Spaces()[refilled].name_utf8 == "桌面 2");

    // 6. Custom rename on both IsolatedDesktop and Workflow persists cleanly across JSON round-trip!
    sm.Spaces()[refilled].name_utf8 = "科研与终端";
    const std::size_t wf2 = sm.Spaces()[refilled].workflows.AddWorkflow();
    EXPECT_TRUE(sm.Spaces()[refilled].workflows.Workflows()[wf2].name_utf8 == "工作流 2");
    sm.Spaces()[refilled].workflows.Workflows()[0].name_utf8 = "双排编译";
    sm.Spaces()[refilled].workflows.Workflows()[wf2].name_utf8 = "论文阅读";

    const std::string json = sm.SerializeJson();
    SpaceManager reloaded;
    reloaded.LoadAndReconcileDesktopItems(json, "", {}, engine, bounds);
    EXPECT_TRUE(reloaded.Count() == 3U);
    EXPECT_TRUE(reloaded.Spaces()[2].name_utf8 == "科研与终端");
    EXPECT_TRUE(reloaded.Spaces()[2].workflows.Count() == 2U);
    EXPECT_TRUE(reloaded.Spaces()[2].workflows.Workflows()[0].name_utf8 == "双排编译");
    EXPECT_TRUE(reloaded.Spaces()[2].workflows.Workflows()[1].name_utf8 == "论文阅读");
}

} // namespace

int main() {
    TestStrongTypesAndDpi();
    TestExpectedErrorPropagation();
    TestSpringConvergenceAndInterruption();
    TestWorkspaceDragMergeExtractAndPersistence();
    TestRibbonLayoutAndClipping();
    TestShellModels();
    TestSwipePagerAndEdgeBoundary();
    TestCompositeSpecAndAutoDowngrade();
    TestSpaceIsolationPanicPlanAndSchemaV2();
    TestSpaceIsolatedDeletionAndNumberReuse();

    if (g_failures == 0) {
        std::cout << "[PASS] All peek_core unit tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " test assertions failed.\n";
    return 1;
}
