/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Utils/AEAudioFormat.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

/**
 * IAEEncoder interface for on the fly audio compression
 */
class IAEEncoder
{
public:
  /**
   * Constructor
   */
  IAEEncoder() = default;

  /**
   * Destructor
   */
  virtual ~IAEEncoder() = default;

  /**
   * Return true if the supplied format is compatible with the current open encoder.
   * @param format the format to compare
   * @return true if compatible, false if not
   */
  virtual bool IsCompatible(const AEAudioFormat& format) = 0;

  /**
   * Called to setup the encoder to accept data in the specified format
   * @param format the desired audio format, may be changed to suit the encoder
   * @param allow_planar_input allow engine to use with planar formats
   * @return true on success, false on failure
   */
  virtual bool Initialize(AEAudioFormat &format, bool allow_planar_input = false) = 0;

  /**
   * Reset the encoder for new data
   */
  virtual void Reset() = 0;

  /**
   * Returns the bitrate of the encoder
   * @return bit rate in bits per second
   */
  virtual unsigned int GetBitRate() = 0;

  /**
   * Returns the AVCodecID of the encoder
   * @return the ffmpeg codec id
   */
  virtual AVCodecID GetCodecID() = 0;

  /**
   * Return the number of frames needed to encode
   * @return number of frames (frames * channels = samples * bits per sample = bytes)
   */
  virtual unsigned int GetFrames() = 0;

  /**
   * Takes samples and encodes a block into a provided buffer once GetFrames() samples are held
   * @param in the planes of PCM samples in the encoder requested format
   * @param samples number of samples per channel, at most GetFrames()
   * @param out output buffer
   * @param out_size output buffer size
   * @return size of encoded data, 0 if the samples complete no block
   */
  virtual int Encode(uint8_t** in, int samples, uint8_t* out, int out_size) = 0;

  /**
   * Return the number of samples per channel held for the next block
   */
  virtual int GetHeldSamples() = 0;

  /**
   * Get the delay in seconds
   * @param bufferSize how much encoded data the caller has buffered to add to the delay
   * @return the delay in seconds including any un-fetched encoded data
   */
  virtual double GetDelay(unsigned int bufferSize) = 0;
};

