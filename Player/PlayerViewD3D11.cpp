#include "stdafx.h"
#include "Player.h"
#include "PlayerDoc.h"
#include "PlayerViewD3D11.h"
#include "GetClipboardText.h"
#include "decoderinterface.h"
#include <d3d11_1.h>
#include <d3d10.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d10.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

enum { WM_DRAW_FRAME_D3D11 = WM_USER + 111 };
using Microsoft::WRL::ComPtr;

class FrameListenerD3D11 final : public IFrameListener
{
public:
    explicit FrameListenerD3D11(CPlayerViewD3D11* view) : m_view(view) {}
    void updateFrame(IFrameDecoder* decoder, unsigned int generation) override
    {
        m_view->updateFrame();
        decoder->finishedDisplayingFrame(generation, IFrameDecoder::RELEASE_FRAME);
    }
    void drawFrame(IFrameDecoder*, unsigned int generation) override
    {
        m_view->SendNotifyMessage(WM_DRAW_FRAME_D3D11, 0, generation);
    }
    void decoderClosing() override {}
private:
    CPlayerViewD3D11* m_view;
};

IMPLEMENT_DYNCREATE(CPlayerViewD3D11, CView)

BEGIN_MESSAGE_MAP(CPlayerViewD3D11, CView)
    ON_WM_CREATE()
    ON_WM_PAINT()
    ON_WM_SIZE()
    ON_WM_ERASEBKGND()
    ON_WM_DROPFILES()
    ON_COMMAND(ID_EDIT_PASTE, &CPlayerViewD3D11::OnEditPaste)
    ON_COMMAND(ID_EDIT_COPY, &CPlayerViewD3D11::OnEditCopy)
    ON_MESSAGE(WM_DRAW_FRAME_D3D11, &CPlayerViewD3D11::DrawFrame)
END_MESSAGE_MAP()

struct CPlayerViewD3D11::State {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapChain;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> rgb;
    ComPtr<ID3D11VideoProcessorOutputView> output;
    ComPtr<ID3D11Query> completed;
    ComPtr<ID3D11Texture2D> softwareNV12;
    std::vector<BYTE> softwareBytes;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> d2d;
    ComPtr<ID2D1Bitmap1> rgbBitmap;
    ComPtr<ID2D1Bitmap1> target;
    ComPtr<IDWriteFactory> writeFactory;
    ComPtr<IDWriteTextFormat> textFormat;
    ComPtr<ID2D1SolidColorBrush> white, black;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int aspectNum = 1, aspectDen = 1;
    bool hasFrame = false;
};

CPlayerViewD3D11::CPlayerViewD3D11()
    : m_state(std::make_unique<State>()),
      m_frameListener(new FrameListenerD3D11(this)) {}

CPlayerViewD3D11::~CPlayerViewD3D11() {
    if (m_pDocument && GetDocument()->getFrameDecoder())
        GetDocument()->getFrameDecoder()->setFrameListener(nullptr);
}
CPlayerDoc* CPlayerViewD3D11::GetDocument() const {
    ASSERT(m_pDocument->IsKindOf(RUNTIME_CLASS(CPlayerDoc)));
    return static_cast<CPlayerDoc*>(m_pDocument);
}
BOOL CPlayerViewD3D11::PreCreateWindow(CREATESTRUCT& cs) {
    cs.style &= ~WS_BORDER;
    cs.dwExStyle &= ~WS_EX_CLIENTEDGE;
    return CView::PreCreateWindow(cs);
}
int CPlayerViewD3D11::OnCreate(LPCREATESTRUCT cs) {
    if (CView::OnCreate(cs) == -1 || !CreateDeviceAndSwapChain()) return -1;
    auto* decoder = GetDocument()->getFrameDecoder();
    decoder->setFrameListener(m_frameListener.get());
    decoder->setNativeWindowHandle(m_hWnd);
    decoder->SetD3D11Device(m_state->device.Get());
    decoder->SetFrameFormat(IFrameDecoder::PIX_FMT_YUV420P, true);
    DragAcceptFiles();
    return 0;
}

bool CPlayerViewD3D11::CreateDeviceAndSwapChain() {
    auto& s = *m_state;
    CRect rc; GetClientRect(&rc);
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = (std::max)(1, rc.Width());
    desc.BufferDesc.Height = (std::max)(1, rc.Height());
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.OutputWindow = m_hWnd;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#ifdef _DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                    D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL level{};
    auto create = [&](UINT f, bool include111) {
        return D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            f, include111 ? levels : levels + 1,
            include111 ? ARRAYSIZE(levels) : ARRAYSIZE(levels) - 1,
            D3D11_SDK_VERSION, &desc, &s.swapChain, &s.device, &level, &s.context);
    };
    HRESULT hr = create(flags, true);
    if (hr == E_INVALIDARG) hr = create(flags, false);
    if (FAILED(hr)) hr = create(flags & ~D3D11_CREATE_DEVICE_DEBUG, false);
    if (FAILED(hr)) return false;
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(s.device.As(&mt))) mt->SetMultithreadProtected(TRUE);
    if (FAILED(s.device.As(&s.videoDevice)) || FAILED(s.context.As(&s.videoContext))) return false;
    D3D11_QUERY_DESC q{};
    q.Query = D3D11_QUERY_EVENT;
    if (FAILED(s.device->CreateQuery(&q, &s.completed))) return false;
    D2D1_FACTORY_OPTIONS options{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED,
        __uuidof(ID2D1Factory1), &options,
        reinterpret_cast<void**>(s.factory.GetAddressOf())))) return false;
    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(s.device.As(&dxgi)) ||
        FAILED(s.factory->CreateDevice(dxgi.Get(), &s.d2dDevice)) ||
        FAILED(s.d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &s.d2d))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(s.writeFactory.GetAddressOf())))) return false;
    if (FAILED(s.writeFactory->CreateTextFormat(L"MS Sans Serif", nullptr,
        DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        20.0f, L"en-us", &s.textFormat))) return false;
    s.textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    s.textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR);
    if (FAILED(s.d2d->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &s.white)) ||
        FAILED(s.d2d->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &s.black))) return false;
    ResizeSwapChain(desc.BufferDesc.Width, desc.BufferDesc.Height);
    return !!s.target;
}

void CPlayerViewD3D11::ResizeSwapChain(int width, int height) {
    auto& s = *m_state;
    if (!s.swapChain || width <= 0 || height <= 0) return;
    s.d2d->SetTarget(nullptr);
    s.target.Reset();
    // All references to the old back buffer must be released before ResizeBuffers.
    if (FAILED(s.swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) return;
    ComPtr<IDXGISurface> surface;
    if (FAILED(s.swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) return;
    auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    s.d2d->CreateBitmapFromDxgiSurface(surface.Get(), &props, &s.target);
}

bool CPlayerViewD3D11::ProcessFrame(ID3D11Texture2D* source, UINT slice, UINT width, UINT height) {
    auto& s = *m_state;
    if (!source || !width || !height) return false;
    D3D11_TEXTURE2D_DESC td{};
    source->GetDesc(&td);
    if (slice >= td.ArraySize || width > td.Width || height > td.Height ||
        td.SampleDesc.Count != 1 || td.Usage != D3D11_USAGE_DEFAULT) return false;
    if (td.Format != DXGI_FORMAT_NV12 && td.Format != DXGI_FORMAT_P010 &&
        td.Format != DXGI_FORMAT_P016) return false;

    // Keep a single renderer-owned RGB texture and video processor per format/size.
    if (!s.processor || s.width != width || s.height != height || s.format != td.Format) {
        s.rgbBitmap.Reset(); s.output.Reset(); s.rgb.Reset();
        s.processor.Reset(); s.enumerator.Reset();
        s.hasFrame = false;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {30, 1};
        content.OutputFrameRate = {30, 1};
        content.InputWidth = content.OutputWidth = width;
        content.InputHeight = content.OutputHeight = height;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(s.videoDevice->CreateVideoProcessorEnumerator(&content, &s.enumerator))) return false;
        UINT support = 0;
        if (FAILED(s.enumerator->CheckVideoProcessorFormat(td.Format, &support)) ||
            !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) return false;
        if (FAILED(s.enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &support)) ||
            !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) return false;
        if (FAILED(s.videoDevice->CreateVideoProcessor(s.enumerator.Get(), 0, &s.processor))) return false;
        D3D11_TEXTURE2D_DESC rgb{};
        rgb.Width = width; rgb.Height = height;
        rgb.MipLevels = rgb.ArraySize = 1;
        rgb.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rgb.SampleDesc.Count = 1;
        rgb.Usage = D3D11_USAGE_DEFAULT;
        rgb.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(s.device->CreateTexture2D(&rgb, nullptr, &s.rgb))) return false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(s.videoDevice->CreateVideoProcessorOutputView(s.rgb.Get(),
            s.enumerator.Get(), &outputDesc, &s.output))) return false;
        ComPtr<IDXGISurface> rgbSurface;
        if (FAILED(s.rgb.As(&rgbSurface))) return false;
        auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        if (FAILED(s.d2d->CreateBitmapFromDxgiSurface(rgbSurface.Get(), &props, &s.rgbBitmap))) return false;
        s.width = width; s.height = height; s.format = td.Format;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputDesc.Texture2D.MipSlice = 0;
    inputDesc.Texture2D.ArraySlice = slice;
    ComPtr<ID3D11VideoProcessorInputView> input;
    if (FAILED(s.videoDevice->CreateVideoProcessorInputView(source, s.enumerator.Get(),
        &inputDesc, &input))) return false;
    RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    s.videoContext->VideoProcessorSetStreamSourceRect(s.processor.Get(), 0, TRUE, &rect);
    s.videoContext->VideoProcessorSetStreamDestRect(s.processor.Get(), 0, TRUE, &rect);
    s.videoContext->VideoProcessorSetStreamFrameFormat(s.processor.Get(), 0,
        D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    // Legacy color-space defaults: studio-range YUV, BT.709 for HD, BT.601 for SD.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inSpace{};
    inSpace.YCbCr_Matrix = (width >= 1280 || height > 576) ? 1 : 0;
    inSpace.Nominal_Range = 1;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outSpace{};
    outSpace.RGB_Range = 0;
    outSpace.Nominal_Range = 2;
    s.videoContext->VideoProcessorSetStreamColorSpace(s.processor.Get(), 0, &inSpace);
    s.videoContext->VideoProcessorSetOutputColorSpace(s.processor.Get(), &outSpace);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    if (FAILED(s.videoContext->VideoProcessorBlt(s.processor.Get(), s.output.Get(), 0, 1, &stream))) return false;
    // The decoder lease cannot be returned until the GPU has completed the blit.
    s.context->End(s.completed.Get());
    s.context->Flush();
    HRESULT hr;
    do {
        hr = s.context->GetData(s.completed.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE) Sleep(0);
    } while (hr == S_FALSE);
    s.hasFrame = hr == S_OK;
    return s.hasFrame;
}

bool CPlayerViewD3D11::PrepareHardwareFrame(ID3D11Texture2D* texture, UINT slice,
                                             UINT width, UINT height) {
    return ProcessFrame(texture, slice, width, height);
}

bool CPlayerViewD3D11::PrepareSoftwareFrame(const FrameRenderingData& data) {
    auto& s = *m_state;
    if (!data.image || !data.image[0] || !data.image[1] || !data.image[2] ||
        data.width <= 0 || data.height <= 0 || (data.width & 1) || (data.height & 1) ||
        data.pitch[0] < data.width || data.pitch[1] < data.width / 2 ||
        data.pitch[2] < data.width / 2) return false;
    const UINT w = static_cast<UINT>(data.width), h = static_cast<UINT>(data.height);
    D3D11_TEXTURE2D_DESC desc{};
    if (s.softwareNV12) s.softwareNV12->GetDesc(&desc);
    if (!s.softwareNV12 || desc.Width != w || desc.Height != h) {
        s.softwareNV12.Reset();
        desc = {};
        desc.Width = w; desc.Height = h;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(s.device->CreateTexture2D(&desc, nullptr, &s.softwareNV12))) return false;
    }
    const size_t yBytes = size_t(w) * h;
    s.softwareBytes.resize(yBytes + yBytes / 2);
    BYTE* y = s.softwareBytes.data();
    BYTE* uv = y + yBytes;
    for (UINT row = 0; row < h; ++row)
        memcpy(y + size_t(row) * w, data.image[0] + size_t(row) * data.pitch[0], w);
    for (UINT row = 0; row < h / 2; ++row)
        for (UINT col = 0; col < w / 2; ++col) {
            uv[size_t(row) * w + 2 * col] = data.image[1][size_t(row) * data.pitch[1] + col];
            uv[size_t(row) * w + 2 * col + 1] = data.image[2][size_t(row) * data.pitch[2] + col];
        }
    s.context->UpdateSubresource(s.softwareNV12.Get(), 0, nullptr, y, w, 0);
    return ProcessFrame(s.softwareNV12.Get(), 0, w, h);
}

void CPlayerViewD3D11::updateFrame() {
    FrameRenderingData data{};
    auto* decoder = GetDocument()->getFrameDecoder();
    if (!decoder || !decoder->getFrameRenderingData(&data)) return;
    CSingleLock lock(&m_csFrame, TRUE);
    auto& s = *m_state;
    s.hasFrame = false;
    if (data.width <= 0 || data.height <= 0) return;
    s.aspectNum = data.aspectNum > 0 ? data.aspectNum : 1;
    s.aspectDen = data.aspectDen > 0 ? data.aspectDen : 1;
    if (data.d3d11Texture)
        PrepareHardwareFrame(data.d3d11Texture, data.d3d11Subresource,
            static_cast<UINT>(data.width), static_cast<UINT>(data.height));
    else
        PrepareSoftwareFrame(data);
}

void CPlayerViewD3D11::RenderFrame() {
    CSingleLock lock(&m_csFrame, TRUE);
    auto& s = *m_state;
    if (!s.target || !s.swapChain) return;
    s.d2d->SetTarget(s.target.Get());
    s.d2d->BeginDraw();
    s.d2d->SetTransform(D2D1::Matrix3x2F::Identity());
    s.d2d->Clear(D2D1::ColorF(D2D1::ColorF::Black));
    const auto size = s.d2d->GetSize();
    D2D1_RECT_F viewport{};
    if (s.hasFrame && s.rgbBitmap && size.width > 0 && size.height > 0) {
        const bool rotated = GetDocument()->isOrientationUpend();
        const bool mx = GetDocument()->isOrientationMirrorx();
        const bool my = GetDocument()->isOrientationMirrory();
        const float pixelAspect = float(s.aspectNum) / float(s.aspectDen);
        const float ratio = rotated ? float(s.height) / (s.width * pixelAspect)
                                    : (s.width * pixelAspect) / float(s.height);
        const float dw = (std::min)(size.width, size.height * ratio);
        const float dh = dw / ratio;
        const float cx = size.width * .5f, cy = size.height * .5f;
        viewport = D2D1::RectF(cx - dw * .5f, cy - dh * .5f,
                                cx + dw * .5f, cy + dh * .5f);
        // OrientationUpend in the original code rotates UVs by 90 degrees.
        // Transform around the source center, then mirror in output axes.
        const float sx = (rotated ? dh : dw) / float(s.width);
        const float sy = (rotated ? dw : dh) / float(s.height);
        auto transform = D2D1::Matrix3x2F::Translation(-float(s.width) / 2, -float(s.height) / 2) *
            D2D1::Matrix3x2F::Scale(sx, sy) *
            D2D1::Matrix3x2F::Rotation(rotated ? 90.f : 0.f) *
            D2D1::Matrix3x2F::Scale(mx ? -1.f : 1.f, my ? -1.f : 1.f) *
            D2D1::Matrix3x2F::Translation(cx, cy);
        s.d2d->SetTransform(transform);
        s.d2d->DrawBitmap(s.rgbBitmap.Get(),
            D2D1::RectF(0, 0, float(s.width), float(s.height)));
        s.d2d->SetTransform(D2D1::Matrix3x2F::Identity());
    }
    const std::wstring subtitle = GetDocument()->getSubtitle();
    if (!subtitle.empty()) {
        const float fontSize = (std::max)(9.f, (std::max)(viewport.right - viewport.left,
                                                           viewport.bottom - viewport.top) / 60.f);
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(s.writeFactory->CreateTextLayout(subtitle.c_str(),
            static_cast<UINT32>(subtitle.size()), s.textFormat.Get(),
            (std::max)(1.f, viewport.right - viewport.left),
            (std::max)(1.f, viewport.bottom - viewport.top), &layout))) {
            layout->SetFontSize(fontSize, DWRITE_TEXT_RANGE{0, static_cast<UINT32>(subtitle.size())});
            const float x = viewport.left;
            const float y = viewport.top;
            s.d2d->DrawTextLayout(D2D1::Point2F(x + 1, y + 1), layout.Get(), s.black.Get());
            s.d2d->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), s.white.Get());
        }
    }
    const HRESULT hr = s.d2d->EndDraw();
    s.d2d->SetTarget(nullptr);
    if (SUCCEEDED(hr)) s.swapChain->Present(1, 0);
}
void CPlayerViewD3D11::ClearFrame() {
    CSingleLock lock(&m_csFrame, TRUE);
    m_state->hasFrame = false;
    // RenderFrame acquires the same lock; clear is displayed by the caller.
}

void CPlayerViewD3D11::OnDraw(CDC*) { RenderFrame(); }
void CPlayerViewD3D11::OnPaint() { CPaintDC dc(this); RenderFrame(); }
void CPlayerViewD3D11::OnSize(UINT type, int cx, int cy) {
    CView::OnSize(type, cx, cy);
    if (m_state && m_state->swapChain && cx > 0 && cy > 0) {
        CSingleLock lock(&m_csFrame, TRUE);
        ResizeSwapChain(cx, cy);
    }
    Invalidate(FALSE);
}
BOOL CPlayerViewD3D11::OnEraseBkgnd(CDC*) { return TRUE; }
LRESULT CPlayerViewD3D11::DrawFrame(WPARAM, LPARAM generation) {
    // Contract: updateFrame() for this generation has completed before this notification.
    Invalidate(FALSE);
    UpdateWindow();
    GetDocument()->getFrameDecoder()->finishedDisplayingFrame(
        static_cast<unsigned int>(generation), IFrameDecoder::FINALIZE_DISPLAY);
    return 0;
}
BOOL CPlayerViewD3D11::OnWndMsg(UINT message, WPARAM wp, LPARAM lp, LRESULT* result) {
    if (message == WM_PAINT) { OnPaint(); if (result) *result = 0; return TRUE; }
    return __super::OnWndMsg(message, wp, lp, result);
}
void CPlayerViewD3D11::OnDropFiles(HDROP drop) {
    GetDocument()->OnDropFiles(drop);
    CView::OnDropFiles(drop);
}
void CPlayerViewD3D11::OnEditPaste() {
    const auto text = GetClipboardText();
    if (!text.empty()) GetDocument()->OnEditPaste(text);
}

void CPlayerViewD3D11::OnEditCopy() {
    CSingleLock lock(&m_csFrame, TRUE);
    auto& s = *m_state;
    if (!s.hasFrame || !s.rgb) return;
    D3D11_TEXTURE2D_DESC desc{};
    s.rgb->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(s.device->CreateTexture2D(&desc, nullptr, &staging))) return;
    s.context->CopyResource(staging.Get(), s.rgb.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(s.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
    const bool rotated = GetDocument()->isOrientationUpend();
    const bool mx = GetDocument()->isOrientationMirrorx();
    const bool my = GetDocument()->isOrientationMirrory();
    const UINT outW = rotated ? s.height : s.width;
    const UINT outH = rotated ? s.width : s.height;
    const size_t stride = size_t(outW) * 4;
    const size_t bytes = stride * outH;
    HGLOBAL memory = (bytes <= (std::numeric_limits<DWORD>::max)() - sizeof(BITMAPINFOHEADER))
        ? GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bytes) : nullptr;
    if (memory) {
        auto* p = static_cast<BYTE*>(GlobalLock(memory));
        if (p) {
            BITMAPINFOHEADER header{};
            header.biSize = sizeof(header);
            header.biWidth = outW;
            header.biHeight = outH;
            header.biPlanes = 1;
            header.biBitCount = 32;
            header.biCompression = BI_RGB;
            header.biSizeImage = static_cast<DWORD>(bytes);
            memcpy(p, &header, sizeof(header));
            BYTE* dst = p + sizeof(header);
            for (UINT y = 0; y < outH; ++y)
                for (UINT x = 0; x < outW; ++x) {
                    UINT sx = rotated ? y : x;
                    UINT sy = rotated ? (s.height - 1 - x) : y;
                    if (mx) sx = s.width - 1 - sx;
                    if (my) sy = s.height - 1 - sy;
                    memcpy(dst + size_t(outH - 1 - y) * stride + x * 4,
                        static_cast<const BYTE*>(map.pData) + size_t(sy) * map.RowPitch + sx * 4, 4);
                }
            GlobalUnlock(memory);
        } else { GlobalFree(memory); memory = nullptr; }
    }
    s.context->Unmap(staging.Get(), 0);
    if (!memory) return;
    if (!OpenClipboard()) { GlobalFree(memory); return; }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, memory)) GlobalFree(memory);
    CloseClipboard();
}
