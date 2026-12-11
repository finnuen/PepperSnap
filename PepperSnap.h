#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <dwmapi.h>
#include <objidl.h>
#include <wincodec.h>
#include <uiautomation.h>
#include <wininet.h>
#include <gdiplus.h>

// Shared state that more than one thread touches lives in std::atomic members
// (see the threading rule in AGENTS.md). <atomic> is here because the daemon's
// declaration is what needs it.
#include <atomic>

#if defined(_MSC_VER)
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wininet.lib")
#endif

#include <vector>
#include <string>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <ctime>
#include <algorithm>
#include <memory>

using namespace Gdiplus;

#define IDI_APPICON            101

#define WM_TRAYICON            (WM_USER + 101)
#define WM_TRIGGER_REGION_SNIP (WM_USER + 102)
#define WM_TRIGGER_FULL_SNAP   (WM_USER + 103)
#define WM_TRIGGER_PREV_REGION (WM_USER + 104)
#define WM_UPDATE_CHECK_RESULT (WM_USER + 105)
#define WM_SHORTCUT_RECORDED     (WM_USER + 106)
#define WM_PROCESS_PIN_QUEUE     (WM_USER + 107)
#define WM_TRIGGER_PIN_CLIPBOARD  (WM_USER + 108)
#define WM_TRIGGER_SEARCH_GOOGLE  (WM_USER + 109)
#define WM_TRIGGER_EDIT_CLIPBOARD (WM_USER + 110)

#define COPYDATA_OPEN_IMAGE        0x5053494DUL
#define COPYDATA_PIN_IMAGE         0x5053504EUL
#define COPYDATA_SEARCH_IMAGE      0x50535352UL
#define TIMER_AUTO_UPDATE_CHECK    77
#define TIMER_TRAY_DELAY_REGION    78
#define TIMER_TRAY_DELAY_FULL      79
#define TIMER_TRAY_DELAY_PREV      80
#define TIMER_PROCESS_PIN_QUEUE    81
#define TIMER_TRAY_RESURRECT       82

#define HK_REGION_SNIP         9101
#define HK_FULL_SNAP           9102
#define HK_PREV_REGION         9103
#define HK_PIN_CLIPBOARD       9104
#define HK_SEARCH_GOOGLE       9105
#define HK_EDIT_CLIPBOARD      9106

struct HotkeyBinding {
    UINT modifiers = MOD_CONTROL;
    UINT vk = VK_SNAPSHOT;
};

enum class ImageFormat {
    JPEG = 0,
    PNG  = 1,
    WEBP = 2,
    BMP  = 3
};

enum class AnimationFormat {
    GIF  = 0,
    WEBP = 1
};

enum class UpdateCheckInterval {
    EveryDay    = 0,
    Every3Days  = 1,
    EveryWeek   = 2,
    Every2Weeks = 3,
    EveryMonth  = 4
};

// What a finished copy leaves behind: just the clipboard, or the clipboard plus a
// browser page waiting for one Ctrl + V. The overlay's Search on web button asks
// for Lens and the Translate button beside it asks for Translate; every other
// entry point asks for None.
enum class WebOpenTarget {
    None      = 0,
    Lens      = 1,
    Translate = 2
};

enum TrayMenuID {
    IDM_TRAY_REGION = 2001,
    IDM_TRAY_FULL,
    IDM_TRAY_PREV_REGION,
    IDM_TRAY_PIN_CLIPBOARD,
    IDM_TRAY_EDIT_CLIPBOARD,
    IDM_TRAY_SEARCH_GOOGLE,
    IDM_TRAY_OPEN_IMAGE,
    IDM_TRAY_OPEN_PIN_IMAGE,
    IDM_TRAY_OPEN_FOLDER,
    IDM_TRAY_OPTIONS,
    IDM_TRAY_STARTUP_RUN,
    IDM_TRAY_SMOOTH_PINS,
    IDM_TRAY_SHOW_TOOLBAR_PINS,
    IDM_TRAY_SHOW_OUTLINE_PINS,
    IDM_TRAY_CLOSE_PINS,
    IDM_TRAY_CHECK_UPDATE,
    IDM_TRAY_SHORTCUTS,
    IDM_TRAY_EXIT
};

enum class OverlayTool {
    SelectMove = 0,
    Pen,
    Highlighter,
    Line,
    Arrow,
    NumberArrow,
    Rectangle,
    Ellipse,
    TextBox,
    MosaicSquare,
    MosaicCircle
};

enum class DragMode {
    None = 0,
    PendingOutsideSelection,
    CreatingSelection,
    MovingSelection,
    ResizeTL, ResizeT, ResizeTR,
    ResizeR,  ResizeBR, ResizeB,
    ResizeBL, ResizeL,
    DrawingAnnotation,
    MovingAnnotation,
    DraggingAnnotationStart,
    DraggingAnnotationEnd,
    DraggingAnnotationCorner,
    DraggingAnnotationEdge,
    MarqueeSelectingAnnotations,
    DraggingHUD,
    ResizingFrameStrip,
    ScrollingFrameStrip,
    SelectingFrameCards
};

// What the snap guide draws while a drag is latched on: the 15 degree ray a corner pull rides, the
// exact point it landed on, the outline it landed on (a side, a stroke or a circle's curve), or the
// edges a whole annotation lined up with.
enum class SnapHintKind {
    None = 0,
    Ray,
    Point,
    Outline,
    Align
};

struct PointF2D {
    float x = 0.0f;
    float y = 0.0f;
};

struct Annotation {
    int id = 0;
    OverlayTool tool = OverlayTool::Arrow;
    Color color = Color(255, 239, 68, 68);
    float strokeWidth = 4.0f;
    std::vector<PointF2D> points;
    PointF2D startPt{0.0f, 0.0f};
    PointF2D endPt{0.0f, 0.0f};
    std::wstring text;
    int stepNumber = 1;
};

// The part of a snapshot that says which piece of the screen the annotations belong to.
struct OverlaySelectionState {
    bool hasSelection = false;
    RECT selRect{0, 0, 0, 0};
    bool hasCustomQuad = false;
    bool hasEllipseSelection = false;
    POINT selQuad[4] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
};

// What one undo step has to put back. The area travels with the annotations because the
// area is itself undoable now: stepping back to the vectors drawn over the previous area
// while the current one is still selected would show them against the wrong crop. The two
// are always restored together, so an undo can never land them on mismatched geometry.
struct OverlayUndoSnapshot {
    std::vector<Annotation> annotations;
    OverlaySelectionState selection;
};

struct DockButton {
    int id = 0;
    RECT rect{0, 0, 0, 0};
    std::wstring label;
    std::wstring tooltip;
    bool isTool = false;
    OverlayTool tool = OverlayTool::Arrow;
    bool isColor = false;
    Color swatchColor = Color(255, 239, 68, 68);
    bool isStroke = false;
    float strokeVal = 4.0f;
    bool isPrimaryAction = false;
};

enum DockBtnID {
    DBTN_TOOL_BASE = 300,
    DBTN_COLOR_BASE = 350,
    DBTN_STROKE_BASE = 380,
    DBTN_ACT_COPY = 400,
    DBTN_ACT_SAVE,
    DBTN_ACT_SAVE_AS,
    DBTN_ACT_PIN,
    DBTN_ACT_OCR,
    DBTN_ACT_ZOOM_OUT,
    DBTN_ACT_ZOOM_IN,
    DBTN_ACT_ZOOM_RESET,
    DBTN_ACT_POS_RESET,
    DBTN_ACT_PIN_HIDE_IMAGE,
    DBTN_ACT_PIN_OUTLINE,
    DBTN_ACT_PIN_HIDE_TOOLBAR,
    DBTN_ACT_PIN_UNFILTER,
    DBTN_ACT_UNDO,
    DBTN_ACT_REDO,
    DBTN_ACT_CLEAR,
    DBTN_ACT_RESET_NUM,
    DBTN_ACT_CLOSE,
    DBTN_ACT_DRAG_HUD,
    DBTN_ACT_FRAME_PLAY_PAUSE,
    DBTN_ACT_FRAME_TOGGLE,
    DBTN_ACT_SCALE_RESET_100,
    DBTN_ACT_PIN_SEARCH_GOOGLE,
    DBTN_ACT_SEARCH_GOOGLE,
    DBTN_ACT_TRANSLATE
};

enum class PinnedSnapMode {
    None              = 0,
    CornerBottomLeft  = 1,
    CornerTopLeft     = 2,
    CornerTopRight    = 3,
    CornerBottomRight = 4,
    SideLeft          = 5,
    SideRight         = 6,
    SideTop           = 7,
    SideBottom        = 8
};

struct PinnedWindowData {
    Bitmap* bmp = nullptr;
    std::vector<Bitmap*> animFrames;
    std::vector<int> animDelaysMs;
    size_t curFrameIdx = 0;
    bool animPaused = false;
    int origW = 0;
    int origH = 0;
    float scale = 1.0f;
    float initialScale = 1.0f;
    int screenImgX = 0;
    int screenImgY = 0;
    int initialScreenImgX = 0;
    int initialScreenImgY = 0;
    int winX = 0;
    int winY = 0;
    int winW = 32;
    int winH = 32;
    RECT imgRect{0, 0, 0, 0};
    RECT lastRgnImgRect{0, 0, 0, 0};
    RECT lastRgnSliceRect{0, 0, 0, 0};
    RECT lastRgnStripRect{0, 0, 0, 0};
    bool lastRgnHideToolbar = false;
    bool hasAppliedRgn = false;
    bool hideImage = false;
    bool hideToolbar = false;
    bool hideOutline = false;
    bool smoothImage = false;
    bool isSelected = false;
    bool dragging = false;
    bool dragMoved = false;
    POINT dragStartMouse{0, 0};
    POINT dragStartWnd{0, 0};
    int hoveredBtnId = -1;
    int pressedBtnId = -1;
    bool pressedBtnShift = false;
    POINT lastHoverMouse{-10000, -10000};
    bool pendingRightDblClickClose = false;
    bool pendingLeftDblClickToggleToolbar = false;
    bool pendingMiddleClickReset = false;
    bool showingImgHoverTip = false;
    bool trackingMouseLeave = false;
    std::vector<DockButton> buttons;
    RECT sizeRowRect{0, 0, 0, 0};
    RECT sizeBoxRect{0, 0, 0, 0};
    RECT pctBoxRect{0, 0, 0, 0};
    RECT pctResetBtnRect{0, 0, 0, 0};
    int sizeTextLeftX = 0;
    int pctTextLeftX = 0;
    bool hoveredSizeBox = false;
    bool hoveredPctBox = false;
    bool hoveredPctResetBtn = false;
    bool pressedPctResetBtn = false;
    bool pressedPctResetShift = false;
    bool isEditingSize = false;
    bool isDraggingSizeText = false;
    std::wstring editingSizeText;
    size_t sizeCaretPos = 0;
    size_t sizeSelAnchor = 0;
    bool isEditingPct = false;
    bool isDraggingPctText = false;
    std::wstring editingPctText;
    size_t pctCaretPos = 0;
    size_t pctSelAnchor = 0;
    HDC hCacheDC = nullptr;
    HBITMAP hCacheBmp = nullptr;
    HGDIOBJ hCacheOldBmp = nullptr;
    DWORD* cachePixels = nullptr;
    int cachedImgW = 0;
    int cachedImgH = 0;
    int cachedViewX = 0;
    int cachedViewY = 0;
    int cachedViewW = 0;
    int cachedViewH = 0;
    size_t cachedFrameIdx = (size_t)-1;
    bool cachedHideOutline = false;
    bool cachedSelected = false;
    bool cachedSmooth = false;
    bool cachedHq = false;
    PinnedSnapMode zoomSnapMode = PinnedSnapMode::None;
    double zoomSideCenterX = 0.0;
    double zoomSideCenterY = 0.0;
    POINT lastZoomCursorPt{ -999999, -999999 };
    double zoomCursorRelX = 0.5;
    double zoomCursorRelY = 0.5;
    bool hasCustomQuad = false;
    bool hasEllipseMask = false;
    PointF normQuad[4] = { PointF(0.0f, 0.0f), PointF(1.0f, 0.0f), PointF(1.0f, 1.0f), PointF(0.0f, 1.0f) };
};

