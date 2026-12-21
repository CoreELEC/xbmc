/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "DebugRenderer.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodec.h"
#include "cores/VideoPlayer/VideoRenderers/BaseRenderer.h"
#include "cores/VideoPlayer/VideoRenderers/OverlayRenderer.h"
#include "cores/VideoSettings.h"
#include "threads/CriticalSection.h"
#include "threads/Event.h"
#include "threads/SystemClock.h"
#include "utils/Geometry.h"
#include "windowing/Resolution.h"

#include <atomic>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>

#include "PlatformDefs.h"

namespace KODI
{
namespace RENDERING
{
namespace CAPTURE
{
class CCaptureBlit;
}
} // namespace RENDERING
} // namespace KODI

struct VideoPicture;

class CWinRenderer;
class CLinuxRenderer;
class CLinuxRendererGL;
class CLinuxRendererGLES;
class CRenderManager;
struct DEBUG_INFO_PLAYER;

class IRenderMsg
{
  friend CRenderManager;
public:
  virtual ~IRenderMsg() = default;
protected:
  virtual void VideoParamsChange() = 0;
  //! \brief Fill the player's rows of \p info.
  virtual void GetDebugInfo(DEBUG_INFO_PLAYER& info) = 0;
  virtual void UpdateClockSync(bool enabled) = 0;
  virtual void UpdateRenderInfo(CRenderInfo &info) = 0;
  virtual void UpdateRenderBuffers(int queued, int discard, int free) = 0;
  virtual void UpdateGuiRender(bool gui) = 0;
  virtual void UpdateVideoRender(bool video) = 0;
  virtual CVideoSettings GetVideoSettings() const = 0;
};

class CRenderManager
{
public:
  CRenderManager(CDVDClock &clock, IRenderMsg *player);
  virtual ~CRenderManager();

  // Functions called from render thread
  void GetVideoRect(CRect& source, CRect& dest, CRect& view) const;
  float GetAspectRatio() const;
  unsigned int GetOrientation() const;
  void FrameMove();
  void FrameWait(std::chrono::milliseconds duration);
  void Render(bool clear, DWORD flags = 0, DWORD alpha = 255, bool gui = true);
  bool CompositeVideoCapture(KODI::RENDERING::CAPTURE::CaptureResult& result);

  RESOLUTION GetResolution();
  void UpdateResolution();
  void TriggerUpdateResolution(float fps, int width, int height, std::string &stereomode);
  void VideoStreamClosed();
  void SetViewMode(int iViewMode);
  void PreInit();
  void UnInit();
  bool Flush(bool wait, bool saveBuffers);
  bool IsConfigured() const;
  void ToggleDebug();
  void ToggleDebugVideo();

  /*!
   * \brief Set the subtitle vertical position,
   * it depends on current screen resolution
   * \param value The subtitle position in pixels
   * \param save If true, the value will be saved to resolution info
   */
  void SetSubtitleVerticalPosition(const int value, bool save);

  // Functions called from GUI
  bool Supports(ERENDERFEATURE feature) const;
  bool Supports(ESCALINGMETHOD method) const;

  int GetSkippedFrames()  { return m_QueueSkip; }
  void DisplayReset() { m_displayReset = true; }
  //! Any thread: a display mode was applied, so the next FrameMove reads its refresh rate again
  void OnResetDisplay() { m_displayFpsStale = true; }

  bool Configure(const VideoPicture& picture, float fps, unsigned int orientation, int buffers = 0);
  bool AddVideoPicture(const VideoPicture& picture, volatile std::atomic_bool& bStop, EINTERLACEMETHOD deintMethod, bool wait);
  void AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int depth = 0);
  void ShowVideo(bool enable);

  /*!
   * \brief True if any subtitle/overlay is visible on the current presented
   *  frame. Per-frame accurate. See OVERLAY::CRenderer::HasVisibleOverlay
   *  for the libass vs PGS/DVB/SPU details.
   *
   *  Must be called after CRenderManager::FrameMove has run this frame
   *  (which calls PrepareOverlays). Reads cached state; cheap.
   */
  bool HasVisibleOverlay() const { return m_overlays.HasVisibleOverlay(GuiSource()); }

  /**
   * If player uses buffering it has to wait for a buffer before it calls
   * AddVideoPicture and AddOverlay. It waits for max 50 ms before it returns -1
   * in case no buffer is available. Player may call this in a loop and decides
   * by itself when it wants to drop a frame.
   */
  int WaitForBuffer(volatile std::atomic_bool& bStop,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(100));

  /**
   * Can be called by player for lateness detection. This is done best by
   * looking at the end of the queue.
   */
  bool GetStats(int &lateframes, double &pts, int &queued, int &discard);

  /**
   * Video player call this on flush in order to discard any queued frames
   */
  void DiscardBuffer();

  void SetDelay(int delay) { m_videoDelay = delay; }
  int GetDelay() { return m_videoDelay; }
  // the audio books what it has not followed of the delay changes set so far
  void CommitDelay() { m_videoDelayCommit = true; }

  /*!
   * \brief How far ahead of the clock the picture on screen is, in DVD clock units.
   */
  double GetDisplayLatency() const { return m_displayLatency; }

  /**
   * The time in ms from the release of the start picture to its scan-out, without the video
   * delay; 100 until a renderer is configured or when it does not know its present latency,
   * empty while the render loop configures the renderer or switches the display mode, while a
   * refresh switch is pending that can apply before the clock starts, or while the display fps
   * is stale after a display reset
   */
  std::optional<double> GetReleaseLead();

  void SetVideoSettings(const CVideoSettings& settings);

protected:
  class CPresentThread;

  void PresentSingle(bool clear, DWORD flags, DWORD alpha);
  void PresentFields(bool clear, DWORD flags, DWORD alpha);
  void PresentBlend(bool clear, DWORD flags, DWORD alpha);

  void PrepareNextStep();
  void PrepareNextRender();
  bool IsPresenting();
  bool IsGuiLayer();

  bool Configure();
  //! Video thread: waits until the render loop has configured the renderer or applied the switch
  void WaitForStateEvent();
  void CreateRenderer();
  void DeleteRenderer();

  //! Video-only tap: serve VIDEO capture requests from the just-presented frame.
  void ServiceVideoCaptures();

  //! false when the switch waits for the user to pick a stereo mode
  bool SwitchResolution(bool atConfigure);
  void UpdateLatencyTweak();
  //! Under m_statelock: the picture gate of a refresh switch: software decode, or the hardware
  //! decoder has started its output or timed out since the trigger
  bool IsSwitchGateOpen() const;
  //! Render thread: reads the refresh rate of the display mode when the mode changes or is applied
  //! again
  void UpdateDisplayFps();
  //! Under m_statelock: turns the clock sync off and sets the display period to a refresh of
  //! `displayFps`, writing the clock only when either changes
  void UpdateDisplayPeriod(double displayFps);
  //! Release lead in ms of the picture at `index` without the video delay and the per-frame
  //! adjustment; needs m_pRenderer and m_presentlock
  double CalcReleaseLead(int index);
  //! Display latency in DVD time the release of the picture at `index` picks with; needs
  //! m_pRenderer and m_presentlock
  double CalcDisplayLatency(int index);
  //! Presenter thread: the clock and its epoch at the latest vsync edge at or before the read;
  //! the clock as read while paused or with no vblank published near the read. The vsync adjust
  //! is the one read with the clock.
  double GetVsyncEdgeClock(int& epoch, double& vsyncAdjust);
  //! Under m_statelock: the playing video has a refresh switch configured that
  //! UpdateResolution has yet to apply
  bool IsRefreshSwitchPending() const;
  void CheckEnableClockSync();

  //! The vsync thread picks and presents; the render loop draws the frame it last presented
  void StartPresentThread();
  void StopPresentThread();
  void PresentFromVsync();
  int GuiSource() const { return m_presenting ? m_guiPresentSource : m_presentsource; }

  CBaseRenderer *m_pRenderer = nullptr;
  //! Owns the video tap's private FBO; render-thread only, reset in UnInit
  std::unique_ptr<KODI::RENDERING::CAPTURE::CCaptureBlit> m_captureBlit;
  OVERLAY::CRenderer m_overlays;
  CDebugRenderer m_debugRenderer;
  mutable CCriticalSection m_statelock;
  CCriticalSection m_presentlock;
  CCriticalSection m_datalock;
  std::atomic_bool m_bTriggerUpdateResolution{false};
  //! Under m_statelock: set by a trigger that carries the stream size (the hints at the open, or
  //! a halved frame rate), cleared once the next picture reaches Configure or the stream closes
  std::atomic_bool m_awaitConfigure{false};
  //! The video thread waits in Configure for the render loop to apply the triggered switch
  std::atomic_bool m_switchAtConfigure{false};
  bool m_bRenderGUI = true;
  bool m_renderedDebugOverlay = false;
  bool m_renderDebug = false;
  bool m_renderDebugVideo = false;
  XbmcThreads::EndTime<> m_debugTimer;
  std::atomic_bool m_showVideo = {false};

  enum EPRESENTSTEP
  {
    PRESENT_IDLE     = 0
  , PRESENT_FLIP
  , PRESENT_FRAME
  , PRESENT_FRAME2
  , PRESENT_READY
  };

  enum EPRESENTMETHOD
  {
    PRESENT_METHOD_SINGLE = 0,
    PRESENT_METHOD_BLEND,
    PRESENT_METHOD_BOB,
  };

  enum ERENDERSTATE
  {
    STATE_UNCONFIGURED = 0,
    STATE_CONFIGURING,
    STATE_CONFIGURED,
  };
  ERENDERSTATE m_renderState = STATE_UNCONFIGURED;
  CEvent m_stateEvent;

  /// Display latency tweak value from AdvancedSettings for the current refresh rate
  /// in milliseconds
  std::atomic<double> m_latencyTweak{0.0};
  RESOLUTION m_latencyResolution{RES_INVALID};
  float m_latencyRefreshRate{0.0f};
  int m_latencyHeight{0};
  /// Display latency updated in PrepareNextRender in DVD clock units, includes m_latencyTweak
  std::atomic<double> m_displayLatency = 0.0;
  //! Set by the render thread, read by any thread: the refresh rate of the display mode
  std::atomic<double> m_displayFps{0.0};
  //! Render thread: the display mode m_displayFps was read from
  RESOLUTION m_displayFpsResolution{RES_INVALID};
  //! Set by any thread at a mode apply, cleared by the render thread when it reads m_displayFps
  std::atomic_bool m_displayFpsStale{true};
  std::atomic_int m_videoDelay = {};
  // the video delay the release and the clock sync phase use, presenter or render thread only
  int m_appliedVideoDelay{0};
  std::atomic_bool m_videoDelayCommit{false};

  int m_QueueSize = 2;
  int m_QueueSkip = 0;

  struct SPresent
  {
    double         pts;
    EFIELDSYNC     presentfield;
    EPRESENTMETHOD presentmethod;

    //! \brief VideoPicture::contentRect, held per buffer.
    CRectInt contentRect;
  } m_Queue[NUM_BUFFERS]{};

  std::deque<int> m_free;
  std::deque<int> m_queued;
  std::deque<int> m_discard;

  std::unique_ptr<VideoPicture> m_pConfigPicture;
  //! m_pConfigPicture differs from the pictures before it in size alone
  bool m_configSizeOnly = false;

  VideoPicture m_picture{};

  float m_fps = 0.0;
  unsigned int m_orientation = 0;
  int m_NumberBuffers = 0;
  int m_lateframes = -1;
  double m_presentpts = 0.0;
  EPRESENTSTEP m_presentstep = PRESENT_IDLE;
  XbmcThreads::EndTime<> m_presentTimer;
  bool m_forceNext = false;
  int m_presentsource = -1;
  int m_presentsourcePast = -1;
  //! Under m_presentlock: the start picture a forced pick queued, -1 until a start queues one
  int m_startSource{-1};
  //! Under m_presentlock: the vsync presenter handed the start picture to the plane, the renderer
  //! kept it and the decoder reported it as a progressive frame, which the kernel shows by itself
  bool m_startShowsAlone{false};
  XbmcThreads::ConditionVariable m_presentevent;
  CEvent m_flushEvent;
  CEvent m_initEvent;
  CDVDClock &m_dvdClock;
  IRenderMsg *m_playerPort;
  int m_render_timeout;

  struct CClockSync
  {
    void Reset();
    double m_error;
    int m_errCount;
    double m_syncOffset;
    bool m_hasOffset;
    bool m_enabled;
    double m_phasePeriod;
    // the display period set while the clock sync is off, 0 after a reset
    double m_displayPeriod;
  };
  CClockSync m_clockSync;

  std::chrono::time_point<std::chrono::system_clock> m_videostarted;
  bool m_displayReset = false;

  //! Held across every start and stop of the thread and the renderer deletes that follow;
  //! never taken by the thread itself or while holding another render manager lock.
  //! GetReleaseLead only tries it
  std::mutex m_presentThreadLock;
  std::unique_ptr<CPresentThread> m_presentThread;
  std::atomic_bool m_presenting{false};
  //! Set by the render loop around a display mode switch, under m_statelock; the vsync thread
  //! does not pick meanwhile
  bool m_switching{false};
  //! Under m_statelock: when the last display mode switch ended
  std::chrono::steady_clock::time_point m_switchEnd{};
  int m_guiPresentSource{-1};
  //! Vsync thread, under m_presentlock: the frame on the video plane when a GUI flip made now
  //! latches
  int m_planeSource{-1};
  //! Under m_presentlock: a discarded frame left on the plane until a new one replaces it
  int m_offTimelineSource{-1};
  //! Under m_presentlock: the clock with the vsync adjust and its epoch of the last release
  //! decision, and whether the current vsync step made one
  double m_releaseClock{0.0};
  int m_releaseClockEpoch{0};
  bool m_releaseClockTaken{false};
};
