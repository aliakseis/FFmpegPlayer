#include "stdafx.h"
#include "Player.h"
#include "PlayerDoc.h"
#include "PlayerViewD3D11.h"
#include "GetClipboardText.h"
#include "decoderinterface.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <limits>
#include <cstring>

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

enum { WM_DRAW_FRAME_D3D11 = WM_USER + 111 };

namespace
{
struct Vertex { float x, y, u, v; };
struct VideoConstants { float uvTransform[4]; };

const char* g_shader = R"(
Texture2D YTex : register(t0);
Texture2D UTex : register(t1);
Texture2D VTex : register(t2);
SamplerState LinearSampler : register(s0);
cbuffer VideoCB : register(b0) { float4 uvTransform; };
struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut VSMain(VSIn i) { VSOut o; o.pos=float4(i.pos,0,1); o.uv=i.uv; return o; }
float4 PSMain(VSOut i) : SV_TARGET {
    float2 uv = i.uv * uvTransform.xy + uvTransform.zw;
    float y = YTex.Sample(LinearSampler, uv).r;
    float u = UTex.Sample(LinearSampler, uv).r - 0.5;
    float v = VTex.Sample(LinearSampler, uv).r - 0.5;
    y = 1.16438356 * (y - 0.0625);
    return float4(saturate(y + 1.59602678*v),
                  saturate(y - 0.39176229*u - 0.81296764*v),
                  saturate(y + 2.01723214*u), 1.0);
}
)";
}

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

CPlayerViewD3D11::CPlayerViewD3D11()
    : m_frameListener(new FrameListenerD3D11(this))
{
}

CPlayerViewD3D11::~CPlayerViewD3D11()
{
    if (m_pDocument && GetDocument()->getFrameDecoder())
        GetDocument()->getFrameDecoder()->setFrameListener(nullptr);
}

CPlayerDoc* CPlayerViewD3D11::GetDocument() const
{
    ASSERT(m_pDocument->IsKindOf(RUNTIME_CLASS(CPlayerDoc)));
    return static_cast<CPlayerDoc*>(m_pDocument);
}

BOOL CPlayerViewD3D11::PreCreateWindow(CREATESTRUCT& cs)
{
    cs.style &= ~WS_BORDER;
    cs.dwExStyle &= ~WS_EX_CLIENTEDGE;
    return CView::PreCreateWindow(cs);
}

int CPlayerViewD3D11::OnCreate(LPCREATESTRUCT createStruct)
{
    if (CView::OnCreate(createStruct) == -1)
        return -1;

    if (!CreateDeviceAndSwapChain() || !CreateShaders())
        return -1;

    auto* decoder = GetDocument()->getFrameDecoder();
    decoder->setFrameListener(m_frameListener.get());
    decoder->setNativeWindowHandle(m_hWnd);
    // Ask the decoder for CPU-visible YUV420P frames. Its existing DXVA2
    // decoder remains enabled and will read back only when necessary.
    decoder->SetFrameFormat(IFrameDecoder::PIX_FMT_YUV420P, false);
    DragAcceptFiles();
    return 0;
}

bool CPlayerViewD3D11::CreateDeviceAndSwapChain()
{
    RECT rc{};
    GetClientRect(&rc);
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = std::max<LONG>(1, rc.right - rc.left);
    desc.BufferDesc.Height = std::max<LONG>(1, rc.bottom - rc.top);
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferDesc.RefreshRate.Numerator = 0;
    desc.BufferDesc.RefreshRate.Denominator = 1;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.OutputWindow = m_hWnd;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT flags = 0;
#ifdef _DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                   D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL obtained{};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &desc,
        &m_swapChain, &m_device, &obtained, &m_context);
    if (hr == E_INVALIDARG) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            flags, levels + 1, ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &desc,
            &m_swapChain, &m_device, &obtained, &m_context);
    }
    if (FAILED(hr)) {
        // Debug runtimes are not installed on every target machine.
        flags &= ~D3D11_CREATE_DEVICE_DEBUG;
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            flags, levels + 1, ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &desc,
            &m_swapChain, &m_device, &obtained, &m_context);
    }
    if (FAILED(hr)) return false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) return false;
    hr = m_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &m_renderTarget);
    return SUCCEEDED(hr);
}

bool CPlayerViewD3D11::CreateShaders()
{
    Microsoft::WRL::ComPtr<ID3DBlob> vs, ps, errors;
    HRESULT hr = D3DCompile(g_shader, strlen(g_shader), nullptr, nullptr, nullptr,
        "VSMain", "vs_4_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, &vs, &errors);
    if (FAILED(hr)) return false;
    hr = D3DCompile(g_shader, strlen(g_shader), nullptr, nullptr, nullptr,
        "PSMain", "ps_4_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, &ps, &errors);
    if (FAILED(hr)) return false;
    if (FAILED(m_device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vertexShader)) ||
        FAILED(m_device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &m_pixelShader)))
        return false;

    D3D11_INPUT_ELEMENT_DESC elements[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 }
    };
    if (FAILED(m_device->CreateInputLayout(elements, ARRAYSIZE(elements),
        vs->GetBufferPointer(), vs->GetBufferSize(), &m_inputLayout))) return false;

    const Vertex vertices[] = {
        { -1.f, -1.f, 0.f, 1.f }, { -1.f, 1.f, 0.f, 0.f },
        { 1.f, -1.f, 1.f, 1.f }, { 1.f, 1.f, 1.f, 0.f }
    };
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(vertices); bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init{}; init.pSysMem = vertices;
    if (FAILED(m_device->CreateBuffer(&bd, &init, &m_vertexBuffer))) return false;

    bd = {}; bd.ByteWidth = sizeof(VideoConstants); bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(m_device->CreateBuffer(&bd, nullptr, &m_constantBuffer))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(m_device->CreateSamplerState(&sd, &m_sampler));
}

void CPlayerViewD3D11::ReleaseVideoTextures()
{
    m_yView.Reset(); m_uView.Reset(); m_vView.Reset();
    m_yTexture.Reset(); m_uTexture.Reset(); m_vTexture.Reset();
    m_videoWidth = m_videoHeight = 0;
    m_hasFrame = false;
    m_yData.clear(); m_uData.clear(); m_vData.clear();
}

bool CPlayerViewD3D11::CreateVideoTextures(UINT width, UINT height)
{
    ReleaseVideoTextures();
    if (!width || !height || width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || (width & 1) || (height & 1)) return false;
    auto createPlane = [this](UINT w, UINT h, Microsoft::WRL::ComPtr<ID3D11Texture2D>& tex,
                              Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &tex))) return false;
        return SUCCEEDED(m_device->CreateShaderResourceView(tex.Get(), nullptr, &srv));
    };
    if (!createPlane(width, height, m_yTexture, m_yView) ||
        !createPlane(width / 2, height / 2, m_uTexture, m_uView) ||
        !createPlane(width / 2, height / 2, m_vTexture, m_vView)) {
        ReleaseVideoTextures(); return false;
    }
    m_videoWidth = width; m_videoHeight = height;
    return true;
}

void CPlayerViewD3D11::updateFrame()
{
    FrameRenderingData data{};
    if (!GetDocument()->getFrameDecoder()->getFrameRenderingData(&data) ||
        !data.image || !data.image[0] || !data.image[1] || !data.image[2] ||
        data.width <= 0 || data.height <= 0 || (data.width & 1) || (data.height & 1))
        return;

    CSingleLock lock(&m_csFrame, TRUE);
    if (!m_device) return;
    if (m_videoWidth != static_cast<UINT>(data.width) || m_videoHeight != static_cast<UINT>(data.height)) {
        if (!CreateVideoTextures(data.width, data.height)) return;
    }
    const UINT w = static_cast<UINT>(data.width), h = static_cast<UINT>(data.height);
    if (data.pitch[0] <= 0 || data.pitch[1] <= 0 || data.pitch[2] <= 0)
        return;
    m_yData.resize(static_cast<size_t>(w) * h);
    m_uData.resize(static_cast<size_t>(w / 2) * (h / 2));
    m_vData.resize(static_cast<size_t>(w / 2) * (h / 2));
    for (UINT row = 0; row < h; ++row)
        memcpy(m_yData.data() + static_cast<size_t>(row) * w, data.image[0] + static_cast<size_t>(row) * data.pitch[0], w);
    for (UINT row = 0; row < h / 2; ++row) {
        memcpy(m_uData.data() + static_cast<size_t>(row) * (w / 2), data.image[1] + static_cast<size_t>(row) * data.pitch[1], w / 2);
        memcpy(m_vData.data() + static_cast<size_t>(row) * (w / 2), data.image[2] + static_cast<size_t>(row) * data.pitch[2], w / 2);
    }
    m_context->UpdateSubresource(m_yTexture.Get(), 0, nullptr, data.image[0], static_cast<UINT>(data.pitch[0]), 0);
    m_context->UpdateSubresource(m_uTexture.Get(), 0, nullptr, data.image[1], static_cast<UINT>(data.pitch[1]), 0);
    m_context->UpdateSubresource(m_vTexture.Get(), 0, nullptr, data.image[2], static_cast<UINT>(data.pitch[2]), 0);
    m_aspectNum = data.aspectNum > 0 ? data.aspectNum : 1;
    m_aspectDen = data.aspectDen > 0 ? data.aspectDen : 1;
    m_hasFrame = true;
}

void CPlayerViewD3D11::ResizeSwapChain(int width, int height)
{
    if (!m_swapChain || width <= 0 || height <= 0) return;
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_renderTarget.Reset();
    if (SUCCEEDED(m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
        if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))))
            m_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &m_renderTarget);
    }
}

void CPlayerViewD3D11::ClearFrame()
{
    if (!m_context || !m_renderTarget) return;
    const float black[] = { 0.f, 0.f, 0.f, 1.f };
    m_context->OMSetRenderTargets(1, m_renderTarget.GetAddressOf(), nullptr);
    m_context->ClearRenderTargetView(m_renderTarget.Get(), black);
    m_swapChain->Present(1, 0);
}

void CPlayerViewD3D11::RenderFrame()
{
    if (!m_context || !m_renderTarget || !m_swapChain) return;
    CSingleLock lock(&m_csFrame, TRUE);
    if (!m_hasFrame || !m_videoWidth || !m_videoHeight) { ClearFrame(); return; }

    CRect rc; GetClientRect(&rc);
    const float cw = static_cast<float>((std::max)(1, rc.Width()));
    const float ch = static_cast<float>((std::max)(1, rc.Height()));
    float vw = static_cast<float>(m_videoWidth), vh = static_cast<float>(m_videoHeight);
    float ar = (vw * m_aspectNum) / (vh * m_aspectDen);
    const bool rotated = GetDocument()->isOrientationUpend();
    if (rotated) { std::swap(vw, vh); ar = 1.f / ar; }
    float dw = cw, dh = dw / ar;
    if (dh > ch) { dh = ch; dw = dh * ar; }
    D3D11_VIEWPORT vp{};
    vp.Width = dw; vp.Height = dh; vp.TopLeftX = (cw - dw) * .5f; vp.TopLeftY = (ch - dh) * .5f; vp.MinDepth = 0; vp.MaxDepth = 1;
    m_context->OMSetRenderTargets(1, m_renderTarget.GetAddressOf(), nullptr);
    const float black[] = { 0.f, 0.f, 0.f, 1.f };
    m_context->ClearRenderTargetView(m_renderTarget.Get(), black);
    m_context->RSSetViewports(1, &vp);
    UINT stride = sizeof(Vertex), offset = 0;
    ID3D11Buffer* vb = m_vertexBuffer.Get();
    m_context->IASetInputLayout(m_inputLayout.Get());
    m_context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_context->VSSetShader(m_vertexShader.Get(), nullptr, 0);
    m_context->PSSetShader(m_pixelShader.Get(), nullptr, 0);

    // Transform texture coordinates rather than geometry so aspect fitting stays
    // independent of rotation and mirroring.
    const bool mx = GetDocument()->isOrientationMirrorx();
    const bool my = GetDocument()->isOrientationMirrory();
    Vertex vertices[] = {
        { -1.f, -1.f, 0.f, 1.f }, { -1.f, 1.f, 0.f, 0.f },
        { 1.f, -1.f, 1.f, 1.f }, { 1.f, 1.f, 1.f, 0.f }
    };
    for (auto& vertex : vertices) {
        float u = vertex.u, v = vertex.v;
        if (rotated) { const float oldU = u; u = v; v = 1.f - oldU; }
        if (mx) u = 1.f - u;
        if (my) v = 1.f - v;
        vertex.u = u; vertex.v = v;
    }
    m_context->UpdateSubresource(m_vertexBuffer.Get(), 0, nullptr, vertices, 0, 0);
    VideoConstants cb{ { 1.f, 1.f, 0.f, 0.f } };
    m_context->UpdateSubresource(m_constantBuffer.Get(), 0, nullptr, &cb, 0, 0);
    ID3D11Buffer* cbuffer = m_constantBuffer.Get();
    m_context->PSSetConstantBuffers(0, 1, &cbuffer);
    ID3D11ShaderResourceView* srvs[] = { m_yView.Get(), m_uView.Get(), m_vView.Get() };
    m_context->PSSetShaderResources(0, 3, srvs);
    ID3D11SamplerState* sampler = m_sampler.Get();
    m_context->PSSetSamplers(0, 1, &sampler);
    m_context->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrvs[] = { nullptr, nullptr, nullptr };
    m_context->PSSetShaderResources(0, 3, nullSrvs);
    m_swapChain->Present(1, 0);
}

void CPlayerViewD3D11::OnDraw(CDC*) { RenderFrame(); }
void CPlayerViewD3D11::OnPaint() { CPaintDC dc(this); RenderFrame(); }
void CPlayerViewD3D11::OnSize(UINT type, int cx, int cy)
{
    CView::OnSize(type, cx, cy);
    if (m_swapChain && cx > 0 && cy > 0) { CSingleLock lock(&m_csFrame, TRUE); ResizeSwapChain(cx, cy); }
    Invalidate(FALSE);
}
BOOL CPlayerViewD3D11::OnEraseBkgnd(CDC*) { return TRUE; }
LRESULT CPlayerViewD3D11::DrawFrame(WPARAM, LPARAM generation)
{
    Invalidate(FALSE);
    UpdateWindow();
    GetDocument()->getFrameDecoder()->finishedDisplayingFrame(static_cast<unsigned int>(generation), IFrameDecoder::FINALIZE_DISPLAY);
    return 0;
}
BOOL CPlayerViewD3D11::OnWndMsg(UINT message, WPARAM wParam, LPARAM lParam, LRESULT* result)
{
    if (message == WM_PAINT) { OnPaint(); if (result) *result = 0; return TRUE; }
    return __super::OnWndMsg(message, wParam, lParam, result);
}
void CPlayerViewD3D11::OnDropFiles(HDROP drop) { GetDocument()->OnDropFiles(drop); CView::OnDropFiles(drop); }
void CPlayerViewD3D11::OnEditPaste()
{
    const auto text = GetClipboardText();
    if (!text.empty()) GetDocument()->OnEditPaste(text);
}
void CPlayerViewD3D11::OnEditCopy()
{
    CSingleLock lock(&m_csFrame, TRUE);
    if (!m_hasFrame || m_yData.empty() || m_uData.empty() || m_vData.empty())
        return;

    const bool rotated = GetDocument()->isOrientationUpend();
    const bool mirrorX = GetDocument()->isOrientationMirrorx();
    const bool mirrorY = GetDocument()->isOrientationMirrory();
    const UINT outW = rotated ? m_videoHeight : m_videoWidth;
    const UINT outH = rotated ? m_videoWidth : m_videoHeight;
    const SIZE_T stride = static_cast<SIZE_T>(outW) * 4;
    const SIZE_T pixelBytes = stride * outH;
    if (pixelBytes > (std::numeric_limits<SIZE_T>::max)() - sizeof(BITMAPINFOHEADER) ||
        pixelBytes > (std::numeric_limits<DWORD>::max)())
        return;

    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixelBytes);
    if (!memory) return;
    auto* bytes = static_cast<BYTE*>(GlobalLock(memory));
    if (!bytes) { GlobalFree(memory); return; }
    auto* header = reinterpret_cast<BITMAPINFOHEADER*>(bytes);
    *header = {};
    header->biSize = sizeof(BITMAPINFOHEADER);
    header->biWidth = static_cast<LONG>(outW);
    header->biHeight = static_cast<LONG>(outH); // bottom-up DIB
    header->biPlanes = 1;
    header->biBitCount = 32;
    header->biCompression = BI_RGB;
    header->biSizeImage = static_cast<DWORD>(pixelBytes);
    BYTE* pixels = bytes + sizeof(BITMAPINFOHEADER);

    for (UINT oy = 0; oy < outH; ++oy) {
        BYTE* dst = pixels + static_cast<SIZE_T>(outH - 1 - oy) * stride;
        for (UINT ox = 0; ox < outW; ++ox) {
            UINT sx = rotated ? oy : ox;
            UINT sy = rotated ? (m_videoHeight - 1 - ox) : oy;
            if (mirrorX) sx = m_videoWidth - 1 - sx;
            if (mirrorY) sy = m_videoHeight - 1 - sy;
            const int yy = m_yData[static_cast<size_t>(sy) * m_videoWidth + sx];
            const size_t chroma = static_cast<size_t>(sy / 2) * (m_videoWidth / 2) + sx / 2;
            const float y = 1.16438356f * (yy - 16.f);
            const float u = static_cast<float>(m_uData[chroma]) - 128.f;
            const float v = static_cast<float>(m_vData[chroma]) - 128.f;
            const BYTE r = static_cast<BYTE>(std::clamp(y + 1.59602678f * v, 0.f, 255.f));
            const BYTE g = static_cast<BYTE>(std::clamp(y - 0.39176229f * u - 0.81296764f * v, 0.f, 255.f));
            const BYTE b = static_cast<BYTE>(std::clamp(y + 2.01723214f * u, 0.f, 255.f));
            dst[ox * 4 + 0] = b; dst[ox * 4 + 1] = g; dst[ox * 4 + 2] = r; dst[ox * 4 + 3] = 0;
        }
    }
    GlobalUnlock(memory);
    if (!OpenClipboard())//m_hWnd)) 
    { 
        GlobalFree(memory); return; 
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, memory)) GlobalFree(memory);
    CloseClipboard();
}

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
