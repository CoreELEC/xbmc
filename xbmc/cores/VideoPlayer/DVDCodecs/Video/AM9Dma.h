// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "cores/VideoPlayer/Buffers/VideoBuffer.h"
#include <linux/dma-buf.h>
#include <cerrno>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace AM9
{
// The exported fd owns a reference independent of /dev/video10. Keep
// that reference through the final GPU fence even on seek or decoder close.
class DmaBuffer final : public CVideoBuffer
{
  size_t bytes;
  uint8_t* addr;
  int pitch,rows;
public:
  const int fd;
  DmaBuffer(int handle,int stride,int height)
    : CVideoBuffer(0),bytes(size_t(stride)*height*3/2),
      addr(static_cast<uint8_t*>(mmap(nullptr,bytes,PROT_READ,MAP_SHARED,handle,0))),
      pitch(stride),rows(height),fd(handle)
  {
    m_pixFormat=AV_PIX_FMT_YUV420P;
  }
  ~DmaBuffer() override
  {
    if(addr!=MAP_FAILED)munmap(addr,bytes);
    close(fd);
  }
  uint8_t* GetMemPtr() override {return addr==MAP_FAILED?nullptr:addr;}
  void GetPlanes(uint8_t* (&p)[YuvImage::MAX_PLANES]) override
  {
    p[0]=addr;p[1]=addr+pitch*rows;p[2]=p[1]+pitch*rows/4;
  }
  void GetStrides(int (&s)[YuvImage::MAX_PLANES]) override
  {
    s[0]=pitch;s[1]=s[2]=pitch/2;
  }
  void Sync(uint64_t flags)
  {
    dma_buf_sync sync{flags|DMA_BUF_SYNC_READ};
    while(ioctl(fd,DMA_BUF_IOCTL_SYNC,&sync)<0 && errno==EINTR){}
  }
  void SyncStart() override {Sync(DMA_BUF_SYNC_START);}
  void SyncEnd() override {Sync(DMA_BUF_SYNC_END);}
};

// CVideoBuffer::Release holds the pool alive through Return(). Storage
// recycling belongs to the kernel, not to Kodi's system-memory pool.
struct DmaLease final : IVideoBufferPool
{
  DmaBuffer buffer;
  DmaLease(int fd,int pitch,int rows):buffer(fd,pitch,rows){}
  CVideoBuffer* Get() override
  {
    if(!buffer.GetMemPtr())return nullptr;
    buffer.Acquire(GetPtr());
    return &buffer;
  }
  void Return(int) override {}
};
}
