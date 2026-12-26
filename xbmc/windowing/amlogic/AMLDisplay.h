/*
 *  Copyright (C) 2025 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <atomic>
#include <memory>
#include <unistd.h>
#include <utility>
#include <vector>

#include "rendering/RenderSystemTypes.h"
#include "threads/CriticalSection.h"
#include "utils/HDRCapabilities.h"
#include "windowing/Resolution.h"

struct drm_fb
{
  uint32_t fb_id;
  uint32_t format;
};

class CAMLGBMUtils
{
public:
  CAMLGBMUtils(int fd);
  struct gbm_device *GetDevice() const { return m_device.get(); }
  struct gbm_surface *GetSurface() const { return m_surface.get(); }
  bool CreateSurface(int width, int height, uint32_t format);
  uint32_t GetFBId() { return m_drm_fb->fb_id; }
  bool LockFrontBuffer(int fd);
private:
  struct drm_fb* GetFBFromBo(int fd, struct gbm_bo* bo);

  struct GbmDeviceDeleter
  {
    void operator()(struct gbm_device* d) const noexcept
    {
      if (d)
        gbm_device_destroy(d);
    }
  };

  struct GbmSurfaceDeleter
  {
    void operator()(struct gbm_surface* s) const noexcept
    {
      if (s)
        gbm_surface_destroy(s);
    }
  };

  struct CGBMSurfaceBuffer
  {
    CGBMSurfaceBuffer(struct gbm_surface* surface)
      : m_surface(surface), m_bo(gbm_surface_lock_front_buffer(surface))
    {
    }
    ~CGBMSurfaceBuffer()
    {
      if (m_surface && m_bo)
        gbm_surface_release_buffer(m_surface, m_bo);
    }
    struct gbm_bo* Get() const { return m_bo; }
  private:
    struct gbm_surface* m_surface{nullptr};
    struct gbm_bo* m_bo{nullptr};
  };

  uint32_t m_format;
  std::unique_ptr<struct gbm_device, GbmDeviceDeleter> m_device{nullptr};
  std::unique_ptr<struct gbm_surface, GbmSurfaceDeleter> m_surface{nullptr};
  std::unique_ptr<CGBMSurfaceBuffer> m_buffer{nullptr};
  struct drm_fb* m_drm_fb{nullptr};
};

class CAMLDRMUtils
{
public:
  CAMLDRMUtils();
  virtual ~CAMLDRMUtils();

  int aml_get_drmDevice_handle() const { return m_fd; }
  int aml_get_drmDevice_crtc_index() const { return m_crtcIndex; }
  void aml_init_drmDevice();
  void aml_drmDevice_vsync();
  std::string aml_get_drmDevice_mode();
  std::string aml_get_drmDevice_modes();
  std::string aml_get_drmDevice_3d_modes();
  bool aml_set_drmDevice_mode(const RESOLUTION_INFO &res, std::string mode,
    const RenderStereoMode stereo_mode, std::string framebuffer_name, bool force_mode_switch,
    bool hotplug_mode_switch, bool modeset_mode_switch);
  int aml_get_drmProperty(std::string name,
                          unsigned int obj_type,
                          void* data = nullptr,
                          int* data_len = nullptr);
  void aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value);
  void aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value);
  int aml_get_drmDevice_modes_count(drmModeConnection *connection);
  std::string aml_get_drmDevice_preferred_mode();
  bool aml_set_drmDevice_active(std::string mode,
    const RenderStereoMode stereo_mode, bool force_mode_switch, bool active);
  bool aml_drmDevice_needs_modeset();
  bool aml_get_drmDevice_connected() const { return m_connection == DRM_MODE_CONNECTED; }
  void FlipPage(uint32_t fb_id);

  void SetInFenceFd(int fd) { if (m_inFenceFd != -1) close(m_inFenceFd); m_inFenceFd = fd; }
  int TakeOutFenceFd()
  {
    int fd{-1};
    return std::exchange(m_outFenceFd, fd);
  }
  int GetOutFenceFd() const { return m_outFenceFd; }
private:
  void CleanAndClose();
  void aml_init_drmDevice_display();
  void aml_set_framebuffer_resolution(unsigned int width,
                                      unsigned int height,
                                      std::string framebuffer_name);
  int aml_get_drmDevice();
  int aml_test_drmDevice_active(uint32_t flags);
  int get_drmProp(unsigned int id,
                  std::string name,
                  unsigned int obj_type,
                  void* data = nullptr,
                  int* data_len = nullptr);
  void set_drmProp(unsigned int id, std::string name,
    unsigned int obj_type, unsigned int value, drmModeAtomicReqPtr req);
  bool SupportsFormat(drmModePlane *plane, uint32_t format);
  int m_fd{-1};
  int m_width;
  int m_height;
  int m_ScreenWidth;
  int m_ScreenHeight;
  CCriticalSection m_drmSection;

  drmModeResPtr m_resources{nullptr};
  drmModeConnectorPtr m_connector{nullptr};
  drmModeConnection m_connection{DRM_MODE_DISCONNECTED};
  drmModeEncoderPtr m_encoder{nullptr};
  drmModeCrtcPtr m_crtc{nullptr};
  //! index of m_crtc in the device's CRTC list
  std::atomic<int> m_crtcIndex{0};
  drmModeCrtcPtr m_orig_crtc{nullptr};
  drmModePlanePtr m_plane{nullptr};

  int m_inFenceFd{-1};
  int m_outFenceFd{-1};
};

class CAMLDisplay
{
public:
  CAMLDisplay();

  void aml_refresh_display_caps();
  int aml_get_Device_handle() const { return m_amlDRMUtils->aml_get_drmDevice_handle(); }
  int aml_get_crtc_index() const { return m_amlDRMUtils->aml_get_drmDevice_crtc_index(); }
  void aml_init_drmDevice() { m_amlDRMUtils->aml_init_drmDevice(); }
  void aml_drmDevice_vsync() { m_amlDRMUtils->aml_drmDevice_vsync(); };
  bool aml_get_display_connected() const { return m_amlDRMUtils->aml_get_drmDevice_connected(); }
  bool set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
    const RenderStereoMode stereo_mode, bool force_mode_switch, bool hotplug_mode_switch,
    bool modeset_mode_switch);
  bool set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
    const RenderStereoMode stereo_mode, bool force_mode_switch, bool hotplug_mode_switch,
    bool modeset_mode_switch);
  int aml_get_display_modes_count(drmModeConnection *connection) const
    { return m_amlDRMUtils->aml_get_drmDevice_modes_count(connection); }
  std::string aml_get_preferred_mode();
  bool aml_get_native_resolution(RESOLUTION_INFO *res);
  bool aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions);
  int aml_get_drmProperty(std::string name,
                          unsigned int obj_type,
                          void* data = nullptr,
                          int* data_len = nullptr) const
  {
    return m_amlDRMUtils->aml_get_drmProperty(name, obj_type, data, data_len);
  }
  void aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value)
    { m_amlDRMUtils->aml_set_drmProperty(name, obj_type, value); }
  void aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value)
    { m_amlDRMUtils->aml_set_drmProperty(name, obj_type, value); }
  void FlipPage(uint32_t fb_id) { m_amlDRMUtils->FlipPage(fb_id); }
  bool aml_set_drmDevice_active(bool active) const
    { return m_amlDRMUtils->aml_set_drmDevice_active(
      m_amlDRMUtils->aml_get_drmDevice_mode(),
      m_stereo_mode, true, active); }
  bool aml_display_needs_modeset() const { return m_amlDRMUtils->aml_drmDevice_needs_modeset(); }
  void SetInFenceFd(int fd) { m_amlDRMUtils->SetInFenceFd(fd); }
  int TakeOutFenceFd() const { return m_amlDRMUtils->TakeOutFenceFd(); }
  //! Out-fence of the last flip, still owned by the display
  int GetOutFenceFd() const { return m_amlDRMUtils->GetOutFenceFd(); }
  bool GetHotPlug() { bool ret = m_bHotPlug; m_bHotPlug = false; return ret; }
  void SetHotPlug() { m_bHotPlug = true; }

  CHDRCapabilities GetHDRCaps() const { return m_hdr_caps; }
  bool aml_display_support_dv() const
    { return m_hdr_caps.SupportsDolbyVision() != DolbyVisionFormat::DOLBYVISION_TYPE_NONE; }
  bool aml_display_support_3d() const { return m_support_3d; }
private:
  std::unique_ptr<CAMLDRMUtils> m_amlDRMUtils;
  bool aml_mode_to_resolution(const char *mode, RESOLUTION_INFO *res);
  bool m_bHotPlug = false;
  RenderStereoMode m_stereo_mode;
  CHDRCapabilities m_hdr_caps;
  bool m_is_widescreen = false;
  std::string m_preferredMode;
  bool m_support_3d = false;
};
