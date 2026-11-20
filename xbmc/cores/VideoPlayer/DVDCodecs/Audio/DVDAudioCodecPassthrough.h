/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDAudioCodec.h"
#include "DVDStreamInfo.h"
#include "cores/AudioEngine/Utils/AEAudioFormat.h"
#include "cores/AudioEngine/Utils/AEBitstreamPacker.h"
#include "cores/AudioEngine/Utils/AEStreamInfo.h"

#include <deque>
#include <list>
#include <optional>
#include <vector>

class CProcessInfo;

class CDVDAudioCodecPassthrough : public CDVDAudioCodec
{
public:
  CDVDAudioCodecPassthrough(CProcessInfo &processInfo, CAEStreamInfo::DataType streamType);
  ~CDVDAudioCodecPassthrough() override;

  bool Open(CDVDStreamInfo &hints, CDVDCodecOptions &options) override;
  void Dispose() override;
  bool AddData(const DemuxPacket &packet) override;
  void GetData(DVDAudioFrame &frame) override;
  void Reset() override;
  AEAudioFormat GetFormat() override { return m_format; }
  bool NeedPassthrough() override { return true; }
  std::string GetName() override { return m_codecName; }
  int GetBufferSize() override;

private:
  int GetData(uint8_t** dst);
  unsigned int PackTrueHD();
  CDVDStreamInfo m_hints;
  CAEStreamParser m_parser;
  uint8_t* m_buffer = nullptr;
  unsigned int m_bufferSize = 0;
  unsigned int m_dataSize = 0;
  AEAudioFormat m_format;
  uint8_t *m_backlogBuffer = nullptr;
  unsigned int m_backlogBufferSize = 0;
  unsigned int m_backlogSize = 0;
  double m_currentPts = DVD_NOPTS_VALUE;
  double m_nextPts = DVD_NOPTS_VALUE;
  std::string m_codecName;

  // TrueHD specifics
  struct TrueHDUnit
  {
    uint64_t pos;
    uint64_t index;
    int mask;
    bool origin;
    double pts;
  };
  // the units on the length chain of the input that the parser has not passed yet
  std::deque<TrueHDUnit> m_trueHDUnits;
  // stream offset of the next unit on the chain, none while the chain is broken
  std::optional<uint64_t> m_chainNext{0};
  uint64_t m_chainIndex{0};
  uint64_t m_streamBytes{0};
  uint64_t m_parsedBytes{0};
  // the latest stamp the parser passed, and the substream counts the units dropped since it are
  // valid for
  double m_stampPts{DVD_NOPTS_VALUE};
  uint64_t m_stampIndex{0};
  int m_stampMask{0};
  unsigned int m_trueHDSubstreams{0};
  // the first unit's pts of the buffer being grouped
  double m_trueHDPts{DVD_NOPTS_VALUE};
  double m_trueHDBufferPts{DVD_NOPTS_VALUE};
  std::vector<uint8_t> m_trueHDBuffer;
  unsigned int m_trueHDoffset = 0;
  unsigned int m_trueHDframes = 0;
};
