#pragma once

#include <memory>
#include <mutex>
#include <vector>
#include <wrl/client.h>
#include <d3d11.h>
#include <dxgi.h>

class CPlayerDoc;
struct IFrameListener;

// Direct3D 11 renderer. The decoder continues to own frame lifetime; this
// view uploads the decoded planar YUV frame before acknowledging it.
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
    BOOL OnWndMsg(UINT message, WPARAM wParam, LPARAM lParam, LRESULT* pResult) override;

private:
    bool CreateDeviceAndSwapChain();
    bool CreateShaders();
    bool CreateVideoTextures(UINT width, UINT height);
    void ReleaseVideoTextures();
    void ResizeSwapChain(int width, int height);
    void RenderFrame();
    void ClearFrame();

    std::unique_ptr<IFrameListener> m_frameListener;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<IDXGISwapChain> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_renderTarget;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vertexShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_pixelShader;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> m_inputLayout;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_yTexture, m_uTexture, m_vTexture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_yView, m_uView, m_vView;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_vertexBuffer;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_constantBuffer;
    UINT m_videoWidth = 0;
    UINT m_videoHeight = 0;
    int m_aspectNum = 1;
    int m_aspectDen = 1;
    bool m_hasFrame = false;
    std::vector<uint8_t> m_yData, m_uData, m_vData;
    CCriticalSection m_csFrame;
};
