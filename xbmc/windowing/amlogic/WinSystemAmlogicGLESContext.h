/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "WinSystemAmlogic.h"
#include "cores/VideoPlayer/VideoRenderers/FrameBufferObject.h"
#include "rendering/gles/GuiCompositeShaderGLES.h"
#include "rendering/gles/RenderSystemGLES.h"
#include "utils/EGLUtils.h"
#include "utils/GlobalsHandling.h"
#include "utils/StreamDetails.h"

#include <atomic>
#include <chrono>
#include <mutex>

class CGUIWindow;

namespace OVERLAY
{
class COverlay;
struct SRenderState;
} // namespace OVERLAY

namespace KODI
{
namespace WINDOWING
{
namespace AML
{

class CWinSystemAmlogicGLESContext : public CWinSystemAmlogic, public CRenderSystemGLES
{
public:
  CWinSystemAmlogicGLESContext();
  ~CWinSystemAmlogicGLESContext() override;

  using CWinSystemAmlogic::Register;
  static void Register();
  static std::unique_ptr<CWinSystemBase> CreateWinSystem();

  // Implementation of CWinSystemBase via CWinSystemAmlogic
  CRenderSystemBase *GetRenderSystem() override { return this; }
  bool InitWindowSystem() override;
  bool DestroyWindowSystem() override;
  bool CreateNewWindow(const std::string& name,
                       bool fullScreen,
                       RESOLUTION_INFO& res) override;
  bool DestroyWindow() override;

  bool ResizeWindow(int newWidth, int newHeight, int newLeft, int newTop) override;
  bool SetFullScreen(bool fullScreen, RESOLUTION_INFO& res, bool blankOtherDisplays) override;

  virtual std::unique_ptr<CVideoSync> GetVideoSync(CVideoReferenceClock *clock) override;

  bool SupportsStereo(const RenderStereoMode mode) const override;
  void PresentRender(bool rendered, bool videoLayer) override;

  // GUI compositing for HDR
  bool SetGuiCompositing(int colorTransfer) override;
  uint64_t ConfigureHdrGuiSession(uint64_t owner, int colorTransfer, bool dvGraphics) override;
  void ReleaseHdrGuiSession(uint64_t owner) override;
  void SetHdrGuiSdrWhite(uint64_t owner, float sdrWhite, float sdrGamma) override;
  bool BeginGuiComposite(bool guiWillRender) override;
  void EndGuiComposite() override;
  void CompositeGui() override;
  bool IsHdrComposite() const override { return m_guiCompositing; }
  HdrCompositeVideo GetHdrCompositeVideo() override;
  int GetGuiCompositeTransfer() const { return m_guiCompositing ? m_guiCompositeTransfer : 0; }
  bool ShouldRetrySubtitleTarget() const;
  float GetRequestedSubtitleWhite() const;
  bool DrawIndependentSubtitle(OVERLAY::COverlay& overlay,
                               OVERLAY::SRenderState& state,
                               float nits);
  bool GuiWillRender() const override { return m_guiWillRender; }

  EGLDisplay GetEGLDisplay() const;
  EGLSurface GetEGLSurface() const;
  EGLContext GetEGLContext() const;
  EGLConfig  GetEGLConfig() const;
protected:
  void SetVSyncImpl(bool enable) override;
  void PresentRenderImpl(bool rendered) override {};

private:
  std::unique_ptr<CEGLContextUtils> m_pGLContext;
  StreamHdrType m_hdrType = StreamHdrType::HDR_TYPE_NONE;
  uint64_t m_presentStepSeen{0};
  bool m_modeSwitchFallback{false};

  bool m_guiCompositing{false};
  CFrameBufferObject m_guiFbo;
  int m_guiFboWidth{0};
  int m_guiFboHeight{0};
  // True when the GUI FBO is empty (no draws this frame); CompositeGui skips composite when true.
  bool m_guiFboClean{false};
  // Whether the GUI render pass will run this frame; set by BeginGuiComposite.
  bool m_guiWillRender{true};
  // Transfer function the LUTs were built for, and the GUI reference white
  // (PQ-normalized) baked into them - kept so a live guipeakluminance change can
  // rebuild the PQ LUT without waiting for the next stream start.
  int m_guiCompositeTransfer{0};
  float m_guiCompositePeak{-1.0f};
  std::atomic<uint64_t> m_guiCompositeGeneration{0};
  // GUI-thread acknowledgements belong to a single compositor configuration.
  uint64_t m_reportedGuiCompositeGeneration{0};
  float m_reportedGuiCompositePeak{-1.0f};

  std::unique_ptr<CGuiCompositeShaderGLES> m_compositeShader;

  struct SubtitleLayer
  {
    CFrameBufferObject fbo;
    CGuiCompositeShaderGLES shader{""};
    int width{0};
    int height{0};
    bool limited{false};
    float nits{0.0f};
    CRect bounds;

    ~SubtitleLayer() { fbo.Cleanup(); }
    SubtitleLayer() = default;
    SubtitleLayer(const SubtitleLayer&) = delete;
    SubtitleLayer& operator=(const SubtitleLayer&) = delete;
  };
  std::unique_ptr<SubtitleLayer> m_subtitleLayer;
  bool m_insideGuiComposite{false};
  bool m_subtitleInterfacePublished{false};
  unsigned int m_subtitleElements{0};
  float m_reportedSubtitleWhite{-1.0f};
  std::chrono::steady_clock::time_point m_lastSubtitleDraw{};
  std::chrono::steady_clock::time_point m_retrySubtitleAfter{};
  std::chrono::steady_clock::time_point m_checkSubtitleOwnerAfter{};
  bool DrawCompositeLayer(CFrameBufferObject& layer,
                          CGuiCompositeShaderGLES& shader,
                          const CRect& rect);
  static CGUIWindow* GetSubtitleHomeWindow();
  void CompositeSubtitles();
  void ReportSubtitleDraw(bool drawn);
  void ResetHdrGuiSession();
  bool SetDvGraphicFormat(unsigned int format);
  bool SetDvGraphicsState(bool enabled);
  std::mutex m_hdrGuiMutex;
  uint64_t m_hdrGuiOwner{0};
  uint64_t m_hdrGuiNextOwner{0};
  bool m_hdrGuiDvGraphics{false};
  HdrCompositeVideo m_hdrGuiVideo;
};

}
}
}
