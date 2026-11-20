/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDAudioCodecPassthrough.h"

#include "DVDCodecs/DVDCodecs.h"
#include "utils/log.h"

#include <algorithm>

extern "C"
{
#include <libavcodec/avcodec.h>
}

namespace
{
constexpr auto TRUEHD_BUF_SIZE = 61440;
constexpr uint32_t TRUEHD_MAJOR_SYNC = 0xf8726fba;
constexpr unsigned int TRUEHD_MAX_SUBSTREAMS = 4;
constexpr unsigned int TRUEHD_UNIT_HEADER_SIZE = 4 + 4 * TRUEHD_MAX_SUBSTREAMS;
// a major sync follows the 4 byte unit header, and its substream count is the high nibble of
// its 17th byte, as in ffmpeg's ff_mlp_read_major_sync
constexpr unsigned int TRUEHD_MAJOR_SYNC_POS = 4;
constexpr unsigned int TRUEHD_SUBSTREAMS_POS = TRUEHD_MAJOR_SYNC_POS + 16;
}

CDVDAudioCodecPassthrough::CDVDAudioCodecPassthrough(CProcessInfo &processInfo, CAEStreamInfo::DataType streamType) :
  CDVDAudioCodec(processInfo)
{
  m_format.m_streamInfo.m_type = streamType;

  if (m_format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
    m_trueHDBuffer.resize(TRUEHD_BUF_SIZE);
}

CDVDAudioCodecPassthrough::~CDVDAudioCodecPassthrough(void)
{
  Dispose();
}

bool CDVDAudioCodecPassthrough::Open(CDVDStreamInfo &hints, CDVDCodecOptions &options)
{
  m_hints = hints;
  m_parser.SetCoreOnly(false);
  m_parser.SetDTSHDMA(m_format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA);
  // After a seek, TrueHD data can contain bytes that pass as an E-AC3 header.
  m_parser.SetExpectedType(m_format.m_streamInfo.m_type);
  switch (m_format.m_streamInfo.m_type)
  {
    case CAEStreamInfo::STREAM_TYPE_AC3:
      m_codecName = "pt-ac3";
      break;

    case CAEStreamInfo::STREAM_TYPE_EAC3:
      m_codecName = "pt-eac3";
      break;

    case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
      m_codecName = "pt-dtshd";
      break;

    case CAEStreamInfo::STREAM_TYPE_DTSHD:
      m_codecName = "pt-dtshd";
      break;

    case CAEStreamInfo::STREAM_TYPE_DTSHD_CORE:
      m_codecName = "pt-dts";
      m_parser.SetCoreOnly(true);
      break;

    case CAEStreamInfo::STREAM_TYPE_TRUEHD:
      m_codecName = "pt-truehd";
      break;

    default:
      return false;
  }

  m_dataSize = 0;
  m_bufferSize = 0;
  m_backlogSize = 0;
  m_currentPts = DVD_NOPTS_VALUE;
  m_nextPts = DVD_NOPTS_VALUE;
  return true;
}

void CDVDAudioCodecPassthrough::Dispose()
{
  if (m_buffer)
  {
    delete[] m_buffer;
    m_buffer = NULL;
  }

  free(m_backlogBuffer);
  m_backlogBuffer = nullptr;
  m_backlogBufferSize = 0;

  m_bufferSize = 0;
}

bool CDVDAudioCodecPassthrough::AddData(const DemuxPacket &packet)
{
  if (m_backlogSize)
  {
    m_dataSize = m_bufferSize;
    unsigned int consumed = m_parser.AddData(m_backlogBuffer, m_backlogSize, &m_buffer, &m_dataSize);
    m_parsedBytes += consumed;
    m_bufferSize = std::max(m_bufferSize, m_dataSize);
    if (consumed != m_backlogSize)
    {
      memmove(m_backlogBuffer, m_backlogBuffer+consumed, m_backlogSize-consumed);
    }
    m_backlogSize -= consumed;
  }

  unsigned char *pData(const_cast<uint8_t*>(packet.pData));
  int iSize(packet.iSize);

  if (pData)
  {
    if (m_currentPts == DVD_NOPTS_VALUE)
    {
      if (m_nextPts != DVD_NOPTS_VALUE)
      {
        m_currentPts = m_nextPts;
        m_nextPts = packet.pts;
      }
      else if (packet.pts != DVD_NOPTS_VALUE)
      {
        m_currentPts = packet.pts;
      }
    }
    else
    {
      m_nextPts = packet.pts;
    }
  }

  if (m_hints.codec == AV_CODEC_ID_TRUEHD && pData && iSize > 0)
  {
    // units chain by their length from the first byte after a reset, a broken chain starts
    // again at a packet start, and a packet pts belongs to the first unit that starts in it
    const uint64_t end = m_streamBytes + iSize;
    bool origin = !m_chainNext;
    if (origin)
      m_chainNext = m_streamBytes;
    double pts = packet.pts;
    while (m_chainNext && *m_chainNext < end)
    {
      const uint8_t* unit = pData + (*m_chainNext - m_streamBytes);
      const unsigned int left = end - *m_chainNext;
      const unsigned int length = left < 2 ? 0 : ((unit[0] & 0x0f) << 8 | unit[1]) * 2;
      if (length < 4 || left < std::min(length, TRUEHD_UNIT_HEADER_SIZE))
      {
        m_chainNext.reset();
        break;
      }

      // bit n is set if the header is valid for a unit of n substreams without a restart
      uint8_t parity = unit[0] ^ unit[1] ^ unit[2] ^ unit[3];
      int mask{0};
      unsigned int p{4};
      unsigned int substreamEnd{0};
      for (unsigned int n = 1; n <= TRUEHD_MAX_SUBSTREAMS && p + 2 <= length; n++)
      {
        const unsigned int size = unit[p] & 0x80 ? 4 : 2;
        const unsigned int nextEnd = ((unit[p] & 0x0f) << 8 | unit[p + 1]) * 2;
        if (p + size > length || !(unit[p] & 0x40) || nextEnd < substreamEnd)
          break;
        substreamEnd = nextEnd;
        for (unsigned int i = 0; i < size; i++)
          parity ^= unit[p++];
        if (((parity >> 4 ^ parity) & 0x0f) == 0x0f && substreamEnd + p <= length)
          mask |= 1 << n;
      }

      m_trueHDUnits.push_back({*m_chainNext, m_chainIndex++, mask, origin, pts});
      origin = false;
      pts = DVD_NOPTS_VALUE;
      *m_chainNext += length;
    }
    m_streamBytes = end;
  }

  if (pData && !m_backlogSize)
  {
    if (iSize <= 0)
      return true;

    m_dataSize = m_bufferSize;
    int used = m_parser.AddData(pData, iSize, &m_buffer, &m_dataSize);
    m_parsedBytes += used;
    m_bufferSize = std::max(m_bufferSize, m_dataSize);

    if (used != iSize)
    {
      if (m_backlogBufferSize < static_cast<unsigned int>(iSize - used))
      {
        m_backlogBufferSize = std::max(TRUEHD_BUF_SIZE, iSize - used);
        m_backlogBuffer = static_cast<uint8_t*>(realloc(m_backlogBuffer, m_backlogBufferSize));
      }
      m_backlogSize = iSize - used;
      memcpy(m_backlogBuffer, pData + used, m_backlogSize);
    }
  }
  else if (pData)
  {
    if (m_backlogBufferSize < (m_backlogSize + iSize))
    {
      m_backlogBufferSize = std::max(TRUEHD_BUF_SIZE, static_cast<int>(m_backlogSize + iSize));
      m_backlogBuffer = static_cast<uint8_t*>(realloc(m_backlogBuffer, m_backlogBufferSize));
    }
    memcpy(m_backlogBuffer + m_backlogSize, pData, iSize);
    m_backlogSize += iSize;
  }

  if (!m_dataSize)
    return true;

  m_format.m_dataFormat = AE_FMT_RAW;
  m_format.m_streamInfo = m_parser.GetStreamInfo();
  m_format.m_sampleRate = m_parser.GetSampleRate();
  m_format.m_frameSize = 1;
  CAEChannelInfo layout;
  for (unsigned int i = 0; i < m_parser.GetChannels(); i++)
  {
    layout += AE_CH_RAW;
  }
  m_format.m_channelLayout = layout;

  if (m_format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
  {
    if (m_trueHDBuffer.empty())
      m_trueHDBuffer.resize(TRUEHD_BUF_SIZE);

    const double unitTime = DVD_MSEC_TO_TIME(m_format.m_streamInfo.GetDuration()) / 24;
    // a major sync gives the substream count
    const uint8_t* sync = m_buffer + TRUEHD_MAJOR_SYNC_POS;
    if (m_dataSize > TRUEHD_SUBSTREAMS_POS &&
        (static_cast<uint32_t>(sync[0]) << 24 | sync[1] << 16 | sync[2] << 8 | sync[3]) ==
            TRUEHD_MAJOR_SYNC)
      m_trueHDSubstreams = m_buffer[TRUEHD_SUBSTREAMS_POS] >> 4;

    // a unit on the chain takes the time of the latest stamp at or before it, if every unit the
    // parser dropped since that stamp is valid for the substreams of the stream
    const uint64_t unitStart = m_parsedBytes - m_parser.GetBufferSize() - m_dataSize;
    double pts{DVD_NOPTS_VALUE};
    while (!m_trueHDUnits.empty() && m_trueHDUnits.front().pos <= unitStart)
    {
      const TrueHDUnit& unit = m_trueHDUnits.front();
      if (unit.origin)
        m_stampPts = DVD_NOPTS_VALUE;
      if (unit.pts != DVD_NOPTS_VALUE)
      {
        m_stampPts = unit.pts;
        m_stampIndex = unit.index;
        m_stampMask = ~0;
      }
      if (unit.pos < unitStart)
        m_stampMask &= unit.mask;
      else if (m_stampPts != DVD_NOPTS_VALUE && (m_stampMask >> m_trueHDSubstreams & 1))
        pts = m_stampPts + (unit.index - m_stampIndex) * unitTime;
      m_trueHDUnits.pop_front();
    }

    // the buffer's pts is its first unit's pts, back-projected from its latest unit with a pts
    if (m_trueHDoffset == 0)
      m_trueHDPts = DVD_NOPTS_VALUE;
    if (pts != DVD_NOPTS_VALUE)
      m_trueHDPts = pts - (m_trueHDoffset == 0 ? 0 : m_trueHDframes) * unitTime;

    m_dataSize = PackTrueHD();
    if (m_dataSize)
      m_trueHDBufferPts = m_trueHDPts;
  }

  return true;
}

unsigned int CDVDAudioCodecPassthrough::PackTrueHD()
{
  unsigned int dataSize{0};

  if (m_trueHDoffset == 0)
    m_trueHDframes = 0;

  if (m_trueHDoffset > m_trueHDBuffer.size() || m_dataSize > m_trueHDBuffer.size() - m_trueHDoffset)
  {
    CLog::LogF(LOGWARNING,
               "TrueHD packet exceeds buffer capacity (offset: {}, size: {}, capacity: {}, "
               "frames: {}); discarding group",
               m_trueHDoffset, m_dataSize, m_trueHDBuffer.size(), m_trueHDframes);
    m_trueHDoffset = 0;
    m_trueHDframes = 0;
    m_currentPts = DVD_NOPTS_VALUE;
    m_nextPts = DVD_NOPTS_VALUE;
    return 0;
  }

  memcpy(m_trueHDBuffer.data() + m_trueHDoffset, m_buffer, m_dataSize);

  m_trueHDoffset += m_dataSize;
  m_trueHDframes++;

  if (m_trueHDframes == 24)
  {
    dataSize = m_trueHDoffset;
    m_trueHDoffset = 0;
    m_trueHDframes = 0;
    return dataSize;
  }

  return 0;
}

void CDVDAudioCodecPassthrough::GetData(DVDAudioFrame &frame)
{
  frame.nb_frames = GetData(frame.data);
  frame.framesOut = 0;

  if (frame.nb_frames == 0)
    return;

  frame.passthrough = true;
  frame.format = m_format;
  frame.planes = 1;
  frame.bits_per_sample = m_hints.bitspersample;
  frame.duration = DVD_MSEC_TO_TIME(frame.format.m_streamInfo.GetDuration());
  if (m_format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
    frame.pts = m_trueHDBufferPts;
  else
    frame.pts = m_currentPts;
  m_currentPts = DVD_NOPTS_VALUE;
}

int CDVDAudioCodecPassthrough::GetData(uint8_t** dst)
{
  if (!m_dataSize)
    AddData(DemuxPacket());

  if (m_format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
    *dst = m_trueHDBuffer.data();
  else
    *dst = m_buffer;

  int bytes = m_dataSize;
  m_dataSize = 0;
  return bytes;
}

void CDVDAudioCodecPassthrough::Reset()
{
  m_trueHDoffset = 0;
  m_dataSize = 0;
  m_bufferSize = 0;
  m_backlogSize = 0;
  m_currentPts = DVD_NOPTS_VALUE;
  m_nextPts = DVD_NOPTS_VALUE;
  m_parser.Reset();
  m_trueHDUnits.clear();
  m_chainNext = 0;
  m_streamBytes = 0;
  m_parsedBytes = 0;
  m_stampPts = DVD_NOPTS_VALUE;
  m_trueHDPts = DVD_NOPTS_VALUE;
}

int CDVDAudioCodecPassthrough::GetBufferSize()
{
  return (int)m_parser.GetBufferSize();
}
