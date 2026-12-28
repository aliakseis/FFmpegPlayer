#pragma once
#include <afxwin.h>
#include <afxmt.h>
#include <memory>
#include <vector>

class CPlayerDoc;
class FrameListenerD3D11;

class CPlayerViewD3D11 : public CView {
protected:
    CPlayerViewD3D11();
    DECLARE_DYNCREATE(CPlayerViewD3D11)
public:
    ~CPlayerViewD3D11() override;
    CPlayerDoc* GetDocument() const;
    void updateFrame();
    BOOL PreCreateWindow(CREATESTRUCT& cs) override;
    void OnDraw(CDC* dc) override;
    BOOL OnWndMsg(UINT message, WPARAM wp, LPARAM lp, LRESULT* result) override;
protected:
    afx_msg int OnCreate(LPCREATESTRUCT cs);
    afx_msg void OnPaint();
    afx_msg void OnSize(UINT type, int cx, int cy);
    afx_msg BOOL OnEraseBkgnd(CDC*);
    afx_msg void OnDropFiles(HDROP);
    afx_msg void OnEditPaste();
    afx_msg void OnEditCopy();
    afx_msg LRESULT DrawFrame(WPARAM, LPARAM generation);
    DECLARE_MESSAGE_MAP()
private:
    struct State;
    std::unique_ptr<State> m_state;
    std::unique_ptr<FrameListenerD3D11> m_frameListener;
    CCriticalSection m_csFrame;
    bool CreateDeviceAndSwapChain();
    bool PrepareHardwareFrame(struct ID3D11Texture2D* texture, unsigned int slice,
                              unsigned int width, unsigned int height);
    bool PrepareSoftwareFrame(const struct FrameRenderingData& data);
    bool ProcessFrame(struct ID3D11Texture2D* texture, unsigned int slice,
                      unsigned int width, unsigned int height);
    void RenderFrame();
    void ResizeSwapChain(int width, int height);
    void ClearFrame();
};
