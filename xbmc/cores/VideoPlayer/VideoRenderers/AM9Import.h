// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "AM9GL.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace AM9
{
// Each slot owns a duplicate of the dma-buf until all sampling commands
// submitted before eviction have completed. Never wait in normal playback.
struct Import
{
  using Target=void (*)(GLenum,void*);
  PFNEGLCREATEIMAGEKHRPROC create{};
  PFNEGLDESTROYIMAGEKHRPROC destroy{};
  Target target{};
  bool disabled{},checked{};
  unsigned imported{},copied{},reused{},fallback{};
  bool reuseFailed{};
  int live[3]{-1,-1,-1};
  struct Fence {GLsync sync{};int fd{-1};};
  Fence pending[10];

  void Collect(bool finish)
  {
    for(auto& f:pending)if(f.sync)
    {
      GLenum state=finish?GL_ALREADY_SIGNALED:glClientWaitSync(f.sync,0,0);
      if(state==GL_TIMEOUT_EXPIRED)continue;
      if(state==GL_WAIT_FAILED)glFinish();
      glDeleteSync(f.sync);
      close(f.fd);
      f={};
    }
  }
  void Clear()
  {
    bool wait=false;
    for(int fd:live)wait|=fd>=0;
    for(auto& f:pending)wait|=f.sync!=nullptr;
    if(wait)glFinish();
    Collect(true);
    for(auto& fd:live)if(fd>=0){close(fd);fd=-1;}
    checked=disabled=false;
    imported=copied=reused=fallback=0;
    reuseFailed=false;
  }
  void Retire(int slot)
  {
    Collect(false);
    int fd=live[slot];
    if(fd<0)return;
    live[slot]=-1;
    for(auto& f:pending)if(!f.sync)
    {
      f.sync=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);
      if(f.sync){f.fd=fd;return;}
      break;
    }
    glFinish();
    close(fd);
  }
  bool Bind(int slot,int fd,const int* offsets,const int* pitches,Tex (&planes)[3],bool reuse=false)
  {
    if(fd<0 || disabled)return false;
    const off_t bytes=lseek(fd,0,SEEK_END);
    if(bytes<=0 || lseek(fd,0,SEEK_SET)<0){disabled=true;return false;}
    int64_t end=0;
    for(int p=0;p<3;p++){
      if(planes[p].w<=0 || planes[p].h<=0 || pitches[p]<planes[p].w || offsets[p]<end)
      {disabled=true;return false;}
      end=int64_t(offsets[p])+int64_t(pitches[p])*planes[p].h;
      if(end>bytes){disabled=true;return false;}
    }
    EGLDisplay display=eglGetCurrentDisplay();
    if(!checked)
    {
      checked=true;
      auto* ext=eglQueryString(display,EGL_EXTENSIONS);
      if(ext && std::strstr(ext,"EGL_EXT_image_dma_buf_import")){
        create=reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        destroy=reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        target=reinterpret_cast<Target>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
      }
      if(!ext || !std::strstr(ext,"EGL_EXT_image_dma_buf_import") || !create || !destroy || !target)
      {disabled=true;return false;}
    }
    int keep=fcntl(fd,F_DUPFD_CLOEXEC,0);
    if(keep<0)return false;
    GLuint ids[3]{};
    reuse=reuse && !reuseFailed;
    if(reuse)for(int p=0;p<3;p++)ids[p]=planes[p].id;
    else glGenTextures(3,ids);
    bool ok=true;
    for(int p=0;p<3;p++)
    {
      // DRM_FORMAT_R8. Import each YUV420 plane as normalized red.
      const EGLint attr[]={EGL_WIDTH,planes[p].w,EGL_HEIGHT,planes[p].h,
        EGL_LINUX_DRM_FOURCC_EXT,0x20203852,EGL_DMA_BUF_PLANE0_FD_EXT,keep,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT,offsets[p],EGL_DMA_BUF_PLANE0_PITCH_EXT,pitches[p],
        EGL_IMAGE_PRESERVED_KHR,EGL_TRUE,EGL_NONE};
      auto image=create(display,EGL_NO_CONTEXT,EGL_LINUX_DMA_BUF_EXT,nullptr,attr);
      if(image==EGL_NO_IMAGE_KHR){eglGetError();ok=false;break;}
      glBindTexture(GL_TEXTURE_2D,ids[p]);
      target(GL_TEXTURE_2D,image);
      destroy(display,image);
      glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
      if(glGetError()!=GL_NO_ERROR){ok=false;break;}
    }
    if(!ok)
    {
      // Upload rebuilds all three planes if both attempts fail.
      if(reuse){
        close(keep);
        reuseFailed=true;
        return Bind(slot,fd,offsets,pitches,planes,false);
      }
      glDeleteTextures(3,ids);
      close(keep);
      disabled=true;
      return false;
    }
    if(reuse)++reused;
    else for(int p=0;p<3;p++)
    {
      glDeleteTextures(1,&planes[p].id);
      planes[p].id=ids[p];
    }
    live[slot]=keep;
    ++imported;
    return true;
  }
};
}
