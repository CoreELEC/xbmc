/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>
#include <string.h>

#include <libavutil/hdr_dynamic_metadata.h>
#include <libavutil/mem.h>

#ifdef HDR_SUBTITLE_LIBDOVI
#include <libdovi/rpu_parser.h>
#endif

/* The worker passes only byte buffers and receives scalar measurements.
 * FFmpeg and libdovi own the layout of all metadata structures. */
int hdr_subtitle_hdr10plus(
    const uint8_t* bytes, size_t size, int rank, double* average, double* peak, double* percentile)
{
  static const uint8_t signature[] = {0xb5, 0, 0x3c, 0, 1, 4};
  if (size <= sizeof(signature) || memcmp(bytes, signature, sizeof(signature)))
    return 0;

  AVDynamicHDRPlus* hdr = av_dynamic_hdr_plus_alloc(NULL);
  if (!hdr)
    return 0;
  const int ok =
      av_dynamic_hdr_plus_from_t35(hdr, bytes + sizeof(signature), size - sizeof(signature)) >= 0 &&
      hdr->num_windows > 0;
  if (ok)
  {
    const AVHDRPlusColorTransformParams* window = &hdr->params[0];
    *average = 10000.0 * av_q2d(window->average_maxrgb);
    *peak = 0;
    for (int i = 0; i < 3; ++i)
    {
      double value = 10000.0 * av_q2d(window->maxscl[i]);
      if (value > *peak)
        *peak = value;
    }
    *percentile = -1;
    for (int i = 0; i < window->num_distribution_maxrgb_percentiles; ++i)
    {
      if (window->distribution_maxrgb[i].percentage == rank)
        *percentile = 10000.0 * av_q2d(window->distribution_maxrgb[i].percentile);
    }
  }
  av_free(hdr);
  return ok;
}

int hdr_subtitle_dovi(
    const uint8_t* bytes, size_t size, int av1, int* average_pq, int* max_pq, int* disable_residual)
{
#ifdef HDR_SUBTITLE_LIBDOVI
  DoviRpuOpaque* rpu = av1 ? dovi_parse_itu_t35_dovi_metadata_obu(bytes, size)
                           : dovi_parse_unspec62_nalu(bytes, size);
  if (!rpu)
    return 0;
  const DoviRpuDataHeader* header = dovi_rpu_get_header(rpu);
  const DoviVdrDmData* dm = header ? dovi_rpu_get_vdr_dm_data(rpu) : NULL;
  const int ok = header != NULL;
  if (header)
    *disable_residual = header->disable_residual_flag;
  if (dm && dm->dm_data.level1)
  {
    *average_pq = dm->dm_data.level1->avg_pq;
    *max_pq = dm->dm_data.level1->max_pq;
  }
  if (dm)
    dovi_rpu_free_vdr_dm_data(dm);
  if (header)
    dovi_rpu_free_header(header);
  dovi_rpu_free(rpu);
  return ok;
#else
  return 0;
#endif
}
