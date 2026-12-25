#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <wrl/client.h>
#include <d3d11.h>
#include <dxgi.h>

class CPlayerDoc;
struct IFrameListener;

// Direct3D 11 renderer. D3D11VA frames are sampled directly from the decoder's
// texture array; software-decoded frames retain the planar upload fallback.
class CPlayerViewD3D11 : public CView
{
    DECLARE_DYNCREATE(CPlayerViewD3D11)
    friend class FrameListenerD3D11;

protected:
    CPlayerViewD3D11();
    virtual ~CPlayerViewD3D11();

public:
    CPlayerDoc* GetDocument() const;
    void updateFrame();
    BOOL PreCreateWindow(CREATESTRUCT& cs) override;
    void OnDraw(CDC* pDC) override;

protected:
    DECLARE_MESSAGE_MAP()
    afx_msg int OnCreate(LPCREATESTRUCT lpCreateStruct);
    afx_msg void OnPaint();
    afx_msg void OnSize(UINT nType, int cx, int cy);
    afx_msg BOOL OnEraseBkgnd(CDC* pDC);
    afx_msg LRESULT DrawFrame(WPARAM wParam, LPARAM lParam);
    afx_msg void OnDropFiles(HDROP hDropInfo);
    afx_msg void OnEditPaste();
    afx_msg void OnEditCopy();
    BOOL OnWndMsg(UINT message, WPARAM wParam, LPARAM lParam,
        LRESULT* pResult) override;

private:
    bool CreateDeviceAndSwapChain();
    bool CreateShaders();
    bool CreateVideoTextures(UINT width, UINT height);
    bool CreateHardwareViews(ID3D11Texture2D* texture, UINT arraySlice, DXGI_FORMAT format,
        UINT visibleWidth, UINT visibleHeight);
    void ReleaseVideoTextures();
    void ResizeSwapChain(int width, int height);
    void RenderFrame();
    void ClearFrame();
    void UpdateSubtitleTexture(const std::wstring& subtitle, int width, int height,
        const D3D11_VIEWPORT& videoViewport);
    bool CopyHardwareFrameToCpu();

    std::unique_ptr<IFrameListener> m_frameListener;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<IDXGISwapChain> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_renderTarget;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vertexShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_pixelShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_overlayPixelShader;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> m_inputLayout;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_alphaBlend;
    Microsoft::WRL::ComPtr<ID3D11Query> m_frameCompleteQuery;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_yTexture, m_uTexture, m_vTexture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_yView, m_uView, m_vView, m_uvView;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hwTexture;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_vertexBuffer;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_constantBuffer;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_subtitleTexture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_subtitleView;
    UINT m_videoWidth = 0;
    UINT m_videoHeight = 0;
    // Visible frame dimensions can be smaller than the aligned D3D11VA texture.
    float m_hwUvScaleX = 1.f;
    float m_hwUvScaleY = 1.f;
    int m_aspectNum = 1;
    int m_aspectDen = 1;
    bool m_hasFrame = false;
    bool m_isHardwareFrame = false;
    void* m_frameLease = nullptr;
    DXGI_FORMAT m_hwFormat = DXGI_FORMAT_UNKNOWN;
    UINT m_hwArraySlice = 0;
    int m_subtitleTextureWidth = 0;
    int m_subtitleTextureHeight = 0;
    D3D11_VIEWPORT m_subtitleViewportCache{};
    std::wstring m_cachedSubtitle;
    std::vector<uint8_t> m_yData, m_uData, m_vData;
    CCriticalSection m_csFrame;
};
