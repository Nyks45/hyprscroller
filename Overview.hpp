#pragma once

#include "Scrolling.hpp"

#include <chrono>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <hyprland/src/SharedDefs.hpp>
#include <hyprland/src/helpers/AnimatedVariable.hpp>
#include <hyprland/src/render/Texture.hpp>

namespace Desktop::View {
    class CWindow;
}

namespace Render {
    class CRenderContext;
}

// niri-style overview: the whole scrolling strip of a workspace zooms out so
// every column (and every stacked window) is visible in its real arrangement.
//
// The zoom is purely visual: windows keep their real goal position and size
// (GEOMETRIC_GOAL, so clients never receive configures or reflow) while
// positionAnimation()->value() and sizeAnimation()->value() (GEOMETRIC_CURRENT)
// drive Hyprland's native renderWindow pass cleanly between full size and slots.
//
// While open, the overview owns pointer and keyboard input: click/Enter to
// pick, arrows/wheel to move the selection, drag to rearrange, right-click
// for a window/column menu, Esc/Tab to close. It draws a dimmed backdrop, a
// highlight that slides to the hovered/selected window, title labels and the
// menu.
class COverview {
  public:
    explicit COverview(CScrollingLayout* layout);
    ~COverview();

    bool active() const {
        return m_active;
    }

    void toggle();
    void open();
    // Alt+Tab: open (or step) with the most recently used windows first; the
    // overview closes on picking the selection once Alt is released.
    void switchWindows(bool reverse);
    // Zoom back in. `pick`, if set, becomes the focused window; otherwise the
    // currently focused window is kept.
    void close(SP<SScrollingWindowData> pick);
    // Close, picking the keyboard selection.
    void confirm();
    // A finger pulls the overview out (hyprflow: up from the bottom edge, or a
    // multi-finger swipe or pinch): the zoom follows it instead of a curve.
    // In px, the lower edge of the windows stays under the finger; a share is
    // for gestures without a distance. Letting go settles it at the nearer
    // end, a flick (px per ms, up positive) deciding. The one being pulled is
    // found by pulled(), whatever has the focus meanwhile.
    void              pullBegin();
    void              pullTo(double px);
    void              pullToShare(double share);
    void              pullEnd(double velocity);
    // Begun in the open overview the fingers take it back in: the same by the share of the way
    // from where they began (0 .. 1), and by px of it
    void              pullAlong(double share);
    void              pullBack(double px);
    void              pullEndAlong(double shareVelocity);
    static COverview* pulled();
    // (Re)target every window to its overview slot. recalculate() calls this
    // while the overview is open, so windows opening/closing stay in place.
    void apply(bool instant = false);
    // Called from the render pass element.
    void draw(Render::CRenderContext& ctx, eRenderStage stage);
    // The whole screen has to be drawn, not only what changed
    bool needsFullFrame() const;

  private:
    struct SSlot {
        WP<SScrollingWindowData> data;
        WP<SColumnData>          column;
        CBox                     box; // global logical coords, gaps applied
    };

    struct SColumnSlot {
        WP<SColumnData> column;
        CBox            box; // full-height column area, global logical coords
    };

    struct SMenuItem {
        std::string           label;
        std::function<void()> action;
        bool                  submenu   = false; // shows a chevron; action swaps the item list
        bool                  separator = false;
        bool                  header    = false; // non-interactive title line
        bool                  checked   = false; // current value in a preset list
    };

    CScrollingLayout*                                      m_layout = nullptr;

    bool                                                   m_active  = false;
    bool                                                   m_overlay = false; // drawn while open and while fading out
    std::chrono::steady_clock::time_point                  m_fadeStart;
    float                                                  m_fadeFrom = 0.F; // the backdrop's alpha when the fade (in or out) began

    bool                                                   m_pulling    = false;
    bool                                                   m_pullBack   = false; // begun in the open overview
    bool                                                   m_settling   = false; // let go past the end: glides back to it
    double                                                 m_pull       = 0.0;   // 0 .. 1, a little more when pulled on
    double                                                 m_pullPx     = 0.0;
    double                                                 m_pullTravel = 1.0;   // px from full size to thumbnails

    std::vector<SSlot>                                     m_slots;
    // Floating windows (desktop mode) stand in as window data of a column that
    // isn't in the layout, while open; their layoutBox is where they were.
    SP<SColumnData>                                        m_floatingColumn;
    std::vector<SP<SScrollingWindowData>>                  m_floating;
    bool                                                   m_switchMode = false;
    // Alt+Tab: watches for Alt being let go (any keyboard), then switches.
    SP<CEventLoopTimer>                                    m_altTimer;
    // Alt+Tab pressed, switcher not shown yet: letting go of Alt quickly just
    // flips windows (no overview); held a little longer, the switcher opens.
    // m_pendingSteps counts Tab presses meanwhile (Shift+Tab back).
    bool                                                   m_switchPending = false;
    int                                                    m_pendingSteps  = 0;
    SP<CEventLoopTimer>                                    m_showTimer;
    void                                                   quickSwitch(int steps);
    void                                                   showSwitcher(int steps);
    // The selected window's close button (global logical), and its hover.
    CBox                                                   closeButtonBox(const CBox& thumb) const;
    bool                                                   onCloseButton(const CBox& thumb, const Vector2D& pos) const;
    bool                                                   m_closeHover = false;
    void                                                   closeSelected();
    bool                                                   isFloating(const SP<SScrollingWindowData>& data) const;
    void                                                   collectFloating();
    // Alt+Tab: windows of the workspaces that aren't shown, standing in likewise.
    SP<SColumnData>                                        m_guestColumn;
    std::vector<SP<SScrollingWindowData>>                  m_guests;
    bool                                                   isGuest(const SP<SScrollingWindowData>& data) const;
    void                                                   collectGuests();
    void                                                   goTo(const PHLWINDOW& w);
    std::string                                            labelFor(const SP<SScrollingWindowData>& data) const;
    std::vector<SP<SScrollingWindowData>>                  mruOrder() const;
    std::vector<SColumnSlot>                               m_columnSlots;

    WP<SScrollingWindowData>                               m_selected; // keyboard/hover selection (highlighted)
    WP<SScrollingWindowData>                               m_dragging; // pressed window; dragged once m_dragMoved
    WP<Layout::ITarget>                                    m_initialFocus;
    bool                                                   m_pressed       = false;
    bool                                                   m_dragMoved     = false;
    bool                                                   m_ignoreRelease = false;
    Vector2D                                               m_pressPos;
    Vector2D                                               m_grabOffset;

    // Highlight slides from where it was drawn last to the selected window.
    CBox                                                   m_highlightFrom;
    CBox                                                   m_highlightLast;
    std::chrono::steady_clock::time_point                  m_highlightStart;

    // Right-click menu.
    bool                                                   m_menuOpen = false;
    WP<SScrollingWindowData>                               m_menuTarget;
    std::vector<SMenuItem>                                 m_menuItems;
    std::vector<CBox>                                      m_menuItemBoxes; // global logical, parallel to m_menuItems
    CBox                                                   m_menuBox;
    int                                                    m_menuHover = -1;
    double                                                 m_menuRow   = 30.0; // higher under a finger

    // Used by finger: every thumbnail shows its close button, there is no hover to choose one;
    // one swiped up closes its window.
    bool                                                   m_byFinger   = false;
    bool                                                   m_swipe      = false;
    double                                                 m_swipeSpeed = 0.0; // px per ms, up positive
    double                                                 m_swipeY     = 0.0;
    std::chrono::steady_clock::time_point                  m_swipeAt;
    SP<CEventLoopTimer>                                    m_swipeBack; // the window asks something first: back into its place
    void                                                   swipeEnd(const Vector2D& pos);
    bool                                                   moving() const; // something in the overlay animates

    // (kept between openings; what an opening didn't use goes when it ends)
    struct SText {
        SP<Render::ITexture> tex;
        bool                 used = true;
    };
    std::unordered_map<std::string, SText>                 m_textCache;
    SP<Render::ITexture>                                   m_closeIconTex;
    int                                                    m_closeIconPx = 0;

    // True while this open/close cycle is open; deferred callbacks hold a weak
    // ref so they never act on a closed overview or a destroyed layout.
    SP<bool>                                                   m_session;
    // Windows marked as in the overview (see markInOverview): from open until
    // zoom-back finishes after close.
    std::vector<PHLWINDOWREF>                                  m_marked;
    // Lives as long as this object; deferred callbacks that aren't tied to an
    // open session check it.
    SP<bool>                                                   m_alive = makeShared<bool>(true);

    // Window that was fullscreen (or maximized) when the overview opened; it is
    // left untouched unless a different window is picked on close.
    PHLWINDOWREF                                               m_fullscreenWindow;

    // One progress value (0 -> 1, windowsMove curve) drives every window from
    // its box when the animation (re)started to its slot (or back on close).
    struct SAnim {
        CBox from, to;
    };
    struct SCloseEntry {
        PHLWINDOWREF window;
        CBox         from;
        bool         wasHidden = false;
    };
    PHLANIMVAR<float>                                          m_progress;
    std::unordered_map<const Desktop::View::CWindow*, SAnim>   m_anims;
    bool                                                       m_closing = false;
    std::vector<SCloseEntry>                                   m_closeEntries;

    std::unordered_set<uint32_t>                               m_consumedKeys;

    CHyprSignalListener                                        m_keyListener;
    CHyprSignalListener                                        m_buttonListener;
    CHyprSignalListener                                        m_moveListener;
    CHyprSignalListener                                        m_axisListener;
    CHyprSignalListener                                        m_closeListener; // floating windows closing while open
    CHyprSignalListener                                        m_openListener;
    double m_scrolled = 0; // towards the next step
    uint32_t m_scrollMs = 0;
    wl_pointer_axis m_scrollAxis = WL_POINTER_AXIS_VERTICAL_SCROLL;
    CHyprSignalListener                                        m_renderListener;

    PHLMONITOR                                                 monitor() const;
    void                                                       computeSlots();
    const SSlot*                                               slotAt(const Vector2D& pos) const;
    const SSlot*                                               slotFor(const SP<SScrollingWindowData>& data) const;
    float                                                      overlayAlpha() const;
    void                                                       damage() const;
    void                                                       placeWindow(const PHLWINDOW& window, const CBox& box);
    void                                                       select(const SP<SScrollingWindowData>& data);
    void                                                       moveSelection(Math::eDirection dir);
    void                                                       drop(const Vector2D& pos);
    SP<Render::ITexture>                                       text(const std::string& str, int maxWidthPx);
    void                                                       stopInput();
    void                                                       step();
    void                                                       finishClosing();
    void                                                       cleanupOverlay();

    void                                                   openMenu(const SP<SScrollingWindowData>& data, const Vector2D& pos);
    void                                                   setMenuItems(std::vector<SMenuItem>&& items);
    std::vector<SMenuItem>                                 rootMenu(const SP<SScrollingWindowData>& data);
    void                                                   closeMenu();
    int                                                    menuItemAt(const Vector2D& pos) const;
    void                                                   activateMenuItem(int idx);
    void                                                   moveMenuHover(int delta);
    void                                                   drawMenu(Render::CRenderContext& ctx, const PHLMONITOR& mon, float alpha);
};
