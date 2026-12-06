/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "ServiceBroker.h"
#include "WinSystemAmlogicGLESContext.h"
#include "cores/VideoPlayer/VideoRenderers/OverlayRendererGLES.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "rendering/MatrixGL.h"
#include "utils/Variant.h"
#include "utils/log.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

extern "C"
{
#include <libavutil/pixfmt.h>
}

using namespace KODI::WINDOWING::AML;
using namespace std::chrono_literals;

CGUIWindow* CWinSystemAmlogicGLESContext::GetSubtitleHomeWindow()
{
  auto* gui = CServiceBroker::GetGUI();
  return gui ? gui->GetWindowManager().GetWindow(WINDOW_HOME) : nullptr;
}

float CWinSystemAmlogicGLESContext::GetRequestedSubtitleWhite() const
{
  if (GetGuiCompositeTransfer() != AVCOL_TRC_SMPTE2084)
    return 0.0f;
  auto* home = GetSubtitleHomeWindow();
  if (!home || home->GetProperty("adaptivehdrsubtitles.pgsactive").asString() != "1")
    return 0.0f;
  const auto value = home->GetProperty("adaptivehdrsubtitles.subtitlewhitenits").asString();
  if (value.empty() || value.size() > 24)
    return 0.0f;
  float nits{};
  const char* end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, nits, std::chars_format::fixed);
  return parsed.ec == std::errc{} && parsed.ptr == end && nits >= 5.0f && nits <= 1000.0f ? nits
                                                                                          : 0.0f;
}

namespace
{
// The ordinary glyph and bitmap blend modes accumulate premultiplied sRGB
// in a transparent target. Recover straight color BEFORE nonlinear conversion.
// Source-over at the destination uses the unmodified accumulated coverage.
constexpr char SUBTITLE_FRAGMENT[] = R"glsl(
precision highp float;
varying vec2 v_tex;
uniform sampler2D u_samp;
uniform sampler2D u_lutDegamma;
uniform sampler2D u_lutTF;
void main()
{
  vec4 bitmap = texture2D(u_samp, v_tex);
  if (bitmap.a == 0.0)
    discard;
  vec3 srgb = clamp(bitmap.rgb / bitmap.a, 0.0, 1.0);
  // Sample pixel centres of CoreELEC's 256-entry LUTs (RGBA8 source).
  vec3 uv = (srgb * 255.0 + 0.5) / 256.0;
  vec3 linear = vec3(texture2D(u_lutDegamma, vec2(uv.r, 0.5)).r,
                     texture2D(u_lutDegamma, vec2(uv.g, 0.5)).r,
                     texture2D(u_lutDegamma, vec2(uv.b, 0.5)).r);
  linear = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880,
                0.0433, 0.0114, 0.8956) * linear;
  uv = (clamp(linear, 0.0, 1.0) * 255.0 + 0.5) / 256.0;
  vec3 pq = vec3(texture2D(u_lutTF, vec2(uv.r, 0.5)).r,
                 texture2D(u_lutTF, vec2(uv.g, 0.5)).r,
                 texture2D(u_lutTF, vec2(uv.b, 0.5)).r);
#ifdef KODI_LIMITED_RANGE
  pq = (pq * 219.0 + 16.0) / 255.0;
#endif
  gl_FragColor = vec4(pq, bitmap.a);
}
)glsl";

// FrameBufferObject::CreateAndBindToTexture leaves framebuffer zero bound.
// Restore the actual GUI target and caller bindings on all success/error exits.
class ScopedSubtitleTarget
{
public:
  ScopedSubtitleTarget()
  {
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &m_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &m_texture);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &m_buffer);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &m_indices);
    glGetIntegerv(GL_CURRENT_PROGRAM, &m_program);
    m_depth = glIsEnabled(GL_DEPTH_TEST);
  }
  ~ScopedSubtitleTarget()
  {
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_texture);
    glActiveTexture(m_active);
    glBindBuffer(GL_ARRAY_BUFFER, m_buffer);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_indices);
    glUseProgram(m_program);
    if (m_depth)
      glEnable(GL_DEPTH_TEST);
    else
      glDisable(GL_DEPTH_TEST);
  }
  ScopedSubtitleTarget(const ScopedSubtitleTarget&) = delete;
  ScopedSubtitleTarget& operator=(const ScopedSubtitleTarget&) = delete;
  GLint framebuffer{};

private:
  GLint m_active{}, m_texture{}, m_buffer{}, m_indices{}, m_program{};
  GLboolean m_depth{};
};

// Convert the cue's visible bounding box into texture pixels using the same
// modelview, projection and stereo viewport as the overlay shaders. Expand one
// pixel for filtering. Unsupported projections use the full surface.
CRect SubtitleBounds(const OVERLAY::COverlay& overlay,
                     const OVERLAY::SRenderState& state,
                     int width,
                     int height)
{
  const CRect frame(0, 0, width, height);
  CRect local;
  if (const auto* bitmap = dynamic_cast<const OVERLAY::COverlayTextureGLES*>(&overlay))
    local = bitmap->GetVisibleRect(state);
  else if (const auto* glyph = dynamic_cast<const OVERLAY::COverlayGlyphGLES*>(&overlay))
    local = glyph->GetVisibleRect(state);
  else
    return frame;
  if (local.IsEmpty())
    return {};

  GLint viewport[4];
  glGetIntegerv(GL_VIEWPORT, viewport);
  float left = std::numeric_limits<float>::max(), top = left;
  float right = -left, bottom = -left;
  for (float x : {local.x1, local.x2})
    for (float y : {local.y1, local.y2})
    {
      float px, py, pz;
      if (!CMatrixGL::Project(x, y, 0, glMatrixModview.Get(), glMatrixProject.Get(), viewport, &px,
                              &py, &pz) ||
          !std::isfinite(px) || !std::isfinite(py))
        return frame;
      py = height - py;
      left = std::min(left, px);
      top = std::min(top, py);
      right = std::max(right, px);
      bottom = std::max(bottom, py);
    }
  CRect bounds(std::floor(left) - 1, std::floor(top) - 1, std::ceil(right) + 1,
               std::ceil(bottom) + 1);
  bounds.Intersect(frame);
  if (glIsEnabled(GL_SCISSOR_TEST))
  {
    GLint scissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    bounds.Intersect(CRect(scissor[0], height - scissor[1] - scissor[3], scissor[0] + scissor[2],
                           height - scissor[1]));
  }
  return bounds;
}

// The extra composite runs between the direct PQ pass and the stock GUI pass.
// Save the bindings/states it touches even when the stock GUI pass is empty.
class ScopedSubtitleComposite
{
public:
  ScopedSubtitleComposite(int width, int height, GLint position, GLint texture)
  {
    glGetIntegerv(GL_VIEWPORT, m_viewport);
    glGetBooleanv(GL_COLOR_WRITEMASK, m_colorMask);
    glGetIntegerv(GL_CURRENT_PROGRAM, &m_program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &m_active);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &m_buffer);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &m_indices);
    glGetIntegerv(GL_BLEND_SRC_RGB, &m_blend[0]);
    glGetIntegerv(GL_BLEND_DST_RGB, &m_blend[1]);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &m_blend[2]);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &m_blend[3]);
    m_blending = glIsEnabled(GL_BLEND);
    m_depth = glIsEnabled(GL_DEPTH_TEST);
    m_scissor = glIsEnabled(GL_SCISSOR_TEST);
    for (unsigned i = 0; i < 3; ++i)
    {
      glActiveTexture(GL_TEXTURE0 + i);
      glGetIntegerv(GL_TEXTURE_BINDING_2D, &m_textures[i]);
    }
    m_attributes[0].Save(position);
    m_attributes[1].Save(texture);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glViewport(0, 0, width, height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  }
  ~ScopedSubtitleComposite()
  {
    for (const auto& a : m_attributes)
      a.Restore();
    glBindBuffer(GL_ARRAY_BUFFER, m_buffer);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_indices);
    for (unsigned i = 0; i < 3; ++i)
    {
      glActiveTexture(GL_TEXTURE0 + i);
      glBindTexture(GL_TEXTURE_2D, m_textures[i]);
    }
    glActiveTexture(m_active);
    glUseProgram(m_program);
    glViewport(m_viewport[0], m_viewport[1], m_viewport[2], m_viewport[3]);
    glColorMask(m_colorMask[0], m_colorMask[1], m_colorMask[2], m_colorMask[3]);
    glBlendFuncSeparate(m_blend[0], m_blend[1], m_blend[2], m_blend[3]);
    if (m_blending)
      glEnable(GL_BLEND);
    else
      glDisable(GL_BLEND);
    if (m_depth)
      glEnable(GL_DEPTH_TEST);
    if (m_scissor)
      glEnable(GL_SCISSOR_TEST);
  }
  ScopedSubtitleComposite(const ScopedSubtitleComposite&) = delete;
  ScopedSubtitleComposite& operator=(const ScopedSubtitleComposite&) = delete;

private:
  struct Attribute
  {
    GLuint index{};
    GLint enabled{}, buffer{}, size{}, type{}, normalized{}, stride{};
    void* pointer{};
    void Save(GLuint i)
    {
      index = i;
      glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
      glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
      glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size);
      glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type);
      glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &normalized);
      glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
      glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
    }
    void Restore() const
    {
      glBindBuffer(GL_ARRAY_BUFFER, buffer);
      glVertexAttribPointer(index, size, type, normalized, stride, pointer);
      if (enabled)
        glEnableVertexAttribArray(index);
      else
        glDisableVertexAttribArray(index);
    }
  } m_attributes[2];
  GLint m_viewport[4]{}, m_textures[3]{}, m_blend[4]{};
  GLint m_program{}, m_active{}, m_buffer{}, m_indices{};
  GLboolean m_colorMask[4]{}, m_blending{}, m_depth{}, m_scissor{};
};

void ClearSubtitleTarget()
{
  // A Kodi dirty rect or stereo eye may clip the first draw. Erase the
  // complete previous cue once, then render with the original clip and mask.
  const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
  GLboolean mask[4];
  GLfloat background[4];
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  glGetFloatv(GL_COLOR_CLEAR_VALUE, background);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT);
  glClearColor(background[0], background[1], background[2], background[3]);
  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  if (scissor)
    glEnable(GL_SCISSOR_TEST);
}
} // namespace

bool CWinSystemAmlogicGLESContext::DrawIndependentSubtitle(OVERLAY::COverlay& overlay,
                                                           OVERLAY::SRenderState& state,
                                                           float nits)
{
  if (!m_insideGuiComposite || GetGuiCompositeTransfer() != AVCOL_TRC_SMPTE2084)
    return false;
  const auto now = std::chrono::steady_clock::now();
  if (now < m_retrySubtitleAfter && !m_subtitleLayer)
    return false;
  ScopedSubtitleTarget saved;
  if (!m_guiFbo.IsRenderTarget(saved.framebuffer))
    return false;
  const CRect visible = SubtitleBounds(overlay, state, m_guiFboWidth, m_guiFboHeight);
  if (visible.IsEmpty())
    return true;

  const bool limited = UseLimitedColor();
  if (m_subtitleLayer &&
      (m_subtitleLayer->width != m_guiFboWidth || m_subtitleLayer->height != m_guiFboHeight ||
       m_subtitleLayer->limited != limited))
    m_subtitleLayer.reset();

  if (!m_subtitleLayer)
  {
    // Commit only after both the target and the transfer LUT exist. The local
    // owner releases partial GL allocations while the context is still current.
    if (GetRequestedSubtitleWhite() != nits)
      return false;
    auto next = std::make_unique<SubtitleLayer>();
    next->width = m_guiFboWidth;
    next->height = m_guiFboHeight;
    next->limited = limited;
    std::string fragment = "#version 100\n";
    if (limited)
      fragment += "#define KODI_LIMITED_RANGE 1\n";
    next->shader.PixelShader()->SetSource(fragment + SUBTITLE_FRAGMENT);
    next->shader.SetSdrPeak(nits / 10000.0f);
    if (!next->fbo.Initialize() ||
        !next->fbo.CreateAndBindToTexture(GL_TEXTURE_2D, next->width, next->height, GL_RGBA) ||
        !next->shader.CompileAndLink() || !next->shader.CreateLUTs(AVCOL_TRC_SMPTE2084))
    {
      m_retrySubtitleAfter = now + 1s;
      CLog::Log(LOGWARNING, "AMLogic subtitle layer allocation failed; using ordinary GUI draw");
      return false;
    }
    next->nits = nits;
    m_subtitleLayer = std::move(next);
    m_retrySubtitleAfter = {};
    CLog::Log(LOGDEBUG, "AMLogic independent subtitle target allocated {}x{}", m_guiFboWidth,
              m_guiFboHeight);
  }

  auto& layer = *m_subtitleLayer;
  if (nits == layer.nits)
    m_retrySubtitleAfter = {};
  else if (now >= m_retrySubtitleAfter)
  {
    layer.shader.SetSdrPeak(nits / 10000.0f);
    if (layer.shader.CreateLUTs(AVCOL_TRC_SMPTE2084))
    {
      layer.nits = nits;
      m_retrySubtitleAfter = {};
    }
    else
    {
      layer.shader.SetSdrPeak(layer.nits / 10000.0f);
      m_retrySubtitleAfter = now + 1s;
    }
  }
  if (!layer.fbo.BeginRender())
    return false;
  if (m_subtitleElements == 0)
  {
    ClearSubtitleTarget();
    layer.bounds = {};
  }
  glDisable(GL_DEPTH_TEST);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
  const unsigned int before = GetGUIElementCount();
  overlay.Render(state);
  if (GetGUIElementCount() != before)
  {
    m_subtitleElements += GetGUIElementCount() - before;
    layer.bounds.Union(visible);
  }
  return true;
}

void CWinSystemAmlogicGLESContext::ReportSubtitleDraw(bool drawn)
{
  const auto now = std::chrono::steady_clock::now();
  if (!drawn && m_reportedSubtitleWhite < 0.0f)
    return;
  if (drawn && m_reportedSubtitleWhite == m_subtitleLayer->nits && now < m_lastSubtitleDraw + 1s)
    return;
  auto* home = GetSubtitleHomeWindow();
  if (!home)
    return;
  if (!drawn)
  {
    home->SetProperty("adaptivehdrsubtitles.appliedsubtitlewhitenits", "");
    home->SetProperty("adaptivehdrsubtitles.subtitlewhitelastdrawms", "");
    m_reportedSubtitleWhite = -1.0f;
    return;
  }
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
  const auto timestamp = std::to_string(ms.count());
  home->SetProperty("adaptivehdrsubtitles.appliedsubtitlewhitenits",
                    std::to_string(m_subtitleLayer->nits));
  home->SetProperty("adaptivehdrsubtitles.subtitlewhitelastdrawms", timestamp);
  m_reportedSubtitleWhite = m_subtitleLayer->nits;
  m_lastSubtitleDraw = now;
}

bool CWinSystemAmlogicGLESContext::ShouldRetrySubtitleTarget() const
{
  const auto now = std::chrono::steady_clock::now();
  return m_retrySubtitleAfter != std::chrono::steady_clock::time_point{} &&
         now >= m_retrySubtitleAfter;
}

void CWinSystemAmlogicGLESContext::CompositeSubtitles()
{
  bool subtitleDrawn = false;
  if (m_subtitleElements > 0 && m_subtitleLayer)
  {
    auto& layer = *m_subtitleLayer;
    ScopedSubtitleComposite restore(layer.width, layer.height, layer.shader.GetPosLoc(),
                                    layer.shader.GetTexLoc());
    subtitleDrawn = DrawCompositeLayer(layer.fbo, layer.shader, layer.bounds);
  }
  ReportSubtitleDraw(subtitleDrawn);
}
