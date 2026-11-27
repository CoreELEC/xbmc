/*
 *  Copyright (C) 2026 Team CoreELEC
 *  This file is part of CoreELEC - https://coreelec.org
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <vector>

// Rewrites a two view MV-HEVC stream into one HEVC layer. The left view keeps its POC,
// the right view follows it with the POC shifted by `GetViewPocOffset` and is not output.
// The Amlogic decoder packs such a pair into one frame packing picture (vh265 config key
// hevc_mv_pair with the offset).
class CHevcMultiviewRewriter
{
public:
  // Parses the Annex-B parameter sets of both layers and returns the rewritten
  // single layer VPS/SPS/PPS. Returns false if the second layer is no view or the
  // stream uses unsupported tools.
  bool Open(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

  // Rewrites one Annex-B access unit with both views. Returns false on an
  // unsupported access unit, which then has no output.
  bool ProcessAnnexB(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

  void ResetState();

  int GetViewPocOffset() const { return m_viewPocOffset; }
  // whether the base view is the left eye, from the 3D reference displays SEI; unset
  // until a stream has sent one
  std::optional<bool> BaseViewIsLeft() const { return m_baseViewIsLeft; }
  // reads the SEI units an hvcC record carries, after `Open`
  void ParseHvcC(const uint8_t* data, size_t size);
  // whether an access unit was rejected for a layout no later unit can change: several
  // slices per view, a base layer PPS id other than 0 or a right view SPS with other tools
  // or format
  bool HasUnsupportedLayout() const { return m_unsupportedLayout; }
  // whether the last access unit holds an IRAP picture of the base view
  bool LastAuIsIrap() const { return m_lastAuIrap; }

private:
  struct StEntry
  {
    int delta;
    bool used;
  };
  using Rps = std::vector<StEntry>;

  struct Sps
  {
    int log2Poc = 4;
    int chroma = 1;
    std::vector<Rps> stRps;
    bool sao = false;
    bool tmvp = false;
    std::vector<int> format;
    std::vector<int> tools;
  };

  struct Pps
  {
    int spsId = 0;
    bool outFlag = false;
    int extraBits = 0;
    bool cabacInit = false;
    int nref[2] = {1, 1};
    bool chromaQp = false;
    bool wp = false;
    bool wbp = false;
    bool wpp = false;
    bool lfSlices = false;
    bool dbfCtrl = false;
    bool dbfOverride = false;
    bool dbfDisable = false;
    bool listsMod = false;
    bool shExt = false;
  };

  struct ListMod
  {
    bool present = true;
    std::optional<std::vector<int>> entries;
  };

  struct Slice
  {
    int type = 0;
    int layer = 0;
    int tid = 0;
    std::vector<uint8_t> nal;
    std::vector<uint8_t> rbsp;
    std::vector<size_t> index;
    const Sps* sps = nullptr;
    const Pps* pps = nullptr;
    int sliceType = 2;
    int poc = 0;
    Rps rps;
    bool tmvp = false;
    int nref[2] = {0, 0};
    std::optional<ListMod> olm[2];
    size_t afterStype = 0;
    size_t beforePoc = 0;
    size_t afterRps = 0;
    size_t afterOverride = 0;
    size_t afterLm = 0;
    size_t alignPos = 0;
    size_t dataOff = 0;
  };

  struct Ref
  {
    bool lt;
    int delta;
    bool operator==(const Ref& o) const { return lt == o.lt && (lt || delta == o.delta); }
  };

  struct OutListMod
  {
    int bits = 0;
    ListMod list[2];
  };

  bool ParseSps(const std::vector<uint8_t>& rbsp, int layer, std::vector<uint8_t>* out);
  bool ParsePps(const std::vector<uint8_t>& rbsp, int layer, std::vector<uint8_t>* out);
  bool ParseSlice(const uint8_t* nal, size_t size, Slice& sh);
  void ParseReferenceDisplays(const uint8_t* nal, size_t size);
  bool ParseSliceHeader(const uint8_t* nal, size_t size, size_t headerSize, Slice& sh);
  bool RewriteVps(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>& out);
  void WriteSlice(const Slice& sh,
                  int newType,
                  int newPoc,
                  bool output,
                  const std::vector<StEntry>& entries,
                  std::optional<int> ltPoc,
                  const std::optional<OutListMod>& listMod,
                  std::vector<uint8_t>& out) const;
  bool RewriteAu(const Slice& l0,
                 const Slice& l1,
                 const std::vector<uint8_t>* rpu,
                 std::vector<uint8_t>& out);
  bool ProcessParameterSet(
      int type, int layer, const uint8_t* nal, size_t size, std::vector<uint8_t>& out);

  std::map<int, Sps> m_sps;
  std::map<int, Pps> m_pps;
  int m_prevTid0Poc[2] = {0, 0};
  std::set<int> m_dpbPocs;
  int m_newLog2Poc = 5;
  int m_newNumStRps = 0;
  int m_viewPocOffset = 0;
  std::vector<uint8_t> m_pps0Bits;
  std::vector<uint8_t> m_pps0Ext;
  bool m_haveVps = false;
  bool m_sliceIlp = false;
  bool m_haveLayer0Sps = false;
  bool m_unsupportedLayout = false;
  bool m_lastAuIrap = false;
  std::array<uint32_t, 2> m_viewId = {0, 1};
  std::optional<bool> m_baseViewIsLeft;
};
