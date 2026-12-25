/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Engines/ActiveAE/ActiveAE.h"
#include "cores/AudioEngine/Engines/ActiveAE/ActiveAEBuffer.h"
#include "cores/AudioEngine/Interfaces/AEStream.h"
#include "cores/AudioEngine/Utils/AEAudioFormat.h"
#include "cores/AudioEngine/Utils/AELimiter.h"
#include "threads/Event.h"

#include <algorithm>
#include <atomic>
#include <deque>

namespace ActiveAE
{
class CActiveAE;

class CSyncError
{
public:
  CSyncError()
  {
    Flush();
  }
  void Add(double error)
  {
    if (!m_count)
      m_window.Set(m_interval);
    if (m_partCount && m_part.IsTimePast())
      EndPart();
    if (!m_partCount)
      m_part.Set(std::chrono::milliseconds(100));
    m_buffer += error;
    m_count++;
    m_partBuffer += error;
    m_partCount++;
  }

  void Flush(std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    m_buffer = 0.0;
    m_lastError = 0.0;
    m_count  = 0;
    m_interval = interval;
    m_timer.Set(interval);
    m_partBuffer = 0.0;
    m_partCount = 0;
    m_parts = 0;
  }

  void SetErrorInterval(std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    m_buffer = 0.0;
    m_count = 0;
    m_interval = interval;
    m_partBuffer = 0.0;
    m_partCount = 0;
    m_parts = 0;
  }

  bool Get(double& error, std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    if (m_count && m_window.IsTimePast())
    {
      if (m_partCount)
        EndPart();
      m_lastSpread = (m_partMax - m_partMin) / 2;
      m_lastCount = m_count;
      error = Get();
      Flush(interval);
      m_lastError = error;
      return true;
    }
    else
    {
      error = m_lastError;
      return false;
    }
  }

  // The error averaged so far, before the interval of Get() is over.
  bool GetSoFar(double& error) const
  {
    if (!m_count)
      return false;

    error = Get();
    return true;
  }

  double GetLastError(unsigned int &time)
  {
    time = m_timer.GetStartTime().time_since_epoch().count();
    return m_lastError;
  }

  void Correction(double correction)
  {
    m_lastError += correction;
  }

  // Half the range of the 100 ms means in the error last averaged, and its measurements.
  double GetLastSpread(int& count) const
  {
    count = m_lastCount;
    return m_lastSpread;
  }

protected:
  double Get() const
  {
    if(m_count)
      return m_buffer / m_count;
    else
      return 0.0;
  }
  void EndPart()
  {
    const double mean = m_partBuffer / m_partCount;
    m_partMin = m_parts ? std::min(m_partMin, mean) : mean;
    m_partMax = m_parts ? std::max(m_partMax, mean) : mean;
    m_parts++;
    m_partBuffer = 0.0;
    m_partCount = 0;
  }
  double m_buffer;
  double m_lastError;
  int m_count;
  // restarted only when an error is published, its start time tells the player of a new error
  XbmcThreads::EndTime<> m_timer;
  // the averaging window opens at its first measurement
  XbmcThreads::EndTime<> m_window;
  std::chrono::milliseconds m_interval{100};
  // parts as long as the start sync measurement, whose means one outlier barely moves
  XbmcThreads::EndTime<> m_part;
  double m_partBuffer{0.0};
  int m_partCount{0};
  int m_parts{0};
  double m_partMin{0.0};
  double m_partMax{0.0};
  double m_lastSpread{0.0};
  int m_lastCount{0};
};

class CActiveAEStreamBuffers
{
public:
  CActiveAEStreamBuffers(const AEAudioFormat& inputFormat, const AEAudioFormat& outputFormat, AEQuality quality);
  virtual ~CActiveAEStreamBuffers();
  bool Create(
      unsigned int totaltime, bool remap, bool upmix, bool normalize = true, float sublevel = 0.0f);
  void SetExtraData(int profile, enum AVMatrixEncoding matrix_encoding, enum AVAudioServiceType audio_service_type);
  bool ProcessBuffers();
  void ConfigureResampler(bool normalizelevels,
                          bool stereoupmix,
                          AEQuality quality,
                          float sublevel);
  bool HasInputLevel(int level);
  float GetDelay();
  void Flush();
  void SetDrain(bool drain);
  bool IsDrained();
  void SetRR(double rr, double atempoThreshold, bool keepTempo = false);
  double GetRR();
  void FillBuffer();
  bool DoesNormalize();
  void ForceResampler(bool force);
  bool HasWork();
  std::unique_ptr<CActiveAEBufferPool> GetResampleBuffers();
  std::unique_ptr<CActiveAEBufferPool> GetAtempoBuffers();
  std::deque<CSampleBuffer*> TakeInputBuffers(const CActiveAEBufferPool* pool);

  bool IsAtempoActive() const;

  AEAudioFormat m_inputFormat;
  AEAudioFormat m_outputFormat;
  std::deque<CSampleBuffer*> m_outputSamples;
  std::deque<CSampleBuffer*> m_inputSamples;

protected:
  std::unique_ptr<CActiveAEBufferPoolResample> m_resampleBuffers;
  std::unique_ptr<CActiveAEBufferPoolAtempo> m_atempoBuffers;

private:
  CActiveAEStreamBuffers(const CActiveAEStreamBuffers&) = delete;
  CActiveAEStreamBuffers& operator=(const CActiveAEStreamBuffers&) = delete;
};

class CActiveAEStream : public IAEStream
{
protected:
  friend class CActiveAE;
  friend class CEngineStats;
  CActiveAEStream(AEAudioFormat *format, unsigned int streamid, CActiveAE *ae);
  ~CActiveAEStream() override;
  void FadingFinished();
  void IncFreeBuffers();
  void DecFreeBuffers();
  void ResetFreeBuffers();
  void InitRemapper();
  void RemapBuffer();
  double CalcResampleRatio(double error);
  std::chrono::milliseconds GetErrorInterval();
  /*!
   * \brief The speed of the clock while it runs forward, 1.0 otherwise.
   *
   * Converts between output time and media time. Audio is paused while the clock doesn't run
   * forward.
   */
  double GetForwardClockSpeed() const;
  /*!
   * \brief A clock speed if the clock runs forward, 1.0 otherwise.
   *
   * \param clockSpeed the speed of the clock, negative while rewinding
   * \return the speed to convert between output time and media time at
   */
  static double ForwardSpeed(double clockSpeed);
  /*!
   * \brief Resample ratio for audio to follow the clock.
   *
   * \param clockSpeed the speed of the clock, running forward
   * \param correction how much slower than the clock audio has to play, negative to play faster
   * \return the resample ratio, the inverse of the speed audio plays at
   */
  static double RatioForSpeed(double clockSpeed, double correction);

public:
  unsigned int GetSpace() override;
  unsigned int AddData(const uint8_t* const *data, unsigned int offset, unsigned int frames, ExtData *extData) override;
  double GetDelay() override;
  CAESyncInfo GetSyncInfo() override;
  bool IsBuffering() override;
  double GetCacheTime() override;
  double GetCacheTotal() override;
  double GetMaxDelay() override;

  void Pause() override;
  void Hold() override;
  void Resume() override;
  void Drain(bool wait) override;
  bool IsDraining() override;
  bool IsDrained() override;
  void Flush() override;

  float GetVolume() override;
  float GetReplayGain() override;
  float GetAmplification() override;
  void SetVolume(float volume) override;
  void SetReplayGain(float factor) override;
  void SetAmplification(float amplify) override;
  void SetFFmpegInfo(int profile, enum AVMatrixEncoding matrix_encoding, enum AVAudioServiceType audio_service_type) override;

  unsigned int GetFrameSize() const override;
  unsigned int GetChannelCount() const override;

  unsigned int GetSampleRate() const override ;
  enum AEDataFormat GetDataFormat() const override;
  bool HasSinkFormatChanged() const override;

  double GetResampleRatio() override;
  void SetResampleRatio(double ratio) override;
  void SetResampleMode(int mode) override;
  void RegisterAudioCallback(IAudioCallback* pCallback) override;
  void UnRegisterAudioCallback() override;
  void FadeVolume(float from, float to, unsigned int time) override;
  bool IsFading() override;
  void RegisterSlave(IAEStream *stream) override;

protected:

  CActiveAE *m_activeAE;
  unsigned int m_id;
  AEAudioFormat m_format;
  float m_streamVolume;
  float m_streamRgain;
  float m_streamAmplify;
  double m_streamResampleRatio;
  int m_streamResampleMode;
  unsigned int m_streamSpace;
  bool m_streamDraining;
  bool m_streamDrained;
  bool m_streamFading;
  int m_streamFreeBuffers;
  bool m_streamIsBuffering;
  bool m_streamIsFlushed;
  IAEStream *m_streamSlave;
  CCriticalSection m_streamLock;
  CCriticalSection m_statsLock;
  int m_leftoverBytes;
  CSampleBuffer *m_currentBuffer;
  std::unique_ptr<CSoundPacket> m_remapBuffer;
  std::unique_ptr<IAEResample> m_remapper;
  double m_lastPts;
  double m_lastPtsJump;
  std::chrono::milliseconds m_errorInterval{1000};

  // only accessed by engine
  std::unique_ptr<CActiveAEBufferPool> m_inputBuffers;
  std::unique_ptr<CActiveAEStreamBuffers> m_processingBuffers;
  std::deque<CSampleBuffer*> m_processingSamples;
  std::unique_ptr<CActiveAEDataProtocol> m_streamPort;
  CEvent m_inMsgEvent;
  bool m_drain;
  // whether the caller waits for the drain, which then runs without the player's clock
  bool m_drainWait{false};
  bool m_paused;
  bool m_started;
  CAELimiter m_limiter;
  float m_volume;
  float m_rgain;
  float m_amplify;
  float m_bufferedTime;
  int m_fadingSamples;
  float m_fadingBase;
  float m_fadingTarget;
  int m_fadingTime;
  int m_profile;
  int m_resampleMode;
  double m_resampleIntegral;
  // the ratio last asked for by the player, 1.0 after a flush, for the buffers Configure makes
  double m_resampleRatio{1.0};
  double m_clockSpeed;
  enum AVMatrixEncoding m_matrixEncoding;
  enum AVAudioServiceType m_audioServiceType;
  //! Set by CActiveAE when it reinitialises the sink under this stream.
  std::atomic<bool> m_sinkFormatChanged{false};
  bool m_forceResampler;
  bool m_realtime{false};
  IAEClockCallback *m_pClock;
  // set by the player's free; a free that times out leaves the stream to the engine while the
  // player's clock goes, so the engine reads no clock of a freed stream
  std::atomic_bool m_freed{false};
  CSyncError m_syncError;
  double m_lastSyncError;
  CAESyncInfo::AESyncState m_syncState;
  // Whether an error was left to the player's clock and no error was averaged since
  bool m_startHandedOver{false};
  // the part of the muted frames' duration their whole-millisecond pause bursts left out
  double m_pauseBurstCarry{0.0};
  // whether every frame since the sync start was paused or skipped
  bool m_silentSinceSyncStart{false};
  // whether m_lastSyncError holds an error measured since adjusting started
  bool m_syncErrorBooked{false};
  // whether the start of decoded audio follows a seek, until its first measurement
  bool m_seekStart{false};
  // the clock sync phase the start sync measures against
  int m_syncPhaseId{0};
  // the sink reports counted when the start sync began
  unsigned int m_syncSinkReports{0};
  // the sum in ms of the clock sync phase shifts the audio follows
  double m_syncShift{0.0};
  // ms of silence a phase shift still owes, negative for audio it still has to skip
  double m_shiftPad{0.0};
};
}

