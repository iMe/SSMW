#pragma once

#include "metrics.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <deque>
#include <string>

// Draws the widget with Direct2D and pushes it to a layered window with per-pixel transparency.
class Renderer {
public:
    Renderer() = default;
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    HRESULT Initialize();
    void AddSample(const Snapshot& snapshot);
    HRESULT Draw(HWND hwnd);

private:
    // Rows stay once their metric has been seen, so a missed sample doesn't resize the widget.
    struct Rows {
        bool cpu = false, cores = false, gpu = false, ram = false, temperature = false, power = false, network = false,
             battery = false;
    };

    float Height() const;
    HRESULT EnsureBitmap(SIZE size);
    void ReleaseBitmap();
    void Paint(float height);
    void Text(const std::wstring& text, IDWriteTextFormat* format, D2D1_RECT_F rect, D2D1_COLOR_F color,
              DWRITE_TEXT_ALIGNMENT alignment);
    void LabelledRow(float y, const wchar_t* label, const std::wstring& detail, const std::wstring& value);
    void Bar(float y, double fraction, D2D1_COLOR_F color);
    void CoreBars(float y, const std::vector<double>& percents, D2D1_COLOR_F color);
    void Graph(float y, const std::deque<float>& history, D2D1_COLOR_F color);

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> labelFont_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> valueFont_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;

    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ previousBitmap_ = nullptr;
    SIZE bitmapSize_{};

    Snapshot snapshot_;
    Rows rows_;
    std::deque<float> cpuHistory_;
    std::deque<float> gpuHistory_;
};
