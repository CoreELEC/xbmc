/*
 *  Copyright (C) 2026 Team CoreELEC
 *  This file is part of CoreELEC - https://coreelec.org
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "HevcMultiviewRewriter.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <set>

namespace
{
enum class NalType : int
{
  IDR_W_RADL = 19,
  IDR_N_LP = 20,
  VPS = 32,
  SPS = 33,
  PPS = 34,
  AUD = 35,
  SEI_PREFIX = 39,
  UNSPEC62 = 62,
};

constexpr int Nal(NalType t)
{
  return static_cast<int>(t);
}

constexpr int DPB_SIZE = 16;
// three_dimensional_reference_displays_info, H.265 annex G
constexpr uint32_t SEI_3D_REFERENCE_DISPLAYS_INFO = 176;
constexpr int NUM_REORDER = 9;
constexpr size_t SLICE_HEADER_BYTES = 512;
// pps_extension_present_flag with an empty pps_multilayer_extension
constexpr std::array<uint8_t, 13> EMPTY_MULTILAYER_EXT = {1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0};

bool IsIdr(int t)
{
  return t == Nal(NalType::IDR_W_RADL) || t == Nal(NalType::IDR_N_LP);
}

bool IsIrap(int t)
{
  return t >= 16 && t <= 23;
}

bool IsSubLayerNonRef(int t)
{
  return t <= 14 && t % 2 == 0;
}

// a short term count whose list entry width changes once the long term picture is counted
bool IsBadRefCount(int n)
{
  return n == 1 || n == 2 || n == 4;
}

int CeilLog2(int n)
{
  int bits = 0;
  while ((1 << bits) < n)
    bits++;
  return bits;
}

std::vector<uint8_t> Unescape(const uint8_t* data, size_t size, std::vector<size_t>* index)
{
  std::vector<uint8_t> out;
  out.reserve(size);
  int zeros = 0;
  for (size_t i = 0; i < size; i++)
  {
    if (zeros >= 2 && data[i] == 0x03)
    {
      zeros = 0;
      continue;
    }
    out.push_back(data[i]);
    if (index)
      index->push_back(i);
    zeros = data[i] == 0 ? zeros + 1 : 0;
  }
  return out;
}

void Escape(const uint8_t* data, size_t size, std::vector<uint8_t>& out)
{
  int zeros = 0;
  for (size_t i = 0; i < size; i++)
  {
    if (zeros >= 2 && data[i] <= 0x03)
    {
      out.push_back(0x03);
      zeros = 0;
    }
    out.push_back(data[i]);
    zeros = data[i] == 0 ? zeros + 1 : 0;
  }
}

class BitReader
{
public:
  BitReader(const std::vector<uint8_t>& data, size_t bitPos) : m_data(data), m_pos(bitPos) {}

  uint32_t U(int n)
  {
    uint32_t v = 0;
    for (int i = 0; i < n; i++)
    {
      if (m_pos >= m_data.size() * 8)
      {
        m_error = true;
        return 0;
      }
      v = (v << 1) | ((m_data[m_pos >> 3] >> (7 - (m_pos & 7))) & 1);
      m_pos++;
    }
    return v;
  }

  uint32_t Ue()
  {
    int zeros = 0;
    while (U(1) == 0)
    {
      if (m_error || ++zeros > 31)
      {
        m_error = true;
        return 0;
      }
    }
    return ((1u << zeros) - 1) + U(zeros);
  }

  int32_t Se()
  {
    const uint32_t k = Ue();
    return (k & 1) ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
  }

  // position of the rbsp_stop_one_bit
  size_t StopBit() const
  {
    for (size_t p = m_data.size() * 8; p > 0; p--)
    {
      if ((m_data[(p - 1) >> 3] >> (7 - ((p - 1) & 7))) & 1)
        return p - 1;
    }
    return 0;
  }

  size_t Pos() const { return m_pos; }
  void Seek(size_t pos) { m_pos = pos; }
  bool Error() const { return m_error; }

private:
  const std::vector<uint8_t>& m_data;
  size_t m_pos;
  bool m_error = false;
};

class BitWriter
{
public:
  void U(uint32_t v, int n)
  {
    for (int i = n - 1; i >= 0; i--)
      Bit((v >> i) & 1);
  }

  void Ue(uint32_t v)
  {
    const uint64_t x = static_cast<uint64_t>(v) + 1;
    int len = 0;
    while ((x >> len) > 1)
      len++;
    U(0, len);
    U(static_cast<uint32_t>(x), len + 1);
  }

  void Se(int32_t v) { Ue(v > 0 ? 2 * v - 1 : -2 * v); }

  void Copy(BitReader& r, size_t n)
  {
    for (size_t i = 0; i < n; i++)
      Bit(r.U(1));
  }

  void Bit(int b)
  {
    if ((m_bits & 7) == 0)
      m_data.push_back(0);
    if (b)
      m_data.back() |= 0x80 >> (m_bits & 7);
    m_bits++;
  }

  void Trailing()
  {
    Bit(1);
    while (m_bits & 7)
      Bit(0);
  }

  const std::vector<uint8_t>& Data() const { return m_data; }

private:
  std::vector<uint8_t> m_data;
  size_t m_bits = 0;
};

// reads a field and writes it unchanged
class Transcriber
{
public:
  Transcriber(BitReader& r, BitWriter& w) : m_r(r), m_w(w) {}

  uint32_t U(int n)
  {
    const uint32_t v = m_r.U(n);
    m_w.U(v, n);
    return v;
  }

  uint32_t Ue()
  {
    const uint32_t v = m_r.Ue();
    m_w.Ue(v);
    return v;
  }

  int32_t Se()
  {
    const int32_t v = m_r.Se();
    m_w.Se(v);
    return v;
  }

private:
  BitReader& m_r;
  BitWriter& m_w;
};

void SortRps(std::vector<std::pair<int, bool>>& rps)
{
  std::vector<std::pair<int, bool>> neg;
  std::vector<std::pair<int, bool>> pos;
  for (const auto& e : rps)
    (e.first < 0 ? neg : pos).push_back(e);
  std::stable_sort(neg.begin(), neg.end(), [](auto& a, auto& b) { return a.first > b.first; });
  std::stable_sort(pos.begin(), pos.end(), [](auto& a, auto& b) { return a.first < b.first; });
  rps = neg;
  rps.insert(rps.end(), pos.begin(), pos.end());
}

void ScalingListData(Transcriber& t)
{
  for (int sizeId = 0; sizeId < 4; sizeId++)
  {
    for (int matrixId = 0; matrixId < 6; matrixId += sizeId == 3 ? 3 : 1)
    {
      if (!t.U(1))
      {
        t.Ue();
        continue;
      }
      if (sizeId > 1)
        t.Se();
      const int coefs = std::min(64, 1 << (4 + (sizeId << 1)));
      for (int i = 0; i < coefs; i++)
        t.Se();
    }
  }
}

void AppendNal(const std::vector<uint8_t>& nal, std::vector<uint8_t>& out)
{
  static const uint8_t startCode[] = {0, 0, 0, 1};
  out.insert(out.end(), startCode, startCode + 4);
  out.insert(out.end(), nal.begin(), nal.end());
}

void AppendEscaped(const std::vector<uint8_t>& raw, size_t keep, std::vector<uint8_t>& out)
{
  static const uint8_t startCode[] = {0, 0, 0, 1};
  out.insert(out.end(), startCode, startCode + 4);
  out.insert(out.end(), raw.begin(), raw.begin() + keep);
  Escape(raw.data() + keep, raw.size() - keep, out);
}

template<typename F>
void ForEachNal(const uint8_t* data, size_t size, F&& f)
{
  size_t i = 0;
  size_t start = 0;
  bool open = false;
  while (i + 3 <= size)
  {
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
    {
      if (open)
      {
        size_t end = i;
        while (end > start && data[end - 1] == 0)
          end--;
        f(data + start, end - start);
      }
      i += 3;
      start = i;
      open = true;
      continue;
    }
    i++;
  }
  if (open && start < size)
  {
    size_t end = size;
    while (end > start && data[end - 1] == 0)
      end--;
    f(data + start, end - start);
  }
}

std::vector<std::pair<int, bool>> ReadStRps(
    BitReader& r,
    int idx,
    const std::vector<std::vector<std::pair<int, bool>>>& sets,
    bool sliceHeader)
{
  std::vector<std::pair<int, bool>> out;
  const bool pred = idx != 0 ? r.U(1) : false;
  if (pred)
  {
    int refIdx = idx - 1;
    if (sliceHeader)
      refIdx = idx - static_cast<int>(r.Ue() + 1);
    if (refIdx < 0 || refIdx >= static_cast<int>(sets.size()))
    {
      r.U(64);
      return out;
    }
    const auto& ref = sets[refIdx];
    const int sign = r.U(1);
    const int drps = (1 - 2 * sign) * static_cast<int>(r.Ue() + 1);
    for (size_t i = 0; i <= ref.size(); i++)
    {
      const bool used = r.U(1);
      const bool useDelta = used ? false : r.U(1);
      if (used || useDelta)
        out.emplace_back(drps + (i < ref.size() ? ref[i].first : 0), used);
    }
    SortRps(out);
    return out;
  }
  const int numNeg = r.Ue();
  const int numPos = r.Ue();
  int prev = 0;
  for (int i = 0; i < numNeg && !r.Error(); i++)
  {
    prev -= static_cast<int>(r.Ue() + 1);
    out.emplace_back(prev, r.U(1));
  }
  prev = 0;
  for (int i = 0; i < numPos && !r.Error(); i++)
  {
    prev += static_cast<int>(r.Ue() + 1);
    out.emplace_back(prev, r.U(1));
  }
  return out;
}

// a VPS with two layers whose second layer is a view, not an auxiliary picture such as alpha.
// `sliceIlp` tells if the slices of the second layer carry inter_layer_pred_enabled_flag
bool IsTwoViewVps(const std::vector<uint8_t>& rbsp, bool& sliceIlp, std::array<uint32_t, 2>& viewId)
{
  constexpr int SCALABILITY_MULTIVIEW = 1;
  constexpr int SCALABILITY_AUXILIARY = 3;

  BitReader r(rbsp, 16);
  r.U(4);
  const bool baseInternal = r.U(1);
  r.U(1);
  if (r.U(6) != 1 || r.U(3) != 0)
    return false;
  r.U(1 + 16 + 96);
  r.U(1);
  for (int i = 0; i < 3; i++)
    r.Ue();
  const int maxLayerId = r.U(6);
  const uint32_t numLayerSets = r.Ue() + 1;
  if (numLayerSets > 1024)
    return false;
  for (uint32_t i = 1; i < numLayerSets; i++)
    r.U(maxLayerId + 1);
  if (r.U(1))
  {
    r.U(32);
    r.U(32);
    if (r.U(1))
      r.Ue();
    if (r.Ue() != 0)
      return false;
  }
  if (!r.U(1))
    return false;
  while (r.Pos() & 7)
    r.U(1);
  if (baseInternal)
    r.U(8);
  const bool splitting = r.U(1);
  uint32_t mask = 0;
  int numTypes = 0;
  for (int i = 0; i < 16; i++)
  {
    const uint32_t bit = r.U(1);
    mask |= bit << i;
    numTypes += bit;
  }
  if (!(mask & (1 << SCALABILITY_MULTIVIEW)) || (mask & (1 << SCALABILITY_AUXILIARY)))
    return false;

  std::vector<int> dimLen;
  for (int i = 0; i < numTypes - splitting; i++)
    dimLen.push_back(r.U(3) + 1);
  const bool layerIdPresent = r.U(1);
  if (layerIdPresent)
    r.U(6);
  if (!splitting)
  {
    for (const int len : dimLen)
      r.U(len);
  }
  const int viewIdLen = r.U(4);
  viewId[0] = r.U(viewIdLen);
  viewId[1] = r.U(viewIdLen);
  if (!r.U(1))
    return false;
  if (r.U(1))
    r.U(3 * 2);
  if (r.U(1))
    r.U(3);
  sliceIlp = !r.U(1);
  return !r.Error();
}

} // namespace

bool CHevcMultiviewRewriter::ParseSps(const std::vector<uint8_t>& rbsp,
                                      int layer,
                                      std::vector<uint8_t>* out)
{
  BitReader r(rbsp, 16);
  BitWriter w;
  w.U((rbsp[0] << 8) | rbsp[1], 16);
  Transcriber t(r, w);
  Sps sps;

  t.U(4);
  const int maxSubLayers = t.U(3);
  const bool multiLayerExt = layer > 0 && maxSubLayers == 7;
  if (!multiLayerExt)
  {
    if (maxSubLayers != 0)
      return false;
    t.U(1);
    t.U(32);
    t.U(32);
    t.U(32);
  }
  const int id = t.Ue();
  if (multiLayerExt)
  {
    if (t.U(1) && t.U(8) != 0)
      return false;
  }
  else
  {
    sps.chroma = t.Ue();
    if (sps.chroma == 3)
      return false;
    sps.format.push_back(sps.chroma);
    sps.format.push_back(t.Ue());
    sps.format.push_back(t.Ue());
    if (t.U(1))
    {
      for (int i = 0; i < 4; i++)
        t.Ue();
    }
    sps.format.push_back(t.Ue());
    sps.format.push_back(t.Ue());
  }
  // vh265 takes RPS deltas as 13 bit values: the right view offset plus a delta must fit
  const int log2Poc = r.Ue();
  if (log2Poc > 7)
    return false;
  sps.log2Poc = log2Poc + 4;
  w.Ue(log2Poc + (out ? 2 : 0));
  if (!multiLayerExt)
  {
    if (t.U(1) && maxSubLayers != 0)
      return false;
    const int db = r.Ue();
    const int ro = r.Ue();
    r.Ue();
    if (out)
    {
      w.Ue(DPB_SIZE - 1);
      w.Ue(NUM_REORDER);
      w.Ue(0);
    }
    else
    {
      w.Ue(db);
      w.Ue(ro);
      w.Ue(0);
    }
  }
  for (int i = 0; i < 6; i++)
    sps.tools.push_back(t.Ue());
  const bool scaling = t.U(1);
  if (scaling)
  {
    const bool infer = multiLayerExt ? t.U(1) : false;
    if (infer)
      t.U(6);
    else if (t.U(1))
      ScalingListData(t);
  }

  sps.tools.push_back(scaling);
  sps.tools.push_back(t.U(1));
  sps.sao = t.U(1);
  if (t.U(1))
    return false;

  const int numSets = t.Ue();
  if (numSets > 64)
    return false;
  const size_t setsStart = r.Pos();
  std::vector<std::vector<std::pair<int, bool>>> sets;
  for (int i = 0; i < numSets && !r.Error(); i++)
    sets.push_back(ReadStRps(r, i, sets, false));
  const size_t setsEnd = r.Pos();
  r.Seek(setsStart);
  w.Copy(r, setsEnd - setsStart);
  for (const auto& s : sets)
  {
    Rps rps;
    for (const auto& e : s)
      rps.push_back({e.first, e.second});
    sps.stRps.push_back(rps);
  }
  if (r.U(1))
    return false;
  w.U(1, 1);
  w.Ue(0);
  sps.tmvp = t.U(1);
  sps.tools.push_back(sps.sao);
  sps.tools.push_back(sps.tmvp);
  sps.tools.push_back(t.U(1));
  const size_t end = r.StopBit();
  if (r.Error() || end < r.Pos())
    return false;
  w.Copy(r, end - r.Pos());
  w.Trailing();

  if (out && m_haveLayer0Sps && sps.log2Poc + 2 != m_newLog2Poc)
    return false;

  m_sps[id] = sps;
  if (out)
  {
    m_newLog2Poc = sps.log2Poc + 2;
    m_viewPocOffset = 1 << sps.log2Poc;
    m_newNumStRps = static_cast<int>(sps.stRps.size());
    m_haveLayer0Sps = true;
    out->clear();
    AppendEscaped(w.Data(), 0, *out);
  }
  return true;
}

bool CHevcMultiviewRewriter::ParsePps(const std::vector<uint8_t>& rbsp,
                                      int layer,
                                      std::vector<uint8_t>* out)
{
  BitReader r(rbsp, 16);
  BitWriter w;
  w.U((rbsp[0] << 8) | rbsp[1], 16);
  Transcriber t(r, w);
  Pps pps;

  const int id = t.Ue();
  pps.spsId = t.Ue();

  // the slices of both views are written with the layer 0 PPS and the output always signals
  // list modifications, so the layer 1 PPS may differ in its ids, in that flag and by an empty
  // multilayer extension
  const size_t bitsPos = r.Pos();
  std::vector<uint8_t> bits;
  {
    BitReader b(rbsp, 16);
    b.Seek(bitsPos);
    const size_t stop = b.StopBit();
    while (b.Pos() < stop && !b.Error())
      bits.push_back(b.U(1));
  }

  t.U(1);
  pps.outFlag = r.U(1);
  w.U(1, 1);
  if (pps.outFlag)
    return false;
  pps.extraBits = t.U(3);
  t.U(1);
  pps.cabacInit = t.U(1);
  pps.nref[0] = t.Ue() + 1;
  pps.nref[1] = t.Ue() + 1;
  if (pps.nref[0] > 15 || pps.nref[1] > 15)
    return false;
  t.Se();
  t.U(1);
  t.U(1);
  if (t.U(1))
    t.Ue();
  t.Se();
  t.Se();
  pps.chromaQp = t.U(1);
  pps.wp = t.U(1);
  pps.wbp = t.U(1);
  t.U(1);
  if (t.U(1))
    return false;
  pps.wpp = t.U(1);
  pps.lfSlices = t.U(1);
  pps.dbfCtrl = t.U(1);
  if (pps.dbfCtrl)
  {
    pps.dbfOverride = t.U(1);
    pps.dbfDisable = t.U(1);
    if (!pps.dbfDisable)
    {
      t.Se();
      t.Se();
    }
  }
  if (t.U(1))
    return false;
  const size_t listsModPos = r.Pos();
  pps.listsMod = r.U(1);
  w.U(1, 1);
  t.Ue();
  pps.shExt = t.U(1);
  if (r.Pos() - bitsPos > bits.size())
    return false;
  const std::vector<uint8_t> ext(bits.begin() + (r.Pos() - bitsPos), bits.end());
  bits.resize(r.Pos() - bitsPos);
  bits.erase(bits.begin() + (listsModPos - bitsPos));
  const bool emptyExt =
      m_pps0Ext.size() == 1 &&
      std::equal(ext.begin(), ext.end(), EMPTY_MULTILAYER_EXT.begin(), EMPTY_MULTILAYER_EXT.end());
  if (layer == 0)
  {
    m_pps0Bits = bits;
    m_pps0Ext = ext;
  }
  else if (bits != m_pps0Bits || (ext != m_pps0Ext && !emptyExt))
    return false;
  if (t.U(1) && t.U(1))
    return false;
  const size_t end = r.StopBit();
  if (r.Error() || end < r.Pos())
    return false;
  w.Copy(r, end - r.Pos());
  w.Trailing();

  if (layer == 0 && id != 0)
  {
    m_unsupportedLayout = true;
    return false;
  }
  m_pps[id] = pps;
  if (out)
  {
    out->clear();
    AppendEscaped(w.Data(), 0, *out);
  }
  return true;
}

bool CHevcMultiviewRewriter::RewriteVps(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>& out)
{
  if (!IsTwoViewVps(rbsp, m_sliceIlp, m_viewId))
    return false;

  BitReader r(rbsp, 16);
  BitWriter w;
  w.U((rbsp[0] << 8) | rbsp[1], 16);
  w.Copy(r, 6);
  r.U(6);
  w.U(0, 6);
  if (r.U(3) != 0)
    return false;
  w.U(0, 3);
  w.Copy(r, 1 + 16 + 96);
  w.U(r.U(1), 1);
  r.Ue();
  r.Ue();
  r.Ue();
  w.Ue(DPB_SIZE - 1);
  w.Ue(NUM_REORDER);
  w.Ue(0);
  r.U(6);
  w.U(0, 6);
  r.Ue();
  w.Ue(0);
  w.U(0, 1);
  w.U(0, 1);
  w.Trailing();
  if (r.Error())
    return false;
  out.clear();
  AppendEscaped(w.Data(), 2, out);
  return true;
}

// the slice data is copied as is, so only the header is unescaped: the first bytes and the
// whole slice only if the header does not fit them
bool CHevcMultiviewRewriter::ParseSlice(const uint8_t* nal, size_t size, Slice& sh)
{
  const int prevTid0Poc[2] = {m_prevTid0Poc[0], m_prevTid0Poc[1]};
  if (size > SLICE_HEADER_BYTES && ParseSliceHeader(nal, size, SLICE_HEADER_BYTES, sh))
    return true;

  m_prevTid0Poc[0] = prevTid0Poc[0];
  m_prevTid0Poc[1] = prevTid0Poc[1];
  return ParseSliceHeader(nal, size, size, sh);
}

bool CHevcMultiviewRewriter::ParseSliceHeader(const uint8_t* nal,
                                              size_t size,
                                              size_t headerSize,
                                              Slice& sh)
{
  sh.nal.assign(nal, nal + size);
  sh.index.clear();
  sh.rbsp = Unescape(nal, headerSize, &sh.index);
  sh.type = (nal[0] >> 1) & 0x3f;
  sh.layer = ((nal[0] & 1) << 5) | (nal[1] >> 3);
  sh.tid = (nal[1] & 7) - 1;
  if (sh.layer > 1)
    return false;

  BitReader r(sh.rbsp, 16);
  if (!r.U(1))
  {
    m_unsupportedLayout = true;
    return false;
  }
  if (IsIrap(sh.type))
    r.U(1);
  const auto ppsIt = m_pps.find(r.Ue());
  if (ppsIt == m_pps.end())
    return false;
  const auto spsIt = m_sps.find(ppsIt->second.spsId);
  if (spsIt == m_sps.end())
    return false;
  const Pps& pps = ppsIt->second;
  const Sps& sps = spsIt->second;
  sh.pps = &pps;
  sh.sps = &sps;
  r.U(pps.extraBits);
  sh.sliceType = r.Ue();
  sh.afterStype = r.Pos();
  if (pps.outFlag)
    r.U(1);
  sh.beforePoc = r.Pos();

  const int maxLsb = 1 << sps.log2Poc;
  if (IsIdr(sh.type) && sh.layer == 0)
    sh.poc = 0;
  else
  {
    const int lsb = r.U(sps.log2Poc);
    if (IsIdr(sh.type))
      sh.poc = lsb;
    else
    {
      const int prev = m_prevTid0Poc[sh.layer];
      const int prevLsb = prev & (maxLsb - 1);
      int msb = prev - prevLsb;
      if (lsb < prevLsb && prevLsb - lsb >= maxLsb / 2)
        msb += maxLsb;
      else if (lsb > prevLsb && lsb - prevLsb > maxLsb / 2)
        msb -= maxLsb;
      sh.poc = msb + lsb;
    }
  }
  if (sh.tid == 0 && !IsSubLayerNonRef(sh.type))
    m_prevTid0Poc[sh.layer] = sh.poc;

  sh.rps.clear();
  sh.tmvp = false;
  if (!IsIdr(sh.type))
  {
    std::vector<std::vector<std::pair<int, bool>>> sets;
    for (const auto& s : sps.stRps)
    {
      std::vector<std::pair<int, bool>> v;
      for (const auto& e : s)
        v.emplace_back(e.delta, e.used);
      sets.push_back(v);
    }
    std::vector<std::pair<int, bool>> rps;
    if (r.U(1))
    {
      const int nb = static_cast<int>(sets.size());
      const int bits = nb > 1 ? CeilLog2(nb) : 0;
      const int idx = bits ? r.U(bits) : 0;
      if (idx >= nb)
        return false;
      rps = sets[idx];
    }
    else
      rps = ReadStRps(r, static_cast<int>(sets.size()), sets, true);
    for (const auto& e : rps)
      sh.rps.push_back({e.first, e.second});
    if (sps.tmvp)
      sh.tmvp = r.U(1);
  }
  if (sh.layer > 0 && m_sliceIlp && !r.U(1))
    return false;
  sh.afterRps = r.Pos();

  bool sao[2] = {false, false};
  if (sps.sao)
  {
    sao[0] = r.U(1);
    sao[1] = sps.chroma ? r.U(1) : false;
  }
  sh.nref[0] = 0;
  sh.nref[1] = 0;
  if (sh.sliceType == 0 || sh.sliceType == 1)
  {
    sh.nref[0] = pps.nref[0];
    sh.nref[1] = sh.sliceType == 0 ? pps.nref[1] : 0;
    if (r.U(1))
    {
      sh.nref[0] = r.Ue() + 1;
      if (sh.sliceType == 0)
        sh.nref[1] = r.Ue() + 1;
      if (sh.nref[0] > 15 || sh.nref[1] > 15)
        return false;
    }
  }
  sh.afterOverride = r.Pos();

  sh.olm[0].reset();
  sh.olm[1].reset();
  if ((sh.sliceType == 0 || sh.sliceType == 1) && pps.listsMod)
  {
    int npt = sh.layer > 0 ? 1 : 0;
    for (const auto& e : sh.rps)
      npt += e.used;
    if (npt > 1)
    {
      const int bits = CeilLog2(npt);
      for (int li = 0; li < (sh.sliceType == 0 ? 2 : 1); li++)
      {
        ListMod m;
        if (r.U(1))
        {
          std::vector<int> entries;
          for (int i = 0; i < sh.nref[li]; i++)
          {
            const int e = r.U(bits);
            if (e >= npt)
              return false;
            entries.push_back(e);
          }
          m.entries = entries;
        }
        sh.olm[li] = m;
      }
      if (sh.sliceType == 1)
        sh.olm[1] = ListMod{false, {}};
    }
  }
  sh.afterLm = r.Pos();

  if (sh.sliceType == 0 || sh.sliceType == 1)
  {
    if (sh.sliceType == 0)
      r.U(1);
    if (pps.cabacInit)
      r.U(1);
    if (sh.tmvp)
    {
      int colList = 0;
      if (sh.sliceType == 0)
        colList = 1 - r.U(1);
      if (sh.nref[colList] > 1)
        r.Ue();
    }
    if ((pps.wp && sh.sliceType == 1) || (pps.wbp && sh.sliceType == 0))
    {
      r.Ue();
      if (sps.chroma)
        r.Se();
      for (int li = 0; li < (sh.sliceType == 0 ? 2 : 1); li++)
      {
        const uint32_t luma = r.U(sh.nref[li]);
        const uint32_t chroma = sps.chroma ? r.U(sh.nref[li]) : 0;
        for (int i = sh.nref[li] - 1; i >= 0; i--)
        {
          if (luma & (1u << i))
          {
            r.Se();
            r.Se();
          }
          if (chroma & (1u << i))
          {
            for (int j = 0; j < 4; j++)
              r.Se();
          }
        }
      }
    }
    r.Ue();
  }
  r.Se();
  if (pps.chromaQp)
  {
    r.Se();
    r.Se();
  }
  bool dbfDisable = pps.dbfDisable;
  if (pps.dbfCtrl && pps.dbfOverride && r.U(1))
  {
    dbfDisable = r.U(1);
    if (!dbfDisable)
    {
      r.Se();
      r.Se();
    }
  }
  if (pps.lfSlices && (sao[0] || sao[1] || !dbfDisable))
    r.U(1);
  if (pps.wpp)
  {
    const uint32_t entries = r.Ue();
    if (entries > sh.rbsp.size() * 8)
      return false;
    if (entries)
    {
      const int bits = r.Ue() + 1;
      if (bits > 32)
        return false;
      for (uint32_t i = 0; i < entries && !r.Error(); i++)
        r.U(bits);
    }
  }
  if (pps.shExt)
  {
    const uint32_t len = r.Ue();
    if (len > sh.rbsp.size())
      return false;
    for (uint32_t i = 0; i < len; i++)
      r.U(8);
  }
  sh.alignPos = r.Pos();
  if (!r.U(1))
    return false;
  while (r.Pos() & 7)
  {
    if (r.U(1))
      return false;
  }
  if (r.Error() || (r.Pos() >> 3) >= sh.index.size())
    return false;
  sh.dataOff = sh.index[r.Pos() >> 3];
  return true;
}

void CHevcMultiviewRewriter::WriteSlice(const Slice& sh,
                                        int newType,
                                        int newPoc,
                                        bool output,
                                        const std::vector<StEntry>& entries,
                                        std::optional<int> ltPoc,
                                        const std::optional<OutListMod>& listMod,
                                        std::vector<uint8_t>& out) const
{
  BitReader r(sh.rbsp, 16);
  BitWriter w;
  w.U(0, 1);
  w.U(newType, 6);
  w.U(0, 6);
  w.U(sh.tid + 1, 3);
  w.Copy(r, 1);
  if (IsIrap(sh.type))
  {
    const uint32_t v = r.U(1);
    if (IsIrap(newType))
      w.U(v, 1);
  }
  r.Ue();
  w.Ue(0);
  w.Copy(r, sh.afterStype - r.Pos());
  w.U(output, 1);
  r.Seek(sh.afterRps);

  const int maxLsb = 1 << m_newLog2Poc;
  if (!IsIdr(newType))
  {
    w.U(newPoc & (maxLsb - 1), m_newLog2Poc);
    w.U(0, 1);
    if (m_newNumStRps != 0)
      w.U(0, 1);
    std::vector<std::pair<int, bool>> sorted;
    for (const auto& e : entries)
      sorted.emplace_back(e.delta, e.used);
    SortRps(sorted);
    int numNeg = 0;
    for (const auto& e : sorted)
      numNeg += e.first < 0;
    w.Ue(numNeg);
    w.Ue(static_cast<int>(sorted.size()) - numNeg);
    int prev = 0;
    for (const auto& e : sorted)
    {
      if (e.first < 0)
      {
        w.Ue(prev - e.first - 1);
        w.U(e.second, 1);
        prev = e.first;
      }
    }
    prev = 0;
    for (const auto& e : sorted)
    {
      if (e.first > 0)
      {
        w.Ue(e.first - prev - 1);
        w.U(e.second, 1);
        prev = e.first;
      }
    }
    if (!ltPoc)
      w.Ue(0);
    else
    {
      w.Ue(1);
      w.U(*ltPoc & (maxLsb - 1), m_newLog2Poc);
      w.U(1, 1);
      w.U(1, 1);
      const int cycle =
          ((newPoc - (newPoc & (maxLsb - 1))) - (*ltPoc - (*ltPoc & (maxLsb - 1)))) / maxLsb;
      w.Ue(cycle);
    }
    if (sh.sps->tmvp)
      w.U(sh.tmvp, 1);
  }
  w.Copy(r, sh.afterOverride - r.Pos());
  if (listMod)
  {
    for (const auto& lst : listMod->list)
    {
      if (!lst.present)
        continue;
      if (!lst.entries)
        w.U(0, 1);
      else
      {
        w.U(1, 1);
        for (int e : *lst.entries)
          w.U(e, listMod->bits);
      }
    }
  }
  r.Seek(sh.afterLm);
  w.Copy(r, sh.alignPos - r.Pos());
  w.Trailing();

  AppendEscaped(w.Data(), 2, out);
  out.insert(out.end(), sh.nal.begin() + sh.dataOff, sh.nal.end());
}

bool CHevcMultiviewRewriter::RewriteAu(const Slice& l0,
                                       const Slice& l1,
                                       const std::vector<uint8_t>* rpu,
                                       std::vector<uint8_t>& out)
{
  // the right view is decoded with the SPS of the left view
  if (l1.sps->tools != l0.sps->tools ||
      (!l1.sps->format.empty() && l1.sps->format != l0.sps->format))
  {
    m_unsupportedLayout = true;
    return false;
  }

  // each view keeps its own POC distances, which the temporal motion vector prediction
  // scales by: the left view keeps its POC, the right view is shifted by `m_viewPocOffset`
  // and not output
  const int p = l0.poc;
  const int offset = m_viewPocOffset;

  std::vector<StEntry> e0;
  for (const auto& e : l0.rps)
    e0.push_back({e.delta, e.used});
  for (const auto& e : l1.rps)
    e0.push_back({e.delta + offset, false});

  std::vector<StEntry> e1;
  std::set<int> have;
  for (const auto& e : l1.rps)
  {
    e1.push_back({e.delta, e.used});
    have.insert(e.delta);
  }
  // without lookahead the right view keeps everything the left view of this access unit keeps
  for (const auto& e : e0)
  {
    if (e.delta != 0 && !have.count(e.delta - offset))
    {
      e1.push_back({e.delta - offset, false});
      have.insert(e.delta - offset);
    }
  }
  // the short term padding below needs unused entries: add recently decoded pictures, which
  // only count and are in no list
  if (l1.sliceType == 0 || l1.sliceType == 1)
  {
    int nst = 0;
    int spare = 0;
    for (const auto& e : l1.rps)
      nst += e.used;
    for (const auto& e : e1)
      spare += !e.used;
    int need = 0;
    while (IsBadRefCount(nst + need))
      need++;
    std::vector<int> keep;
    for (int poc : m_dpbPocs)
    {
      if (poc != p && poc != p + offset && !have.count(poc - p - offset))
        keep.push_back(poc);
    }
    std::stable_sort(keep.begin(), keep.end(), [p, offset](int a, int b)
                     { return std::abs(a - p - offset) < std::abs(b - p - offset); });
    for (size_t i = 0; i < keep.size() && spare < need; i++, spare++)
    {
      e0.push_back({keep[i] - p, false});
      e1.push_back({keep[i] - p - offset, false});
      have.insert(keep[i] - p - offset);
    }
  }

  std::optional<OutListMod> lm0;
  if (l0.sliceType == 0 || l0.sliceType == 1)
  {
    int npt0 = 0;
    for (const auto& e : e0)
      npt0 += e.used;
    if (npt0 > 1)
    {
      OutListMod m;
      m.bits = CeilLog2(npt0);
      m.list[0] = l0.olm[0] ? *l0.olm[0] : ListMod{};
      m.list[1] = l0.olm[1] ? *l0.olm[1] : ListMod{l0.sliceType == 0, {}};
      lm0 = m;
    }
  }
  WriteSlice(l0, l0.type, p, true, e0, std::nullopt, lm0, out);
  if (rpu)
    AppendNal(*rpu, out);

  const int newType1 = IsIrap(l1.type) ? 1 : l1.type;
  std::optional<OutListMod> lm1;
  bool interLayerShortTerm = false;
  if (l1.sliceType == 0 || l1.sliceType == 1)
  {
    std::vector<Ref> before;
    std::vector<Ref> after;
    for (const auto& e : l1.rps)
    {
      if (e.used)
        (e.delta < 0 ? before : after).push_back({false, e.delta});
    }
    const int nst = static_cast<int>(before.size() + after.size());
    // the decoder counts NumPicTotalCurr without the long term picture: pad the short term
    // count to a value with the same bit width, or leave the list syntax out at a GOP start
    bool shortDpb = false;
    if (IsBadRefCount(nst))
    {
      const std::vector<StEntry> save = e1;
      std::vector<size_t> cand;
      for (size_t i = 0; i < e1.size(); i++)
      {
        if (!e1[i].used)
          cand.push_back(i);
      }
      std::stable_sort(cand.begin(), cand.end(), [&e1](size_t a, size_t b)
                       { return std::abs(e1[a].delta) < std::abs(e1[b].delta); });
      int add = 0;
      size_t next = 0;
      while (IsBadRefCount(nst + add) && next < cand.size())
      {
        e1[cand[next++]].used = true;
        add++;
      }
      if (IsBadRefCount(nst + add))
      {
        e1 = save;
        shortDpb = true;
      }
    }

    std::vector<StEntry> byDesc = e1;
    std::stable_sort(byDesc.begin(), byDesc.end(),
                     [](const StEntry& a, const StEntry& b) { return a.delta > b.delta; });
    std::vector<StEntry> byAsc = e1;
    std::stable_sort(byAsc.begin(), byAsc.end(),
                     [](const StEntry& a, const StEntry& b) { return a.delta < b.delta; });
    std::vector<Ref> pb;
    std::vector<Ref> pa;
    for (const auto& e : byDesc)
    {
      if (e.delta < 0 && e.used)
        pb.push_back({false, e.delta});
    }
    for (const auto& e : byAsc)
    {
      if (e.delta > 0 && e.used)
        pa.push_back({false, e.delta});
    }

    const Ref lt{true, 0};
    std::vector<Ref> want0 = before;
    want0.push_back(lt);
    want0.insert(want0.end(), after.begin(), after.end());
    std::vector<Ref> want1 = after;
    want1.insert(want1.end(), before.begin(), before.end());
    want1.push_back(lt);
    const int onpt = static_cast<int>(before.size() + after.size()) + 1;

    auto buildLists = [&](const std::vector<Ref>& tmp0, const std::vector<Ref>& tmp1,
                          bool ltAsShortTerm, bool& isDefault) -> OutListMod
    {
      OutListMod m;
      const int npt = static_cast<int>(tmp0.size());
      m.bits = CeilLog2(npt);
      isDefault = true;
      for (int li = 0; li < 2; li++)
      {
        if (li == 1 && l1.sliceType != 0)
        {
          m.list[1].present = false;
          continue;
        }
        const std::vector<Ref>& want = li == 0 ? want0 : want1;
        const std::vector<Ref>& tmp = li == 0 ? tmp0 : tmp1;
        const int n = l1.nref[li];
        std::vector<Ref> seq;
        const auto& om = l1.olm[li];
        if (om && om->entries)
        {
          for (int e : *om->entries)
            seq.push_back(want[e]);
        }
        else
        {
          for (int i = 0; i < n; i++)
            seq.push_back(want[i % onpt]);
        }
        if (ltAsShortTerm)
        {
          for (auto& x : seq)
          {
            if (x.lt)
              x = {false, -offset};
          }
        }
        bool same = true;
        for (int i = 0; i < n; i++)
        {
          if (!(seq[i] == tmp[i % npt]))
            same = false;
        }
        if (same)
          continue;
        isDefault = false;
        std::vector<int> entries;
        for (const auto& x : seq)
          entries.push_back(static_cast<int>(std::find(tmp.begin(), tmp.end(), x) - tmp.begin()));
        m.list[li].entries = entries;
      }
      return m;
    };

    std::vector<Ref> tmp0 = pb;
    tmp0.insert(tmp0.end(), pa.begin(), pa.end());
    tmp0.push_back(lt);
    if (tmp0.size() > 1)
    {
      std::vector<Ref> tmp1 = pa;
      tmp1.insert(tmp1.end(), pb.begin(), pb.end());
      tmp1.push_back(lt);
      bool isDefault = true;
      lm1 = buildLists(tmp0, tmp1, false, isDefault);
      if (shortDpb)
      {
        if (isDefault)
          lm1.reset();
        else
        {
          // a needed reordering the decoder does not read: the inter layer picture
          // becomes a short term reference, then the decoder counts correctly
          const Ref il{false, -offset};
          // its delta is below every other one, so it comes last of the pictures before
          std::vector<Ref> st0 = pb;
          st0.push_back(il);
          st0.insert(st0.end(), pa.begin(), pa.end());
          std::vector<Ref> st1 = pa;
          st1.insert(st1.end(), pb.begin(), pb.end());
          st1.push_back(il);
          lm1 = buildLists(st0, st1, true, isDefault);
          interLayerShortTerm = true;
        }
      }
    }
  }

  std::optional<int> ltPoc = p;
  if (interLayerShortTerm)
  {
    e1.push_back({-offset, true});
    ltPoc.reset();
  }
  WriteSlice(l1, newType1, p + offset, false, e1, ltPoc, lm1, out);

  m_dpbPocs.clear();
  m_dpbPocs.insert(p);
  m_dpbPocs.insert(p + offset);
  for (const auto& e : e1)
    m_dpbPocs.insert(p + offset + e.delta);
  return true;
}

bool CHevcMultiviewRewriter::ProcessParameterSet(
    int type, int layer, const uint8_t* nal, size_t size, std::vector<uint8_t>& out)
{
  const std::vector<uint8_t> rbsp = Unescape(nal, size, nullptr);
  if (rbsp.size() < 3)
    return false;
  std::vector<uint8_t> nalOut;
  switch (type)
  {
    case Nal(NalType::VPS):
      if (layer != 0)
        return true;
      if (!RewriteVps(rbsp, nalOut))
        return false;
      m_haveVps = true;
      break;
    case Nal(NalType::SPS):
      if (!ParseSps(rbsp, layer, layer == 0 ? &nalOut : nullptr))
        return false;
      break;
    case Nal(NalType::PPS):
      if (!ParsePps(rbsp, layer, layer == 0 ? &nalOut : nullptr))
        return false;
      break;
    default:
      return true;
  }
  out.insert(out.end(), nalOut.begin(), nalOut.end());
  return true;
}

bool CHevcMultiviewRewriter::Open(const uint8_t* data, size_t size, std::vector<uint8_t>& out)
{
  m_sps.clear();
  m_pps.clear();
  m_pps0Bits.clear();
  m_pps0Ext.clear();
  m_haveVps = false;
  m_haveLayer0Sps = false;
  ResetState();
  out.clear();
  bool ok = true;
  ForEachNal(data, size,
             [&](const uint8_t* nal, size_t len)
             {
               if (!ok || len < 3)
                 return;
               const int type = (nal[0] >> 1) & 0x3f;
               const int layer = ((nal[0] & 1) << 5) | (nal[1] >> 3);
               ok = ProcessParameterSet(type, layer, nal, len, out);
             });
  return ok && m_haveVps && m_haveLayer0Sps && m_pps.count(0);
}

bool CHevcMultiviewRewriter::ProcessAnnexB(const uint8_t* data,
                                           size_t size,
                                           std::vector<uint8_t>& out)
{
  out.clear();
  Slice l0;
  Slice l1;
  bool haveL0 = false;
  bool haveL1 = false;
  std::optional<std::vector<uint8_t>> rpu;
  std::vector<uint8_t> suffix;
  bool ok = true;
  m_lastAuIrap = false;

  ForEachNal(data, size,
             [&](const uint8_t* nal, size_t len)
             {
               if (len < 2)
                 return;
               const int type = (nal[0] >> 1) & 0x3f;
               const int layer = ((nal[0] & 1) << 5) | (nal[1] >> 3);
               if (layer == 0 && IsIrap(type))
                 m_lastAuIrap = true;
               if (!ok)
                 return;
               if (type >= Nal(NalType::VPS) && type <= Nal(NalType::PPS))
               {
                 ok = ProcessParameterSet(type, layer, nal, len, out);
                 return;
               }
               if (type < Nal(NalType::VPS))
               {
                 Slice& sh = layer == 0 ? l0 : l1;
                 bool& have = layer == 0 ? haveL0 : haveL1;
                 if (have)
                   m_unsupportedLayout = true;
                 if (have || !ParseSlice(nal, len, sh))
                 {
                   ok = false;
                   return;
                 }
                 have = true;
                 return;
               }
               if (layer != 0)
                 return;
               const std::vector<uint8_t> copy(nal, nal + len);
               if (type == Nal(NalType::SEI_PREFIX))
                 ParseReferenceDisplays(nal, len);
               if (type == Nal(NalType::UNSPEC62))
                 rpu = copy;
               else if (haveL0)
                 AppendNal(copy, suffix);
               else if (type == Nal(NalType::AUD) || type == Nal(NalType::SEI_PREFIX))
                 AppendNal(copy, out);
               else
                 AppendNal(copy, suffix);
             });

  if (!ok || !haveL0 || !haveL1 || l0.poc != l1.poc)
    return false;
  if (!RewriteAu(l0, l1, rpu ? &*rpu : nullptr, out))
    return false;
  out.insert(out.end(), suffix.begin(), suffix.end());
  return true;
}

void CHevcMultiviewRewriter::ParseHvcC(const uint8_t* data, size_t size)
{
  if (size < 23 || data[0] != 1)
    return;

  size_t pos = 23;
  for (int i = 0; i < data[22] && pos + 3 <= size; i++)
  {
    const int type = data[pos] & 0x3f;
    const int count = (data[pos + 1] << 8) | data[pos + 2];
    pos += 3;
    for (int j = 0; j < count && pos + 2 <= size; j++)
    {
      const size_t len = (data[pos] << 8) | data[pos + 1];
      pos += 2;
      if (pos + len > size)
        return;
      if (type == Nal(NalType::SEI_PREFIX) && len > 2)
        ParseReferenceDisplays(data + pos, len);
      pos += len;
    }
  }
}

void CHevcMultiviewRewriter::ParseReferenceDisplays(const uint8_t* nal, size_t size)
{
  const std::vector<uint8_t> rbsp = Unescape(nal + 2, size - 2, nullptr);
  BitReader r(rbsp, 0);
  const size_t end = r.StopBit();
  while (r.Pos() + 16 <= end)
  {
    uint32_t type = 0;
    uint32_t byte = 0xff;
    while (byte == 0xff)
    {
      byte = r.U(8);
      type += byte;
    }
    uint32_t payloadSize = 0;
    byte = 0xff;
    while (byte == 0xff)
    {
      byte = r.U(8);
      payloadSize += byte;
    }
    const size_t next = r.Pos() + payloadSize * 8;
    if (r.Error() || next > end)
      return;
    if (type == SEI_3D_REFERENCE_DISPLAYS_INFO)
    {
      r.Ue();
      if (r.U(1))
        r.Ue();
      r.Ue();
      const uint32_t leftViewId = r.Ue();
      const uint32_t rightViewId = r.Ue();
      if (!r.Error() && leftViewId != rightViewId &&
          (leftViewId == m_viewId[0] || rightViewId == m_viewId[0]))
        m_baseViewIsLeft = leftViewId == m_viewId[0];
      return;
    }
    r.Seek(next);
  }
}

void CHevcMultiviewRewriter::ResetState()
{
  m_prevTid0Poc[0] = 0;
  m_prevTid0Poc[1] = 0;
  m_dpbPocs.clear();
}
