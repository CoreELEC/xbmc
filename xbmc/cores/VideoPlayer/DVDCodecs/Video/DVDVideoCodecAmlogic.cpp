/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <algorithm>
#include <math.h>

#include "DVDCodecs/DVDFactoryCodec.h"
#include "DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "DVDStreamInfo.h"
#include "cores/VideoPlayer/DVDDemuxers/DemuxDualLayer.h"
#include "AMLCodec.h"
#include "ServiceBroker.h"
#include "utils/AMLUtils.h"
#include "utils/HDRCapabilities.h"
#include "utils/log.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/Thread.h"
#include "windowing/WinSystem.h"
#include "windowing/amlogic/WinSystemAmlogic.h"

extern "C"
{
#include <libavutil/hdr_dynamic_metadata.h>
}

#define __MODULE_NAME__ "DVDVideoCodecAmlogic"

CAMLVideoBufferPool::~CAMLVideoBufferPool()
{
  CLog::Log(LOGDEBUG, "CAMLVideoBufferPool::~CAMLVideoBufferPool: Deleting {:d} buffers", static_cast<unsigned int>(m_videoBuffers.size()) );
  for (auto buffer : m_videoBuffers)
    delete buffer;
}

CVideoBuffer* CAMLVideoBufferPool::Get()
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);

  if (m_freeBuffers.empty())
  {
    m_freeBuffers.push_back(m_videoBuffers.size());
    m_videoBuffers.push_back(new CAMLVideoBuffer(static_cast<int>(m_videoBuffers.size())));
  }
  int bufferIdx(m_freeBuffers.back());
  m_freeBuffers.pop_back();

  m_videoBuffers[bufferIdx]->Acquire(shared_from_this());

  return m_videoBuffers[bufferIdx];
}

void CAMLVideoBufferPool::Return(int id)
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);
  if (m_videoBuffers[id]->m_amlCodec)
  {
    m_videoBuffers[id]->m_amlCodec->ReleaseFrame(m_videoBuffers[id]->m_bufferIndex, true);
    m_videoBuffers[id]->m_amlCodec = nullptr;
  }
  m_freeBuffers.push_back(id);
}

/***************************************************************************/

CDVDVideoCodecAmlogic::CDVDVideoCodecAmlogic(CProcessInfo &processInfo)
  : CDVDVideoCodec(processInfo)
  , m_pFormatName("amcodec")
  , m_opened(false)
  , m_codecControlFlags(0)
  , m_framerate(0.0)
  , m_video_rate(0)
  , m_mpeg2_sequence(NULL)
  , m_h264_sequence(NULL)
  , m_has_keyframe(false)
  , m_bitparser(NULL)
  , m_bitstream(NULL)
{
}

CDVDVideoCodecAmlogic::~CDVDVideoCodecAmlogic()
{
  Close();
}

std::unique_ptr<CDVDVideoCodec> CDVDVideoCodecAmlogic::Create(CProcessInfo& processInfo)
{
  return std::make_unique<CDVDVideoCodecAmlogic>(processInfo);
}

bool CDVDVideoCodecAmlogic::Register()
{
  CDVDFactoryCodec::RegisterHWVideoCodec("amlogic_dec", CDVDVideoCodecAmlogic::Create);
  return true;
}

bool CDVDVideoCodecAmlogic::Open(CDVDStreamInfo &hints, CDVDCodecOptions &options)
{
  bool user_dv_disable = true;
  bool zeroLevel5 = false;

  if (!CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEAMCODEC))
    return false;
  if ((hints.stills && hints.fpsrate == 0) || hints.width == 0)
    return false;

  // close open decoder if necessary
  if (m_opened)
    Close();

  m_hints = hints;
  m_hints.pClock = hints.pClock;

  m_nalLengthSize = 0;
  m_streamMeta = {};
  m_stripHdr10Plus = false;
  m_metadataSequencer.Reset();

  CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::Opening: codec {:d} profile:{:d} extra_size:{:d}", m_hints.codec, hints.profile, hints.extradata.GetSize());

  if (aml_support_dolby_vision())
  {
    user_dv_disable = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
        CSettings::SETTING_COREELEC_AMLOGIC_DV_DISABLE);

    if (!m_hints.cryptoSession)
    {
      if (!user_dv_disable && CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
              CSettings::SETTING_COREELEC_AMLOGIC_DV_LED) == AML_DV_TV_LED)
      {
        zeroLevel5 = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
            CSettings::SETTING_VIDEOPLAYER_DOVIZEROLEVEL5);
        if (zeroLevel5)
          m_streamMeta.flags.push_back("l5-zeroed");
      }
    }
  }

  switch(m_hints.codec)
  {
    case AV_CODEC_ID_MJPEG:
      m_pFormatName = "am-mjpeg";
      break;
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG2))
        goto FAIL;

      switch(m_hints.profile)
      {
        case AV_PROFILE_MPEG2_422:
          CLog::Log(LOGDEBUG, "{}: MPEG2 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 720 || m_hints.width == 544 || m_hints.width == 480) && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      m_mpeg2_sequence_pts = 0;
      m_mpeg2_sequence = new mpeg2_sequence;
      m_mpeg2_sequence->width  = m_hints.width;
      m_mpeg2_sequence->height = m_hints.height;
      m_mpeg2_sequence->ratio  = m_hints.aspect;
      m_mpeg2_sequence->fps_rate  = m_hints.fpsrate;
      m_mpeg2_sequence->fps_scale  = m_hints.fpsscale;
      m_pFormatName = "am-mpeg2";
      break;
    case AV_CODEC_ID_H264:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::h264 size check failed {:d}",CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264));
        goto FAIL;
      }
      switch(hints.profile)
      {
        case AV_PROFILE_H264_HIGH_10:
        case AV_PROFILE_H264_HIGH_10_INTRA:
        case AV_PROFILE_H264_HIGH_422:
        case AV_PROFILE_H264_HIGH_422_INTRA:
        case AV_PROFILE_H264_HIGH_444_PREDICTIVE:
        case AV_PROFILE_H264_HIGH_444_INTRA:
        case AV_PROFILE_H264_CAVLC_444:
          CLog::Log(LOGDEBUG, "{}: H264 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }
      if ((aml_support_h264_4k2k() == AML_NO_H264_4K2K) && ((m_hints.width > 1920) || (m_hints.height > 1088)))
      {
        CLog::Log(LOGDEBUG, "{}::{} - 4K H264 is supported only on Amlogic S802 and S812 chips or newer", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }

      if (m_hints.aspect == 0.0)
      {
        m_h264_sequence_pts = 0;
        m_h264_sequence = new h264_sequence;
        m_h264_sequence->width  = m_hints.width;
        m_h264_sequence->height = m_hints.height;
        m_h264_sequence->ratio  = m_hints.aspect;
      }

      // convert h264-avcC to h264-annex-b as h264-avcC
      // under streamers can have issues when seeking.
      if (m_hints.extradata && m_hints.extradata.GetData()[0] == 1)
      {
        // length-prefix size from the original avcC
        if (m_hints.extradata.GetSize() > 4)
          m_nalLengthSize = (m_hints.extradata.GetData()[4] & 0x3) + 1;

        m_bitstream = new CBitstreamConverter;
        m_bitstream->Open(m_hints.codec, m_hints.extradata.GetData(), m_hints.extradata.GetSize(), true);
        m_bitstream->ResetStartDecode();
        // make sure we do not leak the existing m_hints.extradata
        m_hints.extradata = {};
        m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
        memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());
      }
      else
      {
        m_bitparser = new CBitstreamParser();
        m_bitparser->Open();
      }

      // MVC: the firmware corrupts the dependent view when frame_num wraps around,
      // rewrite the Annex-B stream (header and packets) to 16 bit frame_num.
      if (m_hints.codec_tag == MKTAG('A', 'M', 'V', 'C') ||
          m_hints.codec_tag == MKTAG('M', 'V', 'C', '1'))
      {
        m_pFormatName = "am-h264mvc";
        m_frameNumRewriter = std::make_unique<CMVCFrameNumRewriter>();
        m_mvcOffsets = std::make_unique<CMVCOffsetMetadata>();
        if (m_hints.extradata && m_frameNumRewriter->ProcessAnnexB(m_hints.extradata.GetData(),
                                                                   m_hints.extradata.GetSize(),
                                                                   m_frameNumBuffer))
        {
          m_hints.extradata = FFmpegExtraData(m_frameNumBuffer.size());
          memcpy(m_hints.extradata.GetData(), m_frameNumBuffer.data(), m_frameNumBuffer.size());
        }
        CLog::Log(LOGDEBUG, "{}: MVC frame_num rewrite enabled", __MODULE_NAME__);
      }
      else
        m_pFormatName = "am-h264";

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if (m_hints.width == 720 && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      // assume widescreen for "HD Lite" channels
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 1440 || m_hints.width ==1280) && m_hints.height == 1080 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;;

      break;
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG4))
        goto FAIL;
      m_pFormatName = "am-mpeg4";
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
      // amcodec can't handle h263
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support H263", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
//    case AV_CODEC_ID_FLV1:
//      m_pFormatName = "am-flv1";
//      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      // m_pFormatName = "am-rv";
      // rmvb is not handled well by amcodec
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support RMVB", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
    case AV_CODEC_ID_VC1:
      m_pFormatName = "am-vc1";
      break;
    case AV_CODEC_ID_WMV3:
      m_pFormatName = "am-wmv3";
      break;
    case AV_CODEC_ID_AVS:
    case AV_CODEC_ID_CAVS:
      m_pFormatName = "am-avs";
      break;
    case AV_CODEC_ID_AVS2:
      if (!aml_support_avs2())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AVS2 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-avs2";
      break;
    case AV_CODEC_ID_AVS3:
      if (!aml_support_avs3())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AVS3 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-avs3";
      break;
    case AV_CODEC_ID_VP9:
      if (!aml_support_vp9())
      {
        CLog::Log(LOGDEBUG, "{}::{} - VP9 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-vp9";
      break;
    case AV_CODEC_ID_AV1:
      if (!aml_support_av1())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AV1 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-av1";
      break;
    case AV_CODEC_ID_HEVC:
      if (aml_support_hevc()) {
        if (!aml_support_hevc_8k4k() && ((m_hints.width > 4096) || (m_hints.height > 2176)) &&
            !(aml_support_hevc_oversize_dw() && m_hints.width <= 8192 && m_hints.height <= 4608 &&
              m_hints.width * m_hints.height > 4096 * 2304 &&
              m_hints.width * m_hints.height <= 2 * 4096 * 2304))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 8K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        } else if (!aml_support_hevc_4k2k() && ((m_hints.width > 1920) || (m_hints.height > 1088)))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 4K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        }
      } else {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      if ((hints.profile == AV_PROFILE_HEVC_MAIN_10) && !aml_support_hevc_10bit())
      {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC 10-bit hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-h265";
      if (!m_hints.cryptoSession && aml_support_hevc_mv_pair() &&
          m_hints.stereo_mode == "block_lr" &&
          static_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem())
              ->GetAmlDisplay()
              ->aml_display_support_3d())
      {
        if (m_hints.width == 3840 && m_hints.height == 2160)
          m_hevcMvPairDoubleWrite = 4;
        else if (m_hints.width == 1920 && (m_hints.height == 1080 || m_hints.height == 1088))
          m_hevcMvPairDoubleWrite = 1;
      }
      m_bitstream = new CBitstreamConverter();
      m_bitstream->SetKeepHevcLayers(m_hevcMvPairDoubleWrite != 0);
      m_bitstream->Open(m_hints.codec, m_hints.extradata.GetData(), m_hints.extradata.GetSize(), true);
      if (!m_bitstream->NeedConvert())
        m_bitstream->ResetStartDecode();

      // length-prefix size from the original hvcC, read before the extradata
      // below becomes Annex-B. Stays 0 for Annex-B input
      if (m_hints.extradata.GetSize() > 21 && m_hints.extradata.GetData()[0] == 1)
        m_nalLengthSize = (m_hints.extradata.GetData()[21] & 0x3) + 1;

      // check for hevc-hvcC and convert to h265-annex-b
      if (m_hints.extradata && !m_hints.cryptoSession)
      {
        if ((m_hints.dovi.dv_profile == 4 || m_hints.dovi.dv_profile == 7) && !user_dv_disable &&
             aml_get_cpufamily_id() == AML_S5)
        {
          CLog::Log(LOGINFO, "{}::{} - HEVC bitstream profile {} will be converted to profile 8.1", __MODULE_NAME__, __FUNCTION__,
            m_hints.dovi.dv_profile);

          m_hints.dovi.dv_profile = 8;
          m_hints.dovi.el_present_flag = false;
          m_bitstream->SetConvertDovi(true);
          m_streamMeta.flags.push_back("converted");
        }
      }

      // make sure we do not leak the existing m_hints.extradata
      m_hints.extradata = {};
      m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
      memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());

      if (m_hevcMvPairDoubleWrite)
      {
        m_hevcBaseExtraData = FFmpegExtraData(hints.extradata.GetData(), hints.extradata.GetSize());
        m_mvRewriter = std::make_unique<CHevcMultiviewRewriter>();
        if (m_mvRewriter->Open(m_hints.extradata.GetData(), m_hints.extradata.GetSize(),
                               m_mvBuffer))
        {
          m_mvRewriter->ParseHvcC(hints.extradata.GetData(), hints.extradata.GetSize());
          m_hints.extradata = FFmpegExtraData(m_mvBuffer.data(), m_mvBuffer.size());
          CLog::Log(LOGINFO, "{}::{} - MV-HEVC views are packed as frame packing", __MODULE_NAME__,
                    __FUNCTION__);
        }
        else
        {
          CLog::Log(LOGWARNING, "{}::{} - MV-HEVC stream not supported, playing the base view",
                    __MODULE_NAME__, __FUNCTION__);
          PlayHevcBaseView();
        }
      }
      break;
    case AV_CODEC_ID_VVC:
      if (!aml_support_h266())
      {
        CLog::Log(LOGDEBUG, "{}::{} - H266 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-h266";
      m_bitstream = new CBitstreamConverter();
      m_bitstream->Open(m_hints.codec, m_hints.extradata.GetData(), m_hints.extradata.GetSize(), true);
      if (m_hints.extradata.GetSize() == 0)
        m_bitstream->ResetStartDecode();
      break;
    default:
      CLog::Log(LOGDEBUG, "{}: Unknown hints.codec({:d})", __MODULE_NAME__, m_hints.codec);
      goto FAIL;
  }

  m_aspect_ratio = m_hints.aspect;

  m_Codec = std::shared_ptr<CAMLCodec>(new CAMLCodec(m_processInfo));
  if (!m_Codec)
  {
    CLog::Log(LOGERROR, "{}: Failed to create Amlogic Codec", __MODULE_NAME__);
    goto FAIL;
  }

  m_Codec->SetDoviZeroLevel5(zeroLevel5);
  m_Codec->SetHevcMvPair(m_hevcMvPairDoubleWrite,
                         m_mvRewriter ? m_mvRewriter->GetViewPocOffset() : 0);
  if (m_bitstream)
    m_bitstream->SetDoviZeroLevel5(zeroLevel5);

  // allocate a dummy VideoPicture buffer.
  m_videobuffer.Reset();

  m_videobuffer.iWidth  = m_hints.width;
  m_videobuffer.iHeight = m_hints.height;

  m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
  m_videobuffer.iDisplayHeight = m_videobuffer.iHeight;
  if (m_hints.aspect > 0.0 && !m_hints.forced_aspect)
  {
    m_videobuffer.iDisplayWidth  = ((int)lrint(m_videobuffer.iHeight * m_hints.aspect)) & ~3;
    if (m_videobuffer.iDisplayWidth > m_videobuffer.iWidth)
    {
      m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
      m_videobuffer.iDisplayHeight = ((int)lrint(m_videobuffer.iWidth / m_hints.aspect)) & ~3;
    }
  }

  {
    const AMLVideoOutput output = aml_video_output(m_hints);
    m_videobuffer.hdrType = output.hdrType;
    m_videobuffer.color_space = output.colorSpace;
    m_videobuffer.color_primaries = output.colorPrimaries;
    m_videobuffer.color_transfer = output.colorTransfer;
    m_sdrWhite = output.sdrWhite;
    m_sdrGamma = output.sdrGamma;
  }

  m_processInfo.SetVideoDecoderName(m_pFormatName, true);
  m_processInfo.SetVideoDimensions(m_hints.width, m_hints.height);
  m_processInfo.SetVideoDeintMethod("hardware");
  m_processInfo.SetVideoDAR(m_hints.aspect);

  m_has_keyframe = false;

  if (m_bitstream)
  {
    const CHDRCapabilities caps = CServiceBroker::GetWinSystem()->GetDisplayHDRCapabilities();
    if (!caps.SupportsHDR10Plus())
    {
      m_bitstream->SetRemoveHdr10Plus(true);
      // the flag waits until the converter proves the stream carries HDR10+
      m_stripHdr10Plus = true;
    }
    if (caps.SupportsDolbyVision() == DolbyVisionFormat::DOLBYVISION_TYPE_NONE &&
        m_hints.dovi.dv_profile != 5 &&
        !(m_hints.dovi.dv_profile == 20 && m_hints.dovi.dv_bl_signal_compatibility_id == 0))
    {
      m_bitstream->SetRemoveDovi(true);
      if (m_hints.dovi.dv_profile > 0)
        m_streamMeta.flags.push_back("rpu-removed");
    }
  }

  if (m_hints.contentLightMetadata)
    m_streamMeta.hdrCll = AMLSerializeContentLight(*m_hints.contentLightMetadata);
  if (m_hints.masteringMetadata &&
      (m_hints.masteringMetadata->has_primaries || m_hints.masteringMetadata->has_luminance))
    m_streamMeta.hdrMdcv = AMLSerializeMastering(*m_hints.masteringMetadata);
  // config record and EL presence from hints, not m_hints, which the P7 to P8
  // conversion above has already rewritten
  if (hints.dovi.dv_profile > 0)
    m_streamMeta.doviConfig = AMLSerializeDoviConfig(hints.dovi);
  m_dualLayer = hints.dovi.el_present_flag;

  m_pendingMeta = m_streamMeta;
  m_lastMeta = std::make_shared<const AMLFrameMetadata>(m_streamMeta);
  m_frameMeta = nullptr;
  m_metadataToken = CAMLFrameMetadataStore::GetInstance().Register();
  CAMLFrameMetadataStore::GetInstance().Publish(m_metadataToken, m_lastMeta);

  CLog::Log(LOGINFO, "{}: Opened Amlogic Codec", __MODULE_NAME__);
  return true;
FAIL:
  Close();
  return false;
}

void CDVDVideoCodecAmlogic::Close(void)
{
  CLog::Log(LOGDEBUG, "{}::{}", __MODULE_NAME__, __FUNCTION__);

  // a successor codec may already own the store, so Unregister only clears our own values
  if (m_metadataToken)
  {
    CAMLFrameMetadataStore::GetInstance().Unregister(m_metadataToken);
    m_metadataToken = 0;
  }

  m_videoBufferPool = nullptr;

  if (m_Codec)
    m_Codec->CloseDecoder(), m_Codec = nullptr;

  m_videobuffer.iFlags = 0;
  m_dropRanges.clear();

  if (m_mpeg2_sequence)
    delete m_mpeg2_sequence, m_mpeg2_sequence = NULL;
  if (m_h264_sequence)
    delete m_h264_sequence, m_h264_sequence = NULL;

  if (m_bitstream)
    delete m_bitstream, m_bitstream = NULL;

  if (m_bitparser)
    delete m_bitparser, m_bitparser = NULL;

  m_mvRewriter.reset();
  m_mvRewriterFailed = false;
  m_mvStartRejected = false;
  m_hevcMvPairDoubleWrite = 0;

  m_opened = false;
}

bool CDVDVideoCodecAmlogic::AddData(const DemuxPacket &packet)
{
  // Handle Input, add demuxer packet to input queue, we must accept it or
  // it will be discarded as VideoPlayerVideo has no concept of "try again".

  uint8_t *pData(packet.pData);
  uint32_t iSize(packet.iSize);
  bool doviIsFEL = false;
  bool IsHdr10Plus = false;
  int data_added = false;

  if (pData)
  {
    // named by how the EL arrives; a track pair can open with solo packets, so
    // dt-dl may correct an early st-dl
    if (m_dualLayer && m_streamMeta.structure != "dt-dl")
    {
      m_streamMeta.structure = packet.isDualStream ? "dt-dl" : "st-dl";
      m_pendingMeta.structure = m_streamMeta.structure;
    }

    // latch from the original demuxer payload, before Convert() can strip or
    // rewrite it. Dual-track streams are latched from the base layer at pair
    // completion: the EL carries its own static SEIs with different values
    if (!packet.isDualStream && m_hints.hdrType != StreamHdrType::HDR_TYPE_NONE)
    {
      switch(m_hints.codec)
      {
        case AV_CODEC_ID_HEVC:
          AMLLatchHevcDoviRpu(pData, iSize, m_nalLengthSize, m_pendingMeta);
          AMLLatchHevcSei(pData, iSize, m_nalLengthSize, m_pendingMeta);
          // the statics repeat rarely, so they persist where a skip cannot drop them
          if (!m_pendingMeta.hdrMdcv.empty())
            m_streamMeta.hdrMdcv = m_pendingMeta.hdrMdcv;
          if (!m_pendingMeta.hdrCll.empty())
            m_streamMeta.hdrCll = m_pendingMeta.hdrCll;
          break;
        case AV_CODEC_ID_AV1:
          AMLLatchAv1Metadata(pData, iSize, m_pendingMeta);
          break;
        default:
          break;
      }
    }

    if (m_bitstream)
    {
      if (packet.elSize > 0 && aml_dolby_vision_enabled())
      {
        uint8_t* elData = CDemuxDualLayer::GetEnhancementLayer(packet);
        m_pendingMeta = m_streamMeta;
        if (!m_bitstream->Convert(pData, iSize, elData, packet.elSize))
          return true;
        AMLLatchHevcDoviRpu(elData, packet.elSize, m_nalLengthSize, m_pendingMeta);
        AMLLatchHevcSei(pData, iSize, m_nalLengthSize, m_pendingMeta);
      }
      else
      {
        if (!m_bitstream->Convert(pData, iSize))
        {
          m_pendingMeta = m_streamMeta;
          return true;
        }
      }

      if (!m_bitstream->CanStartDecode())
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitstream)", __FUNCTION__);
        m_pendingMeta = m_streamMeta;
        return true;
      }
      pData = m_bitstream->GetConvertBuffer();
      iSize = m_bitstream->GetConvertSize();
      doviIsFEL = m_bitstream->GetDoviIsFEL();
      IsHdr10Plus = m_bitstream->GetIsHdrPlus();
      if (IsHdr10Plus && m_stripHdr10Plus &&
          std::find(m_streamMeta.flags.begin(), m_streamMeta.flags.end(), "hdr10plus-removed") ==
              m_streamMeta.flags.end())
      {
        m_streamMeta.flags.push_back("hdr10plus-removed");
        m_pendingMeta.flags = m_streamMeta.flags;
      }
    }
    else if (!m_has_keyframe && m_bitparser)
    {
      if (!m_bitparser->CanStartDecode(pData, iSize))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitparser)", __FUNCTION__);
        m_pendingMeta = m_streamMeta;
        return true;
      }
      else
        m_has_keyframe = true;
    }

    if (m_mvcOffsets)
    {
      m_mvcOffsets->Parse(pData, iSize);
      m_subtitlePlane = packet.subtitlePlane;
    }

    if (m_frameNumRewriter &&
        m_frameNumRewriter->ProcessAnnexB(pData, iSize, m_frameNumBuffer))
    {
      if (m_frameNumBuffer.empty())
      {
        // leading picture after an inserted IDR, drop it
        if (m_mvcOffsets)
          m_mvcOffsets->Commit(m_hints.ptsinvalid ? DVD_NOPTS_VALUE : packet.pts);

        m_pendingMeta = m_streamMeta;
        return true;
      }
      pData = m_frameNumBuffer.data();
      iSize = static_cast<int>(m_frameNumBuffer.size());
    }

    if (m_mvRewriter)
    {
      if (!m_mvRewriter->ProcessAnnexB(pData, iSize, m_mvBuffer))
      {
        if (!m_opened)
        {
          if (m_mvRewriter->HasUnsupportedLayout() ||
              (m_mvStartRejected && m_mvRewriter->LastAuIsIrap()))
          {
            CLog::Log(LOGWARNING, "CDVDVideoCodecAmlogic::{}: MV-HEVC stream not supported, playing the base view",
                      __FUNCTION__);
            PlayHevcBaseView();
            m_Codec->SetHevcMvPair(0, 0);
            return AddData(packet);
          }
          if (!m_mvStartRejected)
            CLog::Log(LOGWARNING, "CDVDVideoCodecAmlogic::{}: MV-HEVC access unit not supported, waiting for the next keyframe",
                      __FUNCTION__);
          m_mvStartRejected = true;
          m_mvRewriter->ResetState();
          m_pendingMeta = m_streamMeta;
          return true;
        }
        if (!m_mvRewriterFailed)
          CLog::Log(LOGERROR, "CDVDVideoCodecAmlogic::{}: MV-HEVC access unit not supported",
                    __FUNCTION__);
        m_mvRewriterFailed = true;
        m_pendingMeta = m_streamMeta;
        return true;
      }
      if (!m_opened && m_mvStartRejected && !m_mvRewriter->LastAuIsIrap())
      {
        m_mvRewriter->ResetState();
        m_pendingMeta = m_streamMeta;
        return true;
      }
      if (const auto baseLeft = m_mvRewriter->BaseViewIsLeft())
        m_Codec->SetHevcMvPairBaseLeft(*baseLeft);
      pData = m_mvBuffer.data();
      iSize = static_cast<int>(m_mvBuffer.size());
    }

    FrameRateTracking( pData, iSize, packet.dts, packet.pts);

    if (!m_opened)
    {
      if (packet.pts == DVD_NOPTS_VALUE)
        m_hints.ptsinvalid = true;

      m_processInfo.SetDoviIsFEL(doviIsFEL);
      m_processInfo.SetIsHdr10Plus(IsHdr10Plus);

      CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: Open decoder: fps:{:d}/{:d}", __FUNCTION__, m_hints.fpsrate, m_hints.fpsscale);
      if (m_Codec && !m_Codec->OpenDecoder(m_hints, doviIsFEL, m_videobuffer.hdrType))
        CLog::Log(LOGERROR, "CDVDVideoCodecAmlogic::{}: Failed to open Amlogic Codec", __FUNCTION__);

      m_videoBufferPool = std::shared_ptr<CAMLVideoBufferPool>(new CAMLVideoBufferPool());

      m_opened = true;
    }
  }

  if (packet.pSideData && packet.iSideDataElems > 0)
  {
    const AVPacketSideData* sideData = av_packet_side_data_get(static_cast<AVPacketSideData*>(packet.pSideData),
                                                               packet.iSideDataElems,
                                                               AV_PKT_DATA_DYNAMIC_HDR10_PLUS);

    if (sideData && sideData->size >= sizeof(AVDynamicHDRPlus))
    {
      // mkv block additions arrive parsed since ffmpeg 9, so the raw T.35 the
      // kernel ioctl expects is rebuilt behind the 6 header bytes ffmpeg's
      // serializer leaves out
      uint8_t t35[6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE] = {0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04};
      uint8_t* payload = t35 + 6;
      size_t payloadSize = sizeof(t35) - 6;
      if (av_dynamic_hdr_plus_to_t35(reinterpret_cast<const AVDynamicHDRPlus*>(sideData->data),
                                   &payload, &payloadSize) >= 0)
      {
        const size_t t35Size = payloadSize + 6;
        AMLLatchHdr10PlusT35(t35, t35Size, m_pendingMeta);
        if (m_Codec->AddHDR10PData(t35, t35Size) < 0)
          CLog::Log(LOGWARNING, "CDVDVideoCodecAmlogic::{}: failed to set hdr10p data with size {}", __FUNCTION__,
            t35Size);
      }
    }
  }

  data_added = m_Codec->AddData(pData, iSize, packet.dts, m_hints.ptsinvalid ? DVD_NOPTS_VALUE : packet.pts);

  if (data_added && packet.pData)
  {
    if (m_mvcOffsets)
      m_mvcOffsets->Commit(m_hints.ptsinvalid ? DVD_NOPTS_VALUE : packet.pts);

    // pictures leave the decoder long after their packets, so a drop request reaches
    // them through the dts range of the packets added under it
    const double dts = packet.dts != DVD_NOPTS_VALUE ? packet.dts : packet.pts;
    if (dts != DVD_NOPTS_VALUE)
    {
      const bool open = !m_dropRanges.empty() && m_dropRanges.back().endDts == DVD_NOPTS_VALUE;
      if (m_codecControlFlags & DVD_CODEC_CTRL_DROP)
      {
        if (!open)
        {
          m_dropRanges.push_back({dts, DVD_NOPTS_VALUE});
          CLog::Log(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: drop from dts {:.3f}",
                    __FUNCTION__, dts / DVD_TIME_BASE);
        }
      }
      else if (open)
      {
        m_dropRanges.back().endDts = dts;
        CLog::Log(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecAmlogic::{}: drop until dts {:.3f}",
                  __FUNCTION__, dts / DVD_TIME_BASE);
      }
    }

    m_pendingMeta.Inherit(*m_lastMeta);
    // consecutive frames with equal values share one copy
    if (!(m_pendingMeta == *m_lastMeta))
      m_lastMeta = std::make_shared<const AMLFrameMetadata>(m_pendingMeta);
    if (m_hints.ptsinvalid || packet.pts == DVD_NOPTS_VALUE)
      CAMLFrameMetadataStore::GetInstance().Publish(m_metadataToken, m_lastMeta);
    else
      m_metadataSequencer.Commit(packet.pts, m_lastMeta);
    m_pendingMeta = m_streamMeta;
  }

  return data_added;
}

// drop the multiview rewrite and decode only the base view of the stream
void CDVDVideoCodecAmlogic::PlayHevcBaseView()
{
  m_mvRewriter.reset();
  m_hevcMvPairDoubleWrite = 0;
  m_bitstream->Close();
  m_bitstream->SetKeepHevcLayers(false);
  m_bitstream->Open(m_hints.codec, m_hevcBaseExtraData.GetData(), m_hevcBaseExtraData.GetSize(),
                    true);
  if (!m_bitstream->NeedConvert())
    m_bitstream->ResetStartDecode();
  m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraData(), m_bitstream->GetExtraSize());
}

void CDVDVideoCodecAmlogic::Reset(void)
{
  m_Codec->Reset();

  m_mpeg2_sequence_pts = 0;
  m_has_keyframe = false;
  if (m_frameNumRewriter)
    m_frameNumRewriter->ResetState();
  if (m_mvRewriter)
    m_mvRewriter->ResetState();
  if (m_mvcOffsets)
    m_mvcOffsets->Reset();
  m_metadataSequencer.Reset();
  m_pendingMeta = m_streamMeta;
  m_dropRanges.clear();
  if (m_bitstream)
  {
    switch(m_hints.codec)
    {
      case AV_CODEC_ID_VVC:
        if (m_hints.extradata.GetSize() > 0)
          break;
        [[fallthrough]];
      case AV_CODEC_ID_H264:
        m_bitstream->ResetStartDecode();
        break;
      case AV_CODEC_ID_HEVC:
        if (!m_bitstream->NeedConvert())
          m_bitstream->ResetStartDecode();
        break;
      default:
        break;
    }
  }
}

CDVDVideoCodec::VCReturn CDVDVideoCodecAmlogic::GetPicture(VideoPicture* pVideoPicture)
{
  if (!m_Codec)
    return VC_ERROR;

  // a dropped picture is never rendered, and at the end of the stream no next picture releases it
  if (pVideoPicture->videoBuffer && (pVideoPicture->iFlags & DVP_FLAG_DROPPED))
  {
    pVideoPicture->videoBuffer->Release();
    pVideoPicture->videoBuffer = nullptr;
  }

  VCReturn retVal = m_Codec->GetPicture(&m_videobuffer);

  if (retVal == VC_PICTURE)
  {
    if (pVideoPicture->videoBuffer)
      pVideoPicture->videoBuffer->Release();
    pVideoPicture->videoBuffer = nullptr;
    pVideoPicture->SetParams(m_videobuffer);
    pVideoPicture->m_3dSubtitleDepth =
        m_mvcOffsets ? m_mvcOffsets->GetDepth(static_cast<double>(m_Codec->GetOMXPts()),
                                              m_subtitlePlane)
                     : 0;

    if (!m_dropRanges.empty() && pVideoPicture->pts != DVD_NOPTS_VALUE)
    {
      // amlvideo may rebuild the pts from 90 kHz, up to one tick below the packet pts
      constexpr double PTS_90KHZ_TICK = DVD_TIME_BASE / 90000.0;
      const double pts = pVideoPicture->pts + PTS_90KHZ_TICK;
      std::erase_if(m_dropRanges, [pts](const DropRange& range)
                    { return range.endDts != DVD_NOPTS_VALUE && pts >= range.endDts; });
      if (std::ranges::any_of(m_dropRanges,
                              [pts](const DropRange& range) { return pts >= range.startDts; }))
        pVideoPicture->iFlags |= DVP_FLAG_DROPPED;
    }

    m_metadataSequencer.Consume(static_cast<double>(m_Codec->GetOMXPts()), m_frameMeta);
    pVideoPicture->videoBuffer = m_videoBufferPool->Get();
    static_cast<CAMLVideoBuffer*>(pVideoPicture->videoBuffer)->Set(this, m_Codec,
     m_Codec->GetOMXPts(), m_Codec->GetAmlDuration(), m_Codec->GetBufferIndex(), m_metadataToken,
     m_frameMeta, m_sdrWhite, m_sdrGamma);;
  }

  // check for mpeg2 aspect ratio changes
  if (m_mpeg2_sequence && pVideoPicture->pts >= m_mpeg2_sequence_pts)
    m_aspect_ratio = m_mpeg2_sequence->ratio;

  // check for h264 aspect ratio changes
  if (m_h264_sequence && pVideoPicture->pts >= m_h264_sequence_pts)
    m_aspect_ratio = m_h264_sequence->ratio;

  pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
  pVideoPicture->iDisplayHeight = pVideoPicture->iHeight;
  if (m_aspect_ratio > 1.0f && !m_hints.forced_aspect)
  {
    pVideoPicture->iDisplayWidth  = ((int)lrint(pVideoPicture->iHeight * m_aspect_ratio)) & ~3;
    if (pVideoPicture->iDisplayWidth > pVideoPicture->iWidth)
    {
      pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
      pVideoPicture->iDisplayHeight = ((int)lrint(pVideoPicture->iWidth / m_aspect_ratio)) & ~3;
    }
  }

  return retVal;
}

void CDVDVideoCodecAmlogic::SetCodecControl(int flags)
{
  if (m_codecControlFlags != flags)
  {
    CLog::Log(LOGDEBUG, LOGVIDEO, "{} {:x}->{:x}",  __func__, m_codecControlFlags, flags);
    m_codecControlFlags = flags;

    if (m_Codec)
      m_Codec->SetDrain((flags & DVD_CODEC_CTRL_DRAIN) != 0);
  }
}

int CDVDVideoCodecAmlogic::GetDataLevel() const
{
  if (m_Codec)
  {
    int data_len, free_len, size;
    return static_cast<int>(m_Codec->GetBufferLevel(0, data_len, free_len, size));
  }

  return 0;
}

bool CDVDVideoCodecAmlogic::SupportsExtention()
{
  return aml_support_h264mvc();
}

void CDVDVideoCodecAmlogic::SetSpeed(int iSpeed)
{
  if (m_Codec)
    m_Codec->SetSpeed(iSpeed);
}

void CDVDVideoCodecAmlogic::FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts)
{
  // mpeg2 handling
  if (m_mpeg2_sequence)
  {
    // probe demux for sequence_header_code NAL and
    // decode aspect ratio and frame rate.
    if (CBitstreamConverter::mpeg2_sequence_header(pData, iSize, m_mpeg2_sequence) &&
       (m_mpeg2_sequence->fps_rate > 0) && (m_mpeg2_sequence->fps_scale > 0))
    {
      if (!m_mpeg2_sequence->fps_scale || !m_mpeg2_sequence->fps_scale)
        return;

      m_mpeg2_sequence_pts = pts;
      if (m_mpeg2_sequence_pts == DVD_NOPTS_VALUE)
        m_mpeg2_sequence_pts = dts;

      m_hints.fpsrate = m_mpeg2_sequence->fps_rate;
      m_hints.fpsscale = m_mpeg2_sequence->fps_scale;
      m_framerate = static_cast<float>(m_mpeg2_sequence->fps_rate) / m_mpeg2_sequence->fps_scale;
      m_video_rate = (int)(0.5 + (96000.0 / m_framerate));

      m_hints.width    = m_mpeg2_sequence->width;
      m_hints.height   = m_mpeg2_sequence->height;
      m_hints.aspect   = m_mpeg2_sequence->ratio;

      m_processInfo.SetVideoFps(m_framerate);
      m_processInfo.SetVideoDAR(m_hints.aspect);
    }
    return;
  }

  // h264 aspect ratio handling
  if (m_h264_sequence)
  {
    // probe demux for SPS NAL and decode aspect ratio
    if (CBitstreamConverter::h264_sequence_header(pData, iSize, m_h264_sequence))
    {
      m_h264_sequence_pts = pts;
      if (m_h264_sequence_pts == DVD_NOPTS_VALUE)
          m_h264_sequence_pts = dts;

      CLog::Log(LOGDEBUG, "{}: detected h264 aspect ratio({:f})",
        __MODULE_NAME__, m_h264_sequence->ratio);
      m_hints.width    = m_h264_sequence->width;
      m_hints.height   = m_h264_sequence->height;
      m_hints.aspect   = m_h264_sequence->ratio;
    }
  }
}
