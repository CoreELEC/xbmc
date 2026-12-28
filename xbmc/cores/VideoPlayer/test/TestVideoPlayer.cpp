/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "FileItem.h"
#include "ServiceBroker.h"
#include "cores/IPlayerCallback.h"
#include "cores/VideoPlayer/DVDDemuxers/DVDDemux.h"
#include "cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.h"
#include "cores/VideoPlayer/DVDInputStreams/DVDInputStream.h"
#include "cores/VideoPlayer/DVDOverlayContainer.h"
#include "cores/VideoPlayer/Interface/InputStreamConstants.h"
#include "cores/VideoPlayer/VideoPlayer.h"
#include "input/actions/Action.h"
#include "input/actions/ActionIDs.h"
#include "jobs/JobManager.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "threads/Event.h"

#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <thread>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

class CTestPlayerCallback : public IPlayerCallback
{
public:
  void OnPlayBackEnded() override {}
  void OnPlayBackStarted(const CFileItem& file) override {}
  void OnPlayBackStopped() override {}
  void OnPlayBackError() override {}
  void OnQueueNextItem() override {}
};

enum class TestSeekStep
{
  NORMAL,
  LARGE,
};

class CTestDemux : public CDVDDemux
{
public:
  explicit CTestDemux(bool streaming = false) : m_isStreaming(streaming) {}
  bool Reset() override { return true; }
  void Flush() override {}
  void Abort() override {}
  DemuxPacket* Read() override { return nullptr; }
  bool SeekTime(double time, bool backwards = false, double* startpts = nullptr) override
  {
    return true;
  }
  CDemuxStream* GetStream(int iStreamId) const override { return nullptr; }
  std::vector<CDemuxStream*> GetStreams() const override { return {}; }
  int GetNrOfStreams() const override { return 0; }
  bool IsStreaming() const override { return m_isStreaming; }

private:
  bool m_isStreaming{false};
};

/*!
 * \brief Blocks in Read until it is released.
 */
class CTestBlockingDemux : public CTestDemux
{
public:
  DemuxPacket* Read() override
  {
    m_entered.Set();
    m_release.Wait();
    return nullptr;
  }

  CEvent m_entered;
  CEvent m_release;
};

class CTestVideoPlayer : public CVideoPlayer
{
public:
  explicit CTestVideoPlayer(IPlayerCallback& c) : CVideoPlayer(c) {}
  virtual ~CTestVideoPlayer() {}

  bool InvokeShouldDeferSync(bool ready,
                             bool timestampPending,
                             double audioPts,
                             double videoPts,
                             std::chrono::steady_clock::time_point now,
                             bool canVideoFollow = true)
  {
    m_CurrentAudio.starttime = audioPts;
    m_CurrentVideo.starttime = videoPts;
    m_CurrentVideo.starttimePending = timestampPending;
    return ShouldDeferSync(ready, canVideoFollow, now);
  }
  void InvokeExtendSyncWait(std::chrono::steady_clock::duration readTime)
  {
    ExtendSyncWait(readTime);
  }

  int InvokeGetPreviousBookmark(std::chrono::milliseconds ts) { return GetPreviousBookmark(ts); }
  int InvokeGetNextBookmark(std::chrono::milliseconds ts) { return GetNextBookmark(ts); }
  std::optional<std::chrono::milliseconds> InvokeGetBookmarkPos(int idx)
  {
    return GetBookmarkPos(idx);
  }
  /*!
   * \brief Handles a pause that already stopped the clock, as during a blocked read
   * \return how far the reported time moved, in ms
   */
  double InvokeHandlePauseWithStoppedClock(std::chrono::milliseconds sincePause)
  {
    m_messenger.Init();
    m_clock.Discontinuity(DVD_MSEC_TO_TIME(10000));
    m_clock.SetSpeed(DVD_PLAYSPEED_PAUSE);
    UpdatePlayState(0);
    const double time{m_State.time};
    std::this_thread::sleep_for(sincePause);
    m_messenger.Put(std::make_shared<CDVDMsgPlayerSetSpeed>(
        CDVDMsgPlayerSetSpeed::SpeedParams{DVD_PLAYSPEED_PAUSE, false}));
    HandleMessages();
    return m_State.time - time;
  }

  /*!
   * \brief Changes the speed while the demuxer read blocks
   * \return how far the clock moved in the 50 ms after it, in ms
   */
  double InvokeSpeedDuringRead(int playSpeed, int speed, bool isTempo, bool caching = false)
  {
    return InvokeDuringRead(
        playSpeed,
        [this, speed, isTempo]
        {
          if (isTempo)
            SetTempo(static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);
          else
            SetPlaySpeed(speed);
        },
        caching);
  }

  /*!
   * \brief Runs \p action while the demuxer read blocks
   * \return how far the clock moved in the 50 ms after it, in ms
   */
  double InvokeDuringRead(int playSpeed, const std::function<void()>& action, bool caching = false)
  {
    m_messenger.Init();
    for (const auto type :
         {CDVDMsg::PLAYER_SETSPEED, CDVDMsg::PLAYER_SEEK, CDVDMsg::PLAYER_SEEK_CHAPTER,
          CDVDMsg::PLAYER_OPENFILE, CDVDMsg::PLAYER_SET_STATE, CDVDMsg::GENERAL_GUI_ACTION})
      m_messenger.Flush(type);
    m_pausedDuringRead = false;
    m_bStop = false;
    m_playSpeed = playSpeed;
    m_clock.SetSpeed(playSpeed);
    m_caching = caching ? CACHESTATE_FULL : CACHESTATE_DONE;

    auto demuxer = std::make_unique<CTestBlockingDemux>();
    CTestBlockingDemux& read{*demuxer};
    m_pDemuxer = std::move(demuxer);
    std::thread reader(
        [this]
        {
          DemuxPacket* packet{nullptr};
          CDemuxStream* stream{nullptr};
          ReadPacket(packet, stream);
        });
    EXPECT_TRUE(read.m_entered.Wait(10s));
    action();
    const double elapsed{ClockAdvance()};
    read.m_release.Set();
    reader.join();
    return elapsed;
  }

  //! How far the clock moves in 50 ms, in ms
  double ClockAdvance()
  {
    const double clock{m_clock.GetClock()};
    std::this_thread::sleep_for(50ms);
    return DVD_TIME_TO_MSEC(m_clock.GetClock() - clock);
  }

  double InvokeEndCaching()
  {
    SetCaching(CACHESTATE_DONE);
    return ClockAdvance();
  }

  using CVideoPlayer::SetPlaySpeed;
  void InvokeHandleMessages() { HandleMessages(); }
  //! A disc menu action from another thread
  void InvokePutMenuAction()
  {
    PutJump(std::make_shared<CDVDMsgType<CAction>>(CDVDMsg::GENERAL_GUI_ACTION,
                                                   CAction{ACTION_NEXT_ITEM}));
  }
  //! OpenFile() without a running player thread
  void InvokePutOpenFile()
  {
    PutJump(std::make_shared<CDVDMsgOpenFile>(CDVDMsgOpenFile::FileParams{}), 1);
  }

  //! Leaves the clock running, so that it shows whether a speed is applied
  void SetDisplayLost(bool lost) { m_displayLost = lost; }
  //! The speed a stream gets that is opened now
  int GetStreamPlayerSpeed() const { return m_streamPlayerSpeed; }

  //! Whether a read is left out because a speed message waits
  bool InvokeReadPacketWithSpeedWaiting()
  {
    m_messenger.Init();
    m_messenger.Put(std::make_shared<CDVDMsgPlayerSetSpeed>(
        CDVDMsgPlayerSetSpeed::SpeedParams{DVD_PLAYSPEED_PAUSE, false}));
    DemuxPacket* packet{nullptr};
    CDemuxStream* stream{nullptr};
    // the test demuxer returns no packet, so any packet is the one that stands for no read
    const bool leftOut{ReadPacket(packet, stream) && packet && !stream};
    CDVDDemuxUtils::FreeDemuxPacket(packet);
    m_messenger.Flush(CDVDMsg::PLAYER_SETSPEED);
    packet = nullptr;
    EXPECT_FALSE(ReadPacket(packet, stream));
    return leftOut;
  }

  bool InvokeEvaluateIsStreaming() const { return EvaluateIsStreaming(); }

  void SetCurrentVideoId(int id) { m_CurrentVideo.id = id; }
  void SetCurrentAudioId(int id) { m_CurrentAudio.id = id; }
  void SetHasVideo(bool hasVideo) { m_HasVideo = hasVideo; }
  void SetHasAudio(bool hasAudio) { m_HasAudio = hasAudio; }
  bool GetHasVideo() const { return m_HasVideo; }
  bool GetHasAudio() const { return m_HasAudio; }
  void InvokeUpdateHasVideoAudio() { UpdateHasVideoAudio(); }

  void SetItem(const CFileItem& item) { m_item = item; }
  void SetInputStream(std::shared_ptr<CDVDInputStream> inputStream)
  {
    m_pInputStream = inputStream;
  }
  void SetDemuxer(std::unique_ptr<CDVDDemux> demuxer) { m_pDemuxer = std::move(demuxer); }

  constexpr static SeekStep ConvertTestSeekStep(TestSeekStep step)
  {
    if (step == TestSeekStep::NORMAL)
      return SeekStep::NORMAL;
    else if (step == TestSeekStep::LARGE)
      return SeekStep::LARGE;
    throw std::out_of_range("missing mapping");
  }

  static int64_t InvokeCalcTimeOrPercentSeekTarget(int64_t time,
                                                   int64_t maxTime,
                                                   Direction direction,
                                                   TestSeekStep step)
  {
    return CalcTimeOrPercentSeekTarget(time, maxTime, direction, ConvertTestSeekStep(step));
  }
};

class TestVideoPlayer : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    CServiceBroker::RegisterJobManager(std::make_shared<CJobManager>());
  }
  static void TearDownTestSuite() { CServiceBroker::UnregisterJobManager(); }
};

TEST_F(TestVideoPlayer, GetPreviousBookmark)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  std::vector<std::chrono::milliseconds> bookmarks{100s, 200s};
  player.SetBookmarks(bookmarks);

  std::chrono::milliseconds ts{0s};
  int idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(-1, idx);
  ts = 100s;
  idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(-1, idx);
  // 5-second grade delay
  ts = 105s;
  idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(-1, idx);
  ts = 106s;
  idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(0, idx);
  ts = 200s;
  idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(0, idx);
  // 5-second grade delay
  ts = 205s;
  idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(0, idx);
  ts = 206s;
  idx = player.InvokeGetPreviousBookmark(ts);
  EXPECT_EQ(1, idx);
}

TEST_F(TestVideoPlayer, GetNextBookmark)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  std::vector<std::chrono::milliseconds> bookmarks{100s, 200s};
  player.SetBookmarks(bookmarks);

  std::chrono::milliseconds ts{0s};
  int idx = player.InvokeGetNextBookmark(ts);
  EXPECT_EQ(0, idx);
  ts = 100s;
  idx = player.InvokeGetNextBookmark(ts);
  EXPECT_EQ(1, idx);
  ts = 101s;
  idx = player.InvokeGetNextBookmark(ts);
  EXPECT_EQ(1, idx);
  ts = 200s;
  idx = player.InvokeGetNextBookmark(ts);
  EXPECT_EQ(-1, idx);
  ts = 201s;
  idx = player.InvokeGetNextBookmark(ts);
  EXPECT_EQ(-1, idx);
}

TEST_F(TestVideoPlayer, GetBookmarkPos)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  std::vector<std::chrono::milliseconds> bookmarks{100s, 200s};
  player.SetBookmarks(bookmarks);

  std::optional<std::chrono::milliseconds> pos = player.InvokeGetBookmarkPos(-1);

  EXPECT_FALSE(pos.has_value());

  pos = player.InvokeGetBookmarkPos(0);
  EXPECT_TRUE(pos.has_value());
  if (pos.has_value())
  {
    // braces to quiet clang warning
    EXPECT_EQ(100s, pos.value());
  }

  pos = player.InvokeGetBookmarkPos(1);
  EXPECT_TRUE(pos.has_value());
  if (pos.has_value())
  {
    // braces to quiet clang warning
    EXPECT_EQ(200s, pos.value());
  }

  pos = player.InvokeGetBookmarkPos(2);
  EXPECT_FALSE(pos.has_value());
}

TEST_F(TestVideoPlayer, UpdateHasVideoAudioClearsStaleVideoFlag)
{
  // simulates a mixed playlist transition from a music video to an audio-only
  // track: the previous item left m_HasVideo true, but the new item has no
  // video stream (m_CurrentVideo.id < 0), so the stale flag must be cleared
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  player.SetHasVideo(true);
  player.SetHasAudio(true);
  player.SetCurrentVideoId(-1);
  player.SetCurrentAudioId(0);

  player.InvokeUpdateHasVideoAudio();

  EXPECT_FALSE(player.GetHasVideo());
  EXPECT_TRUE(player.GetHasAudio());
}

TEST_F(TestVideoPlayer, UpdateHasVideoAudioKeepsFlagsWhenStreamsOpen)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  player.SetHasVideo(true);
  player.SetHasAudio(true);
  player.SetCurrentVideoId(0);
  player.SetCurrentAudioId(0);

  player.InvokeUpdateHasVideoAudio();

  EXPECT_TRUE(player.GetHasVideo());
  EXPECT_TRUE(player.GetHasAudio());
}

TEST_F(TestVideoPlayer, CalcTimeOrPercentSeekTargetCompat)
{
  const std::shared_ptr<CAdvancedSettings> advancedSettings =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  ASSERT_TRUE(advancedSettings != nullptr);

  // Back compatibility mode
  // time based jumps allowed
  advancedSettings->m_videoSmoothPercentToTimeSeeking = false;
  advancedSettings->m_videoUseTimeSeeking = true;

  // ensure video long enough to engage time jumps
  int64_t maxTime = 2000 * advancedSettings->m_videoTimeSeekForwardBig + 1000;

  EXPECT_EQ(advancedSettings->m_videoTimeSeekForwardBig * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::LARGE));

  EXPECT_EQ(advancedSettings->m_videoTimeSeekForward * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::NORMAL));

  EXPECT_EQ(advancedSettings->m_videoTimeSeekBackwardBig * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::LARGE));

  EXPECT_EQ(advancedSettings->m_videoTimeSeekBackward * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::NORMAL));

  // video not long enough => percent based jumps
  maxTime = 2000 * advancedSettings->m_videoTimeSeekForwardBig - 1000;

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekForwardBig / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::LARGE));

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekForward / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::NORMAL));

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekBackwardBig / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::LARGE));

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekBackward / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::NORMAL));
}

TEST_F(TestVideoPlayer, CalcTimeOrPercentSeekTargetPercent)
{
  const std::shared_ptr<CAdvancedSettings> advancedSettings =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  ASSERT_TRUE(advancedSettings != nullptr);

  // Percent based only
  advancedSettings->m_videoSmoothPercentToTimeSeeking = false;
  advancedSettings->m_videoUseTimeSeeking = false;

  // duration that would have engaged time based jumps otherwise
  int64_t maxTime = 2000 * advancedSettings->m_videoTimeSeekForwardBig + 1000;

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekForwardBig / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::LARGE));

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekForward / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::NORMAL));

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekBackwardBig / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::LARGE));

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekBackward / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::NORMAL));
}

TEST_F(TestVideoPlayer, CalcTimeOrPercentSeekTargetSmooth)
{
  const std::shared_ptr<CAdvancedSettings> advancedSettings =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  ASSERT_TRUE(advancedSettings != nullptr);

  // Smooth percent to time based jumps
  advancedSettings->m_videoSmoothPercentToTimeSeeking = true;

  // Tests pattern: find the threshold between percent-based and time-based using
  // the advanced settings, then try a maxTime under and over the threshold

  int64_t threshold = advancedSettings->m_videoTimeSeekForwardBig * 1000 * 100 /
                      advancedSettings->m_videoPercentSeekForwardBig;

  // percent based for small durations
  int64_t maxTime = threshold / 2;

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekForwardBig / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::LARGE));
  // time based for large durations
  maxTime = threshold * 2;

  EXPECT_EQ(advancedSettings->m_videoTimeSeekForwardBig * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::LARGE));

  // Repeat for the other types of jumps
  threshold = advancedSettings->m_videoTimeSeekForward * 1000 * 100 /
              advancedSettings->m_videoPercentSeekForward;

  maxTime = threshold / 2;

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekForward / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::NORMAL));

  maxTime = threshold * 2;

  EXPECT_EQ(advancedSettings->m_videoTimeSeekForward * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::FORWARD,
                                                                TestSeekStep::NORMAL));

  threshold = advancedSettings->m_videoTimeSeekBackwardBig * 1000 * 100 /
              advancedSettings->m_videoPercentSeekBackwardBig;

  maxTime = threshold / 2;

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekBackwardBig / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::LARGE));

  maxTime = threshold * 2;

  EXPECT_EQ(advancedSettings->m_videoTimeSeekBackwardBig * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::LARGE));

  threshold = advancedSettings->m_videoTimeSeekBackward * 1000 * 100 /
              advancedSettings->m_videoPercentSeekBackward;

  maxTime = threshold / 2;

  EXPECT_EQ(maxTime * advancedSettings->m_videoPercentSeekBackward / 100,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::NORMAL));

  maxTime = threshold * 2;

  EXPECT_EQ(advancedSettings->m_videoTimeSeekBackward * 1000,
            CTestVideoPlayer::InvokeCalcTimeOrPercentSeekTarget(0, maxTime, Direction::BACKWARD,
                                                                TestSeekStep::NORMAL));
}

TEST_F(TestVideoPlayer, SyncWaitOnlyForPendingTimestamp)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  const std::chrono::steady_clock::time_point now{};
  EXPECT_FALSE(player.InvokeShouldDeferSync(true, false, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now));
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now));
  EXPECT_FALSE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, 1000000.0, now));
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now));
}

TEST_F(TestVideoPlayer, SyncWaitWithValidAudioEndsWhenNoVideoCanFollow)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  const std::chrono::steady_clock::time_point now{};
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now));
  EXPECT_FALSE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now, false));
  EXPECT_TRUE(
      player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now, false));
}

TEST_F(TestVideoPlayer, SyncWaitDoesNotCountABlockedRead)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  std::chrono::steady_clock::time_point now{};
  player.InvokeExtendSyncWait(5s); // nothing to extend yet
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now));
  player.InvokeExtendSyncWait(5s);
  now += 5s;
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now));
  // 100 ms of each read count
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now + 1899ms));
  player.InvokeExtendSyncWait(40ms);
  EXPECT_FALSE(player.InvokeShouldDeferSync(true, true, 1000000.0, DVD_NOPTS_VALUE, now + 1900ms));
}

TEST_F(TestVideoPlayer, SyncWaitStartsWhenAnchorReady)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  const std::chrono::steady_clock::time_point now{};
  EXPECT_FALSE(player.InvokeShouldDeferSync(false, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now));
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 5s));
  EXPECT_TRUE(
      player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 6999ms));
  EXPECT_FALSE(
      player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 7s));
  EXPECT_TRUE(
      player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 10s));
}

TEST_F(TestVideoPlayer, SyncWaitClearsWhenTimestampArrives)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  const std::chrono::steady_clock::time_point now{};
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now));
  EXPECT_FALSE(player.InvokeShouldDeferSync(true, false, DVD_NOPTS_VALUE, 1000000.0, now + 1s));
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 5s));
}

TEST_F(TestVideoPlayer, SyncWaitClearsWhenReadinessIsLost)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  const std::chrono::steady_clock::time_point now{};
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now));
  EXPECT_FALSE(
      player.InvokeShouldDeferSync(false, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 1s));
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 5s));
}

TEST_F(TestVideoPlayer, SyncWaitEndsForOrdinaryNoptsOutput)
{
  CTestPlayerCallback callback;
  CTestVideoPlayer player(callback);
  const std::chrono::steady_clock::time_point now{};
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now));
  EXPECT_FALSE(
      player.InvokeShouldDeferSync(true, false, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 1s));
  EXPECT_TRUE(player.InvokeShouldDeferSync(true, true, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE, now + 5s));
}

namespace
{
class CTestInputStream : public CDVDInputStream
{
public:
  CTestInputStream(DVDStreamType type, const CFileItem& item) : CDVDInputStream(type, item) {}
  int Read(uint8_t* buf, int buf_size) override { return 0; }
  int64_t Seek(int64_t offset, int whence) override { return 0; }
  int64_t GetLength() override { return 0; }
  bool IsEOF() override { return false; }
};

} // namespace

TEST_F(TestVideoPlayer, IsStreamingLocalFileReturnsFalse)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  // Local files
  player.SetItem(CFileItem("C:\\Videos\\movie.mkv", false));
  EXPECT_FALSE(player.InvokeEvaluateIsStreaming());

  player.SetItem(CFileItem("/home/user/video.mp4", false));
  EXPECT_FALSE(player.InvokeEvaluateIsStreaming());

  // Network shares
  player.SetItem(CFileItem("smb://192.168.1.1/movies/video.mkv", false));
  EXPECT_FALSE(player.InvokeEvaluateIsStreaming());

  // Direct HTTP file playback
  player.SetItem(CFileItem("http://example.com/video.mp4", false));
  EXPECT_FALSE(player.InvokeEvaluateIsStreaming());
}

TEST_F(TestVideoPlayer, IsStreamingManifestExtensionsReturnsTrue)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  player.SetItem(CFileItem("http://example.com/playlist.m3u8", false));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());

  player.SetItem(CFileItem("https://example.com/manifest.ism", false));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());

  player.SetItem(CFileItem("https://example.com/path1/path2.ism/manifest?query=foo", false));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());

  player.SetItem(CFileItem("http://example.com/PLAYLIST.MPD", false));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());
}

TEST_F(TestVideoPlayer, IsStreamingMimeTypesReturnsTrue)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  CFileItem itemHls("http://example.com/stream", false);
  itemHls.SetMimeType("application/vnd.apple.mpegurl");
  player.SetItem(itemHls);
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());

  CFileItem itemDash("http://example.com/stream", false);
  itemDash.SetMimeType("application/dash+xml");
  player.SetItem(itemDash);
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());

  itemDash.SetMimeType("APPLICATION/DASH+XML");
  player.SetItem(itemDash);
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());
}

TEST_F(TestVideoPlayer, IsStreamingItemPropertiesReturnsTrue)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  CFileItem itemAddon("http://example.com/stream", false);
  itemAddon.SetProperty(STREAM_PROPERTY_INPUTSTREAM, "inputstream.adaptive");
  player.SetItem(itemAddon);
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());
}

TEST_F(TestVideoPlayer, IsStreamingInputStreamTypes)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  CFileItem item("http://example.com/generic", false);
  player.SetItem(item);

  //! @todo should partially move into InputStream unit tests and leave the test of IsStreaming here

  // File inputstream -> false
  player.SetInputStream(std::make_shared<CTestInputStream>(DVDSTREAM_TYPE_FILE, item));
  EXPECT_FALSE(player.InvokeEvaluateIsStreaming());

  // Addon inputstream (ex. inputstream.adaptive)
  player.SetInputStream(std::make_shared<CTestInputStream>(DVDSTREAM_TYPE_ADDON, item));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());

  // FFmpeg inputstream
  player.SetInputStream(std::make_shared<CTestInputStream>(DVDSTREAM_TYPE_FFMPEG, item));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());
}

TEST_F(TestVideoPlayer, SpeedDuringReadIsAppliedAtOnce)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  constexpr int tempo{1200};

  EXPECT_EQ(0.0, player.InvokeSpeedDuringRead(DVD_PLAYSPEED_NORMAL, DVD_PLAYSPEED_PAUSE, false));
  EXPECT_GT(player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, DVD_PLAYSPEED_NORMAL, false), 0.0);
  EXPECT_GT(player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, tempo, true), 0.0);
  // the clock has to wait for the buffers
  EXPECT_EQ(0.0,
            player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, DVD_PLAYSPEED_NORMAL, false, true));
  EXPECT_EQ(0.0, player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, tempo, true, true));
}

TEST_F(TestVideoPlayer, OnlyPauseDuringReadIsAppliedWhileDisplayIsLost)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  constexpr int tempo{1200};

  player.SetDisplayLost(true);
  EXPECT_EQ(0.0, player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, DVD_PLAYSPEED_NORMAL, false));
  EXPECT_EQ(0.0, player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, tempo, true));
  EXPECT_EQ(0.0, player.InvokeSpeedDuringRead(DVD_PLAYSPEED_NORMAL, DVD_PLAYSPEED_PAUSE, false));
  player.SetDisplayLost(false);
  EXPECT_GT(player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, DVD_PLAYSPEED_NORMAL, false), 0.0);
}

TEST_F(TestVideoPlayer, ResumeDuringReadWaitsForAJump)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  player.SetInputStream(std::make_shared<CTestInputStream>(DVDSTREAM_TYPE_FILE, CFileItem{}));
  const auto pause = [&player] { player.SetPlaySpeed(DVD_PLAYSPEED_PAUSE); };
  const auto resume = [&player] { player.SetPlaySpeed(DVD_PLAYSPEED_NORMAL); };
  const std::function<void()> seek = [&player] { player.SeekTimeRelative(-10000); };
  const std::function<void()> open = [&player] { player.InvokePutOpenFile(); };
  const std::function<void()> menuAction = [&player] { player.InvokePutMenuAction(); };
  const std::function<void()> setState = [&player] { player.SetPlayerState(""); };

  for (const auto& jump : {open, menuAction, setState, seek})
  {
    EXPECT_EQ(0.0, player.InvokeDuringRead(DVD_PLAYSPEED_PAUSE, [&] { jump(), resume(); }));
    EXPECT_EQ(0.0,
              player.InvokeDuringRead(DVD_PLAYSPEED_NORMAL, [&] { pause(), jump(), resume(); }));
    // a resume that is already applied is taken back
    EXPECT_EQ(0.0, player.InvokeDuringRead(DVD_PLAYSPEED_PAUSE, [&] { resume(), jump(); }));
    EXPECT_EQ(DVD_PLAYSPEED_PAUSE, player.GetStreamPlayerSpeed());
    // without a pause it plays on
    EXPECT_GT(player.InvokeDuringRead(DVD_PLAYSPEED_NORMAL, jump), 0.0);
  }

  // only until the messages are handled
  EXPECT_EQ(0.0, player.InvokeDuringRead(DVD_PLAYSPEED_PAUSE, [&] { resume(), seek(); }));
  player.InvokeHandleMessages();
  EXPECT_GT(player.ClockAdvance(), 0.0);
}

TEST_F(TestVideoPlayer, SpeedDuringReadIsKeptForAReopenedStream)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);

  player.InvokeSpeedDuringRead(DVD_PLAYSPEED_NORMAL, DVD_PLAYSPEED_PAUSE, false);
  EXPECT_EQ(DVD_PLAYSPEED_PAUSE, player.GetStreamPlayerSpeed());
  player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, DVD_PLAYSPEED_NORMAL, false);
  EXPECT_EQ(DVD_PLAYSPEED_NORMAL, player.GetStreamPlayerSpeed());
}

TEST_F(TestVideoPlayer, PauseDuringReadOutlastsCaching)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  player.SetInputStream(std::make_shared<CTestInputStream>(DVDSTREAM_TYPE_FILE, CFileItem{}));

  EXPECT_EQ(0.0,
            player.InvokeSpeedDuringRead(DVD_PLAYSPEED_NORMAL, DVD_PLAYSPEED_PAUSE, false, true));
  EXPECT_EQ(0.0, player.InvokeEndCaching());
  // only until the message is handled
  player.InvokeHandleMessages();
  EXPECT_GT(player.InvokeSpeedDuringRead(DVD_PLAYSPEED_PAUSE, DVD_PLAYSPEED_NORMAL, false), 0.0);
}

TEST_F(TestVideoPlayer, WaitingSpeedIsHandledBeforeARead)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  player.SetDemuxer(std::make_unique<CTestDemux>());
  EXPECT_TRUE(player.InvokeReadPacketWithSpeedWaiting());
}

TEST_F(TestVideoPlayer, PauseDuringReadKeepsTheReportedTime)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  player.SetDemuxer(std::make_unique<CTestDemux>());
  player.SetInputStream(std::make_shared<CTestInputStream>(DVDSTREAM_TYPE_FILE, CFileItem{}));

  EXPECT_DOUBLE_EQ(0.0, player.InvokeHandlePauseWithStoppedClock(100ms));
}

TEST_F(TestVideoPlayer, IsStreamingDemuxerReturnsTrue)
{
  CTestPlayerCallback playercallback;
  CTestVideoPlayer player(playercallback);
  CFileItem item("http://example.com/generic", false);
  player.SetItem(item);

  player.SetDemuxer(std::make_unique<CTestDemux>(false));
  EXPECT_FALSE(player.InvokeEvaluateIsStreaming());

  player.SetDemuxer(std::make_unique<CTestDemux>(true));
  EXPECT_TRUE(player.InvokeEvaluateIsStreaming());
}

TEST(TestDVDOverlayContainer, DiscMenusHaveIndependentLifetimes)
{
  for (const bool forced : {false, true})
  {
    CDVDOverlayContainer container;
    auto menu = std::make_shared<CDVDOverlayGroup>();
    menu->bForced = true;
    menu->SetDiscMenu(true);
    menu->SetOverlayContainerFlushable(false);
    container.ProcessAndAddOverlayIfValid(menu);

    auto subtitle = std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_IMAGE);
    subtitle->bForced = forced;
    subtitle->iPTSStartTime = 1000000;
    subtitle->iPTSStopTime = 4000000;
    container.ProcessAndAddOverlayIfValid(subtitle);
    EXPECT_EQ(menu->iPTSStopTime, 0.0);

    container.CleanUp(1500000);
    ASSERT_EQ(container.GetSize(), 2u);
    EXPECT_EQ(container.GetSubtitleSize(), 1u);
    EXPECT_EQ(container.GetOverlays()->front(), subtitle);
    EXPECT_EQ(container.GetOverlays()->back(), menu);

    auto replacement = std::make_shared<CDVDOverlayGroup>();
    replacement->bForced = true;
    replacement->iPTSStartTime = 2000000;
    replacement->SetDiscMenu(true);
    replacement->SetOverlayContainerFlushable(false);
    container.ProcessAndAddOverlayIfValid(replacement);
    EXPECT_EQ(menu->iPTSStopTime, 2000000.0);
    EXPECT_EQ(subtitle->iPTSStopTime, 4000000.0);

    container.CleanUp(2500000);
    ASSERT_EQ(container.GetSize(), 2u);
    EXPECT_EQ(container.GetOverlays()->front(), subtitle);

    container.ClearSubtitles();
    ASSERT_EQ(container.GetSize(), 1u);
    EXPECT_EQ(container.GetOverlays()->front(), replacement);
    container.Flush();
    ASSERT_EQ(container.GetSize(), 1u);
    EXPECT_EQ(container.GetOverlays()->front(), replacement);
    container.Clear();
    EXPECT_EQ(container.GetSize(), 0u);
  }
}
