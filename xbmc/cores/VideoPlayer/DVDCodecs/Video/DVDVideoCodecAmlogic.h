/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AMLFrameMetadata.h"
#include "DVDVideoCodec.h"
#include "DVDStreamInfo.h"
#include "threads/CriticalSection.h"
#include "cores/VideoPlayer/Buffers/VideoBuffer.h"
#include "utils/BitstreamConverter.h"
#include "utils/HevcMultiviewRewriter.h"
#include "utils/MVCFrameNumRewriter.h"
#include "utils/MVCOffsetMetadata.h"

#include <memory>
#include <set>
#include <vector>
#include <atomic>

class CAMLCodec;
struct mpeg2_sequence;
struct h264_sequence;
class CBitstreamParser;
class CBitstreamConverter;

class CDVDVideoCodecAmlogic;

class CAMLVideoBuffer : public CVideoBuffer
{
public:
  CAMLVideoBuffer(int id) : CVideoBuffer(id) {};
  void Set(CDVDVideoCodecAmlogic *codec, std::shared_ptr<CAMLCodec> amlcodec, uint64_t omxPts, int amlDuration, uint32_t bufferIndex,
           bool progressive, uint32_t metadataToken, AMLFrameMetadataPtr metadata, float sdrWhite,
           float sdrGamma)
  {
    m_codec = codec;
    m_amlCodec = amlcodec;
    m_omxPts = omxPts;
    m_amlDuration = amlDuration;
    m_bufferIndex = bufferIndex;
    m_progressive = progressive;
    m_metadataToken = metadataToken;
    m_metadata = std::move(metadata);
    m_sdrWhite = sdrWhite;
    m_sdrGamma = sdrGamma;
  }

  CDVDVideoCodecAmlogic* m_codec;
  std::shared_ptr<CAMLCodec> m_amlCodec;
  uint64_t m_omxPts;
  int m_amlDuration;
  uint32_t m_bufferIndex;
  bool m_progressive{false};
  uint32_t m_metadataToken{0};
  AMLFrameMetadataPtr m_metadata;
  float m_sdrWhite{0.0f};
  float m_sdrGamma{0.0f};
};

class CAMLVideoBufferPool : public IVideoBufferPool
{
public:
  virtual ~CAMLVideoBufferPool();

  virtual CVideoBuffer* Get() override;
  virtual void Return(int id) override;

private:
  CCriticalSection m_criticalSection;;
  std::vector<CAMLVideoBuffer*> m_videoBuffers;
  std::vector<int> m_freeBuffers;
};

class CDVDVideoCodecAmlogic : public CDVDVideoCodec
{
public:
  CDVDVideoCodecAmlogic(CProcessInfo &processInfo);
  virtual ~CDVDVideoCodecAmlogic();

  static std::unique_ptr<CDVDVideoCodec> Create(CProcessInfo& processInfo);
  static bool Register();

  // Required overrides
  virtual bool Open(CDVDStreamInfo &hints, CDVDCodecOptions &options) override;
  virtual bool AddData(const DemuxPacket &packet) override;
  virtual void Reset() override;
  virtual VCReturn GetPicture(VideoPicture* pVideoPicture) override;
  virtual void SetSpeed(int iSpeed) override;
  virtual void SetCodecControl(int flags) override;
  virtual const char* GetName(void) override { return (const char*)m_pFormatName; }
  void RequestAM9Capture();
  bool AM9Started() const;
  bool AM9OpenFailed() const;
  virtual bool SupportsExtention();
  virtual int GetDataLevel() const override;

protected:
  void            Close(void);
  void            FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts);
  void PlayHevcBaseView();
  //void            RemoveInfo(CDVDAmlogicInfo* info);

  std::shared_ptr<CAMLCodec> m_Codec;

  const char     *m_pFormatName;
  VideoPicture m_videobuffer;
  bool            m_opened;
  int             m_codecControlFlags;
  CDVDStreamInfo  m_hints;
  float           m_sdrWhite{0.0f};
  float           m_sdrGamma{0.0f};
  double          m_framerate;
  int             m_video_rate;
  float           m_aspect_ratio;
  mpeg2_sequence *m_mpeg2_sequence;
  double          m_mpeg2_sequence_pts;
  h264_sequence  *m_h264_sequence;
  double          m_h264_sequence_pts;
  bool            m_has_keyframe;

  CBitstreamParser *m_bitparser;
  CBitstreamConverter *m_bitstream;
  // MVC: avoid frame_num wrap-arounds in the MVC firmware
  std::unique_ptr<CMVCFrameNumRewriter> m_frameNumRewriter;
  std::vector<uint8_t> m_frameNumBuffer;
  std::unique_ptr<CHevcMultiviewRewriter> m_mvRewriter;
  std::vector<uint8_t> m_mvBuffer;
  int m_hevcMvPairDoubleWrite{0};
  FFmpegExtraData m_hevcBaseExtraData;
  bool m_mvRewriterFailed{false};
  bool m_mvStartRejected{false};
  std::unique_ptr<CMVCOffsetMetadata> m_mvcOffsets;
  int m_subtitlePlane{CMVCOffsetMetadata::NO_PLANE};
private:
  std::shared_ptr<CAMLVideoBufferPool> m_videoBufferPool;
  static std::atomic<bool> m_InstanceGuard;

  uint32_t m_metadataToken{0};
  bool m_stripHdr10Plus{false};
  bool m_dualLayer{false};
  int m_nalLengthSize{0};
  AMLFrameMetadata m_streamMeta;
  AMLFrameMetadata m_pendingMeta;
  AMLFrameMetadataPtr m_lastMeta;
  AMLFrameMetadataPtr m_frameMeta;
  CAMLFrameMetadataSequencer m_metadataSequencer;
  struct DropRange
  {
    double startDts{DVD_NOPTS_VALUE};
    double endDts{DVD_NOPTS_VALUE};
  };
  // the dts range of each run of packets added under a drop request, open while the run lasts
  std::vector<DropRange> m_dropRanges;
};
