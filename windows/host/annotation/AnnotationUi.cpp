#include "AnnotationUi.h"
#include "Controller.h"
#include "../rtc/Session.h"

#include <algorithm>
#include <cmath>
#include <gdiplus.h>
#include <cstdio>

namespace tv::annotation {
namespace {

constexpr wchar_t kPromptClass[] = L"TailRemote.AnnotationPrompt";
constexpr wchar_t kOverlayClass[] = L"TailRemote.AnnotationOverlay";
constexpr UINT kPostTaskMsg = WM_APP + 40;
constexpr UINT kTimerId = 1;
constexpr int kIdText = 100;
constexpr int kIdCountdown = 101;
constexpr int kIdApprove = 102;
constexpr int kIdReject = 103;
constexpr uint64_t kApprovalWindowMs = 60000;
constexpr size_t kMaxStrokes = 256;
constexpr size_t kMaxStrokePoints = 4096;
constexpr size_t kMaxTotalPoints = 16384;

// Mirrors ANNOT_PALETTE in web/annotation-protocol.js.
constexpr Gdiplus::ARGB kPalette[8] = {
    0xFFF43F5Eu, 0xFFF97316u, 0xFFFACC15u, 0xFF22C55Eu,
    0xFF22D3EEu, 0xFF3B82F6u, 0xFFA855F7u, 0xFFFFFFFFu,
};

bool supportsCleanExclusion() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion"));
        if (fn && fn(&vi) == 0) return vi.dwBuildNumber >= 19041;
    }
    return false;
}

void destroySurface(HBITMAP& dib, HDC& memDc, HGDIOBJ& prevBitmap, void*& bits) {
    if (memDc && prevBitmap) SelectObject(memDc, prevBitmap);
    if (dib) DeleteObject(dib);
    if (memDc) DeleteDC(memDc);
    dib = nullptr;
    memDc = nullptr;
    prevBitmap = nullptr;
    bits = nullptr;
}

void centerOn(HWND window, RECT display) {
    RECT rect{};
    GetWindowRect(window, &rect);
    const int w = rect.right - rect.left;
    const int h = rect.bottom - rect.top;
    const int left = display.left + (display.right - display.left - w) / 2;
    const int top = display.top + (display.bottom - display.top - h) / 2;
    SetWindowPos(window, HWND_TOPMOST, left, top, w, h, SWP_NOACTIVATE);
}

} // namespace

AnnotationUi::AnnotationUi(Controller& controller) : controller_(controller) {
    ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    registerClasses();
    ensureStarted();
}

AnnotationUi::~AnnotationUi() {
    shutdown();
    if (ready_) CloseHandle(ready_);
}

void AnnotationUi::registerClasses() {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW prompt{};
    prompt.cbSize = sizeof(prompt);
    prompt.lpfnWndProc = &AnnotationUi::promptProc;
    prompt.hInstance = instance;
    prompt.lpszClassName = kPromptClass;
    prompt.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    prompt.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    RegisterClassExW(&prompt);

    WNDCLASSEXW overlay{};
    overlay.cbSize = sizeof(overlay);
    overlay.lpfnWndProc = &DefWindowProcW;
    overlay.hInstance = instance;
    overlay.lpszClassName = kOverlayClass;
    RegisterClassExW(&overlay);
}

void AnnotationUi::ensureStarted() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { threadMain(); });
    WaitForSingleObject(ready_, INFINITE);
}

void AnnotationUi::threadMain() {
    Gdiplus::GdiplusStartupInput gdiplus{};
    Gdiplus::GdiplusStartup(&gdiplusToken_, &gdiplus, nullptr);
    threadId_ = GetCurrentThreadId();
    MSG probe{};
    PeekMessageW(&probe, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    SetEvent(ready_);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == kPostTaskMsg) {
            auto* fn = reinterpret_cast<std::function<void()>*>(msg.lParam);
            if (fn) {
                (*fn)();
                delete fn;
            }
            continue;
        }
        if (msg.hwnd) DispatchMessageW(&msg);
    }
    closeWindows();
    Gdiplus::GdiplusShutdown(gdiplusToken_);
    gdiplusToken_ = 0;
}

void AnnotationUi::post(std::function<void()> fn) {
    ensureStarted();
    auto* task = new std::function<void()>(std::move(fn));
    if (!PostThreadMessageW(threadId_, kPostTaskMsg, 0, reinterpret_cast<LPARAM>(task))) {
        delete task;
    }
}

void AnnotationUi::shutdown() {
    if (!thread_.joinable()) return;
    post([] {});
    PostThreadMessageW(threadId_, WM_QUIT, 0, 0);
    thread_.join();
}

LRESULT CALLBACK AnnotationUi::promptProc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto* self = reinterpret_cast<AnnotationUi*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!self) return DefWindowProcW(window, msg, w, l);
    if (msg == WM_COMMAND) {
        const int id = LOWORD(w);
        if (id == kIdApprove && !self->statusMode_) {
            KillTimer(window, kTimerId);
            self->controller_.onApprove();
            return 0;
        }
        if (id == kIdReject) {
            KillTimer(window, kTimerId);
            if (self->statusMode_) self->controller_.onRevoke();
            else self->controller_.onReject(Status::Rejected);
            self->reset();
            return 0;
        }
    }
    if (msg == WM_TIMER && w == kTimerId) {
        const uint64_t now = GetTickCount64();
        if (now >= self->deadlineMs_) {
            KillTimer(window, kTimerId);
            self->controller_.onReject(Status::Timeout);
            self->reset();
            return 0;
        }
        const uint64_t remaining = (self->deadlineMs_ - now + 999) / 1000;
        wchar_t buf[48]{};
        std::swprintf(buf, ARRAYSIZE(buf), L"Auto-reject in %llu s", static_cast<unsigned long long>(remaining));
        SetWindowTextW(self->countdownLabel_, buf);
        return 0;
    }
    if (msg == WM_CLOSE) {
        KillTimer(window, kTimerId);
        if (self->statusMode_) self->controller_.onRevoke();
        else self->controller_.onReject(Status::Rejected);
        self->reset();
        return 0;
    }
    return DefWindowProcW(window, msg, w, l);
}

void AnnotationUi::showPrompt(RECT bounds) {
    if (prompt_) return;
    bounds_ = bounds;
    statusMode_ = false;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    prompt_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, kPromptClass,
        L"TailRemote \u2014 Remote annotation request",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        0, 0, 440, 190, nullptr, nullptr, instance, nullptr);
    if (!prompt_) return;
    SetWindowLongPtrW(prompt_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

    textLabel_ = CreateWindowExW(0, L"STATIC",
        L"Another device requests permission to draw annotations on your desktop.\n"
        L"Nothing is drawn unless you select Allow.",
        WS_CHILD | WS_VISIBLE | SS_LEFT, 16, 14, 400, 64,
        prompt_, reinterpret_cast<HMENU>(kIdText), instance, nullptr);
    countdownLabel_ = CreateWindowExW(0, L"STATIC", L"Auto-reject in 60 s",
        WS_CHILD | WS_VISIBLE | SS_LEFT, 16, 84, 400, 22,
        prompt_, reinterpret_cast<HMENU>(kIdCountdown), instance, nullptr);
    approveBtn_ = CreateWindowExW(0, L"BUTTON", L"Allow",
        WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 190, 124, 100, 30,
        prompt_, reinterpret_cast<HMENU>(kIdApprove), instance, nullptr);
    rejectBtn_ = CreateWindowExW(0, L"BUTTON", L"Deny",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 310, 124, 100, 30,
        prompt_, reinterpret_cast<HMENU>(kIdReject), instance, nullptr);

    const auto font = reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT));
    SendMessageW(textLabel_, WM_SETFONT, font, TRUE);
    SendMessageW(countdownLabel_, WM_SETFONT, font, TRUE);
    SendMessageW(approveBtn_, WM_SETFONT, font, TRUE);
    SendMessageW(rejectBtn_, WM_SETFONT, font, TRUE);

    deadlineMs_ = GetTickCount64() + kApprovalWindowMs;
    SetTimer(prompt_, kTimerId, 1000, nullptr);
    centerOn(prompt_, bounds_);
    ShowWindow(prompt_, SW_SHOWNA);
    SetWindowPos(prompt_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void AnnotationUi::setPromptMode(bool statusMode) {
    statusMode_ = statusMode;
    if (!prompt_) return;
    if (statusMode) {
        ShowWindow(countdownLabel_, SW_HIDE);
        ShowWindow(approveBtn_, SW_HIDE);
        SetWindowTextW(textLabel_, L"Remote annotation is active on your desktop.");
        SetWindowTextW(rejectBtn_, L"End annotation");
        SetWindowPos(prompt_, HWND_TOPMOST, 0, 0, 340, 108,
            SWP_NOMOVE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        centerOn(prompt_, bounds_);
    }
}

void AnnotationUi::showStatus(RECT bounds) {
    bounds_ = bounds;
    setPromptMode(true);
    ensureOverlay(bounds);
    applyAffinity();
    draw();
}

void AnnotationUi::reset() {
    KillTimer(prompt_, kTimerId);
    if (prompt_) {
        DestroyWindow(prompt_);
        prompt_ = nullptr;
        textLabel_ = countdownLabel_ = approveBtn_ = rejectBtn_ = nullptr;
    }
    statusMode_ = false;
    if (overlay_) ShowWindow(overlay_, SW_HIDE);
    strokes_.clear();
    active_ = Stroke{};
    hasActive_ = false;
    activeId_ = 0;
    totalPoints_ = 0;
}

void AnnotationUi::resetStrokes(RECT bounds) {
    bounds_ = bounds;
    strokes_.clear();
    active_ = Stroke{};
    hasActive_ = false;
    activeId_ = 0;
    totalPoints_ = 0;
    ensureOverlay(bounds);
    applyAffinity();
    clearSurface();
    draw();
}

void AnnotationUi::ensureOverlay(RECT bounds) {
    const int w = static_cast<int>(std::max<LONG>(1, bounds.right - bounds.left));
    const int h = static_cast<int>(std::max<LONG>(1, bounds.bottom - bounds.top));
    if (overlay_ && width_ == w && height_ == h) return;

    if (overlay_) DestroyWindow(overlay_);
    destroySurface(dib_, memDc_, prevBitmap_, bits_);

    HINSTANCE instance = GetModuleHandleW(nullptr);
    overlay_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kOverlayClass, nullptr, WS_POPUP,
        bounds.left, bounds.top, w, h, nullptr, nullptr, instance, nullptr);
    if (!overlay_) return;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    memDc_ = CreateCompatibleDC(nullptr);
    dib_ = CreateDIBSection(memDc_, &info, DIB_RGB_COLORS, &bits_, nullptr, 0);
    if (!memDc_ || !dib_ || !bits_) {
        destroySurface(dib_, memDc_, prevBitmap_, bits_);
        width_ = height_ = 0;
        return;
    }
    prevBitmap_ = SelectObject(memDc_, dib_);
    width_ = w;
    height_ = h;
    ShowWindow(overlay_, SW_SHOWNOACTIVATE);
    SetWindowPos(overlay_, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void AnnotationUi::applyAffinity() {
    if (!overlay_) return;
    // Re-apply after every show/style change; GetWindowDisplayAffinity readback
    // can falsely report success in the hide/show black-block state.
    if (!supportsCleanExclusion() || !SetWindowDisplayAffinity(overlay_, WDA_EXCLUDEFROMCAPTURE)) {
        controller_.notifyFallback();
    }
}

void AnnotationUi::clearSurface() {
    if (!memDc_) return;
    RECT rect{0, 0, width_, height_};
    HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(memDc_, &rect, brush);
    DeleteObject(brush);
}

void AnnotationUi::draw() {
    if (!overlay_ || !memDc_ || !bits_ || width_ <= 0 || height_ <= 0) return;
    {
        Gdiplus::Bitmap surface(width_, height_, width_ * 4, PixelFormat32bppPARGB,
            static_cast<BYTE*>(bits_));
        Gdiplus::Graphics g(&surface);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        for (const auto& stroke : strokes_) drawStroke(g, stroke, bounds_);
        if (hasActive_) drawStroke(g, active_, bounds_);
    }
    SIZE size{width_, height_};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(overlay_, nullptr, nullptr, &size, memDc_, &src, 0, &blend, ULW_ALPHA);
}

void AnnotationUi::drawStroke(Gdiplus::Graphics& g, const Stroke& stroke, RECT bounds) {
    if (stroke.points.empty() || stroke.colorIdx >= 8) return;
    const double displayH = std::max<LONG>(1, bounds.bottom - bounds.top);
    const double scale = displayH / 1080.0;
    const float width = static_cast<float>(std::clamp(
        static_cast<int>(std::lround(stroke.width * scale)), 1, 64));
    const bool highlighter = stroke.tool == Tool::Highlighter;
    const Gdiplus::ARGB argb = kPalette[stroke.colorIdx];
    const BYTE a = highlighter ? 90 : static_cast<BYTE>((argb >> 24) & 0xFF);
    const Gdiplus::Color color(a, (argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF);
    Gdiplus::Pen pen(color, highlighter ? width * 2.5f : width);
    pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    const double spanX = std::max<LONG>(1, bounds.right - bounds.left - 1);
    const double spanY = std::max<LONG>(1, bounds.bottom - bounds.top - 1);
    std::vector<Gdiplus::PointF> pts;
    pts.reserve(stroke.points.size());
    for (const auto& p : stroke.points) {
        pts.emplace_back(static_cast<float>(static_cast<double>(p.x) / 65535.0 * spanX),
                         static_cast<float>(static_cast<double>(p.y) / 65535.0 * spanY));
    }
    if (pts.size() == 1) {
        g.DrawEllipse(&pen, pts[0].X - width / 2.0f, pts[0].Y - width / 2.0f, width, width);
        return;
    }
    if (stroke.tool == Tool::Arrow) {
        g.DrawLine(&pen, pts.front(), pts.back());
        const Gdiplus::PointF tip = pts.back();
        const Gdiplus::PointF tail = pts[pts.size() - 2];
        const double angle = std::atan2(tip.Y - tail.Y, tip.X - tail.X);
        const float head = std::max(12.0f, width * 3.0f);
        const double spread = 0.55;
        const Gdiplus::PointF left(tip.X - static_cast<float>(head * std::cos(angle - spread)),
                                   tip.Y - static_cast<float>(head * std::sin(angle - spread)));
        const Gdiplus::PointF right(tip.X - static_cast<float>(head * std::cos(angle + spread)),
                                    tip.Y - static_cast<float>(head * std::sin(angle + spread)));
        g.DrawLine(&pen, tip, left);
        g.DrawLine(&pen, tip, right);
        return;
    }
    g.DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
}

void AnnotationUi::applyFrame(const Frame& frame) {
    if (frame.kind == Kind::Begin) {
        if (strokes_.size() >= kMaxStrokes || totalPoints_ >= kMaxTotalPoints) return;
        active_ = Stroke{frame.tool, frame.colorIdx, frame.width, {{frame.x, frame.y}}};
        hasActive_ = true;
        activeId_ = frame.strokeId;
        totalPoints_ = std::min(totalPoints_ + 1, kMaxTotalPoints);
        draw();
        return;
    }
    if (frame.kind == Kind::Points) {
        if (!hasActive_ || frame.strokeId != activeId_) return;
        const size_t room = std::min({kMaxStrokePoints - active_.points.size(),
                                      kMaxTotalPoints - totalPoints_,
                                      frame.points.size()});
        for (size_t i = 0; i < room; ++i) active_.points.push_back(frame.points[i]);
        totalPoints_ += room;
        draw();
        return;
    }
    if (frame.kind == Kind::End) {
        if (!hasActive_ || frame.strokeId != activeId_) return;
        if (strokes_.size() < kMaxStrokes) strokes_.push_back(std::move(active_));
        active_ = Stroke{};
        hasActive_ = false;
        draw();
        return;
    }
    if (frame.kind == Kind::Control) {
        if (frame.control == Control::Undo) {
            hasActive_ = false;
            active_ = Stroke{};
            if (!strokes_.empty()) {
                totalPoints_ -= std::min(totalPoints_, strokes_.back().points.size());
                strokes_.pop_back();
            }
            draw();
        } else if (frame.control == Control::Clear) {
            resetStrokes(bounds_);
        }
    }
}

void AnnotationUi::closeWindows() {
    if (prompt_) DestroyWindow(prompt_);
    if (overlay_) DestroyWindow(overlay_);
    prompt_ = overlay_ = nullptr;
    textLabel_ = countdownLabel_ = approveBtn_ = rejectBtn_ = nullptr;
    destroySurface(dib_, memDc_, prevBitmap_, bits_);
    width_ = height_ = 0;
}

} // namespace tv::annotation
