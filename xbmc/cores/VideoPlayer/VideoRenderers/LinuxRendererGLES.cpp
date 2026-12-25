/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "LinuxRendererGLES.h"
#include "AM9GLES.h"
#include "../DVDCodecs/Video/AM9Dma.h"
#include "../DVDCodecs/Video/AM9Motion.h"
#include <chrono>

#include "RenderFactory.h"
#include "ServiceBroker.h"
#include "VideoShaders/VideoFilterShaderGLES.h"
#include "VideoShaders/YUV2RGBShaderGLES.h"
#include "VideoShaders/dither.h"
#include "application/Application.h"
#include "cores/IPlayer.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
#include "guilib/Texture.h"
#include "rendering/GLExtensions.h"
#include "rendering/MatrixGL.h"
#include "rendering/gles/RenderSystemGLES.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/MediaSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/GLUtils.h"
#include "utils/HDRUtils.h"
#include "utils/MathUtils.h"
#include "utils/log.h"
#include "windowing/WinSystem.h"

#include <mutex>

using namespace Shaders;
using namespace Shaders::GLES;

CLinuxRendererGLES::CLinuxRendererGLES()
{
  m_format = AV_PIX_FMT_NONE;

  m_fullRange = !CServiceBroker::GetWinSystem()->UseLimitedColor();

  m_renderSystem = dynamic_cast<CRenderSystemGLES*>(CServiceBroker::GetRenderSystem());

  std::tie(m_useDithering, m_ditherDepth) = CServiceBroker::GetWinSystem()->GetDitherSettings();
  if (m_useDithering)
  {
    if (m_renderSystem && !CGLExtensions::IsExtensionSupported(CGLExtensions::EXT_texture_norm16))
    {
      CLog::Log(LOGWARNING,
                "GLES: dithering requested but GL_EXT_texture_norm16 not supported, disabling");
      m_useDithering = false;
    }
    else
    {
#if defined(GL_R16_EXT)
      glGenTextures(1, &m_ditherTex);
      glActiveTexture(GL_TEXTURE3);
      glBindTexture(GL_TEXTURE_2D, m_ditherTex);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_R16_EXT, dither_size, dither_size, 0, GL_RED,
                   GL_UNSIGNED_SHORT, dither_matrix);
      glActiveTexture(GL_TEXTURE0);
      if (m_ditherDepth == 0)
        CLog::Log(LOGDEBUG, "GLES: dithering auto");
      else
        CLog::Log(LOGDEBUG, "GLES: dithering enabled, depth={}", m_ditherDepth);
#else
      // GL_EXT_texture_norm16 not exposed by this GL header (e.g. iOS):
      // no 16-bit single-channel format available for the dither texture.
      CLog::Log(LOGWARNING, "GLES: GL_R16_EXT undefined at build time; dithering disabled");
      m_useDithering = false;
#endif
    }
  }

#if defined(GL_ES_VERSION_3_0)
  int32_t intermediatePrecision = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
      CSettings::SETTING_VIDEOPLAYER_HQSCALERPRECISION);
  if (intermediatePrecision == 16)
  {
    m_intermediateFormat = GL_RGBA16F;
    m_intermediateType = GL_FLOAT;
  }
  else if (intermediatePrecision == 10)
  {
    m_intermediateFormat = GL_RGB10_A2;
    m_intermediateType = GL_UNSIGNED_INT_2_10_10_10_REV;
  }
  CLog::Log(LOGDEBUG, "GLES: HQ scaler precision={}, intermediate format={:#x}",
            intermediatePrecision, static_cast<unsigned>(m_intermediateFormat));
#endif

#if defined (GL_UNPACK_ROW_LENGTH_EXT)
  if (CGLExtensions::IsExtensionSupported(CGLExtensions::EXT_unpack_subimage))
  {
    m_pixelStoreKey = GL_UNPACK_ROW_LENGTH_EXT;
  }
#endif
}

CLinuxRendererGLES::~CLinuxRendererGLES()
{
  UnInit();

  ReleaseShaders();

  if (m_ditherTex)
    glDeleteTextures(1, &m_ditherTex);

  free(m_planeBuffer);
  m_planeBuffer = nullptr;
}

CBaseRenderer* CLinuxRendererGLES::Create(CVideoBuffer *buffer)
{
  return new CLinuxRendererGLES();
}

bool CLinuxRendererGLES::Register()
{
  VIDEOPLAYER::CRendererFactory::RegisterRenderer("default", CLinuxRendererGLES::Create);
  return true;
}

bool CLinuxRendererGLES::ValidateRenderTarget()
{
  if (!m_bValidated)
  {
    // function pointer for texture might change in
    // call to LoadShaders
    glFinish();

    for (int i = 0 ; i < NUM_BUFFERS ; i++)
    {
      DeleteTexture(i);
    }

    // trigger update of video filters
    m_scalingMethodGui = VS_SCALINGMETHOD_MAX;

    // create the yuv textures
    UpdateVideoFilter();
    LoadShaders();

    if (m_renderMethod < 0)
    {
      return false;
    }

    for (int i = 0; i < m_NumYUVBuffers; i++)
    {
      CreateTexture(i);
    }

    m_bValidated = true;

    return true;
  }

  return false;
}

bool CLinuxRendererGLES::Configure(const VideoPicture &picture, float fps, unsigned int orientation)
{
  auto colorimetry = KODI::UTILS::GetColorimetry(picture);
  bool inferred = (picture.color_space == AVCOL_SPC_UNSPECIFIED);
  CLog::Log(LOGDEBUG,
            "LinuxRendererGLES::Configure: fps: {:0.3f}, {}x{}, colorimetry: {}{}, {}bit, {} range",
            fps, picture.iWidth, picture.iHeight, KODI::UTILS::ColorimetryToString(colorimetry),
            inferred ? " (inferred)" : "", picture.colorBits,
            picture.color_range == 1 ? "full" : "limited");
  m_format = picture.videoBuffer->GetFormat();

  // CPU-upload renderer: HWACCEL pix_fmts (e.g. AV_PIX_FMT_DRM_PRIME) have no host planes.
  if (GetShaderFormat() == SHADER_NONE)
  {
    CLog::Log(LOGDEBUG, "LinuxRendererGLES::Configure: refusing unsupported pix_fmt {}",
              m_format == AV_PIX_FMT_NONE ? "none" : av_get_pix_fmt_name(m_format));
    return false;
  }

  m_sourceWidth = picture.iWidth;
  m_sourceHeight = picture.iHeight;
  m_renderOrientation = orientation;

  m_iFlags =
      GetFlagsChromaPosition(picture.chroma_position) | GetFlagsStereoMode(picture.stereoMode);

  m_srcPrimaries = picture.color_primaries;
  m_srcColorBits = picture.colorBits;
  m_srcFullRange = picture.color_range == 1;
  m_toneMap = false;

  // Calculate the input frame aspect ratio.
  CalculateFrameAspectRatio(picture.iDisplayWidth, picture.iDisplayHeight);
  SetViewMode(m_videoSettings.m_ViewMode);
  ManageRenderArea();

  m_bConfigured = true;
  m_scalingMethodGui = VS_SCALINGMETHOD_MAX;
  m_scalingMethod = m_videoSettings.m_ScalingMethod;

  // Ensure that textures are recreated and rendering starts only after the 1st
  // frame is loaded after every call to Configure().
  m_bValidated = false;

  if (!CServiceBroker::GetWinSystem()->SetVideoOutput(&picture))
    CLog::Log(LOGWARNING, "LinuxRendererGLES::Configure: SetVideoOutput failed");

  CServiceBroker::GetWinSystem()->SetColorimetry(&picture);

  m_passthroughHDR = CServiceBroker::GetWinSystem()->SetHDR(&picture);
  CLog::Log(LOGDEBUG, "LinuxRendererGLES::Configure: HDR passthrough: {}",
            m_passthroughHDR ? "on" : "off");

  m_hdrFboActive =
      m_passthroughHDR && CServiceBroker::GetWinSystem()->SetGuiCompositing(picture.color_transfer);
  if (m_passthroughHDR && !m_hdrFboActive)
    CLog::Log(LOGWARNING, "LinuxRendererGLES::Configure: HDR passthrough active but GUI "
                          "compositing not supported by windowing system");

  return true;
}

bool CLinuxRendererGLES::ConfigChanged(const VideoPicture &picture)
{
  if (picture.videoBuffer->GetFormat() != m_format)
  {
    return true;
  }

  return false;
}

int CLinuxRendererGLES::NextYUVTexture()
{
  return (m_iYUVRenderBuffer + 1) % m_NumYUVBuffers;
}

void CLinuxRendererGLES::AddVideoPicture(const VideoPicture &picture, int index)
{
  CPictureBuffer &buf = m_buffers[index];
  if (buf.videoBuffer)
  {
    CLog::LogF(LOGERROR, "unreleased video buffer");
    buf.videoBuffer->Release();
  }
  buf.videoBuffer = picture.videoBuffer;
  buf.am9 = picture.am9;
  buf.videoBuffer->Acquire();
  buf.loaded = false;
  buf.m_srcPrimaries = picture.color_primaries;
  buf.m_srcColSpace = picture.color_space;
  buf.m_srcColTransfer = picture.color_transfer;
  buf.m_srcFullRange = picture.color_range == 1;
  buf.m_srcBits = picture.colorBits;

  buf.hasDisplayMetadata = picture.hasDisplayMetadata;
  buf.displayMetadata = picture.displayMetadata;
  buf.lightMetadata = picture.lightMetadata;
  if (picture.hasLightMetadata && picture.lightMetadata.MaxCLL)
  {
    buf.hasLightMetadata = picture.hasLightMetadata;
  }
}

void CLinuxRendererGLES::ReleaseBuffer(int idx)
{
  CPictureBuffer &buf = m_buffers[idx];
  buf.am9 = {};
  if (buf.videoBuffer)
  {
    buf.videoBuffer->Release();
    buf.videoBuffer = nullptr;
  }
}

void CLinuxRendererGLES::CalculateTextureSourceRects(int source, int num_planes)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  // calculate the source rectangle
  for(int field = 0; field < 3; field++)
  {
    for(int plane = 0; plane < num_planes; plane++)
    {
      CYuvPlane& p = buf.fields[field][plane];

      p.rect = m_sourceRect;
      p.width  = im->width;
      p.height = im->height;

      if(field != FIELD_FULL)
      {
        // correct for field offsets and chroma offsets
        float offset_y = 0.5;
        if(plane != 0)
        {
          offset_y += 0.5f;
        }

        if(field == FIELD_BOT)
        {
          offset_y *= -1;
        }

        p.rect.y1 += offset_y;
        p.rect.y2 += offset_y;

        // half the height if this is a field
        p.height  *= 0.5f;
        p.rect.y1 *= 0.5f;
        p.rect.y2 *= 0.5f;
      }

      if(plane != 0)
      {
        p.width   /= 1 << im->cshift_x;
        p.height  /= 1 << im->cshift_y;

        p.rect.x1 /= 1 << im->cshift_x;
        p.rect.x2 /= 1 << im->cshift_x;
        p.rect.y1 /= 1 << im->cshift_y;
        p.rect.y2 /= 1 << im->cshift_y;
      }

      // protect against division by zero
      if (p.texheight == 0 || p.texwidth == 0 ||
          p.pixpertex_x == 0 || p.pixpertex_y == 0)
      {
        continue;
      }

      p.height  /= p.pixpertex_y;
      p.rect.y1 /= p.pixpertex_y;
      p.rect.y2 /= p.pixpertex_y;
      p.width   /= p.pixpertex_x;
      p.rect.x1 /= p.pixpertex_x;
      p.rect.x2 /= p.pixpertex_x;

      if (m_textureTarget == GL_TEXTURE_2D)
      {
        p.height  /= p.texheight;
        p.rect.y1 /= p.texheight;
        p.rect.y2 /= p.texheight;
        p.width   /= p.texwidth;
        p.rect.x1 /= p.texwidth;
        p.rect.x2 /= p.texwidth;
      }
    }
  }
}

void CLinuxRendererGLES::LoadPlane(CYuvPlane& plane, int type,
                                   unsigned width, unsigned height,
                                   int stride, int bpp, void* data)
{
  const GLvoid *pixelData = data;
  int bps = bpp * KODI::UTILS::GL::glFormatElementByteCount(type);

  glBindTexture(m_textureTarget, plane.id);

  bool pixelStoreChanged = false;
  if (stride != static_cast<int>(width * bps))
  {
    if (m_pixelStoreKey > 0)
    {
      pixelStoreChanged = true;
      glPixelStorei(m_pixelStoreKey, stride / bps);
    }
    else
    {
      size_t planeSize = width * height * bps;
      if (m_planeBufferSize < planeSize)
      {
        m_planeBuffer = static_cast<unsigned char*>(realloc(m_planeBuffer, planeSize));
        m_planeBufferSize = planeSize;
      }

      unsigned char *src(static_cast<unsigned char*>(data)),
                    *dst(m_planeBuffer);

      for (unsigned int y = 0; y < height; ++y, src += stride, dst += width * bps)
        memcpy(dst, src, width * bps);

      pixelData = m_planeBuffer;
    }
  }
  GLenum datatype = (bpp == 2) ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
  glTexSubImage2D(m_textureTarget, 0, 0, 0, width, height, type, datatype, pixelData);

  if (m_pixelStoreKey > 0 && pixelStoreChanged)
    glPixelStorei(m_pixelStoreKey, 0);

  // check if we need to load any border pixels
  if (height < plane.texheight)
  {
    glTexSubImage2D(m_textureTarget, 0, 0, height, width, 1, type, datatype,
                    static_cast<const unsigned char*>(pixelData) + stride * (height - 1));
  }

  if (width  < plane.texwidth)
  {
    glTexSubImage2D(m_textureTarget, 0, width, 0, 1, height, type, datatype,
                    static_cast<const unsigned char*>(pixelData) + bps * (width - 1));
  }

  glBindTexture(m_textureTarget, 0);
}

bool CLinuxRendererGLES::Flush(bool saveBuffers)
{
  glFinish();

  // When asked to save buffers, leave the currently held textures/picture
  // references alone so the renderer can keep presenting the last frame.
  if (!saveBuffers)
  {
    if (m_am9) m_am9->Clear();
    m_am9Fallback = false;
    for (int i = 0; i < m_NumYUVBuffers; i++)
    {
      DeleteTexture(i);
    }

    m_iYUVRenderBuffer = 0;

    // Only invalidate the render target when we actually tore the buffers
    // down above.
    m_bValidated = false;
  }

  glFinish();
  m_fbo.fbo.Cleanup();

  return saveBuffers;
}

void CLinuxRendererGLES::Update()
{
  if (!m_bConfigured)
  {
    return;
  }

  ManageRenderArea();
  ValidateRenderTarget();
}

void CLinuxRendererGLES::ClearBackBuffer()
{
  //set the entire backbuffer to black
  //if we do a two pass render, we have to draw a quad. else we might occlude OSD elements.
  if (CServiceBroker::GetWinSystem()->GetGfxContext().GetRenderOrder() ==
      RENDER_ORDER_ALL_BACK_TO_FRONT)
  {
    CServiceBroker::GetWinSystem()->GetGfxContext().Clear(0xff000000);
  }
  else
  {
    ClearBackBufferQuad();
  }
}

void CLinuxRendererGLES::ClearBackBufferQuad()
{
  CRect windowRect(0, 0, CServiceBroker::GetWinSystem()->GetGfxContext().GetWidth(),
                   CServiceBroker::GetWinSystem()->GetGfxContext().GetHeight());
  struct Svertex
  {
    float x, y;
  };

  std::vector<Svertex> vertices{
      {windowRect.x1, windowRect.y2 * 2},
      {windowRect.x1, windowRect.y1},
      {windowRect.x2 * 2, windowRect.y1},
  };

  glDisable(GL_BLEND);

  m_renderSystem->EnableGUIShader(ShaderMethodGLES::SM_DEFAULT);
  GLint posLoc = m_renderSystem->GUIShaderGetPos();
  GLint uniCol = m_renderSystem->GUIShaderGetUniCol();
  GLint depthLoc = m_renderSystem->GUIShaderGetDepth();

  glUniform4f(uniCol, 0.0f, 0.0f, 0.0f, 1.0f);
  glUniform1f(depthLoc, -1);

  GLuint vertexVBO;
  glGenBuffers(1, &vertexVBO);
  glBindBuffer(GL_ARRAY_BUFFER, vertexVBO);
  glBufferData(GL_ARRAY_BUFFER, sizeof(Svertex) * vertices.size(), vertices.data(), GL_STATIC_DRAW);

  glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, sizeof(Svertex), 0);
  glEnableVertexAttribArray(posLoc);

  glDrawArrays(GL_TRIANGLES, 0, vertices.size());

  glDisableVertexAttribArray(posLoc);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glDeleteBuffers(1, &vertexVBO);

  m_renderSystem->DisableGUIShader();
}

void CLinuxRendererGLES::DrawBlackBars()
{
  CRect windowRect(0, 0, CServiceBroker::GetWinSystem()->GetGfxContext().GetWidth(),
                   CServiceBroker::GetWinSystem()->GetGfxContext().GetHeight());

  auto quads = windowRect.SubtractRect(m_destRect);

  struct Svertex
  {
    float x, y;
  };

  std::vector<Svertex> vertices(6 * quads.size());

  GLubyte count = 0;
  for (const auto& quad : quads)
  {
    vertices[count + 1].x = quad.x1;
    vertices[count + 1].y = quad.y1;

    vertices[count + 0].x = vertices[count + 5].x = quad.x1;
    vertices[count + 0].y = vertices[count + 5].y = quad.y2;

    vertices[count + 2].x = vertices[count + 3].x = quad.x2;
    vertices[count + 2].y = vertices[count + 3].y = quad.y1;

    vertices[count + 4].x = quad.x2;
    vertices[count + 4].y = quad.y2;

    count += 6;
  }

  glDisable(GL_BLEND);

  CRenderSystemGLES* renderSystem =
      dynamic_cast<CRenderSystemGLES*>(CServiceBroker::GetRenderSystem());
  if (!renderSystem)
    return;

  renderSystem->EnableGUIShader(ShaderMethodGLES::SM_DEFAULT);
  GLint posLoc = renderSystem->GUIShaderGetPos();
  GLint uniCol = renderSystem->GUIShaderGetUniCol();
  GLint depthLoc = m_renderSystem->GUIShaderGetDepth();

  glUniform4f(uniCol, 0.0f, 0.0f, 0.0f, 1.0f);
  glUniform1f(depthLoc, -1);

  GLuint vertexVBO;
  glGenBuffers(1, &vertexVBO);
  glBindBuffer(GL_ARRAY_BUFFER, vertexVBO);
  glBufferData(GL_ARRAY_BUFFER, sizeof(Svertex) * vertices.size(), vertices.data(), GL_STATIC_DRAW);

  glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, sizeof(Svertex), 0);
  glEnableVertexAttribArray(posLoc);

  glDrawArrays(GL_TRIANGLES, 0, vertices.size());

  glDisableVertexAttribArray(posLoc);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glDeleteBuffers(1, &vertexVBO);

  renderSystem->DisableGUIShader();
}

void CLinuxRendererGLES::RenderUpdate(int index, int index2, bool clear, unsigned int flags, unsigned int alpha)
{
  m_iYUVRenderBuffer = index;

  if (!m_bConfigured)
  {
    return;
  }

  if (const bool fullRange = !CServiceBroker::GetWinSystem()->UseLimitedColor();
      fullRange != m_fullRange)
  {
    m_fullRange = fullRange;
    m_reloadShaders = true;
  }

  // if its first pass, just init textures and return
  if (ValidateRenderTarget())
  {
    if (clear) //if clear is set, we're expected to overwrite all backbuffer pixels, even if we have nothing to render
      ClearBackBuffer();

    return;
  }

  if (!IsGuiLayer())
  {
    RenderUpdateVideo(clear, flags, alpha);
    return;
  }

  CPictureBuffer& buf = m_buffers[index];

  if (!buf.fields[FIELD_FULL][0].id)
  {
    return;
  }

  ManageRenderArea();

  if (clear)
  {
    if (alpha == 255)
      DrawBlackBars();
    else
    {
      ClearBackBuffer();
    }
  }

  if (alpha < 255)
  {
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (m_pYUVProgShader)
    {
      m_pYUVProgShader->SetAlpha(alpha / 255.0f);
    }

    if (m_pYUVBobShader)
    {
      m_pYUVBobShader->SetAlpha(alpha / 255.0f);
    }
  }
  else
  {
    glDisable(GL_BLEND);
    if (m_pYUVProgShader)
    {
      m_pYUVProgShader->SetAlpha(1.0f);
    }

    if (m_pYUVBobShader)
    {
      m_pYUVBobShader->SetAlpha(1.0f);
    }
  }

  if (!Render(flags, index) && clear)
    ClearBackBuffer();

  VerifyGLState();
  glEnable(GL_BLEND);
}

void CLinuxRendererGLES::RenderUpdateVideo(bool clear, unsigned int flags, unsigned int alpha)
{
  if (!m_bConfigured)
    return;

  if (const bool fullRange = !CServiceBroker::GetWinSystem()->UseLimitedColor();
      fullRange != m_fullRange)
  {
    m_fullRange = fullRange;
    m_reloadShaders = true;
  }

  if (IsGuiLayer())
    return;

  int index = m_iYUVRenderBuffer;
  CPictureBuffer& buf = m_buffers[index];

  if (!buf.fields[FIELD_FULL][0].id)
    return;

  ManageRenderArea();

  if (clear)
  {
    if (alpha == 255)
      DrawBlackBars();
    else
      ClearBackBuffer();
  }

  if (alpha < 255)
  {
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (m_pYUVProgShader)
      m_pYUVProgShader->SetAlpha(alpha / 255.0f);
    if (m_pYUVBobShader)
      m_pYUVBobShader->SetAlpha(alpha / 255.0f);
  }
  else
  {
    glDisable(GL_BLEND);
    if (m_pYUVProgShader)
      m_pYUVProgShader->SetAlpha(1.0f);
    if (m_pYUVBobShader)
      m_pYUVBobShader->SetAlpha(1.0f);
  }

  if (!Render(flags, index) && clear)
    ClearBackBuffer();

  VerifyGLState();
  glEnable(GL_BLEND);
}

void CLinuxRendererGLES::UpdateVideoFilter()
{
  CRect srcRect;
  CRect dstRect;
  CRect viewRect;
  GetVideoRect(srcRect, dstRect, viewRect);

  // TODO: ValidateRenderTarget runs before the display resolution is established
  // (the WHITELIST/resolution ADJUST happens ~500ms after the first RenderUpdate).
  // This causes UpdateVideoFilter to be called with a 0x0 viewport. The proper fix
  // is in CRenderManager to defer rendering until the resolution is ready.
  if (viewRect.Height() == 0 || viewRect.Width() == 0)
    return;

  // TODO: GL also checks nonLinStretchChanged and cmsChanged in the early exit
  // and the reload check below. Add when non-linear stretch and CMS are ported to GLES.
  if (m_scalingMethodGui == m_videoSettings.m_ScalingMethod &&
      viewRect.Height() == m_lastViewRect.Height() && viewRect.Width() == m_lastViewRect.Width() &&
      srcRect.Height() == m_lastSourceRect.Height() && srcRect.Width() == m_lastSourceRect.Width())
  {
    return;
  }

  // Viewport-only change doesn't need shader reload -- only method changes do
  if (m_scalingMethod != m_videoSettings.m_ScalingMethod)
    m_reloadShaders = true;

  const ESCALINGMETHOD previousMethod = m_scalingMethod;
  m_scalingMethodGui = m_videoSettings.m_ScalingMethod;
  m_scalingMethod = m_scalingMethodGui;
  m_lastViewRect = viewRect;
  m_lastSourceRect = srcRect;

  if(!Supports(m_scalingMethod))
  {
    CLog::Log(LOGWARNING,
              "CLinuxRendererGLES::UpdateVideoFilter - chosen scaling method {}, is not supported "
              "by renderer",
              m_scalingMethod);
    m_scalingMethod = VS_SCALINGMETHOD_LINEAR;
  }

  if (m_pVideoFilterShader)
  {
    delete m_pVideoFilterShader;
    m_pVideoFilterShader = nullptr;
  }

  m_fbo.fbo.Cleanup();

  VerifyGLState();

  if (m_scalingMethod == VS_SCALINGMETHOD_AUTO)
  {
    bool scaleSD = m_sourceHeight < 720 && m_sourceWidth < 1280;
    bool scaleUp =
        (int)m_sourceHeight < m_viewRect.Height() && (int)m_sourceWidth < m_viewRect.Width();
    bool scaleFps =
        m_fps <
        CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoAutoScaleMaxFps +
            0.01f;

    if (Supports(VS_SCALINGMETHOD_LANCZOS3_FAST) && scaleSD && scaleUp && scaleFps)
      m_scalingMethod = VS_SCALINGMETHOD_LANCZOS3_FAST;
    else
      m_scalingMethod = VS_SCALINGMETHOD_LINEAR;
  }

  if (m_scalingMethod != previousMethod)
    m_reloadShaders = true;

  switch (m_scalingMethod)
  {
  case VS_SCALINGMETHOD_NEAREST:
  case VS_SCALINGMETHOD_LINEAR:
  {
    // TODO: GL creates DefaultFilterShader here (or StretchFilterShader for
    // non-linear stretch). Add when non-linear stretch is ported to GLES.
    SetTextureFilter(m_scalingMethod == VS_SCALINGMETHOD_NEAREST ? GL_NEAREST : GL_LINEAR);
    m_renderQuality = RQ_SINGLEPASS;
    return;
  }
  case VS_SCALINGMETHOD_LANCZOS3_FAST:
  case VS_SCALINGMETHOD_SPLINE36_FAST:
  {
    // On GLES 3.1+, FAST scalers use a single-pass combined YUV+convolution shader
    // (YUV2RGBFilterShader with textureGather). On lower versions, fall through to
    // multi-pass FBO path. Matches GL 4.0+ single-pass / GL <4.0 multi-pass pattern.
    // On GLES, VAAPI maps to SHADER_NV12_RRG (GL maps it to SHADER_NV12).
    // Only patterns the filter shader implements may pass: >8-bit planar
    // (XBMC_YV12_HI) has no sampling block there and takes the multipass path.
    EShaderFormat fmt = GetShaderFormat();
    if (fmt == SHADER_NV12 || fmt == SHADER_NV12_RRG || fmt == SHADER_YV12)
    {
      uint32_t major, minor;
      m_renderSystem->GetRenderVersion(major, minor);
      if (major >= 3 && minor >= 1)
      {
        SetTextureFilter(GL_LINEAR);
        m_renderQuality = RQ_SINGLEPASS;
        return;
      }
    }

    [[fallthrough]];
  }

  case VS_SCALINGMETHOD_LANCZOS2:
  case VS_SCALINGMETHOD_SPLINE36:
  case VS_SCALINGMETHOD_LANCZOS3:
  case VS_SCALINGMETHOD_CUBIC_B_SPLINE:
  case VS_SCALINGMETHOD_CUBIC_MITCHELL:
  case VS_SCALINGMETHOD_CUBIC_CATMULL:
  case VS_SCALINGMETHOD_CUBIC_0_075:
  case VS_SCALINGMETHOD_CUBIC_0_1:
  {
    if (m_renderMethod & RENDER_GLSL)
    {
      if (!m_fbo.fbo.Initialize())
      {
        CLog::Log(LOGERROR, "GLES: Error initializing FBO");
        break;
      }

      // m_intermediateFormat and m_intermediateType are set in the constructor from
      // hqscalerprecision setting. Try requested format first, fall back to GL_RGBA
      // if unsupported (e.g. GLES 2.0 context where GL_RGB10_A2 / GL_RGBA16F are
      // not available).
      if (!m_fbo.fbo.CreateAndBindToTexture(GL_TEXTURE_2D, m_sourceWidth, m_sourceHeight,
                                            m_intermediateFormat, m_intermediateType, GL_NEAREST))
      {
        if (m_intermediateFormat != GL_RGBA)
        {
          m_intermediateFormat = GL_RGBA;
          m_intermediateType = GL_UNSIGNED_BYTE;
          if (!m_fbo.fbo.CreateAndBindToTexture(GL_TEXTURE_2D, m_sourceWidth, m_sourceHeight,
                                                GL_RGBA))
          {
            CLog::Log(LOGERROR, "GLES: Error creating texture and binding to FBO");
            break;
          }
        }
        else
        {
          CLog::Log(LOGERROR, "GLES: Error creating texture and binding to FBO");
          break;
        }
      }
    }

    // TODO: GL also passes m_nonLinStretch, m_intermediateGammaCorrection.
    // Add when non-linear stretch and gamma correction are ported to GLES.
    m_pVideoFilterShader = new ConvolutionFilterShader(m_scalingMethod, m_useDithering);
    if (!m_pVideoFilterShader->CompileAndLink())
    {
      CLog::Log(LOGERROR, "GLES: Error compiling and linking video filter shader");
      break;
    }

    if (m_useDithering && m_ditherTex)
    {
      bool ditherActive = true;
      unsigned int effectiveDitherDepth = m_ditherDepth;
      if (m_ditherDepth == 0)
      {
        GLint redBits = 0;
        glGetIntegerv(GL_RED_BITS, &redBits);
        // Use framebuffer depth on HDR displays; assume 8-bit on SDR displays
        // since the CRTC or display will truncate to 8-bit regardless of BO depth.
        if (CServiceBroker::GetWinSystem()->IsHDRDisplay())
          effectiveDitherDepth = (redBits > 0) ? redBits : 8;
        else
          effectiveDitherDepth = 8;

        float scaleFactor = ScalingAboveThreshold();
        bool downscaling = scaleFactor > 0.0f && scaleFactor < 1.0f;
        ditherActive = (m_srcFullRange != m_fullRange) || m_srcColorBits > effectiveDitherDepth ||
                       m_toneMap || downscaling;
      }
      static_cast<ConvolutionFilterShader*>(m_pVideoFilterShader)
          ->SetDitherUniforms(ditherActive, m_ditherTex, effectiveDitherDepth, dither_size);
    }

    CLog::Log(LOGINFO, "GLES: FBO intermediate format {:#x}",
              static_cast<unsigned>(m_intermediateFormat));
    CLog::Log(LOGINFO, "GLES: Selecting multi pass rendering");
    SetTextureFilter(GL_LINEAR);
    m_renderQuality = RQ_MULTIPASS;
      return;
  }
  case VS_SCALINGMETHOD_BICUBIC_SOFTWARE:
  case VS_SCALINGMETHOD_LANCZOS_SOFTWARE:
  case VS_SCALINGMETHOD_SINC_SOFTWARE:
  case VS_SCALINGMETHOD_SINC8:
  {
    CLog::Log(LOGERROR, "GLES: TODO: This scaler has not yet been implemented");
    break;
  }
  default:
    break;
  }

  CLog::Log(LOGERROR, "GLES: Falling back to bilinear due to failure to init scaler");
  if (m_pVideoFilterShader)
  {
    delete m_pVideoFilterShader;
    m_pVideoFilterShader = nullptr;
  }

  m_fbo.fbo.Cleanup();

  m_pVideoFilterShader = new DefaultFilterShader();
  if (!m_pVideoFilterShader->CompileAndLink())
  {
    CLog::Log(LOGERROR, "CLinuxRendererGLES::UpdateVideoFilter: Error compiling and linking "
                        "default video filter shader");
  }

  SetTextureFilter(GL_LINEAR);
  m_renderQuality = RQ_SINGLEPASS;
}

void CLinuxRendererGLES::LoadShaders(int field)
{
  m_reloadShaders = false;

  if (!LoadShadersHook())
  {
    int requestedMethod = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_RENDERMETHOD);
    CLog::Log(LOGDEBUG, "GLES: Requested render method: {}", requestedMethod);

    ReleaseShaders();

    switch(requestedMethod)
    {
      case RENDER_METHOD_AUTO:
      case RENDER_METHOD_GLSL:
      {
        // Try GLSL shaders if supported and user requested auto or GLSL.
        if (glCreateProgram())
        {
          // Auto dithering (depth=0): decide per-video whether dithering is beneficial.
          // Shaders are always compiled with XBMC_DITHER when the setting is on.
          // The m_ditherEnabled uniform controls whether the shader applies dithering.
          bool ditherActive = true;
          unsigned int effectiveDitherDepth = m_ditherDepth;

          if (m_ditherDepth == 0 && m_ditherTex)
          {
            GLint redBits = 0;
            glGetIntegerv(GL_RED_BITS, &redBits);
            if (CServiceBroker::GetWinSystem()->IsHDRDisplay())
              effectiveDitherDepth = (redBits > 0) ? redBits : 8;
            else
              effectiveDitherDepth = 8;

            float scaleFactor = ScalingAboveThreshold();
            bool downscaling = scaleFactor > 0.0f && scaleFactor < 1.0f;
            ditherActive = (m_srcFullRange != m_fullRange) ||
                           m_srcColorBits > effectiveDitherDepth || m_toneMap || downscaling;

            CLog::Log(LOGDEBUG,
                      "GLES: auto dither {} (depth={}, source={}bit, "
                      "rangeMismatch={}, toneMap={}, downscaling={})",
                      ditherActive ? "on" : "off", effectiveDitherDepth, m_srcColorBits,
                      m_srcFullRange != m_fullRange, m_toneMap, downscaling);
          }

          EShaderFormat shaderFormat = GetShaderFormat();
          m_toneMapMethod = m_videoSettings.m_ToneMapMethod;

          // Try single-pass filter shader for FAST scalers on GLES 3.1+
          if (m_renderQuality == RQ_SINGLEPASS &&
              (m_scalingMethod == VS_SCALINGMETHOD_LANCZOS3_FAST ||
               m_scalingMethod == VS_SCALINGMETHOD_SPLINE36_FAST))
          {
            m_pYUVProgShader = new YUV2RGBFilterShader(
                shaderFormat, m_passthroughHDR ? m_srcPrimaries : AVColorPrimaries::AVCOL_PRI_BT709,
                m_srcPrimaries, m_toneMap, m_toneMapMethod, m_scalingMethod, m_useDithering);
            // TODO: GL gates this on !m_cmsOn. Add when CMS is ported to GLES.
            m_pYUVProgShader->SetConvertFullColorRange(m_fullRange);

            CLog::Log(LOGINFO, "GLES: Selecting YUV 2 RGB shader with filter");

            if (m_pYUVProgShader->CompileAndLink())
            {
              if (m_useDithering && m_ditherTex)
                m_pYUVProgShader->SetDitherUniforms(ditherActive, m_ditherTex, effectiveDitherDepth,
                                                    dither_size);
              m_renderMethod = RENDER_GLSL;
              UpdateVideoFilter();
              break;
            }
            else
            {
              CLog::Log(LOGERROR, "GLES: Error enabling YUV2RGB GLSL shader");
              delete m_pYUVProgShader;
              m_pYUVProgShader = nullptr;
            }
          }

          // Fall back to regular progressive shader
          m_pYUVProgShader = new YUV2RGBProgressiveShader(
              shaderFormat, m_passthroughHDR ? m_srcPrimaries : AVColorPrimaries::AVCOL_PRI_BT709,
              m_srcPrimaries, m_toneMap, m_toneMapMethod, m_useDithering);
          m_pYUVProgShader->SetConvertFullColorRange(m_fullRange);

          CLog::Log(LOGINFO, "GLES: Selecting YUV 2 RGB shader");

          m_pYUVBobShader = new YUV2RGBBobShader(
              shaderFormat, m_passthroughHDR ? m_srcPrimaries : AVColorPrimaries::AVCOL_PRI_BT709,
              m_srcPrimaries, m_toneMap, m_toneMapMethod, m_useDithering);
          m_pYUVBobShader->SetConvertFullColorRange(m_fullRange);

          if ((m_pYUVProgShader && m_pYUVProgShader->CompileAndLink())
              && (m_pYUVBobShader && m_pYUVBobShader->CompileAndLink()))
          {
            if (m_useDithering && m_ditherTex)
            {
              m_pYUVProgShader->SetDitherUniforms(ditherActive, m_ditherTex, effectiveDitherDepth,
                                                  dither_size);
              m_pYUVBobShader->SetDitherUniforms(ditherActive, m_ditherTex, effectiveDitherDepth,
                                                 dither_size);
            }
            m_renderMethod = RENDER_GLSL;
            UpdateVideoFilter();
            break;
          }
          else
          {
            ReleaseShaders();
            CLog::Log(LOGERROR, "GLES: Error enabling YUV2RGB GLSL shader");
            m_renderMethod = -1;
            break;
          }
        }

        break;
      }
      default:
      {
        m_renderMethod = -1 ;
        CLog::Log(LOGERROR, "GLES: render method not supported");
      }
    }
  }
}

void CLinuxRendererGLES::ReleaseShaders()
{
  if (m_pYUVProgShader)
  {
    delete m_pYUVProgShader;
    m_pYUVProgShader = nullptr;
  }

  if (m_pYUVBobShader)
  {
    delete m_pYUVBobShader;
    m_pYUVBobShader = nullptr;
  }
}

void CLinuxRendererGLES::UnInit()
{
  CLog::Log(LOGDEBUG, "LinuxRendererGLES: Cleaning up GLES resources");
  std::unique_lock lock(CServiceBroker::GetWinSystem()->GetGfxContext());

  glFinish();
  if (m_am9) m_am9->Clear();
  m_am9.reset();
  m_am9Fallback = false;

  // YUV textures
  for (int i = 0; i < NUM_BUFFERS; ++i)
  {
    DeleteTexture(i);
  }

  if (m_bConfigured)
  {
    m_hdrFboActive = false;
    CServiceBroker::GetWinSystem()->SetGuiCompositing(false);
    CServiceBroker::GetWinSystem()->SetHDR(nullptr);
    m_passthroughHDR = false;
    CServiceBroker::GetWinSystem()->SetColorimetry(nullptr);
    CServiceBroker::GetWinSystem()->SetVideoOutput(nullptr);
  }

  // cleanup framebuffer object if it was in use
  m_fbo.fbo.Cleanup();
  m_bValidated = false;
  m_bConfigured = false;
}

bool CLinuxRendererGLES::CreateTexture(int index)
{
  if (m_format == AV_PIX_FMT_NV12)
    return CreateNV12Texture(index);
  else if (m_format == AV_PIX_FMT_YUYV422 || m_format == AV_PIX_FMT_UYVY422)
    return CreatePackedYUVTexture(index);
  else
    return CreatePlanarYUVTexture(index);
}

void CLinuxRendererGLES::DeleteTexture(int index)
{
  ReleaseBuffer(index);

  if (m_format == AV_PIX_FMT_NV12)
    DeleteNV12Texture(index);
  else if (m_format == AV_PIX_FMT_YUYV422 || m_format == AV_PIX_FMT_UYVY422)
    DeletePackedYUVTexture(index);
  else
    DeletePlanarYUVTexture(index);
}

bool CLinuxRendererGLES::UploadTexture(int index)
{
  if (!m_buffers[index].videoBuffer)
  {
    return false;
  }

  bool ret{true};

  if (!m_buffers[index].loaded)
  {
    YuvImage& dst = m_buffers[index].image;
    m_buffers[index].videoBuffer->GetPlanes(dst.plane);
    m_buffers[index].videoBuffer->GetStrides(dst.stride);

    if (m_format == AV_PIX_FMT_NV12)
    {
      ret = UploadNV12Texture(index);
    }
    else if (m_format == AV_PIX_FMT_YUYV422 || m_format == AV_PIX_FMT_UYVY422)
    {
      ret = UploadPackedYUVTexture(index);
    }
    else
    {
      // default to planar YUV texture handlers
      ret = UploadPlanarYUVTexture(index);
    }

    if (ret)
    {
      m_buffers[index].loaded = true;
    }
  }

  // recalculate on every render, not just on upload: ManageRenderArea() moves
  // m_sourceRect between the two eyes of a stereoscopic source
  if (ret)
  {
    CalculateTextureSourceRects(index, 3);
  }

  return ret;
}

bool CLinuxRendererGLES::Render(unsigned int flags, int index)
{
  // obtain current field, if interlaced
  if( flags & RENDER_FLAG_TOP)
  {
    m_currentField = FIELD_TOP;
  }
  else if (flags & RENDER_FLAG_BOT)
  {
    m_currentField = FIELD_BOT;
  }
  else
  {
    m_currentField = FIELD_FULL;
  }

  // call texture load function
  auto& slot = m_buffers[index];
  struct TextureRestore
  {
    CYuvPlane* planes;
    GLuint previous[3]{};
    bool active{};
    ~TextureRestore()
    {
      if (active)
        for (int p=0; p<3; ++p) planes[p].id=previous[p];
    }
  } restore{slot.fields[FIELD_FULL]};
  const auto& meta = slot.am9;
  const bool clocked=meta.pacedMVC && m_am9ClockIndex==index && m_am9ClockTick!=0;
  const float rawPhase=clocked?m_am9ClockPhase:meta.phase;
  const float phase=meta.cut?rawPhase:AM9::FilmPhase(rawPhase,meta.filmSteps);
  const bool endpoint=(clocked && rawPhase>=.999f) ||
                      (meta.filmSteps && !meta.cut && phase>=.999f);
  const float synthesis=(endpoint || meta.cut)?0.f:phase;
  const uint64_t drawId=clocked?m_am9ClockTick:meta.outputId;
  if (meta.future && slot.videoBuffer && m_currentField == FIELD_FULL && m_format == AV_PIX_FMT_YUV420P)
  {
    if (!m_am9) m_am9 = std::make_unique<AM9::GPU>();
    if (m_am9->streamId!=meta.streamId)
    {
      m_am9->Clear();
      m_am9->adaptive=true;
      m_am9->warpScale=0;
      m_am9->slowWindows=0;
      m_am9->lean=true;
      m_am9->projectionOnly=true;
      m_am9->stereoRefine=meta.views==2 && !clocked && m_am9->lean &&
                           access("/storage/.config/am9-no-stereo-refine",F_OK)!=0;
      m_am9->temporal=access("/storage/.config/am9-hd-temporal",F_OK)==0;
      m_am9->skipImport=access("/storage/.config/am9-dmabuf-no-egl",F_OK)==0;
      m_am9->neuralMode=0;
      m_am9->net.allowCompute=true;
      m_am9->refinement=-1;
      m_am9->streamId=meta.streamId;
      m_am9->ceiling=meta.quality;
      m_am9->start=0;
      m_am9->lastId=0;
      m_am9Fallback=false;
    }
    m_am9->precompute=!endpoint && !meta.cut && !meta.useAdla;
    if(meta.cut)m_am9->historyEnd[0]=m_am9->historyEnd[1]=0;
    // Exact results are published independently for each presentation time.
    m_am9->adlaData=nullptr;
    m_am9->adlaExact=meta.adla && meta.adla->exact;
    const int aw=meta.adla?meta.adla->width:128;
    m_am9->adlaWidth=aw;
    if(!endpoint && (aw==128 || aw==192 || aw==256) && !m_am9Fallback && meta.useAdla && meta.adla && meta.adla->ready.load(std::memory_order_acquire) &&
       meta.adla->data.size()==size_t(meta.views)*aw*aw*2)
    {
      const bool aligned=meta.adla->aligned.load(std::memory_order_acquire);
      m_am9->adlaData=aligned?meta.adla->vectors.data():meta.adla->data.data();
      m_am9->gridW=aligned?meta.adla->gridW:0;
      m_am9->gridH=aligned?meta.adla->gridH:0;
      m_am9->pan=meta.adla->pan;
    }
    auto frame = [](CVideoBuffer* buffer, uint64_t id)
    {
      AM9::GPU::Frame f;
      uint8_t* planes[YuvImage::MAX_PLANES]{};
      int strides[YuvImage::MAX_PLANES]{};
      buffer->GetPlanes(planes);
      buffer->GetStrides(strides);
      f.serial=id;
      f.buffer=buffer;
      f.sync=[](void* ptr,bool start)
      {
        auto* b=static_cast<CVideoBuffer*>(ptr);
        if(start)b->SyncStart();else b->SyncEnd();
      };
      if(auto* dma=dynamic_cast<AM9::DmaBuffer*>(buffer))
      {
        f.fd=dma->fd;
        for(int p=1;p<3;p++)f.offset[p]=static_cast<int>(planes[p]-planes[0]);
      }
      std::copy_n(planes,3,f.plane);
      std::copy_n(strides,3,f.stride);
      return f;
    };
    GLuint ids[3]{};
    auto render = [&](int quality)
    {
      // Both eye passes sample the same packed YUV output with different UVs.
      const auto view=meta.views==2 ? CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView()
                                    : RenderStereoView::OFF;
      const bool reuse=view==RenderStereoView::RIGHT && drawId &&
                       m_am9->leftOutput==drawId;
      m_am9->leftOutput=0;
      if (reuse)
      {
        std::copy_n(m_am9->packedIds,3,ids);
        ++m_am9->eyeReuse;
        m_am9->adlaData=nullptr;
        return true;
      }
      // At the end of an interval, present B unchanged. Never extrapolate
      // an expired field or cross a scene cut while waiting for the next pair.
      const auto first=endpoint?frame(meta.future.get(),meta.futureId):frame(slot.videoBuffer,meta.currentId);
      // Only consecutive native endpoints may bypass Render. No retained
      // decoder buffers. Clear() invalidates the cache with the textures.
      const bool nativeFilm=meta.filmSteps && !meta.cut && synthesis==0.f &&
                            !(clocked && m_am9ClockHeld);
      const bool repeat=nativeFilm && first.serial && m_am9->filmSource==first.serial &&
                        m_am9->Resident(first.serial) && m_am9->level==quality;
      bool ok=true;
      if(repeat)
        std::copy_n(m_am9->filmIds,3,ids);
      else
        ok=m_am9->Render(first,frame(meta.future.get(),meta.futureId),
                         slot.image.width,slot.image.height,meta.views,quality,synthesis,
                         "/usr/share/kodi/am9/flownet.bin",ids);
      m_am9->filmSource=ok && nativeFilm?first.serial:0;
      if(m_am9->filmSource)std::copy_n(ids,3,m_am9->filmIds);
      m_am9->adlaData=nullptr;
      if (ok && view==RenderStereoView::LEFT)
      {
        std::copy_n(ids,3,m_am9->packedIds);
        m_am9->leftOutput=drawId;
      }
      if (m_am9->prior && !m_am9->reportedPrior)
      {
        CLog::Log(LOGWARNING,"AM9 GLES pre-existing GL error {} before MEMC",m_am9->prior);
        m_am9->reportedPrior=true;
      }
      // A skipped tick with a redrawn one is jitter, without it a missed refresh.
      if(ok && drawId==m_am9->lastId)++m_am9->redrawn;
      if (ok && drawId!=m_am9->lastId)
      {
        auto& g=*m_am9;
        if(meta.useAdla && synthesis>.025f)
        {
          if(g.useExternal)++g.used;else ++g.missed;
          if(g.useExternal && g.fieldAligned)++g.refined;
          if(!g.reportedAdla && g.useExternal)
          {
            g.reportedAdla=true;
            CLog::Log(LOGINFO,"AM9 RIFE ADLA first field rendered views={} width={} exact={} trajectory={} visibility=v4",meta.views,aw,g.externalExact,g.fieldAligned?"aligned-v2":g.stereoRefine && aw==192 && !g.externalExact?"stereo-v1":g.lean?"compact-v4":g.externalExact?"anchored-v2":aw==256?"guided-hd":"midpoint");
          }
        }
        const bool discontinuity=drawId<g.lastId || drawId-g.lastId>30;
        g.lastId=drawId;
        const double now=std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (!g.start || discontinuity || now-g.last>0.5)
        {
          g.start=now;
          g.windowId=drawId;
          g.filmRepeats=0;
          g.total=g.count=g.late=g.held=g.redrawn=0;
          g.used=g.missed=g.refined=0;
          g.maxGap=0;
          CLog::Log(LOGINFO,"AM9 GLES ready level={} views={} {}x{} adaptive={} fine={}",quality,
                    meta.views,slot.image.width,slot.image.height,g.adaptive,g.Depth());
          if (quality==4)
            CLog::Log(LOGINFO,"AM9 RIFE {}x{} exact={} compute={} {}",
                      g.net.W,g.net.H,g.precise,g.net.compute.id!=0,g.net.compute.reason);
        }
        else
        {
          const double gap=(now-g.last)*1000.0;
          g.maxGap=std::max(g.maxGap,gap);
          if (gap>25.0) ++g.late;
          ++g.total;
          if(repeat)++g.filmRepeats;
          if (synthesis>0.025f) ++g.count;
          if (clocked && m_am9ClockHeld) ++g.held;
          if (now-g.start>=5.0 ||
              (quality==4 && g.adaptive && now-g.start>=2.0 &&
               g.total<(now-g.start)*double(meta.targetFps)*.40 &&
               drawId-g.windowId>g.total*1.5))
          {
            const double seconds=now-g.start;
            const double display=CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS();
            const auto produced=drawId-g.windowId;
            CLog::Log(LOGINFO,"AM9 GLES level={} submitted/s={:.2f} interpolated/s={:.2f} gaps>25ms={} maxGap={:.1f}ms generated/s={:.2f} skipped={} display={:.3f}",
                      quality,g.total/seconds,g.count/seconds,g.late,g.maxGap,
                      double(produced)/seconds,produced>g.total?produced-g.total:0,display);
            if(meta.filmSteps)
              CLog::Log(LOGINFO,"AM9 GLES 2x-repeat cached/s={:.2f} display={:.3f}",
                        g.filmRepeats/seconds,display);
            g.filmRepeats=0;
            if(clocked)
              CLog::Log(LOGINFO,"AM9 GLES MVC display-clock held={} redrawn={} raster={}x{} pair={}",
                        g.held,g.redrawn,g.WarpExtent(g.width,2*g.views),g.WarpExtent(g.height,2),meta.outputId);
            if(meta.useAdla)
            {
              CLog::Log(LOGINFO,"AM9 RIFE ADLA interpolated={} aligned={} fallbackFast={} historyPairs={} eyeReuse={}",g.used,g.refined,g.missed,g.historyPairs,g.eyeReuse);
              if(g.dma.imported || g.dma.copied)
                CLog::Log(LOGINFO,"AM9 GLES DMA-BUF imported={} uploaded={} noSlot={} disabled={} reused={} retry={}",
                          g.dma.imported,g.dma.copied,g.dma.fallback,g.dma.disabled || g.skipImport,g.dma.reused,g.dma.reuseFailed);
              auto& t=g.times.samples;
              CLog::Log(LOGINFO,"AM9 GLES profile upload/motion/warp CPUms={:.2f}/{:.2f}/{:.2f} GPUms={:.2f}/{:.2f}/{:.2f} samples={}/{}/{} timer={} compact={} projection={}",
                        t[0].CPU(),t[1].CPU(),t[2].CPU(),t[0].GPUms(),t[1].GPUms(),t[2].GPUms(),
                        t[0].valid,t[1].valid,t[2].valid,g.times.supported,g.lean,g.projectionOnly);
              for(auto& sample:t)sample.Reset();
              if(g.stereoRefine && g.used>g.missed*4 && g.total/seconds<.95*meta.targetFps)
              {
                g.stereoRefine=false;
                CLog::Log(LOGINFO,"AM9 GLES stereo refinement disabled for cadence");
              }
              if(g.lean && !g.projectionOnly && g.used>g.missed*4 &&
                 AM9::GPU::NextLevel(2,meta.targetFps,display,seconds,produced,g.total)==1)
              {
                g.projectionOnly=true;
                CLog::Log(LOGINFO,"AM9 GLES reducing refinement, retaining ADLA trajectories");
              }
              g.used=g.missed=g.refined=0;
            }
            // Keep the source/NPU quality unchanged. Reduce only the stereo
            // warp raster when sustained skips prove the output is overloaded.
            if(meta.views==2 && seconds>=5.0 && display>=meta.targetFps*.97 &&
               g.total/seconds<.90*meta.targetFps && produced>g.total*1.10)
            {
              if(++g.slowWindows>=2 && g.ReduceStereoWarp())
              {
                g.slowWindows=0;
                CLog::Log(LOGWARNING,"AM9 GLES stereo warp {}x{} source={}x{}",
                          g.WarpExtent(g.width,2*g.views),g.WarpExtent(g.height,2),g.width,g.height);
              }
            }
            else g.slowWindows=0;
            const int nextLevel=AM9::GPU::NextLevel(quality,meta.targetFps,display,seconds,produced,g.total);
            const bool overload=nextLevel<quality && g.adaptive;
            if (overload && !(quality==4 && nextLevel==1) && g.Reduce())
            {
              CLog::Log(LOGWARNING,"AM9 GLES reduced work level={} fine={} RIFE mode={}",
                        quality,g.Depth(),g.neuralMode);
            }
            else if (overload)
            {
              g.refinement=0;
              g.ceiling=nextLevel;
              CLog::Log(LOGWARNING,"AM9 GLES cadence fallback {} -> {} requested={}",quality,nextLevel,meta.quality);
            }
            g.windowId=drawId;
            g.start=now;
            g.total=g.count=g.late=g.held=g.redrawn=0;
            g.maxGap=0;
          }
        }
        g.last=now;
      }
      return ok;
    };
    if (!m_am9->failed)
    {
      const int effective=(m_am9Fallback || meta.useAdla || (clocked && meta.quality==4))
                          ? 1 : std::min(meta.quality,m_am9->ceiling);
      restore.active=render(effective);
      if (!restore.active && effective==4 && m_am9->net.compute.id)
      {
        CLog::Log(LOGWARNING,"AM9 RIFE compute failed, retrying fragment path: {}",m_am9->error);
        m_am9->Clear();
        m_am9->net.allowCompute=false;
        restore.active=render(effective);
      }
      if (!restore.active && (effective==4 || (meta.useAdla && !m_am9Fallback)))
      {
        CLog::Log(LOGWARNING,"AM9 RIFE unavailable, using Fast GLES: {}",m_am9->error);
        m_am9Fallback=true;
        m_am9->Clear();
        restore.active=render(1);
      }
      if (!restore.active)
      {
        CLog::Log(LOGERROR,"AM9 GLES failed, repeating source frames: {}",m_am9->error);
        m_am9->failed=true;
      }
    }
    if (restore.active)
    {
      CalculateTextureSourceRects(index,3);
      for (int p=0; p<3; ++p)
      {
        restore.previous[p]=restore.planes[p].id;
        restore.planes[p].id=ids[p];
      }
    }
  }
  if (!restore.active && !UploadTexture(index))
  {
    return false;
  }

  if (RenderHook(index))
  {
    ;
  }
  else if (m_renderMethod & RENDER_GLSL)
  {
    UpdateVideoFilter();
    // Arrange eyes directly at display resolution, avoiding a half-height FBO.
    switch(meta.views==2 ? RQ_SINGLEPASS : m_renderQuality)
    {
    case RQ_LOW:
    case RQ_SINGLEPASS:
    {
      RenderSinglePass(index, m_currentField);
      VerifyGLState();
      break;
    }
    case RQ_MULTIPASS:
    {
      RenderToFBO(index, m_currentField);
      RenderFromFBO();
      VerifyGLState();
      break;
    }
    default:
      break;
    }
  }
  else
  {
    return false;
  }

  AfterRenderHook(index);
  return true;
}

void CLinuxRendererGLES::RenderSinglePass(int index, int field)
{
  CPictureBuffer &buf = m_buffers[index];
  CYuvPlane (&planes)[YuvImage::MAX_PLANES] = m_buffers[index].fields[field];

  CheckVideoParameters(index);

  if (m_reloadShaders)
  {
    m_reloadShaders = false;
    LoadShaders(field);
  }

  // Y
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(m_textureTarget, planes[0].id);

  // U
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(m_textureTarget, planes[1].id);

  // V
  glActiveTexture(GL_TEXTURE2);
  glBindTexture(m_textureTarget, planes[2].id);

  glActiveTexture(GL_TEXTURE0);
  VerifyGLState();

  Shaders::GLES::BaseYUV2RGBGLSLShader* pYUVShader;
  if (field != FIELD_FULL && m_pYUVBobShader)
  {
    pYUVShader = m_pYUVBobShader;
  }
  else
  {
    pYUVShader = m_pYUVProgShader;
  }

  pYUVShader->SetBlack(m_videoSettings.m_Brightness * 0.01f - 0.5f);
  pYUVShader->SetContrast(m_videoSettings.m_Contrast * 0.02f);
  pYUVShader->SetWidth(planes[0].texwidth);
  pYUVShader->SetHeight(planes[0].texheight);
  pYUVShader->SetColParams(buf.m_srcColSpace, buf.m_srcBits, !buf.m_srcFullRange, buf.m_srcTextureBits);
  pYUVShader->SetDisplayMetadata(buf.hasDisplayMetadata, buf.displayMetadata,
                                 buf.hasLightMetadata, buf.lightMetadata);
  pYUVShader->SetToneMapParam(m_videoSettings.m_ToneMapParam);

  if (field == FIELD_TOP)
  {
    pYUVShader->SetField(1);
  }
  else if(field == FIELD_BOT)
  {
    pYUVShader->SetField(0);
  }

  pYUVShader->SetMatrices(glMatrixProject.Get(), glMatrixModview.Get());
  pYUVShader->Enable();

  GLubyte idx[4] = {0, 1, 3, 2}; // determines order of triangle strip
  GLfloat m_vert[4][3];
  GLfloat m_tex[3][4][2];

  GLint vertLoc = pYUVShader->GetVertexLoc();
  GLint Yloc = pYUVShader->GetYcoordLoc();
  GLint Uloc = pYUVShader->GetUcoordLoc();
  GLint Vloc = pYUVShader->GetVcoordLoc();

  glVertexAttribPointer(vertLoc, 3, GL_FLOAT, 0, 0, m_vert);
  glVertexAttribPointer(Yloc, 2, GL_FLOAT, 0, 0, m_tex[0]);
  glVertexAttribPointer(Uloc, 2, GL_FLOAT, 0, 0, m_tex[1]);
  glVertexAttribPointer(Vloc, 2, GL_FLOAT, 0, 0, m_tex[2]);

  glEnableVertexAttribArray(vertLoc);
  glEnableVertexAttribArray(Yloc);
  glEnableVertexAttribArray(Uloc);
  glEnableVertexAttribArray(Vloc);

  // Setup vertex position values
  for(int i = 0; i < 4; i++)
  {
    m_vert[i][0] = m_rotatedDestCoords[i].x;
    m_vert[i][1] = m_rotatedDestCoords[i].y;
    m_vert[i][2] = 0.0f;// set z to 0
  }

  // Setup texture coordinates
  for (int i = 0; i < 3; i++)
  {
    m_tex[i][0][0] = m_tex[i][3][0] = planes[i].rect.x1;
    m_tex[i][0][1] = m_tex[i][1][1] = planes[i].rect.y1;
    m_tex[i][1][0] = m_tex[i][2][0] = planes[i].rect.x2;
    m_tex[i][2][1] = m_tex[i][3][1] = planes[i].rect.y2;
  }

  const auto view=CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView();
  if (buf.am9.views==2 && view!=RenderStereoView::OFF)
  {
    // Kodi has already set the output viewport for this eye. The texture is always SBS.
    const bool right=(view==RenderStereoView::RIGHT)!=buf.am9.swapEyes;
    for (int i=0;i<3;++i)
    {
      const auto& rect=planes[i].rect;
      const float split=(rect.x1+rect.x2)*0.5f;
      m_tex[i][0][0]=m_tex[i][3][0]=right?split:rect.x1;
      m_tex[i][1][0]=m_tex[i][2][0]=right?rect.x2:split;
    }
    glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);
  }
  else if (buf.am9.topBottom || buf.am9.swapEyes)
  {
    // All AM9 textures (including unwarped frames) contain horizontal views.
    const int axis=buf.am9.topBottom ? 1 : 0;
    const float start=m_vert[0][axis], end=m_vert[2][axis], mid=(start+end)*0.5f;
    for (int eye=0;eye<2;++eye)
    {
      for (int i=0;i<4;++i)
      {
        const bool far=axis ? i>=2 : (i==1 || i==2);
        m_vert[i][axis]=far ? (eye?end:mid) : (eye?mid:start);
      }
      for (int i=0;i<3;++i)
      {
        const auto& rect=planes[i].rect;
        const float split=(rect.x1+rect.x2)*0.5f;
        const bool right=(eye!=0)!=buf.am9.swapEyes;
        m_tex[i][0][0]=m_tex[i][3][0]=right?split:rect.x1;
        m_tex[i][1][0]=m_tex[i][2][0]=right?rect.x2:split;
      }
      glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);
    }
  }
  else
    glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);

  VerifyGLState();

  pYUVShader->Disable();
  VerifyGLState();

  glDisableVertexAttribArray(vertLoc);
  glDisableVertexAttribArray(Yloc);
  glDisableVertexAttribArray(Uloc);
  glDisableVertexAttribArray(Vloc);

  VerifyGLState();
}

void CLinuxRendererGLES::RenderToFBO(int index, int field)
{
  CPictureBuffer &buf = m_buffers[index];
  CYuvPlane (&planes)[YuvImage::MAX_PLANES] = m_buffers[index].fields[field];

  CheckVideoParameters(index);

  if (m_reloadShaders)
  {
    m_reloadShaders = false;
    LoadShaders(m_currentField);
  }

  //! @todo Believed dead: every FBO invalidation clears m_bValidated, and
  //! ValidateRenderTarget resets the filter cache so UpdateVideoFilter
  //! recreates the FBO before any multipass render. Kept as a failsafe
  //! against unenumerated invalidation paths.
  if (!m_fbo.fbo.IsValid())
  {
    CLog::Log(LOGWARNING, "GLES: multipass FBO invalid at render time, recreating");

    if (!m_fbo.fbo.Initialize())
    {
      CLog::Log(LOGERROR, "GLES: Error initializing FBO");
      return;
    }

    // Recreate with the format/type UpdateVideoFilter settled on, so the
    // intermediate FBO keeps the bit depth configured by hqscalerprecision.
    if (!m_fbo.fbo.CreateAndBindToTexture(GL_TEXTURE_2D, m_sourceWidth, m_sourceHeight,
                                          m_intermediateFormat, m_intermediateType, GL_NEAREST))
    {
      CLog::Log(LOGERROR, "GLES: Error creating texture and binding to FBO");
      return;
    }
  }

  // Y
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(m_textureTarget, planes[0].id);
  VerifyGLState();

  // U
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(m_textureTarget, planes[1].id);
  VerifyGLState();

  // V
  glActiveTexture(GL_TEXTURE2);
  glBindTexture(m_textureTarget, planes[2].id);
  VerifyGLState();

  glActiveTexture(GL_TEXTURE0);
  VerifyGLState();

  Shaders::GLES::BaseYUV2RGBGLSLShader* pYUVShader = m_pYUVProgShader;
  // make sure the yuv shader is loaded and ready to go
  if (!pYUVShader || (!pYUVShader->OK()))
  {
    CLog::Log(LOGERROR, "GLES: YUV shader not active, cannot do multipass render");
    return;
  }

  m_fbo.fbo.BeginRender();
  VerifyGLState();

  pYUVShader->SetBlack(m_videoSettings.m_Brightness * 0.01f - 0.5f);
  pYUVShader->SetContrast(m_videoSettings.m_Contrast * 0.02f);
  pYUVShader->SetWidth(planes[0].texwidth);
  pYUVShader->SetHeight(planes[0].texheight);
  pYUVShader->SetColParams(buf.m_srcColSpace, buf.m_srcBits, !buf.m_srcFullRange, buf.m_srcTextureBits);
  pYUVShader->SetDisplayMetadata(buf.hasDisplayMetadata, buf.displayMetadata,
                                 buf.hasLightMetadata, buf.lightMetadata);
  pYUVShader->SetToneMapParam(m_videoSettings.m_ToneMapParam);

  if (field == FIELD_TOP)
  {
    pYUVShader->SetField(1);
  }
  else if(field == FIELD_BOT)
  {
    pYUVShader->SetField(0);
  }

  VerifyGLState();

  glMatrixModview.Push();
  glMatrixModview->LoadIdentity();
  glMatrixModview.Load();

  glMatrixProject.Push();
  glMatrixProject->LoadIdentity();
  glMatrixProject->Ortho2D(0, m_sourceWidth, 0, m_sourceHeight);
  glMatrixProject.Load();

  pYUVShader->SetMatrices(glMatrixProject.Get(), glMatrixModview.Get());

  CRect viewport;
  m_renderSystem->GetViewPort(viewport);
  glViewport(0, 0, m_sourceWidth, m_sourceHeight);
  glScissor(0, 0, m_sourceWidth, m_sourceHeight);

  if (!pYUVShader->Enable())
  {
    CLog::Log(LOGERROR, "GLES: Error enabling YUV shader");
  }

  m_fbo.width  = planes[0].rect.x2 - planes[0].rect.x1;
  m_fbo.height = planes[0].rect.y2 - planes[0].rect.y1;

  if (m_textureTarget == GL_TEXTURE_2D)
  {
    m_fbo.width  *= planes[0].texwidth;
    m_fbo.height *= planes[0].texheight;
  }

  m_fbo.width  *= planes[0].pixpertex_x;
  m_fbo.height *= planes[0].pixpertex_y;

  // 1st Pass to video frame size
  GLubyte idx[4] = {0, 1, 3, 2}; // determines order of triangle strip
  GLfloat vert[4][3];
  GLfloat tex[3][4][2];

  GLint vertLoc = pYUVShader->GetVertexLoc();
  GLint Yloc = pYUVShader->GetYcoordLoc();
  GLint Uloc = pYUVShader->GetUcoordLoc();
  GLint Vloc = pYUVShader->GetVcoordLoc();

  glVertexAttribPointer(vertLoc, 3, GL_FLOAT, 0, 0, vert);
  glVertexAttribPointer(Yloc, 2, GL_FLOAT, 0, 0, tex[0]);
  glVertexAttribPointer(Uloc, 2, GL_FLOAT, 0, 0, tex[1]);
  glVertexAttribPointer(Vloc, 2, GL_FLOAT, 0, 0, tex[2]);

  glEnableVertexAttribArray(vertLoc);
  glEnableVertexAttribArray(Yloc);
  glEnableVertexAttribArray(Uloc);
  glEnableVertexAttribArray(Vloc);

  // Setup vertex position values
  // Set vertex coordinates
  vert[0][0] = vert[3][0] = 0.0f;
  vert[0][1] = vert[1][1] = 0.0f;
  vert[1][0] = vert[2][0] = m_fbo.width;
  vert[2][1] = vert[3][1] = m_fbo.height;
  vert[0][2] = vert[1][2] = vert[2][2] = vert[3][2] = 0.0f;

  // Setup texture coordinates
  for (int i = 0; i < 3; i++)
  {
    tex[i][0][0] = tex[i][3][0] = planes[i].rect.x1;
    tex[i][0][1] = tex[i][1][1] = planes[i].rect.y1;
    tex[i][1][0] = tex[i][2][0] = planes[i].rect.x2;
    tex[i][2][1] = tex[i][3][1] = planes[i].rect.y2;
  }

  glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);

  VerifyGLState();

  pYUVShader->Disable();

  glMatrixModview.PopLoad();
  glMatrixProject.PopLoad();

  VerifyGLState();

  glDisableVertexAttribArray(vertLoc);
  glDisableVertexAttribArray(Yloc);
  glDisableVertexAttribArray(Uloc);
  glDisableVertexAttribArray(Vloc);

  m_renderSystem->SetViewPort(viewport);

  m_fbo.fbo.EndRender();

  VerifyGLState();
}

void CLinuxRendererGLES::RenderFromFBO()
{
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, m_fbo.fbo.Texture());
  VerifyGLState();

  // Use regular normalized texture coordinates

  // 2nd Pass to screen size with optional video filter

  if (m_pVideoFilterShader)
  {
    GLint filter;
    if (!m_pVideoFilterShader->GetTextureFilter(filter))
    {
      filter = m_scalingMethod == VS_SCALINGMETHOD_NEAREST ? GL_NEAREST : GL_LINEAR;
    }

    m_fbo.fbo.SetFiltering(GL_TEXTURE_2D, filter);
    m_pVideoFilterShader->SetSourceTexture(0);
    m_pVideoFilterShader->SetWidth(m_sourceWidth);
    m_pVideoFilterShader->SetHeight(m_sourceHeight);
    m_pVideoFilterShader->SetAlpha(1.0f);
    m_pVideoFilterShader->SetMatrices(glMatrixProject.Get(), glMatrixModview.Get());
    m_pVideoFilterShader->Enable();
  }
  else
  {
    GLint filter = m_scalingMethod == VS_SCALINGMETHOD_NEAREST ? GL_NEAREST : GL_LINEAR;
    m_fbo.fbo.SetFiltering(GL_TEXTURE_2D, filter);
  }

  VerifyGLState();

  float imgwidth = m_fbo.width / m_sourceWidth;
  float imgheight = m_fbo.height / m_sourceHeight;

  GLubyte idx[4] = {0, 1, 3, 2}; // determines order of triangle strip
  GLfloat vert[4][3];
  GLfloat tex[4][2];

  GLint vertLoc = m_pVideoFilterShader->GetVertexLoc();
  GLint loc = m_pVideoFilterShader->GetcoordLoc();

  glVertexAttribPointer(vertLoc, 3, GL_FLOAT, 0, 0, vert);
  glVertexAttribPointer(loc, 2, GL_FLOAT, 0, 0, tex);

  glEnableVertexAttribArray(vertLoc);
  glEnableVertexAttribArray(loc);

  // Setup vertex position values
  for(int i = 0; i < 4; i++)
  {
    vert[i][0] = m_rotatedDestCoords[i].x;
    vert[i][1] = m_rotatedDestCoords[i].y;
    vert[i][2] = 0.0f; // set z to 0
  }

  // Setup texture coordinates
  tex[0][0] = tex[3][0] = 0.0f;
  tex[0][1] = tex[1][1] = 0.0f;
  tex[1][0] = tex[2][0] = imgwidth;
  tex[2][1] = tex[3][1] = imgheight;

  glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);

  glDisableVertexAttribArray(loc);
  glDisableVertexAttribArray(vertLoc);

  VerifyGLState();

  if (m_pVideoFilterShader)
  {
    m_pVideoFilterShader->Disable();
  }

  VerifyGLState();

  glBindTexture(GL_TEXTURE_2D, 0);
  VerifyGLState();
}

//********************************************************************************************************/
// YUV texture creation, deletion, copying + clearing
//********************************************************************************************************/
bool CLinuxRendererGLES::UploadPlanarYUVTexture(int source)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  VerifyGLState();

  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

  if (im->bpp == 2)
  {
    // >8-bit: three separate GL_R16_EXT planes
    LoadPlane(buf.fields[FIELD_FULL][0], GL_RED, im->width, im->height, im->stride[0], im->bpp,
              im->plane[0]);

    LoadPlane(buf.fields[FIELD_FULL][1], GL_RED, im->width >> im->cshift_x,
              im->height >> im->cshift_y, im->stride[1], im->bpp, im->plane[1]);

    LoadPlane(buf.fields[FIELD_FULL][2], GL_RED, im->width >> im->cshift_x,
              im->height >> im->cshift_y, im->stride[2], im->bpp, im->plane[2]);
  }
  else
  {
    // 8-bit: GL_LUMINANCE for Y/U, GL_ALPHA for V
    LoadPlane(buf.fields[FIELD_FULL][0], GL_LUMINANCE, im->width, im->height, im->stride[0],
              im->bpp, im->plane[0]);

    LoadPlane(buf.fields[FIELD_FULL][1], GL_LUMINANCE, im->width >> im->cshift_x,
              im->height >> im->cshift_y, im->stride[1], im->bpp, im->plane[1]);

    LoadPlane(buf.fields[FIELD_FULL][2], GL_ALPHA, im->width >> im->cshift_x,
              im->height >> im->cshift_y, im->stride[2], im->bpp, im->plane[2]);
  }

  VerifyGLState();

  return true;
}

void CLinuxRendererGLES::DeletePlanarYUVTexture(int index)
{
  YuvImage &im = m_buffers[index].image;

  if (m_buffers[index].fields[FIELD_FULL][0].id == 0)
  {
    return;
  }

  // finish up all textures, and delete them
  for(int f = 0; f < MAX_FIELDS; f++)
  {
    for(int p = 0; p < YuvImage::MAX_PLANES; p++)
    {
      if (m_buffers[index].fields[f][p].id)
      {
        if (glIsTexture(m_buffers[index].fields[f][p].id))
        {
          glDeleteTextures(1, &m_buffers[index].fields[f][p].id);
        }

        m_buffers[index].fields[f][p].id = 0;
      }
    }
  }

  for(int p = 0; p < YuvImage::MAX_PLANES; p++)
  {
    im.plane[p] = nullptr;
  }
}

bool CLinuxRendererGLES::CreatePlanarYUVTexture(int index)
{
  // since we also want the field textures, pitch must be texture aligned
  unsigned p;
  CPictureBuffer& buf = m_buffers[index];
  YuvImage& im = buf.image;

  DeletePlanarYUVTexture(index);

  im.height = m_sourceHeight;
  im.width = m_sourceWidth;

  // Chroma subsampling derived from libavutil's pixdesc API. Works for any
  // planar YUV pix_fmt (4:2:0 / 4:2:2 / 4:4:4) without per-format checks.
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(m_format);
  im.cshift_x = desc ? desc->log2_chroma_w : 1;
  im.cshift_y = desc ? desc->log2_chroma_h : 1;

  buf.m_srcTextureBits = desc ? desc->comp[0].depth : 8;
  im.bpp = (buf.m_srcTextureBits > 8) ? 2 : 1;

  im.stride[0] = im.bpp * im.width;
  im.stride[1] = im.bpp * (im.width >> im.cshift_x);
  im.stride[2] = im.bpp * (im.width >> im.cshift_x);

  im.planesize[0] = im.stride[0] * im.height;
  im.planesize[1] = im.stride[1] * (im.height >> im.cshift_y);
  im.planesize[2] = im.stride[2] * (im.height >> im.cshift_y);

  for (int i = 0; i < 3; i++)
  {
    im.plane[i] = nullptr; // will be set in UploadTexture()
  }

  for(int f = 0; f < MAX_FIELDS; f++)
  {
    for(p = 0; p < YuvImage::MAX_PLANES; p++)
    {
      if (!glIsTexture(m_buffers[index].fields[f][p].id))
      {
        glGenTextures(1, &m_buffers[index].fields[f][p].id);
        VerifyGLState();
      }
    }
  }

  // YUV
  for (int f = FIELD_FULL; f <= FIELD_BOT ; f++)
  {
    int fieldshift = (f == FIELD_FULL) ? 0 : 1;
    CYuvPlane (&planes)[YuvImage::MAX_PLANES] = m_buffers[index].fields[f];

    planes[0].texwidth  = im.width;
    planes[0].texheight = im.height >> fieldshift;

    planes[1].texwidth  = planes[0].texwidth  >> im.cshift_x;
    planes[1].texheight = planes[0].texheight >> im.cshift_y;
    planes[2].texwidth  = planes[0].texwidth  >> im.cshift_x;
    planes[2].texheight = planes[0].texheight >> im.cshift_y;

    for (int p = 0; p < 3; p++)
    {
      planes[p].pixpertex_x = 1;
      planes[p].pixpertex_y = 1;
    }

    for(int p = 0; p < 3; p++)
    {
      CYuvPlane &plane = planes[p];
      if (plane.texwidth * plane.texheight == 0)
      {
        continue;
      }

      glBindTexture(m_textureTarget, plane.id);

      if (im.bpp == 2)
      {
#if defined(GL_R16_EXT)
        glTexImage2D(m_textureTarget, 0, GL_R16_EXT, plane.texwidth, plane.texheight, 0, GL_RED,
                     GL_UNSIGNED_SHORT, nullptr);
#else
        CLog::Log(LOGERROR, "GLES: GL_R16_EXT undefined; cannot render >8-bit YUV");
        return false;
#endif
      }
      else
      {
        GLint format;
        if (p == 2) // V plane needs an alpha texture
          format = GL_ALPHA;
        else
          format = GL_LUMINANCE;

        glTexImage2D(m_textureTarget, 0, format, plane.texwidth, plane.texheight, 0, format,
                     GL_UNSIGNED_BYTE, nullptr);
      }

      glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      VerifyGLState();
    }
  }
  return true;
}

//********************************************************************************************************
// NV12 Texture loading, creation and deletion
//********************************************************************************************************
bool CLinuxRendererGLES::UploadNV12Texture(int source)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  bool deinterlacing;
  if (m_currentField == FIELD_FULL)
  {
    deinterlacing = false;
  }
  else
  {
    deinterlacing = true;
  }

  VerifyGLState();

  glPixelStorei(GL_UNPACK_ALIGNMENT, im->bpp);

  if (deinterlacing)
  {
    // Load Odd Y field
    LoadPlane(buf.fields[FIELD_TOP][0] , GL_LUMINANCE,
              im->width, im->height >> 1,
              im->stride[0]*2, im->bpp, im->plane[0]);

    // Load Even Y field
    LoadPlane(buf.fields[FIELD_BOT][0], GL_LUMINANCE,
              im->width, im->height >> 1,
              im->stride[0]*2, im->bpp, im->plane[0] + im->stride[0]) ;

    // Load Odd UV Fields
    LoadPlane(buf.fields[FIELD_TOP][1], GL_LUMINANCE_ALPHA,
              im->width >> im->cshift_x, im->height >> (im->cshift_y + 1),
              im->stride[1]*2, im->bpp, im->plane[1]);

    // Load Even UV Fields
    LoadPlane(buf.fields[FIELD_BOT][1], GL_LUMINANCE_ALPHA,
              im->width >> im->cshift_x, im->height >> (im->cshift_y + 1),
              im->stride[1]*2, im->bpp, im->plane[1] + im->stride[1]);

  }
  else
  {
    // Load Y plane
    LoadPlane(buf. fields[FIELD_FULL][0], GL_LUMINANCE,
              im->width, im->height,
              im->stride[0], im->bpp, im->plane[0]);

    // Load UV plane
    LoadPlane(buf.fields[FIELD_FULL][1], GL_LUMINANCE_ALPHA,
              im->width >> im->cshift_x, im->height >> im->cshift_y,
              im->stride[1], im->bpp, im->plane[1]);
  }

  VerifyGLState();

  return true;
}

bool CLinuxRendererGLES::CreateNV12Texture(int index)
{
  // since we also want the field textures, pitch must be texture aligned
  CPictureBuffer& buf = m_buffers[index];
  YuvImage &im = buf.image;

  // Delete any old texture
  DeleteNV12Texture(index);

  im.height = m_sourceHeight;
  im.width  = m_sourceWidth;
  im.cshift_x = 1;
  im.cshift_y = 1;
  im.bpp = 1;

  im.stride[0] = im.width;
  im.stride[1] = im.width;
  im.stride[2] = 0;

  im.plane[0] = nullptr;
  im.plane[1] = nullptr;
  im.plane[2] = nullptr;

  // Y plane
  im.planesize[0] = im.stride[0] * im.height;
  // packed UV plane
  im.planesize[1] = im.stride[1] * im.height / 2;
  // third plane is not used
  im.planesize[2] = 0;

  for (int i = 0; i < 2; i++)
  {
    im.plane[i] = nullptr; // will be set in UploadTexture()
  }

  for(int f = 0; f < MAX_FIELDS; f++)
  {
    for(int p = 0; p < 2; p++)
    {
      if (!glIsTexture(buf.fields[f][p].id))
      {
        glGenTextures(1, &buf.fields[f][p].id);
        VerifyGLState();
      }
    }

    buf.fields[f][2].id = buf.fields[f][1].id;
  }

  // YUV
  for (int f = FIELD_FULL; f <= FIELD_BOT; f++)
  {
    int fieldshift = (f == FIELD_FULL) ? 0 : 1;
    CYuvPlane (&planes)[YuvImage::MAX_PLANES] = buf.fields[f];

    planes[0].texwidth  = im.width;
    planes[0].texheight = im.height >> fieldshift;

    planes[1].texwidth  = planes[0].texwidth  >> im.cshift_x;
    planes[1].texheight = planes[0].texheight >> im.cshift_y;
    planes[2].texwidth  = planes[1].texwidth;
    planes[2].texheight = planes[1].texheight;

    for (int p = 0; p < 3; p++)
    {
      planes[p].pixpertex_x = 1;
      planes[p].pixpertex_y = 1;
    }

    for(int p = 0; p < 2; p++)
    {
      CYuvPlane &plane = planes[p];
      if (plane.texwidth * plane.texheight == 0)
      {
        continue;
      }

      glBindTexture(m_textureTarget, plane.id);

      if (p == 1)
      {
        glTexImage2D(m_textureTarget, 0, GL_LUMINANCE_ALPHA, plane.texwidth, plane.texheight, 0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, nullptr);
      }
      else
      {
        glTexImage2D(m_textureTarget, 0, GL_LUMINANCE, plane.texwidth, plane.texheight, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, nullptr);
      }

      glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      VerifyGLState();
    }
  }

  return true;
}

void CLinuxRendererGLES::DeleteNV12Texture(int index)
{
  CPictureBuffer& buf = m_buffers[index];
  YuvImage &im = buf.image;

  if (buf.fields[FIELD_FULL][0].id == 0)
  {
    return;
  }

  // finish up all textures, and delete them
  for(int f = 0; f < MAX_FIELDS; f++)
  {
    for(int p = 0; p < 2; p++)
    {
      if (buf.fields[f][p].id)
      {
        if (glIsTexture(buf.fields[f][p].id))
        {
          glDeleteTextures(1, &buf.fields[f][p].id);
        }

        buf.fields[f][p].id = 0;
      }
    }

    buf.fields[f][2].id = 0;
  }

  for(int p = 0; p < 2; p++)
  {
    im.plane[p] = nullptr;
  }
}

//********************************************************************************************************
// YUV422 packed Texture creation, deletion, copying + clearing
//********************************************************************************************************
bool CLinuxRendererGLES::UploadPackedYUVTexture(int source)
{
  CPictureBuffer& buf = m_buffers[source];
  YuvImage* im = &buf.image;

  VerifyGLState();

  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

  // Load YUYV plane
  LoadPlane(buf.fields[FIELD_FULL][0], GL_BGRA_EXT, im->width / 2, im->height, im->stride[0],
            im->bpp, im->plane[0]);

  VerifyGLState();

  return true;
}

void CLinuxRendererGLES::DeletePackedYUVTexture(int index)
{
  CPictureBuffer& buf = m_buffers[index];
  YuvImage& im = buf.image;

  if (buf.fields[FIELD_FULL][0].id == 0)
    return;

  // finish up all textures, and delete them
  for (int f = 0; f < MAX_FIELDS; f++)
  {
    if (buf.fields[f][0].id)
    {
      if (glIsTexture(buf.fields[f][0].id))
      {
        glDeleteTextures(1, &buf.fields[f][0].id);
      }
      buf.fields[f][0].id = 0;
    }
    buf.fields[f][1].id = 0;
    buf.fields[f][2].id = 0;
  }

  im.plane[0] = nullptr;
}

bool CLinuxRendererGLES::CreatePackedYUVTexture(int index)
{
  if (!CGLExtensions::IsExtensionSupported(CGLExtensions::EXT_texture_format_BGRA8888))
  {
    CLog::Log(LOGERROR, "CLinuxRendererGLES::CreatePackedYUVTexture - "
                        "GL_EXT_texture_format_BGRA8888 not supported");
    return false;
  }

  // since we also want the field textures, pitch must be texture aligned
  CPictureBuffer& buf = m_buffers[index];
  YuvImage& im = buf.image;

  // Delete any old texture
  DeletePackedYUVTexture(index);

  im.height = m_sourceHeight;
  im.width = m_sourceWidth;
  im.cshift_x = 0;
  im.cshift_y = 0;
  im.bpp = 1;

  im.stride[0] = im.width * 2;
  im.stride[1] = 0;
  im.stride[2] = 0;

  im.planesize[0] = im.stride[0] * im.height;
  im.planesize[1] = 0;
  im.planesize[2] = 0;

  im.plane[0] = nullptr; // will be set in UploadTexture()
  im.plane[1] = nullptr;
  im.plane[2] = nullptr;

  for (int f = 0; f < MAX_FIELDS; f++)
  {
    if (!glIsTexture(buf.fields[f][0].id))
    {
      glGenTextures(1, &buf.fields[f][0].id);
      VerifyGLState();
    }
    buf.fields[f][1].id = buf.fields[f][0].id;
    buf.fields[f][2].id = buf.fields[f][1].id;
  }

  // YUV
  for (int f = FIELD_FULL; f <= FIELD_BOT; f++)
  {
    int fieldshift = (f == FIELD_FULL) ? 0 : 1;
    CYuvPlane(&planes)[YuvImage::MAX_PLANES] = buf.fields[f];

    planes[0].texwidth = im.width / 2;
    planes[0].texheight = im.height >> fieldshift;
    planes[1].texwidth = planes[0].texwidth;
    planes[1].texheight = planes[0].texheight;
    planes[2].texwidth = planes[1].texwidth;
    planes[2].texheight = planes[1].texheight;

    for (int p = 0; p < 3; p++)
    {
      planes[p].pixpertex_x = 2;
      planes[p].pixpertex_y = 1;
    }

    CYuvPlane& plane = planes[0];
    if (plane.texwidth * plane.texheight == 0)
      continue;

    glBindTexture(m_textureTarget, plane.id);

    glTexImage2D(m_textureTarget, 0, GL_RGBA, plane.texwidth, plane.texheight, 0, GL_BGRA_EXT,
                 GL_UNSIGNED_BYTE, NULL);

    glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(m_textureTarget, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    VerifyGLState();
  }

  return true;
}

//********************************************************************************************************
// SurfaceTexture creation, deletion, copying + clearing
//********************************************************************************************************
void CLinuxRendererGLES::SetTextureFilter(GLenum method)
{
  for (int i = 0; i < m_NumYUVBuffers; i++)
  {
    CPictureBuffer& buf = m_buffers[i];

    for (int f = FIELD_FULL; f <= FIELD_BOT; f++)
    {
      for (int p = 0; p < 3; p++)
      {
        if(glIsTexture(buf.fields[f][p].id))
        {
          glBindTexture(m_textureTarget, buf.fields[f][p].id);
          glTexParameteri(m_textureTarget, GL_TEXTURE_MIN_FILTER, method);
          glTexParameteri(m_textureTarget, GL_TEXTURE_MAG_FILTER, method);
          VerifyGLState();
        }
      }
    }
  }
}

bool CLinuxRendererGLES::Supports(ERENDERFEATURE feature) const
{
  if (feature == RENDERFEATURE_GAMMA ||
      feature == RENDERFEATURE_NOISE ||
      feature == RENDERFEATURE_SHARPNESS ||
      feature == RENDERFEATURE_NONLINSTRETCH)
  {
    return false;
  }

  if (feature == RENDERFEATURE_STRETCH ||
      feature == RENDERFEATURE_ZOOM ||
      feature == RENDERFEATURE_VERTICAL_SHIFT ||
      feature == RENDERFEATURE_PIXEL_RATIO ||
      feature == RENDERFEATURE_POSTPROCESS ||
      feature == RENDERFEATURE_ROTATION ||
      feature == RENDERFEATURE_BRIGHTNESS ||
      feature == RENDERFEATURE_CONTRAST ||
      feature == RENDERFEATURE_TONEMAP)
  {
    return true;
  }

  return false;
}

bool CLinuxRendererGLES::SupportsMultiPassRendering()
{
  return true;
}

float CLinuxRendererGLES::ScalingAboveThreshold() const
{
  // Empty until ManageRenderArea has run, then the per-eye crop of a stereo source
  CRect source = m_sourceRect.IsEmpty() ? CRect(0, 0, m_sourceWidth, m_sourceHeight) : m_sourceRect;
  float scaleX = m_destRect.Width() / source.Width();
  float scaleY = m_destRect.Height() / source.Height();
  float scaleFactor = (scaleX + scaleY) / 2.0f;
  float scalePercent = fabs(1.0f - scaleFactor) * 100;
  int minScale = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
      CSettings::SETTING_VIDEOPLAYER_HQSCALERS);

  if (scalePercent < minScale)
    return 0.0f;

  // < 1.0 = downscale, > 1.0 = upscale
  return scaleFactor;
}

bool CLinuxRendererGLES::Supports(ESCALINGMETHOD method) const
{
  // nearest neighbor doesn't work on YUY2 and UYVY
  if (method == VS_SCALINGMETHOD_NEAREST && m_format != AV_PIX_FMT_YUYV422 &&
      m_format != AV_PIX_FMT_UYVY422)
  {
    return true;
  }

  if (method == VS_SCALINGMETHOD_LINEAR || method == VS_SCALINGMETHOD_AUTO)
  {
    return true;
  }

  if (method == VS_SCALINGMETHOD_CUBIC_B_SPLINE ||
      method == VS_SCALINGMETHOD_CUBIC_MITCHELL ||
      method == VS_SCALINGMETHOD_CUBIC_CATMULL ||
      method == VS_SCALINGMETHOD_CUBIC_0_075 ||
      method == VS_SCALINGMETHOD_CUBIC_0_1 ||
      method == VS_SCALINGMETHOD_LANCZOS2 ||
      method == VS_SCALINGMETHOD_SPLINE36_FAST ||
      method == VS_SCALINGMETHOD_LANCZOS3_FAST ||
      method == VS_SCALINGMETHOD_SPLINE36 ||
      method == VS_SCALINGMETHOD_LANCZOS3)
  {
    // if scaling is below level, avoid hq scaling
    if (ScalingAboveThreshold() == 0.0f)
      return false;

    if (m_renderMethod & RENDER_GLSL)
    {
      return true;
    }
  }

  return false;
}

CRenderInfo CLinuxRendererGLES::GetRenderInfo()
{
  CRenderInfo info;
  info.max_buffer_size = NUM_BUFFERS;

  return info;
}

bool CLinuxRendererGLES::IsGuiLayer()
{
  return !m_hdrFboActive;
}

void CLinuxRendererGLES::CheckVideoParameters(int index)
{
  const CPictureBuffer& buf = m_buffers[index];
  const ETONEMAPMETHOD& toneMapMethod = m_videoSettings.m_ToneMapMethod;

  if (buf.m_srcPrimaries != m_srcPrimaries)
  {
    m_srcPrimaries = buf.m_srcPrimaries;
    m_reloadShaders = true;
  }

  bool toneMap = false;
  const bool streamIsHDRPQ =
      (buf.m_srcColTransfer == AVCOL_TRC_SMPTE2084 && buf.m_srcPrimaries == AVCOL_PRI_BT2020);

  if (streamIsHDRPQ && !m_passthroughHDR && toneMapMethod != VS_TONEMAPMETHOD_OFF)
  {
    toneMap = true;
  }

  if (toneMap != m_toneMap || toneMapMethod != m_toneMapMethod)
  {
    m_reloadShaders = true;

    //! @todo HACK for #28468; clean up properly in Piers beta 2
    if (toneMap != m_toneMap)
    {
      VideoPicture tmp{};
      tmp.color_space = toneMap ? AVCOL_SPC_UNSPECIFIED : buf.m_srcColSpace;
      tmp.iWidth = m_sourceWidth;
      tmp.iHeight = m_sourceHeight;
      CServiceBroker::GetWinSystem()->SetColorimetry(&tmp);
    }

    m_toneMap = toneMap;
    m_toneMapMethod = toneMapMethod;
  }
}
