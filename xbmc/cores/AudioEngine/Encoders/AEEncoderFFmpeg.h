/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Interfaces/AEEncoder.h"

extern "C"
{
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
}

/* ffmpeg re-defines this, so undef it to squash the warning */
#undef restrict

struct AVAudioFifo;

class CAEEncoderFFmpeg: public IAEEncoder
{
public:
  CAEEncoderFFmpeg();
  ~CAEEncoderFFmpeg() override;

  bool IsCompatible(const AEAudioFormat& format) override;
  bool Initialize(AEAudioFormat &format, bool allow_planar_input = false) override;
  void Reset() override;

  unsigned int GetBitRate() override;
  AVCodecID GetCodecID() override;
  unsigned int GetFrames() override;

  int Encode(uint8_t** in, int samples, uint8_t* out, int out_size) override;
  int GetHeldSamples() override;
  double GetDelay(unsigned int bufferSize) override;
private:
  void Dispose();
  unsigned int BuildChannelLayout(const int64_t ffmap, CAEChannelInfo& layout);

  std::string m_CodecName;
  AVCodecID m_CodecID;
  unsigned int m_BitRate = 0;
  AEAudioFormat m_CurrentFormat;
  AVCodecContext* m_CodecCtx;
  AVFrame* m_Frame = nullptr;
  AVPacket* m_Pkt = nullptr;
  AVAudioFifo* m_fifo{nullptr};
  CAEChannelInfo m_Layout;
  int m_BufferSize = 0;
  int m_OutputSize = 0;
  double m_OutputRatio = 0.0;
  double m_SampleRateMul = 0.0;
  unsigned int m_NeededFrames = 0;
};

