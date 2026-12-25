/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "RenderManager.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AM9Motion.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AM9Cadence.h"

/* to use the same as player */
#include "../VideoPlayer/DVDClock.h"
#include "RenderFactory.h"
#include "RenderFlags.h"
#include "ServiceBroker.h"
#include "application/Application.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "guilib/GUIComponent.h"
#include "guilib/StereoscopicsManager.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/capture/CaptureBlit.h"
#include "rendering/capture/CaptureMetadata.h"
#include "rendering/capture/CaptureService.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SingleLock.h"
#include "threads/Thread.h"
#include "utils/AMLUtils.h"
#include "utils/StreamDetails.h"
#include "utils/StringUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <cmath>
#include <fstream>
#include <memory>
#include <mutex>
#include <utility>

using namespace std::chrono_literals;

namespace
{
// the video start delay the player assumes for a renderer that cannot report its release lead
constexpr double UNKNOWN_RELEASE_LEAD_MS = 100.0;

bool SendAM9Stereo(const char* command)
{
  return AM9::packedSignal.Write(command,true,[&] {
    std::ofstream config("/sys/class/amhdmitx/amhdmitx0/config");
    config << command;
    config.close();
    const bool ok=!config.fail();
    CLog::Log(ok?LOGINFO:LOGWARNING,"AM9 MEMC HDMI command={} success={}",command,ok);
    return ok;
  });
}
} // namespace

class CRenderManager::CPresentThread : public CThread
{
public:
  explicit CPresentThread(CRenderManager& renderManager)
    : CThread("VideoPresent"),
      m_renderManager(renderManager)
  {
  }

protected:
  void Process() override
  {
    SetPriority(ThreadPriority::ABOVE_NORMAL);
    // every step ends in WaitVsync(), which returns false once stopped
    while (m_renderManager.m_pRenderer->WaitVsync())
      m_renderManager.PresentFromVsync();
  }

private:
  CRenderManager& m_renderManager;
};

void CRenderManager::CClockSync::Reset()
{
  m_error = 0;
  m_errCount = 0;
  m_syncOffset = 0;
  m_enabled = false;
  m_phasePeriod = 0;
  m_displayPeriod = 0;
}

CRenderManager::CRenderManager(CDVDClock &clock, IRenderMsg *player) :
  m_dvdClock(clock),
  m_playerPort(player)
{
  m_render_timeout = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderTimeout;
  m_clockSync.Reset();
}

CRenderManager::~CRenderManager()
{
  std::unique_lock threadLock(m_presentThreadLock);
  StopPresentThread();
  m_am9Hdmi.Update(AM9::Hdmi3D::Mode::Off,true,SendAM9Stereo);
  delete m_pRenderer;
}

void CRenderManager::GetVideoRect(CRect& source, CRect& dest, CRect& view) const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->GetVideoRect(source, dest, view);
}

float CRenderManager::GetAspectRatio() const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetAspectRatio();
  else
    return 1.0f;
}

unsigned int CRenderManager::GetOrientation() const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetOrientation();
  else
    return 0;
}

void CRenderManager::SetVideoSettings(const CVideoSettings& settings)
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
  {
    m_pRenderer->SetVideoSettings(settings);
  }
}

bool CRenderManager::Configure(const VideoPicture& picture, float fps, unsigned int orientation, int buffers)
{

  // AM9 returns VPU frames as DONE. No amvideo presentation will open
  // the usual switch gate. The first GLES pair is our readiness signal.
  if (picture.am9.future)
    m_am9Gles = true;
  else if (!picture.am9.quality)
    m_am9Gles = false;
  m_am9Clocked = picture.am9.pacedMVC;
  if (m_amdv_wait_delay == -1)
    m_amdv_wait_delay = aml_amdv_wait(picture.hdrType);

  // check if something has changed
  {
    std::unique_lock lock(m_statelock);

    if (!m_bRenderGUI)
      return true;

    using Mode=AM9::Hdmi3D::Mode;
    m_am9Output=picture.am9.hdmi3D && picture.am9.views==2
        ? (picture.am9.topBottom ? Mode::TAB : Mode::SBS) : Mode::Off;
    if (m_pRenderer != nullptr && m_picture.IsSameParams(picture) && m_orientation == orientation &&
        m_NumberBuffers == buffers && !m_pRenderer->ConfigChanged(picture))
    {
      if (m_fps != fps || m_picture.am9.doubleRate!=picture.am9.doubleRate)
      {
        CLog::Log(LOGDEBUG, "CRenderManager::Configure - framerate changed from {:4.2f} to {:4.2f}",
                  m_fps, fps);
        m_fps = fps;
        m_picture.am9.doubleRate=picture.am9.doubleRate;
        m_pRenderer->SetFps(fps);
        m_bTriggerUpdateResolution = true;
        // Clear stale vsync/late-frame state from the old framerate; CheckEnableClockSync() will recalibrate on the next FrameMove on the main thread.
        m_clockSync.Reset();
        m_dvdClock.SetVsyncAdjust(0);
        m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
        m_lateframes = -1;
      }
      return true;
    }
  }

  const std::string hdrStr = CStreamDetails::HdrTypeToString(picture.hdrType);
  CLog::Log(LOGDEBUG,
            "CRenderManager::Configure - change configuration. {}x{}. display: {}x{}. framerate: "
            "{:4.2f}. hdrType: {}.",
            picture.iWidth, picture.iHeight, picture.iDisplayWidth, picture.iDisplayHeight, fps,
            hdrStr.empty() ? "none" : hdrStr);

  // make sure any queued frame was fully presented
  {
    std::unique_lock lock(m_presentlock);
    XbmcThreads::EndTime<> endtime(5000ms);
    m_forceNext = true;
    while (m_presentstep != PRESENT_IDLE)
    {
      if(endtime.IsTimePast())
      {
        CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for state");
        m_forceNext = false;
        return false;
      }
      m_presentevent.wait(lock, endtime.GetTimeLeft());
    }
    m_forceNext = false;
  }

  {
    std::unique_lock lock(m_statelock);
    m_picture.SetParams(picture);
    m_picture.am9.future.reset();
    m_fps = fps;
    m_orientation = orientation;
    m_NumberBuffers  = buffers;
    m_renderState = STATE_CONFIGURING;
    m_stateEvent.Reset();
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
    m_pConfigPicture = std::make_unique<VideoPicture>();
    m_pConfigPicture->CopyRef(picture);

    std::unique_lock lock2(m_presentlock);
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (!m_stateEvent.Wait(std::chrono::seconds(m_render_timeout)))
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for configure");
    std::unique_lock lock(m_statelock);
    return false;
  }

  std::unique_lock lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED)
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - failed to configure");
    return false;
  }

  return true;
}

bool CRenderManager::Configure()
{
  // lock all interfaces
  std::unique_lock lock(m_statelock);
  std::unique_lock lock2(m_presentlock);
  std::unique_lock lock3(m_datalock);

  if (m_pRenderer)
  {
    m_pRenderer->PrepareForReconfigure();
    DeleteRenderer();
  }

  if (!m_pRenderer)
  {
    CreateRenderer();
    if (!m_pRenderer)
      return false;
  }

  m_pRenderer->SetVideoSettings(m_playerPort->GetVideoSettings());
  bool result = m_pRenderer->Configure(*m_pConfigPicture, m_fps, m_orientation);
  if (result)
  {
    CRenderInfo info = m_pRenderer->GetRenderInfo();
    int renderbuffers = info.max_buffer_size;
    m_QueueSize = renderbuffers;
    if (m_NumberBuffers > 0)
      m_QueueSize = std::min(m_NumberBuffers, renderbuffers);

    if(m_QueueSize < 2)
    {
      m_QueueSize = 2;
      CLog::Log(LOGWARNING, "CRenderManager::Configure - queue size too small ({}, {}, {})",
                m_QueueSize, renderbuffers, m_NumberBuffers);
    }

    m_pRenderer->SetBufferSize(m_QueueSize);
    m_pRenderer->Update();

    m_playerPort->UpdateRenderInfo(info);
    m_playerPort->UpdateGuiRender(true);
    m_playerPort->UpdateVideoRender(m_pRenderer->VideoBypassesFramebuffer());

    m_queued.clear();
    m_discard.clear();
    m_free.clear();
    m_mvcClock.Reset();
    m_mvcPresents=m_mvcDrops=m_mvcSolo=0;
    m_mvcAge=m_mvcMaxAge=m_mvcAhead=0;
    m_startSource = -1;
    m_startShowsAlone = false;
    m_presentsource = -1;
    m_presentsourcePast = -1;
    m_guiPresentSource = -1;
    m_planeSource = -1;
    m_offTimelineSource = -1;
    for (int i = 0; i < m_QueueSize; i++)
      m_free.push_back(i);

    m_bRenderGUI = true;
    m_videostarted = std::chrono::system_clock::now();
    m_bTriggerUpdateResolution = true;
    m_presentstep = PRESENT_IDLE;
    m_presentpts = DVD_NOPTS_VALUE;
    m_lateframes = -1;
    m_presentevent.notifyAll();
    m_renderedDebugOverlay = false;
    m_renderDebug = false;
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
    m_overlays.Reset();
    OVERLAY::MarkDirty();
    m_overlays.SetStereoMode(m_picture.stereoMode);
    UpdateLatencyTweak();

    m_renderState = STATE_CONFIGURED;

    CLog::Log(LOGDEBUG, "CRenderManager::Configure - {}", m_QueueSize);
  }
  else
    m_renderState = STATE_UNCONFIGURED;

  m_pConfigPicture.reset();

  if (!result)
    m_stateEvent.Set();
  m_playerPort->VideoParamsChange();
  return result;
}

bool CRenderManager::IsConfigured() const
{
  std::unique_lock lock(m_statelock);
  if (m_renderState == STATE_CONFIGURED)
    return true;
  else
    return false;
}

void CRenderManager::ShowVideo(bool enable)
{
  m_showVideo = enable;
  if (!enable)
    DiscardBuffer();
}

void CRenderManager::FrameWait(std::chrono::milliseconds duration)
{
  XbmcThreads::EndTime<> timeout{duration};
  std::unique_lock lock(m_presentlock);
  while(m_presentstep == PRESENT_IDLE && !timeout.IsTimePast())
    m_presentevent.wait(lock, timeout.GetTimeLeft());
}

bool CRenderManager::IsPresenting()
{
  if (!IsConfigured())
    return false;

  std::unique_lock lock(m_presentlock);
  if (!m_presentTimer.IsTimePast())
    return true;
  else
    return false;
}

void CRenderManager::FrameMove()
{
  bool firstFrame = false;
  UpdateDisplayFps();
  UpdateResolution();

  {
    std::unique_lock lock(m_statelock);

    if (m_renderState == STATE_UNCONFIGURED)
    {
      UpdateDisplayPeriod(m_displayFps);
      return;
    }
    else if (m_renderState == STATE_CONFIGURING)
    {
      lock.unlock();
      std::unique_lock threadLock(m_presentThreadLock);
      lock.lock();
      if (m_renderState != STATE_CONFIGURING)
        return;
      lock.unlock();
      StopPresentThread();
      if (!Configure())
        return;
      StartPresentThread();
      // the release lead a waiter reads depends on whether the vsync presenter runs
      m_stateEvent.Set();
      threadLock.unlock();
      firstFrame = true;
      FrameWait(50ms);
    }

    if (!lock.owns_lock())
      lock.lock();
    const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    const RESOLUTION resolution = gfx.GetVideoResolution();
    const RESOLUTION_INFO& mode =
        std::as_const(CDisplaySettings::GetInstance()).GetResolutionInfo(resolution);
    if (resolution != m_latencyResolution || gfx.GetFPS() != m_latencyRefreshRate ||
        mode.iScreenHeight != m_latencyHeight)
      UpdateLatencyTweak();

    // A modeset clears the vendor InfoFrame even when the layout is unchanged.
    auto output=m_am9Output;
    if (output!=AM9::Hdmi3D::Mode::Off)
    {
      const auto mode=CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
      if (mode==RenderStereoMode::SPLIT_HORIZONTAL) output=AM9::Hdmi3D::Mode::TAB;
      if (mode==RenderStereoMode::SPLIT_VERTICAL) output=AM9::Hdmi3D::Mode::SBS;
      if (mode==RenderStereoMode::MONO) output=AM9::Hdmi3D::Mode::Off;
    }
    m_am9Hdmi.Update(output,m_am9Resignal.exchange(false),SendAM9Stereo);
    if (!m_presenting)
      CheckEnableClockSync();
  }
  {
    std::unique_lock lock2(m_presentlock);

    if (m_presenting)
    {
      m_guiPresentSource = m_planeSource;
    }
    else
    {
      if (!PrepareMVCFrame())
        PrepareNextStep();

      // release all previous
      for (std::deque<int>::iterator it = m_discard.begin(); it != m_discard.end(); )
      {
        // renderer may want to keep the frame for postprocessing
        if (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI)
        {
          m_pRenderer->ReleaseBuffer(*it);
          m_overlays.Release(*it);
          m_free.push_back(*it);
          it = m_discard.erase(it);
        }
        else
          ++it;
      }
    }

    m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
    m_bRenderGUI = true;
  }

  m_playerPort->UpdateGuiRender(IsGuiLayer() || !m_pRenderer->VideoBypassesFramebuffer() ||
                                firstFrame);

  // Run libass for the current PTS and cache the output for ConvertLibass
  // to use during the render pass. PrepareOverlays MarkDirty's on libass
  // changes and on PGS/DVB/SPU arrival/disappearance.
  m_overlays.PrepareOverlays(GuiSource());
}

void CRenderManager::PrepareNextStep()
{
  if (m_queued.empty())
  {
    m_presentstep = PRESENT_IDLE;
  }
  else
  {
    m_presentTimer.Set(1000ms);
  }

  if (m_presentstep == PRESENT_READY)
    PrepareNextRender();

  if (m_presentstep == PRESENT_FLIP)
  {
    m_presentstep = PRESENT_FRAME;
    m_presentevent.notifyAll();
  }
}

void CRenderManager::StartPresentThread()
{
  if (m_presentThread || !m_pRenderer || !m_pRenderer->StartVsyncPresent())
  {
    m_dvdClock.SetVsyncAdjust(0);
    return;
  }

  m_dvdClock.GetVsyncPhase().SetVsyncPhasePending();
  m_presentThread = std::make_unique<CPresentThread>(*this);
  m_presenting = true;
  m_presentThread->Create();
}

void CRenderManager::StopPresentThread()
{
  if (!m_presentThread)
    return;

  m_presenting = false;
  m_pRenderer->StopVsyncPresent();
  m_presentThread->StopThread(true);
  m_presentThread.reset();
  m_dvdClock.SetVsyncAdjust(0);
}

void CRenderManager::PresentFromVsync()
{
  std::unique_lock lock(m_statelock);
  // no frame goes out on the old mode while the render loop switches it
  if (m_renderState != STATE_CONFIGURED || m_switching)
    return;

  CheckEnableClockSync();

  std::unique_lock lock2(m_presentlock);
  const int planeSource = m_planeSource;
  // by vsync RDMA a frame queued now goes live a vsync after a GUI flip made now
  m_planeSource = m_presentsource;
  m_releaseClockTaken = false;
  PrepareNextStep();
  const bool released = m_presentstep == PRESENT_FRAME;

  // frames go back to the plane in the order it handed them out, so skipped ones go first
  for (int idx : m_discard)
  {
    if (!m_pRenderer->NeedBuffer(idx) || !m_bRenderGUI)
      m_pRenderer->ReleaseBuffer(idx);
  }

  if (m_presentstep == PRESENT_FRAME)
  {
    const bool presented = m_pRenderer->PresentFrame(m_presentsource);
    if (presented && m_presentsource == m_startSource)
      m_startShowsAlone = m_pRenderer->IsProgressiveFrame(m_presentsource);
    // no new picture, or nothing shown yet: pair at once
    if (!presented || m_planeSource == -1)
      m_planeSource = m_presentsource;
    m_presentstep = m_queued.empty() ? PRESENT_IDLE : PRESENT_READY;
  }

  if (m_planeSource != planeSource && m_planeSource >= 0 && m_planeSource != m_offTimelineSource)
    m_offTimelineSource = -1;

  // the render loop still draws the overlays of its frame; WaitForBuffer
  // releases those of a free slot before it is reused
  for (auto it = m_discard.begin(); it != m_discard.end();)
  {
    if (*it != m_guiPresentSource && *it != m_planeSource &&
        (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI))
    {
      m_free.push_back(*it);
      it = m_discard.erase(it);
    }
    else
      ++it;
  }

  // a step is followed by a vsync or a timeout within the liveness bound
  const CBaseRenderer::VsyncPresentWake wake = m_pRenderer->GetVsyncPresentWake();
  if (m_clockSync.m_enabled && wake != CBaseRenderer::VsyncPresentWake::STEP)
  {
    // a picture of the lattice gives the same phase at any vsync, so a vsync that releases
    // nothing reads it only to restart
    const int phaseId = m_dvdClock.GetVsyncPhase().GetVsyncPhaseId();
    const bool restart = released || !m_queued.empty();
    if (released || phaseId == -1 || (phaseId == 0 && restart))
    {
      int source = -1;
      if (released)
        source = m_presentsource;
      else if (!m_queued.empty())
        source = m_queued.front();
      else if (m_planeSource >= 0 && m_planeSource != m_offTimelineSource)
        source = m_planeSource;
      // only a vsync wake knows the picture on screen
      const double pts = source >= 0 && wake == CBaseRenderer::VsyncPresentWake::VSYNC
                             ? m_Queue[source].pts
                             : DVD_NOPTS_VALUE;

      int epoch = m_releaseClockEpoch;
      double clock = m_releaseClock;
      double latency = m_displayLatency;
      if (!m_releaseClockTaken)
      {
        double vsyncAdjust = 0.0;
        clock = GetVsyncEdgeClock(epoch, vsyncAdjust) + vsyncAdjust;
        latency = CalcDisplayLatency(source);
      }

      m_clockSync.m_syncOffset = m_dvdClock.GetVsyncPhase().ApplyVsyncPhaseReading(
          pts != DVD_NOPTS_VALUE ? clock + latency - pts : DVD_NOPTS_VALUE, epoch, restart,
          source >= 0);
    }
  }

  m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
  m_presentevent.notifyAll();
}

double CRenderManager::GetVsyncEdgeClock(int& epoch, double& vsyncAdjust)
{
  double speed = 0.0;
  double clock = m_dvdClock.GetClock(epoch, vsyncAdjust, speed);
  const auto clockTime = std::chrono::steady_clock::now();

  // the edge is the latest vsync at or before the read on the lattice of the last published
  // vblank, which can follow the read or be the one before; an older one is not on it
  std::chrono::steady_clock::time_point vblank;
  if (speed != 0 && aml_display_last_vblank(vblank))
  {
    const double period = DVD_TIME_BASE / m_displayFps;
    const double late = std::chrono::duration<double>(clockTime - vblank).count() * DVD_TIME_BASE;
    if (late < 2 * period)
      clock -= (late - period * std::floor(late / period)) * speed;
  }
  return clock;
}

void CRenderManager::PreInit()
{
  {
    std::unique_lock lock(m_statelock);
    if (m_renderState != STATE_UNCONFIGURED)
      return;
  }

  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    m_initEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_PREINIT);
    if (!m_initEvent.Wait(2000ms))
    {
      CLog::Log(LOGERROR, "{} - timed out waiting for renderer to preinit", __FUNCTION__);
    }
  }

  std::unique_lock lock(m_statelock);

  if (!m_pRenderer)
  {
    CreateRenderer();
  }

  UpdateLatencyTweak();

  m_QueueSize   = 2;
  m_QueueSkip   = 0;
  m_presentstep = PRESENT_IDLE;
  m_bRenderGUI = true;

  m_initEvent.Set();
}

void CRenderManager::UnInit()
{
  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    m_initEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_UNINIT);
    if (!m_initEvent.Wait(2000ms))
    {
      CLog::Log(LOGERROR, "{} - timed out waiting for renderer to uninit", __FUNCTION__);
    }
  }

  std::unique_lock threadLock(m_presentThreadLock);
  StopPresentThread();

  std::unique_lock lock(m_statelock);

  m_overlays.UnInit();
  m_debugRenderer.Dispose();

  m_captureBlit.reset();
  DeleteRenderer();

  m_renderState = STATE_UNCONFIGURED;
  m_clockSync.Reset();
  m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
  m_picture.Reset();
  m_am9Output=AM9::Hdmi3D::Mode::Off;
  m_am9Hdmi.Update(m_am9Output,true,SendAM9Stereo);
  m_am9Gles = false;
  m_am9Clocked = false;
  m_mvcClock.Reset();
  m_bRenderGUI = false;
  CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(m_picture.hdrType);

  m_initEvent.Set();
}

bool CRenderManager::Flush(bool wait, bool saveBuffers)
{
  if (!m_pRenderer)
    return true;

  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    CLog::Log(LOGDEBUG, "{} - flushing renderer", __FUNCTION__);

// fix deadlock on Windows only when is enabled 'Sync playback to display'
#ifndef TARGET_WINDOWS
    CSingleExit exitlock(CServiceBroker::GetWinSystem()->GetGfxContext());
#endif

    std::unique_lock lock(m_statelock);
    std::unique_lock lock2(m_presentlock);
    std::unique_lock lock3(m_datalock);

    if (m_pRenderer)
    {
      m_overlays.Flush();
      m_debugRenderer.Flush();

      if (!m_pRenderer->Flush(saveBuffers))
      {
        m_queued.clear();
        m_discard.clear();
        m_free.clear();
        m_mvcClock.Reset();
        m_mvcPresents=m_mvcDrops=m_mvcSolo=0;
        m_mvcAge=m_mvcMaxAge=m_mvcAhead=0;
        m_startSource = -1;
        m_startShowsAlone = false;
        m_presentsource = -1;
        m_presentsourcePast = -1;
        m_guiPresentSource = -1;
        m_planeSource = -1;
        m_offTimelineSource = -1;
        m_presentstep = PRESENT_IDLE;
        for (int i = 0; i < m_QueueSize; i++)
          m_free.push_back(i);
      }

      m_flushEvent.Set();
    }
  }
  else
  {
    m_flushEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_FLUSH);
    if (wait)
    {
      if (!m_flushEvent.Wait(1000ms))
      {
        CLog::Log(LOGERROR, "{} - timed out waiting for renderer to flush", __FUNCTION__);
        return false;
      }
      else
        return true;
    }
  }
  return true;
}

void CRenderManager::CreateRenderer()
{
  if (!m_pRenderer)
  {
    CVideoBuffer *buffer = nullptr;
    if (m_pConfigPicture)
      buffer = m_pConfigPicture->videoBuffer;

    auto renderers = VIDEOPLAYER::CRendererFactory::GetRenderers();
    for (auto &id : renderers)
    {
      if (id == "default")
        continue;

      m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer(id, buffer);
      if (m_pRenderer)
      {
        return;
      }
    }
    m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer("default", buffer);
  }
}

void CRenderManager::DeleteRenderer()
{
  if (m_pRenderer)
  {
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);

    delete m_pRenderer;
    m_pRenderer = NULL;
  }
}

bool CRenderManager::CompositeVideoCapture(KODI::RENDERING::CAPTURE::CaptureResult& result)
{
  std::unique_lock lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED || !m_pRenderer)
    return true;

  return m_pRenderer->CompositeVideoCapture(result);
}

void CRenderManager::ServiceVideoCaptures()
{
  using namespace KODI::RENDERING::CAPTURE;

  const auto captureService = CServiceBroker::GetCaptureService();
  if (!captureService)
    return;

  const auto requests = captureService->TakeActive(CaptureContent::VIDEO);
  if (requests.empty())
    return;

  // the renderer does not draw video into the framebuffer, so the copy-back
  // below would capture the GUI (if any) instead of the video; fail the request
  if (m_pRenderer->VideoBypassesFramebuffer())
  {
    for (const auto& request : requests)
    {
      CaptureResult result;
      if (m_pRenderer->CaptureVideoFrame(request->spec, result))
        captureService->Complete(request, std::move(result));
      else
        captureService->Fail(request);
    }
    return;
  }

  CRect src;
  CRect dst;
  CRect view;
  m_pRenderer->GetVideoRect(src, dst, view);

  // zoom modes push destRect past the output; the copy is clamped to the
  // visible region, so native-size targets must be sized from it too
  const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  CRect visible{dst};
  visible.Intersect(
      CRect(0.0f, 0.0f, static_cast<float>(gfx.GetWidth()), static_cast<float>(gfx.GetHeight())));

  if (!m_captureBlit)
    m_captureBlit = std::make_unique<CCaptureBlit>();

  for (const auto& request : requests)
  {
    const unsigned int width =
        request->spec.width ? request->spec.width : static_cast<unsigned int>(visible.Width());
    const unsigned int height =
        request->spec.height ? request->spec.height : static_cast<unsigned int>(visible.Height());

    CaptureResult result;
    if (m_captureBlit->Blit(visible, width, height, request->spec.format) &&
        m_captureBlit->Read(result))
    {
      result.color = GetOutputColorMetadata(*CServiceBroker::GetWinSystem());
      // the presented PQ is the content's during passthrough, so carry its
      // mastering metadata verbatim: the source peak an SDR tonemap needs.
      // NOTE: m_picture, not m_pConfigPicture, which Configure() has already
      // reset by the time this frame reaches CONFIGURED.
      result.hasDisplayMetadata = m_picture.hasDisplayMetadata;
      result.displayMetadata = m_picture.displayMetadata;
      result.hasLightMetadata = m_picture.hasLightMetadata;
      result.lightMetadata = m_picture.lightMetadata;
      result.content = CaptureContent::VIDEO; // this tap delivers video-only
      captureService->Complete(request, std::move(result));
    }
    else
      captureService->Fail(request);
  }
}

void CRenderManager::SetViewMode(int iViewMode)
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->SetViewMode(iViewMode);
  m_playerPort->VideoParamsChange();
}

RESOLUTION CRenderManager::GetResolution()
{
  RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();

  std::unique_lock lock(m_statelock);
  if (m_renderState == STATE_UNCONFIGURED)
    return res;

  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF)
    res = AM9::SelectCadenceResolution(m_fps, m_picture.iWidth, m_picture.iHeight,
                                       !m_picture.stereoMode.empty(), m_am9Gles && m_picture.am9.doubleRate);

  return res;
}

void CRenderManager::Render(bool clear, DWORD flags, DWORD alpha, bool gui)
{
  CSingleExit exitLock(CServiceBroker::GetWinSystem()->GetGfxContext());

  {
    std::unique_lock lock(m_statelock);
    if (GuiSource() == -1 || (m_renderState != STATE_CONFIGURED))
      return;
  }

  if (!gui && m_pRenderer->IsGuiLayer())
    return;

  bool presented = false;
  if (!gui || m_pRenderer->IsGuiLayer())
  {
    SPresent& m = m_Queue[GuiSource()];

    if( m.presentmethod == PRESENT_METHOD_BOB )
      PresentFields(clear, flags, alpha);
    else if( m.presentmethod == PRESENT_METHOD_BLEND )
      PresentBlend(clear, flags, alpha);
    else
      PresentSingle(clear, flags, alpha);

    presented = true;
  }

  // the just-presented region is video-only: OSD, GUI and subtitles come later
  if (presented)
    ServiceVideoCaptures();

  if (presented && !gui)
  {
    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);
    m_overlays.RenderHDROverlays(GuiSource());
  }

  if (gui)
  {
    if (!m_pRenderer->IsGuiLayer())
      m_pRenderer->Update();

    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);
    m_overlays.Render(GuiSource());

    if (m_renderDebug)
    {
      if (m_renderDebugVideo)
      {
        DEBUG_INFO_VIDEO video = m_pRenderer->GetDebugInfo(GuiSource());
        DEBUG_INFO_RENDER render = CServiceBroker::GetWinSystem()->GetDebugInfo();

        m_debugRenderer.SetInfo(video, render);
      }
      else
      {
        DEBUG_INFO_PLAYER info;

        m_playerPort->GetDebugInfo(info.audio, info.video, info.player);

        double refreshrate, clockspeed;
        int missedvblanks;
        info.vsync = StringUtils::Format("VSyncOff: {:.1f} latency: {:.3f}  ",
                                         m_clockSync.m_syncOffset / 1000,
                                         DVD_TIME_TO_MSEC(m_displayLatency) / 1000.0f);
        if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
        {
          info.vsync += StringUtils::Format("VSync: refresh:{:.3f} missed:{} speed:{:.3f}%",
                                            refreshrate, missedvblanks, clockspeed * 100);
        }

        m_debugRenderer.SetInfo(info);
      }

      m_debugRenderer.Render(src, dst, view);

      m_debugTimer.Set(1000ms);
      m_renderedDebugOverlay = true;
    }
  }

  if (m_presenting)
    return;

  const SPresent& m = m_Queue[m_presentsource];

  {
    std::unique_lock lock(m_presentlock);

    if (m_presentstep == PRESENT_FRAME)
    {
      if (m.presentmethod == PRESENT_METHOD_BOB)
        m_presentstep = PRESENT_FRAME2;
      else
        m_presentstep = PRESENT_IDLE;
    }
    else if (m_presentstep == PRESENT_FRAME2)
      m_presentstep = PRESENT_IDLE;

    if (m_presentstep == PRESENT_IDLE)
    {
      if (!m_queued.empty())
        m_presentstep = PRESENT_READY;
    }

    m_presentevent.notifyAll();
  }
}

bool CRenderManager::IsGuiLayer()
{
  {
    std::unique_lock lock(m_statelock);

    if (!m_pRenderer)
      return false;

    int index = GuiSource();
    if (index == -1)
      index = 0;
    if ((m_pRenderer->IsGuiLayer() && IsPresenting()) || m_renderedDebugOverlay ||
        m_overlays.HasVisibleOverlay(index))
      return true;

    if (m_renderDebug && m_debugTimer.IsTimePast())
      return true;
  }
  return false;
}

/* simple present method */
void CRenderManager::PresentSingle(bool clear, DWORD flags, DWORD alpha)
{
  const int source = GuiSource();
  // the vsync thread owns the past frame while presenting; that renderer draws no video here
  const int past = m_presenting ? -1 : m_presentsourcePast;
  const SPresent& m = m_Queue[source];

  if (m.presentfield == FS_BOT)
    m_pRenderer->RenderUpdate(source, past, clear, flags | RENDER_FLAG_BOT, alpha);
  else if (m.presentfield == FS_TOP)
    m_pRenderer->RenderUpdate(source, past, clear, flags | RENDER_FLAG_TOP, alpha);
  else
    m_pRenderer->RenderUpdate(source, past, clear, flags, alpha);
}

/* new simpler method of handling interlaced material, *
 * we just render the two fields right after each other */
void CRenderManager::PresentFields(bool clear, DWORD flags, DWORD alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if(m_presentstep == PRESENT_FRAME)
  {
    if( m.presentfield == FS_BOT)
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD0, alpha);
    else
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD0, alpha);
  }
  else
  {
    if( m.presentfield == FS_TOP)
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD1, alpha);
    else
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD1, alpha);
  }
}

void CRenderManager::PresentBlend(bool clear, DWORD flags, DWORD alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if( m.presentfield == FS_BOT )
  {
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_NOOSD, alpha);
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, false, flags | RENDER_FLAG_TOP, alpha / 2);
  }
  else
  {
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_NOOSD, alpha);
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, false, flags | RENDER_FLAG_BOT, alpha / 2);
  }
}

void CRenderManager::UpdateLatencyTweak()
{
  float fps = CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS();
  const bool isHDREnabled = CServiceBroker::GetWinSystem()->GetOSHDRStatus() == HDR_STATUS::HDR_ON;
  const bool isHDRUsed = isHDREnabled && (m_picture.hdrType != StreamHdrType::HDR_TYPE_NONE);

  float refresh = fps;
  m_latencyResolution = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  const RESOLUTION_INFO& mode =
      std::as_const(CDisplaySettings::GetInstance()).GetResolutionInfo(m_latencyResolution);
  m_latencyRefreshRate = fps;
  m_latencyHeight = mode.iScreenHeight;
  if (m_latencyResolution == RES_WINDOW)
    refresh = 0; // No idea about refresh rate when windowed, just get the default latency
  m_latencyTweak = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetLatencyTweak(
          refresh, isHDRUsed, mode.iScreenHeight));

  CLog::Log(LOGDEBUG, "CRenderManager::UpdateLatencyTweak - got latency tweak of {:.1f}ms with a refresh rate of {:.3f}Hz and resolution of {:d}, HDR used: {}",
    m_latencyTweak.load(), refresh, mode.iScreenHeight, isHDRUsed);
}

void CRenderManager::UpdateDisplayFps()
{
  const RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  if (res == m_displayFpsResolution && !m_displayFpsStale)
    return;

  m_am9Resignal = true;
  m_displayFpsResolution = res;
  m_displayFps = static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS());
  m_displayFpsStale = false;
}

void CRenderManager::UpdateDisplayPeriod(double displayFps)
{
  const double displayPeriod = DVD_TIME_BASE / displayFps;
  if (m_clockSync.m_enabled || displayPeriod != m_clockSync.m_displayPeriod)
    m_dvdClock.GetVsyncPhase().SetPeriods(0, displayPeriod, false);
  m_clockSync.m_enabled = false;
  m_clockSync.m_displayPeriod = displayPeriod;
}

void CRenderManager::UpdateResolution()
{
  if (m_bTriggerUpdateResolution)
  {
    if (CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo() && CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot())
    {
      if (m_amdv_wait_delay == -1)
        return;

      if (m_amdv_wait_delay > 0)
      {
        m_amdv_wait_delay--;
        return;
      }
      else if (IsSwitchGateOpen())
      {
        const RenderStereoMode user_stereo_mode =
          CServiceBroker::GetGUI()->GetStereoscopicsManager().GetStereoModeByUser();
        STEREOSCOPIC_PLAYBACK_MODE playbackMode =
          static_cast<STEREOSCOPIC_PLAYBACK_MODE>(CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
        if (!m_picture.stereoMode.empty() && m_picture.stereoMode != "mono" &&
            playbackMode == STEREOSCOPIC_PLAYBACK_MODE_ASK &&
            user_stereo_mode == RenderStereoMode::UNDEFINED)
          m_bTriggerUpdateResolution = false;

        if (m_bTriggerUpdateResolution &&
          CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF && m_fps > 0.0f)
        {
          {
            // a vsync step already past its m_switching test finishes its queue first
            std::unique_lock lock(m_statelock);
            m_switching = true;
          }
          CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(m_picture.hdrType);
          RESOLUTION res = AM9::SelectCadenceResolution(
              m_fps, m_picture.iWidth, m_picture.iHeight, !m_picture.stereoMode.empty(),
              m_am9Gles && m_picture.am9.doubleRate);
          CServiceBroker::GetWinSystem()->GetGfxContext().SetVideoResolution(res, false);
          UpdateDisplayFps();
          if(m_am9Gles && m_picture.am9.doubleRate)
          {
            const double actual=m_displayFps;
            CLog::Log(AM9::CadenceMatch(actual,m_fps)?LOGINFO:LOGWARNING,
                      "AM9 MEMC cadence HDMI target={:.3f} actual={:.3f} mode={}",
                      m_fps,actual,CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo(res).strMode);
          }
          UpdateLatencyTweak();
          if (m_pRenderer)
            m_pRenderer->Update();
          std::unique_lock lock(m_statelock);
          m_switching = false;
          if (m_presenting)
            m_pRenderer->WakeVsyncPresent();
        }
        m_bTriggerUpdateResolution = false;
        m_playerPort->VideoParamsChange();
      }
    }
  }
}

bool CRenderManager::IsSwitchGateOpen() const
{
  return m_am9Gles || !CServiceBroker::GetDataCacheCore().IsVideoHwDecoder() || aml_video_started() ||
         std::chrono::system_clock::now() - m_videostarted > std::chrono::seconds(m_render_timeout);
}

void CRenderManager::TriggerUpdateResolution(float fps, int width, int height, std::string &stereomode)
{
  if (width)
  {
    m_fps = fps;
    m_picture.iWidth = width;
    m_picture.iHeight = height;
    m_picture.stereoMode = stereomode;
  }
  {
    std::unique_lock lock(m_statelock);
    m_videostarted = std::chrono::system_clock::now();
  }
  m_bTriggerUpdateResolution = true;
}

void CRenderManager::ToggleDebug()
{
  bool isEnabled = !m_renderDebug;
  if (isEnabled)
    m_debugRenderer.Initialize();
  else
    m_debugRenderer.Dispose();

  m_renderDebug = isEnabled;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = false;
}

void CRenderManager::ToggleDebugVideo()
{
  bool isEnabled = !m_renderDebug;
  if (isEnabled)
    m_debugRenderer.Initialize();
  else
    m_debugRenderer.Dispose();

  m_renderDebug = isEnabled;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = true;
}

void CRenderManager::SetSubtitleVerticalPosition(int value, bool save)
{
  m_overlays.SetSubtitleVerticalPosition(value, save);
}

bool CRenderManager::AddVideoPicture(const VideoPicture& picture, volatile std::atomic_bool& bStop, EINTERLACEMETHOD deintMethod, bool wait)
{
  std::unique_lock lock(m_presentlock);

  if (m_free.empty())
    return false;

  int index = m_free.front();

  {
    std::unique_lock lock(m_datalock);
    if (!m_pRenderer)
      return false;

    m_pRenderer->AddVideoPicture(picture, index);
  }


  // set fieldsync if picture is interlaced
  EFIELDSYNC displayField = FS_NONE;
  if (picture.iFlags & DVP_FLAG_INTERLACED)
  {
    if (deintMethod != EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE)
    {
      if (picture.iFlags & DVP_FLAG_TOP_FIELD_FIRST)
        displayField = FS_TOP;
      else
        displayField = FS_BOT;
    }
  }

  EPRESENTMETHOD presentmethod = PRESENT_METHOD_SINGLE;
  if (deintMethod == VS_INTERLACEMETHOD_NONE)
  {
    presentmethod = PRESENT_METHOD_SINGLE;
    displayField = FS_NONE;
  }
  else
  {
    if (displayField == FS_NONE)
      presentmethod = PRESENT_METHOD_SINGLE;
    else
    {
      if (deintMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
        presentmethod = PRESENT_METHOD_BLEND;
      else if (deintMethod == VS_INTERLACEMETHOD_RENDER_BOB)
        presentmethod = PRESENT_METHOD_BOB;
      else
      {
        if (!m_pRenderer->WantsDoublePass())
          presentmethod = PRESENT_METHOD_SINGLE;
        else
          presentmethod = PRESENT_METHOD_BOB;
      }
    }
  }


  SPresent& m = m_Queue[index];
  m.presentfield = displayField;
  m.presentmethod = presentmethod;
  m.pts = picture.pts;
  m.mvcFps = picture.am9.pacedMVC ? picture.am9.targetFps : 0.0;
  m.mvcDuration = picture.am9.pacedMVC ? picture.am9.pairDuration : 0.0;
  m.mvcStream = picture.am9.streamId;
  m_queued.push_back(m_free.front());
  m_free.pop_front();
  m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());

  // signal to any waiters to check state
  if (m_presentstep == PRESENT_IDLE)
  {
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (wait)
  {
    m_startSource = index;
    m_startShowsAlone = false;
    m_forceNext = true;
    XbmcThreads::EndTime<> endtime(200ms);
    while (m_presentstep == PRESENT_READY)
    {
      m_presentevent.wait(lock, 20ms);
      if(endtime.IsTimePast() || bStop)
      {
        if (!bStop)
        {
          CLog::Log(LOGWARNING, "CRenderManager::AddVideoPicture - timeout waiting for render");
        }
        break;
      }
    }
    m_forceNext = false;
  }

  return true;
}

void CRenderManager::AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int depth)
{
  int idx;
  {
    std::unique_lock lock(m_presentlock);
    if (m_free.empty())
      return;
    idx = m_free.front();
  }
  std::unique_lock lock(m_datalock);
  m_overlays.AddOverlay(std::move(o), pts, idx, depth);
}

bool CRenderManager::Supports(ERENDERFEATURE feature) const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(feature);
  else
    return false;
}

bool CRenderManager::Supports(ESCALINGMETHOD method) const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(method);
  else
    return false;
}

int CRenderManager::WaitForBuffer(volatile std::atomic_bool& bStop,
                                  std::chrono::milliseconds timeout)
{
  std::unique_lock lock(m_presentlock);

  // check if gui is active and discard buffer if not
  // this keeps videoplayer going
  if (!m_bRenderGUI || !g_application.GetRenderGUI())
  {
    m_bRenderGUI = false;
    double presenttime = 0;
    double clock = m_dvdClock.GetClock();
    if (!m_queued.empty())
    {
      int idx = m_queued.front();
      presenttime = m_Queue[idx].pts;
    }
    else
      presenttime = clock + 0.02;

    auto sleeptime = std::chrono::milliseconds(static_cast<int>((presenttime - clock) * 1000));
    if (sleeptime < 0ms)
      sleeptime = 0ms;
    sleeptime = std::min(sleeptime, 20ms);
    m_presentevent.wait(lock, sleeptime);
    DiscardBuffer();
    return 0;
  }

  XbmcThreads::EndTime<> endtime{timeout};
  while(m_free.empty())
  {
    m_presentevent.wait(lock, std::min(50ms, timeout));
    if (endtime.IsTimePast() || bStop)
    {
      return -1;
    }
  }

  const int level = m_queued.size() + m_discard.size();
  const int index = m_free.front();
  // the vsync thread never waits behind the overlay lock
  if (m_presenting)
    lock.unlock();

  // make sure overlay buffer is released, this won't happen on AddOverlay
  m_overlays.Release(index);

  // return buffer level
  return level;
}

bool CRenderManager::PrepareMVCFrame()
{
  // FrameMove holds the presentation lock. One source pair stays in the
  // renderer across two or three HDMI refreshes; never enqueue phases.
  const int head=!m_queued.empty()?m_queued.front():m_presentsource;
  if (head<0 || m_Queue[head].mvcFps<=0.0)
    return false;
  if (m_dvdClock.GetClockSpeed()<0.0)
  {
    m_pRenderer->SetAM9Presentation(-1,0.f,0,false);
    m_mvcClock.Reset();
    return false;
  }
  if (!m_showVideo && !m_forceNext)
    return true;

  if (!m_queued.empty())
    m_presentTimer.Set(1000ms);

  const bool commit=m_videoDelayCommit.exchange(false);
  const int videoDelay=m_videoDelay;
  if (videoDelay!=m_appliedVideoDelay)
  {
    m_dvdClock.GetVsyncPhase().ShiftVsyncPhase(DVD_MSEC_TO_TIME(videoDelay-m_appliedVideoDelay));
    m_appliedVideoDelay=videoDelay;
  }
  if (commit)m_dvdClock.GetVsyncPhase().CommitVsyncShift();

  const int active=m_presentsource;
  const auto& first=m_Queue[head];
  const bool paused=m_dvdClock.IsPaused();
  int epoch=0;
  double adjust=0.0;
  const double display=m_displayFps;
  const double clock=display>0.0?GetVsyncEdgeClock(epoch,adjust):m_dvdClock.GetClock();
  m_displayLatency=CalcDisplayLatency(head);
  const double latency=m_displayLatency;
  const double anchor=active>=0 && m_Queue[active].mvcStream==first.mvcStream
                           ? m_Queue[active].pts:first.pts;
  const uint64_t previousTick=m_mvcClock.tick;
  const double sample=m_mvcClock.Sample(clock+latency,anchor,
                                         display>0.0?display:first.mvcFps,
                                         first.mvcStream,paused,m_forceNext);
  AM9::mvcPresented.Publish(first.mvcStream,sample);

  int chosen=-1;
  if (!m_queued.empty() && (m_forceNext || !paused || active<0))
  {
    // Drop only whole, obsolete source pairs. A timestamp within a pair
    // determines the synthesis phase, regardless of when it was queued.
    for (int index:m_queued)
    {
      if (m_Queue[index].mvcFps<=0.0 ||
          m_Queue[index].mvcStream!=first.mvcStream)
        break;
      if (!m_forceNext && !AM9::MVCPairDue(m_Queue[index].pts,sample))
        break;
      chosen=index;
      if (m_forceNext)break;
    }
  }

  if (chosen>=0)
  {
    while(m_queued.front()!=chosen)
    {
      m_discard.push_back(m_queued.front());
      m_queued.pop_front();
      ++m_QueueSkip;
      ++m_mvcDrops;
    }
    if(m_presentsourcePast>=0)
    {
      m_discard.push_back(m_presentsourcePast);
      m_presentsourcePast=-1;
    }
    if(active>=0)m_discard.push_back(active);
    m_presentsource=chosen;
    m_queued.pop_front();
    m_presentstep=PRESENT_FRAME;
    m_presentevent.notifyAll();
  }
  else if (m_presentstep!=PRESENT_FRAME)
    m_presentstep=m_queued.empty()?PRESENT_IDLE:PRESENT_READY;

  if(m_presentsource<0)return true;
  const auto& pair=m_Queue[m_presentsource];
  const double lag=std::max(0.0,sample-pair.pts-pair.mvcDuration);
  const bool held=lag>1000.0;
  const float phase=AM9::MVCPhase(sample,pair.pts,pair.mvcDuration);
  m_pRenderer->SetAM9Presentation(m_presentsource,phase,m_mvcClock.tick,held);
  m_presentpts=std::clamp(sample,pair.pts,pair.pts+std::max(0.0,pair.mvcDuration))-latency;
  m_lateframes=0;
  if(m_displayReset){m_displayReset=false;m_QueueSkip=0;}

  if(m_mvcClock.tick!=previousTick && !paused)
  {
    const auto& newest=m_queued.empty()?pair:m_Queue[m_queued.back()];
    m_mvcAhead+=(newest.pts+newest.mvcDuration-sample)/1000.0;
    m_mvcAge+=lag/1000.0;
    m_mvcMaxAge=std::max(m_mvcMaxAge,lag/1000.0);
    if(held)++m_mvcSolo;
    if(++m_mvcPresents==300)
    {
      CLog::Log(LOGINFO,"AM9 MEMC MVC clock lagMs={:.1f} maxMs={:.1f} held={} pairDrops={} queued={} aheadMs={:.1f}",
                m_mvcAge/300.0,m_mvcMaxAge,m_mvcSolo,m_mvcDrops,m_queued.size(),m_mvcAhead/300.0);
      m_mvcAge=m_mvcMaxAge=m_mvcAhead=0;
      m_mvcPresents=m_mvcDrops=m_mvcSolo=0;
    }
  }
  return true;
}

void CRenderManager::PrepareNextRender()
{
  if (m_queued.empty())
  {
    CLog::Log(LOGERROR, "CRenderManager::PrepareNextRender - asked to prepare with nothing available");
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
    return;
  }

  if (!m_showVideo && !m_forceNext)
    return;

  // a phase shift can move the clock, so it goes before the clock of the release is taken;
  // a commit is taken first, so the delays set before it are applied before it is passed on
  const bool commit = m_videoDelayCommit.exchange(false);
  const int videoDelay = m_videoDelay;
  if (videoDelay != m_appliedVideoDelay)
  {
    m_dvdClock.GetVsyncPhase().ShiftVsyncPhase(DVD_MSEC_TO_TIME(videoDelay - m_appliedVideoDelay));
    m_appliedVideoDelay = videoDelay;
  }
  if (commit)
    m_dvdClock.GetVsyncPhase().CommitVsyncShift();

  double vsyncAdjust = 0.0;
  const double frameOnScreen = m_presenting ? GetVsyncEdgeClock(m_releaseClockEpoch, vsyncAdjust)
                                            : m_dvdClock.GetClock(m_releaseClockEpoch, vsyncAdjust);
  m_releaseClock = frameOnScreen + vsyncAdjust;
  m_releaseClockTaken = true;
  const double frametime =
      1.0 / static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()) *
      DVD_TIME_BASE;

  m_displayLatency = CalcDisplayLatency(m_queued.front());

  // While the clock is paused, frameOnScreen does not advance, so adding the display
  // latency would pick a frame ahead of the one actually shown. That only holds for
  // renderers that draw the video into our framebuffer and re-pick every refresh.
  // Renderers that hand frames to a hardware plane queue (VideoBypassesFramebuffer)
  // cannot take a released frame back: frames released without the latency during an
  // internal pause (caching, display reset) keep that lead and video stays ahead of audio.
  const bool isPaused =
      m_dvdClock.IsPaused() && !(m_pRenderer && m_pRenderer->VideoBypassesFramebuffer());
  double renderPts = frameOnScreen;
  if (!isPaused)
    renderPts += m_displayLatency;

  const double clockSpeed = m_dvdClock.GetClockSpeed();
  const double nextFramePts =
      clockSpeed < 0 ? renderPts : m_Queue[m_queued.front()].pts;

  if (m_clockSync.m_enabled && !m_presenting)
  {
    double err = fmod(renderPts - nextFramePts, frametime);
    m_clockSync.m_error += err;
    m_clockSync.m_errCount ++;
    if (m_clockSync.m_errCount > 30)
    {
      const double average = m_clockSync.m_error / m_clockSync.m_errCount;
      m_clockSync.m_syncOffset = average;
      m_clockSync.m_error = 0;
      m_clockSync.m_errCount = 0;

      m_dvdClock.SetVsyncAdjust(-average);
    }
    if (!isPaused)
      renderPts += frametime / 2 - m_clockSync.m_syncOffset;
  }
  else if (m_clockSync.m_enabled)
  {
    // the vsync thread reads the phase at the vsync that releases a picture; another thread can
    // fold it into the clock or drop it, so the release takes it with its clock
    if (!isPaused)
      renderPts += m_clockSync.m_phasePeriod / 2 + vsyncAdjust;
  }
  else
  {
    // the vsync thread leaves the phase to CheckEnableClockSync, which can hold it pending
    if (!m_presenting)
      m_dvdClock.SetVsyncAdjust(0);
    // with no lock to the display, release at the nearest vsync
    if (!isPaused)
      renderPts += frametime / 2;
  }

  CLog::LogFC(LOGDEBUG, LOGAVTIMING,
              "frameOnScreen: {:.3f} renderPts: {:.3f} nextFramePts: {:.3f} -> diff: {:.3f}  render: {:d} "
              "forceNext: {:d}",
              frameOnScreen / DVD_TIME_BASE, renderPts / DVD_TIME_BASE, nextFramePts / DVD_TIME_BASE,
              (renderPts - nextFramePts) / DVD_TIME_BASE, renderPts >= nextFramePts, m_forceNext);

  bool combined = false;
  if (m_presentsourcePast >= 0)
  {
    m_discard.push_back(m_presentsourcePast);
    m_presentsourcePast = -1;
    combined = true;
  }

  if (renderPts >= nextFramePts || m_forceNext)
  {
    // see if any future queued frames are already due
    auto iter = m_queued.begin();
    int idx = *iter;
    int lateframes = 0;

    while (iter != m_queued.end())
    {
      // the slot for rendering in time is [pts .. (pts + frametime)]
      // renderer/drivers have internal queues, being slightly late here does not mean that
      // we are really late. The likelihood that we recover decreases the greater m_lateframes
      // get. Skipping a frame is easier than having decoder dropping one (lateframes > 10)
      double x = (m_lateframes <= 6) ? 0.98 : 0;
      if (renderPts < m_Queue[*iter].pts + x * frametime)
        break;
      lateframes++;
      idx = *iter;
      ++iter;
    }

    // skip late frames
    while (m_queued.front() != idx)
    {
      m_presentsourcePast = m_queued.front();
      m_queued.pop_front();

      if (m_presentsourcePast >= 0)
      {
        m_discard.push_back(m_presentsourcePast);
        m_QueueSkip++;
        m_presentsourcePast = -1;
      }
    }

    if (m_displayReset)
    {
      m_QueueSkip = 0;
      m_lateframes = 0;
      m_displayReset = false;
    }

    if (lateframes)
      m_lateframes += lateframes;
    else
      m_lateframes = 0;

    m_presentstep = PRESENT_FLIP;
    if (m_presentsource != -1)
      m_discard.push_back(m_presentsource);
    m_presentsource = idx;
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency;
    m_presentevent.notifyAll();

    m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
  }
  else if (!combined && renderPts > (nextFramePts - frametime))
  {
    m_lateframes = 0;
    // a picture released early to the vsync presenter is shown early
    if (m_presenting)
      return;
    m_presentstep = PRESENT_FLIP;
    m_presentsourcePast = m_presentsource;
    m_presentsource = m_queued.front();
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency - frametime / 2;
    m_presentevent.notifyAll();
  }
}

double CRenderManager::CalcReleaseLead(int index)
{
  const int presentLatency = m_pRenderer->GetPresentLatency();
  const double displayLatency =
      presentLatency >= 0
          ? presentLatency * 1000.0 / m_displayFps + m_pRenderer->GetPresentHold(index)
          : static_cast<double>(
                CServiceBroker::GetWinSystem()->GetGfxContext().GetDisplayLatency());

  return m_latencyTweak + displayLatency;
}

double CRenderManager::CalcDisplayLatency(int index)
{
  return DVD_MSEC_TO_TIME(
      CalcReleaseLead(index) - m_appliedVideoDelay -
      static_cast<double>(CServiceBroker::GetWinSystem()->GetFrameLatencyAdjustment()));
}

bool CRenderManager::IsRefreshSwitchPending() const
{
  const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  return m_bTriggerUpdateResolution && gfx.IsFullScreenVideo() && gfx.IsFullScreenRoot() &&
         m_fps > 0.0f &&
         CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
             CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF;
}

std::optional<double> CRenderManager::GetReleaseLead()
{
  std::unique_lock lock(m_statelock);

  if (m_renderState != STATE_CONFIGURED || !m_pRenderer)
    return UNKNOWN_RELEASE_LEAD_MS;

  if (m_am9Clocked)
  {
    const bool pending=IsRefreshSwitchPending() && IsSwitchGateOpen();
    std::unique_lock lock2(m_presentlock);
    if (pending || m_switching || m_displayFpsStale)
      return {};
    // Allow the decoder, NPU and GLSL initialization to prime before the
    // media clock reaches the first source PTS. This is a startup lead,
    // not a video-only offset; audio still uses the original timestamps.
    return std::max(UNKNOWN_RELEASE_LEAD_MS,CalcReleaseLead(m_startSource))+120.0;
  }
  if (m_pRenderer->GetPresentLatency() < 0)
    return UNKNOWN_RELEASE_LEAD_MS;

  // no lead until the display mode of a pending refresh switch is applied. A start picture the
  // kernel took and reported as a frame opens the switch's gate by itself; any other start
  // switches after the pictures the clock releases
  const bool switchPending = IsRefreshSwitchPending();
  const bool gateOpen = switchPending && IsSwitchGateOpen();

  std::unique_lock lock2(m_presentlock);
  if ((switchPending && (m_startShowsAlone || gateOpen)) || m_switching || m_displayFpsStale)
    return {};

  return CalcReleaseLead(m_startSource);
}

void CRenderManager::DiscardBuffer()
{
  std::unique_lock lock2(m_presentlock);

  m_startSource = -1;
  m_startShowsAlone = false;
  m_mvcClock.Reset();
  m_mvcPresents=m_mvcDrops=m_mvcSolo=0;
  m_mvcAge=m_mvcMaxAge=m_mvcAhead=0;
  while(!m_queued.empty())
  {
    m_discard.push_back(m_queued.front());
    m_queued.pop_front();
  }
  m_offTimelineSource = m_presentsource;

  if(m_presentstep == PRESENT_READY)
    m_presentstep = PRESENT_IDLE;
  m_presentevent.notifyAll();
}

bool CRenderManager::GetStats(int &lateframes, double &pts, int &queued, int &discard)
{
  std::unique_lock lock(m_presentlock);
  lateframes = m_lateframes / 10;
  pts = m_presentpts;
  queued = m_queued.size();
  discard  = m_discard.size();
  return true;
}

void CRenderManager::CheckEnableClockSync()
{
  std::unique_lock lock(m_statelock);

  // refresh rate can be a multiple of video fps
  double diff = 1.0;
  int framesPerVsync = 1;
  const double displayFps = m_displayFps;

  // Source pairs are 24 Hz, not a 60 Hz PTS lattice. The clocked path
  // samples the display edge itself and must not feed that mismatch back
  // into Kodi's ordinary per-picture vsync phase tracker.
  if (m_am9Clocked && displayFps>0.0)
  {
    UpdateDisplayPeriod(displayFps);
    m_dvdClock.SetVsyncAdjust(0);
    m_playerPort->UpdateClockSync(false);
    return;
  }

  if (m_fps != 0)
  {
    double fps = static_cast<double>(m_fps);
    double refreshrate, clockspeed;
    int missedvblanks;
    if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
    {
      fps *= clockspeed;
    }
    framesPerVsync = std::max(1, static_cast<int>(std::round(fps / displayFps)));

    diff = displayFps / fps;
    if (diff < 1.0)
      diff = 1.0 / diff;

    // Calculate distance from nearest integer proportion
    diff = std::abs(std::round(diff) - diff);
  }

  if (diff < 0.0005)
  {
    double phasePeriod = DVD_TIME_BASE / displayFps;
    if (m_presenting)
      phasePeriod /= framesPerVsync;
    if (!m_clockSync.m_enabled || phasePeriod != m_clockSync.m_phasePeriod)
    {
      // a phase read on another grid or before clock sync was on does not hold
      if (m_presenting)
      {
        m_clockSync.m_syncOffset = 0;
        m_dvdClock.GetVsyncPhase().SetVsyncPhasePending();
      }
      // the clock keeps the periods from a change to the next one or a reset
      m_dvdClock.GetVsyncPhase().SetPeriods(m_presenting ? phasePeriod : 0, phasePeriod, true);
    }
    m_clockSync.m_enabled = true;
    m_clockSync.m_phasePeriod = phasePeriod;
  }
  else
  {
    UpdateDisplayPeriod(displayFps);
    // a start sync waits for the refresh rate that the pending switch sets
    if (m_presenting && IsRefreshSwitchPending())
      m_dvdClock.GetVsyncPhase().SetVsyncPhasePending();
    else
      m_dvdClock.SetVsyncAdjust(0);
  }

  m_playerPort->UpdateClockSync(m_clockSync.m_enabled);
}
