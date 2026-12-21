#include "renderer.h"

#include <algorithm>
#include <cmath>
#include <format>

using Microsoft::WRL::ComPtr;

namespace {

// All sizes are in device-independent pixels. Direct2D scales them to the monitor's DPI,
// times kScale, which sizes the whole widget, text included.
constexpr float kScale = 0.85f;
constexpr float kWidth = 200;
constexpr float kPadding = 12;
constexpr float kTextHeight = 20;
constexpr float kGraphHeight = 28;
constexpr float kCoreHeight = 18;
constexpr float kCoreGap = 3;
constexpr size_t kMaxCoresPerRow = 32;
constexpr float kBarHeight = 4;
constexpr float kGap = 10;
constexpr float kCornerRadius = 10;
constexpr size_t kHistoryLength = 60;

constexpr float kGraphRow = kTextHeight + 4 + kGraphHeight + kGap;
constexpr float kBarRow = kTextHeight + 4 + kBarHeight + kGap;
constexpr float kTextRow = kTextHeight + 4;

constexpr D2D1_COLOR_F kBackground{0.07f, 0.08f, 0.10f, 0.60f};
constexpr D2D1_COLOR_F kBorder{1, 1, 1, 0.12f};
constexpr D2D1_COLOR_F kTrack{1, 1, 1, 0.10f};
constexpr D2D1_COLOR_F kLabel{1, 1, 1, 0.95f};
constexpr D2D1_COLOR_F kDetail{1, 1, 1, 0.65f};
constexpr D2D1_COLOR_F kCpuColor{0.30f, 0.70f, 1.00f, 1};
constexpr D2D1_COLOR_F kEfficiencyCoreColor{0.25f, 0.85f, 0.80f, 1};
constexpr D2D1_COLOR_F kGpuColor{0.72f, 0.55f, 1.00f, 1};
constexpr D2D1_COLOR_F kRamColor{0.96f, 0.47f, 0.66f, 1};
constexpr D2D1_COLOR_F kDriveColor{0.98f, 0.70f, 0.33f, 1};

constexpr wchar_t kMissing[] = L"\u2013";
constexpr double kGiB = 1024.0 * 1024 * 1024;

std::wstring Percent(const std::optional<double>& v) {
    return v ? std::format(L"{:.0f}%", *v) : kMissing;
}

std::wstring Rate(const std::optional<double>& bytesPerSec) {
    if (!bytesPerSec) return kMissing;
    const double kib = *bytesPerSec / 1024;
    if (kib < 999.5) return std::format(L"{:.0f} KB/s", kib);
    return std::format(L"{:.1f} MB/s", kib / 1024);
}

std::wstring DriveDetail(const Drive& drive) {
    const double totalGiB = drive.totalBytes / kGiB;
    if (totalGiB >= 1000) return std::format(L"{:.2f} / {:.2f} TB", drive.usedBytes / kGiB / 1024, totalGiB / 1024);
    return std::format(L"{:.0f} / {:.0f} GB", drive.usedBytes / kGiB, totalGiB);
}

std::wstring Watts(double watts) {
    return watts < 9.95 ? std::format(L"{:.1f} W", watts) : std::format(L"{:.0f} W", watts);
}

std::wstring BatteryDetail(const Battery& b) {
    if (b.charging) return b.watts ? L"charging " + Watts(*b.watts) : L"charging";
    if (b.pluggedIn) return L"plugged in";
    std::wstring text = b.watts ? Watts(*b.watts) : L"on battery";
    if (b.minutesRemaining) text += std::format(L" \u00B7 {}h {:02}m", *b.minutesRemaining / 60, *b.minutesRemaining % 60);
    return text;
}

void Push(std::deque<float>& history, const std::optional<double>& percent) {
    history.push_back(static_cast<float>(percent.value_or(0) / 100));
    if (history.size() > kHistoryLength) history.pop_front();
}

std::optional<double> AverageLoad(const std::vector<Core>& cores, bool efficiency) {
    double sum = 0;
    int count = 0;
    for (const Core& core : cores) {
        if (core.efficiency != efficiency) continue;
        sum += core.percent;
        ++count;
    }
    return count ? std::optional(sum / count) : std::nullopt;
}

}  // namespace

Renderer::~Renderer() {
    ReleaseBitmap();
}

HRESULT Renderer::Initialize() {
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));

    const auto createFont = [&](DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>& font) {
        if (SUCCEEDED(hr))
            hr = dwrite_->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, 13, L"", &font);
        if (SUCCEEDED(hr)) {
            font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };
    createFont(DWRITE_FONT_WEIGHT_NORMAL, labelFont_);
    createFont(DWRITE_FONT_WEIGHT_SEMI_BOLD, valueFont_);
    return hr;
}

void Renderer::AddSample(const Snapshot& s) {
    snapshot_ = s;
    rows_.cpu |= s.cpuPercent.has_value();
    if (!s.cores.empty()) coreCount_ = s.cores.size();
    rows_.gpu |= s.gpuPercent.has_value();
    rows_.ram |= s.ramTotalBytes.has_value();
    rows_.temperature |= s.temperatureC.has_value();
    rows_.power |= s.cpuWatts.has_value();
    rows_.network |= s.netDownBytesPerSec.has_value();
    rows_.battery |= s.battery.has_value();
    const auto efficiencyLoad = AverageLoad(s.cores, true);
    mixedCores_ |= efficiencyLoad.has_value();
    Push(cpuHistory_, mixedCores_ ? AverageLoad(s.cores, false) : s.cpuPercent);
    if (mixedCores_) Push(efficiencyHistory_, efficiencyLoad);
    Push(gpuHistory_, s.gpuPercent);
}

size_t Renderer::CoreRows() const {
    return (coreCount_ + kMaxCoresPerRow - 1) / kMaxCoresPerRow;
}

float Renderer::Height() const {
    float height = 2 * kPadding;
    if (rows_.cpu) height += kGraphRow;
    if (coreCount_) height += static_cast<float>(CoreRows()) * (kCoreHeight + kCoreGap) - kCoreGap + kGap;
    if (rows_.gpu) height += kGraphRow;
    if (rows_.ram) height += kBarRow;
    height += kBarRow * static_cast<float>(snapshot_.drives.size());
    for (const bool row : {rows_.temperature, rows_.power, rows_.network, rows_.battery})
        if (row) height += kTextRow;
    return height;
}

void Renderer::ReleaseBitmap() {
    if (dc_) {
        SelectObject(dc_, previousBitmap_);
        DeleteObject(bitmap_);
        DeleteDC(dc_);
    }
    dc_ = nullptr;
    bitmap_ = nullptr;
    bitmapSize_ = {};
}

HRESULT Renderer::EnsureBitmap(SIZE size) {
    if (dc_ && size.cx == bitmapSize_.cx && size.cy == bitmapSize_.cy) return S_OK;
    ReleaseBitmap();

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size.cx;
    info.bmiHeader.biHeight = -size.cy;  // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return E_FAIL;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) {
        DeleteDC(dc);
        return E_OUTOFMEMORY;
    }
    dc_ = dc;
    bitmap_ = bitmap;
    previousBitmap_ = SelectObject(dc_, bitmap_);
    bitmapSize_ = size;
    return S_OK;
}

HRESULT Renderer::Draw(HWND hwnd) {
    const float dpi = static_cast<float>(GetDpiForWindow(hwnd)) * kScale;
    const float height = Height();
    SIZE size{std::lround(kWidth * dpi / 96), std::lround(height * dpi / 96)};

    HRESULT hr = EnsureBitmap(size);
    if (FAILED(hr)) return hr;

    if (!target_) {
        // Software rendering: this is a small drawing once a second, not worth waking the GPU we measure.
        const auto properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        hr = d2d_->CreateDCRenderTarget(&properties, &target_);
        if (SUCCEEDED(hr)) hr = target_->CreateSolidColorBrush(kLabel, &brush_);
        if (FAILED(hr)) {
            target_.Reset();
            return hr;
        }
        target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // ClearType needs an opaque background
    }

    const RECT bounds{0, 0, size.cx, size.cy};
    hr = target_->BindDC(dc_, &bounds);
    if (FAILED(hr)) return hr;
    target_->SetDpi(dpi, dpi);
    target_->BeginDraw();
    Paint(height);
    hr = target_->EndDraw();
    if (FAILED(hr)) {
        brush_.Reset();
        target_.Reset();  // recreated on the next draw
        return hr;
    }

    POINT source{};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    return UpdateLayeredWindow(hwnd, nullptr, nullptr, &size, dc_, &source, 0, &blend, ULW_ALPHA)
               ? S_OK
               : HRESULT_FROM_WIN32(GetLastError());
}

void Renderer::Paint(float height) {
    target_->Clear(D2D1::ColorF(0, 0));
    const auto panel = D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kWidth - 0.5f, height - 0.5f), kCornerRadius, kCornerRadius);
    brush_->SetColor(kBackground);
    target_->FillRoundedRectangle(panel, brush_.Get());
    brush_->SetColor(kBorder);
    target_->DrawRoundedRectangle(panel, brush_.Get(), 1);

    const Snapshot& s = snapshot_;
    float y = kPadding;
    if (rows_.cpu) {
        LabelledRow(y, L"CPU", s.cpuGhz ? std::format(L"{:.1f} GHz", *s.cpuGhz) : L"", Percent(s.cpuPercent));
        GraphBaseline(y + kTextHeight + 4);
        Graph(y + kTextHeight + 4, efficiencyHistory_, kEfficiencyCoreColor);
        Graph(y + kTextHeight + 4, cpuHistory_, kCpuColor);
        y += kGraphRow;
    }
    if (coreCount_) {
        CoreBars(y, s.cores);
        y += static_cast<float>(CoreRows()) * (kCoreHeight + kCoreGap) - kCoreGap + kGap;
    }
    if (rows_.gpu) {
        LabelledRow(y, L"GPU", s.gpuMemoryBytes ? std::format(L"{:.1f} GB", *s.gpuMemoryBytes / kGiB) : L"",
                    Percent(s.gpuPercent));
        GraphBaseline(y + kTextHeight + 4);
        Graph(y + kTextHeight + 4, gpuHistory_, kGpuColor);
        y += kGraphRow;
    }
    if (rows_.ram) {
        const bool known = s.ramUsedBytes && s.ramTotalBytes && *s.ramTotalBytes > 0;
        const double fraction = known ? *s.ramUsedBytes / *s.ramTotalBytes : 0;
        LabelledRow(y, L"RAM",
                    known ? std::format(L"{:.1f} / {:.1f} GB", *s.ramUsedBytes / kGiB, *s.ramTotalBytes / kGiB) : L"",
                    known ? std::format(L"{:.0f}%", fraction * 100) : kMissing);
        Bar(y + kTextHeight + 4, fraction, kRamColor);
        y += kBarRow;
    }
    for (const Drive& drive : s.drives) {
        const double fraction = drive.usedBytes / drive.totalBytes;
        const wchar_t label[] = {drive.letter, L':', L'\0'};
        LabelledRow(y, label, DriveDetail(drive), std::format(L"{:.0f}%", fraction * 100));
        Bar(y + kTextHeight + 4, fraction, kDriveColor);
        y += kBarRow;
    }
    if (rows_.temperature) {
        LabelledRow(y, L"Temperature", L"", s.temperatureC ? std::format(L"{:.0f} \u00B0C", *s.temperatureC) : kMissing);
        y += kTextRow;
    }
    if (rows_.power) {
        LabelledRow(y, L"CPU power", L"", s.cpuWatts ? std::format(L"{:.1f} W", *s.cpuWatts) : kMissing);
        y += kTextRow;
    }
    if (rows_.network) {
        // Download on the left, upload on the right. The arrows and units make a label unnecessary.
        const D2D1_RECT_F row{kPadding, y, kWidth - kPadding, y + kTextHeight};
        Text(L"\u2193 " + Rate(s.netDownBytesPerSec), valueFont_.Get(), row, kLabel, DWRITE_TEXT_ALIGNMENT_LEADING);
        Text(L"\u2191 " + Rate(s.netUpBytesPerSec), valueFont_.Get(), row, kLabel, DWRITE_TEXT_ALIGNMENT_TRAILING);
        y += kTextRow;
    }
    if (rows_.battery) {
        LabelledRow(y, L"Battery", s.battery ? BatteryDetail(*s.battery) : L"",
                    s.battery ? std::format(L"{}%", s.battery->percent) : kMissing);
    }
}

void Renderer::Text(const std::wstring& text, IDWriteTextFormat* format, D2D1_RECT_F rect, D2D1_COLOR_F color,
                    DWRITE_TEXT_ALIGNMENT alignment) {
    format->SetTextAlignment(alignment);
    brush_->SetColor(color);
    target_->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format, rect, brush_.Get());
}

void Renderer::LabelledRow(float y, const wchar_t* label, const std::wstring& detail, const std::wstring& value) {
    constexpr float valueColumn = 40;  // fits "100%"; longer values only appear in rows without a detail
    const float right = kWidth - kPadding;
    const float bottom = y + kTextHeight;
    Text(label, labelFont_.Get(), {kPadding, y, right, bottom}, kLabel, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (!detail.empty())
        Text(detail, labelFont_.Get(), {kPadding, y, right - valueColumn, bottom}, kDetail, DWRITE_TEXT_ALIGNMENT_TRAILING);
    Text(value, valueFont_.Get(), {kPadding, y, right, bottom}, kLabel, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void Renderer::Bar(float y, double fraction, D2D1_COLOR_F color) {
    constexpr float radius = kBarHeight / 2;
    const float width = (kWidth - 2 * kPadding) * static_cast<float>(std::clamp(fraction, 0.0, 1.0));
    brush_->SetColor(kTrack);
    target_->FillRoundedRectangle({{kPadding, y, kWidth - kPadding, y + kBarHeight}, radius, radius}, brush_.Get());
    brush_->SetColor(color);
    target_->FillRoundedRectangle({{kPadding, y, kPadding + width, y + kBarHeight}, radius, radius}, brush_.Get());
}

void Renderer::CoreBars(float y, const std::vector<Core>& cores) {
    if (cores.empty()) return;
    // Split evenly over the rows: 40 cores are 20 + 20, not 32 + 8.
    const size_t rows = CoreRows();
    const size_t perRow = (cores.size() + rows - 1) / rows;
    const float slot = (kWidth - 2 * kPadding) / static_cast<float>(perRow);
    const float gap = std::min(kCoreGap, slot * 0.25f);  // narrower on CPUs with many cores
    for (size_t i = 0; i < cores.size(); ++i) {
        const float left = kPadding + slot * static_cast<float>(i % perRow) + gap / 2;
        const float right = left + slot - gap;
        const float top = y + static_cast<float>(i / perRow) * (kCoreHeight + kCoreGap);
        const float bottom = top + kCoreHeight;
        brush_->SetColor(kTrack);
        target_->FillRectangle({left, top, right, bottom}, brush_.Get());
        brush_->SetColor(cores[i].efficiency ? kEfficiencyCoreColor : kCpuColor);
        target_->FillRectangle({left, bottom - kCoreHeight * static_cast<float>(cores[i].percent / 100), right, bottom}, brush_.Get());
    }
}

void Renderer::GraphBaseline(float y) {
    brush_->SetColor(kTrack);
    target_->DrawLine({kPadding, y + kGraphHeight}, {kWidth - kPadding, y + kGraphHeight}, brush_.Get(), 1);
}

void Renderer::Graph(float y, const std::deque<float>& history, D2D1_COLOR_F color) {
    const float right = kWidth - kPadding;
    const float bottom = y + kGraphHeight;
    if (history.size() < 2) return;

    // The newest sample is at the right edge.
    const float step = (right - kPadding) / (kHistoryLength - 1);
    const auto point = [&](size_t i) {
        return D2D1::Point2F(right - step * static_cast<float>(history.size() - 1 - i), bottom - 1 - history[i] * (kGraphHeight - 2));
    };
    const auto build = [&](bool filled) {
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(d2d_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return ComPtr<ID2D1PathGeometry>();
        sink->BeginFigure(point(0), filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        for (size_t i = 1; i < history.size(); ++i) sink->AddLine(point(i));
        if (filled) {
            sink->AddLine({right, bottom});
            sink->AddLine({point(0).x, bottom});
        }
        sink->EndFigure(filled ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        return SUCCEEDED(sink->Close()) ? path : ComPtr<ID2D1PathGeometry>();
    };

    if (const auto area = build(true)) {
        brush_->SetColor({color.r, color.g, color.b, 0.22f});
        target_->FillGeometry(area.Get(), brush_.Get());
    }
    if (const auto line = build(false)) {
        brush_->SetColor(color);
        target_->DrawGeometry(line.Get(), brush_.Get(), 1.5f);
    }
}
