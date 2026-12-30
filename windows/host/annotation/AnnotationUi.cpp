#include "AnnotationUi.h"
#include "Controller.h"
#include "../rtc/Session.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <gdiplus.h>

namespace tv::annotation {
namespace {

constexpr wchar_t kPromptClass[] = L"TailRemote.AnnotationPrompt";
constexpr wchar_t kOverlayClass[] = L"TailRemote.AnnotationOverlay";
constexpr UINT kPostTaskMsg = WM_APP + 40;
constexpr UINT kTimerId = 1;
constexpr UINT kFlushTimer = 2;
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

float strokeWidth(const Stroke& stroke, RECT bounds) {
    const double displayH = std::max<LONG>(1, bounds.bottom - bounds.top);
    return static_cast<float>(std::clamp(
        static_cast<int>(std::lround(stroke.width * displayH / 1080.0)), 1, 64));
}

std::unique_ptr<Gdiplus::Pen> makePen(const Stroke& stroke, RECT bounds) {
    if (stroke.colorIdx >= 8) return nullptr;
    const bool highlighter = stroke.tool == Tool::Highlighter;
    const float width = strokeWidth(stroke, bounds);
    const Gdiplus::ARGB argb = kPalette[stroke.colorIdx];
    const BYTE a = highlighter ? 90 : static_cast<BYTE>((argb >> 24) & 0xFF);
    const Gdiplus::Color color(a, (argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF);
    std::unique_ptr<Gdiplus::Pen> pen(new Gdiplus::Pen(color, highlighter ? width * 2.5f : width));
    pen->SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
    pen->SetLineJoin(Gdiplus::LineJoinRound);
    return pen;
}

void drawPolyline(Gdiplus::Graphics& g, Gdiplus::Pen& pen, const std::vector<Gdiplus::PointF>& pts,
                  const Stroke& stroke, float width) {
    if (pts.empty()) return;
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

void destroySurface(HBITMAP& dib, HDC& memDc, HGDIOBJ& prevBitmap, void*& bits) {
    if (memDc && prevBitmap) SelectObject(memDc, prevBitmap);
    if (dib) DeleteObject(dib);
    if (memDc) DeleteDC(memDc);
    dib = nullptr;
    memDc = nullptr;
    prevBitmap = nullptr;
    bits = nullptr;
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
            KillTimer(window, kFlushTimer);
            KillTimer(window, kTimerId);
            if (self->statusMode_) self->controller_.onRevoke();
            else self->controller_.onReject(Status::Rejected);
            self->reset();
            return 0;
        }
    }
    if (msg == WM_TIMER && w == kFlushTimer) {
        self->flushPendingPoints();
        return 0;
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
        KillTimer(window, kFlushTimer);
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
        WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_DLGMODALFRAME, kPromptClass,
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
    RECT rect{};
    GetWindowRect(prompt_, &rect);
    const int left = bounds_.left + (bounds_.right - bounds_.left - (rect.right - rect.left)) / 2;
    const int top = bounds_.top + (bounds_.bottom - bounds_.top - (rect.bottom - rect.top)) / 2;
    SetWindowPos(prompt_, HWND_TOPMOST, left, top, 0, 0,
        SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void AnnotationUi::placeStatusCorner() {
    if (!prompt_) return;
    const int w = 290, h = 86;
    const int left = std::max<LONG>(bounds_.left, bounds_.right - w - 16);
    const int top = std::max<LONG>(bounds_.top, bounds_.bottom - h - 16);
    SetWindowPos(prompt_, HWND_TOPMOST, left, top, w, h,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void AnnotationUi::setPromptMode(bool statusMode) {
    statusMode_ = statusMode;
    if (!prompt_) return;
    if (statusMode) {
        ShowWindow(countdownLabel_, SW_HIDE);
        ShowWindow(approveBtn_, SW_HIDE);
        SetWindowTextW(textLabel_, L"Remote annotation is active on your desktop.");
        SetWindowTextW(rejectBtn_, L"End annotation");
        placeStatusCorner();
    }
}

void AnnotationUi::showStatus(RECT bounds) {
    bounds_ = bounds;
    setPromptMode(true);
    // No full-screen overlay is created until the first stroke arrives; DWM does
    // not have to composite a transparent full-screen layered window while idle.
}

void AnnotationUi::reset() {
    KillTimer(prompt_, kFlushTimer);
    KillTimer(prompt_, kTimerId);
    if (prompt_) {
        DestroyWindow(prompt_);
        prompt_ = nullptr;
        textLabel_ = countdownLabel_ = approveBtn_ = rejectBtn_ = nullptr;
    }
    statusMode_ = false;
    strokes_.clear();
    active_ = Stroke{};
    hasActive_ = false;
    activeId_ = 0;
    activeDrawn_ = 0;
    totalPoints_ = 0;
    fullRedraw();
}

void AnnotationUi::resetStrokes(RECT bounds) {
    bounds_ = bounds;
    KillTimer(prompt_, kFlushTimer);
    strokes_.clear();
    active_ = Stroke{};
    hasActive_ = false;
    activeId_ = 0;
    activeDrawn_ = 0;
    totalPoints_ = 0;
    fullRedraw();
}

bool AnnotationUi::ensureOverlay(RECT bounds) {
    const int w = static_cast<int>(std::max<LONG>(1, bounds.right - bounds.left));
    const int h = static_cast<int>(std::max<LONG>(1, bounds.bottom - bounds.top));
    if (overlay_ && width_ == w && height_ == h) {
        if (!IsWindowVisible(overlay_)) {
            ShowWindow(overlay_, SW_SHOWNOACTIVATE);
            SetWindowPos(overlay_, HWND_TOPMOST, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        return true;
    }

    if (overlay_) DestroyWindow(overlay_);
    destroySurface(dib_, memDc_, prevBitmap_, bits_);
    overlay_ = nullptr;
    width_ = height_ = 0;

    HINSTANCE instance = GetModuleHandleW(nullptr);
    overlay_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kOverlayClass, nullptr, WS_POPUP,
        bounds.left, bounds.top, w, h, nullptr, nullptr, instance, nullptr);
    if (!overlay_) return false;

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
        DestroyWindow(overlay_);
        overlay_ = nullptr;
        return false;
    }
    prevBitmap_ = SelectObject(memDc_, dib_);
    backing_.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
    width_ = w;
    height_ = h;
    ShowWindow(overlay_, SW_SHOWNOACTIVATE);
    SetWindowPos(overlay_, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return true;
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
    if (memDc_) {
        RECT rect{0, 0, width_, height_};
        HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(memDc_, &rect, brush);
        DeleteObject(brush);
    }
    if (!backing_.empty()) std::fill(backing_.begin(), backing_.end(), 0);
}

void AnnotationUi::fullRedraw() {
    if (strokes_.empty() && !hasActive_) {
        if (overlay_ && IsWindowVisible(overlay_)) ShowWindow(overlay_, SW_HIDE);
        if (!backing_.empty()) std::fill(backing_.begin(), backing_.end(), 0);
        clearSurface();
        return;
    }
    if (!ensureOverlay(bounds_)) return;
    applyAffinity();
    if (!backing_.empty()) std::fill(backing_.begin(), backing_.end(), 0);
    {
        Gdiplus::Bitmap surface(width_, height_, width_ * 4, PixelFormat32bppPARGB, backing_.data());
        Gdiplus::Graphics g(&surface);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        for (const auto& stroke : strokes_) drawStroke(g, stroke, bounds_);
        if (hasActive_) drawStroke(g, active_, bounds_);
    }
    if (bits_ && !backing_.empty()) std::memcpy(bits_, backing_.data(), backing_.size());
    SIZE size{width_, height_};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(overlay_, nullptr, nullptr, &size, memDc_, &src, 0, &blend, ULW_ALPHA);
}

std::vector<Gdiplus::PointF> AnnotationUi::toPixels(const Stroke& stroke, RECT bounds,
                                                     size_t from, size_t to, RECT* dirtyOut) {
    const double spanX = std::max<LONG>(1, bounds.right - bounds.left - 1);
    const double spanY = std::max<LONG>(1, bounds.bottom - bounds.top - 1);
    const float margin = std::max(8.0f, strokeWidth(stroke, bounds) * 4.0f) + 4.0f;
    const size_t start = from > 0 ? from - 1 : 0;
    std::vector<Gdiplus::PointF> pts;
    if (start >= stroke.points.size() || to <= start) return pts;
    pts.reserve(to - start);
    float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
    for (size_t i = start; i < to; ++i) {
        const float x = static_cast<float>(static_cast<double>(stroke.points[i].x) / 65535.0 * spanX);
        const float y = static_cast<float>(static_cast<double>(stroke.points[i].y) / 65535.0 * spanY);
        pts.emplace_back(x, y);
        minX = std::min(minX, x); minY = std::min(minY, y);
        maxX = std::max(maxX, x); maxY = std::max(maxY, y);
    }
    if (dirtyOut) {
        const LONG l = std::max<LONG>(0, static_cast<LONG>(std::floor(minX - margin)));
        const LONG t = std::max<LONG>(0, static_cast<LONG>(std::floor(minY - margin)));
        const LONG r = std::min<LONG>(width_, static_cast<LONG>(std::ceil(maxX + margin)) + 1);
        const LONG b = std::min<LONG>(height_, static_cast<LONG>(std::ceil(maxY + margin)) + 1);
        *dirtyOut = RECT{l, t, std::max(l, r), std::max(t, b)};
    }
    return pts;
}

void AnnotationUi::drawRange(Gdiplus::Graphics& g, const Stroke& stroke, RECT bounds,
                             size_t from, size_t to) {
    RECT dirty{};
    auto pts = toPixels(stroke, bounds, from, to, &dirty);
    if (pts.empty() || dirty.right <= dirty.left || dirty.bottom <= dirty.top) return;
    auto pen = makePen(stroke, bounds);
    if (!pen) return;
    g.SetClip(Gdiplus::RectF(static_cast<float>(dirty.left), static_cast<float>(dirty.top),
                             static_cast<float>(dirty.right - dirty.left),
                             static_cast<float>(dirty.bottom - dirty.top)));
    drawPolyline(g, *pen, pts, stroke, stroke.tool == Tool::Highlighter
        ? strokeWidth(stroke, bounds) * 2.5f : strokeWidth(stroke, bounds));
    g.ResetClip();
}

void AnnotationUi::updateDirty(const RECT& dirty) {
    if (!overlay_ || !memDc_ || !bits_ || dirty.right <= dirty.left || dirty.bottom <= dirty.top) return;
    SIZE size{width_, height_};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UPDATELAYEREDWINDOWINFO info{};
    info.cbSize = sizeof(info);
    info.psize = &size;
    info.hdcSrc = memDc_;
    info.pptSrc = &src;
    info.pblend = &blend;
    info.dwFlags = ULW_ALPHA;
    info.prcDirty = &dirty;
    UpdateLayeredWindowIndirect(overlay_, &info);
}

void AnnotationUi::flushPendingPoints() {
    KillTimer(prompt_, kFlushTimer);
    if (!hasActive_ || activeDrawn_ >= active_.points.size() || !overlay_ || !bits_) return;
    const size_t from = activeDrawn_;
    const size_t to = active_.points.size();
    RECT update{};
    toPixels(active_, bounds_, from, to, &update);
    {
        Gdiplus::Bitmap surface(width_, height_, width_ * 4, PixelFormat32bppPARGB,
            static_cast<BYTE*>(bits_));
        Gdiplus::Graphics g(&surface);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        drawRange(g, active_, bounds_, from, to);
    }
    activeDrawn_ = to;
    updateDirty(update);
}

void AnnotationUi::drawStroke(Gdiplus::Graphics& g, const Stroke& stroke, RECT bounds) {
    if (stroke.points.empty()) return;
    auto pen = makePen(stroke, bounds);
    if (!pen) return;
    RECT ignored{};
    const auto pts = toPixels(stroke, bounds, 0, stroke.points.size(), &ignored);
    drawPolyline(g, *pen, pts, stroke, stroke.tool == Tool::Highlighter
        ? strokeWidth(stroke, bounds) * 2.5f : strokeWidth(stroke, bounds));
}

void AnnotationUi::applyFrame(const Frame& frame) {
    if (frame.kind == Kind::Begin) {
        if (strokes_.size() >= kMaxStrokes || totalPoints_ >= kMaxTotalPoints) return;
        active_ = Stroke{frame.tool, frame.colorIdx, frame.width, {{frame.x, frame.y}}};
        hasActive_ = true;
        activeId_ = frame.strokeId;
        activeDrawn_ = 0;
        totalPoints_ = std::min(totalPoints_ + 1, kMaxTotalPoints);
        fullRedraw();
        activeDrawn_ = 1;
        return;
    }
    if (frame.kind == Kind::Points) {
        if (!hasActive_ || frame.strokeId != activeId_ || !overlay_) return;
        const size_t room = std::min({kMaxStrokePoints - active_.points.size(),
                                      kMaxTotalPoints - totalPoints_,
                                      frame.points.size()});
        if (room == 0) return;
        for (size_t i = 0; i < room; ++i) active_.points.push_back(frame.points[i]);
        totalPoints_ += room;
        if (!prompt_) return;
        if (!KillTimer(prompt_, kFlushTimer)) SetTimer(prompt_, kFlushTimer, 30, nullptr);
        return;
    }
    if (frame.kind == Kind::End) {
        if (!hasActive_ || frame.strokeId != activeId_) return;
        flushPendingPoints();
        if (strokes_.size() < kMaxStrokes && !backing_.empty() && width_ > 0 && height_ > 0) {
            Gdiplus::Bitmap surface(width_, height_, width_ * 4, PixelFormat32bppPARGB, backing_.data());
            Gdiplus::Graphics g(&surface);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            drawStroke(g, active_, bounds_);
            strokes_.push_back(std::move(active_));
        }
        active_ = Stroke{};
        hasActive_ = false;
        activeDrawn_ = 0;
        return;
    }
    if (frame.kind == Kind::Control) {
        KillTimer(prompt_, kFlushTimer);
        if (frame.control == Control::Undo) {
            hasActive_ = false;
            active_ = Stroke{};
            activeDrawn_ = 0;
            if (!strokes_.empty()) {
                totalPoints_ -= std::min(totalPoints_, strokes_.back().points.size());
                strokes_.pop_back();
            }
            fullRedraw();
        } else if (frame.control == Control::Clear) {
            resetStrokes(bounds_);
        }
    }
}

void AnnotationUi::closeWindows() {
    KillTimer(prompt_, kFlushTimer);
    KillTimer(prompt_, kTimerId);
    if (prompt_) DestroyWindow(prompt_);
    if (overlay_) DestroyWindow(overlay_);
    prompt_ = overlay_ = nullptr;
    textLabel_ = countdownLabel_ = approveBtn_ = rejectBtn_ = nullptr;
    destroySurface(dib_, memDc_, prevBitmap_, bits_);
    backing_.clear();
    width_ = height_ = 0;
}

} // namespace tv::annotation
