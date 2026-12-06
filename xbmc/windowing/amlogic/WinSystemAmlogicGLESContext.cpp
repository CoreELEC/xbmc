/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "WinSystemAmlogicGLESContext.h"

#include "ServiceBroker.h"
#include "VideoSyncAML.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SingleLock.h"
#include "utils/AMLUtils.h"
#include "utils/MathUtils.h"
#include "utils/Variant.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WindowSystemFactory.h"

#include "platform/linux/SysfsPath.h"

#include <algorithm>
#include <cmath>

extern "C"
{
#include <libavutil/pixfmt.h>
}

using namespace KODI;
using namespace KODI::WINDOWING::AML;
using namespace std::chrono_literals;

CWinSystemAmlogicGLESContext::~CWinSystemAmlogicGLESContext() = default;

CWinSystemAmlogicGLESContext::CWinSystemAmlogicGLESContext()
: m_pGLContext(new CEGLContextUtils(EGL_PLATFORM_GBM_MESA, "EGL_EXT_platform_base"))
{
}

void CWinSystemAmlogicGLESContext::Register()
{
  KODI::WINDOWING::CWindowSystemFactory::RegisterWindowSystem(CreateWinSystem, "aml");
}

std::unique_ptr<CWinSystemBase> CWinSystemAmlogicGLESContext::CreateWinSystem()
{
  return std::make_unique<CWinSystemAmlogicGLESContext>();
}

bool CWinSystemAmlogicGLESContext::InitWindowSystem()
{
  if (!CWinSystemAmlogic::InitWindowSystem())
  {
    return false;
  }

  if (!m_pGLContext->CreatePlatformDisplay(m_amlGBMUtils->GetDevice(), m_amlGBMUtils->GetDevice()))
  {
    m_pGLContext->Destroy();
    return false;
  }

  if (!m_pGLContext->InitializeDisplay(EGL_OPENGL_ES_API))
  {
    m_pGLContext->Destroy();
    return false;
  }

  EGLint renderableType{EGL_OPENGL_ES3_BIT};
  if (!m_pGLContext->ChooseConfig(renderableType))
  {
    renderableType = EGL_OPENGL_ES2_BIT;
    if (!m_pGLContext->ChooseConfig(renderableType))
    {
      m_pGLContext->Destroy();
      return false;
    }
  }

  CEGLAttributesVec contextAttribs;
  contextAttribs.Add({{EGL_CONTEXT_CLIENT_VERSION, (renderableType == EGL_OPENGL_ES3_BIT) ? 3 : 2}});

  if (!m_pGLContext->CreateContext(contextAttribs))
  {
    m_pGLContext->Destroy();
    return false;
  }

  if (CEGLUtils::HasExtension(GetEGLDisplay(), "EGL_ANDROID_native_fence_sync") &&
      CEGLUtils::HasExtension(GetEGLDisplay(), "EGL_KHR_fence_sync"))
  {
    m_eglFence = std::make_unique<KODI::UTILS::EGL::CEGLFence>(GetEGLDisplay());
  }

  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyWindowSystem()
{
  ResetHdrGuiSession();

  if (IsPresentationReady())
  {
    SetPresentationReady(false);
    m_amlDisplay->aml_set_drmDevice_active(false);
  }

  m_pGLContext->DestroyContext();
  m_pGLContext->Destroy();
  return CWinSystemAmlogic::DestroyWindowSystem();
}

bool CWinSystemAmlogicGLESContext::CreateNewWindow(const std::string& name,
                                               bool fullScreen,
                                               RESOLUTION_INFO& res)
{
  RESOLUTION_INFO current_resolution;
  current_resolution.iWidth = current_resolution.iHeight = 0;
  const RenderStereoMode stereo_mode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();

  // check for frac_rate_policy change
  int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  int cur_fractional_rate = m_amlDisplay->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR);

  bool nativeGUI = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);

  StreamHdrType hdrType = CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType();
  bool force_mode_switch_by_hdr = (m_hdrType != hdrType);
  bool force_mode_switch_by_stereo_mode = (m_stereo_mode != stereo_mode);
  bool force_mode_switch_by_fractional_rate = (cur_fractional_rate != fractional_rate);
  bool force_mode_switch_by_hotplug = m_amlDisplay->GetHotPlug();

  // get current used resolution
  if (!m_amlDisplay->aml_get_native_resolution(&current_resolution))
  {
    CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext::{}: failed to receive current resolution", __FUNCTION__);
    SetPresentationReady(false);
    return false;
  }

  const std::string new_hdrStr = CStreamDetails::HdrTypeToString(hdrType);
  const std::string old_hdrStr = CStreamDetails::HdrTypeToString(m_hdrType);
  CLog::Log(LOGDEBUG,
            "CWinSystemAmlogicGLESContext::{}: "
            "m_bWindowCreated: {}, "
            "hdrType: {}({}), "
            "force mode switch by - hdr: {}, frac rate: {}, stereo mode: {}, hotplug: {}",
            __FUNCTION__, m_bWindowCreated, new_hdrStr.empty() ? "none" : new_hdrStr,
            old_hdrStr.empty() ? "none" : old_hdrStr, force_mode_switch_by_hdr,
            force_mode_switch_by_fractional_rate, force_mode_switch_by_stereo_mode,
            force_mode_switch_by_hotplug);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "cur: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    current_resolution.iWidth, current_resolution.iHeight, current_resolution.iScreenWidth, current_resolution.iScreenHeight,
    current_resolution.fRefreshRate, current_resolution.dwFlags, m_nativeGUI);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "res: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    res.iWidth, res.iHeight, res.iScreenWidth, res.iScreenHeight, res.fRefreshRate, res.dwFlags, nativeGUI);

  // check if mode switch is needed
  if (current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth &&
      current_resolution.iScreenHeight == res.iScreenHeight && m_bFullScreen == fullScreen &&
      current_resolution.fRefreshRate == res.fRefreshRate &&
      (current_resolution.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
          (res.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
      m_bWindowCreated && nativeGUI == m_nativeGUI && !force_mode_switch_by_hdr &&
      !force_mode_switch_by_hotplug && !force_mode_switch_by_fractional_rate &&
      !force_mode_switch_by_stereo_mode)
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: No need to create a new window", __FUNCTION__);
    return true;
  }

  // destroy old window, then create a new one
  DestroyWindow();

  // check if a forced mode switch is required
  if (force_mode_switch_by_hotplug)
  {
    m_force_mode_switch = true;
    m_hotplug_mode_switch = true;
  }
  else if (force_mode_switch_by_stereo_mode)
  {
    m_force_mode_switch = true;
  }
  else
  if (current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth && current_resolution.iScreenHeight == res.iScreenHeight &&
      MathUtils::FloatEquals(current_resolution.fRefreshRate, res.fRefreshRate, 0.06f))
  {
    // same resolution, check frac rate and other parameter
    if (force_mode_switch_by_fractional_rate || force_mode_switch_by_hdr)
      m_force_mode_switch = true;
  }

  if (m_force_mode_switch)
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: force mode switch", __FUNCTION__);

  // refresh backup data
  m_hdrType = hdrType;
  m_stereo_mode = stereo_mode;
  m_bFullScreen = fullScreen;
  m_nativeGUI = nativeGUI;

  if (!CWinSystemAmlogic::CreateNewWindow(name, fullScreen, res))
  {
    if (!m_modeSwitchFallback)
    {
      CLog::Log(LOGWARNING,
                "CWinSystemAmlogicGLESContext::{}: failed to set mode {}, staying on {}",
                __FUNCTION__, res.strId, current_resolution.strId);
      m_modeSwitchFallback = true;
      CreateNewWindow(name, fullScreen, current_resolution);
      m_modeSwitchFallback = false;
    }
    return false;
  }

  uint32_t format = m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID);
  if (!m_amlGBMUtils->CreateSurface(res.iWidth, res.iHeight, format))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create GBM surface", __FUNCTION__);
    DestroyWindow();
    return false;
  }

  if (!m_pGLContext->CreatePlatformSurface(
          m_amlGBMUtils->GetSurface(),
          reinterpret_cast<EGLNativeWindowType>(m_amlGBMUtils->GetSurface())))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create CreatePlatformSurface", __FUNCTION__);
    DestroyWindow();
    return false;
  }

  if (!m_pGLContext->BindContext())
  {
    DestroyWindow();
    return false;
  }

  CGUIComponent* gui = CServiceBroker::GetGUI();
  if (gui)
    gui->GetWindowManager().MarkDirty();

  if (!m_delayDispReset)
  {
    std::unique_lock<CCriticalSection> lock(m_resourceSection);
    // tell any shared resources
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
      (*i)->OnResetDisplay();
  }

  if (m_amlDisplay->aml_get_display_connected())
    SetPresentationReady(true);

  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyWindow()
{
  m_pGLContext->DestroySurface();
  return CWinSystemAmlogic::DestroyWindow();
}

bool CWinSystemAmlogicGLESContext::ResizeWindow(int newWidth, int newHeight, int newLeft, int newTop)
{
  CRenderSystemGLES::ResetRenderSystem(newWidth, newHeight);
  return true;
}

bool CWinSystemAmlogicGLESContext::SetFullScreen(bool fullScreen, RESOLUTION_INFO& res, bool blankOtherDisplays)
{
  if (!CreateNewWindow("", fullScreen, res))
    return false;

  CRenderSystemGLES::ResetRenderSystem(res.iWidth, res.iHeight);
  return true;
}

void CWinSystemAmlogicGLESContext::SetVSyncImpl(bool enable)
{
  if (!m_pGLContext->SetVSync(enable))
  {
    CLog::Log(LOGERROR, "{},Could not set egl vsync", __FUNCTION__);
  }
}

void CWinSystemAmlogicGLESContext::PresentRender(bool rendered, bool videoLayer)
{
  if (IsHotplugPending() || !IsPresentationReady())
  {
    KODI::TIME::Sleep(10ms);
    return;
  }

  SetVSync(true);
  if (rendered)
  {
#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
    if (m_eglFence)
    {
      int fd = m_amlDisplay->TakeOutFenceFd();
      if (fd != -1)
      {
        m_eglFence->CreateKMSFence(fd);
        m_eglFence->WaitSyncGPU();
      }

      m_eglFence->CreateGPUFence();
    }
#endif

    // Ignore errors - eglSwapBuffers() sometimes fails during modeswaps on AML,
    // there is probably nothing we can do about it
    m_pGLContext->TrySwapBuffers();

#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
    if (m_eglFence)
    {
      int fd = m_eglFence->FlushFence();
      m_amlDisplay->SetInFenceFd(fd);

      m_eglFence->WaitSyncCPU();
    }
#endif

    if (m_amlGBMUtils && m_amlGBMUtils->LockFrontBuffer(m_amlDisplay->aml_get_Device_handle()))
    {
      // this flip latches no earlier than the vsync after the last step: pace on the next one
      m_presentStepSeen = CAMLCodec::PresentSteps();
      m_amlDisplay->FlipPage(m_amlGBMUtils->GetFBId());
    }
  }
  else if (!videoLayer)
  {
    m_amlDisplay->aml_drmDevice_vsync();
  }

  // video frames reach the plane from the vsync thread, so the loop paces on its steps; while
  // it has no vsync, a loop that did not flip waits for the vblank as it does without video
  if (!CAMLCodec::WaitPresentStep(m_presentStepSeen,
                                  rendered ? m_amlDisplay->GetOutFenceFd() : -1) &&
      !rendered && videoLayer)
    m_amlDisplay->aml_drmDevice_vsync();

  if (m_delayDispReset && m_dispResetTimer.IsTimePast())
  {
    m_delayDispReset = false;
    std::unique_lock<CCriticalSection> lock(m_resourceSection);
    // tell any shared resources
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
      (*i)->OnResetDisplay();
    // the player clock runs again: pick now, not a vsync later
    CAMLCodec::RequestVsyncStep();
  }
}

bool CWinSystemAmlogicGLESContext::SetGuiCompositing(int colorTransfer)
{
  m_subtitleLayer.reset();
  m_retrySubtitleAfter = {};
  m_insideGuiComposite = false;
  m_guiCompositing = (colorTransfer != 0);

  if (m_guiCompositing)
  {
    if (!m_compositeShader)
    {
      std::string defines;
      if (UseLimitedColor())
        defines += "#define KODI_LIMITED_RANGE 1\n";
      m_compositeShader = std::make_unique<CGuiCompositeShaderGLES>(defines);
      if (!m_compositeShader->CompileAndLink())
      {
        CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to compile GUI composite shader");
        m_compositeShader.reset();
        m_guiCompositing = false;
        ++m_guiCompositeGeneration;
        return false;
      }
    }

    // GUI reference white follows videoscreen.guipeakluminance instead of the
    // composite's hardcoded 203 nits, so the setting is a working brightness
    // control here too and means the same thing as on the per-primitive path.
    // At the shipped default this is ~199 nits, i.e. a <2% change from before.
    const float peak(CGuiCompositeShaderGLES::PeakFromPQCode(GetGuiSdrPeakLuminance()));
    m_compositeShader->SetSdrPeak(peak);

    if (!m_compositeShader->CreateLUTs(colorTransfer))
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to create LUTs");
      m_compositeShader.reset();
      m_guiCompositing = false;
      ++m_guiCompositeGeneration;
      return false;
    }
    m_guiCompositeTransfer = colorTransfer;
    m_guiCompositePeak = peak;
  }
  else
  {
    m_guiFbo.Cleanup();
    m_guiFboWidth = 0;
    m_guiFboHeight = 0;
    m_compositeShader.reset();
  }

  ++m_guiCompositeGeneration;
  return m_guiCompositing;
}

bool CWinSystemAmlogicGLESContext::SetDvGraphicFormat(unsigned int format)
{
  CSysfsPath graphicFormat{"/sys/class/amdolby_vision/graphic_fmt"};
  if (!graphicFormat.Exists())
    return false;

  try
  {
    graphicFormat.Set(format);
    return true;
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to set DV graphic format: {}",
              e.what());
    return false;
  }
}

bool CWinSystemAmlogicGLESContext::SetDvGraphicsState(bool enabled)
{
  return SetDvGraphicFormat(enabled ? 1 /* FORMAT_HDR10 */ : 2 /* FORMAT_SDR */);
}

uint64_t CWinSystemAmlogicGLESContext::ConfigureHdrGuiSession(uint64_t owner,
                                                              int colorTransfer,
                                                              bool dvGraphics)
{
  std::lock_guard lock(m_hdrGuiMutex);

  if (owner == 0 || owner != m_hdrGuiOwner)
  {
    owner = ++m_hdrGuiNextOwner;
    if (owner == 0)
      owner = ++m_hdrGuiNextOwner;
  }

  // the FBO composite performs the GUI transfer; the direct late PGS pass
  // must therefore use the texture shader without its SDR-peak multiplier
  GetGfxContext().SetTransferPQ(false);

  if (!SetGuiCompositing(colorTransfer))
  {
    if (m_hdrGuiDvGraphics)
      SetDvGraphicsState(false);
    m_hdrGuiOwner = 0;
    m_hdrGuiDvGraphics = false;
    return 0;
  }

  if (dvGraphics != m_hdrGuiDvGraphics)
  {
    if (!SetDvGraphicsState(dvGraphics))
    {
      SetGuiCompositing(0);
      if (m_hdrGuiDvGraphics)
        SetDvGraphicsState(false);
      m_hdrGuiOwner = 0;
      m_hdrGuiDvGraphics = false;
      return 0;
    }
  }

  if (owner != m_hdrGuiOwner)
    m_hdrGuiVideo = {};
  m_hdrGuiOwner = owner;
  m_hdrGuiDvGraphics = dvGraphics;
  m_hdrGuiVideo.transfer = colorTransfer;
  return owner;
}

void CWinSystemAmlogicGLESContext::ReleaseHdrGuiSession(uint64_t owner)
{
  std::lock_guard lock(m_hdrGuiMutex);
  if (owner == 0 || owner != m_hdrGuiOwner)
    return;

  SetGuiCompositing(0);
  if (m_hdrGuiDvGraphics)
    SetDvGraphicsState(false);
  m_hdrGuiOwner = 0;
  m_hdrGuiDvGraphics = false;
}

void CWinSystemAmlogicGLESContext::SetHdrGuiSdrWhite(uint64_t owner, float sdrWhite, float sdrGamma)
{
  std::lock_guard lock(m_hdrGuiMutex);
  if (owner == 0 || owner != m_hdrGuiOwner)
    return;

  m_hdrGuiVideo.sdrWhite = sdrWhite;
  m_hdrGuiVideo.sdrGamma = sdrGamma;
}

HdrCompositeVideo CWinSystemAmlogicGLESContext::GetHdrCompositeVideo()
{
  std::lock_guard lock(m_hdrGuiMutex);
  if (m_hdrGuiOwner == 0)
    return {};

  return m_hdrGuiVideo;
}

void CWinSystemAmlogicGLESContext::ResetHdrGuiSession()
{
  std::lock_guard lock(m_hdrGuiMutex);
  SetGuiCompositing(0);
  if (m_hdrGuiDvGraphics)
    SetDvGraphicsState(false);
  m_hdrGuiOwner = 0;
  m_hdrGuiDvGraphics = false;
}

bool CWinSystemAmlogicGLESContext::BeginGuiComposite(bool guiWillRender)
{
  // Session setup/teardown can hold the HDR owner lock. Access Home only on
  // the GUI thread. Begin runs for SDR and skipped walks as well, invalidating
  // stale receipts on the first opportunity after a session change.
  m_insideGuiComposite = false;
  m_subtitleElements = 0;
  const auto generation = m_guiCompositeGeneration.load();
  if (!m_subtitleInterfacePublished || generation != m_reportedGuiCompositeGeneration)
  {
    if (auto* home = GetSubtitleHomeWindow())
    {
      home->SetProperty("adaptivehdrsubtitles.subtitlewhiteavailable", "1");
      home->SetProperty("adaptivehdrsubtitles.appliedsubtitlewhitenits", "");
      home->SetProperty("adaptivehdrsubtitles.subtitlewhitelastdrawms", "");
      home->SetProperty("adaptivehdrsubtitles.subtitlewhitesupported",
                        GetGuiCompositeTransfer() == AVCOL_TRC_SMPTE2084 ? "1" : "");
      m_subtitleInterfacePublished = true;
      m_reportedSubtitleWhite = -1.0f;
      m_lastSubtitleDraw = {};
      home->SetProperty("adaptivehdrsubtitles.appliedguiwhitenits", "");
      m_reportedGuiCompositeGeneration = generation;
      m_reportedGuiCompositePeak = -1.0f;
    }
  }
  if (!m_guiCompositing)
    return false;

  m_guiWillRender = guiWillRender;
  if ((m_subtitleLayer || m_retrySubtitleAfter != std::chrono::steady_clock::time_point{}) &&
      std::chrono::steady_clock::now() >= m_checkSubtitleOwnerAfter)
  {
    m_checkSubtitleOwnerAfter = std::chrono::steady_clock::now() + 100ms;
    if (GetRequestedSubtitleWhite() <= 0.0f)
    {
      m_subtitleLayer.reset();
      m_retrySubtitleAfter = {};
    }
  }

  int width = m_nWidth;
  int height = m_nHeight;

  // create or recreate FBO if size changed
  if (!m_guiFbo.IsValid() || m_guiFboWidth != width || m_guiFboHeight != height)
  {
    m_subtitleLayer.reset();
    m_retrySubtitleAfter = {};
    m_guiFbo.Cleanup();

    if (!m_guiFbo.Initialize())
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to initialize GUI FBO");
      return false;
    }

    if (!m_guiFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height, GL_RGBA))
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to create GUI FBO texture {}x{}", width,
                height);
      m_guiFbo.Cleanup();
      return false;
    }

    if (GetEnabledFrontToBackRendering() && !m_guiFbo.AttachDepthBuffer(width, height))
    {
      CLog::Log(LOGERROR,
                "CWinSystemAmlogicGLESContext: failed to attach depth buffer to GUI FBO {}x{}", width,
                height);
      m_guiFbo.Cleanup();
      return false;
    }

    m_guiFboWidth = width;
    m_guiFboHeight = height;
    m_guiFboClean = false; // fresh FBO is undefined, force a clear
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext: created GUI FBO {}x{}", width, height);
  }

  // When GUI render is being skipped, leave the FBO bind/clear out: nothing
  // will draw into it this frame. The FBO's prior sRGB GUI content is
  // implicitly preserved across the skipped frame as a side effect.
  //! @todo The preserved sRGB FBO is currently not leveraged: D2P reuses the
  //! post-PQ GUI plane back buffer directly via display HW, and single-plane
  //! never reaches !guiWillRender (the dirty-driven skip is gated on
  //! IsRenderingVideoLayer).
  if (!guiWillRender)
    return true;

  // Pick up a live guipeakluminance change so GUI brightness can be dialled in
  // while a disc is playing, rather than only at the next stream start. One
  // settings read per composited frame - cheaper than the per-primitive path,
  // which already reads it on every shader enable (CGLESShader::OnEnabled) - and
  // the LUT is rebuilt only when the value actually moves.
  if (m_compositeShader)
  {
    const float peak(CGuiCompositeShaderGLES::PeakFromPQCode(GetGuiSdrPeakLuminance()));
    if (peak != m_guiCompositePeak)
    {
      m_compositeShader->SetSdrPeak(peak);
      if (!m_compositeShader->CreateLUTs(m_guiCompositeTransfer))
      {
        // CreateLUTs commits only on success, so the previous LUTs are still
        // live and the GUI keeps rendering correctly at the old reference white.
        // Put the shader's peak back in step with them, but still record the
        // requested value so a failed rebuild is not retried on every frame.
        CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext: GUI peak luminance change "
                              "rejected, keeping the previous reference white");
        m_compositeShader->SetSdrPeak(m_guiCompositePeak);
      }
      m_guiCompositePeak = peak;
    }
  }

  if (!m_guiFbo.BeginRender())
    return false;

  // Clear only when the FBO holds stale content; idle frames are already clean.
  if (!m_guiFboClean)
  {
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    m_guiFboClean = true;
  }

  m_insideGuiComposite = true;
  return true;
}

void CWinSystemAmlogicGLESContext::EndGuiComposite()
{
  m_insideGuiComposite = false;
  // an unpresented frame gets no draws
  if (!m_guiWillRender)
    return;

  m_guiFboClean = GetGUIElementCount() == m_subtitleElements;
  m_guiFbo.EndRender();

  // Clear the backbuffer before video renders. In the FBO compositing path,
  // video renders in the RenderEx pass with clear=false, so DrawBlackBars is
  // never called. Without this clear, letterbox areas retain stale content
  // from the swap chain when the display resolution doesn't change between
  // GUI and video playback.
  glDisable(GL_SCISSOR_TEST);
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_SCISSOR_TEST);
}

// CompositeGui is the last GL operation in the frame (called just before EndRender).
// GL state (blend mode, active texture, vertex arrays) is not restored afterward;
// the next frame's rendering sets its own state.
void CWinSystemAmlogicGLESContext::CompositeGui()
{
  if (!m_guiFbo.IsValid() || !m_guiFbo.IsBound() || !m_compositeShader)
    return;

  if (!m_guiWillRender)
    return; // Hardware reuses the last GUI plane, including its receipts.

  CompositeSubtitles();

  if (m_guiFboClean ||
      !DrawCompositeLayer(m_guiFbo, *m_compositeShader, CRect(0, 0, m_guiFboWidth, m_guiFboHeight)))
    return;

  if (m_guiCompositeTransfer == AVCOL_TRC_SMPTE2084 &&
      m_guiCompositePeak != m_reportedGuiCompositePeak)
  {
    if (auto* home = GetSubtitleHomeWindow())
    {
      home->SetProperty("adaptivehdrsubtitles.appliedguiwhitenits",
                        std::to_string(m_guiCompositePeak * 10000.0f));
      m_reportedGuiCompositePeak = m_guiCompositePeak;
    }
  }
}

bool CWinSystemAmlogicGLESContext::DrawCompositeLayer(CFrameBufferObject& layer,
                                                      CGuiCompositeShaderGLES& shader,
                                                      const CRect& rect)
{
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, layer.Texture());

  glEnable(GL_BLEND);
  // source-over the converted GUI while preserving destination alpha from
  // the raw PGS pass underneath it
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                      GL_ONE_MINUS_SRC_ALPHA);

  // set up orthographic projection (screen coords, Y-down)
  float w = static_cast<float>(m_guiFboWidth);
  float h = static_cast<float>(m_guiFboHeight);

  GLfloat proj[16] = {2.0f / w, 0, 0, 0, 0, -2.0f / h, 0, 0, 0, 0, -1, 0, -1.0f, 1.0f, 0, 1};

  shader.SetProjection(proj);
  if (!shader.Enable())
  {
    glDisable(GL_BLEND);
    shader.SetProjection(nullptr);
    return false;
  }

  CRect viewPort;
  GetViewPort(viewPort);
  SetViewPort(CRect(0.0f, 0.0f, w, h));

  GLint posLoc = shader.GetPosLoc();
  GLint texLoc = shader.GetTexLoc();

  GLfloat vert[4][2] = {
      {rect.x1, rect.y1}, {rect.x2, rect.y1}, {rect.x2, rect.y2}, {rect.x1, rect.y2}};
  const float u1 = rect.x1 / w, u2 = rect.x2 / w;
  const float v1 = 1.0f - rect.y1 / h, v2 = 1.0f - rect.y2 / h;
  GLfloat tex[4][2] = {{u1, v1}, {u2, v1}, {u2, v2}, {u1, v2}};
  GLubyte idx[4] = {0, 1, 3, 2};

  glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, vert);
  glVertexAttribPointer(texLoc, 2, GL_FLOAT, GL_FALSE, 0, tex);
  glEnableVertexAttribArray(posLoc);
  glEnableVertexAttribArray(texLoc);

  glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);

  glDisableVertexAttribArray(posLoc);
  glDisableVertexAttribArray(texLoc);

  shader.Disable();
  shader.SetProjection(nullptr);
  SetViewPort(viewPort);
  return true;
}

EGLDisplay CWinSystemAmlogicGLESContext::GetEGLDisplay() const
{
  return m_pGLContext->GetEGLDisplay();
}

EGLSurface CWinSystemAmlogicGLESContext::GetEGLSurface() const
{
  return m_pGLContext->GetEGLSurface();
}

EGLContext CWinSystemAmlogicGLESContext::GetEGLContext() const
{
  return m_pGLContext->GetEGLContext();
}

EGLConfig  CWinSystemAmlogicGLESContext::GetEGLConfig() const
{
  return m_pGLContext->GetEGLConfig();
}

std::unique_ptr<CVideoSync> CWinSystemAmlogicGLESContext::GetVideoSync(CVideoReferenceClock *clock)
{
  std::unique_ptr<CVideoSync> pVSync(new CVideoSyncAML(clock));
  return pVSync;
}

bool CWinSystemAmlogicGLESContext::SupportsStereo(const RenderStereoMode mode) const
{
  const std::string videoStereoMode{CServiceBroker::GetDataCacheCore().GetVideoStereoMode()};

  if (m_amlDisplay->aml_display_support_3d() &&
      mode == RenderStereoMode::HARDWAREBASED &&
      (videoStereoMode.empty() || videoStereoMode == "mono" || videoStereoMode == "block_lr" ||
       videoStereoMode == "block_rl")) {
    // yes, we support hardware based MVC decoding
    return true;
  }

  if (m_amlDisplay->aml_display_support_3d() && mode == RenderStereoMode::HARDWAREBASED &&
      aml_support_h264mvc())
  {
    CDataCacheCore& dataCache{CServiceBroker::GetDataCacheCore()};
    CDisplaySettings& displaySettings{CDisplaySettings::GetInstance()};
    const std::shared_ptr<CSettings> settings{
        CServiceBroker::GetSettingsComponent()->GetSettings()};
    const std::vector<CVariant> whitelist{
        settings->GetList(CSettings::SETTING_VIDEOSCREEN_WHITELIST)};
    const int desktopWidth{
        displaySettings.GetResolutionInfo(displaySettings.GetCurrentResolution()).iScreenWidth};
    const float fps{dataCache.GetVideoFps()};

    if (aml_full_stereo_eye_height(videoStereoMode, dataCache.GetVideoWidth(),
                                   dataCache.GetVideoHeight()) == 1080 &&
        settings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
            ADJUST_REFRESHRATE_OFF)
    {
      for (size_t i = RES_DESKTOP; i < displaySettings.ResolutionInfoSize(); ++i)
      {
        const RESOLUTION_INFO& info{displaySettings.GetResolutionInfo(static_cast<RESOLUTION>(i))};
        const std::string resString{displaySettings.GetStringFromRes(static_cast<RESOLUTION>(i))};
        const bool listed{
            whitelist.empty()
                ? info.iScreenWidth >= desktopWidth
                : std::any_of(whitelist.begin(), whitelist.end(),
                              [&resString](const CVariant& entry)
                              { return entry.asString() == resString; })};

        if (listed && (info.dwFlags & D3DPRESENTFLAG_MODE3DFP) &&
            (info.dwFlags & D3DPRESENTFLAG_PROGRESSIVE) && info.iScreenHeight == 1080 &&
            MathUtils::FloatEquals(info.fRefreshRate, fps, 0.01f))
          return true;
      }
    }
  }

  if (mode == RenderStereoMode::SPLIT_VERTICAL &&
      (videoStereoMode == "block_lr" || videoStereoMode == "block_rl"))
    return false;

  return CRenderSystemGLES::SupportsStereo(mode);
}
