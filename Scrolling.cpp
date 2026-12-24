#include "Scrolling.hpp"
#include "Overview.hpp"
#include "globals.hpp"

#include <algorithm>
#include <linux/input-event-codes.h>

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/helpers/time/Timer.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/layout/algorithm/Algorithm.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/helpers/MiscFunctions.hpp>
#include <hyprland/src/macros.hpp>

// ---- Hyprland 0.56 compatibility includes (view refactor) ----
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/desktop/state/GlobalWindowController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/fullscreen/handler/FullscreenHandler.hpp>
#include <hyprland/src/xwayland/XSurface.hpp>
#include <hyprland/src/desktop/view/window/X11Backend.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/protocols/wlr-layer-shell-unstable-v1.hpp>

#include <hyprutils/string/VarList.hpp>
#include <hyprutils/string/ConstVarList.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

#include "Compat.hpp"

using namespace Hyprutils::String;
using namespace Hyprutils::Utils;

constexpr float MIN_COLUMN_WIDTH = 0.05F;
// The strip under the fingers: past its ends it follows this much, and let go it glides on for as long
constexpr double SCROLL_PAST = 0.3, SCROLL_GLIDE_MS = 180.0;
constexpr float MAX_COLUMN_WIDTH = 1.F;
constexpr float MIN_ROW_HEIGHT   = 0.1F;
constexpr float MAX_ROW_HEIGHT   = 1.F;

// Coordinate used to park hidden windows (e.g. non-zen columns in zen mode)
// well outside any realistic multi-monitor logical coordinate space.
constexpr double OFFSCREEN_COORD = -100000.0;

// Column being moved by movecoltoworkspace: the receiving layout's newTarget()
// stacks its windows back into one column (see moveColToWorkspace()).
static struct {
    std::vector<PHLWINDOWREF> windows;
    WP<SColumnData>           column;
    float                     width = 0.5F;
} g_columnMove;

// Runtime override of new_window_placement set by 'placement' layout messages:
// -1 = use config, 0 = new column, 1 = stack. Shared by all workspaces.
static int g_placementOverride = -1;

// An X11 window that asked to be at least as large as its monitor
// (borderless-fullscreen games and the like). Override-redirect windows are
// menus/tooltips, never layout targets worth fullscreening.
// Hyprland 0.57 keeps a window's X surface private to its X11 backend:
// reached through an explicit-instantiation member pointer (no layout
// assumptions), for the client's own size hints.
namespace {
    template <typename Tag, typename Tag::type M>
    struct SXSurfaceAccess {
        friend typename Tag::type xsurfaceMember(Tag) {
            return M;
        }
    };
    struct TXSurface {
        using type = WP<CXWaylandSurface> Desktop::View::CX11Backend::*;
        friend type xsurfaceMember(TXSurface);
    };
    template struct SXSurfaceAccess<TXSurface, &Desktop::View::CX11Backend::m_xwaylandSurface>;
}

static bool opensAtScreenSize(const PHLWINDOW& w) {
    if (!w->backend().isX11() || w->backend().traits().overrideRedirect || w->backend().type() != Desktop::View::eBackendType::WINDOW_BACKEND_X11)
        return false;

    const auto XSURF = (static_cast<const Desktop::View::CX11Backend&>(w->backend()).*xsurfaceMember(TXSurface{})).lock();
    const auto PMON  = w->m_monitor.lock();
    if (!XSURF || !PMON)
        return false;

    const auto MON    = PMON->logicalBox().size();
    const auto covers = [&MON](double width, double height) { return width >= MON.x - 1 && height >= MON.y - 1; };

    // By the time the layout sees the window XWayland has usually configured
    // it already, so m_geometry alone misses most cases. WM_NORMAL_HINTS keeps
    // the size the client asked for, and a minimum size can rule out tiling.
    if (covers(XSURF->m_geometry.w, XSURF->m_geometry.h))
        return true;

    if (const auto* HINTS = XSURF->m_sizeHints.get()) {
        if ((HINTS->flags & (XCB_ICCCM_SIZE_HINT_US_SIZE | XCB_ICCCM_SIZE_HINT_P_SIZE)) && covers(HINTS->width, HINTS->height))
            return true;
        if ((HINTS->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) && covers(HINTS->min_width, HINTS->min_height))
            return true;
    }

    return false;
}

// Whether a click/hover at `pos` should be ignored for scrolling: the pointer
// is on the shell, i.e. in the area reserved by bars/panels (exclusive zones),
// or over a layer-shell surface in the top/overlay layers that takes input
// there (panels, drawers, notifications), or inside the optional fixed
// click_edge_left/right margins.
static bool pointerBlocked(const PHLMONITOR& mon, const Vector2D& pos) {
    const auto BOX = mon->logicalBox();
    if (pos.x < BOX.x + (double)g_config.click_edge_left->value() || pos.x > BOX.x + BOX.w - (double)g_config.click_edge_right->value())
        return true;

    // Windows scrolled off-screen extend under the bar; a click on an empty
    // part of the bar passes through to them but is still meant for the shell.
    if (!mon->logicalBoxMinusReserved().containsPoint(pos))
        return true;

    for (const auto LAYER : {ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP}) {
        Vector2D surfaceCoords;
        PHLLS    found;
        if (Desktop::viewState()->hitTest().layerSurfaceAt(pos, &mon->m_layerSurfaceLayers[LAYER], &surfaceCoords, &found))
            return true;
    }

    return false;
}

// Push a window's layoutBox to its target. Windows coming back from being
// parked off-screen are warped, so they don't fly in from OFFSCREEN_COORD.
static void applyLayoutBox(const SP<SScrollingWindowData>& WDATA, bool forceInstant) {
    auto target = WDATA->target.lock();
    if (!target)
        return;

    CBox box = WDATA->layoutBox;
    box.round();
    target->setPositionGlobal(box);
    if (forceInstant || WDATA->parked) {
        target->warpPositionSize();
        target->damageEntire();
    }
    WDATA->parked = false;
}


//
void SColumnData::add(SP<Layout::ITarget> t) {
    add(t, (int)windowDatas.size() - 1);
}

void SColumnData::add(SP<Layout::ITarget> t, int after) {
    const size_t n    = windowDatas.size();
    const float  pref = std::clamp((float)g_config.window_default_height->value(), MIN_ROW_HEIGHT, 1.0f);

    // column_scroll: heights are independent fractions of the screen height and
    // the column scrolls vertically, so a new window doesn't shrink the others.
    if (g_config.column_scroll->value()) {
        windowDatas.insert(windowDatas.begin() + after + 1, makeShared<SScrollingWindowData>(t, self.lock(), pref));
        return;
    }

    float newSize = 1.0f / (float)(n + 1);
    if (n > 0 && pref < 1.0f) {
        // Give the new window `pref`, but never squeeze the others below
        // MIN_ROW_HEIGHT: repeated multiplication by (1 - pref) used to shrink
        // the oldest windows towards zero height.
        newSize = std::max(newSize, std::min(pref, 1.0f - (float)n * MIN_ROW_HEIGHT));
    }

    const float scale        = 1.0f - newSize;
    const bool  PROPORTIONAL = std::ranges::all_of(windowDatas, [scale](const auto& wd) { return wd->windowSize * scale >= MIN_ROW_HEIGHT; });

    for (auto& wd : windowDatas)
        wd->windowSize = PROPORTIONAL ? wd->windowSize * scale : scale / (float)n;

    windowDatas.insert(windowDatas.begin() + after + 1, makeShared<SScrollingWindowData>(t, self.lock(), newSize));
}

void SColumnData::add(SP<SScrollingWindowData> w) {
    add(w, (int)windowDatas.size() - 1);
}

void SColumnData::add(SP<SScrollingWindowData> w, int after) {
    // column_scroll: a moved window keeps its own height (see add(t, after)).
    if (g_config.column_scroll->value()) {
        windowDatas.insert(windowDatas.begin() + after + 1, w);
        w->column = self;
        return;
    }

    for (auto& wd : windowDatas) {
        wd->windowSize *= (float)windowDatas.size() / (float)(windowDatas.size() + 1);
    }

    windowDatas.insert(windowDatas.begin() + after + 1, w);
    w->column     = self;
    w->windowSize = 1.F / (float)(windowDatas.size());
}

void SColumnData::setCollapsed(bool collapse) {
    if (collapse == collapsed)
        return;

    if (collapse) {
        savedColumnWidth = columnWidth;
        collapsed        = true;
    } else {
        collapsed = false;
        if (savedColumnWidth > 0)
            columnWidth = savedColumnWidth;
        savedColumnWidth = 0;
    }
}

size_t SColumnData::idx(SP<Layout::ITarget> t) {
    for (size_t i = 0; i < windowDatas.size(); ++i) {
        if (windowDatas[i]->target.lock() == t)
            return i;
    }
    return SIZE_MAX;
}

size_t SColumnData::idxForHeight(float y) {
    for (size_t i = 0; i < windowDatas.size(); ++i) {
        if (windowDatas[i]->layoutBox.y < y)
            continue;
        return i > 0 ? i - 1 : 0;
    }
    return windowDatas.size() > 0 ? windowDatas.size() - 1 : 0;
}

void SColumnData::remove(SP<Layout::ITarget> t) {
    const auto SIZE_BEFORE = windowDatas.size();
    std::erase_if(windowDatas, [&t](const auto& e) { return e->target.lock() == t; });

    if (SIZE_BEFORE == windowDatas.size() && SIZE_BEFORE > 0)
        return;

    // column_scroll: remaining windows keep their heights; the column's
    // vertical offset is re-clamped on the next recalculate().
    if (g_config.column_scroll->value())
        return;

    float newMaxSize = 0.F;
    for (auto& wd : windowDatas) {
        newMaxSize += wd->windowSize;
    }

    for (auto& wd : windowDatas) {
        wd->windowSize *= 1.F / newMaxSize;
    }
}

// Past the shown neighbour: swapping with a minimized one would look like nothing happened.
void SColumnData::up(SP<SScrollingWindowData> w) {
    if (const auto OTHER = prev(w))
        std::iter_swap(std::ranges::find(windowDatas, w), std::ranges::find(windowDatas, OTHER));
}

void SColumnData::setShare(SP<SScrollingWindowData> w, float share) {
    std::vector<SP<SScrollingWindowData>> others;
    float                                 sum = 0;
    for (const auto& wd : windowDatas) {
        if (wd == w || wd->minimized())
            continue;
        others.push_back(wd);
        sum += wd->windowSize;
    }
    if (others.empty())
        return;
    const float N    = (float)others.size();
    share            = std::clamp(share, MIN_ROW_HEIGHT, std::max(MIN_ROW_HEIGHT, 1.F - N * MIN_ROW_HEIGHT));
    const float REST = 1.F - share;
    // What each has above the minimum shrinks or grows alike
    const float SPARE = REST - N * MIN_ROW_HEIGHT;
    float       above = 0;
    for (const auto& wd : others)
        above += std::max(0.F, wd->windowSize - MIN_ROW_HEIGHT);
    for (auto& wd : others)
        wd->windowSize = MIN_ROW_HEIGHT + (above > 0.001F ? SPARE * std::max(0.F, wd->windowSize - MIN_ROW_HEIGHT) / above : SPARE / N);
    w->windowSize = share;
}

void SColumnData::down(SP<SScrollingWindowData> w) {
    if (const auto OTHER = next(w))
        std::iter_swap(std::ranges::find(windowDatas, w), std::ranges::find(windowDatas, OTHER));
}

// Minimized windows (hidden, e.g. by hyprflow) stay in their column so they
// come back in place, but take no room and are skipped when moving focus.
bool SScrollingWindowData::minimized() const {
    if (g_layoutShowsMinimized)
        return false;
    const auto T = target.lock();
    const auto W = T ? T->window() : nullptr;
    return W && W->isHidden();
}

bool SColumnData::minimized() const {
    return !windowDatas.empty() && std::ranges::all_of(windowDatas, [](const auto& wd) { return wd->minimized(); });
}

SP<SScrollingWindowData> SColumnData::firstShown() const {
    const auto IT = std::ranges::find_if(windowDatas, [](const auto& wd) { return !wd->minimized(); });
    return IT == windowDatas.end() ? nullptr : *IT;
}

SP<SScrollingWindowData> SColumnData::lastShown() const {
    const auto IT = std::ranges::find_if(windowDatas.rbegin(), windowDatas.rend(), [](const auto& wd) { return !wd->minimized(); });
    return IT == windowDatas.rend() ? nullptr : *IT;
}

SP<SScrollingWindowData> SColumnData::next(SP<SScrollingWindowData> w) {
    const auto IT = std::ranges::find(windowDatas, w);
    if (IT == windowDatas.end())
        return nullptr;

    for (auto it = IT + 1; it != windowDatas.end(); ++it) {
        if (!(*it)->minimized())
            return *it;
    }

    return nullptr;
}

SP<SScrollingWindowData> SColumnData::prev(SP<SScrollingWindowData> w) {
    const auto IT = std::ranges::find(windowDatas, w);
    if (IT == windowDatas.end())
        return nullptr;

    for (auto it = std::make_reverse_iterator(IT); it != windowDatas.rend(); ++it) {
        if (!(*it)->minimized())
            return *it;
    }

    return nullptr;
}

bool SColumnData::has(SP<Layout::ITarget> t) {
    return std::ranges::find_if(windowDatas, [t](const auto& e) { return e->target.lock() == t; }) != windowDatas.end();
}

SP<SColumnData> SScrollingLayoutData::add() {
    auto col       = columns.emplace_back(makeShared<SColumnData>(layout));
    col->self      = col;
    col->columnWidth = layout->defaultColumnWidth();
    return col;
}

SP<SColumnData> SScrollingLayoutData::add(int after) {
    auto col       = makeShared<SColumnData>(layout);
    col->self      = col;
    col->columnWidth = layout->defaultColumnWidth();
    columns.insert(columns.begin() + after + 1, col);
    return col;
}

int64_t SScrollingLayoutData::idx(SP<SColumnData> c) {
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i] == c)
            return i;
    }

    return -1;
}

void SScrollingLayoutData::remove(SP<SColumnData> c) {
    std::erase(columns, c);
}

// Neighbouring columns, skipping ones whose windows are all minimized.
SP<SColumnData> SScrollingLayoutData::next(SP<SColumnData> c) {
    const auto IT = std::ranges::find(columns, c);
    if (IT == columns.end())
        return nullptr;

    for (auto it = IT + 1; it != columns.end(); ++it) {
        if (!(*it)->minimized())
            return *it;
    }

    return nullptr;
}

SP<SColumnData> SScrollingLayoutData::prev(SP<SColumnData> c) {
    const auto IT = std::ranges::find(columns, c);
    if (IT == columns.end())
        return nullptr;

    for (auto it = std::make_reverse_iterator(IT); it != columns.rend(); ++it) {
        if (!(*it)->minimized())
            return *it;
    }

    return nullptr;
}

size_t SScrollingLayoutData::shownColumns() const {
    return std::ranges::count_if(columns, [](const auto& c) { return !c->minimized(); });
}

double SScrollingLayoutData::peekWidth(double usableW) {
    return std::clamp((double)g_config.peek_width->value(), 0.0, usableW / 4.0);
}

// Scrollable column widths are fractions of the usable width minus a peek
// strip on each side, so that e.g. two 0.5 columns leave the edges of their
// neighbours visible.
static double flexWidth(const SP<SColumnData>& c, double usableW, double peek) {
    return (usableW - 2.0 * peek) * c->columnWidth;
}

double SScrollingLayoutData::fillScale(double usableW) {
    if (!g_config.stretch_to_fill->value())
        return 1.0;

    const double PEEK  = peekWidth(usableW);
    double       flex  = 0;
    double       fixed = 0;
    double       pinned = 0;
    for (const auto& COL : columns) {
        if (COL->minimized())
            continue;
        if (COL->pinned != PIN_NONE)
            pinned += COL->collapsed ? g_config.collapsed_width->value() : usableW * COL->columnWidth;
        else if (COL->collapsed)
            fixed += g_config.collapsed_width->value();
        else
            flex += flexWidth(COL, usableW, PEEK);
    }

    // Only stretch when the columns don't fill the viewport on their own.
    const double SCROLL_W = usableW - pinned;
    if (flex <= 0 || flex + fixed >= SCROLL_W)
        return 1.0;
    return (SCROLL_W - fixed) / flex;
}

double SScrollingLayoutData::colWidth(const SP<SColumnData>& c, double usableW, double peek, double fill, size_t shown) const {
    if (c->minimized())
        return 0;
    if (c->collapsed)
        return g_config.collapsed_width->value();
    if (c->pinned != PIN_NONE)
        return usableW * c->columnWidth;
    if (g_config.fullscreen_on_one_column->value() && shown == 1)
        return usableW;
    return flexWidth(c, usableW, peek) * fill;
}

double SScrollingLayoutData::colWidth(const SP<SColumnData>& c, double usableW) {
    return colWidth(c, usableW, peekWidth(usableW), fillScale(usableW), shownColumns());
}

double SScrollingLayoutData::rowHeights(const SP<SColumnData>& c, double usableH, std::vector<double>& out) {
    out.clear();

    if (!g_config.column_scroll->value()) {
        // Classic: window sizes are shares of the column and sum to 1 (over
        // the shown windows; minimized ones get no height).
        double shares = 0;
        for (const auto& WD : c->windowDatas)
            shares += WD->minimized() ? 0.0 : WD->windowSize;
        for (const auto& WD : c->windowDatas)
            out.push_back(WD->minimized() || shares <= 0 ? 0.0 : WD->windowSize / shares * usableH);
        return usableH;
    }

    // column_scroll: each window is a fraction of the screen height minus a
    // peek strip for each neighbour it has (above and/or below), so a focused
    // window leaves exactly one peek of every neighbour in view. The column
    // can be taller than the screen and scrolls vertically.
    // Minimized windows get no height and don't count as neighbours.
    std::vector<size_t> shown;
    for (size_t i = 0; i < c->windowDatas.size(); ++i) {
        if (!c->windowDatas[i]->minimized())
            shown.push_back(i);
    }
    out.assign(c->windowDatas.size(), 0.0);
    const size_t N     = shown.size();
    const double PEEK  = N > 1 ? std::clamp((double)g_config.peek_width->value(), 0.0, usableH / 4.0) : 0.0;
    double       total = 0;
    for (size_t k = 0; k < N; ++k) {
        const double PEEKS = (k > 0 ? PEEK : 0.0) + (k + 1 < N ? PEEK : 0.0);
        out[shown[k]]      = c->windowDatas[shown[k]]->windowSize * (usableH - PEEKS);
        total += out[shown[k]];
    }

    // A column shorter than the screen is stretched to fill it.
    if (total > 0 && total < usableH) {
        for (auto& h : out)
            h *= usableH / total;
        total = usableH;
    }

    return total;
}

void SScrollingLayoutData::placeColumn(const SP<SColumnData>& c, double x, double width, const Vector2D& origin, double usableH, bool forceInstant) {
    std::vector<double> heights;
    const double        TOTAL = rowHeights(c, usableH, heights);

    c->topOffset = g_config.column_scroll->value() ? std::clamp(c->topOffset, 0.0, std::max(0.0, TOTAL - usableH)) : 0.0;

    double currentTop = -c->topOffset;
    for (size_t i = 0; i < c->windowDatas.size(); ++i) {
        const auto& WDATA = c->windowDatas[i];
        WDATA->layoutBox  = CBox{x, currentTop, width, heights[i]}.translate(origin);
        currentTop += heights[i];
        if (WDATA->minimized())
            continue; // keeps its last geometry, so it reappears without a jump
        applyLayoutBox(WDATA, forceInstant);
    }
}

// Vertical counterpart of fitCol() for column_scroll: scroll the column so `w`
// is fully visible, plus a peek strip of the windows above/below it.
bool SScrollingLayoutData::fitRow(const SP<SColumnData>& c, const SP<SScrollingWindowData>& w) {
    if (!g_config.column_scroll->value() || !c || !w)
        return false;

    const double        USABLE_H = layout->usableArea().h;
    std::vector<double> heights;
    const double        TOTAL = rowHeights(c, USABLE_H, heights);

    const auto IT = std::ranges::find(c->windowDatas, w);
    if (IT == c->windowDatas.end())
        return false;
    const size_t I = IT - c->windowDatas.begin();

    double top = 0;
    for (size_t j = 0; j < I; ++j)
        top += heights[j];
    const double H = heights[I];

    const double PEEK   = c->windowDatas.size() > 1 ? std::clamp((double)g_config.peek_width->value(), 0.0, USABLE_H / 4.0) : 0.0;
    const double PEEK_T = I > 0 ? PEEK : 0.0;
    const double PEEK_B = I + 1 < c->windowDatas.size() ? PEEK : 0.0;
    const double LO     = top + H + PEEK_B - USABLE_H;
    const double HI     = top - PEEK_T;

    double offset;
    if (LO <= HI)
        offset = std::clamp(c->topOffset, LO, HI);
    else if (H > USABLE_H)
        offset = top;
    else
        offset = (LO + HI) / 2.0;

    const double NEW_OFFSET = std::clamp(offset, 0.0, std::max(0.0, TOTAL - USABLE_H));
    if (std::abs(NEW_OFFSET - c->topOffset) < 0.5)
        return false;
    c->topOffset = NEW_OFFSET;
    return true;
}

double SScrollingLayoutData::scrollWidth() {
    return layout->usableArea().w - pinnedWidthLeft() - pinnedWidthRight();
}

std::optional<double> SScrollingLayoutData::scrollLeft(const SP<SColumnData>& c) {
    if (!c || c->pinned != PIN_NONE)
        return std::nullopt;

    const double USABLE_W    = layout->usableArea().w;
    const double PEEK        = peekWidth(USABLE_W);
    const double FILL        = fillScale(USABLE_W);
    const size_t SHOWN       = shownColumns();
    double       currentLeft = 0;

    for (const auto& COL : columns) {
        if (COL->pinned != PIN_NONE)
            continue;
        if (COL == c)
            return currentLeft;
        currentLeft += colWidth(COL, USABLE_W, PEEK, FILL, SHOWN);
    }

    return std::nullopt;
}

// Pinned columns live outside the scrollable viewport, so centring/fitting
// works in scroll space: column positions skip pinned columns, and the
// viewport is the usable width minus pinned widths (matches recalculate()).
bool SScrollingLayoutData::centerCol(SP<SColumnData> c) {
    const auto LEFT = scrollLeft(c);
    if (!LEFT)
        return false;

    const double ITEM_WIDTH = colWidth(c, layout->usableArea().w);
    const double target     = *LEFT - (scrollWidth() - ITEM_WIDTH) / 2.0;
    if (std::abs(target - leftOffset) < 0.5)
        return false;
    leftOffset = target;
    return true;
}

bool SScrollingLayoutData::fitCol(SP<SColumnData> c) {
    const auto LEFT = scrollLeft(c);
    if (!LEFT)
        return false;

    const double USABLE_W   = layout->usableArea().w;
    const double SCROLL_W   = scrollWidth();
    const double ITEM_WIDTH = colWidth(c, USABLE_W);
    const double MAX_W      = maxWidth();
    const double PEEK       = peekWidth(USABLE_W);

    // Keep the focused column in view, plus a peek strip of whatever lies
    // beyond it on each side, so neighbours stay visible and reachable.
    const double PEEK_L = *LEFT > 0.5 ? PEEK : 0.0;
    const double PEEK_R = *LEFT + ITEM_WIDTH < MAX_W - 0.5 ? PEEK : 0.0;
    const double LO     = *LEFT + ITEM_WIDTH + PEEK_R - SCROLL_W;
    const double HI     = *LEFT - PEEK_L;

    double clamped;
    if (LO <= HI)
        clamped = std::clamp((double)leftOffset, LO, HI);
    else if (ITEM_WIDTH > SCROLL_W)
        clamped = *LEFT; // wider than the viewport: keep its left edge visible
    else
        clamped = (LO + HI) / 2.0; // column + peeks don't fit: split the difference

    // Never leave empty space at either side when the columns are wide enough
    // to fill the viewport (e.g. after switching from center mode). Narrower
    // content is centred by recalculate() regardless of leftOffset.
    if (MAX_W >= SCROLL_W)
        clamped = std::clamp(clamped, 0.0, MAX_W - SCROLL_W);
    if (std::abs(clamped - leftOffset) < 0.5)
        return false;
    leftOffset = clamped;
    return true;
}

bool SScrollingLayoutData::fitCol2(SP<SColumnData> c) {
    const auto LEFT = scrollLeft(c);
    if (!LEFT)
        return false;

    const double SCROLL_W    = scrollWidth();
    const double ITEM_WIDTH  = colWidth(c, layout->usableArea().w);
    const double maxExtent   = maxWidth();
    const double idealOffset = *LEFT - (SCROLL_W - ITEM_WIDTH) / 2.0;

    double target;
    if (maxExtent < SCROLL_W)
        target = (maxExtent - SCROLL_W) / 2.0;
    else
        target = std::clamp(idealOffset, 0.0, maxExtent - SCROLL_W);

    if (std::abs(target - leftOffset) < 0.5)
        return false;
    leftOffset = target;
    return true;
}

bool SScrollingLayoutData::centerOrFitCol(SP<SColumnData> c) {
    if (!c)
        return false;

    const int  method   = layout->effectiveFitMethod();
    const bool COL_MOVE = method == 1 ? fitCol(c) : method == 2 ? fitCol2(c) : centerCol(c);

    // column_scroll: also bring the column's focused (or last focused) window
    // into view vertically.
    const auto FOCUSED  = layout->focusedWindowData();
    const bool ROW_MOVE = fitRow(c, FOCUSED && FOCUSED->column.lock() == c ? FOCUSED : c->lastFocusedWindow.lock());
    return COL_MOVE || ROW_MOVE;
}

std::vector<double> SScrollingLayoutData::restingOffsets() {
    const double        USABLE_W = layout->usableArea().w, SCROLL_W = scrollWidth(), MAX_W = maxWidth(), PEEK = peekWidth(USABLE_W);
    const int           METHOD = layout->effectiveFitMethod();
    std::vector<double> out;
    for (const auto& COL : columns) {
        const auto LEFT = scrollLeft(COL);
        if (!LEFT || COL->minimized())
            continue;
        const double W = colWidth(COL, USABLE_W), LAST = std::max(0.0, MAX_W - SCROLL_W);
        if (METHOD != 1) {
            const double MID = *LEFT - (SCROLL_W - W) / 2.0;
            out.push_back(METHOD == 2 ? std::clamp(MID, 0.0, LAST) : MID);
            continue;
        }
        // At the left edge, or at the right one, with a strip of what lies beyond
        out.push_back(std::clamp(*LEFT - (*LEFT > 0.5 ? PEEK : 0.0), 0.0, LAST));
        out.push_back(std::clamp(*LEFT + W + (*LEFT + W < MAX_W - 0.5 ? PEEK : 0.0) - SCROLL_W, 0.0, LAST));
    }
    return out;
}

bool SScrollingLayoutData::fitsAt(const SP<SColumnData>& c, double offset) {
    const auto LEFT = scrollLeft(c);
    if (!LEFT)
        return c && c->pinned != PIN_NONE;
    const double USABLE_W = layout->usableArea().w, W = colWidth(c, USABLE_W);
    if (layout->effectiveFitMethod() == 0)
        return std::abs(*LEFT - (scrollWidth() - W) / 2.0 - offset) < 1.0;
    return offset <= *LEFT + 1.0 && *LEFT + W <= offset + scrollWidth() + 1.0;
}

SP<SColumnData> SScrollingLayoutData::atCenter() {
    double       currentLeft = 0;
    const double USABLE_W    = layout->usableArea().w;
    const double PEEK        = peekWidth(USABLE_W);
    const double FILL        = fillScale(USABLE_W);
    const size_t SHOWN       = shownColumns();
    const double threshold   = leftOffset + scrollWidth() / 2.0 - 2;

    for (const auto& COL : columns) {
        if (COL->pinned != PIN_NONE)
            continue;

        currentLeft += colWidth(COL, USABLE_W, PEEK, FILL, SHOWN);

        if (currentLeft >= threshold)
            return COL;
    }

    return nullptr;
}

void SScrollingLayoutData::recalculate(bool forceInstant) {

    auto parent = layout->m_parent.lock();
    if (!parent || !parent->space()) {
        return;
    }

    // Like Hyprland's built-in layouts: while a window covers the workspace
    // (fullscreen/maximized), let the fullscreen handler own geometry instead
    // of pushing column boxes onto the targets.
    if (const auto WS = parent->space()->workspace(); WS && Fullscreen::controller()->hasFullscreen(WS, true)) {
        layout->m_defaultFullscreenHandler->syncTargetSizeAndPosition();
        // The overview over it still closes the gap of a window that went
        if (layout->m_overview && layout->m_overview->active())
            layout->m_overview->apply(forceInstant);
        return;
    }

    const CBox   USABLE    = layout->usableArea();
    // No monitor for a moment (one was unplugged): everything would get an empty box
    if (USABLE.w <= 0 || USABLE.h <= 0)
        return;
    const auto   WORKAREA  = parent->space()->workArea();

    // Another size (scale, rotation, another monitor): the scroll positions are
    // in pixels of the old one. Same place in the new one, then the focused
    // column in view.
    if (lastArea != USABLE.size()) {
        if (lastArea.x > 0 && lastArea.y > 0) {
            leftOffset *= USABLE.w / lastArea.x;
            for (const auto& COL : columns)
                COL->topOffset *= USABLE.h / lastArea.y;
            if (const auto FOCUSED = layout->focusedWindowData(); FOCUSED && FOCUSED->column.lock() && !FOCUSED->minimized())
                centerOrFitCol(FOCUSED->column.lock());
            else if (layout->effectiveFitMethod() == 1)
                leftOffset = std::clamp((double)leftOffset, 0.0, std::max(0.0, maxWidth() - scrollWidth()));
        }
        lastArea = USABLE.size();
    }

    // A window was minimized or restored: the strip changed width under the
    // camera. Keep the focused column in view, or with nothing focused (the
    // minimized window had focus) at least don't scroll past the ends.
    size_t minimizedNow = 0;
    for (const auto& COL : columns)
        minimizedNow += std::ranges::count_if(COL->windowDatas, [](const auto& wd) { return wd->minimized(); });
    if (minimizedNow != minimizedCount) {
        minimizedCount = minimizedNow;
        if (const auto FOCUSED = layout->focusedWindowData(); FOCUSED && FOCUSED->column.lock() && !FOCUSED->minimized())
            centerOrFitCol(FOCUSED->column.lock());
        else
            leftOffset = std::clamp((double)leftOffset, 0.0, std::max(0.0, maxWidth() - scrollWidth()));
    }

    // Overview: windows sit at their zoomed-out slots (see Overview.cpp);
    // re-target them so windows opening/closing meanwhile stay in place.
    if (layout->m_overview && layout->m_overview->active()) {
        layout->m_overview->apply(forceInstant);
        return;
    }

    // Zen mode: only show the zen column (or focused column)
    if (layout->m_zenMode) {
        SP<SColumnData> zenCol = layout->m_zenColumn;
        if (!zenCol || zenCol->windowDatas.empty()) {
            layout->m_zenMode = false;
            layout->m_zenColumn = nullptr;
        } else {
            // Render only the zen column at full width
            placeColumn(zenCol, 0, USABLE.w, WORKAREA.pos(), USABLE.h, forceInstant);

            // Park all other columns off-screen at their normal size, so
            // clients don't reflow to 1x1 while hidden. Warp them there
            // rather than animating them across the screen.
            for (const auto& COL : columns) {
                if (COL == zenCol)
                    continue;
                // Same sizes as in the normal layout, so parking never resizes clients.
                const double        ITEM_WIDTH = colWidth(COL, USABLE.w);
                std::vector<double> heights;
                rowHeights(COL, USABLE.h, heights);
                for (size_t i = 0; i < COL->windowDatas.size(); ++i) {
                    const auto& WDATA = COL->windowDatas[i];
                    WDATA->layoutBox  = CBox{OFFSCREEN_COORD, OFFSCREEN_COORD, ITEM_WIDTH, heights[i]};
                    auto target = WDATA->target.lock();
                    if (target) {
                        CBox box = WDATA->layoutBox;
                        box.round();
                        target->setPositionGlobal(box);
                        target->warpPositionSize();
                    }
                    WDATA->parked = true;
                }
            }
            return;
        }
    }

    // Single pass: precompute peek, fill scale and shown count once.
    const double PEEK  = peekWidth(USABLE.w);
    const double FILL  = fillScale(USABLE.w);
    const size_t SHOWN = shownColumns();
    double PINNED_L = 0, PINNED_R = 0, scrollableMaxWidth = 0;
    for (const auto& COL : columns) {
        const double W = colWidth(COL, USABLE.w, PEEK, FILL, SHOWN);
        if (COL->pinned == PIN_LEFT)       PINNED_L += W;
        else if (COL->pinned == PIN_RIGHT) PINNED_R += W;
        else                               scrollableMaxWidth += W;
    }
    const double SCROLL_W = USABLE.w - PINNED_L - PINNED_R;

    // Up to the viewport's width the columns sit centred, whatever the scroll was: a lone
    // window (as wide as the viewport with fullscreen_on_one_column) left behind when its
    // neighbours closed used to stay where the camera last was, partly off screen
    const double cameraLeft = scrollableMaxWidth <= SCROLL_W + 0.5 ? std::round((scrollableMaxWidth - SCROLL_W) / 2.0) : leftOffset;

    // Render pinned-left columns first
    double pinnedLeftX = 0;
    for (const auto& COL : columns) {
        if (COL->pinned != PIN_LEFT)
            continue;

        const double ITEM_WIDTH = colWidth(COL, USABLE.w, PEEK, FILL, SHOWN);
        placeColumn(COL, pinnedLeftX, ITEM_WIDTH, WORKAREA.pos(), USABLE.h, forceInstant);
        pinnedLeftX += ITEM_WIDTH;
    }

    // Render pinned-right columns
    double pinnedRightX = USABLE.w;
    for (int64_t i = (int64_t)columns.size() - 1; i >= 0; --i) {
        const auto& COL = columns[i];
        if (COL->pinned != PIN_RIGHT)
            continue;

        const double ITEM_WIDTH = colWidth(COL, USABLE.w, PEEK, FILL, SHOWN);
        pinnedRightX -= ITEM_WIDTH;
        placeColumn(COL, pinnedRightX, ITEM_WIDTH, WORKAREA.pos(), USABLE.h, forceInstant);
    }

    // Render scrollable (unpinned) columns
    double currentLeft = 0;
    for (size_t i = 0; i < columns.size(); ++i) {
        const auto&  COL = columns[i];
        if (COL->pinned != PIN_NONE)
            continue;

        const double ITEM_WIDTH = colWidth(COL, USABLE.w, PEEK, FILL, SHOWN);
        placeColumn(COL, currentLeft, ITEM_WIDTH, WORKAREA.pos() + Vector2D{PINNED_L - cameraLeft, 0.0}, USABLE.h, forceInstant);
        currentLeft += ITEM_WIDTH;
    }
}

double SScrollingLayoutData::maxWidth() {
    double       currentLeft = 0;
    const double USABLE_W    = layout->usableArea().w;
    const double PEEK        = peekWidth(USABLE_W);
    const double FILL        = fillScale(USABLE_W);
    const size_t SHOWN       = shownColumns();

    for (const auto& COL : columns) {
        if (COL->pinned != PIN_NONE)
            continue;
        currentLeft += colWidth(COL, USABLE_W, PEEK, FILL, SHOWN);
    }

    return currentLeft;
}

double SScrollingLayoutData::pinnedWidthLeft() {
    const auto   USABLE       = layout->usableArea();
    const double COLLAPSED_PX = g_config.collapsed_width->value();
    double       w            = 0;
    for (const auto& COL : columns) {
        if (COL->pinned == PIN_LEFT && !COL->minimized())
            w += COL->collapsed ? COLLAPSED_PX : USABLE.w * COL->columnWidth;
    }
    return w;
}

double SScrollingLayoutData::pinnedWidthRight() {
    const auto   USABLE       = layout->usableArea();
    const double COLLAPSED_PX = g_config.collapsed_width->value();
    double       w            = 0;
    for (const auto& COL : columns) {
        if (COL->pinned == PIN_RIGHT && !COL->minimized())
            w += COL->collapsed ? COLLAPSED_PX : USABLE.w * COL->columnWidth;
    }
    return w;
}

bool SScrollingLayoutData::visible(SP<SColumnData> c) {
    if (!c)
        return false;

    if (c->pinned != PIN_NONE)
        return true;

    const auto LEFT = scrollLeft(c);
    if (!LEFT)
        return false;

    return *LEFT < leftOffset + scrollWidth() && leftOffset < *LEFT + colWidth(c, layout->usableArea().w);
}

// ======================
// CScrollingLayout
// ======================

CScrollingLayout::CScrollingLayout() {
    m_scrollingData = makeShared<SScrollingLayoutData>(this);
    m_scrollingData->self = m_scrollingData;
    m_overview = makeUnique<COverview>(this);
}

CScrollingLayout::~CScrollingLayout() {
    // The event loop holds the timer, whose callback captures this.
    if (m_hoverEventTimer)
        g_pEventLoopManager->removeTimer(m_hoverEventTimer);
}

void CScrollingLayout::ensureConfig() {
    if (m_configCallback)
        return;
    parseConfig();
    m_configCallback = Event::bus()->m_events.config.reloaded.listen([this]() { parseConfig(); });
}

float CScrollingLayout::defaultColumnWidth() {
    return g_config.column_width->value();
}

CBox CScrollingLayout::usableArea() {
    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return {};

    const auto WORKAREA = parent->space()->workArea();
    auto       ws       = parent->space()->workspace();
    if (!ws)
        return {};

    auto PMONITOR = ws->m_monitor.lock();
    if (!PMONITOR)
        return {};

    // Work area is in global coords; make it relative to monitor
    CBox result = WORKAREA;
    result.translate(-PMONITOR->m_position);
    return result;
}

void CScrollingLayout::newTarget(SP<Layout::ITarget> target) {
    if (!target)
        return;

    ensureConfig();

    if (!m_focusCallback) {
        m_focusCallback = Event::bus()->m_events.window.active.listen([this](PHLWINDOW pWindow, Desktop::eFocusReason reason) {
            if (!pWindow || m_scrollingData->columns.empty())
                return;

            auto parent = m_parent.lock();
            if (!parent || !parent->space())
                return;

            auto ws = parent->space()->workspace();
            if (!ws || pWindow->m_workspace != ws)
                return;

            const auto T     = pWindow->layoutTarget();
            auto       WDATA = T ? dataFor(T) : nullptr;
            if (!WDATA)
                return;

            if (auto col = WDATA->column.lock())
                col->lastFocusedWindow = WDATA;
            // Back/forward history: windows chosen, not every window the pointer crosses
            if (!(reason & Desktop::FOCUS_REASON_FFM))
                pushFocusHistory(T);

            // The overview positions windows itself (and focuses the
            // dragged one); don't sync zen or scroll underneath it. Also
            // skipped for focus changes that must not move the view.
            if (m_overview->active() || m_suppressFollow)
                return;

            // Applies to every focus reason, including clicks and
            // external dispatchers, and regardless of follow_focus.
            syncZenColumn(WDATA->column.lock());

            if (!g_config.follow_focus->value())
                return;

            if (reason == Desktop::FOCUS_REASON_FFM) {
                // Hover only scrolls with follow_focus = 2 (immediately) or
                // follow_hover (after hover_delay_ms); skip the shell hit
                // test otherwise.
                const bool IMMEDIATE = g_config.follow_focus->value() == 2;
                if (!IMMEDIATE && !g_config.follow_hover->value())
                    return;

                if (const auto PMONITOR = hyprscrolling_compat::monitorFromCursor();
                    PMONITOR && pointerBlocked(PMONITOR, g_pInputManager->getMouseCoordsInternal()))
                    return;

                if (!IMMEDIATE) {
                    m_hoverTarget = T;
                    if (!m_hoverEventTimer) {
                        m_hoverEventTimer = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer>, void*) { onHoverTimer(); }, nullptr);
                        g_pEventLoopManager->addTimer(m_hoverEventTimer);
                    }
                    m_hoverEventTimer->updateTimeout(std::chrono::milliseconds(std::max<int64_t>(0, g_config.hover_delay_ms->value())));
                    return;
                }
            }
            if (reason == Desktop::FOCUS_REASON_CLICK)
                return;

            float minVisible = g_config.follow_min_visible->value();
            if (minVisible > 0.F) {
                auto PMONITOR = ws->m_monitor.lock();
                if (PMONITOR) {
                    const auto MON_BOX = PMONITOR->logicalBox();
                    const auto WIN_BOX = WDATA->layoutBox;
                    double visibleW = std::max(0.0,
                        std::min(MON_BOX.x + MON_BOX.w, WIN_BOX.x + WIN_BOX.w) -
                        std::max(MON_BOX.x, WIN_BOX.x)
                    );
                    double visibleH = std::max(0.0,
                        std::min(MON_BOX.y + MON_BOX.h, WIN_BOX.y + WIN_BOX.h) -
                        std::max(MON_BOX.y, WIN_BOX.y)
                    );
                    if (visibleW >= MON_BOX.w * minVisible && visibleH >= MON_BOX.h * minVisible)
                        return;
                }
            }

            if (m_debounceTimer.getMillis() < g_config.follow_debounce_ms->value())
                return;

            if (m_scrollingData->centerOrFitCol(WDATA->column.lock()))
                m_scrollingData->recalculate();
            m_debounceTimer.reset();
        });
    }

    if (!m_buttonCallback) {
        m_buttonCallback = Event::bus()->m_events.input.mouse.button.listen([this](IPointer::SButtonEvent ev, Event::SCallbackInfo&) {
            if (ev.button != BTN_LEFT || ev.state != WL_POINTER_BUTTON_STATE_PRESSED)
                return;

            // The overview owns clicks while open; don't also run click-to-center.
            if (m_overview->active() || m_scrollingData->columns.empty())
                return;

            auto parent = m_parent.lock();
            if (!parent || !parent->space())
                return;

            auto ws = parent->space()->workspace();
            if (!ws)
                return;

            Vector2D cursor = g_pInputManager->getMouseCoordsInternal();
            auto PMONITOR = hyprscrolling_compat::monitorFromCursor();
            if (!PMONITOR)
                return;

            // Only react if this layout's workspace is the one currently shown
            // on the monitor under the cursor. Without this, a hidden
            // same-monitor workspace's instance could process the click. An
            // open special workspace is shown on top of the regular one.
            const auto SHOWN_WS = PMONITOR->m_activeSpecialWorkspace ? PMONITOR->m_activeSpecialWorkspace : PMONITOR->m_activeWorkspace;
            if (SHOWN_WS != ws)
                return;

            // Clicks on the shell (bar, panels) or in the edge margins aren't
            // meant for the window underneath.
            if (pointerBlocked(PMONITOR, cursor))
                return;

            Desktop::CViewHitTester hit{*Desktop::viewState()};
            const auto UNDER = hit.windowAt(cursor, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);

            for (auto& wt : parent->space()->targets()) {
                auto t = wt.lock();
                if (!t || !t->window())
                    continue;

                auto PWIN = t->window();
                if (PWIN->isHidden() || (UNDER && UNDER != PWIN))
                    continue;
                CBox box = {PWIN->positionAnimation()->value().x, PWIN->positionAnimation()->value().y, PWIN->sizeAnimation()->value().x, PWIN->sizeAnimation()->value().y};
                if (cursor.x >= box.x && cursor.x <= box.x + box.w &&
                    cursor.y >= box.y && cursor.y <= box.y + box.h) {

                    auto WDATA = dataFor(t);
                    if (!WDATA)
                        continue;

                    auto COL = WDATA->column.lock();
                    if (!COL)
                        continue;

                    if (m_scrollingData->centerOrFitCol(COL))
                        m_scrollingData->recalculate();
                    break;
                }
            }
        });
    }

    updateHoverTimer();

    // Try to find the focused target for determining placement
    SP<Layout::ITarget> droppingOn = nullptr;
    auto                parent     = m_parent.lock();

    if (parent && parent->space()) {
        // Find the most recently focused target in this space
        for (auto& wt : parent->space()->targets()) {
            auto t = wt.lock();
            if (!t || t == target)
                continue;

            auto w = t->window();
            if (w && w == Desktop::focusState()->window()) {
                droppingOn = t;
                break;
            }
        }
    }

    SP<SScrollingWindowData> droppingData   = droppingOn ? dataFor(droppingOn) : nullptr;
    SP<SColumnData>          droppingColumn = droppingData ? droppingData->column.lock() : nullptr;

    SP<SColumnData> col;
    const bool      FROM_COLUMN_MOVE = std::ranges::any_of(g_columnMove.windows, [&](const PHLWINDOWREF& w) { return w.lock() == target->window(); });
    if (FROM_COLUMN_MOVE && g_columnMove.column && g_columnMove.column->layout == this) {
        // Rest of a column moved here by movecoltoworkspace: stack it back up.
        col = g_columnMove.column.lock();
        col->add(target);
    } else if (FROM_COLUMN_MOVE) {
        // First window of a moved column: new column at the end, same width.
        col              = m_scrollingData->add();
        col->add(target);
        col->columnWidth = g_columnMove.width;
        g_columnMove.column = col;
    } else if (droppingColumn && !droppingColumn->collapsed && stackNewWindows()) {
        // new_window_placement = stack: open below the focused window, in its column.
        col = droppingColumn;
        col->add(target, (int)col->idx(droppingOn));
        col->lastFocusedWindow = dataFor(target);
    } else if (const auto WAS = placeBeforeFloating(target); WAS) {
        // Tiled again: back beside its old neighbour, not at the far end
        col = m_scrollingData->add(*WAS);
        col->add(target);
        col->columnWidth = autoWidthForTarget(target);
    } else {
        const auto idx = droppingColumn ? m_scrollingData->idx(droppingColumn) : -1;
        col            = idx == -1 ? m_scrollingData->add() : m_scrollingData->add(idx);
        col->add(target);
        col->columnWidth = autoWidthForTarget(target);
    }
    m_scrollingData->centerOrFitCol(col);

    // A new window in zen mode would otherwise be parked off-screen.
    if (m_zenMode)
        m_zenColumn = col;

    m_scrollingData->recalculate();

    // Games and borderless apps often open an X11 window at screen size
    // without requesting fullscreen. Don't squeeze those into a column: make
    // them fullscreen. Hyprland settles a window's initial fullscreen state
    // during map, after this call, so apply it once mapping has finished.
    if (const auto W = target->window(); g_config.fullscreen_screen_sized->value() && W && (W->m_state & Desktop::View::WINDOW_STATE_FIRST_MAP) && opensAtScreenSize(W)) {
        g_pEventLoopManager->doLater([WREF = PHLWINDOWREF{W}] {
            const auto WIN = WREF.lock();
            if (!WIN || !WIN->mapped() || Fullscreen::controller()->isFullscreen(WIN))
                return;
            Fullscreen::controller()->setFullscreenMode(WIN, Fullscreen::FSMODE_FULLSCREEN, Fullscreen::FSMODE_FULLSCREEN);
        });
    }
}

void CScrollingLayout::movedTarget(SP<Layout::ITarget> target, std::optional<Vector2D> focalPoint) {
    if (!target)
        return;

    // Hyprland re-tiles a dropped window through setFloating(), which passes
    // no focal point, so take the drop point from the drag that is ending.
    // dragEnd() has already cleared the drag target by then, but the mode and
    // wasDraggingWindow() stay set until it returns.
    std::optional<Vector2D> drop = focalPoint;
    if (!drop) {
        const auto& DC = g_layoutManager->dragController();
        if (DC && DC->mode() == MBIND_MOVE && DC->wasDraggingWindow())
            drop = g_pInputManager->getMouseCoordsInternal();
    }

    // Without a drop position, or before any columns exist, behave like a
    // fresh insert next to the focused window.
    if (!drop || m_scrollingData->columns.empty()) {
        newTarget(target);
        return;
    }

    // Make sure parsed config (column widths etc.) is available even if this
    // is the very first target to enter the layout via a drop.
    ensureConfig();

    const Vector2D DROP = *drop;

    // Over the middle of a column: stack into it at the slot under the drop
    // point. Over a column's outer quarter, or a gap between columns: a new
    // column on that side. layoutBox and DROP are global logical coordinates.
    SP<SColumnData> stackCol;
    int64_t         insertAfter = -2; // column index to insert a new column after
    for (size_t i = 0; i < m_scrollingData->columns.size(); ++i) {
        const auto& COL = m_scrollingData->columns[i];
        if (COL->windowDatas.empty())
            continue;

        double left  = COL->windowDatas.front()->layoutBox.x;
        double right = left;
        for (const auto& WD : COL->windowDatas) {
            left  = std::min(left, WD->layoutBox.x);
            right = std::max(right, WD->layoutBox.x + WD->layoutBox.w);
        }

        if (DROP.x < left) {
            insertAfter = (int64_t)i - 1;
            break;
        }
        if (DROP.x < right) {
            const double EDGE = (right - left) / 4.0;
            if (DROP.x < left + EDGE)
                insertAfter = (int64_t)i - 1;
            else if (DROP.x >= right - EDGE)
                insertAfter = (int64_t)i;
            else
                stackCol = COL;
            break;
        }
    }
    if (!stackCol && insertAfter == -2)
        insertAfter = (int64_t)m_scrollingData->columns.size() - 1; // right of every column

    SP<SColumnData> col;
    if (stackCol && !stackCol->collapsed) {
        // Upper half of a window: above it; lower half: below it.
        // add(t, after) inserts at index (after + 1).
        col       = stackCol;
        int after = (int)col->windowDatas.size() - 1;
        for (size_t i = 0; i < col->windowDatas.size(); ++i) {
            const auto& BOX = col->windowDatas[i]->layoutBox;
            if (DROP.y < BOX.y + BOX.h) {
                after = DROP.y < BOX.y + BOX.h / 2.0 ? (int)i - 1 : (int)i;
                break;
            }
        }
        col->add(target, after);
        col->lastFocusedWindow = dataFor(target);
    } else {
        if (stackCol) // collapsed column: put it next to it instead
            insertAfter = m_scrollingData->idx(stackCol);
        col = m_scrollingData->add((int)insertAfter);
        col->add(target);
        col->columnWidth = autoWidthForTarget(target);
    }

    if (m_zenMode)
        m_zenColumn = col;

    m_scrollingData->centerOrFitCol(col);
    m_scrollingData->recalculate();
}

void CScrollingLayout::removeTarget(SP<Layout::ITarget> target) {
    auto DATA = dataFor(target);

    if (!DATA)
        return;

    auto COL = DATA->column.lock();
    if (!COL)
        return;

    // Determine next focus before removal so we can pre-scroll to it.
    // This ensures the focus callback's centerOrFitCol is a no-op and
    // doesn't restart the layout animation mid-flight. Hyprland asks
    // getNextCandidate() only after removal (when the window is gone from
    // the layout), so remember the answer for it.
    auto nextFocus  = getNextCandidate(target);
    m_removedTarget = target;
    m_removedNext   = nextFocus;

    // Floated: remember where it was, for when it's tiled again
    if (const auto W = target->window(); W && W->mapped()) {
        std::erase_if(m_floated, [&](const auto& f) { return !f.window || f.window == W; });
        m_floated.push_back({.window = W, .column = COL->windowDatas.size() > 1 ? COL : nullptr, .left = m_scrollingData->prev(COL), .right = m_scrollingData->next(COL)});
    }

    // Measure before removal: colWidth depends on the column count.
    const bool   WAS_LAST = !m_scrollingData->next(COL);
    const double COL_W    = COL->pinned == PIN_NONE ? m_scrollingData->colWidth(COL, usableArea().w) : 0.0;

    COL->remove(target);

    // A window in the background closed: the focused one keeps its place.
    // (The focus may also be on a floating window or another screen: the view
    // stays then too.)
    const auto FW        = Desktop::focusState()->window();
    const auto FOCUSED   = focusedWindowData();
    const bool ELSEWHERE = FW && !FOCUSED && FW->layoutTarget() != target;
    const auto KEEP    = FOCUSED && !FOCUSED->minimized() ? FOCUSED->column.lock() : nullptr;

    // Remove empty columns, and move the view back if it was the last one or
    // left of the focused one. A column that still holds windows keeps its
    // width, so the view stays.
    if (COL->windowDatas.empty()) {
        if (KEEP ? m_scrollingData->idx(COL) < m_scrollingData->idx(KEEP) : WAS_LAST && !ELSEWHERE)
            m_scrollingData->leftOffset -= COL_W;
        m_scrollingData->remove(COL);
        // Zen goes on with the window that comes next
        if (m_zenMode && m_zenColumn == COL) {
            const auto NEXT = KEEP ? FOCUSED : dataFor(nextFocus);
            m_zenColumn     = NEXT ? NEXT->column.lock() : nullptr;
        }
    }

    if (usableArea().w <= 0)
        return; // no monitor right now: nothing to fit to

    // clamp before recalculate so windows don't get positioned with stale offset
    m_scrollingData->leftOffset =
        std::clamp((double)m_scrollingData->leftOffset, 0.0, std::max(m_scrollingData->maxWidth() - m_scrollingData->scrollWidth(), 0.0));

    // Pre-scroll to the next focus so the focus callback computes the same
    // leftOffset: its recalculate then sets identical goals and the
    // animation started here isn't restarted.
    if (KEEP)
        m_scrollingData->centerOrFitCol(KEEP);
    else if (nextFocus && !ELSEWHERE) {
        auto NDATA = dataFor(nextFocus);
        if (NDATA) {
            if (auto ncol = NDATA->column.lock())
                m_scrollingData->centerOrFitCol(ncol);
        }
    }

    m_scrollingData->recalculate();
}

void CScrollingLayout::recalculate(Layout::eRecalculateReason) {
    m_scrollingData->recalculate();
}

void CScrollingLayout::resizeTarget(const Vector2D& delta, SP<Layout::ITarget> target, Layout::eRectCorner corner) {
    if (!target)
        return;

    const auto DATA = dataFor(target);

    if (!DATA || !DATA->column.lock())
        return;

    const auto USABLE = usableArea();
    // usableArea() is empty when the workspace has no monitor; dividing by it
    // would turn column widths into NaN.
    if (USABLE.w <= 0 || USABLE.h <= 0)
        return;

    const auto DELTA_AS_PERC = delta / USABLE.size();

    const auto CURR_COLUMN = DATA->column.lock();
    const auto NEXT_COLUMN = m_scrollingData->next(CURR_COLUMN);
    const auto PREV_COLUMN = m_scrollingData->prev(CURR_COLUMN);

    // This column grows by `grow`, the one across the divider shrinks by as much: when either is
    // at its limit the divider stops, instead of one of them going on alone.
    // (a column alone on the screen has the whole width whatever its own: a change nobody can
    // see would show up once another one joins it)
    const bool ALONE = CURR_COLUMN->pinned == PIN_NONE &&
        ((m_zenMode && m_zenColumn == CURR_COLUMN) ||
         (m_scrollingData->shownColumns() == 1 && (g_config.fullscreen_on_one_column->value() || g_config.stretch_to_fill->value())));
    const auto resizeWith = [&](const SP<SColumnData>& other, float grow) {
        if (ALONE)
            return;
        float lo = MIN_COLUMN_WIDTH - CURR_COLUMN->columnWidth, hi = MAX_COLUMN_WIDTH - CURR_COLUMN->columnWidth;
        if (other) {
            lo = std::max(lo, other->columnWidth - MAX_COLUMN_WIDTH);
            hi = std::min(hi, other->columnWidth - MIN_COLUMN_WIDTH);
        }
        grow = std::clamp(grow, std::min(lo, 0.F), std::max(hi, 0.F));
        CURR_COLUMN->columnWidth += grow;
        if (other)
            other->columnWidth -= grow;
    };

    // An edge shared with a neighbouring column moves the divider between
    // them; an outer edge (first/last column) resizes the column alone. A
    // plain top or bottom edge leaves the width as it is. The keyboard has no
    // edge: the right one, or in the last column the left one, but "wider"
    // stays wider.
    const bool KEYBOARD = corner == Layout::CORNER_NONE;
    if (KEYBOARD)
        resizeWith(NEXT_COLUMN ? NEXT_COLUMN : PREV_COLUMN, (float)DELTA_AS_PERC.x);
    else if (Layout::edgeLeft(corner))
        resizeWith(PREV_COLUMN, -(float)DELTA_AS_PERC.x);
    else if (Layout::edgeRight(corner))
        resizeWith(NEXT_COLUMN, (float)DELTA_AS_PERC.x);

    Vector2D modDelta = delta;

    // column_scroll: only this window's height changes (dragging a top edge
    // up or a bottom edge down makes it taller); the column scrolls instead.
    if (g_config.column_scroll->value()) {
        // (a window alone in its column is stretched to the full height: a
        // change nobody can see would show up once another one joins it)
        const bool SHARED = std::ranges::count_if(CURR_COLUMN->windowDatas, [](const auto& wd) { return !wd->minimized(); }) > 1;
        if (SHARED && (KEYBOARD || Layout::edgeTop(corner) || Layout::edgeBottom(corner))) {
            DATA->windowSize = std::clamp(DATA->windowSize + (float)((Layout::edgeTop(corner) ? -delta.y : delta.y) / USABLE.h), MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
            m_scrollingData->fitRow(CURR_COLUMN, DATA);
        }
    } else if (DATA->column.lock()->windowDatas.size() > 1) {
        const auto CURR_WD = DATA;
        const auto NEXT_WD = DATA->column.lock()->next(DATA);
        const auto PREV_WD = DATA->column.lock()->prev(DATA);

        auto effectiveCorner = corner;
        if (effectiveCorner == Layout::CORNER_NONE) {
            if (!PREV_WD)
                effectiveCorner = Layout::CORNER_BOTTOMRIGHT;
            else {
                effectiveCorner = Layout::CORNER_TOPRIGHT;
                modDelta.y *= -1.0f;
            }
        }

        switch (effectiveCorner) {
            case Layout::CORNER_BOTTOM:
            case Layout::CORNER_BOTTOMLEFT:
            case Layout::CORNER_BOTTOMRIGHT: {
                if (!NEXT_WD)
                    break;

                if (NEXT_WD->windowSize <= MIN_ROW_HEIGHT && delta.y >= 0)
                    break;

                float adjust = std::clamp((float)(delta.y / USABLE.h), (-CURR_WD->windowSize + MIN_ROW_HEIGHT), (NEXT_WD->windowSize - MIN_ROW_HEIGHT));

                NEXT_WD->windowSize = std::clamp(NEXT_WD->windowSize - adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                CURR_WD->windowSize = std::clamp(CURR_WD->windowSize + adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                break;
            }
            case Layout::CORNER_TOP:
            case Layout::CORNER_TOPLEFT:
            case Layout::CORNER_TOPRIGHT: {
                if (!PREV_WD)
                    break;

                if ((PREV_WD->windowSize <= MIN_ROW_HEIGHT && modDelta.y <= 0) || (CURR_WD->windowSize <= MIN_ROW_HEIGHT && delta.y >= 0))
                    break;

                float adjust = std::clamp((float)(modDelta.y / USABLE.h), -(PREV_WD->windowSize - MIN_ROW_HEIGHT), (CURR_WD->windowSize - MIN_ROW_HEIGHT));

                PREV_WD->windowSize = std::clamp(PREV_WD->windowSize + adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                CURR_WD->windowSize = std::clamp(CURR_WD->windowSize - adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                break;
            }

            default: break;
        }
    }

    if (KEYBOARD)
        m_scrollingData->centerOrFitCol(CURR_COLUMN);

    // Follow the pointer instantly during an interactive (mouse) resize;
    // keyboard resizes animate like everything else instead of snapping
    // every animation in progress on the workspace.
    m_scrollingData->recalculate(g_layoutManager->dragController()->target() == target);
}

SP<Layout::ITarget> CScrollingLayout::getNextCandidate(SP<Layout::ITarget> old) {
    auto DATA = dataFor(old);
    if (!DATA) {
        // Asked after removeTarget(): use the neighbour chosen there instead
        // of letting Hyprland fall back to the newest window.
        if (old && old == m_removedTarget.lock())
            return m_removedNext.lock();
        return nullptr;
    }

    auto COL = DATA->column.lock();
    if (!COL)
        return nullptr;

    // Try next/prev in same column
    auto NEXT = COL->next(DATA);
    if (NEXT)
        return NEXT->target.lock();

    auto PREV = COL->prev(DATA);
    if (PREV)
        return PREV->target.lock();

    // Try adjacent columns
    auto NEXTCOL = m_scrollingData->next(COL);
    if (const auto WD = NEXTCOL ? NEXTCOL->firstShown() : nullptr)
        return WD->target.lock();

    auto PREVCOL = m_scrollingData->prev(COL);
    if (const auto WD = PREVCOL ? PREVCOL->lastShown() : nullptr)
        return WD->target.lock();

    return nullptr;
}

void CScrollingLayout::syncZenColumn(SP<SColumnData> col) {
    if (!m_zenMode || !col || col == m_zenColumn)
        return;

    m_zenColumn = col;
    m_scrollingData->recalculate();
}

void CScrollingLayout::focusTargetUpdate(SP<Layout::ITarget> target) {
    if (!target) {
        Desktop::focusState()->fullWindowFocus(PHLWINDOW{nullptr}, Desktop::FOCUS_REASON_OTHER);
        return;
    }

    auto w = target->window();
    if (!w) {
        Desktop::focusState()->fullWindowFocus(PHLWINDOW{nullptr}, Desktop::FOCUS_REASON_OTHER);
        return;
    }

    Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_OTHER);

    const auto WDATA = dataFor(target);
    if (WDATA) {
        if (auto col = WDATA->column.lock()) {
            col->lastFocusedWindow = WDATA;
            syncZenColumn(col);
            bool moved = false;
            if (g_config.column_scroll->value())
                moved |= m_scrollingData->fitRow(col, WDATA);
            if (g_config.center_active_column->value() && !m_suppressFollow)
                moved |= m_scrollingData->centerOrFitCol(col);
            if (moved)
                m_scrollingData->recalculate();
        }
    }

    pushFocusHistory(target);
}

// After which column it goes (-1: before all of them); nothing: no old place known
std::optional<int> CScrollingLayout::placeBeforeFloating(const SP<Layout::ITarget>& target) {
    const auto W  = target ? target->window() : nullptr;
    const auto IT = std::ranges::find_if(m_floated, [&](const auto& f) { return W && f.window == W; });
    if (IT == m_floated.end())
        return std::nullopt;
    const auto F = *IT;
    m_floated.erase(IT);
    if (W != Desktop::focusState()->window())
        return std::nullopt;
    for (const auto& c : {F.column, F.left}) {
        if (const auto C = c.lock(); C && m_scrollingData->idx(C) >= 0)
            return (int)m_scrollingData->idx(C);
    }
    if (const auto C = F.right.lock(); C && m_scrollingData->idx(C) >= 0)
        return (int)m_scrollingData->idx(C) - 1;
    return std::nullopt;
}

SP<SScrollingWindowData> CScrollingLayout::findBestNeighbor(SP<SScrollingWindowData> pCurrent, SP<SColumnData> pTargetCol) {
    if (!pCurrent || !pTargetCol || pTargetCol->windowDatas.empty())
        return nullptr;

    const double                          currentTop    = pCurrent->layoutBox.y;
    const double                          currentBottom = pCurrent->layoutBox.y + pCurrent->layoutBox.h;
    std::vector<SP<SScrollingWindowData>> overlappingWindows;
    for (const auto& candidate : pTargetCol->windowDatas) {
        if (candidate->minimized())
            continue;
        const double candidateTop    = candidate->layoutBox.y;
        const double candidateBottom = candidate->layoutBox.y + candidate->layoutBox.h;
        const bool   overlaps        = (candidateTop < currentBottom) && (candidateBottom > currentTop);

        if (overlaps)
            overlappingWindows.emplace_back(candidate);
    }
    if (!overlappingWindows.empty()) {
        auto lastFocused = pTargetCol->lastFocusedWindow.lock();

        if (lastFocused && !lastFocused->minimized()) {
            auto it = std::ranges::find(overlappingWindows, lastFocused);
            if (it != overlappingWindows.end())
                return lastFocused;
        }

        auto topmost = std::ranges::min_element(overlappingWindows, std::less<>{}, [](const SP<SScrollingWindowData>& w) { return w->layoutBox.y; });
        return *topmost;
    }
    // (zen: the other columns are parked far away, nothing overlaps)
    if (const auto LAST = pTargetCol->lastFocusedWindow.lock(); LAST && !LAST->minimized() && std::ranges::contains(pTargetCol->windowDatas, LAST))
        return LAST;
    return pTargetCol->firstShown();
}

Config::ErrorResult CScrollingLayout::layoutMsg(const std::string_view& sv) {
    const std::string message{sv};

    const auto ARGS = CVarList(message, 0, ' ');
    if (ARGS[0] == "move") {
        if (ARGS[1] == "+col" || ARGS[1] == "col") {
            auto WDATA = focusedWindowData();
            if (!WDATA)
                return {};

            const auto COL = m_scrollingData->next(WDATA->column.lock());
            if (!COL) {
                m_scrollingData->leftOffset = m_scrollingData->maxWidth();
                m_scrollingData->recalculate();
                focusTargetUpdate(nullptr);
                return {};
            }

            m_scrollingData->centerOrFitCol(COL);
            m_scrollingData->recalculate();

            auto target = COL->firstShown() ? COL->firstShown()->target.lock() : nullptr;
            focusTargetUpdate(target);
            if (target && target->window())
                Pointer::mgr()->warpTo(target->window()->middle());

            return {};
        } else if (ARGS[1] == "-col") {
            auto WDATA = focusedWindowData();

            if (!WDATA) {
                const auto LAST = std::ranges::find_if(m_scrollingData->columns.rbegin(), m_scrollingData->columns.rend(), [](const auto& c) { return !c->minimized(); });
                if (LAST != m_scrollingData->columns.rend()) {
                    m_scrollingData->centerOrFitCol(*LAST);
                    m_scrollingData->recalculate();
                    auto target = (*LAST)->lastShown()->target.lock();
                    focusTargetUpdate(target);
                    if (target && target->window())
                        Pointer::mgr()->warpTo(target->window()->middle());
                }

                return {};
            }

            const auto COL = m_scrollingData->prev(WDATA->column.lock());
            if (!COL)
                return {};

            m_scrollingData->centerOrFitCol(COL);
            m_scrollingData->recalculate();

            auto target = COL->lastShown() ? COL->lastShown()->target.lock() : nullptr;
            focusTargetUpdate(target);
            if (target && target->window())
                Pointer::mgr()->warpTo(target->window()->middle());

            return {};
        }

        const auto PLUSMINUS = getPlusMinusKeywordResult(ARGS[1], 0);

        if (!PLUSMINUS.has_value())
            return {};

        m_scrollingData->leftOffset -= *PLUSMINUS;
        m_scrollingData->recalculate();

        // Focus what's now in the middle without snapping the view to it:
        // the focus callback would re-centre/fit and undo the pixel scroll.
        const auto ATCENTER = m_scrollingData->atCenter();
        m_suppressFollow    = true;
        CScopeGuard restore([this] { m_suppressFollow = false; });
        const auto SHOWN = ATCENTER ? ATCENTER->firstShown() : nullptr;
        focusTargetUpdate(SHOWN ? SHOWN->target.lock() : nullptr);
    } else if (ARGS[0] == "colresize") {
        auto WDATA = focusedWindowData();

        if (!WDATA)
            return {};

        if (ARGS[1] == "all") {
            float abs = 0;
            try {
                abs = std::stof(ARGS[2]);
            } catch (...) { return {}; }

            abs = std::clamp(abs, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            for (const auto& c : m_scrollingData->columns) {
                c->columnWidth = abs;
            }

            // Resizing preceding columns also moves the focused column.
            m_scrollingData->centerOrFitCol(WDATA->column.lock());
            m_scrollingData->recalculate();
            return {};
        }

        auto COL = WDATA->column.lock();
        CScopeGuard x([this, COL] {
            COL->columnWidth = std::clamp(COL->columnWidth, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            m_scrollingData->centerOrFitCol(COL);
            m_scrollingData->recalculate();
        });

        if (ARGS[1][0] == '+' || ARGS[1][0] == '-') {
            if (ARGS[1] == "+conf") {
                for (size_t i = 0; i < m_config.configuredWidths.size(); ++i) {
                    if (m_config.configuredWidths[i] > COL->columnWidth) {
                        COL->columnWidth = m_config.configuredWidths[i];
                        break;
                    }

                    if (i == m_config.configuredWidths.size() - 1)
                        COL->columnWidth = m_config.configuredWidths[0];
                }

                return {};
            } else if (ARGS[1] == "-conf") {
                for (size_t i = m_config.configuredWidths.size() - 1;; --i) {
                    if (m_config.configuredWidths[i] < COL->columnWidth) {
                        COL->columnWidth = m_config.configuredWidths[i];
                        break;
                    }

                    if (i == 0) {
                        COL->columnWidth = m_config.configuredWidths.back();
                        break;
                    }
                }

                return {};
            }

            const auto PLUSMINUS = getPlusMinusKeywordResult(ARGS[1], 0);

            if (!PLUSMINUS.has_value())
                return {};

            COL->columnWidth += *PLUSMINUS;
        } else {
            float abs = 0;
            try {
                abs = std::stof(ARGS[1]);
            } catch (...) { return {}; }

            COL->columnWidth = abs;
        }
    } else if (ARGS[0] == "rowresize") {
        if (ARGS[1].empty())
            return {};

        auto WDATA = focusedWindowData();

        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        if (COL->windowDatas.size() <= 1 && !g_config.column_scroll->value())
            return {};

        // Resize the window to targetSize, scaling all other windows in the column proportionally.
        auto applyRowSize = [&](float targetSize) {
            targetSize = std::clamp(targetSize, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
            // column_scroll: heights are independent, the column just gets taller/shorter.
            if (g_config.column_scroll->value())
                WDATA->windowSize = targetSize;
            else
                COL->setShare(WDATA, targetSize);
            m_scrollingData->fitRow(COL, WDATA);
            m_scrollingData->recalculate();
        };

        if (ARGS[1] == "+conf") {
            for (size_t i = 0; i < m_config.configuredHeights.size(); ++i) {
                if (m_config.configuredHeights[i] > WDATA->windowSize) {
                    applyRowSize(m_config.configuredHeights[i]);
                    return {};
                }
                if (i == m_config.configuredHeights.size() - 1)
                    applyRowSize(m_config.configuredHeights[0]);
            }
        } else if (ARGS[1] == "-conf") {
            for (size_t i = m_config.configuredHeights.size() - 1;; --i) {
                if (m_config.configuredHeights[i] < WDATA->windowSize) {
                    applyRowSize(m_config.configuredHeights[i]);
                    break;
                }
                if (i == 0) {
                    applyRowSize(m_config.configuredHeights.back());
                    break;
                }
            }
        } else if (ARGS[1][0] == '+' || ARGS[1][0] == '-') {
            const auto PLUSMINUS = getPlusMinusKeywordResult(ARGS[1], 0);
            if (!PLUSMINUS.has_value())
                return {};
            applyRowSize(WDATA->windowSize + (float)*PLUSMINUS);
        } else {
            float abs = 0;
            try {
                abs = std::stof(ARGS[1]);
            } catch (...) { return {}; }
            applyRowSize(abs);
        }
    } else if (ARGS[0] == "movewindowto") {
        if (ARGS[1].empty())
            return {};

        auto WDATA = focusedWindowData();
        if (WDATA) {
            if (auto t = WDATA->target.lock())
                moveTargetTo(t, Math::fromChar(ARGS[1][0]), false);
        }
    } else if (ARGS[0] == "fit") {

        auto WDATA = focusedWindowData();

        // Helper: scroll offset that puts columns[count] at the left edge, minus
        // a peek strip when there are columns before it. Call after widths change.
        const auto scrollableOffsetBefore = [&](size_t count) -> double {
            const double USABLE_W = usableArea().w;
            double       off      = 0;
            for (size_t j = 0; j < count; ++j) {
                const auto& col = m_scrollingData->columns[j];
                if (col->pinned != PIN_NONE)
                    continue;
                off += m_scrollingData->colWidth(col, USABLE_W);
            }
            return off > 0 ? off - m_scrollingData->peekWidth(USABLE_W) : off;
        };

        if (ARGS[1] == "active") {
            if (!WDATA || m_scrollingData->columns.size() == 0)
                return {};

            WDATA->column.lock()->columnWidth = 1.F;

            size_t activeIdx = 0;
            auto   target    = WDATA->target.lock();
            for (size_t i = 0; i < m_scrollingData->columns.size(); ++i) {
                if (m_scrollingData->columns[i]->has(target)) {
                    activeIdx = i;
                    break;
                }
            }
            m_scrollingData->leftOffset = scrollableOffsetBefore(activeIdx);
            m_scrollingData->recalculate();
        } else if (ARGS[1] == "all") {
            if (m_scrollingData->columns.size() == 0)
                return {};

            size_t LEN = 0;
            for (const auto& c : m_scrollingData->columns) {
                if (c->pinned == PIN_NONE && !c->minimized())
                    LEN++;
            }
            if (LEN == 0)
                return {};

            for (const auto& c : m_scrollingData->columns) {
                if (c->pinned == PIN_NONE && !c->minimized())
                    c->columnWidth = 1.F / (float)LEN;
            }

            m_scrollingData->recalculate();
        } else if (ARGS[1] == "toend") {
            if (m_scrollingData->columns.size() == 0)
                return {};

            auto target = WDATA ? WDATA->target.lock() : nullptr;
            if (!target)
                return {};

            bool   begun   = false;
            size_t foundAt = 0;
            for (size_t i = 0; i < m_scrollingData->columns.size(); ++i) {
                if (!begun && !m_scrollingData->columns[i]->has(target))
                    continue;

                if (!begun) {
                    begun   = true;
                    foundAt = i;
                }

                if (m_scrollingData->columns[i]->pinned == PIN_NONE && !m_scrollingData->columns[i]->minimized()) {
                    size_t remaining = 0;
                    for (size_t j = foundAt; j < m_scrollingData->columns.size(); ++j) {
                        if (m_scrollingData->columns[j]->pinned == PIN_NONE && !m_scrollingData->columns[j]->minimized())
                            remaining++;
                    }
                    m_scrollingData->columns[i]->columnWidth = remaining > 0 ? 1.F / (float)remaining : 1.F;
                }
            }

            if (!begun)
                return {};

            m_scrollingData->leftOffset = scrollableOffsetBefore(foundAt);
            m_scrollingData->recalculate();
        } else if (ARGS[1] == "tobeg") {
            if (m_scrollingData->columns.size() == 0)
                return {};

            auto target = WDATA ? WDATA->target.lock() : nullptr;
            if (!target)
                return {};

            bool   begun   = false;
            size_t foundAt = 0;
            for (int64_t i = (int64_t)m_scrollingData->columns.size() - 1; i >= 0; --i) {
                if (!begun && !m_scrollingData->columns[i]->has(target))
                    continue;

                if (!begun) {
                    begun   = true;
                    foundAt = i;
                }

                if (m_scrollingData->columns[i]->pinned == PIN_NONE && !m_scrollingData->columns[i]->minimized()) {
                    size_t scrollableInRange = 0;
                    for (size_t j = 0; j <= (size_t)foundAt; ++j) {
                        if (m_scrollingData->columns[j]->pinned == PIN_NONE && !m_scrollingData->columns[j]->minimized())
                            scrollableInRange++;
                    }
                    m_scrollingData->columns[i]->columnWidth = scrollableInRange > 0 ? 1.F / (float)scrollableInRange : 1.F;
                }
            }

            if (!begun)
                return {};

            m_scrollingData->leftOffset = 0;
            m_scrollingData->recalculate();
        } else if (ARGS[1] == "visible") {
            if (m_scrollingData->columns.size() == 0)
                return {};

            bool                         begun   = false;
            size_t                       foundAt = 0;
            std::vector<SP<SColumnData>> visible;
            for (size_t i = 0; i < m_scrollingData->columns.size(); ++i) {
                if (m_scrollingData->columns[i]->pinned != PIN_NONE || m_scrollingData->columns[i]->minimized())
                    continue;

                if (!begun && !m_scrollingData->visible(m_scrollingData->columns[i]))
                    continue;

                if (!begun) {
                    begun   = true;
                    foundAt = i;
                }

                if (!m_scrollingData->visible(m_scrollingData->columns[i]))
                    break;

                visible.emplace_back(m_scrollingData->columns[i]);
            }

            if (!begun)
                return {};

            m_scrollingData->leftOffset = scrollableOffsetBefore(foundAt);

            for (const auto& v : visible) {
                v->columnWidth = 1.F / (float)visible.size();
            }

            m_scrollingData->recalculate();
        }
    } else if (ARGS[0] == "focus") {
        auto WDATA = focusedWindowData();

        if (!WDATA || ARGS[1].empty())
            return {};

        // "focus <dir> nowrap" stops at the edges regardless of focus_wrap
        // (wrapping is jarring on a scroll wheel).
        const bool WRAP = g_config.focus_wrap->value() && ARGS[2] != "nowrap";

        switch (ARGS[1][0]) {
            case 'u':
            case 't': {
                auto PREV = WDATA->column.lock()->prev(WDATA);
                if (!PREV) {
                    if (!WRAP)
                        break;
                    PREV = WDATA->column.lock()->lastShown();
                }

                focusTargetUpdate(PREV->target.lock());
                auto w = PREV->target.lock() ? PREV->target.lock()->window() : nullptr;
                if (w)
                    Pointer::mgr()->warpTo(w->middle());
                break;
            }

            case 'b':
            case 'd': {
                auto NEXT = WDATA->column.lock()->next(WDATA);
                if (!NEXT) {
                    if (!WRAP)
                        break;
                    NEXT = WDATA->column.lock()->firstShown();
                }

                focusTargetUpdate(NEXT->target.lock());
                auto w = NEXT->target.lock() ? NEXT->target.lock()->window() : nullptr;
                if (w)
                    Pointer::mgr()->warpTo(w->middle());
                break;
            }

            case 'l': {
                auto COL  = WDATA->column.lock();
                auto PREV = m_scrollingData->prev(COL);
                if (!PREV) {
                    if (!WRAP) {
                        m_scrollingData->centerOrFitCol(COL);
                        m_scrollingData->recalculate();
                        auto w = WDATA->target.lock() ? WDATA->target.lock()->window() : nullptr;
                        if (w)
                            Pointer::mgr()->warpTo(w->middle());
                        break;
                    }
                    auto it = std::ranges::find_if(m_scrollingData->columns.rbegin(), m_scrollingData->columns.rend(),
                                                   [](const auto& c) { return c->pinned == PIN_NONE && !c->minimized(); });
                    if (it == m_scrollingData->columns.rend())
                        it = std::ranges::find_if(m_scrollingData->columns.rbegin(), m_scrollingData->columns.rend(),
                                                  [](const auto& c) { return !c->minimized(); });
                    if (it == m_scrollingData->columns.rend())
                        break;
                    PREV = *it;
                }

                auto pTargetWindowData = findBestNeighbor(WDATA, PREV);
                if (pTargetWindowData) {
                    focusTargetUpdate(pTargetWindowData->target.lock());
                    m_scrollingData->centerOrFitCol(PREV);
                    m_scrollingData->recalculate();
                    auto w = pTargetWindowData->target.lock() ? pTargetWindowData->target.lock()->window() : nullptr;
                    if (w)
                        Pointer::mgr()->warpTo(w->middle());
                }
                break;
            }

            case 'r': {
                auto COL  = WDATA->column.lock();
                auto NEXT = m_scrollingData->next(COL);
                if (!NEXT) {
                    if (!WRAP) {
                        m_scrollingData->centerOrFitCol(COL);
                        m_scrollingData->recalculate();
                        auto w = WDATA->target.lock() ? WDATA->target.lock()->window() : nullptr;
                        if (w)
                            Pointer::mgr()->warpTo(w->middle());
                        break;
                    }
                    auto it = std::ranges::find_if(m_scrollingData->columns,
                                                   [](const auto& c) { return c->pinned == PIN_NONE && !c->minimized(); });
                    if (it == m_scrollingData->columns.end())
                        it = std::ranges::find_if(m_scrollingData->columns, [](const auto& c) { return !c->minimized(); });
                    if (it == m_scrollingData->columns.end())
                        break;
                    NEXT = *it;
                }

                auto pTargetWindowData = findBestNeighbor(WDATA, NEXT);
                if (pTargetWindowData) {
                    focusTargetUpdate(pTargetWindowData->target.lock());
                    m_scrollingData->centerOrFitCol(NEXT);
                    m_scrollingData->recalculate();
                    auto w = pTargetWindowData->target.lock() ? pTargetWindowData->target.lock()->window() : nullptr;
                    if (w)
                        Pointer::mgr()->warpTo(w->middle());
                }
                break;
            }

            default: return {};
        }
    } else if (ARGS[0] == "promote") {
        auto WDATA = focusedWindowData();

        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL || COL->windowDatas.size() <= 1)
            return {};
        auto idx = m_scrollingData->idx(COL);
        auto col = idx == -1 ? m_scrollingData->add() : m_scrollingData->add(idx);

        COL->remove(WDATA->target.lock());

        // Remove empty column
        if (COL->windowDatas.empty())
            m_scrollingData->remove(COL);

        col->add(WDATA);
        col->columnWidth = autoWidthForTarget(WDATA->target.lock());
        syncZenColumn(col);
        m_scrollingData->centerOrFitCol(col);

        m_scrollingData->recalculate();
    } else if (ARGS[0] == "swapcol") {
        if (ARGS.size() < 2)
            return {};

        auto WDATA = focusedWindowData();

        if (!WDATA)
            return {};

        const auto CURRENT_COL = WDATA->column.lock();
        if (!CURRENT_COL || m_scrollingData->columns.size() < 2)
            return {};

        const int64_t current_idx = m_scrollingData->idx(CURRENT_COL);
        const size_t  col_count   = m_scrollingData->columns.size();

        if (current_idx == -1)
            return {};

        const std::string& direction  = ARGS[1];
        int64_t            target_idx = -1;

        if (direction != "l" && direction != "r")
            return {};
        // The next column that shows: past ones whose windows are all minimized.
        const int64_t STEP = direction == "l" ? -1 : 1;
        for (int64_t i = 1; i < (int64_t)col_count; ++i) {
            const int64_t RAW = current_idx + STEP * i;
            // A finger can push to an end, never through it to the opposite side.
            if (ARGS[2] == "nowrap" && (RAW < 0 || RAW >= (int64_t)col_count))
                break;
            const int64_t AT = (RAW + (int64_t)col_count) % (int64_t)col_count;
            if (!m_scrollingData->columns[AT]->minimized()) {
                target_idx = AT;
                break;
            }
        }
        if (target_idx == -1)
            return {};

        std::swap(m_scrollingData->columns[current_idx], m_scrollingData->columns[target_idx]);
        m_scrollingData->centerOrFitCol(CURRENT_COL);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "placement") {
        // placement column|stack|toggle: where new windows open, for all workspaces.
        if (ARGS[1] == "column")
            g_placementOverride = 0;
        else if (ARGS[1] == "stack")
            g_placementOverride = 1;
        else if (ARGS[1] == "toggle")
            g_placementOverride = stackNewWindows() ? 0 : 1;
        else
            return {};

        HyprlandAPI::addNotification(PHANDLE, std::string{"[hyprscrolling] New windows: "} + (stackNewWindows() ? "stack in column" : "new column"),
                                     CHyprColor{0.4, 0.6, 1.0, 1.0}, 1500);
    } else if (ARGS[0] == "reveal") {
        // The focused window brought into view as a click on it would (a tap: hyprflow)
        if (m_overview->active())
            return {};
        const auto WDATA = focusedWindowData();
        if (WDATA && m_scrollingData->centerOrFitCol(WDATA->column.lock()))
            m_scrollingData->recalculate();
    } else if (ARGS[0] == "togglefit") {
        m_fitMethodOverride = (effectiveFitMethod() + 1) % 3;

        if (m_scrollingData->columns.empty())
            return {};

        auto focusedData = focusedWindowData();

        const auto columnToUse = (focusedData && focusedData->column.lock()) ? focusedData->column.lock() : m_scrollingData->atCenter();
        if (!columnToUse)
            return {};

        m_scrollingData->centerOrFitCol(columnToUse);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "pin") {
        // pin left / pin right — pin the focused column to a screen edge
        auto WDATA = focusedWindowData();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        if (ARGS.size() < 2 || ARGS[1].empty())
            return {};

        if (ARGS[1] == "left")
            COL->pinned = PIN_LEFT;
        else if (ARGS[1] == "right")
            COL->pinned = PIN_RIGHT;
        else
            return {};

        m_scrollingData->recalculate();
    } else if (ARGS[0] == "unpin") {
        // unpin — unpin the focused column
        auto WDATA = focusedWindowData();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        COL->pinned = PIN_NONE;
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "movecoltoworkspace") {
        // movecoltoworkspace <workspace> — move all windows in current column to another workspace
        if (ARGS.size() < 2 || ARGS[1].empty())
            return {};

        auto WDATA = focusedWindowData();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        moveColToWorkspace(COL, ARGS[1]);
    } else if (ARGS[0] == "collapse" || ARGS[0] == "expand" || ARGS[0] == "togglecollapse") {
        const auto WDATA = focusedWindowData();
        const auto COL   = WDATA ? WDATA->column.lock() : nullptr;
        if (!COL)
            return {};

        const bool COLLAPSE = ARGS[0] == "collapse" || (ARGS[0] == "togglecollapse" && !COL->collapsed);
        if (COLLAPSE == COL->collapsed)
            return {};

        COL->setCollapsed(COLLAPSE);
        if (!COLLAPSE)
            m_scrollingData->centerOrFitCol(COL);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "zen") {
        if (m_zenMode) {
            // Exit zen mode
            m_zenMode = false;
            m_zenColumn = nullptr;
            m_scrollingData->recalculate();
        } else {
            // Enter zen mode with focused column
            auto WDATA = focusedWindowData();
            if (!WDATA)
                return {};

            auto COL = WDATA->column.lock();
            if (!COL)
                return {};

            m_zenMode = true;
            m_zenColumn = COL;
            m_scrollingData->recalculate();
        }
    } else if (ARGS[0] == "focusback" || ARGS[0] == "focusfwd") {
        const bool BACK = ARGS[0] == "focusback";
        if (!g_config.focus_history->value() || m_focusHistory.empty())
            return {};
        if (m_focusHistoryIdx < 0) {
            if (!BACK)
                return {};
            m_focusHistoryIdx = (int64_t)m_focusHistory.size() - 1;
        }

        // Step through history, skipping windows that are gone or no longer
        // in this layout.
        m_focusHistoryNavigating = true;
        while (BACK ? m_focusHistoryIdx > 0 : m_focusHistoryIdx < (int64_t)m_focusHistory.size() - 1) {
            m_focusHistoryIdx += BACK ? -1 : 1;
            const auto TARGET = m_focusHistory[m_focusHistoryIdx].lock();
            const auto WDATA  = TARGET ? dataFor(TARGET) : nullptr;
            if (!WDATA || WDATA->minimized())
                continue;

            if (auto col = WDATA->column.lock())
                col->lastFocusedWindow = WDATA;
            syncZenColumn(WDATA->column.lock());
            m_scrollingData->centerOrFitCol(WDATA->column.lock());
            m_scrollingData->recalculate();
            Desktop::focusState()->fullWindowFocus(TARGET->window(), Desktop::FOCUS_REASON_OTHER);
            if (TARGET->window())
                Pointer::mgr()->warpTo(TARGET->window()->middle());
            break;
        }
        m_focusHistoryNavigating = false;
    } else if (ARGS[0] == "scroll") {
        // "scroll begin", "scroll along PX" as the fingers move (right positive, from where they
        // began), "scroll release VELOCITY" (px per ms): the strip under the fingers. "begin" fails
        // where there is nothing to scroll.
        const auto  NUM = [](const std::string& s) { return std::strtod(s.c_str(), nullptr); };
        const auto  WS  = m_parent.lock() && m_parent->space() ? m_parent->space()->workspace() : nullptr;
        const bool  CAN = !m_zenMode && !(m_overview && m_overview->active()) && WS && !Fullscreen::controller()->hasFullscreen(WS, true) &&
            m_scrollingData->maxWidth() > m_scrollingData->scrollWidth() + 0.5;
        if (ARGS[1] == "begin") {
            m_scrollFrom.reset();
            if (!CAN)
                return std::unexpected(Config::SConfigError{"nothing to scroll", Config::eConfigErrorLevel::SILENT, Config::eConfigErrorCode::UNAVAILABLE});
            m_scrollFrom = m_scrollingData->leftOffset;
            return {};
        }
        if (!m_scrollFrom)
            return {};
        const auto RESTS = CAN ? m_scrollingData->restingOffsets() : std::vector<double>{};
        if (RESTS.empty()) { // (a window closed or went fullscreen meanwhile)
            m_scrollFrom.reset();
            if (const auto F = focusedWindowData(); F && !F->minimized())
                m_scrollingData->centerOrFitCol(F->column.lock());
            m_scrollingData->recalculate();
            return {};
        }
        const auto [LO, HI] = std::ranges::minmax(RESTS);
        if (ARGS[1] == "along") {
            const double WANT = *m_scrollFrom - NUM(ARGS[2]);
            // (past the ends it gives way a little)
            m_scrollingData->leftOffset = WANT < LO ? LO - (LO - WANT) * SCROLL_PAST : WANT > HI ? HI + (WANT - HI) * SCROLL_PAST : WANT;
            m_scrollingData->recalculate(true);
            return {};
        }
        if (ARGS[1] != "release")
            return {};
        m_scrollFrom.reset();
        const double NOW  = m_scrollingData->leftOffset, GO = NOW - NUM(ARGS[2]) * SCROLL_GLIDE_MS;
        const double REST = *std::ranges::min_element(RESTS, {}, [&](double r) { return std::abs(r - GO); });
        m_scrollingData->leftOffset = REST;
        // The focus stays where it is if that is still wholly shown; else the nearest that is
        const auto FOCUSED = focusedWindowData();
        const auto COL     = FOCUSED ? FOCUSED->column.lock() : nullptr;
        auto       to      = COL && m_scrollingData->fitsAt(COL, REST) ? COL : nullptr;
        if (!to) {
            const auto   FROM = COL ? m_scrollingData->scrollLeft(COL) : std::nullopt;
            const double AT   = FROM.value_or(REST);
            double       best = 0;
            for (const auto& c : m_scrollingData->columns) {
                const auto LEFT = m_scrollingData->scrollLeft(c);
                if (!LEFT || c->minimized() || c->collapsed || !m_scrollingData->fitsAt(c, REST))
                    continue;
                if (const double D = std::abs(*LEFT - AT); !to || D < best) {
                    to   = c;
                    best = D;
                }
            }
        }
        if (!to) // (wider than the screen)
            to = m_scrollingData->atCenter();
        m_scrollingData->recalculate();
        if (!to || to->minimized())
            return {};
        auto target = to == COL ? FOCUSED->target.lock() : nullptr;
        if (!target) {
            const auto LAST = to->lastFocusedWindow.lock();
            const auto D    = LAST && !LAST->minimized() ? LAST : to->firstShown();
            target          = D ? D->target.lock() : nullptr;
            m_suppressFollow = true;
            CScopeGuard restore([this] { m_suppressFollow = false; });
            focusTargetUpdate(target);
        }
        // (else what comes to lie under the pointer would take the focus)
        if (const auto W = target ? target->window() : nullptr; W && !W->layoutTarget()->position().containsPoint(g_pInputManager->getMouseCoordsInternal()))
            Pointer::mgr()->warpTo(target->position().middle());
    } else if (ARGS[0] == "overview_confirm") {
        m_overview->confirm();
    } else if (ARGS[0] == "overview") {
        // "overview switch [prev]": Alt+Tab (closes on releasing Alt).
        if (ARGS[1] == "switch")
            m_overview->switchWindows(ARGS[2] == "prev");
        else if (ARGS[1] == "close") // (nothing when it isn't open, or closing already)
            m_overview->close(nullptr);
        else if (ARGS[1] == "pull" || ARGS[1] == "release") {
            // "overview pull begin", then "overview pull PX" (or "share S") as the finger
            // moves, and "overview release VELOCITY" (px per ms, up positive)
            if (ARGS[2] == "begin") {
                m_overview->pullBegin();
                return {};
            }
            const auto PULLED = COverview::pulled();
            const auto NUM    = [](const std::string& s) { return std::strtod(s.c_str(), nullptr); };
            if (!PULLED)
                return {};
            // "along S" (and "release along V"): the share of the way, whichever way it goes;
            // "back PX": back in, from the open overview
            if (ARGS[1] == "release" && ARGS[2] == "along")
                PULLED->pullEndAlong(NUM(ARGS[3]));
            else if (ARGS[1] == "release")
                PULLED->pullEnd(NUM(ARGS[2]));
            else if (ARGS[2] == "along")
                PULLED->pullAlong(NUM(ARGS[3]));
            else if (ARGS[2] == "back")
                PULLED->pullBack(NUM(ARGS[3]));
            else if (ARGS[2] == "share")
                PULLED->pullToShare(NUM(ARGS[3]));
            else
                PULLED->pullTo(NUM(ARGS[2]));
        } else
            m_overview->toggle();
    }
    return {};
}

std::optional<Vector2D> CScrollingLayout::predictSizeForNewTarget() {
    // Tell new clients their size up front, so they don't map at their own
    // preferred size and visibly snap into the column right after. Not when
    // they'll float anyway (predict_size 0, e.g. hyprflow's desktop mode):
    // then they pick their own.
    if (!g_config.predict_size->value())
        return std::nullopt;
    const CBox USABLE = usableArea();
    if (USABLE.w <= 0 || USABLE.h <= 0)
        return std::nullopt;

    const auto&  DATA    = m_scrollingData;
    const double PEEK    = DATA->peekWidth(USABLE.w);
    const auto   FOCUSED = focusedWindowData();
    const auto   COL     = FOCUSED ? FOCUSED->column.lock() : nullptr;

    double width = 0, height = USABLE.h;
    if (COL && !COL->collapsed && stackNewWindows()) {
        // Joins the focused column.
        const size_t N = std::ranges::count_if(COL->windowDatas, [](const auto& wd) { return !wd->minimized(); }) + 1;
        width          = DATA->colWidth(COL, USABLE.w);
        if (g_config.column_scroll->value()) {
            // Opens below the focused window: a peek for the window above, and
            // one for a window below unless the focused one is the last.
            const double PEEK_V = std::clamp((double)g_config.peek_width->value(), 0.0, USABLE.h / 4.0);
            const bool   BELOW  = FOCUSED && COL->next(FOCUSED);
            height              = std::min(USABLE.h, std::clamp((double)g_config.window_default_height->value(), (double)MIN_ROW_HEIGHT, 1.0) *
                                                         (USABLE.h - PEEK_V * (BELOW ? 2.0 : 1.0)));
        } else
            height = USABLE.h / (double)N;
    } else if (DATA->shownColumns() == 0 && g_config.fullscreen_on_one_column->value())
        width = USABLE.w;
    else {
        // A new column, including stretch_to_fill with the column added.
        double flex = (USABLE.w - 2 * PEEK) * defaultColumnWidth(), fixed = 0, pinned = 0;
        double total = flex;
        for (const auto& C : DATA->columns) {
            if (C->minimized())
                continue;
            if (C->pinned != PIN_NONE)
                pinned += DATA->colWidth(C, USABLE.w);
            else if (C->collapsed)
                fixed += g_config.collapsed_width->value();
            else
                total += (USABLE.w - 2 * PEEK) * C->columnWidth;
        }
        const double SCROLL_W = USABLE.w - pinned;
        if (g_config.stretch_to_fill->value() && total + fixed < SCROLL_W && total > 0)
            flex *= (SCROLL_W - fixed) / total;
        width = flex;
    }

    // The window box is the layout box minus the inner gaps facing neighbours
    // (outer gaps are already excluded from the usable area).
    static auto PGAPSINDATA = CConfigValue<Config::IComplexConfigValue>("general:gaps_in");
    const auto* GAPS        = dynamic_cast<Config::CCssGapData*>(PGAPSINDATA.ptr());
    if (GAPS) {
        if (width < USABLE.w - 0.5)
            width -= GAPS->m_left + GAPS->m_right;
        if (height < USABLE.h - 0.5)
            height -= GAPS->m_top + GAPS->m_bottom;
    }

    return Vector2D{std::max(1.0, std::round(width)), std::max(1.0, std::round(height))};
}

void CScrollingLayout::swapTargets(SP<Layout::ITarget> a, SP<Layout::ITarget> b) {
    auto DATA1 = dataFor(a);
    auto DATA2 = dataFor(b);

    // One of them may not be ours: a new group's target taking its window's
    // place (and the other way round), a floating window, one on another
    // workspace. Its space then sets its own side.
    if (!DATA1 && !DATA2)
        return;

    if (DATA1)
        DATA1->target = b;
    if (DATA2)
        DATA2->target = a;

    m_scrollingData->recalculate();
}

void CScrollingLayout::moveTargetInDirection(SP<Layout::ITarget> t, Math::eDirection dir, bool silent) {
    moveTargetTo(t, dir, silent);
}

void CScrollingLayout::moveTargetTo(SP<Layout::ITarget> t, Math::eDirection dir, bool silent) {
    const auto DATA = dataFor(t);

    if (!DATA)
        return;

    auto COL = DATA->column.lock();
    if (!COL)
        return;

    // Nowhere to go in this layout (alone at the strip's end, or at the
    // top/bottom of its column): like Hyprland's own layouts, move to the
    // monitor in that direction if binds:window_direction_monitor_fallback.
    const bool   AT_EDGE = (dir == Math::DIRECTION_LEFT && !m_scrollingData->prev(COL) && COL->windowDatas.size() == 1) ||
        (dir == Math::DIRECTION_RIGHT && !m_scrollingData->next(COL) && COL->windowDatas.size() == 1) || (dir == Math::DIRECTION_UP && !COL->prev(DATA)) ||
        (dir == Math::DIRECTION_DOWN && !COL->next(DATA));
    if (AT_EDGE) {
        static auto PMONITORFALLBACK = CConfigValue<Config::INTEGER>("binds:window_direction_monitor_fallback");
        const auto  PARENT           = m_parent.lock();
        const auto  WS               = PARENT && PARENT->space() ? PARENT->space()->workspace() : nullptr;
        const auto  MON              = WS ? WS->m_monitor.lock() : nullptr;
        if (*PMONITORFALLBACK && MON) {
            const auto MONINDIR = State::monitorState()->query().relativeTo(MON).inDirection(dir).run();
            if (MONINDIR && MONINDIR != MON && MONINDIR->m_activeWorkspace) {
                t->assignToSpace(MONINDIR->m_activeWorkspace->space(), focalPointForDir(t, dir));
                return;
            }
        }
        return;
    }

    // Pick the slot in the destination column from the window's own position,
    // not the cursor: this path is keyboard-driven (drags go via movedTarget).
    const double MID_Y    = DATA->layoutBox.y + DATA->layoutBox.h / 2.0;
    const bool   WAS_ONLY = COL->windowDatas.size() == 1;

    // A window that gets a column of its own keeps its old column's settings
    // if it was alone there; a window split off a stack gets its auto width.
    const auto inheritColumn = [&](const SP<SColumnData>& NEWCOL) {
        if (WAS_ONLY) {
            NEWCOL->columnWidth      = COL->columnWidth;
            NEWCOL->savedColumnWidth = COL->savedColumnWidth;
            NEWCOL->collapsed        = COL->collapsed;
            NEWCOL->pinned           = COL->pinned;
        } else
            NEWCOL->columnWidth = autoWidthForTarget(t);
    };

    if (dir == Math::DIRECTION_LEFT) {
        const auto PREVCOL = m_scrollingData->prev(COL);

        COL->remove(t);
        if (COL->windowDatas.empty())
            m_scrollingData->remove(COL);

        if (!PREVCOL) {
            const auto NEWCOL = m_scrollingData->add(-1);
            NEWCOL->add(DATA);
            inheritColumn(NEWCOL);
            m_scrollingData->centerOrFitCol(NEWCOL);
        } else {
            if (PREVCOL->windowDatas.size() > 0)
                PREVCOL->add(DATA, PREVCOL->idxForHeight(MID_Y));
            else
                PREVCOL->add(DATA);
            if (PREVCOL->collapsed) // (a 30 px strip: nothing to be seen of the window there)
                PREVCOL->setCollapsed(false);
            m_scrollingData->centerOrFitCol(PREVCOL);
        }
    } else if (dir == Math::DIRECTION_RIGHT) {
        const auto NEXTCOL = m_scrollingData->next(COL);

        COL->remove(t);
        if (COL->windowDatas.empty())
            m_scrollingData->remove(COL);

        if (!NEXTCOL) {
            const auto NEWCOL = m_scrollingData->add();
            NEWCOL->add(DATA);
            inheritColumn(NEWCOL);
            m_scrollingData->centerOrFitCol(NEWCOL);
        } else {
            if (NEXTCOL->windowDatas.size() > 0)
                NEXTCOL->add(DATA, NEXTCOL->idxForHeight(MID_Y));
            else
                NEXTCOL->add(DATA);
            if (NEXTCOL->collapsed)
                NEXTCOL->setCollapsed(false);
            m_scrollingData->centerOrFitCol(NEXTCOL);
        }

    } else if (dir == Math::DIRECTION_UP)
        COL->up(DATA);
    else if (dir == Math::DIRECTION_DOWN)
        COL->down(DATA);

    // Zen shows the window's new column (its old one may be gone)
    if (m_zenMode && m_zenColumn == COL && !silent)
        m_zenColumn = DATA->column.lock();

    m_scrollingData->recalculate();

    // Honor the silent flag: a silent move must not steal focus or warp the
    // cursor (e.g. programmatic/rearrange moves).
    if (!silent) {
        focusTargetUpdate(t);
        auto w = t->window();
        if (w)
            Pointer::mgr()->warpTo(w->middle());
    }
}

SP<SScrollingWindowData> CScrollingLayout::dataFor(SP<Layout::ITarget> t) {
    if (!t)
        return nullptr;

    for (const auto& c : m_scrollingData->columns) {
        for (const auto& d : c->windowDatas) {
            if (d->target.lock() == t)
                return d;
        }
    }

    return nullptr;
}

SP<SScrollingWindowData> CScrollingLayout::focusedWindowData() {
    auto focusedWindow = Desktop::focusState()->window();
    if (!focusedWindow)
        return nullptr;

    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return nullptr;

    for (const auto& c : m_scrollingData->columns) {
        for (const auto& d : c->windowDatas) {
            auto t = d->target.lock();
            if (t && t->window() == focusedWindow)
                return d;
        }
    }

    return nullptr;
}

void CScrollingLayout::moveColToWorkspace(SP<SColumnData> col, const std::string& wsStr) {
    if (!col || col->windowDatas.empty())
        return;

    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return;

    auto CURRENTWS = parent->space()->workspace();
    if (!CURRENTWS)
        return;

    // Get or create target workspace
    // Resolve workspace (invalid strings: none)
    const auto TARGETWS = hyprscrolling_compat::getOrCreateWorkspace(wsStr, CURRENTWS->m_monitor.lock());

    if (!TARGETWS || TARGETWS == CURRENTWS)
        return;

    // Collect all windows from the column
    std::vector<PHLWINDOW> windowsToMove;
    for (const auto& wd : col->windowDatas) {
        auto target = wd->target.lock();
        if (target && target->window())
            windowsToMove.push_back(target->window());
    }

    // Move each window to the target workspace. Each arrives there as a new
    // target with nothing focused on that workspace, so without g_columnMove
    // the target layout would give every window its own column.
    g_columnMove = {.windows = {}, .column = {}, .width = col->columnWidth};
    for (const auto& w : windowsToMove)
        g_columnMove.windows.emplace_back(w);
    for (const auto& w : windowsToMove)
        Desktop::globalWindowController()->moveWindowToWorkspace(w, TARGETWS);
    g_columnMove = {};
}

void CScrollingLayout::pushFocusHistory(SP<Layout::ITarget> target) {
    if (!g_config.focus_history->value() || !target || m_focusHistoryNavigating)
        return;

    // If we're not at the end of history, truncate forward history
    if (m_focusHistoryIdx >= 0 && m_focusHistoryIdx < (int64_t)m_focusHistory.size() - 1) {
        m_focusHistory.erase(m_focusHistory.begin() + m_focusHistoryIdx + 1, m_focusHistory.end());
    }

    // Don't push duplicates
    if (!m_focusHistory.empty()) {
        auto last = m_focusHistory.back().lock();
        if (last == target)
            return;
    }

    m_focusHistory.push_back(target);

    // Limit history size
    constexpr size_t MAX_HISTORY = 50;
    while (m_focusHistory.size() > MAX_HISTORY) {
        m_focusHistory.pop_front();
    }

    m_focusHistoryIdx = (int64_t)m_focusHistory.size() - 1;
}

float CScrollingLayout::autoWidthForTarget(SP<Layout::ITarget> target) {
    if (!target || m_config.autoWidthRules.empty())
        return defaultColumnWidth();

    auto w = target->window();
    if (!w)
        return defaultColumnWidth();

    const std::string cls = w->metadata().appID();
    auto it = m_config.autoWidthRules.find(cls);
    if (it != m_config.autoWidthRules.end())
        return it->second;

    return defaultColumnWidth();
}

bool CScrollingLayout::stackNewWindows() const {
    if (g_placementOverride >= 0)
        return g_placementOverride == 1;
    if (g_config.new_window_placement->value() == "stack")
        return true;
    // Own columns until the workspace is this wide, then below the focused window.
    const auto LIMIT = g_config.stack_after_columns->value();
    return LIMIT > 0 && (int64_t)m_scrollingData->columns.size() >= LIMIT;
}

int CScrollingLayout::effectiveFitMethod() const {
    return m_fitMethodOverride >= 0 ? m_fitMethodOverride : (int)g_config.focus_fit_method->value();
}

void CScrollingLayout::updateHoverTimer() {
    if (!g_config.follow_hover->value()) {
        if (m_hoverEventTimer)
            g_pEventLoopManager->removeTimer(m_hoverEventTimer);
        m_hoverEventTimer.reset();
        m_hoverTarget.reset();
    }
}

void CScrollingLayout::onHoverTimer() {
    const auto TARGET = m_hoverTarget.lock();
    m_hoverTarget.reset();
    if (!TARGET || m_overview->active())
        return;

    // Still over that window, and not over the shell / edge margins?
    const Vector2D CURSOR   = g_pInputManager->getMouseCoordsInternal();
    const auto     PMONITOR = hyprscrolling_compat::monitorFromCursor();
    const auto     PWIN     = TARGET->window();
    if (!PMONITOR || !PWIN || PWIN->isHidden() || pointerBlocked(PMONITOR, CURSOR))
        return;
    Desktop::CViewHitTester hit{*Desktop::viewState()};
    const auto UNDER = hit.windowAt(CURSOR, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
    if (UNDER && UNDER != PWIN)
        return;
    if (!CBox{PWIN->positionAnimation()->value(), PWIN->sizeAnimation()->value()}.containsPoint(CURSOR))
        return;

    const auto WDATA = dataFor(TARGET);
    const auto COL   = WDATA ? WDATA->column.lock() : nullptr;
    if (!COL)
        return;

    if (m_scrollingData->centerOrFitCol(COL))
        m_scrollingData->recalculate();
}

void CScrollingLayout::parseConfig() {
    // Parse column widths from explicit_column_widths (fall back to column_widths alias).
    // explicit_column_widths defaults to empty so that the alias can take effect.
    std::string widthsStr = g_config.explicit_column_widths->value();
    if (widthsStr.empty())
        widthsStr = g_config.column_widths->value();

    m_config.configuredWidths.clear();
    if (!widthsStr.empty()) {
        const auto WIDTHS = CVarList(widthsStr, 0, ',');
        for (size_t i = 0; i < WIDTHS.size(); ++i) {
            try {
                float w = std::stof(std::string(WIDTHS[i]));
                w = std::clamp(w, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
                m_config.configuredWidths.push_back(w);
            } catch (...) {}
        }
    }
    if (m_config.configuredWidths.empty())
        m_config.configuredWidths = {0.333f, 0.5f, 0.667f, 1.0f};
    std::sort(m_config.configuredWidths.begin(), m_config.configuredWidths.end());

    // Parse window_heights
    const std::string heightsStr = g_config.window_heights->value();
    m_config.configuredHeights.clear();
    if (!heightsStr.empty()) {
        const auto HEIGHTS = CVarList(heightsStr, 0, ',');
        for (size_t i = 0; i < HEIGHTS.size(); ++i) {
            try {
                float h = std::stof(std::string(HEIGHTS[i]));
                h = std::clamp(h, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                m_config.configuredHeights.push_back(h);
            } catch (...) {}
        }
    }
    if (m_config.configuredHeights.empty())
        m_config.configuredHeights = {0.333f, 0.5f, 0.667f, 1.0f};
    std::sort(m_config.configuredHeights.begin(), m_config.configuredHeights.end());

    // Parse auto_width_rules: "class:fraction, class2:fraction2, ..."
    m_config.autoWidthRules.clear();
    const std::string rulesStr = g_config.auto_width_rules->value();
    if (!rulesStr.empty()) {
        const auto trim = [](const std::string& s) -> std::string {
            const auto start = s.find_first_not_of(" \t");
            if (start == std::string::npos) return "";
            const auto end = s.find_last_not_of(" \t");
            return s.substr(start, end - start + 1);
        };

        const auto RULES = CVarList(rulesStr, 0, ',');
        for (size_t i = 0; i < RULES.size(); ++i) {
            const std::string rule     = std::string(RULES[i]);
            const auto        colonPos = rule.find(':');
            if (colonPos == std::string::npos)
                continue;
            const std::string cls      = trim(rule.substr(0, colonPos));
            const std::string widthStr = trim(rule.substr(colonPos + 1));
            if (cls.empty() || widthStr.empty())
                continue;
            try {
                float w = std::stof(widthStr);
                w = std::clamp(w, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
                m_config.autoWidthRules[cls] = w;
            } catch (...) {}
        }
    }

    // A config reload re-applies focus_fit_method and new_window_placement,
    // dropping togglefit/placement overrides, and re-positions the view so
    // changed fit/width options show immediately.
    m_fitMethodOverride = -1;
    g_placementOverride = -1;
    if (const auto WDATA = focusedWindowData()) {
        m_scrollingData->centerOrFitCol(WDATA->column.lock());
        m_scrollingData->recalculate();
    }

    // Create/remove the hover timer according to follow_hover.
    updateHoverTimer();
}
