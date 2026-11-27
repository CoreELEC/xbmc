/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "HevcSei.h"
#include "cores/FFmpeg.h"

#include <stdint.h>
#include <vector>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>

#ifdef HAVE_LIBDOVI
#include <libdovi/rpu_parser.h>
#endif
}

typedef struct mpeg2_sequence
{
  uint32_t width;
  uint32_t height;
  uint32_t fps_rate;
  uint32_t fps_scale;
  float ratio;
  uint32_t ratio_info;
} mpeg2_sequence;

typedef struct h264_sequence
{
  uint32_t  width;
  uint32_t  height;
  float     ratio;
  uint32_t  ratio_info;
} h264_sequence;

class CBitstreamParser
{
public:
  CBitstreamParser() = default;
  ~CBitstreamParser() = default;

  static bool Open() { return true; }
  static bool CanStartDecode(const uint8_t* buf, int buf_size);
};

class CBitstreamConverter
{
public:
  CBitstreamConverter();
  ~CBitstreamConverter();

  bool Open(enum AVCodecID codec, const uint8_t* in_extradata, int in_extrasize);
  bool Open(enum AVCodecID codec, const uint8_t* in_extradata, int in_extrasize, bool to_annexb);
  void Close();
  bool NeedConvert() const { return m_convert_bitstream; }
  bool Convert(uint8_t* pData, int iSize);
  bool Convert(uint8_t* pData_bl, int iSize_bl, uint8_t* pData_el, int iSize_el);
  uint8_t* GetConvertBuffer() const;
  int GetConvertSize() const;
  uint8_t* GetExtraData();
  const uint8_t* GetExtraData() const;
  int GetExtraSize() const;
  void ResetStartDecode();
  bool CanStartDecode() const;
  void SetConvertDovi(bool value) { m_convert_dovi = value; }
  void SetRemoveDovi(bool value) { m_removeDovi = value; }
  void SetRemoveHdr10Plus(bool value) { m_removeHdr10Plus = value; }
  void SetKeepHevcLayers(bool value) { m_keepHevcLayers = value; }
  void SetDoviZeroLevel5(bool value) { m_setDoviZeroLevel5 = value; }
  bool GetDoviIsFEL() const { return m_doviIsFEL; }
  bool GetIsHdrPlus() const { return m_IsHdr10Plus; }

  static bool mpeg2_sequence_header(const uint8_t* data,
                                    const uint32_t size,
                                    mpeg2_sequence* sequence);
  static bool h264_sequence_header(const uint8_t *data,
                                   const uint32_t size,
                                   h264_sequence *sequence);

protected:
  // bitstream to bytestream (Annex B) conversion support.
  bool IsIDR(uint8_t unit_type);
  static bool IsAnnexB(const uint8_t* data, int size);
  bool HasStartAnnexB(const uint8_t* data, int size);

#ifdef HAVE_LIBDOVI
  const DoviData* processDoviRpu(uint8_t* buf, uint32_t nalSize);
#endif

  // Non-owning view into m_convertPacket or m_rewriteBuffer; valid until next Convert()/Close().
  uint8_t* m_convertBuffer;
  int m_convertSize;
  bool m_vvcFormatChecked{false};
  bool m_vvcAnnexB{false};
  uint8_t* m_inputBuffer{nullptr};
  int m_inputSize{0};
  bool m_to_annexb{false};

  bool m_convert_bitstream;

  FFmpegExtraData m_extraData;
  AVCodecID m_codec;
  bool m_start_decode;
  bool m_convert_dovi;
  bool m_removeDovi;
  bool m_removeHdr10Plus;
  bool m_setDoviZeroLevel5;
  bool m_doviIsFEL{false};
  bool m_doviELTested{false};
  bool m_IsHdr10Plus{false};
  bool m_Hdr10PlusTested{false};
  bool m_hevcMultiLayer{false};
  bool m_keepHevcLayers{false};

private:
  bool BitstreamConvertInit(const char* filterName, const uint8_t* extraData, int extraDataSize);
  void AppendMvcParameterSets(const uint8_t* extraData, int extraDataSize);
  bool HasRecoveryPoint(const uint8_t* data, int size);
  bool BitstreamConvert(const uint8_t* pData, int iSize);
  bool ProcessAnnexB(const uint8_t* data, int size);

  AVBSFContext* m_bitstreamFilter{nullptr};
  AVPacket* m_convertPacket{nullptr};
  std::vector<uint8_t> m_rewriteBuffer;
  std::vector<uint8_t> m_seiBuffer;
  std::vector<CHevcSei> m_seiMessages;
  uint8_t m_nalLengthSize{0};
};
