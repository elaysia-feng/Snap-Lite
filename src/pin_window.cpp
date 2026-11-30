#include "pin_window.h"

#include "capture.h"
#include "ui_theme.h"

#include <commdlg.h>
#include <gdiplus.h>
#include <objidl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace snaplite {
namespace {
constexpr wchar_t kPinClass[] = L"SnapLitePinWindow";
constexpr wchar_t kPinMenuClass[] = L"SnapLitePinMenuWindow";

constexpr UINT WM_PIN_SET_OPACITY = WM_APP + 101;
constexpr UINT WM_PIN_COPY = WM_APP + 102;
constexpr UINT WM_PIN_SAVE_AS = WM_APP + 103;
constexpr UINT WM_PIN_CLOSE = WM_APP + 104;
constexpr UINT WM_PIN_MENU_CLOSED = WM_APP + 105;
constexpr UINT WM_PIN_CONTROL_ACTIVITY = WM_APP + 106;

constexpr int kMenuWidth = 244;
constexpr int kMenuHeight = 196;
constexpr int kOpacityControlWidth = 140;
constexpr int kOpacityControlHeight = 24;
constexpr BYTE kMinOpacity = 0;
constexpr UINT_PTR kPinHudTimerId = 1;
constexpr UINT_PTR kPinControlHideTimerId = 2;
constexpr SIZE_T kMaxClipboardPayloadBytes = 512ull * 1024ull * 1024ull;

DWORD gPendingClipboardSequence = 0;
// Intentionally monotonic: a dismissed pin stays dismissed for the lifetime
// of the app session to prevent re-pinning the same content from clipboard
// updates. See README.
DWORD gDismissedClipboardSequence = 0;
std::unordered_map<HWND, DWORD> gPinClipboardSequences;

struct PinMenuState {
    HWND owner{};
    BYTE opacity{255};
    bool dragging{};
    bool trackingMouse{};
    bool hasFocus{};
    int hoverRow{-1};
    int pressedRow{-1};
    bool opacityControl{};
};

constexpr RECT kOpacityTrack{10, 6, 94, 18};

void PaintOpacityControl(HWND hwnd, BYTE opacity) {
    PAINTSTRUCT ps{};
    HDC paintDc = BeginPaint(hwnd, &ps);
    if (!paintDc) {
        EndPaint(hwnd, &ps);
        return;
    }

    RECT client{};
    GetClientRect(hwnd, &client);
    const int width = std::max<int>(1, client.right - client.left);
    const int height = std::max<int>(1, client.bottom - client.top);
    HDC memDc = CreateCompatibleDC(paintDc);
    HBITMAP memBitmap = memDc ? CreateCompatibleBitmap(paintDc, width, height) : nullptr;
    const HGDIOBJ oldBitmap = (memDc && memBitmap) ? SelectObject(memDc, memBitmap) : nullptr;
    HDC dc = (memDc && memBitmap) ? memDc : paintDc;

    ui::FillSolid(dc, client, ui::kSurface);
    ui::FillRoundRect(dc, client, 12, ui::kCard, ui::kBorder);

    const int percent = MulDiv(opacity, 100, 255);
    const float trackLeft = static_cast<float>(kOpacityTrack.left);
    const float trackRight = static_cast<float>(kOpacityTrack.right);
    const float trackW = trackRight - trackLeft;
    const float cy = static_cast<float>(kOpacityTrack.top + kOpacityTrack.bottom) * 0.5f;
    const float knobX = trackLeft + (static_cast<float>(percent) / 100.0f) * trackW;

    {
        Gdiplus::Graphics graphics(dc);
        if (graphics.GetLastStatus() == Gdiplus::Ok) {
            graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            const auto toGdiColor = [](COLORREF c) {
                return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c));
            };
            const auto fillTrack = [&](float x, float w, COLORREF color) {
                const float h = 4.0f;
                const float y = cy - h * 0.5f;
                if (w <= h) {
                    Gdiplus::SolidBrush b(toGdiColor(color));
                    graphics.FillEllipse(&b, x, y, std::max(2.0f, w), h);
                    return;
                }
                Gdiplus::GraphicsPath path;
                path.AddArc(x, y, h, h, 90.0f, 180.0f);
                path.AddArc(x + w - h, y, h, h, 270.0f, 180.0f);
                path.CloseFigure();
                Gdiplus::SolidBrush b(toGdiColor(color));
                graphics.FillPath(&b, &path);
            };
            fillTrack(trackLeft, trackW, ui::kSliderTrack);
            if (knobX > trackLeft + 0.5f) {
                fillTrack(trackLeft, knobX - trackLeft, ui::kAccent);
            }
            Gdiplus::SolidBrush knobFill(toGdiColor(ui::kCard));
            Gdiplus::Pen knobRing(toGdiColor(ui::kAccentStrong), 1.8f);
            graphics.FillEllipse(&knobFill, knobX - 4.5f, cy - 4.5f, 9.0f, 9.0f);
            graphics.DrawEllipse(&knobRing, knobX - 4.5f, cy - 4.5f, 9.0f, 9.0f);
        }
    }

    const UINT dpi = GetDpiForWindow(hwnd);
    HFONT font = ui::MakeFont(dpi ? dpi : 96, 8, FW_SEMIBOLD);
    const HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
    wchar_t label[16]{};
    swprintf_s(label, L"%d%%", percent);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, percent == 0 ? ui::kAccentAction : ui::kTextSecondary);
    RECT labelRect{96, 0, kOpacityControlWidth - 6, kOpacityControlHeight};
    DrawTextW(dc, label, -1, &labelRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont) SelectObject(dc, oldFont);
    if (font) DeleteObject(font);

    if (dc == memDc) {
        BitBlt(paintDc, 0, 0, width, height, memDc, 0, 0, SRCCOPY);
    }
    if (oldBitmap) SelectObject(memDc, oldBitmap);
    if (memBitmap) DeleteObject(memBitmap);
    if (memDc) DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

RECT SliderRect() {
    return {20, 48, kMenuWidth - 20, 64};
}

RECT MenuRowRect(int row) {
    switch (row) {
    case 0: return {12, 82, kMenuWidth - 12, 112};
    case 1: return {12, 114, kMenuWidth - 12, 144};
    case 2: return {12, 154, kMenuWidth - 12, 184};
    default: return {};
    }
}

int HitMenuRow(POINT point) {
    for (int row = 0; row < 3; ++row) {
        RECT rect = MenuRowRect(row);
        if (PtInRect(&rect, point)) {
            return row;
        }
    }
    return -1;
}

BYTE OpacityFromX(int x) {
    const RECT slider = SliderRect();
    const int left = static_cast<int>(slider.left);
    const int right = static_cast<int>(slider.right);
    const int clamped = std::clamp(x, left, right);
    const double ratio = static_cast<double>(clamped - left) /
                         static_cast<double>(right - left);
    const int value = static_cast<int>(kMinOpacity + ratio * (255 - kMinOpacity));
    return static_cast<BYTE>(std::clamp(value, static_cast<int>(kMinOpacity), 255));
}

int SliderXFromOpacity(BYTE opacity) {
    const RECT slider = SliderRect();
    const double ratio = static_cast<double>(opacity - kMinOpacity) /
                         static_cast<double>(255 - kMinOpacity);
    return static_cast<int>(slider.left) +
           static_cast<int>(ratio * (slider.right - slider.left));
}

void UpdateMenuOpacity(PinMenuState* state, int x) {
    BYTE opacity{};
    if (state->opacityControl) {
        const int offset = std::clamp(x, static_cast<int>(kOpacityTrack.left),
                                       static_cast<int>(kOpacityTrack.right)) - kOpacityTrack.left;
        const int percent = MulDiv(offset, 100, kOpacityTrack.right - kOpacityTrack.left);
        opacity = static_cast<BYTE>(MulDiv(percent, 255, 100));
    } else {
        opacity = OpacityFromX(x);
    }
    if (state->owner && IsWindow(state->owner)) {
        SendMessageW(state->owner, WM_PIN_SET_OPACITY, opacity, 0);
    }
}

void PaintPinMenu(HWND hwnd, PinMenuState* state) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    if (!state) {
        EndPaint(hwnd, &ps);
        return;
    }

    RECT client{};
    GetClientRect(hwnd, &client);

    ui::FillRoundRect(dc, client, 18, ui::kSurface, ui::kBorder);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, ui::kText);

    HFONT font = CreateFontW(
        -15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);

    const int percent = static_cast<int>((static_cast<int>(state->opacity) * 100 + 127) / 255);
    wchar_t opacityText[64]{};
    swprintf_s(opacityText, L"透明度  %d%%", percent);
    RECT label{20, 14, kMenuWidth - 20, 40};
    DrawTextW(dc, opacityText, -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    const RECT slider = SliderRect();
    const int centerY = static_cast<int>((slider.top + slider.bottom) / 2);
    const int knobX = SliderXFromOpacity(state->opacity);

    HPEN basePen = CreatePen(PS_SOLID, 4, ui::kSliderTrack);
    HPEN activePen = CreatePen(PS_SOLID, 4, ui::kAccent);
    HGDIOBJ oldPen = SelectObject(dc, basePen);
    MoveToEx(dc, slider.left, centerY, nullptr);
    LineTo(dc, slider.right, centerY);
    SelectObject(dc, activePen);
    MoveToEx(dc, slider.left, centerY, nullptr);
    LineTo(dc, knobX, centerY);

    HBRUSH knobBrush = CreateSolidBrush(ui::kCard);
    HPEN knobPen = CreatePen(PS_SOLID, 2, ui::kAccentStrong);
    HGDIOBJ oldBrush = SelectObject(dc, knobBrush);
    HGDIOBJ oldKnobPen = SelectObject(dc, knobPen);
    Ellipse(dc, knobX - 7, centerY - 7, knobX + 7, centerY + 7);
    SelectObject(dc, oldKnobPen);
    SelectObject(dc, oldBrush);
    DeleteObject(knobPen);
    DeleteObject(knobBrush);
    SelectObject(dc, oldPen);
    DeleteObject(basePen);
    DeleteObject(activePen);

    const wchar_t* labels[3] = {L"复制贴图", L"另存为...", L"关闭贴图"};
    for (int row = 0; row < 3; ++row) {
        RECT rect = MenuRowRect(row);
        const bool danger = row == 2;
        const bool pressed = state->pressedRow == row;
        const bool hovered = state->hoverRow == row;
        COLORREF fill = ui::kCard;
        COLORREF border = ui::kBorder;
        if (pressed) {
            fill = danger ? ui::Blend(ui::kDangerHover, ui::kPressed) : ui::kPressed;
            border = danger ? ui::kDanger : ui::kAccentStrong;
        } else if (hovered) {
            fill = danger ? ui::kDangerHover : ui::kHover;
            border = danger ? ui::kDanger : ui::kAccent;
        }
        ui::FillRoundRect(dc, rect, 10, fill, border);

        SetTextColor(dc, danger ? ui::kDanger : ui::kText);
        RECT textRect = rect;
        textRect.left += 10;
        DrawTextW(dc, labels[row], -1, &textRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    HPEN separator = CreatePen(PS_SOLID, 1, ui::kBorder);
    oldPen = SelectObject(dc, separator);
    MoveToEx(dc, 16, 149, nullptr);
    LineTo(dc, kMenuWidth - 16, 149);
    SelectObject(dc, oldPen);
    DeleteObject(separator);

    if (state->hasFocus) {
        HPEN focusPen = CreatePen(PS_SOLID, 1, ui::kAccentStrong);
        HGDIOBJ previousPen = SelectObject(dc, focusPen);
        HGDIOBJ previousBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, 2, 2, client.right - 2, client.bottom - 2, 16, 16);
        SelectObject(dc, previousBrush);
        SelectObject(dc, previousPen);
        DeleteObject(focusPen);
    }

    SelectObject(dc, oldFont);
    DeleteObject(font);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK PinMenuWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<PinMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = new PinMenuState(*static_cast<const PinMenuState*>(create->lpCreateParams));
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }

    switch (message) {
    case WM_CREATE: {
        if (state && state->opacityControl) {
            ui::SetRoundedWindowRegion(hwnd, 12);
            return 0;
        }
        HRGN region = CreateRoundRectRgn(0, 0, kMenuWidth + 1, kMenuHeight + 1, 18, 18);
        if (region && SetWindowRgn(hwnd, region, TRUE) == 0) {
            DeleteObject(region);
        }
        return 0;
    }
    case WM_PAINT:
        if (state && state->opacityControl) {
            PaintOpacityControl(hwnd, state->opacity);
        } else {
            PaintPinMenu(hwnd, state);
        }
        return 0;
    case WM_MOUSEWHEEL:
    case WM_RBUTTONUP:
        if (state && state->opacityControl) {
            return SendMessageW(state->owner, message, wParam, lParam);
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        if (state) {
            state->hasFocus = message == WM_SETFOCUS;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEMOVE: {
        if (!state) {
            return 0;
        }
        if (!state->trackingMouse) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            state->trackingMouse = TrackMouseEvent(&track) != FALSE;
            if (state->opacityControl && state->owner && IsWindow(state->owner)) {
                PostMessageW(state->owner, WM_PIN_CONTROL_ACTIVITY, 1, 0);
            }
        }
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (state->dragging) {
            UpdateMenuOpacity(state, point.x);
            return 0;
        }
        const int hover = state->opacityControl ? -1 : HitMenuRow(point);
        if (hover != state->hoverRow) {
            state->hoverRow = hover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        if (state) {
            state->trackingMouse = false;
            if (state->opacityControl && !state->dragging &&
                state->owner && IsWindow(state->owner)) {
                PostMessageW(state->owner, WM_PIN_CONTROL_ACTIVITY, 0, 0);
            }
            if (!state->dragging && state->hoverRow != -1) {
                state->hoverRow = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_SETCURSOR:
        if (state && state->opacityControl) {
            POINT cursor{};
            GetCursorPos(&cursor);
            ScreenToClient(hwnd, &cursor);
            RECT slider = kOpacityTrack;
            InflateRect(&slider, 8, 4);
            if (PtInRect(&slider, cursor)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    case WM_LBUTTONDOWN: {
        if (!state) {
            return 0;
        }
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        RECT slider = state->opacityControl ? kOpacityTrack : SliderRect();
        InflateRect(&slider, state->opacityControl ? 8 : 0, state->opacityControl ? 4 : 8);
        if (PtInRect(&slider, point)) {
            state->dragging = true;
            SetCapture(hwnd);
            UpdateMenuOpacity(state, point.x);
            return 0;
        }
        if (state->opacityControl) {
            return SendMessageW(state->owner, WM_LBUTTONDOWN, wParam, lParam);
        }

        const int row = HitMenuRow(point);
        if (row >= 0 && state->owner && IsWindow(state->owner)) {
            state->pressedRow = row;
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
            const UINT command = row == 0 ? WM_PIN_COPY : (row == 1 ? WM_PIN_SAVE_AS : WM_PIN_CLOSE);
            PostMessageW(state->owner, command, 0, 0);
            DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (state && state->dragging) {
            state->dragging = false;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (state->opacityControl && state->owner && IsWindow(state->owner)) {
                PostMessageW(state->owner, WM_PIN_CONTROL_ACTIVITY, 0, 0);
            }
        }
        return 0;
    case WM_CAPTURECHANGED:
        if (state) {
            const bool wasDragging = state->dragging;
            state->dragging = false;
            if (wasDragging && state->opacityControl && state->owner && IsWindow(state->owner)) {
                PostMessageW(state->owner, WM_PIN_CONTROL_ACTIVITY, 0, 0);
            }
        }
        return 0;
    case WM_KEYDOWN:
        if (state && state->opacityControl) {
            return SendMessageW(state->owner, message, wParam, lParam);
        }
        if (wParam == VK_ESCAPE) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && state && !state->dragging && !state->opacityControl) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_NCDESTROY:
        if (state) {
            if (!state->opacityControl && state->owner && IsWindow(state->owner)) {
                PostMessageW(state->owner, WM_PIN_MENU_CLOSED, reinterpret_cast<WPARAM>(hwnd), 0);
            }
            delete state;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return 0;
    default:
        break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

HWND CreatePinMenu(HWND owner, BYTE opacity, POINT cursor, bool opacityControl = false) {
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(monitor, &monitorInfo);

    int x = cursor.x;
    int y = cursor.y;
    if (!opacityControl && x + kMenuWidth > monitorInfo.rcWork.right) {
        x = static_cast<int>(monitorInfo.rcWork.right) - kMenuWidth;
    }
    if (!opacityControl && y + kMenuHeight > monitorInfo.rcWork.bottom) {
        y = static_cast<int>(monitorInfo.rcWork.bottom) - kMenuHeight;
    }
    x = std::max(x, static_cast<int>(monitorInfo.rcWork.left));
    y = std::max(y, static_cast<int>(monitorInfo.rcWork.top));

    PinMenuState state{};
    state.owner = owner;
    state.opacity = opacity;
    state.opacityControl = opacityControl;

    const HINSTANCE hInst =
        reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(owner, GWLP_HINSTANCE));

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kPinMenuClass,
        L"Snap-Lite Pin Menu",
        WS_POPUP,
        x,
        y,
        opacityControl ? kOpacityControlWidth : kMenuWidth,
        opacityControl ? kOpacityControlHeight : kMenuHeight,
        owner,
        nullptr,
        hInst,
        &state);

    if (hwnd && !opacityControl) {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
    }
    return hwnd;
}

HBITMAP BitmapFromPngClipboard() {
    const UINT pngFormat = RegisterClipboardFormatW(L"PNG");
    if (pngFormat == 0) {
        return nullptr;
    }

    HGLOBAL source = static_cast<HGLOBAL>(GetClipboardData(pngFormat));
    if (!source) {
        return nullptr;
    }

    const SIZE_T size = GlobalSize(source);
    if (size < 8 || size > kMaxClipboardPayloadBytes) {
        return nullptr;
    }

    const auto* sourceBytes = static_cast<const BYTE*>(GlobalLock(source));
    if (!sourceBytes) {
        return nullptr;
    }

    static constexpr BYTE kPngSignature[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    };
    if (std::memcmp(sourceBytes, kPngSignature, sizeof(kPngSignature)) != 0) {
        GlobalUnlock(source);
        return nullptr;
    }

    HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!copy) {
        GlobalUnlock(source);
        return nullptr;
    }

    void* targetBytes = GlobalLock(copy);
    if (!targetBytes) {
        GlobalFree(copy);
        GlobalUnlock(source);
        return nullptr;
    }

    std::memcpy(targetBytes, sourceBytes, size);
    GlobalUnlock(copy);
    GlobalUnlock(source);

    IStream* stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(copy, TRUE, &stream)) || !stream) {
        GlobalFree(copy);
        return nullptr;
    }

    HBITMAP bitmap = nullptr;
    {
        Gdiplus::Bitmap image(stream);
        if (image.GetLastStatus() == Gdiplus::Ok) {
            image.GetHBITMAP(Gdiplus::Color(255, 255, 255, 255), &bitmap);
        }
    }
    stream->Release();
    return bitmap;
}

HBITMAP BitmapFromDibClipboard(UINT format) {
    HGLOBAL memory = static_cast<HGLOBAL>(GetClipboardData(format));
    if (!memory) {
        return nullptr;
    }

    const SIZE_T totalBytes = GlobalSize(memory);
    if (totalBytes == 0 || totalBytes > kMaxClipboardPayloadBytes) {
        return nullptr;
    }
    const auto* base = static_cast<const BYTE*>(GlobalLock(memory));
    if (!base || totalBytes < sizeof(BITMAPINFOHEADER)) {
        if (base) GlobalUnlock(memory);
        return nullptr;
    }

    const auto* header = reinterpret_cast<const BITMAPINFOHEADER*>(base);
    if (header->biSize < sizeof(BITMAPINFOHEADER) ||
        static_cast<SIZE_T>(header->biSize) > totalBytes ||
        header->biPlanes != 1 ||
        header->biWidth <= 0 ||
        header->biHeight == 0 ||
        header->biHeight == std::numeric_limits<LONG>::min()) {
        GlobalUnlock(memory);
        return nullptr;
    }

    const WORD bitCount = header->biBitCount;
    const bool supportedBitCount =
        bitCount == 1 || bitCount == 4 || bitCount == 8 ||
        bitCount == 16 || bitCount == 24 || bitCount == 32;
    const bool supportedCompression =
        header->biCompression == BI_RGB || header->biCompression == BI_BITFIELDS
#ifdef BI_ALPHABITFIELDS
        || header->biCompression == BI_ALPHABITFIELDS
#endif
        ;
    if (!supportedBitCount || !supportedCompression) {
        GlobalUnlock(memory);
        return nullptr;
    }

    const std::uint64_t width64 = static_cast<std::uint64_t>(header->biWidth);
    const std::uint64_t height64 = static_cast<std::uint64_t>(
        header->biHeight < 0 ? -static_cast<std::int64_t>(header->biHeight)
                             : static_cast<std::int64_t>(header->biHeight));
    constexpr std::uint64_t kMaxClipboardDimension = 32768;
    if (width64 == 0 || height64 == 0 ||
        width64 > kMaxClipboardDimension || height64 > kMaxClipboardDimension) {
        GlobalUnlock(memory);
        return nullptr;
    }

    SIZE_T pixelOffset = header->biSize;
    const auto appendBytes = [&](SIZE_T bytes) {
        if (bytes > totalBytes - pixelOffset) {
            return false;
        }
        pixelOffset += bytes;
        return true;
    };
    if (header->biSize == sizeof(BITMAPINFOHEADER)) {
        if (header->biCompression == BI_BITFIELDS) {
            if (!appendBytes(3 * sizeof(DWORD))) {
                GlobalUnlock(memory);
                return nullptr;
            }
        }
#ifdef BI_ALPHABITFIELDS
        else if (header->biCompression == BI_ALPHABITFIELDS) {
            if (!appendBytes(4 * sizeof(DWORD))) {
                GlobalUnlock(memory);
                return nullptr;
            }
        }
#endif
    }

    if (header->biBitCount <= 8) {
        const DWORD colorCount = header->biClrUsed != 0
            ? header->biClrUsed
            : (1u << header->biBitCount);
        const SIZE_T colorBytes = static_cast<SIZE_T>(colorCount) * sizeof(RGBQUAD);
        if (!appendBytes(colorBytes)) {
            GlobalUnlock(memory);
            return nullptr;
        }
    }

    if (pixelOffset >= totalBytes) {
        GlobalUnlock(memory);
        return nullptr;
    }

    // For uncompressed/bitfield DIBs, every scanline is DWORD aligned. Validate
    // that the advertised dimensions actually fit inside the clipboard block
    // before StretchDIBits sees the foreign buffer.
    const std::uint64_t bitsPerRow = width64 * bitCount;
    const std::uint64_t stride64 = ((bitsPerRow + 31u) / 32u) * 4u;
    if (stride64 == 0 || stride64 > totalBytes - pixelOffset ||
        height64 > (totalBytes - pixelOffset) / stride64) {
        GlobalUnlock(memory);
        return nullptr;
    }

    const int width = static_cast<int>(width64);
    const int height = static_cast<int>(height64);

    const void* pixels = base + pixelOffset;
    const auto* info = reinterpret_cast<const BITMAPINFO*>(base);

    HDC screenDc = GetDC(nullptr);
    HDC memoryDc = screenDc ? CreateCompatibleDC(screenDc) : nullptr;
    HBITMAP bitmap = screenDc ? CreateCompatibleBitmap(screenDc, width, height) : nullptr;

    bool ok = false;
    if (memoryDc && bitmap) {
        const HGDIOBJ old = SelectObject(memoryDc, bitmap);
        const int result = StretchDIBits(
            memoryDc,
            0,
            0,
            width,
            height,
            0,
            0,
            width,
            height,
            pixels,
            info,
            DIB_RGB_COLORS,
            SRCCOPY);
        SelectObject(memoryDc, old);
        ok = result != static_cast<int>(GDI_ERROR) && result != 0;
    }

    if (memoryDc) DeleteDC(memoryDc);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    GlobalUnlock(memory);

    if (!ok) {
        if (bitmap) DeleteObject(bitmap);
        return nullptr;
    }
    return bitmap;
}

HBITMAP BitmapFromFileDropClipboard() {
    HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (!drop) {
        return nullptr;
    }

    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    if (count == 0) {
        return nullptr;
    }

    const UINT length = DragQueryFileW(drop, 0, nullptr, 0);
    if (length == 0) {
        return nullptr;
    }

    std::vector<wchar_t> path(length + 1, L'\0');
    if (DragQueryFileW(drop, 0, path.data(), static_cast<UINT>(path.size())) == 0) {
        return nullptr;
    }

    const std::filesystem::path file(path.data());
    std::error_code error;
    if (!std::filesystem::is_regular_file(file, error) || error) {
        return nullptr;
    }

    Gdiplus::Bitmap image(file.c_str());
    if (image.GetLastStatus() != Gdiplus::Ok) {
        return nullptr;
    }

    HBITMAP bitmap = nullptr;
    image.GetHBITMAP(Gdiplus::Color(255, 255, 255, 255), &bitmap);
    return bitmap;
}

HBITMAP BitmapFromClipboard() {
    HBITMAP bitmap = nullptr;

    if (HBITMAP source = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP))) {
        bitmap = CloneBitmap(source);
    }
    if (!bitmap) {
        bitmap = BitmapFromPngClipboard();
    }
    if (!bitmap && IsClipboardFormatAvailable(CF_DIBV5)) {
        bitmap = BitmapFromDibClipboard(CF_DIBV5);
    }
    if (!bitmap && IsClipboardFormatAvailable(CF_DIB)) {
        bitmap = BitmapFromDibClipboard(CF_DIB);
    }
    if (!bitmap && IsClipboardFormatAvailable(CF_HDROP)) {
        bitmap = BitmapFromFileDropClipboard();
    }

    return bitmap;
}

}  // namespace

PinWindow::PinWindow(HINSTANCE instance, HBITMAP bitmap)
    : instance_(instance), bitmap_(bitmap) {
    BITMAP info{};
    if (bitmap_) {
        GetObjectW(bitmap_, sizeof(info), &info);
        bitmapWidth_ = info.bmWidth;
        bitmapHeight_ = info.bmHeight;
    }
}

PinWindow::~PinWindow() {
    if (contextMenu_ && IsWindow(contextMenu_)) {
        DestroyWindow(contextMenu_);
        contextMenu_ = nullptr;
    }
    if (scaledBitmap_) {
        DeleteObject(scaledBitmap_);
        scaledBitmap_ = nullptr;
    }
    if (bitmap_) {
        DeleteObject(bitmap_);
        bitmap_ = nullptr;
    }
}

bool PinWindow::Register(HINSTANCE instance) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kPinClass;
    wc.style = CS_DBLCLKS | CS_DROPSHADOW;
    const bool pinRegistered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;

    WNDCLASSEXW menuClass{};
    menuClass.cbSize = sizeof(menuClass);
    menuClass.lpfnWndProc = PinMenuWindowProc;
    menuClass.hInstance = instance;
    menuClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    menuClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    menuClass.lpszClassName = kPinMenuClass;
    const bool menuRegistered =
        RegisterClassExW(&menuClass) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;

    return pinRegistered && menuRegistered;
}

bool PinWindow::Create(HINSTANCE instance, HBITMAP bitmap) {
    if (!bitmap) {
        return false;
    }

    auto* self = new PinWindow(instance, bitmap);
    if (self->bitmapWidth_ <= 0 || self->bitmapHeight_ <= 0) {
        delete self;
        return false;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(monitor, &monitorInfo);
    const int workWidth = std::max(1L, monitorInfo.rcWork.right - monitorInfo.rcWork.left);
    const int workHeight = std::max(1L, monitorInfo.rcWork.bottom - monitorInfo.rcWork.top);
    const int maxWidth = static_cast<int>(workWidth * 0.65);
    const int maxHeight = static_cast<int>(workHeight * 0.65);
    self->zoom_ = std::min({1.0,
        static_cast<double>(maxWidth) / self->bitmapWidth_,
        static_cast<double>(maxHeight) / self->bitmapHeight_});

    const int width = std::max(1, static_cast<int>(self->bitmapWidth_ * self->zoom_));
    const int height = std::max(1, static_cast<int>(self->bitmapHeight_ * self->zoom_));
    int x = cursor.x + 16;
    int y = cursor.y + 16;
    x = std::clamp(x, static_cast<int>(monitorInfo.rcWork.left),
                   std::max(static_cast<int>(monitorInfo.rcWork.left), static_cast<int>(monitorInfo.rcWork.right) - width));
    y = std::clamp(y, static_cast<int>(monitorInfo.rcWork.top),
                   std::max(static_cast<int>(monitorInfo.rcWork.top), static_cast<int>(monitorInfo.rcWork.bottom) - height));

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        kPinClass,
        L"Snap-Lite Pin",
        WS_POPUP,
        x,
        y,
        width,
        height,
        nullptr,
        nullptr,
        instance,
        self);

    if (!hwnd) {
        delete self;
        return false;
    }

    self->hwnd_ = hwnd;
    if (gPendingClipboardSequence != 0) {
        gPinClipboardSequences[hwnd] = gPendingClipboardSequence;
    }
    SetLayeredWindowAttributes(hwnd, 0, self->opacity_, LWA_ALPHA);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    self->opacityControl_ = CreatePinMenu(hwnd, self->opacity_, {x, y}, true);
    if (self->opacityControl_) {
        self->PositionOpacityControl();
    }
    UpdateWindow(hwnd);
    return true;
}

PinClipboardResult PinWindow::CreateFromClipboard(HINSTANCE instance) {
    const DWORD clipboardSequence = GetClipboardSequenceNumber();
    if (clipboardSequence != 0 && clipboardSequence == gDismissedClipboardSequence) {
        // 同一份剪贴板内容刚被贴过并关闭过，本次调用被有意忽略。
        return PinClipboardResult::Dismissed;
    }

    // 统一走 capture.h 里的重试入口：剪贴板被别的进程短暂占用是常态，
    // 一次失败就返回会让用户看到"按了贴图没反应"。
    if (!OpenClipboardWithRetry(nullptr)) {
        return PinClipboardResult::ClipboardBusy;
    }

    HBITMAP bitmap = BitmapFromClipboard();
    CloseClipboard();

    if (!bitmap) {
        return PinClipboardResult::NoImage;
    }

    gPendingClipboardSequence = clipboardSequence;
    const bool created = Create(instance, bitmap);
    gPendingClipboardSequence = 0;
    return created ? PinClipboardResult::Ok : PinClipboardResult::Failed;
}

void PinWindow::RebuildScaledBitmap(int width, int height) {
    if (scaledBitmap_) {
        DeleteObject(scaledBitmap_);
        scaledBitmap_ = nullptr;
    }
    scaledWidth_ = 0;
    scaledHeight_ = 0;
    if (width <= 0 || height <= 0 || !bitmap_) return;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP scaled = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!scaled || !bits) {
        if (scaled) DeleteObject(scaled);
        return;
    }

    HDC target = CreateCompatibleDC(nullptr);
    HDC source = CreateCompatibleDC(nullptr);
    if (!target || !source) {
        if (target) DeleteDC(target);
        if (source) DeleteDC(source);
        DeleteObject(scaled);
        return;
    }

    const HGDIOBJ oldTarget = SelectObject(target, scaled);
    const HGDIOBJ oldSource = SelectObject(source, bitmap_);
    // 放大后要看到原始像素，所以用最近邻而不是 HALFTONE 平滑：
    // 截图工具的用途是看清细节，HALFTONE 会把像素平均掉，而且慢得多。
    // 拉伸模式要设在参与拉伸的两个 DC 上，原来只设了目标 DC，实际没生效。
    SetStretchBltMode(source, COLORONCOLOR);
    SetStretchBltMode(target, COLORONCOLOR);
    StretchBlt(
        target,
        0,
        0,
        width,
        height,
        source,
        0,
        0,
        bitmapWidth_,
        bitmapHeight_,
        SRCCOPY);
    SelectObject(source, oldSource);
    SelectObject(target, oldTarget);
    DeleteDC(source);
    DeleteDC(target);

    scaledBitmap_ = scaled;
    scaledWidth_ = width;
    scaledHeight_ = height;
}

void PinWindow::ResizeForZoom() {
    RECT current{};
    GetWindowRect(hwnd_, &current);
    const POINT center{
        static_cast<LONG>((current.left + current.right) / 2),
        static_cast<LONG>((current.top + current.bottom) / 2)};

    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    const HMONITOR monitor = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(monitor, &monitorInfo);
    const int workWidth = std::max(1L, monitorInfo.rcWork.right - monitorInfo.rcWork.left);
    const int workHeight = std::max(1L, monitorInfo.rcWork.bottom - monitorInfo.rcWork.top);

    // Clamp the zoom itself, not width and height independently, so very wide
    // or very tall images never get distorted.
    const double monitorMaxZoom = std::min(
        static_cast<double>(workWidth) / bitmapWidth_,
        static_cast<double>(workHeight) / bitmapHeight_);
    const double hardMaxZoom = std::min(
        4096.0 / bitmapWidth_,
        4096.0 / bitmapHeight_);
    const double maxZoom = std::max(0.01, std::min(8.0, std::min(monitorMaxZoom, hardMaxZoom)));
    zoom_ = std::clamp(zoom_, 0.01, maxZoom);

    const int width = std::max(1, static_cast<int>(bitmapWidth_ * zoom_));
    const int height = std::max(1, static_cast<int>(bitmapHeight_ * zoom_));
    int x = center.x - width / 2;
    int y = center.y - height / 2;
    x = std::clamp(x, static_cast<int>(monitorInfo.rcWork.left),
                   std::max(static_cast<int>(monitorInfo.rcWork.left), static_cast<int>(monitorInfo.rcWork.right) - width));
    y = std::clamp(y, static_cast<int>(monitorInfo.rcWork.top),
                   std::max(static_cast<int>(monitorInfo.rcWork.top), static_cast<int>(monitorInfo.rcWork.bottom) - height));

    SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void PinWindow::AdjustZoom(int wheelDelta) {
    if (wheelDelta == 0) return;
    zoom_ *= wheelDelta > 0 ? 1.1 : (1.0 / 1.1);
    ResizeForZoom();
    wchar_t buf[32]{};
    swprintf_s(buf, L"缩放 %d%%", static_cast<int>(zoom_ * 100.0 + 0.5));
    hudText_ = buf;
    hudExpireTick_ = GetTickCount64() + 900ull;
    if (hwnd_) {
        SetTimer(hwnd_, kPinHudTimerId, 900, nullptr);
    }
}

void PinWindow::SetOpacity(BYTE opacity) {
    opacity_ = opacity;
    SetLayeredWindowAttributes(hwnd_, 0, opacity_, LWA_ALPHA);
    for (HWND control : {opacityControl_, contextMenu_}) {
        if (control) {
            auto* state = reinterpret_cast<PinMenuState*>(GetWindowLongPtrW(control, GWLP_USERDATA));
            if (state) {
                state->opacity = opacity_;
                InvalidateRect(control, nullptr, FALSE);
            }
        }
    }
    if (opacity_ == 0) {
        ShowOpacityControl();
    }
}

void PinWindow::PositionOpacityControl() {
    if (!opacityControl_ || !hwnd_) return;

    RECT bounds{};
    GetWindowRect(hwnd_, &bounds);
    int x = bounds.left + (bounds.right - bounds.left - kOpacityControlWidth) / 2;
    int y = bounds.bottom + 6;
    MONITORINFO info{sizeof(info)};
    if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &info)) {
        if (y + kOpacityControlHeight > info.rcWork.bottom) {
            y = bounds.top - kOpacityControlHeight - 6;
        }
        if (y < info.rcWork.top) {
            x = bounds.right - kOpacityControlWidth - 8;
            y = bounds.bottom - kOpacityControlHeight - 8;
        }
        x = std::clamp(x, static_cast<int>(info.rcWork.left),
                       static_cast<int>(std::max<LONG>(info.rcWork.left, info.rcWork.right - kOpacityControlWidth)));
        y = std::clamp(y, static_cast<int>(info.rcWork.top),
                       static_cast<int>(std::max<LONG>(info.rcWork.top, info.rcWork.bottom - kOpacityControlHeight)));
    }
    SetWindowPos(opacityControl_, HWND_TOPMOST, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
}

void PinWindow::ShowOpacityControl() {
    if (!opacityControl_ || !hwnd_) return;
    KillTimer(hwnd_, kPinControlHideTimerId);
    PositionOpacityControl();
    if ((!contextMenu_ || !IsWindowVisible(contextMenu_)) && !IsWindowVisible(opacityControl_)) {
        ShowWindow(opacityControl_, SW_SHOWNOACTIVATE);
    }
}

void PinWindow::ScheduleHideOpacityControl() {
    if (!hwnd_ || opacity_ == 0) return;
    SetTimer(hwnd_, kPinControlHideTimerId, 280, nullptr);
}

void PinWindow::HideOpacityControlIfIdle() {
    if (!hwnd_ || !opacityControl_ || opacity_ == 0) return;
    const auto* ctrlState = reinterpret_cast<const PinMenuState*>(GetWindowLongPtrW(opacityControl_, GWLP_USERDATA));
    if (ctrlState && ctrlState->dragging) return;

    POINT cursor{};
    GetCursorPos(&cursor);
    RECT pinRect{};
    GetWindowRect(hwnd_, &pinRect);
    if (PtInRect(&pinRect, cursor)) return;

    RECT ctrlRect{};
    GetWindowRect(opacityControl_, &ctrlRect);
    InflateRect(&ctrlRect, 4, 8);
    if (PtInRect(&ctrlRect, cursor)) return;

    if (IsWindowVisible(opacityControl_)) {
        ShowWindow(opacityControl_, SW_HIDE);
    }
}

void PinWindow::ShowContextMenu() {
    if (opacity_ > 0 && opacityControl_ && IsWindowVisible(opacityControl_)) {
        ShowWindow(opacityControl_, SW_HIDE);
    }
    if (contextMenu_ && IsWindow(contextMenu_)) {
        DestroyWindow(contextMenu_);
        contextMenu_ = nullptr;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    contextMenu_ = CreatePinMenu(hwnd_, opacity_, cursor);
}

void PinWindow::CopyPin() {
    if (!CopyBitmapToClipboard(hwnd_, bitmap_)) {
        MessageBoxW(hwnd_, L"复制贴图失败。", L"Snap-Lite", MB_OK | MB_ICONERROR);
    }
}

void PinWindow::SavePinAs() {
    SYSTEMTIME time{};
    GetLocalTime(&time);

    wchar_t fileName[128]{};
    swprintf_s(
        fileName,
        L"SnapLite-pin-%04d%02d%02d-%02d%02d%02d.png",
        time.wYear,
        time.wMonth,
        time.wDay,
        time.wHour,
        time.wMinute,
        time.wSecond);

    std::vector<wchar_t> pathBuffer(32768, L'\0');
    wcsncpy_s(pathBuffer.data(), pathBuffer.size(), fileName, _TRUNCATE);

    static constexpr wchar_t filter[] =
        L"PNG 图片 (*.png)\0*.png\0所有文件 (*.*)\0*.*\0\0";

    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd_;
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = pathBuffer.data();
    dialog.nMaxFile = static_cast<DWORD>(pathBuffer.size());
    dialog.lpstrDefExt = L"png";
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR
#if defined(OFN_ALLOW_LONG_PATHS)
                   | OFN_ALLOW_LONG_PATHS
#endif
        ;

    if (!GetSaveFileNameW(&dialog)) {
        return;
    }

    if (!SaveBitmapPng(bitmap_, std::filesystem::path(pathBuffer.data()))) {
        MessageBoxW(hwnd_, L"保存贴图失败。", L"Snap-Lite", MB_OK | MB_ICONERROR);
    }
}

LRESULT PinWindow::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd_, &ps);
        RECT client{};
        GetClientRect(hwnd_, &client);
        const int width = client.right;
        const int height = client.bottom;

        // 尺寸没变时直接复用上次的缩放结果；否则重新拉伸整幅原图。
        if (width > 0 && height > 0) {
            if (!scaledBitmap_ || scaledWidth_ != width || scaledHeight_ != height) {
                RebuildScaledBitmap(width, height);
            }
            if (scaledBitmap_) {
                HDC memory = CreateCompatibleDC(dc);
                if (memory) {
                    const HGDIOBJ old = SelectObject(memory, scaledBitmap_);
                    BitBlt(dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
                    SelectObject(memory, old);
                    DeleteDC(memory);
                }
            }
            if (width >= 2 && height >= 2) {
                HPEN borderPen = CreatePen(PS_SOLID, 1, ui::kAccentStrong);
                if (borderPen) {
                    const HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
                    const HGDIOBJ oldPen = SelectObject(dc, borderPen);
                    Rectangle(dc, 0, 0, width, height);
                    SelectObject(dc, oldPen);
                    SelectObject(dc, oldBrush);
                    DeleteObject(borderPen);
                }
            }
            if (!hudText_.empty() && GetTickCount64() < hudExpireTick_ && width >= 64 && height >= 38) {
                const UINT dpi = hwnd_ ? GetDpiForWindow(hwnd_) : 96;
                const UINT safeDpi = dpi ? dpi : 96;
                HFONT hudFont = ui::MakeFont(safeDpi, 9, FW_SEMIBOLD);
                if (hudFont) {
                    const HGDIOBJ oldHudFont = SelectObject(dc, hudFont);
                    SIZE sz{};
                    GetTextExtentPoint32W(dc, hudText_.c_str(), static_cast<int>(hudText_.size()), &sz);
                    const int margin = MulDiv(10, static_cast<int>(safeDpi), 96);
                    const int padX = MulDiv(10, static_cast<int>(safeDpi), 96);
                    const int pillH = std::min(height - margin * 2, MulDiv(24, static_cast<int>(safeDpi), 96));
                    const int pillW = std::min(width - margin * 2, static_cast<int>(sz.cx) + padX * 2);
                    if (pillW >= 36 && pillH >= 18) {
                        const RECT hudRect{margin, margin, margin + pillW, margin + pillH};
                        {
                            Gdiplus::Graphics graphics(dc);
                            graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                            const float r = static_cast<float>(pillH) * 0.45f;
                            const float d = r * 2.0f;
                            const Gdiplus::RectF box(
                                static_cast<float>(hudRect.left),
                                static_cast<float>(hudRect.top),
                                static_cast<float>(pillW),
                                static_cast<float>(pillH));
                            Gdiplus::GraphicsPath path;
                            path.AddArc(box.X, box.Y, d, d, 180.0f, 90.0f);
                            path.AddArc(box.GetRight() - d, box.Y, d, d, 270.0f, 90.0f);
                            path.AddArc(box.GetRight() - d, box.GetBottom() - d, d, d, 0.0f, 90.0f);
                            path.AddArc(box.X, box.GetBottom() - d, d, d, 90.0f, 90.0f);
                            path.CloseFigure();
                            Gdiplus::SolidBrush pillFill(Gdiplus::Color(214, 24, 28, 34));
                            graphics.FillPath(&pillFill, &path);
                            Gdiplus::Pen pillBorder(Gdiplus::Color(80, 255, 255, 255), 1.0f);
                            graphics.DrawPath(&pillBorder, &path);
                        }
                        SelectObject(dc, hudFont);
                        SetBkMode(dc, TRANSPARENT);
                        SetTextColor(dc, RGB(246, 248, 252));
                        DrawTextW(dc, hudText_.c_str(), -1, const_cast<RECT*>(&hudRect),
                                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                    SelectObject(dc, oldHudFont);
                    DeleteObject(hudFont);
                }
            }
        }
        EndPaint(hwnd_, &ps);
        return 0;
    }

    case WM_TIMER:
        if (wParam == kPinHudTimerId) {
            KillTimer(hwnd_, kPinHudTimerId);
            hudExpireTick_ = 0;
            hudText_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (wParam == kPinControlHideTimerId) {
            KillTimer(hwnd_, kPinControlHideTimerId);
            HideOpacityControlIfIdle();
            return 0;
        }
        break;

    case WM_MOUSEMOVE:
        if (!trackingMouse_) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
            trackingMouse_ = TrackMouseEvent(&track) != FALSE;
        }
        ShowOpacityControl();
        return 0;

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        ScheduleHideOpacityControl();
        return 0;

    case WM_PIN_CONTROL_ACTIVITY:
        if (wParam) {
            KillTimer(hwnd_, kPinControlHideTimerId);
        } else {
            ScheduleHideOpacityControl();
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            DestroyWindow(hwnd_);
            return 0;
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) && wParam == 'C') {
            CopyPin();
            return 0;
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) && wParam == 'S') {
            SavePinAs();
            return 0;
        }
        break;

    case WM_MOUSEWHEEL:
        AdjustZoom(GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;

    case WM_WINDOWPOSCHANGED:
        PositionOpacityControl();
        break;

    case WM_LBUTTONDOWN:
        if (contextMenu_ && IsWindow(contextMenu_)) {
            DestroyWindow(contextMenu_);
            contextMenu_ = nullptr;
        }
        ReleaseCapture();
        SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;

    case WM_LBUTTONDBLCLK:
        DestroyWindow(hwnd_);
        return 0;

    case WM_RBUTTONUP:
        ShowContextMenu();
        return 0;

    case WM_PIN_SET_OPACITY:
        SetOpacity(static_cast<BYTE>(std::clamp(static_cast<int>(wParam), 0, 255)));
        return 0;

    case WM_PIN_COPY:
        CopyPin();
        return 0;

    case WM_PIN_SAVE_AS:
        SavePinAs();
        return 0;

    case WM_PIN_CLOSE:
        DestroyWindow(hwnd_);
        return 0;

    case WM_PIN_MENU_CLOSED:
        // 菜单关闭消息是异步投递的，只清理仍指向当前菜单的句柄，避免快速
        // 重开菜单时误清理新句柄并跳过对应的清理流程。
        if (reinterpret_cast<HWND>(wParam) == contextMenu_) {
            contextMenu_ = nullptr;
        }
        return 0;

    case WM_NCDESTROY: {
        if (opacityControl_ && IsWindow(opacityControl_)) {
            DestroyWindow(opacityControl_);
            opacityControl_ = nullptr;
        }
        if (contextMenu_ && IsWindow(contextMenu_)) {
            DestroyWindow(contextMenu_);
            contextMenu_ = nullptr;
        }
        const auto it = gPinClipboardSequences.find(hwnd_);
        if (it != gPinClipboardSequences.end()) {
            gDismissedClipboardSequence = it->second;
            gPinClipboardSequences.erase(it);
        }
        hwnd_ = nullptr;
        delete this;
        return 0;
    }
    default:
        break;
    }

    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

LRESULT CALLBACK PinWindow::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    PinWindow* self = reinterpret_cast<PinWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<PinWindow*>(create->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }

    return self ? self->HandleMessage(message, wParam, lParam)
                : DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace snaplite
