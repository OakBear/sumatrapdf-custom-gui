/* Copyright 2024 the SumatraPDF project authors (see AUTHORS file).
   License: Simplified BSD (see COPYING.BSD) */

#include "base/Base.h"
#include "base/Win.h"
#include "gui/Dpi.h"

#include "gui/UIModels.h"

#include "gui/Layout.h"
#include "gui/win/WinGui.h"
#include "gui/PlatformFont.h"
#include "gui/Gfx.h"
#include "gui/GuiColors.h"
#include "gui/VirtCtrl.h"
#include "gui/win/TabsCtrl.h"
#include "AppHelpersCommon.h"

#include <string>

// Forward declaration - defined in MainWindow.cpp
struct MainWindow;
MainWindow* FindMainWindowByHwnd(HWND hwnd);

//--- Tabs
//
// TabsCtrl is a VirtCtrl hosted in its own child HWND so the frame can
// SetWindowPos it, and so the drag loop can capture the mouse and map to
// screen coordinates. Each tab is a TabCtrl child with a VirtCloseButton.

static Kind kindTabs = "tabs";
static Kind kindTabCtrl = "tabCtrl";
static Kind kindTabsPlus = "tabsPlus";

using Gdiplus::Bitmap;
using Gdiplus::CompositingQualityHighQuality;
using Gdiplus::Font;
using Gdiplus::Graphics;
using Gdiplus::SolidBrush;
using Gdiplus::StringAlignmentCenter;
using Gdiplus::StringFormat;
using Gdiplus::TextRenderingHintClearTypeGridFit;
using Gdiplus::UnitPixel;

static const WStr kTabsCtrlClassName = L"SumatraTabsCtrlClass";

// hwnd is kept LTR (like the canvas); UI direction comes from the parent frame
static bool IsTabsRtl(HWND hwnd) {
    HWND parent = GetParent(hwnd);
    return parent && HwndIsRtl(parent);
}

TabInfo::~TabInfo() {
    str::Free(text);
    str::Free(tooltip);
    str::Free(pageText);
}

static Gdiplus::Color GdipCol(Color c) {
    return GdiRgbFromColor(c);
}

//--- TabCtrl: one tab

// paints the tab (background, title, dirty dot) and hosts its ✕. It doesn't own
// its TabInfo: the control's `tabs` does
struct TabCtrl : VirtCtrl {
    TabsCtrl* tabsCtrl = nullptr;
    TabInfo* ti = nullptr;
    VirtCloseButton* closeBtn = nullptr;
    Size idealSize;
    // the ✕ glyph itself, inside the close button's larger hit area
    Rect rClose;

    TabCtrl();
    ~TabCtrl() override = default;

    int Idx();
    bool IsSelected();
    bool IsUnderMouse();
    bool CloseVisible();
    Color BgColor();

    Size GetIdealSize() override;
    void SetBounds(Rect) override;
    void Paint(VirtPaintCtx&) override;
    void OnMouseDown(VirtMouseEvent*);
    void OnMouseUp(VirtMouseEvent*);
    void OnGetTooltip(VirtTooltipEvent*);
    void OnCloseClick(VirtMouseEvent* ev = nullptr);
};

TabCtrl::TabCtrl() {
    kind = kindTabCtrl;
    colorDefaults = gColsTab;
    nColors = kColTabCount;
    onMouseDown = MkMethod1<TabCtrl, VirtMouseEvent*, &TabCtrl::OnMouseDown>(this);
    onMouseUp = MkMethod1<TabCtrl, VirtMouseEvent*, &TabCtrl::OnMouseUp>(this);
    onGetTooltip = MkMethod1<TabCtrl, VirtTooltipEvent*, &TabCtrl::OnGetTooltip>(this);
    closeBtn = new VirtCloseButton();
    closeBtn->onClick = MkMethod1<TabCtrl, VirtMouseEvent*, &TabCtrl::OnCloseClick>(this);
    closeBtn->visibility = Visibility::Collapse;
    AddChild(closeBtn);
}

int TabCtrl::Idx() {
    return tabsCtrl ? VecFind(tabsCtrl->tabs, ti) : -1;
}

bool TabCtrl::IsSelected() {
    int idx = Idx();
    if (idx < 0) {
        return false;
    }
    TabsCtrl* tc = tabsCtrl;
    if (tc->IsValidIdx(tc->tabForceShowSelected)) {
        return idx == tc->tabForceShowSelected;
    }
    return idx == tc->selectedIdx;
}

bool TabCtrl::IsUnderMouse() {
    return tabsCtrl && tabsCtrl->tabHighlighted == Idx();
}

Color TabCtrl::BgColor() {
    Color selected = GetColor(kColTabBg);
    Color inactive = GetColor(kColTabInactiveBg);
    bool isSelected = IsSelected();
    bool isUnderMouse = IsUnderMouse();
    // a tab with a color of its own keeps it, shaded when it isn't selected
    if (!IsSpecialColor(ti->tabColor)) {
        if (isSelected) {
            return ti->tabColor;
        }
        return AccentColor(ti->tabColor, isUnderMouse ? 35 : 25);
    }
    if (tabsCtrl->tabLayout == TabLayout::Unified) {
        if (ti->isMarkdown) return MkRgb(0xE5, 0xF6, 0xE9);
        if (ti->isPdf) return MkRgb(0xFF, 0xFF, 0xFF);
    }
    if (isSelected) {
        return selected;
    }
    return isUnderMouse ? AccentColor(inactive, 10) : inactive;
}

Size TabCtrl::GetIdealSize() {
    return idealSize;
}

// Close glyph grows with tab height (taller UI fonts / tab bar) so it
// stays usable on touch; floor 16 DIP, cap 28 DIP (issue #5220).
static int CloseGlyphDx(int tabDy) {
    int closeDy = limitValue(tabDy - DpiScale(6), DpiScale(16), DpiScale(28));
    return std::min(closeDy, tabDy);
}

// Padding between circle and tab edge; grow with the button.
static int CloseGlyphPad(int closeDx) {
    return std::max(DpiScale(6), closeDx / 2);
}

// what the ✕ takes from a tab sized to its label: the glyph, its padding and
// the gap before the label
static int CloseRoomDx(int tabDy) {
    int closeDx = CloseGlyphDx(tabDy);
    return closeDx + CloseGlyphPad(closeDx) + DpiScale(4);
}

// the ✕ is inset from the tab's edge, but its hit area is the whole gutter
// (~40 DIP, full height) so it stays easy to hit
void TabCtrl::SetBounds(Rect r) {
    VirtCtrl::SetBounds(r);
    HWND hwnd = GetHwnd();
    int dx = r.dx;
    int dy = r.dy;

    int closeDx = CloseGlyphDx(dy);
    int closeDy = closeDx;
    int closePad = CloseGlyphPad(closeDx);
    // Keep the glyph inside the tab when tabs are very narrow.
    if (closeDx + closePad > dx && dx > 0) {
        closeDx = std::min(closeDx, std::max(DpiScale(12), dx - 2));
        closeDy = closeDx;
        closePad = std::max(1, (dx - closeDx) / 2);
    }
    int closeY = (dy - closeDy) / 2;

    // Hit target: at least ~40 DIP wide (touch-friendly), full tab height.
    // Cap at half the tab so title still has a drag/select zone.
    int minHitDx = DpiScale(40);
    int hitDx = std::max(closeDx + (2 * closePad), minHitDx);
    hitDx = std::min(hitDx, std::max(closeDx + closePad, dx / 2));
    hitDx = std::min(hitDx, dx);

    bool isRtl = IsTabsRtl(hwnd);
    Rect hit;
    if (isRtl) {
        hit = {r.x, r.y, hitDx, dy};
        rClose = {r.x + closePad, r.y + closeY, closeDx, closeDy};
    } else {
        hit = {r.x + dx - hitDx, r.y, hitDx, dy};
        rClose = {r.x + dx - closeDx - closePad, r.y + closeY, closeDx, closeDy};
    }
    // the glyph is painted in the button's content rect, so the padding is what
    // makes the hit area bigger than the ✕ itself
    closeBtn->padding.left = rClose.x - hit.x;
    closeBtn->padding.top = rClose.y - hit.y;
    closeBtn->padding.right = hit.Right() - rClose.Right();
    closeBtn->padding.bottom = hit.Bottom() - rClose.Bottom();
    closeBtn->SetBounds(hit);
}

// like Chrome: only the selected tab shows (and hit-tests) its ✕, so a click
// on a non-selected tab always selects it and can't accidentally close it.
// The pinned Home tab has no room for one
bool TabCtrl::CloseVisible() {
    bool hasRoom = !ti->fitToLabel || !ti->isPinned;
    return ti->canClose && hasRoom && IsSelected();
}

void TabCtrl::Paint(VirtPaintCtx& ctx) {
    Gfx* gfx = ctx.gfx;
    HWND hwnd = GetHwnd();
    Rect r = ctx.bounds;
    Color tabBgCol = BgColor();
    Color textColor = TabTextColorForBackground(GetColor(kColTabText), tabBgCol);
    if (ti->isError) {
        // a tab whose document failed to load shows its title in red, shaded
        // to stay readable on light and dark tab backgrounds
        textColor = IsLightColor(tabBgCol) ? MkRgb(0xC4, 0x1E, 0x1E) : MkRgb(0xFF, 0x6A, 0x6A);
    }

    gfx->FillRect(r, tabBgCol);

    bool isRtl = IsTabsRtl(hwnd);
    if (tabsCtrl->tabLayout == TabLayout::Unified) {
        int divider = std::min(r.dx, DpiScale(2));
        if (Idx() > 0) {
            int x = isRtl ? r.Right() - divider : r.x;
            gfx->FillRect({x, r.y, divider, r.dy}, MkRgb(0xB3, 0xC1, 0xBB));
        }
        bool selected = IsSelected();
        if (selected || IsUnderMouse()) {
            int height = std::min(r.dy, DpiScale(selected ? 3 : 2));
            Color mark = selected ? MkRgb(0x16, 0x64, 0xAE) : MkRgb(0x8B, 0xAF, 0xCF);
            gfx->FillRect({r.x, r.Bottom() - height, r.dx, height}, mark);
        }
    }
    PlatformFont* font = tabsCtrl->GetFont();

    // draw text — inset from the close glyph (size varies with tab height),
    // or using the full tab width when the ✕ is hidden
    Rect rTxt = r;
    int textPad = DpiScale(8);
    int textGap = DpiScale(4);
    bool closeVisible = CloseVisible();
    if (isRtl) {
        // RTL: close on the left — text after the close circle
        int textLeft = closeVisible ? rClose.x + rClose.dx + textGap : r.x + textPad;
        rTxt.x = textLeft;
        rTxt.dx = std::max(0, (r.x + r.dx - textPad) - textLeft);
    } else {
        // LTR: close on the right — text before the close circle
        rTxt.x = r.x + textPad;
        int textRight = closeVisible ? rClose.x - textGap : r.x + r.dx - textPad;
        rTxt.dx = std::max(0, textRight - rTxt.x);
    }
    PlatformFont* pageFont = font;
    int pageDx = 0;
    if (len(ti->pageText) > 0) {
        PlatformFont* scaled = GetScaledPlatformFont(font, 85);
        if (scaled) {
            pageFont = scaled;
        }
        pageDx = gfx->MeasureText(ti->pageText, pageFont).dx;
        if (pageDx + DpiScale(12) >= rTxt.dx) {
            pageDx = 0;
        }
    }

    Rect rFile = rTxt;
    Rect rPage{};
    if (pageDx > 0) {
        if (isRtl) {
            rPage = {rTxt.x, rTxt.y, pageDx, rTxt.dy};
            rFile.x = rTxt.x + pageDx;
            rFile.dx = rTxt.dx - pageDx;
        } else {
            rFile.dx = rTxt.dx - pageDx;
            rPage = {rFile.Right(), rTxt.y, pageDx, rTxt.dy};
        }
    }

    u32 fmt = gfxTextEllipsis | gfxTextVCenter | (isRtl ? gfxTextRight : gfxTextLeft);
    if (ti->fitToLabel) {
        // the margins are the tab's own: see FitToLabelDx(). The label keeps its
        // place whether the ✕ shows or not
        rFile = r;
        if (!ti->isPinned) {
            int room = CloseRoomDx(r.dy);
            rFile.dx = std::max(0, rFile.dx - room);
            if (isRtl) {
                rFile.x += room;
            }
        }
        fmt = gfxTextEllipsis | gfxTextVCenter | gfxTextCenter;
    }
    gfx->DrawText(ti->text, rFile, fmt, font, textColor);
    if (pageDx > 0) {
        Color pageCol = AccentColor(textColor, 40);
        u32 pageFmt = gfxTextVCenter | gfxTextNoClip | (isRtl ? gfxTextRight : gfxTextLeft);
        gfx->DrawText(ti->pageText, rPage, pageFmt, pageFont, pageCol);
    }

    // draw red dot after tab text for dirty (unsaved) tabs
    if (ti->isDirty) {
        int dotRadius = DpiScale(3);
        // the text may have been ellipsized, so the dot goes after whichever is
        // narrower: the text or the room it had
        int textDx = std::min(gfx->MeasureText(ti->text, font).dx, rFile.dx);
        int textEnd = isRtl ? rFile.Right() : rFile.x + textDx;
        int maxX = rFile.Right() - (dotRadius * 2);
        int dotX = std::min(textEnd + dotRadius, maxX);
        int dotY = r.y + ((r.dy - (dotRadius * 2)) / 2);
        gfx->FillEllipse({dotX, dotY, dotRadius * 2, dotRadius * 2}, MkRgb(0xEE, 0x22, 0x22));
    }

    // the ✕ blends into the tab, so it takes the tab's background
    closeBtn->SetColor(kColCloseCircle, tabBgCol);
}

void TabCtrl::OnMouseDown(VirtMouseEvent* ev) {
    tabsCtrl->OnTabMouseDown(this, *ev);
    ev->didHandle = true;
}

void TabCtrl::OnMouseUp(VirtMouseEvent* ev) {
    // the drag / migration handling needs capture and screen coordinates, so it
    // stays in the host WndProc
    ev->didHandle = true;
}

// VirtRoot::UpdateTooltip shows this. A second TTF_SUBCLASS tooltip on the
// tab HWND used to appear as well, so the tip showed twice.
void TabCtrl::OnGetTooltip(VirtTooltipEvent* ev) {
    if (!tabsCtrl || !tabsCtrl->withToolTips || !ti) {
        return;
    }
    ev->tip = str::DupTemp(ti->tooltip);
}

void TabCtrl::OnCloseClick(VirtMouseEvent*) {
    tabsCtrl->CloseTab(Idx());
}

//--- TabsPlusBtn: the "+" after the tabs

struct TabsPlusBtn : VirtCtrl {
    TabsCtrl* tabsCtrl = nullptr;

    TabsPlusBtn();
    ~TabsPlusBtn() override = default;

    Size GetIdealSize() override;
    void Paint(VirtPaintCtx&) override;
    void OnInvalidate();
    void OnClick(VirtMouseEvent*);
};

TabsPlusBtn::TabsPlusBtn() {
    kind = kindTabsPlus;
    colorDefaults = gColsTab;
    nColors = kColTabCount;
    cursor = CursorId::Hand;
    onMouseEnter = MkMethod0<TabsPlusBtn, &TabsPlusBtn::OnInvalidate>(this);
    onMouseLeave = MkMethod0<TabsPlusBtn, &TabsPlusBtn::OnInvalidate>(this);
    onClick = MkMethod1<TabsPlusBtn, VirtMouseEvent*, &TabsPlusBtn::OnClick>(this);
}

Size TabsPlusBtn::GetIdealSize() {
    return bounds.Size();
}

void TabsPlusBtn::Paint(VirtPaintCtx& ctx) {
    Gfx* gfx = ctx.gfx;
    Rect r = ctx.bounds;
    Color bgCol = GetColor(kColTabBg);
    if (HasFlag(vwfHovered)) {
        bgCol = AccentColor(GetColor(kColTabInactiveBg), 10);
        gfx->FillRect(r, bgCol);
    }
    Color col = TabTextColorForBackground(GetColor(kColTabText), bgCol);
    int cx = r.x + (r.dx / 2);
    int cy = r.y + (r.dy / 2);
    int arm = r.dy / 5;
    gfx->DrawLineAA({cx - arm, cy}, {cx + arm, cy}, col, 2.0f, 255);
    gfx->DrawLineAA({cx, cy - arm}, {cx, cy + arm}, col, 2.0f, 255);
}

void TabsPlusBtn::OnInvalidate() {
    Invalidate();
}

void TabsPlusBtn::OnClick(VirtMouseEvent*) {
    if (tabsCtrl->onPlusClick.IsValid()) {
        tabsCtrl->onPlusClick.Call();
    }
}

//--- Fixed button for the list of all tabs

static bool TriggerSelectionChanging(TabsCtrl* tabs);
static void TriggerSelectionChanged(TabsCtrl* tabs);
static void TriggerTabClosed(TabsCtrl* tabs, int tabIdx);

struct TabListPopup {
    HWND hwnd = nullptr;
    HWND lists[2] = {};
    HBRUSH backgrounds[2] = {};
    PlatformFont* font = nullptr;
    StrVec labels;
    Vec<int> columns[2];
    int current = -1;
    int picked = -1;
    bool closePicked = false;
    int rowHeight = 0;
    int visibleRows = 0;
    int wheelRemainder[2] = {};
    bool light = true;
    bool hasOtherDocs = false;

    ~TabListPopup() {
        for (HBRUSH brush : backgrounds) {
            if (brush) {
                DeleteObject(brush);
            }
        }
    }

    COLORREF Background(int col, bool hot = false) const {
        if (col == 1) {
            return light ? (hot ? RGB(182, 232, 195) : RGB(218, 245, 224))
                         : (hot ? RGB(38, 92, 58) : RGB(26, 66, 42));
        }
        return light ? (hot ? RGB(224, 234, 248) : RGB(250, 251, 252))
                     : (hot ? RGB(64, 70, 82) : RGB(40, 42, 46));
    }

    COLORREF TextColor(int col) const {
        return col == 1 ? (light ? RGB(16, 72, 34) : RGB(216, 248, 224))
                        : (light ? RGB(30, 34, 38) : RGB(232, 236, 240));
    }

    void DrawRow(const DRAWITEMSTRUCT& item) const;
    void ScrollAt(WPARAM wp, LPARAM lp);
    void Pick(HWND list, int row, bool close = false);
};

static constexpr int kTabListColumnId = 1;
static constexpr int kTabListHeadingId = 3;
static constexpr WCHAR kTabListPopupClass[] = L"SumatraTabListPopup";

void TabListPopup::DrawRow(const DRAWITEMSTRUCT& item) const {
    int col = item.CtlID == kTabListColumnId ? 0 : 1;
    int idx = (int)item.itemData;
    bool focused = item.hwndItem == GetFocus();
    bool highlight = focused && (item.itemState & ODS_SELECTED) != 0;
    RECT rc = item.rcItem;
    COLORREF bg = Background(col, highlight);
    HBRUSH brush = highlight ? CreateSolidBrush(bg) : backgrounds[col];
    FillRect(item.hDC, &rc, brush);
    if (highlight) {
        DeleteObject(brush);
    }
    if (item.itemID == (UINT)-1 || idx < 0 || idx >= len(labels)) {
        return;
    }

    DpiScope dpi(item.hwndItem);
    bool selected = idx == current;
    PlatformFont* drawFont = selected && font ? GetBoldPlatformFont(font) : nullptr;
    if (!drawFont) {
        drawFont = font;
    }
    HFONT hf = drawFont ? drawFont->GetHFont() : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HGDIOBJ oldFont = SelectObject(item.hDC, hf);
    int oldMode = SetBkMode(item.hDC, TRANSPARENT);
    COLORREF oldColor = SetTextColor(item.hDC, TextColor(col));
    int inset = DpiScale(23);
    if (selected) {
        RECT tick{rc.left, rc.top, rc.left + inset, rc.bottom};
        DrawTextW(item.hDC, L"\x2713", 1, &tick, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    rc.left += inset;
    rc.right = std::max(rc.left, rc.right - DpiScale(7));
    DrawTextW(item.hDC, CWStrTemp(labels[idx]), -1, &rc,
              DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SetTextColor(item.hDC, oldColor);
    SetBkMode(item.hDC, oldMode);
    SelectObject(item.hDC, oldFont);
}

void TabListPopup::ScrollAt(WPARAM wp, LPARAM lp) {
    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    RECT bounds{};
    GetWindowRect(hwnd, &bounds);
    if (!PtInRect(&bounds, pt)) {
        return;
    }
    GetWindowRect(lists[1], &bounds);
    int col = pt.x >= bounds.left ? 1 : 0;
    HWND list = lists[col];
    int count = (int)SendMessageW(list, LB_GETCOUNT, 0, 0);
    if (count <= visibleRows) {
        return;
    }
    wheelRemainder[col] += GET_WHEEL_DELTA_WPARAM(wp);
    int steps = wheelRemainder[col] / WHEEL_DELTA;
    wheelRemainder[col] %= WHEEL_DELTA;
    if (steps == 0) {
        return;
    }
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    int perStep = lines == WHEEL_PAGESCROLL ? visibleRows : (int)std::min(lines, (UINT)visibleRows);
    int top = (int)SendMessageW(list, LB_GETTOPINDEX, 0, 0);
    SendMessageW(list, LB_SETTOPINDEX, limitValue(top - steps * perStep, 0, count - visibleRows), 0);
}

void TabListPopup::Pick(HWND list, int row, bool close) {
    if (row < 0) {
        return;
    }
    LRESULT idx = SendMessageW(list, LB_GETITEMDATA, row, 0);
    if (idx != LB_ERR) {
        picked = (int)idx;
        closePicked = close;
        DestroyWindow(hwnd);
    }
}

static LRESULT CALLBACK TabListColumnProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    auto* popup = (TabListPopup*)ref;
    if (msg == WM_MOUSEWHEEL) {
        popup->ScrollAt(wp, lp);
        return 0;
    }
    if (msg == WM_LBUTTONUP || msg == WM_MBUTTONDOWN) {
        LRESULT hit = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, lp);
        int row = LOWORD(hit);
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        RECT rc{};
        bool valid = !HIWORD(hit) && SendMessageW(hwnd, LB_GETITEMRECT, row, (LPARAM)&rc) != LB_ERR && PtInRect(&rc, pt);
        bool close = msg == WM_MBUTTONDOWN;
        LRESULT res = close ? 0 : DefSubclassProc(hwnd, msg, wp, lp);
        if (valid && popup->hwnd) {
            popup->Pick(hwnd, row, close);
        }
        return res;
    }
    if (msg == WM_KEYDOWN) {
        switch (wp) {
            case VK_ESCAPE:
                DestroyWindow(popup->hwnd);
                return 0;
            case VK_RETURN:
                popup->Pick(hwnd, (int)SendMessageW(hwnd, LB_GETCURSEL, 0, 0));
                return 0;
            case VK_LEFT:
            case VK_RIGHT:
            case VK_TAB: {
                int col = wp == VK_TAB ? (hwnd == popup->lists[0] ? 1 : 0) : (wp == VK_RIGHT ? 1 : 0);
                HWND next = popup->lists[col];
                if (next != hwnd && len(popup->columns[col]) > 0) {
                    SetFocus(next);
                    if (SendMessageW(next, LB_GETCURSEL, 0, 0) == LB_ERR) {
                        SendMessageW(next, LB_SETCURSEL, SendMessageW(next, LB_GETTOPINDEX, 0, 0), 0);
                    }
                }
                return 0;
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK TabListPopupProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* popup = (TabListPopup*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        popup = (TabListPopup*)((CREATESTRUCTW*)lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)popup);
        popup->hwnd = hwnd;
    }
    if (!popup) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                DestroyWindow(hwnd);
            }
            break;
        case WM_DESTROY:
            popup->hwnd = nullptr;
            return 0;
        case WM_MOUSEWHEEL:
            popup->ScrollAt(wp, lp);
            return 0;
        case WM_MEASUREITEM:
            ((MEASUREITEMSTRUCT*)lp)->itemHeight = popup->rowHeight;
            return TRUE;
        case WM_DRAWITEM:
            popup->DrawRow(*(DRAWITEMSTRUCT*)lp);
            return TRUE;
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORSTATIC: {
            int id = GetDlgCtrlID((HWND)lp);
            int col = id == kTabListColumnId || id == kTabListHeadingId ? 0 : 1;
            HDC dc = (HDC)wp;
            SetTextColor(dc, popup->TextColor(col));
            SetBkColor(dc, popup->Background(col));
            return (LRESULT)popup->backgrounds[col];
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int ShowTabListPopup(TabListPopup& popup, HWND owner, POINT below, int anchorTop) {
    static const ATOM windowClass = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = TabListPopupProc;
        wc.hInstance = GetInstance();
        wc.hCursor = GetCachedCursor(IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOWFRAME);
        wc.lpszClassName = kTabListPopupClass;
        return RegisterClassW(&wc);
    }();
    if (!windowClass) {
        return -1;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromPoint(below, MONITOR_DEFAULTTONEAREST), &mi)) {
        return -1;
    }
    DpiScope dpi(owner);
    int gap = std::max(1, DpiScale(1));
    int workWidth = mi.rcWork.right - mi.rcWork.left;
    int columnWidth = std::min(DpiScale(360), (workWidth - gap - 2) / 2);
    int headingHeight = DpiScale(26);
    popup.rowHeight = std::max(DpiScale(28), popup.font ? PlatformFontLineHeight(popup.font) + DpiScale(10) : 0);
    int belowSpace = mi.rcWork.bottom - below.y;
    int aboveSpace = anchorTop - mi.rcWork.top;
    int heightLimit = std::min(DpiScale(480), std::max(belowSpace, aboveSpace));
    int rowLimit = std::max(1, (heightLimit - headingHeight - gap - 2) / popup.rowHeight);
    popup.visibleRows = std::min(rowLimit, std::max(len(popup.columns[0]), len(popup.columns[1])));
    int listHeight = popup.rowHeight * popup.visibleRows;
    int width = 2 * columnWidth + gap + 2;
    int height = headingHeight + gap + listHeight + 2;
    int x = limitValue((int)below.x - width, (int)mi.rcWork.left, (int)mi.rcWork.right - width);
    int y = belowSpace >= height || belowSpace >= aboveSpace ? (int)below.y : anchorTop - height;
    y = limitValue(y, (int)mi.rcWork.top, (int)mi.rcWork.bottom - height);
    for (int col = 0; col < 2; col++) {
        popup.backgrounds[col] = CreateSolidBrush(popup.Background(col));
    }
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kTabListPopupClass, L"Open tabs", WS_POPUP | WS_BORDER,
                                x, y, width, height, owner, nullptr, GetInstance(), &popup);
    if (!hwnd) {
        return -1;
    }

    HFONT hf = popup.font ? popup.font->GetHFont() : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HWND focusList = nullptr;
    for (int col = 0; col < 2; col++) {
        int left = col * (columnWidth + gap);
        const WCHAR* label = col == 1 ? L"  Markdown" : (popup.hasOtherDocs ? L"  PDF / Other" : L"  PDF");
        HWND header = CreateWindowExW(0, L"STATIC", label, WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE,
                                      left, 0, columnWidth, headingHeight, hwnd, (HMENU)(INT_PTR)(kTabListHeadingId + col),
                                      GetInstance(), nullptr);
        if (header) {
            SendMessageW(header, WM_SETFONT, (WPARAM)hf, FALSE);
        }
        DWORD style = WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT;
        HWND list = CreateWindowExW(0, L"LISTBOX", nullptr, style, left, headingHeight + gap, columnWidth, listHeight,
                                    hwnd, (HMENU)(INT_PTR)(kTabListColumnId + col), GetInstance(), nullptr);
        if (!list || !SetWindowSubclass(list, TabListColumnProc, 1, (DWORD_PTR)&popup)) {
            DestroyWindow(hwnd);
            return -1;
        }
        popup.lists[col] = list;
        SendMessageW(list, WM_SETFONT, (WPARAM)hf, FALSE);
        for (int idx : popup.columns[col]) {
            LRESULT row = SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)CWStrTemp(popup.labels[idx]));
            if (row < 0) {
                continue;
            }
            SendMessageW(list, LB_SETITEMDATA, row, idx);
            if (idx == popup.current) {
                SendMessageW(list, LB_SETCURSEL, row, 0);
                focusList = list;
            }
        }
    }
    if (!focusList) {
        focusList = popup.lists[len(popup.columns[0]) > 0 ? 0 : 1];
        SendMessageW(focusList, LB_SETCURSEL, 0, 0);
    }
    ShowWindow(hwnd, SW_SHOW);
    if (popup.hwnd) {
        SetFocus(focusList);
    }
    // Same modal lifetime as TrackPopupMenu, with ordinary list controls for wheel and keyboard input.
    MSG msg{};
    while (popup.hwnd) {
        BOOL result = GetMessageW(&msg, nullptr, 0, 0);
        if (result <= 0) {
            DestroyWindow(hwnd);
            if (result == 0) {
                PostQuitMessage((int)msg.wParam);
            }
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return popup.picked;
}

struct TabsListBtn : VirtCtrl {
    TabsCtrl* tabsCtrl = nullptr;
    bool toggle = false;
    void OnGetTooltip(VirtTooltipEvent* ev) {
        if (toggle) {
            Str next = StrL("分栏全部 / All by type");
            if (tabsCtrl->tabLayout == TabLayout::SplitAll) next = StrL("统一横排 / Single row");
            if (tabsCtrl->tabLayout == TabLayout::Unified) next = StrL("分栏限量 / Recent per type");
            ev->tip = fmt("切换到%s\n右键选择布局和位置数 / Right-click for layout and slots", next);
        } else {
            ev->tip = str::DupTemp(StrL("已打开的文件 / Open files"));
        }
    }
    TabsListBtn() {
        onGetTooltip = MkMethod1<TabsListBtn, VirtTooltipEvent*, &TabsListBtn::OnGetTooltip>(this);
        colorDefaults = gColsTab;
        nColors = kColTabCount;
        cursor = CursorId::Hand;
        onMouseEnter = MkMethod0<TabsListBtn, &TabsListBtn::OnInvalidate>(this);
        onMouseLeave = MkMethod0<TabsListBtn, &TabsListBtn::OnInvalidate>(this);
        onClick = MkMethod1<TabsListBtn, VirtMouseEvent*, &TabsListBtn::OnClick>(this);
    }
    void OnInvalidate() { Invalidate(); }
    void Paint(VirtPaintCtx& ctx) override {
        Rect r = ctx.bounds;
        Color bg = GetColor(kColTabBg);
        if (HasFlag(vwfHovered)) {
            bg = AccentColor(GetColor(kColTabInactiveBg), 10);
            ctx.gfx->FillRect(r, bg);
        }
        Color col = TabTextColorForBackground(GetColor(kColTabText), bg);
        int x = r.x + r.dx / 2;
        int y = r.y + r.dy / 2;
        int arm = std::max(1, DpiScale(4));
        if (toggle) {
            int columns = tabsCtrl->tabLayout == TabLayout::SplitRecent ? 2 : 4;
            if (tabsCtrl->tabLayout == TabLayout::Unified) columns = 1;
            int width = DpiScale(16);
            int left = x - width / 2;
            int top = y - DpiScale(5);
            int bottom = y + DpiScale(5);
            ctx.gfx->DrawLineAA({left, top}, {left + width, top}, col, 1.5f, 255);
            ctx.gfx->DrawLineAA({left, bottom}, {left + width, bottom}, col, 1.5f, 255);
            for (int i = 0; i <= columns; i++) {
                int edge = left + width * i / columns;
                ctx.gfx->DrawLineAA({edge, top}, {edge, bottom}, col, 1.5f, 255);
            }
            return;
        }
        ctx.gfx->DrawLineAA({x - arm, y - arm / 2}, {x, y + arm / 2}, col, 2.0f, 255);
        ctx.gfx->DrawLineAA({x, y + arm / 2}, {x + arm, y - arm / 2}, col, 2.0f, 255);
    }
    void OnClick(VirtMouseEvent*) {
        TabsCtrl* tabs = tabsCtrl;
        if (toggle) {
            if (tabs->onCycleTabLayout.IsValid()) tabs->onCycleTabLayout.Call();
            return;
        }
        HWND hwnd = tabs->hwnd;
        Vec<TabInfo*> entries;
        TabListPopup popup;
        popup.font = tabs->GetFont();
        popup.light = IsLightColor(tabs->GetColor(kColTabBg));
        popup.current = tabs->selectedIdx;
        int count = tabs->TabCount();
        for (int i = 0; i < count; i++) {
            TabInfo* tab = tabs->GetTab(i);
            VecAppend(entries, tab);
            popup.labels.Append(fmt("%d. %s", i + 1, tab->text));
            if (!tab->isMarkdown && !tab->isPdf && len(tab->tooltip) > 0) {
                popup.hasOtherDocs = true;
            }
        }
        if (count == 0) {
            return;
        }
        Vec<int> order;
        if (tabs->onTabListOrder.IsValid()) {
            tabs->onTabListOrder.Call(&order);
        } else {
            for (int i = 0; i < count; i++) {
                VecAppend(order, i);
            }
        }
        for (int idx : order) {
            VecAppend(popup.columns[entries[idx]->isMarkdown ? 1 : 0], idx);
        }
        Rect r = BoundsInWindow();
        POINT pt{r.Right(), r.Bottom()};
        ClientToScreen(hwnd, &pt);
        int picked = ShowTabListPopup(popup, GetAncestor(hwnd, GA_ROOT), pt, pt.y - r.dy);
        // The popup pumps messages, so resolve the chosen snapshot entry against the live tabs.
        if (picked < 0 || picked >= count || !IsWindow(hwnd) ||
            (TabsCtrl*)GetWindowLongPtrW(hwnd, GWLP_USERDATA) != tabs) {
            return;
        }
        int idx = VecFind(tabs->tabs, entries[picked]);
        if (idx < 0) return;
        if (popup.closePicked) {
            TabInfo* tab = tabs->GetTab(idx);
            if (tab->canClose && !tab->isPinned && (tab->isPdf || tab->isMarkdown)) {
                // Closing from the popup doesn't need the strip's close-button width freeze.
                TriggerTabClosed(tabs, idx);
            }
            return;
        }
        if (idx == tabs->selectedIdx) return;
        bool prevent = TriggerSelectionChanging(tabs);
        if (prevent || !IsWindow(hwnd) || (TabsCtrl*)GetWindowLongPtrW(hwnd, GWLP_USERDATA) != tabs) return;
        idx = VecFind(tabs->tabs, entries[picked]);
        if (idx < 0) return;
        tabs->SetSelected(idx);
        TriggerSelectionChanged(tabs);
    }
};

//--- TabsCtrl host window

static LRESULT CALLBACK TabsCtrlWindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    TabsCtrl* tabs = (TabsCtrl*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        CREATESTRUCT* cs = (CREATESTRUCT*)lparam;
        tabs = (TabsCtrl*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)tabs);
        tabs->hwnd = hwnd;
    }
    if (tabs && tabs->hwnd == hwnd) {
        return tabs->WndProc(hwnd, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void RegisterTabsCtrlClass() {
    static ATOM atom = 0;
    if (atom) {
        return;
    }
    WNDCLASSEXW wcex = {};
    wcex.cbSize = sizeof(wcex);
    wcex.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wcex.lpfnWndProc = TabsCtrlWindowProc;
    wcex.hInstance = GetInstance();
    wcex.hCursor = GetCachedCursor(IDC_ARROW);
    wcex.lpszClassName = kTabsCtrlClassName.s;
    atom = RegisterClassExW(&wcex);
    ReportIf(!atom);
}

//--- TabsCtrl

TabsCtrl::TabsCtrl() {
    kind = kindTabs;
    colorDefaults = gColsTab;
    nColors = kColTabCount;
}

TabsCtrl::~TabsCtrl() {
    Destroy();
    DeleteVecMembers(tabs);
    // TabCtrl children are owned via VirtCtrl::children
}

void TabsCtrl::Destroy() {
    if (hwnd) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        HwndDestroyWindowSafe(&hwnd);
    }
    if (vroot) {
        // tops do not own us; clear root pointer before deleting
        VecReset(vroot->tops);
        delete vroot;
        vroot = nullptr;
    }
    SetRoot(nullptr);
}

void TabsCtrl::ScheduleRepaint() {
    if (hwnd) {
        HwndScheduleRepaint(hwnd);
    }
}

bool TabsCtrl::IsValidIdx(int idx) {
    return idx >= 0 && idx < TabCount();
}

int TabsCtrl::TabCount() {
    return len(tabs);
}

TabCtrl* TabsCtrl::TabCtrlAt(int idx) {
    if (!IsValidIdx(idx)) {
        return nullptr;
    }
    return tabCtrls[idx];
}

PlatformFont* TabsCtrl::GetFont() const {
    return font;
}

void TabsCtrl::SetFont(PlatformFont* fontIn) {
    font = fontIn;
    if (hwnd) {
        HwndSetFont(hwnd, fontIn ? fontIn->GetHFont() : nullptr);
    }
    ScheduleRepaint();
}

void TabsCtrl::SetIsVisible(bool show) {
    VirtCtrl::SetIsVisible(show);
    if (!hwnd) {
        return;
    }
    HwndSetWindowStyle(hwnd, WS_VISIBLE, show);
}

bool TabsCtrl::IsVisible() const {
    return VirtCtrl::IsVisible();
}

// A viewport clips both painting and hit testing. Its state survives child rebuilds.
struct TabsViewport : VirtCtrl {
    int offset = 0;
    int maxOffset = 0;
    int wheelRemainder = 0;
    TabsViewport() { flags |= vwfClipChildren | vwfNoHitTest; }
    void PaintChildren(VirtPaintCtx& ctx) override {
        ctx.gfx->PushClip(ctx.clip);
        VirtCtrl::PaintChildren(ctx);
        ctx.gfx->PopClip();
    }
};

static TabsViewport* GetTabsViewport(TabsCtrl* tabs, bool markdown) {
    return tabs->ChildCount() >= 2 ? (TabsViewport*)tabs->ChildAt(markdown ? 1 : 0) : nullptr;
}

static void AttachTabsToViewports(TabsCtrl* ctrl) {
    auto* left = GetTabsViewport(ctrl, false);
    auto* right = GetTabsViewport(ctrl, true);
    for (TabCtrl* tab : ctrl->tabCtrls) {
        bool useRight = ctrl->tabLayout != TabLayout::Unified && tab->ti->isMarkdown;
        (useRight ? right : left)->AddChild(tab);
    }
}

void TabsCtrl::RebuildTabCtrls() {
    auto* left = new TabsViewport();
    auto* right = new TabsViewport();
    if (ChildCount() >= 2) {
        left->offset = GetTabsViewport(this, false)->offset;
        right->offset = GetTabsViewport(this, true)->offset;
    }
    RemoveAllChildren(true);
    AddChild(left);
    AddChild(right);
    VecReset(tabCtrls);
    int n = TabCount();
    for (int i = 0; i < n; i++) {
        auto* w = new TabCtrl();
        w->tabsCtrl = this;
        w->ti = tabs[i];
        VecAppend(tabCtrls, w);
    }
    AttachTabsToViewports(this);
    plusBtn = new TabsPlusBtn();
    plusBtn->tabsCtrl = this;
    AddChild(plusBtn);
    auto* listBtn = new TabsListBtn();
    listBtn->tabsCtrl = this;
    AddChild(listBtn);
    auto* toggleBtn = new TabsListBtn();
    toggleBtn->tabsCtrl = this;
    toggleBtn->toggle = true;
    AddChild(toggleBtn);
}

// label plus 1rem (the font's size in pixels) on each side, and room for the
// ✕ unless it's the pinned Home tab (#6469)
static int FitToLabelDx(TabsCtrl* tabs, TabInfo* ti, int tabDy) {
    PlatformFont* font = tabs->GetFont();
    if (!font) {
        return tabs->tabDefaultDx;
    }
    constexpr float kPxPerPt = 96.f / 72.f;
    int rem = DpiScale((int)(font->GetSize() * kPxPerPt + 0.5f));
    int dx = PlatformFontMeasureText(font, ti->text).dx + (2 * rem);
    if (!ti->isPinned) {
        dx += CloseRoomDx(tabDy);
    }
    return dx;
}

// a document tab sized to its file name (TabsEqualWidth = false): the margins
// TabCtrl::Paint() uses, so the name isn't ellipsized. Room for the ✕ is kept
// when it's hidden, so selecting a tab doesn't resize it
static int FitToNameDx(TabsCtrl* tabs, TabInfo* ti, int tabDy) {
    PlatformFont* font = tabs->GetFont();
    if (!font) {
        return tabs->tabDefaultDx;
    }
    int dx = DpiScale(8) + PlatformFontMeasureText(font, ti->text).dx + 1;
    if (len(ti->pageText) > 0) {
        PlatformFont* pageFont = GetScaledPlatformFont(font, 85);
        dx += PlatformFontMeasureText(pageFont ? pageFont : font, ti->pageText).dx;
    }
    if (ti->isDirty) {
        dx += DpiScale(9); // the red dot
    }
    dx += CloseRoomDx(tabDy);
    return std::min(dx, tabs->tabDefaultDx);
}

int TabsCtrl::TabDx(int idx) {
    if (idx < 0 || idx >= len(tabCtrls)) {
        return 0;
    }
    return tabCtrls[idx]->idealSize.dx;
}

bool TabsCtrl::IsOverLayoutButton(Point pt) {
    return ChildCount() >= 5 && ChildAt(4)->BoundsInWindow().Contains(pt);
}

// Calculates the size of a tab and lays the children out.
void TabsCtrl::LayoutTabs() {
    if (!hwnd || !vroot) {
        return;
    }
    Rect rect = HwndClientRect(hwnd);
    int dy = rect.dy;
    int nTabs = TabCount();
    if (nTabs == 0) {
        // Do not ScheduleRepaint here: an empty bar with a forced repaint can
        // re-enter layout/paint forever if something keeps calling LayoutTabs
        // (issue #5861). The parent hides the control when there are no tabs.
        return;
    }
    int button = std::min(dy, rect.dx / 3);
    int available = rect.dx - 3 * button;
    vroot->SetBounds(rect);
    VirtCtrl::SetBounds(rect);
    plusBtn->SetBounds({available, 0, button, dy});
    ChildAt(3)->SetBounds({rect.dx - button, 0, button, dy});
    ChildAt(4)->SetBounds({available + button, 0, button, dy});

    Vec<int> documents;
    if (tabLayout == TabLayout::Unified) {
        GetTabsViewport(this, true)->SetBounds({0, 0, 0, 0});
        LayoutGroup(false, {0, 0, available, dy}, documents);
        return;
    }
    int gap = std::min(available, DpiScale(2));
    int half = (available - gap) / 2;
    Vec<int> markdown;
    if (tabLayout == TabLayout::SplitRecent) {
        // Choose by recency, then lay out in tab order so clicking a visible file keeps it in place.
        Vec<int> order;
        if (onTabListOrder.IsValid()) onTabListOrder.Call(&order);
        if (IsValidIdx(selectedIdx)) {
            VecAppend(tabs[selectedIdx]->isMarkdown ? markdown : documents, selectedIdx);
        }
        if (len(order) == 0) {
            for (int i = 0; i < nTabs; i++) VecAppend(order, i);
        }
        for (int idx : order) {
            if (!IsValidIdx(idx) || idx == selectedIdx) continue;
            TabInfo* info = tabs[idx];
            if (info->isMarkdown && len(markdown) < tabSlotsPerType) {
                VecAppend(markdown, idx);
            } else if (info->isPdf && len(documents) < tabSlotsPerType) {
                VecAppend(documents, idx);
            }
        }
        // Keep non-PDF documents reachable on the left without taking slots from PDFs.
        for (int idx : order) {
            if (len(documents) >= tabSlotsPerType) break;
            if (!IsValidIdx(idx) || idx == selectedIdx) continue;
            TabInfo* info = tabs[idx];
            if (!info->isMarkdown && !info->isPdf && !info->fitToLabel) VecAppend(documents, idx);
        }
    }
    LayoutGroup(false, {0, 0, half, dy}, documents);
    LayoutGroup(true, {half + gap, 0, available - half - gap, dy}, markdown);
}

void TabsCtrl::LayoutGroup(bool markdown, Rect area, const Vec<int>& visible) {
    TabsViewport* viewport = GetTabsViewport(this, markdown);
    bool currentTabPerType = tabLayout == TabLayout::SplitRecent;
    int nTabs = TabCount();
    int availDx = area.dx;
    int dy = area.dy;
    int restDx = availDx;
    int nRest = 0;
    for (int i = 0; i < nTabs; i++) {
        if (tabCtrls[i]->parent != viewport) continue;
        bool vis = !currentTabPerType || VecFind(visible, i) >= 0;
        tabCtrls[i]->visibility = vis ? Visibility::Visible : Visibility::Collapse;
        if (!vis) {
            tabCtrls[i]->closeBtn->visibility = Visibility::Collapse;
            tabCtrls[i]->idealSize = {0, dy};
            continue;
        }
        if (currentTabPerType) continue;
        if (!tabs[i]->fitToLabel) {
            nRest++;
            continue;
        }
        int fitDx = FitToLabelDx(this, tabs[i], dy);
        tabCtrls[i]->idealSize = {fitDx, dy};
        restDx -= fitDx;
    }
    // TabsEqualWidth = false: as wide as the name, shrunk like equal-width
    // tabs when they don't fit, but never wider than the name needs
    Vec<int> nameDx;
    if (!currentTabPerType && !equalWidth) {
        for (int i = 0; i < nTabs; i++) {
            if (tabCtrls[i]->parent != viewport || tabCtrls[i]->visibility != Visibility::Visible) {
                continue;
            }
            if (!tabs[i]->fitToLabel) {
                VecAppend(nameDx, FitToNameDx(this, tabs[i], dy));
            }
        }
    }
    int dx;
    if (currentTabPerType) {
        dx = availDx / tabSlotsPerType;
    } else if (tabWidthFrozen && frozenTabDx > 0) {
        dx = frozenTabDx;
    } else if (equalWidth) {
        dx = std::min(tabDefaultDx, nRest > 0 ? restDx / nRest : restDx);
    } else {
        dx = len(nameDx) > 0 ? FairShareCap(nameDx, restDx) : tabDefaultDx;
    }
    int minWidth = currentTabPerType ? std::min(availDx, DpiScale(64)) : std::min(tabDefaultDx, DpiScale(kTabMinDx));
    dx = std::max(dx, minWidth);
    if (IsValidIdx(selectedIdx) && tabCtrls[selectedIdx]->parent == viewport) tabSize = {dx, dy};

    int totalW = 0;
    int nameIdx = 0;
    int extraPixels = currentTabPerType && dx == availDx / tabSlotsPerType ? availDx % tabSlotsPerType : 0;
    for (int i = 0; i < nTabs; i++) {
        if (tabCtrls[i]->parent != viewport || tabCtrls[i]->visibility != Visibility::Visible) {
            continue;
        }
        if (currentTabPerType) {
            tabCtrls[i]->idealSize = {dx + (extraPixels > 0 ? 1 : 0), dy};
            if (extraPixels > 0) extraPixels--;
        } else if (!tabs[i]->fitToLabel) {
            int tabDx = equalWidth ? dx : std::max(std::min(dx, nameDx[nameIdx++]),
                                                       std::min(tabDefaultDx, DpiScale(kTabMinDx)));
            tabCtrls[i]->idealSize = {tabDx, dy};
        }
        totalW += tabCtrls[i]->idealSize.dx;
    }

    bool isRtl = IsTabsRtl(hwnd);
    viewport->maxOffset = std::max(0, totalW - availDx);
    viewport->offset = limitValue(viewport->offset, 0, viewport->maxOffset);
    viewport->SetBounds(area);
    int x = isRtl ? area.Right() - totalW + viewport->offset : area.x - viewport->offset;
    for (int i = 0; i < nTabs; i++) {
        int idx = isRtl ? (nTabs - 1 - i) : i;
        if (tabCtrls[idx]->parent != viewport) continue;
        TabCtrl* t = tabCtrls[idx];
        if (t->visibility != Visibility::Visible) {
            t->SetBounds({-10000, -10000, 0, 0});
            continue;
        }
        Rect r = {x, 0, t->idealSize.dx, t->idealSize.dy};
        // absolute client coords; TabCtrl::SetBounds rebases via parent origin
        t->SetBounds(r);
        x += r.dx;
    }
}

// Bring a selected tab into view without undoing a manual wheel scroll on layout.
static void EnsureSelectedVisible(TabsCtrl* tabs) {
    TabCtrl* tab = tabs->TabCtrlAt(tabs->selectedIdx);
    TabsViewport* viewport = tab ? (TabsViewport*)tab->parent : nullptr;
    if (!viewport || !tab || viewport->bounds.dx <= 0) return;
    Rect view = viewport->BoundsInWindow();
    Rect r = tab->BoundsInWindow();
    int shift = 0;
    if (r.dx > view.dx) {
        shift = IsTabsRtl(tabs->hwnd) ? view.Right() - r.Right() : view.x - r.x;
    } else if (r.x < view.x) {
        shift = view.x - r.x;
    } else if (r.Right() > view.Right()) {
        shift = view.Right() - r.Right();
    }
    if (shift) {
        viewport->offset += IsTabsRtl(tabs->hwnd) ? shift : -shift;
        tabs->LayoutTabs();
    }
}

void TabsCtrl::UpdateLayout(TabLayout mode, int slots) {
    bool regroup = (tabLayout == TabLayout::Unified) != (mode == TabLayout::Unified);
    bool changed = tabLayout != mode || tabSlotsPerType != slots;
    tabLayout = mode;
    tabSlotsPerType = slots;
    if (regroup && TabCount() > 0) {
        // Keep the layout button alive while its click handler is running.
        GetTabsViewport(this, false)->RemoveAllChildren(false);
        GetTabsViewport(this, true)->RemoveAllChildren(false);
        AttachTabsToViewports(this);
    }
    if (changed) tabWidthFrozen = false;
    LayoutTabs();
    if (changed) EnsureSelectedVisible(this);
}

// Center a newly selected tab as far as the scroll limits allow.
static void CenterSelectedTab(TabsCtrl* tabs) {
    TabCtrl* tab = tabs->TabCtrlAt(tabs->selectedIdx);
    TabsViewport* viewport = tab ? (TabsViewport*)tab->parent : nullptr;
    if (!viewport || !tab || viewport->bounds.dx <= 0) return;
    Rect view = viewport->BoundsInWindow();
    Rect r = tab->BoundsInWindow();
    int shift = (view.x + view.dx / 2) - (r.x + r.dx / 2);
    int offset = viewport->offset + (IsTabsRtl(tabs->hwnd) ? shift : -shift);
    offset = limitValue(offset, 0, viewport->maxOffset);
    if (offset != viewport->offset) {
        viewport->offset = offset;
        tabs->LayoutTabs();
    }
}

// Finds the index of the tab which contains the given point.
TabsCtrl::MouseState TabsCtrl::TabStateFromMousePosition(const Point& p) {
    TabsCtrl::MouseState res;
    if (p.x < 0 || p.y < 0 || !vroot) {
        return res;
    }
    Point ptLocal{0, 0};
    ILayout* el = ElementFromPoint(vroot, p, &ptLocal);
    VirtCtrl* hit = el ? el->AsVirtCtrl() : nullptr;
    // the only child of a tab is its ✕, so anything below a tab is the ✕
    bool overClose = hit && hit->parent && IsVirtCtrlOfKind(hit->parent, kindTabCtrl);
    TabCtrl* tab = nullptr;
    for (VirtCtrl* w = hit; w; w = w->parent) {
        if (IsVirtCtrlOfKind(w, kindTabCtrl)) {
            tab = (TabCtrl*)w;
            break;
        }
    }
    if (!tab || tab->visibility != Visibility::Visible) {
        return res;
    }
    res.tabIdx = tab->Idx();
    res.tabInfo = tab->ti;
    res.overClose = overClose && tab->CloseVisible();
    Rect r = tab->BoundsInWindow();
    Rect rightHalf = r;
    int halfDx = r.dx / 2;
    rightHalf.x = r.x + halfDx;
    rightHalf.dx = halfDx;
    res.inRightHalf = rightHalf.Contains(p);
    return res;
}

// which tab the mouse is on decides the highlight and which ✕ is shown
void TabsCtrl::UpdateHover(int tabUnderMouse) {
    bool changed = (tabHighlighted != tabUnderMouse);
    tabHighlighted = tabUnderMouse;
    int n = TabCount();
    for (int i = 0; i < n; i++) {
        TabCtrl* w = tabCtrls[i];
        bool tabVis = (w->visibility == Visibility::Visible);
        auto vis = (tabVis && w->CloseVisible()) ? Visibility::Visible : Visibility::Collapse;
        if (w->closeBtn->visibility != vis) {
            w->closeBtn->visibility = vis;
            changed = true;
        }
    }
    if (changed) {
        ScheduleRepaint();
    }
}

HBITMAP TabsCtrl::RenderForDragging(int idx) {
    TabInfo* ti = GetTab(idx);
    TabCtrl* tw = TabCtrlAt(idx);
    if (!ti || !tw) {
        return nullptr;
    }
    Rect r = tw->BoundsInWindow();
    Bitmap bitmap(r.dx, r.dy);
    Graphics* gfx = Graphics::FromImage(&bitmap);
    // DrawString() on a bitmap does not work with CompositingModeSourceCopy - obscure bug.
    gfx->SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    gfx->SetCompositingQuality(CompositingQualityHighQuality);
    gfx->SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    gfx->SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    gfx->SetPageUnit(UnitPixel);

    StringFormat sfFile(StringFormat::GenericDefault());
    sfFile.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    sfFile.SetLineAlignment(StringAlignmentCenter);
    sfFile.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    StringFormat sfPage(StringFormat::GenericDefault());
    sfPage.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    sfPage.SetLineAlignment(StringAlignmentCenter);
    sfPage.SetTrimming(Gdiplus::StringTrimmingNone);

    // the drag image is the tab as it looks while selected
    Color bgCol = GetColor(kColTabBg);
    Color textCol = TabTextColorForBackground(GetColor(kColTabText), bgCol);

    SolidBrush br(GdipCol(bgCol));
    Gdiplus::Rect gr(0, 0, r.dx, r.dy);
    gfx->FillRectangle(&br, gr);

    Gdiplus::Font* f = GetFont() ? GetFont()->GetGdiplusFont() : nullptr;
    bool ownedFont = false;
    if (!f && GetFont()) {
        HDC hdc = GetDC(hwnd);
        f = new Font(hdc, GetFont()->GetHFont());
        ReleaseDC(hwnd, hdc);
        ownedFont = true;
    }

    Gdiplus::RectF rTxt(0, 0, (float)r.dx, (float)r.dy);
    rTxt.X += 8;
    rTxt.Width -= (8 + 8);

    int pageDx = 0;
    if (len(ti->pageText) > 0 && GetFont()) {
        pageDx = PlatformFontMeasureText(GetFont(), ti->pageText).dx;
        if (pageDx + 12 >= (int)rTxt.Width) {
            pageDx = 0;
        }
    }
    Gdiplus::RectF rFile = rTxt;
    Gdiplus::RectF rPage = rTxt;
    if (pageDx > 0) {
        rFile.Width = rTxt.Width - (float)pageDx;
        rPage.X = rFile.X + rFile.Width;
        rPage.Width = (float)pageDx;
    }

    br.SetColor(GdipCol(textCol));
    WCHAR* ws = CWStrTemp(ti->text);
    gfx->DrawString(ws, -1, f, rFile, &sfFile, &br);
    if (pageDx > 0) {
        br.SetColor(GdipCol(AccentColor(textCol, 40)));
        WCHAR* wsPage = CWStrTemp(ti->pageText);
        gfx->DrawString(wsPage, -1, f, rPage, &sfPage, &br);
    }
    if (ownedFont) {
        delete f;
    }

    HBITMAP ret;
    bitmap.GetHBITMAP(Gdiplus::Color(255, 255, 255), &ret);
    delete gfx;
    return ret;
}

// must be called after LayoutTabs()
static void TabsCtrlUpdateAfterChangingTabsCount(TabsCtrl* tabs) {
    HWND hwnd = tabs->hwnd;
    if (hwnd && GetCapture() == hwnd) {
        ReleaseCapture();
    }
    tabs->tabBeingClosed = -1;
    Point mousePos = HwndGetCursorPos(hwnd);
    auto tabState = tabs->TabStateFromMousePosition(mousePos);
    bool canClose = tabState.tabInfo && tabState.tabInfo->canClose;
    bool overClose = tabState.overClose && canClose;
    int tabUnderMouse = tabState.tabIdx;
    tabs->UpdateHover(tabUnderMouse);
    tabs->tabHighlightedClose = overClose ? tabUnderMouse : -1;
    if (tabs->draggingTab) {
        tabs->draggingTab = false;
        ImageList_EndDrag();
    }
}

static void TriggerSelectionChanged(TabsCtrl* tabs) {
    if (!tabs->onSelectionChanged.IsValid()) {
        return;
    }
    TabsCtrl::SelectionChangedEvent ev;
    ev.tabs = tabs;
    ev.tabIdx = tabs->selectedIdx;
    tabs->onSelectionChanged.Call(&ev);
}

static bool TriggerSelectionChanging(TabsCtrl* tabs) {
    if (!tabs->onSelectionChanging.IsValid()) {
        // allow changing
        return false;
    }

    TabsCtrl::SelectionChangingEvent ev;
    tabs->onSelectionChanging.Call(&ev);
    return ev.preventChanging;
}

static void TriggerTabMigration(TabsCtrl* tabs, int tabIdx, Point p) {
    if (!tabs->onTabMigration.IsValid()) {
        return;
    }
    TabsCtrl::MigrationEvent ev;
    ev.tabs = tabs;
    ev.tabIdx = tabIdx;
    ev.releasePoint = p;
    tabs->onTabMigration.Call(&ev);
}

static void TriggerTabClosed(TabsCtrl* tabs, int tabIdx) {
    if ((tabIdx < 0) || !tabs->onTabClosed.IsValid()) {
        return;
    }
    TabsCtrl::ClosedEvent ev;
    ev.tabs = tabs;
    ev.tabIdx = tabIdx;
    tabs->onTabClosed.Call(&ev);
}

static void TriggerTabDragged(TabsCtrl* tabs, int tab1, int tab2) {
    if (!tabs->onTabDragged.IsValid()) {
        return;
    }
    TabsCtrl::DraggedEvent ev;
    ev.tabs = tabs;
    ev.tab1 = tab1;
    ev.tab2 = tab2;
    tabs->onTabDragged.Call(&ev);
}

static void UpdateAfterDrag(TabsCtrl* tabsCtrl, int tabIdxFrom, int tabIdxTo) {
    int nTabs = tabsCtrl->TabCount();
    bool badState =
        (tabIdxFrom == tabIdxTo) || (tabIdxFrom < 0) || (tabIdxTo < 0) || (tabIdxFrom >= nTabs) || (tabIdxTo > nTabs);
    if (badState) {
        logf("tabIdxFrom: %d, tabIdxTo: %d, nTabs: %d\n", tabIdxFrom, tabIdxTo, nTabs);
        ReportDebugIf(true);
        return;
    }

    auto&& tabs = tabsCtrl->tabs;
    TabInfo* moved = tabs[tabIdxFrom];
    VecRemoveAt(tabs, tabIdxFrom);
    if (tabIdxFrom < tabIdxTo) {
        // we moved from left to right e.g. from 1 to 3
        // after removing 1 we insert not at 3 but 2
        tabIdxTo -= 1;
    }
    VecInsertAt(tabs, tabIdxTo, moved);
    tabsCtrl->RebuildTabCtrls();
    tabsCtrl->SetSelected(tabIdxTo);
    tabsCtrl->LayoutTabs();
    TabsCtrlUpdateAfterChangingTabsCount(tabsCtrl);
}

// clicking a tab selects it (and arms a possible drag)
void TabsCtrl::OnTabMouseDown(TabCtrl* tab, VirtMouseEvent& ev) {
    int idx = tab->Idx();
    UpdateHover(idx);
    if (idx != selectedIdx) {
        if (TriggerSelectionChanging(this)) {
            return;
        }
        SetSelected(idx);
        TriggerSelectionChanged(this);
        // LoadModelIntoTab() can pump messages; ensure tabs are fully painted.
        HwndRepaintNow(hwnd);
    }
    // SetSelected/TriggerSelectionChanged above can pump messages
    // (LoadModelIntoTab), which may remove tabs and leave idx stale
    TabInfo* ti = GetTab(idx);
    if (!ti || ti->isPinned) {
        return;
    }
    Rect r = tab->BoundsInWindow();
    grabLocation.x = ev.ptWindow.x - r.x;
    grabLocation.y = ev.ptWindow.y - r.y;
    SetCapture(hwnd);
}

void TabsCtrl::CloseTab(int idx) {
    if (!IsValidIdx(idx)) {
        return;
    }
    // freeze tab widths so next close button stays under cursor;
    // unfreezes when mouse leaves the tab control
    frozenTabDx = tabSize.dx;
    tabWidthFrozen = true;
    TriggerTabClosed(this, idx);
    // TriggerTabClosed() might have destroyed the window and this TabsCtrl
    if (!FindMainWindowByHwnd(hwnd)) {
        return;
    }
    ScheduleRepaint();
    tabBeingClosed = -1;
}

static bool CanDragTab(TabInfo* tab) {
    if (tab->isPinned) {
        return false;
    }
    return true;
}

void TabsCtrl::Paint(VirtPaintCtx&) {
    // children paint themselves; host WM_PAINT fills the background
}

LRESULT TabsCtrl::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) {
        HWND frame = GetAncestor(hwnd, GA_ROOT);
        if (frame && GetForegroundWindow() == frame) {
            return MA_NOACTIVATE;
        }
    }
    Point mousePos = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    if (WM_MOUSELEAVE == msg) {
        mousePos = HwndGetCursorPos(hwnd);
    }

    TabsCtrl::MouseState tabState;

    bool overClose = false;
    bool canClose = true;
    int tabUnderMouse = -1;

    if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || (msg == WM_MOUSELEAVE)) {
        tabState = TabStateFromMousePosition(mousePos);
        tabUnderMouse = tabState.tabIdx;
        canClose = tabState.tabInfo && tabState.tabInfo->canClose;
        overClose = tabState.overClose && canClose;
        lastMousePos = mousePos;
    }

    if (draggingTab && msg == WM_MOUSEMOVE) {
        Point p = HwndMapWindowPoint(hwnd, nullptr, mousePos);
        ImageList_DragMove(p.x, p.y);
        return 0;
    }

    // Check if mouse has moved beyond system drag threshold
    bool beyondDragThreshold = false;
    if (msg == WM_MOUSEMOVE && GetCapture() == hwnd && !draggingTab) {
        TabCtrl* hlCtrl = TabCtrlAt(tabHighlighted);
        if (hlCtrl) {
            int cxDrag = GetSystemMetrics(SM_CXDRAG);
            int cyDrag = GetSystemMetrics(SM_CYDRAG);
            Rect r = hlCtrl->BoundsInWindow();
            beyondDragThreshold =
                (abs(mousePos.x - grabLocation.x - r.x) > cxDrag) || (abs(mousePos.y - grabLocation.y - r.y) > cyDrag);
        }
    }

    switch (msg) {
        case WM_NCHITTEST: {
            // parts that are HTTRANSPARENT are used to move the window
            if (!inTitleBar || hwnd == GetCapture()) {
                return HTCLIENT;
            }
            mousePos = HwndScreenToClient(hwnd, mousePos);
            tabState = TabStateFromMousePosition(mousePos);
            if (tabState.tabIdx >= 0 || (plusBtn && plusBtn->BoundsInWindow().Contains(mousePos)) ||
                (ChildCount() >= 5 && (ChildAt(3)->BoundsInWindow().Contains(mousePos) ||
                                       IsOverLayoutButton(mousePos)))) {
                return HTCLIENT;
            }
            return HTTRANSPARENT;
        }

        case WM_SIZE:
            LayoutTabs();
            EnsureSelectedVisible(this);
            break;

        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            auto* right = GetTabsViewport(this, true);
            bool markdown = right && right->BoundsInWindow().Contains(HwndGetCursorPos(hwnd));
            TabsViewport* viewport = GetTabsViewport(this, markdown);
            if (!viewport) return 0;
            viewport->wheelRemainder += GET_WHEEL_DELTA_WPARAM(wp);
            int steps = viewport->wheelRemainder / WHEEL_DELTA;
            viewport->wheelRemainder %= WHEEL_DELTA;
            int direction = msg == WM_MOUSEWHEEL ? -1 : 1;
            if (IsTabsRtl(hwnd)) direction = -direction;
            viewport->offset += direction * steps * DpiScale(80);
            LayoutTabs();
            UpdateHover(TabStateFromMousePosition(HwndGetCursorPos(hwnd)).tabIdx);
            ScheduleRepaint();
            return 0;
        }

        case WM_MOUSELEAVE: {
            if (tabWidthFrozen) {
                tabWidthFrozen = false;
                LayoutTabs();
            }
            LRESULT res = 0;
            if (vroot) {
                vroot->OnMessage(msg, wp, lp, res);
            }
            tabHighlightedClose = -1;
            UpdateHover(-1);
            break;
        }

        case WM_MOUSEMOVE: {
            TrackMouseLeave(hwnd);
            bool isDragging = (GetCapture() == hwnd);
            int hl = tabHighlighted;
            if (isDragging && beyondDragThreshold) {
                if (hl < 0) {
                    return 0;
                }
                // move the tab out: draw it as a image and drag around the screen
                draggingTab = true;
                TabCtrl* hlCtrl = TabCtrlAt(hl);
                HBITMAP hbmp = RenderForDragging(hl);
                if (!hbmp || !hlCtrl) {
                    logf("TabsCtrl::WndProc: RenderForDragging failed for tab %d\n", hl);
                    return 0;
                }
                Rect r = hlCtrl->BoundsInWindow();
                HIMAGELIST himl = ImageList_Create(r.dx, r.dy, 0, 1, 0);
                ImageList_Add(himl, hbmp, nullptr);
                ImageList_BeginDrag(himl, 0, grabLocation.x, grabLocation.y);
                DeleteObject(hbmp);
                DeleteObject(himl);
                Point p = HwndMapWindowPoint(hwnd, nullptr, mousePos);
                ImageList_DragEnter(nullptr, p.x, p.y);
                return 0;
            }

            LRESULT res = 0;
            if (vroot) {
                vroot->OnMessage(msg, wp, lp, res);
            }

            if (hl != tabUnderMouse) {
                // note: hl == -1 possible repro: we start drag, a file gets loaded via DDE etc.
                // which re-layouts tabs and mouse is no longer over a tab
                if (isDragging && hl != -1 && tabUnderMouse != -1) {
                    // send notification if the highlighted tab is dragged over another
                    if (!CanDragTab(GetTab(tabUnderMouse))) {
                        TriggerTabDragged(this, hl, tabUnderMouse);
                        UpdateAfterDrag(this, hl, tabUnderMouse);
                        return 0;
                    }
                }
                UpdateHover(tabUnderMouse);
                return 0;
            }
            int xHl = -1;
            if (overClose && !isDragging) {
                xHl = hl;
            }
            if (tabHighlightedClose != xHl) {
                tabHighlightedClose = xHl;
                ScheduleRepaint();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            if (overClose) {
                tabBeingClosed = tabUnderMouse;
            }
            LRESULT res = 0;
            if (vroot) {
                vroot->OnMessage(msg, wp, lp, res);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            bool isDragging = (GetCapture() == hwnd);
            if (isDragging) {
                ReleaseCapture();
            }
            if (tabBeingClosed != -1 && tabUnderMouse == tabBeingClosed && overClose) {
                // the ✕ is a control of its own: it runs CloseTab() from here
                LRESULT res = 0;
                if (vroot) {
                    vroot->OnMessage(msg, wp, lp, res);
                }
                return 0;
            }
            // we don't always get WM_MOUSEMOVE before WM_LBUTTONUP so
            // update the hover state
            UpdateHover(tabUnderMouse);

            if (!draggingTab) {
                LRESULT res = 0;
                if (vroot) {
                    vroot->OnMessage(msg, wp, lp, res);
                }
                return 0;
            }
            draggingTab = false;
            ImageList_EndDrag();
            int selectedTab = selectedIdx;
            if (tabUnderMouse < 0) {
                // migrate to new/different window
                Point scPoint = HwndClientToScreen(hwnd, mousePos);
                TriggerTabMigration(this, selectedTab, scPoint);
                return 0;
            }
            int dstIdx = tabUnderMouse;
            if (tabState.inRightHalf) {
                dstIdx++;
            }
            if (dstIdx == selectedTab) {
                return 0;
            }
            if ((dstIdx < TabCount()) && GetTab(dstIdx)->isPinned) {
                return 0;
            }
            TriggerTabDragged(this, selectedTab, dstIdx);
            UpdateAfterDrag(this, selectedTab, dstIdx);
            ScheduleRepaint();
            return 0;
        }

        case WM_MBUTTONDOWN: {
            // middle-clicking unconditionally closes the tab
            tabBeingClosed = tabUnderMouse;
            if (tabBeingClosed < 0 || !canClose) {
                return 0;
            }
            CloseTab(tabBeingClosed);
            return 0;
        }

        case WM_RBUTTONUP:
        case WM_CONTEXTMENU: {
            LRESULT res = 0;
            if (VirtTreeOnMessage(hwnd, vroot, msg, wp, lp, res)) {
                return res;
            }
            break;
        }

        case WM_SETCURSOR: {
            LRESULT res = 0;
            if (VirtTreeOnMessage(hwnd, vroot, msg, wp, lp, res)) {
                return res;
            }
            break;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            // BeginPaint / EndPaint only to consume the update region: ValidateRect
            // doesn't clear it on a hidden control, so WM_PAINT was regenerated
            // forever (fullscreen hides the tab bar), starving the low-priority
            // WM_TIMER that drives smooth wheel scrolling (issue #5865).
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            defer {
                EndPaint(hwnd, &ps);
            };
            if (!IsWindowVisible(hwnd)) {
                return 0;
            }
            Rect clientRc = HwndClientRect(hwnd);
            if (clientRc.IsEmpty()) {
                return 0;
            }
            HDC hdc = GetDC(hwnd);
            Color bgCol = GetColor(kColTabBg);
            if (vroot) {
                PaintVirtTree(vroot, hdc, clientRc, bgCol);
            } else {
                // no tabs: nothing but the background
                HdcFillRect(hdc, clientRc, bgCol);
            }
            ReleaseDC(hwnd, hdc);
            return 0;
        }

        case WM_NCDESTROY:
            // HWND is going away; detach without DestroyWindow
            if (this->hwnd == hwnd) {
                this->hwnd = nullptr;
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            break;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND TabsCtrl::Create(TabsCtrl::CreateArgs& args) {
    RegisterTabsCtrlClass();
    withToolTips = args.withToolTips;
    tabDefaultDx = args.tabDefaultDx;
    equalWidth = args.equalWidth;
    font = args.font;
    ctrlID = args.ctrlID;

    DWORD style = WS_CHILD | WS_CLIPSIBLINGS | WS_VISIBLE;
    DWORD exStyle = 0;
    if (args.isRtl) {
        exStyle |= WS_EX_LAYOUTRTL | WS_EX_NOINHERITLAYOUT;
    }

    HWND created = CreateWindowExW(exStyle, kTabsCtrlClassName.s, L"", style, 0, 0, 0, 0, args.parent,
                                   (HMENU)(INT_PTR)ctrlID, GetInstance(), this);
    ReportIf(!created || created != hwnd);
    if (!hwnd) {
        return nullptr;
    }
    if (font) {
        HwndSetFont(hwnd, font->GetHFont());
    }

    vroot = new VirtRoot(hwnd);
    // non-owning top: MainWindow owns TabsCtrl, TabsCtrl owns vroot
    Vec<VirtCtrl*> tops;
    VecAppend(tops, this);
    vroot->SetTops(tops);
    return hwnd;
}

Size TabsCtrl::GetIdealSize() {
    Size sz{32, 128};
    return sz;
}

// takes ownership of tab
int TabsCtrl::InsertTab(int idx, TabInfo* tab, bool update) {
    ReportIf(idx < 0);
    VecInsertAt(tabs, idx, tab);
    RebuildTabCtrls();
    if (update) {
        // LayoutTabs() must be before SetSelected() because SetSelected()
        // triggers sync repaint which paints tab texts in wrong positions
        // because we didn't position them yet in layout.
        LayoutTabs();
        SetSelected(idx);
        TabsCtrlUpdateAfterChangingTabsCount(this);
    }
    return idx;
}

void TabsCtrl::SetPageText(int idx, Str page) {
    TabInfo* tab = GetTab(idx);
    if (!tab) {
        return;
    }
    if (tab->pageText && page && str::Eq(tab->pageText, page)) {
        return;
    }
    str::ReplaceWithCopy(&tab->pageText, page);
    if (!equalWidth) {
        LayoutTabs();
    }
    ScheduleRepaint();
}

void TabsCtrl::SetTextAndTooltip(int idx, Str text, Str tooltip2) {
    TabInfo* tab = GetTab(idx);
    if (!tab) {
        return;
    }
    str::ReplaceWithCopy(&tab->text, text);
    str::ReplaceWithCopy(&tab->tooltip, tooltip2);
    LayoutTabs();
    // Immediate paint so F2 rename / path changes show without waiting for
    // hover or the next idle paint (tabs-in-titlebar caption especially).
    HwndRepaintNow(hwnd);
}

void TabsCtrl::SetTabDirty(int idx, bool dirty) {
    TabInfo* tab = GetTab(idx);
    if (tab && tab->isDirty != dirty) {
        tab->isDirty = dirty;
        LayoutTabs();
        // LayoutTabs only schedules a repaint; force it so the dirty (red dot)
        // indicator updates immediately (e.g. right after editing a form field)
        HwndRepaintNow(hwnd);
    }
}

// returns userData because it's not owned by TabsCtrl
UINT_PTR TabsCtrl::RemoveTab(int idx) {
    // GetTabIdx's "not found" is -1; a nested DDE CloseAllTabs / CloseWindow can
    // remove the tab before the outer CloseTab resumes. Do not index tabs[-1].
    if (idx < 0 || idx >= TabCount()) {
        if (idx < -1) {
            ReportIf(true);
        } else {
            logf("TabsCtrl::RemoveTab: out-of-range idx=%d (tabs=%d)\n", idx, TabCount());
        }
        return 0;
    }
    int selectedTab = selectedIdx;
    TabInfo* tab = tabs[idx];
    UINT_PTR userData = tab->userData;
    VecRemoveAt(tabs, idx);
    delete tab;
    RebuildTabCtrls();
    if (TabCount() > 0 && selectedTab >= 0) {
        if (idx < selectedTab) {
            selectedTab--;
        } else if (idx == selectedTab) {
            selectedTab = 0;
        }
        SetSelected(selectedTab);
    } else {
        selectedIdx = -1;
    }
    LayoutTabs();
    EnsureSelectedVisible(this);
    // the rebuilt tabs only show once painted; a close not from a tab's X (a
    // command, the context menu) has nothing else repaint the strip (#6469)
    if (TabCount() > 0) {
        ScheduleRepaint();
    }
    TabsCtrlUpdateAfterChangingTabsCount(this);
    return userData;
}

void TabsCtrl::SwapTabs(int idx1, int idx2) {
    TabInfo* tmp = tabs[idx1];
    tabs[idx1] = tabs[idx2];
    tabs[idx2] = tmp;
    RebuildTabCtrls();
}

// Note: the caller should take care of deleting userData
void TabsCtrl::RemoveAllTabs() {
    DeleteVecMembers(tabs);
    VecReset(tabs);
    selectedIdx = -1;
    RebuildTabCtrls();
    LayoutTabs();
    TabsCtrlUpdateAfterChangingTabsCount(this);
}

TabInfo* TabsCtrl::GetTab(int idx) {
    // This is the fail-safe accessor for tab indices that legitimately go out
    // of range: -1 ("no tab") and a stale index that can briefly occur during
    // teardown / DDE-triggered reload. Both are expected, so just bail to
    // nullptr (callers must null-check).
    if (idx < 0 || idx >= len(tabs)) {
        if (idx < -1) {
            // no sentinel ever produces an index below -1: treat as corruption
            ReportIf(true);
        } else if (idx != -1) {
            // idx >= tabs.Size() (idx >= 0): rare - a stale index during teardown
            // or a caller off-by-one. Log a breadcrumb so genuine caller bugs stay
            // diagnosable, without uploading a debug report. -1 ("no tab" sentinel)
            // is ubiquitous, so stay silent for it.
            logf("TabsCtrl::GetTab: out-of-range idx=%d (tabs=%d)\n", idx, len(tabs));
        }
        return nullptr;
    }
    return tabs[idx];
}

int TabsCtrl::GetSelected() {
    return selectedIdx;
}

int TabsCtrl::SetSelected(int idx) {
    int nTabs = TabCount();
    if (idx < 0 || idx >= nTabs) {
        logf("TabsCtrl::SetSelected(): idx: %d, TabsCount(): %d\n", idx, nTabs);
    }
    ReportIf(idx < 0 || idx >= nTabs);
    int prevSelectedIdx = selectedIdx;
    selectedIdx = idx;
    // Rebuilt tab controls may not have bounds yet.
    LayoutTabs();
    CenterSelectedTab(this);
    UpdateHover(tabHighlighted);
    HwndRepaintNow(hwnd);
    return prevSelectedIdx;
}

void TabsCtrl::SetHighlighted(int idx) {
    int oldSelectedIdx = selectedIdx;
    if (IsValidIdx(tabForceShowSelected)) {
        oldSelectedIdx = tabForceShowSelected;
    }
    int newSelectedIdx = selectedIdx;
    if (IsValidIdx(idx)) {
        newSelectedIdx = idx;
    }
    if (tabForceShowSelected == idx) {
        return;
    }
    tabForceShowSelected = idx;
    if (oldSelectedIdx == newSelectedIdx) {
        return;
    }
    UpdateHover(tabHighlighted);
    HwndRepaintNow(hwnd);
}
